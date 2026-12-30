"""A synthetic Phoenix table and a shell sandbox. No card or firmware needed."""
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import build_uvc_module as driver  # noqa: E402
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


def stock_tree(root):
    init = root / "etc/init.d"
    init.mkdir(parents=True)
    (init / "rc.modules").write_bytes(b"insmod xr829.ko\ninsmod gt9xxnew_ts.ko\n")
    (init / "rc.final").write_bytes(b"/mnt/UDISK/thermalcamera.sh\n")
    lib = root / "lib/modules/5.4.61"
    lib.mkdir(parents=True)
    (lib / "gt9xxnew_ts.ko").write_bytes(b"touchscreen")
    return init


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

    def test_unknown_kernel_and_source(self):
        # Never infer the export table from a matching version string alone.
        with self.assertRaisesRegex(ValueError, "unknown kernel layout"):
            driver.exports(b"Linux version 5.4.61")
        with mock.patch.object(image, "kernel_and_config", return_value=(b"", b"CONFIG_SMP=y\n")):
            with self.assertRaisesRegex(ValueError, "unsupported kernel features"):
                image.kernel_config(b"", [])
        with tempfile.TemporaryDirectory() as name:
            path = Path(name) / "unknown.img"
            path.write_bytes(container())
            with mock.patch.object(image, "IMAGE_BYTES", path.stat().st_size):
                with self.assertRaisesRegex(ValueError, "unsupported source"):
                    image.read_source(path)

    def test_optional_module_overlay(self):
        script = (image.SCRIPTS / "rc.modules").read_bytes()
        for module in (None, b"test driver"):
            with self.subTest(usb=bool(module)), tempfile.TemporaryDirectory() as name:
                tree = Path(name)
                init = stock_tree(tree)
                original = (init / "rc.modules").read_bytes()
                before = image.inventory(tree)
                with mock.patch.object(image, "UVC_SHA256", image.sha(b"test driver")):
                    changed = image.overlay(tree, module)
                expected = {"etc/init.d/rc.modules", "etc/init.d/rc.modules.stock"}
                path = tree / image.UVC_PATH
                if module:
                    expected.add(image.UVC_PATH)
                    self.assertEqual(path.read_bytes(), module)
                    self.assertEqual(path.stat().st_mode & 0o777, 0o644)
                else:
                    self.assertFalse(path.exists())
                self.assertEqual(changed, expected)
                after = image.inventory(tree)
                self.assertEqual({p for p in set(before) | set(after) if before.get(p) != after.get(p)},
                                 expected)
                self.assertEqual((init / "rc.modules.stock").read_bytes(), original)
                self.assertEqual((init / "rc.modules").read_bytes(),
                                 image.uvc_startup(script) if module else script)

    def test_reject_invalid_module_or_startup(self):
        with tempfile.TemporaryDirectory() as name:
            tree = Path(name)
            stock_tree(tree)
            with self.assertRaisesRegex(ValueError, "unverified UVC module"):
                image.overlay(tree, b"wrong module")
            self.assertFalse((tree / image.UVC_PATH).exists())
        with tempfile.TemporaryDirectory() as name:
            tree = Path(name)
            stock_tree(tree)
            path = tree / image.UVC_PATH
            path.write_bytes(b"original")
            with mock.patch.object(image, "UVC_SHA256", image.sha(b"new")):
                with self.assertRaises(FileExistsError):
                    image.overlay(tree, b"new")
            self.assertEqual(path.read_bytes(), b"original")
        script = (image.SCRIPTS / "rc.modules").read_bytes()
        for unknown in (b"", script + script):
            with self.assertRaisesRegex(ValueError, "unknown module startup policy"):
                image.uvc_startup(unknown)

    def test_oversized_module_stops_before_rebuild(self):
        with tempfile.TemporaryDirectory() as name:
            module = Path(name) / "bad.ko"
            module.write_bytes(bytes(128 * 1024 + 1))
            output = Path(name) / "output.img"
            argv = ["image", "test.img", "--output", str(output), "--uvc-module", str(module)]
            with mock.patch.object(sys, "argv", argv), \
                    mock.patch.object(image, "read_source", return_value=container()), \
                    mock.patch.object(image, "kernel_config", return_value={}), \
                    mock.patch.object(image, "rebuild") as rebuild:
                with self.assertRaisesRegex(ValueError, "invalid module"):
                    image.main()
                rebuild.assert_not_called()
                self.assertFalse(output.exists())

    def test_boot_policy(self):
        for usb in (False, True):
            with self.subTest(usb=usb):
                self.check_boot_policy(usb)

    def check_boot_policy(self, usb):
        with tempfile.TemporaryDirectory() as name:
            base = Path(name)
            # Every external action is replaced by a local recording stub.
            script = (image.SCRIPTS / "rc.modules").read_bytes()
            script = (image.uvc_startup(script) if usb else script).decode()
            script = script.replace("/mnt/UDISK/", "./").replace("/etc/init.d/", "./")
            script = script.replace("/sbin/insmod", "mock_insmod")
            self.assertNotIn("/sys/", script)
            self.assertNotIn("wpa_supplicant", script)
            (base / "rc.modules.stock").write_text("echo stock\n")
            (base / "launch").write_text('fw_printenv() { echo "$BOOT"; }\n'
                                        'mock_insmod() { echo "load $1"; [ "$1" != "$FAIL" ]; }\n' + script)

            def result(boot="boot", fail=""):
                proc = subprocess.run([shutil.which("sh"), "launch"], cwd=name, text=True, check=True,
                                      capture_output=True, env=dict(PATH=name, BOOT=boot, FAIL=fail))
                return proc.stdout.strip(), proc.stderr.strip()

            self.assertEqual(result(), ("stock", ""))
            (base / "LiThermal").touch()
            self.assertEqual(result(), ("stock", ""))
            (base / "thermalcamera.sh").touch()
            loads = "load /lib/modules/5.4.61/gt9xxnew_ts.ko"
            if usb:
                loads += "\nload /" + image.UVC_PATH
                self.assertEqual(result(fail="/" + image.UVC_PATH),
                                 (loads, "LiThermal USB camera unavailable"))
            self.assertEqual(result(), (loads, ""))
            self.assertEqual(result("recovery"), ("", ""))
            self.assertEqual(result(""), ("", ""))
            (base / "LiThermal").unlink()
            self.assertEqual(result(), ("stock", ""))
            (base / "LiThermal").touch()
            (base / "LiThermal.stock").touch()
            self.assertEqual(result(), ("stock", ""))


if __name__ == "__main__":
    unittest.main()
