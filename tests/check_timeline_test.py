"""Offline tests for the LiThermal recording verifier, using temporary clips only."""

import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import check_timeline as tool


HEADER = (b"frame,elapsed_ms,frame_bytes,video_end,frame_crc32,sample_seq,age_ms,status,"
          b"max_c,min_c,mean_c,max_x,max_y,min_x,min_y\r\n")
JPEG = b"\xff\xd8test frame\xff\xd9"
VALUES = ["28.500000", "-1.200000", "0.000000", "0.000000", "1.000000", "1.000000", "0.000000"]


def row(frame, elapsed, seq="", age="", status="missing", values=None, packet=JPEG):
    if values is None:
        values = VALUES if status == "valid" else [""] * 7
    return list(map(str, [frame, elapsed, len(packet), len(packet) * (frame + 1),
                          zlib.crc32(packet), seq, age, status])) + values


def encode(rows):
    return HEADER + b"".join((",".join(fields) + "\r\n").encode("ascii") for fields in rows)


class TimelineTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.log = Path(temp.name) / "CAP00218.t.csv"
        self.video = self.log.with_name("CAP00218.mjpeg")
        self.html = self.log.with_name("测温 报告.html")
        self.rows = [
            row(0, 0),
            row(1, 40, 17, 80, "valid"),  # The sample may precede the first frame.
            row(2, 80, 17, 120, "valid"),
            row(3, 120, 18, 10, "frozen"),
            row(4, 610, 18, 500, "stale"),
            row(5, 610, 19, 0, "stale"),  # A fresh failure has no temperature.
            row(6, 650, 16, 10, "valid", ["42.500000", "-10.000000"] + VALUES[2:]),
        ]
        self.save(self.rows)

    def save(self, rows):
        self.log.write_bytes(encode(rows))
        self.video.write_bytes(JPEG * len(rows))

    def cli(self, *options, code=0):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            actual = tool.main([str(self.log)] + list(map(str, options)))
        self.assertEqual(actual, code, out.getvalue())
        return out.getvalue()

    def test_summary_and_samples(self):
        text = self.cli()
        for phrase in ("核验通过", "7 帧", "0.650 秒", "有效 3 帧", "42.9%", "独立有效样本 2 条",
                       "缺失 1 帧", "冻结 1 帧", "失效 2 帧", "最长 3 帧", "最低 -10 °C", "最高 42.5 °C"):
            self.assertIn(phrase, text)
        self.assertFalse(self.html.exists())
        self.assertEqual(self.log.read_bytes(), encode(self.rows))
        self.assertEqual(self.video.read_bytes(), JPEG * len(self.rows))
        self.assertEqual(tool.verify(self.log).bins, [])

    def test_limits_and_age_out(self):
        self.save([row(0, 0, 2**32 - 1, 499, "valid", ["3000.000000", "-273.150000"] + VALUES[2:]),
                   row(1, 1, 2**32 - 1, 500, "stale"),
                   row(2, 10001, 1, 499, "frozen")])
        self.assertIn("最低 -273.15 °C，最高 3000 °C", self.cli())
        self.save([row(0, 0)])
        self.assertIn("无有效测温值", self.cli("--html", self.html))
        self.assertIn("没有有效测温值", self.html.read_text(encoding="utf-8"))

    def test_non_numeric_overflow_order_and_status(self):
        edits = [
            (0, 0, "1"), (0, 1, "1"), (1, 0, "0"), (1, 0, "02"), (2, 1, "39"),
            (2, 1, "10041"), (1, 2, "0"), (1, 2, str(1024 * 1024 + 1)),
            (0, 3, "1"), (2, 3, "4294967296"), (0, 4, "0xffffffff"), (0, 4, str(2**32)),
            (0, 5, "1"), (0, 6, "0"), (1, 5, "0"), (1, 5, str(2**32)),
            (1, 6, "500"), (1, 6, "-1"), (1, 7, "unknown"), (2, 6, "119"),
            (2, 8, "29.000000"), (3, 6, "500"), (3, 5, ""), (4, 6, ""),
            (5, 6, str(2**64)), (6, 8, "+23.000000"), (6, 9, "-273.150001"),
            (6, 8, "3000.000001"), (6, 10, "-10.100000"), (6, 10, "42.500001"),
            (6, 9, "NaN"), (6, 10, "inf"), (6, 10, "0.00"), (6, 11, "1.000001"),
            (6, 12, "-0.000001"), (6, 13, "1e-1"), (6, 14, ""),
        ]
        edits += [(i, col, "0.000000") for i in (0, 3, 4) for col in range(8, 15)]
        for i, col, value in edits:
            with self.subTest(row=i, col=col, value=value):
                rows = [fields[:] for fields in self.rows]
                rows[i][col] = value
                self.log.write_bytes(encode(rows))
                with self.assertRaisesRegex(ValueError, f"第 {i+2} 行"):
                    tool.verify(self.log)

    def test_strict_header_and_lines(self):
        body = encode(self.rows)
        for bad in (b"", HEADER, body.replace(b"frame_crc32", b"crc"), body.replace(b"\r\n", b"\n"),
                    body[:-1], body + b"\r\n", body.replace(b",missing,", b",missing,,"),
                    body.replace(b"valid", b"val\x00id"), HEADER + b"x" * 20000 + b"\r\n"):
            self.log.write_bytes(bad)
            with self.assertRaises(ValueError):
                tool.verify(self.log)
        with self.assertRaises(ValueError):
            tool.verify(self.video)

    def test_video_bytes_and_crc(self):
        original = self.video.read_bytes()
        for bad, reason in ((original[:-1], "截断"), (original + b"x", "尾部"),
                            (original[:3] + b"X" + original[4:], "CRC32"), (b"no" + original[2:], "标记")):
            self.video.write_bytes(bad)
            self.assertIn(reason, self.cli("--html", self.html, code=1))
            self.assertFalse(self.html.exists())
        self.video.unlink()
        self.assertIn("核验失败", self.cli(code=1))

    def test_frame_and_checksum_across_read_boundaries(self):
        for size in (65537, 1024 * 1024):
            packet = b"\xff\xd8" + b"A" * (size - 4) + b"\xff\xd9"
            self.log.write_bytes(encode([row(0, 0, packet=packet)]))
            self.video.write_bytes(packet)
            self.assertEqual(tool.verify(self.log).size, size)
        # Recomputing a single CRC for two valid JPEGs must not hide a
        # missing row, even if their boundary falls across two reads.
        packet = b"\xff\xd8" + b"A" * 65532 + b"\xff\xd9" + JPEG
        self.log.write_bytes(encode([row(0, 0, packet=packet)]))
        self.video.write_bytes(packet)
        self.assertIn("多个 MJPEG 帧", self.cli(code=1))

    def test_capture_changed_during_verification(self):
        def append_while_reading(data, checksum):
            if self.video.stat().st_size == len(JPEG) * len(self.rows):
                with self.video.open("ab") as video:
                    video.write(JPEG)
            return zlib.crc32(data, checksum)

        with patch.object(tool.binascii, "crc32", append_while_reading):
            self.assertIn("核验失败", self.cli("--html", self.html, code=1))
        self.assertFalse(self.html.exists())

    def test_report_safe_and_exclusive(self):
        self.assertIn("趋势图已保存", self.cli("--html", self.html))
        original = self.html.read_text(encoding="utf-8")
        for phrase in ("<svg", "测温空档", "有效帧占比", "42.9%", "有效 0/", "独立有效样本"):
            self.assertIn(phrase, original)
        for phrase in ("<script", "http://", "https://", "src=", "href="):
            self.assertNotIn(phrase, original)
        self.assertIn("未覆盖", self.cli("--html", self.html, code=1))
        self.assertEqual(self.html.read_text(encoding="utf-8"), original)
        self.assertIn("未覆盖", self.cli("--html", self.video, code=1))
        self.assertEqual(self.video.read_bytes(), JPEG * len(self.rows))
        escaped = tool.report(Path("<script>.t.csv"), tool.verify(self.log, True))
        self.assertIn("&lt;script&gt;", escaped)
        self.assertNotIn("<script>", escaped)

    def test_bounded_reads_and_long_clip(self):
        class Guard(io.BytesIO):
            def read(self, n=-1):
                if not 0 <= n <= 65536:
                    raise AssertionError("unbounded video read")
                return super().read(n)

            def readline(self, n=-1):
                if not 0 <= n <= 256:
                    raise AssertionError("unbounded CSV read")
                return super().readline(n)

        count = 5000
        rows = [row(i, i * 40, i + 1, 0, "valid", VALUES[:2] + ["7.250000"] + VALUES[3:])
                if i % 11 else row(i, i * 40) for i in range(count)]
        with patch.object(tool, "source", side_effect=[Guard(encode(rows)), Guard(JPEG * count)]):
            result = tool.verify(self.log, True)
        self.assertLessEqual(len(result.bins), 160)
        self.assertEqual(sum(b.frames for b in result.bins), count)
        self.assertEqual(sum(b.valid for b in result.bins), result.samples)
        self.assertEqual(sum(b.total for b in result.bins), result.overall.total)
        self.assertEqual(result.overall.total, 7250000 * result.overall.valid)
        self.assertLess(len(tool.report(self.log, result)), 100000)


if __name__ == "__main__":
    unittest.main()
