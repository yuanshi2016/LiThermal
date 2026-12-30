"""A synthetic Phoenix table and a shell sandbox. No card or firmware needed."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import tina_image as image  # noqa: E402


def container():
    raw = bytearray(1024 * 73)
    raw[:8] = b"IMAGEWTY"
    struct.pack_into("<Q", raw, 24, len(raw))
    struct.pack_into("<III", raw, 0x38, 1024, 36, 1024)
    parts = ["slot%02d" % i for i in range(26)]
    for part in ("boot-resource", "env", "env", "boot", "rootfs"):
        parts.extend([part + ".fex", "V" + part + ".fex"])
    for i, part in enumerate(parts):
        pos = 1024 * (i+1)
        offset = 1024 * (i+37)
        checksum = part.startswith("V")
        raw[pos+36:pos+36+len(part)] = part.encode("ascii")
        struct.pack_into("<QQQ", raw, pos+0x124, 1024, 4 if checksum else 1024, offset)
        if checksum:
            struct.pack_into("<I", raw, offset, image.word_sum(raw[offset-1024:offset]))
        else:
            struct.pack_into("<I", raw, offset, 0xffffffff-i)
    return bytes(raw)


class Tina(unittest.TestCase):
    def test_preserve_other_partitions(self):
        raw = container()
        parts = image.index(raw)
        new = image.replace_root(raw, parts, b"hsqs" + b"\xff" * 92)
        self.assertEqual(new[:parts[34][1]], raw[:parts[34][1]])
        self.assertEqual(new[parts[35][1]+4:], raw[parts[35][1]+4:])
        self.assertEqual(parts, image.index(new))
        self.assertEqual(new[parts[34][1]+96:parts[35][1]], bytes(928))
        self.assertEqual(image.word_sum(b"\xff" * 8), 0xfffffffe)
        for invalid in (b"not squashfs", b"hsqs" + bytes(1021)):
            with self.assertRaises(ValueError):
                image.replace_root(raw, parts, invalid)

    def test_reject_damaged_table(self):
        raw = container()
        for offset in [0, 24, 0x38, 1024+0x134, len(raw)-1024, len(raw)-4096]:
            copy = bytearray(raw)
            copy[offset] ^= 1
            with self.assertRaises(ValueError):
                image.index(copy)

    def test_write_new_only(self):
        with tempfile.TemporaryDirectory() as name:
            path = Path(name) / "new.img"
            image.write_new(path, b"first")
            with self.assertRaises(FileExistsError):
                image.write_new(path, b"second")
            self.assertEqual(path.read_bytes(), b"first")
            with self.assertRaises(ValueError):
                image.read_source(path)
            with self.assertRaises(ValueError):
                image.write_new(path.with_suffix(".other"), b"bad")

    def test_boot_policy(self):
        with tempfile.TemporaryDirectory() as name:
            base = Path(name)
            # Every external action is replaced by a local recording stub.
            script = (image.SCRIPTS / "rc.modules").read_text()
            script = script.replace("/mnt/UDISK/", "./").replace("/etc/init.d/", "./")
            script = script.replace("/sbin/insmod", "mock_insmod")
            self.assertNotIn("/sys/", script)
            self.assertNotIn("wpa_supplicant", script)
            (base / "rc.modules.stock").write_text("echo stock\n")
            (base / "launch").write_text('fw_printenv() { echo "$BOOT"; }\n'
                                        'mock_insmod() { echo "load $1"; }\n' + script)
            def result(boot="boot"):
                return subprocess.check_output(["sh", "launch"], cwd=name, text=True,
                                               env=dict(os.environ, BOOT=boot)).strip()
            self.assertEqual(result(), "stock")
            (base / "LiThermal").touch()
            self.assertEqual(result(), "stock")
            (base / "thermalcamera.sh").touch()
            self.assertEqual(result(), "load /lib/modules/5.4.61/gt9xxnew_ts.ko")
            self.assertEqual(result("recovery"), "")
            (base / "LiThermal.stock").touch()
            self.assertEqual(result(), "stock")


if __name__ == "__main__":
    unittest.main()
