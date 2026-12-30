"""Exercise the temperature reader on an in-memory serial link."""
from collections import deque
from contextlib import nullcontext, redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import usb_temperature as reader  # noqa: E402


# Encode the device's wire format independently of the reader's constants.
TAG = 0xf03a6201
STAMP = 0x100000002
PLANE = struct.pack("<f", 25.5) * (160 * 120)


def reply(raw=PLANE, *, tag=TAG, state=0, stamp=STAMP, width=160, height=120):
    header = struct.pack("<4sIIQHHI", b"LTR1", tag, state, stamp, width, height, len(raw))
    body = header + raw
    return body + struct.pack("<I", zlib.crc32(body))


def status(state, tag=TAG):
    return reply(b"", tag=tag, state=state, stamp=0, width=0, height=0)


class Port:
    def __init__(self, *chunks, written=8):
        self.chunks = deque(chunks)
        self.written = written
        self.writes = []
        self.reads = []

    def write(self, data):
        self.writes.append(data)
        return self.written

    @property
    def in_waiting(self):
        return len(self.chunks[0]) if self.chunks else 0

    def read(self, count):
        if not 1 <= count <= 8192:
            raise AssertionError("unbounded serial read")
        self.reads.append(count)
        chunk = self.chunks.popleft() if self.chunks else b""
        if len(chunk) > count:
            self.chunks.appendleft(chunk[count:])
        return chunk[:count]


class Temperature(unittest.TestCase):
    def setUp(self):
        random = mock.patch.object(reader.secrets, "randbits", return_value=TAG)
        random.start()
        self.addCleanup(random.stop)
        # An empty or truncated input must time out without sleeping.
        clock = mock.patch.object(reader, "time")
        clock.start().monotonic.side_effect = (i * 0.01 for i in range(500))
        self.addCleanup(clock.stop)

    def test_fragmented_resync_and_extrema(self):
        plane = bytearray(PLANE)
        # In a tie, the first row-major occurrence wins.
        for index, value in [(159, -10.25), (160, -10.25), (19199, 3000)]:
            struct.pack_into("<f", plane, 4 * index, value)
        packet = reply(plane)
        port = Port(b"garbageLTR", status(1, TAG + 1), b"x" * 9000 + packet[:7],
                    b"", *[packet[i:i+1] for i in range(7, 28)],
                    packet[28:-3], packet[-3:-1], packet[-1:] + status(2))
        raw, summary = reader.fetch(port)
        self.assertEqual(port.writes, [b"LTQ1\x01\x62\x3a\xf0"])
        self.assertIn(8192, port.reads)
        self.assertEqual(raw, plane)
        self.assertEqual(summary, dict(device_monotonic_ms=STAMP, width=160, height=120,
                                       min_c=-10.25, min_xy=[159, 0], max_c=3000, max_xy=[159, 119],
                                       mean_c=(19197 * 25.5 - 20.5 + 3000) / 19200))

    def test_short_write_and_missing_reply(self):
        for written in (0, 7):
            port = Port(reply(), written=written)
            with self.assertRaisesRegex(ValueError, "未完整发送"):
                reader.fetch(port)
            self.assertEqual(len(port.writes), 1)
            self.assertEqual(port.reads, [])
        with self.assertRaisesRegex(ValueError, "超时"):
            reader.fetch(Port(reply(tag=TAG - 1), reply()[:-1]))

    def test_status(self):
        for code, reason in [(1, "相机忙"), (2, "未获得"), (3, "无效的状态包")]:
            with self.assertRaisesRegex(ValueError, reason):
                reader.fetch(Port(status(code)))
        corrupt = bytearray(status(1))
        corrupt[8] = 2
        with self.assertRaisesRegex(ValueError, "校验失败"):
            reader.fetch(Port(corrupt))
        for malformed in [reply(state=1), reply(b"", state=2, width=0, height=0),
                          reply(b"", state=1, stamp=0)]:
            with self.assertRaisesRegex(ValueError, "无效的状态包"):
                reader.decode(malformed, TAG)

    def test_header_length_and_crc(self):
        good = reply()
        for invalid in (b"", good[:31], good[:-1], good + b"x", b"XXXX" + good[4:],
                        reply(tag=TAG - 1)):
            with self.assertRaises(ValueError):
                reader.decode(invalid, TAG)
        for pos in (12, 28, -1):
            corrupt = bytearray(good)
            corrupt[pos] ^= 1
            with self.assertRaisesRegex(ValueError, "校验失败"):
                reader.fetch(Port(corrupt))
        for size in (1, len(PLANE) - 4, 0xffffffff):
            port = Port(good[:24] + struct.pack("<I", size))
            with self.assertRaisesRegex(ValueError, "长度错误"):
                reader.fetch(port)
            self.assertEqual(port.reads, [28])

    def test_invalid_plane(self):
        for invalid in (reply(stamp=0), reply(width=120, height=160), reply(PLANE[:-4])):
            with self.assertRaisesRegex(ValueError, "尺寸或时间"):
                reader.decode(invalid, TAG)
        for value in (float("nan"), float("inf"), -float("inf"), -274, 3001):
            packet = reply(PLANE[:-4] + struct.pack("<f", value))
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, "无效温度值"):
                reader.decode(packet, TAG)

    def test_cli_writes_new_raw_only(self):
        serial = mock.Mock()
        serial.Serial.side_effect = lambda *args, **kwargs: nullcontext(Port(reply()))
        output = io.StringIO()
        with tempfile.TemporaryDirectory() as folder, mock.patch.dict(sys.modules, {"serial": serial}):
            path = Path(folder) / "frame.raw"
            with mock.patch.object(sys, "argv", ["reader", "test", "--output", str(path) + ".txt"]), \
                    redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                reader.main()
            serial.Serial.assert_not_called()
            with mock.patch.object(sys, "argv", ["reader", "test", "--output", str(path)]), \
                    redirect_stdout(output):
                reader.main()
                serial.Serial.assert_called_once_with("test", 115200, timeout=0.1, write_timeout=1)
                self.assertEqual(json.loads(output.getvalue())["mean_c"], 25.5)
                self.assertEqual(path.read_bytes(), PLANE)
                path.write_bytes(b"keep")
                with self.assertRaises(FileExistsError):
                    reader.main()
                self.assertEqual(path.read_bytes(), b"keep")


if __name__ == "__main__":
    unittest.main()
