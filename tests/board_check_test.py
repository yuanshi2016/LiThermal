"""Run with python -B tests/board_check_test.py. No real ADB calls."""

import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import unittest
from unittest import mock

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import board_check as board


HEADER = "List of devices attached\r\n"
SERIAL = "FICTIONAL_TEST_BOARD_1"
OTHER = "FICTIONAL_TEST_BOARD_2"
DEVICE = SERIAL + " device usb:1-2.1 product:tina model:T113 device:100ask transport_id:8\n"
SECOND = OTHER + " device usb:1-4 model:T113 transport_id:9\n"
NORMAL = """target=armv7l
t113=1
tina=1
project=1
fb0=1
disp=1
g2d=1
ion=1
ttyS3=1
event0=1
event2=1
usb0=1
uvc=1
usb_files=1
bpp=32
mode=U:320x240p-60
libuapi.so=1
librlottie.so.0=1
libavcodec.so.58=1
libavformat.so.58=1
libavutil.so.56=1
libswscale.so.5=1
mounted=1
mount_rw=1
free_kib=1572864
LiThermal=1
thermalcamera.sh=1
BSOD=1
settings.dat=1
DCIM=1
running=1
rss_kib=35428
threads=7
fds=31
done=1
"""


class BoardCheckTest(unittest.TestCase):
    def invoke(self, devices=DEVICE, reply=NORMAL, args=(), as_json=True):
        calls = []

        def fake_adb(argv, **kwargs):
            calls.append(argv)
            self.assertNotIn("ADB_SERVER_SOCKET", kwargs["env"])
            self.assertNotIn("ANDROID_SERIAL", kwargs["env"])
            self.assertFalse(kwargs.get("shell", False))
            self.assertEqual(kwargs["stdin"], subprocess.DEVNULL)
            self.assertEqual(kwargs["stderr"], subprocess.DEVNULL)
            self.assertGreater(kwargs["timeout"], 0)
            self.assertLessEqual(kwargs["timeout"], 10)
            self.assertEqual(argv[0], "mock adb")
            if len(calls) == 1:
                self.assertEqual(argv[1:], ["devices", "-l"])
                response = devices
            else:
                self.assertEqual(len(calls), 2)
                self.assertEqual(argv[-2:], ["shell", board.PROBE])
                self.assertNotIn(SERIAL, argv[-1])
                response = reply
            if isinstance(response, Exception):
                raise response
            if len(calls) == 1:
                response = HEADER + response + "\n"
            return subprocess.CompletedProcess(argv, 0, stdout=response.encode("utf-8"))

        output = io.StringIO()
        flags = ["--adb", "mock adb"] + list(args) + (["--json"] if as_json else [])
        with mock.patch.object(board.subprocess, "run", side_effect=fake_adb), \
                mock.patch.dict(os.environ, {"ADB_SERVER_SOCKET": "tcp:example.invalid:5037",
                                             "ANDROID_SERIAL": OTHER}), \
                contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            code = board.main(flags)
        text = output.getvalue()
        for secret in (SERIAL, OTHER, "SECRET_SENTINEL"):
            self.assertNotIn(secret, text)
        result = json.loads(text) if as_json else text
        if as_json:
            self.assertEqual(code, result["code"])
        return code, result, calls

    def test_no_shell_until_one_local_target(self):
        for devices in ("", SERIAL + " offline usb:2-1", SERIAL + " unauthorized usb:2-4",
                        "emulator-5554 device product:tina model:T113",
                        SERIAL + " device usb:1-2 model:ranchu product:T113",
                        "192.0.2.7:5555 device model:T113", "[::1]:5555 device model:T113",
                        "adb-a-b._adb-tls-connect._tcp. device model:T113",
                        SERIAL + " device usb:2-1 product:panther model:Pixel_7",
                        "test;id device usb:2-3 model:T113", DEVICE + SECOND):
            with self.subTest(devices=devices):
                code, result, calls = self.invoke(devices)
                self.assertEqual((code, len(calls), result["checks"]), (2, 1, {}))

    def test_serial_must_match_unique_local_candidate(self):
        for devices, serial in ((DEVICE, OTHER), (DEVICE + DEVICE, SERIAL),
                                (DEVICE, "SECRET_SENTINEL;id"), ("emulator-5554 device", "emulator-5554")):
            code, _, calls = self.invoke(devices, args=("--serial", serial))
            self.assertEqual((code, len(calls)), (2, 1))
        code, _, calls = self.invoke(DEVICE + SECOND, args=("--serial", OTHER))
        self.assertEqual(code, 0)
        self.assertEqual(calls[1][1:-2], ["-t", "9"])

    def test_windows_untagged_and_legacy_usb_transports(self):
        untagged = SERIAL + " device product:tina model:T113 transport_id:12\n"
        code, _, calls = self.invoke(untagged)
        self.assertEqual((code, calls[1][1:-2]), (0, ["-d"]))
        code, _, calls = self.invoke(untagged + SECOND, args=("--serial", SERIAL))
        self.assertEqual((code, len(calls)), (2, 1))
        code, _, calls = self.invoke(SERIAL + " device usb:1-3")
        self.assertEqual((code, calls[1][1:-2]), (0, ["-s", SERIAL]))

    def test_detected_board_and_metrics(self):
        code, result, calls = self.invoke("emulator-5554 device\n" + DEVICE, NORMAL.replace("\n", "\r\r\n"))
        self.assertEqual((code, len(calls)), (0, 2))
        checks = result["checks"]
        self.assertTrue(all(c["status"] == "ok" for c in checks.values()))
        for name, value in (("free_kib", 1572864), ("rss_kib", 35428), ("threads", 7),
                            ("fds", 31), ("mode", "320x240"), ("bpp", 32)):
            self.assertEqual(checks[name]["value"], value)
        code, text, _ = self.invoke(as_json=False)
        self.assertIn("预检通过", text)
        self.assertIn("RSS KiB 35428", text)
        self.assertIn("librlottie.so.0", text)

    def test_unknown_is_distinct_from_failure(self):
        for before, after, code, key, status in (
                ("ion=1", "ion=unknown", 2, "ion", "unknown"),
                ("g2d=1", "g2d=0", 1, "g2d", "missing"),
                ("librlottie.so.0=1", "librlottie.so.0=0", 1, "librlottie.so.0", "missing"),
                ("mount_rw=1", "mount_rw=0", 1, "mount_rw", "mismatch"),
                ("mount_rw=1\n", "", 0, "mount_rw", "unknown"),
                ("free_kib=1572864", "free_kib=0", 1, "free_kib", "missing"),
                ("bpp=32", "bpp=24", 1, "bpp", "mismatch"),
                ("320x240", "640x480", 1, "mode", "mismatch"),
                ("t113=1", "t113=0", 0, "t113", "unknown"),
                ("BSOD=1", "BSOD=0", 0, "BSOD", "missing"),
                ("settings.dat=1", "settings.dat=0", 0, "settings.dat", "missing"),
                ("rss_kib=35428", "rss_kib=SECRET_SENTINEL", 0, "rss_kib", "unknown")):
            with self.subTest(key=key):
                actual, result, _ = self.invoke(reply=NORMAL.replace(before, after))
                self.assertEqual((actual, result["checks"][key]["status"]), (code, status))

    def test_camera_is_optional_and_does_not_report_identifiers(self):
        for value, status in (("0", "missing"), ("1", "ok"), ("SECRET_SENTINEL", "unknown")):
            reply = NORMAL.replace("uvc=1", f"uvc={value}")
            code, result, _ = self.invoke(reply=reply)
            self.assertEqual(code, 0)
            self.assertEqual(result["checks"]["uvc"]["status"], status)
            self.assertFalse(result["checks"]["uvc"]["required"])
            self.assertEqual(result["checks"]["usb_files"]["status"], "ok")
            self.assertNotIn("SECRET_SENTINEL", str(result))

    def test_optional_probes_may_be_unavailable(self):
        reply = NORMAL.replace("running=1", "running=0").replace("bpp=32\n", "")
        reply = reply.replace("mode=U:320x240p-60\n", "").replace("free_kib=1572864\n", "")
        code, result, _ = self.invoke(reply=reply)
        self.assertEqual(code, 0)
        self.assertNotIn("threads", result["checks"])
        self.assertEqual(result["checks"]["free_kib"]["status"], "unknown")

    def test_no_root_free_space_reported_for_unmounted_udisk(self):
        code, result, _ = self.invoke(reply=NORMAL.replace("mounted=1", "mounted=0"))
        self.assertEqual(code, 1)
        self.assertNotIn("free_kib", result["checks"])
        self.assertNotIn("mount_rw", result["checks"])

    def test_invalid_deadlines_do_not_invoke_adb_or_echo_input(self):
        for value in ("0", "-1", "61", "nan", "inf", "SECRET_SENTINEL"):
            output = io.StringIO()
            with mock.patch.object(board.subprocess, "run") as run, contextlib.redirect_stderr(output):
                with self.assertRaises(SystemExit) as error:
                    board.main(["--serial", SERIAL, "--timeout", value])
            self.assertEqual(error.exception.code, 2)
            run.assert_not_called()
            self.assertNotIn(SERIAL, output.getvalue())
            self.assertNotIn("SECRET_SENTINEL", output.getvalue())

    def test_refused_target_truncated_or_ambiguous_response(self):
        for reply in ("target=other\n", "target=unknown\n", "SECRET_SENTINEL", "",
                      NORMAL.replace("done=1", ""), NORMAL.replace("fb0=1", "fb0=0\nfb0=1"),
                      NORMAL.replace("t113=1\ntina=1", "t113=0\ntina=0")):
            code, result, calls = self.invoke(reply=reply)
            self.assertEqual((code, len(calls), result["checks"]), (2, 2, {}))

    def test_adb_errors_and_shared_deadline(self):
        for failure in (FileNotFoundError("SECRET_SENTINEL"), subprocess.TimeoutExpired(SERIAL, 10),
                        subprocess.CalledProcessError(1, SERIAL, stderr=b"SECRET_SENTINEL")):
            for kw in ({"devices": failure}, {"reply": failure}):
                code, result, _ = self.invoke(**kw)
                self.assertEqual((code, result["checks"]), (3, {}))
        with mock.patch.object(board.time, "monotonic", side_effect=[0, 0.5, 11]):
            code, _, calls = self.invoke()
        self.assertEqual((code, len(calls)), (3, 1))

    def test_probe_is_static_and_read_only(self):
        self.assertLess(len(board.PROBE.encode()), 4000)
        self.assertNotRegex(board.PROBE, r"\b(push|kill|reboot|su|mount|sync|rm|chmod|ifconfig|curl|wget|dd)\b")
        self.assertNotRegex(board.PROBE, r"lithermal-camera|cmdline|environ|/var/log|DCIM/")
        self.assertLess(board.PROBE.index("exit 0"), board.PROBE.index("probe()"))
        if os.name == "posix":
            command = ["busybox", "sh"] if shutil.which("busybox") else ["/bin/sh"]
            subprocess.run(command + ["-n"], input=board.PROBE.encode(), timeout=3, check=True)


if __name__ == "__main__":
    unittest.main()
