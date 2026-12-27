"""Exercise the read-only CLI with in-memory CSV and RAW streams."""

import contextlib
import io
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import patch

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import check_export


CSV = Path("DCIM/ThermalCSV/CAP00218-0001.csv")
HEAD = "source_id,reference_id,x,y,current_c,reference_c,current_minus_ref_c\r\n"
ROWS = ["CAP00218,,2,1,-3,,", "CAP00218,,3,1,4,,", "CAP00218,,2,2,4,,", "CAP00218,,3,2,3,,"]
BODY = HEAD + "\r\n".join(ROWS) + "\r\n"
RAW = bytearray(76800)
struct.pack_into("<2f", RAW, (160 + 2) * 4, -3, 4)
struct.pack_into("<2f", RAW, (320 + 2) * 4, 4, 3)


class CheckExportTest(unittest.TestCase):
    def check(self, body=BODY, raw=RAW, reference=None, flags=(), ok=False, folder="DCIM"):
        def read(path, mode, **kwargs):
            if path == CSV:
                self.assertEqual(mode, "r")
                return io.StringIO(body)
            self.assertEqual(mode, "rb")
            if path == Path(folder) / "CAP00218.raw":
                return io.BytesIO(raw)
            if path == Path(folder) / "CAP00173.raw" and reference is not None:
                return io.BytesIO(reference)
            raise FileNotFoundError(path)

        output = io.StringIO()
        with patch.object(Path, "open", read), contextlib.redirect_stdout(output), \
                contextlib.redirect_stderr(output):
            code = check_export.main([str(CSV)] + list(flags))
        self.assertEqual(code, 0 if ok else 1, output.getvalue())
        self.assertIn("核验通过" if ok else "核验失败", output.getvalue())
        return output.getvalue()

    def test_single_and_first_tied_hotspot(self):
        text = self.check(ok=True, flags=("--roi", "2", "1", "2", "2"))
        for expected in ("4 点", "-3 至 4 °C", "热点 (3, 1)", "均值 2 °C"):
            self.assertIn(expected, text)
        self.assertNotIn("温差", text)

    def test_float32_difference_before_rounding_and_custom_album(self):
        # Little-endian 0.1f and 0.2f at the last pixel.
        a = bytes(76796) + bytes.fromhex("cdcccc3d")
        b = bytes(76796) + bytes.fromhex("cdcc4c3e")
        line = HEAD + "CAP00218,CAP00173,159,119,0.100000001,0.200000003,-0.100000001\n"
        text = self.check(line, a, b, ("--album", "照片 样例"), True, "照片 样例")
        self.assertIn("平均温差（当前减参考） -0.1 °C", text)
        self.check(line, a)  # Missing reference.
        for bad in ("0.1", "0.100000002", "NaN", "inf", "1e999"):
            self.check(line.replace("119,0.100000001", "119," + bad), a, b)
        self.check(line.replace("-0.100000001", "-0.100000002"), a, b)
        self.check(line.replace("0.200000003", ""), a, b)

    def test_registration_coordinates_and_referenced_pixels(self):
        aligned = (HEAD.rstrip() + ",reference_x,reference_y\n" +
                   "CAP00218,CAP00173,2,1,-3,4,-7,1,2\n" +
                   "CAP00218,CAP00173,3,1,4,12,-8,2,2\n")
        ref = bytearray(76800)
        struct.pack_into("<2f", ref, (320 + 1) * 4, 4, 12)
        output = self.check(aligned, RAW, ref, ("--offset", "-1", "1"), True)
        for text in ("X -1  Y +1", "热点 (2, 2)", "温差（当前减参考） -7.5"):
            self.assertIn(text, output)
        for change in ("-8,3,2", "-8,160,2", "-8,2,120", "-8,2", "-8,2.0,2", "-7,2,2"):
            self.check(aligned.replace("-8,2,2", change), RAW, ref)
        self.check(aligned.replace(",CAP00173,", ",,"), RAW, ref)
        self.check(aligned, RAW, ref, ("--offset", "1", "-1"))
        self.check(flags=("--offset", "0", "0"))
        self.check(aligned.replace("-7,1,2", "-7,20,2"), RAW, ref)

    def test_roi_detects_whole_row_truncation(self):
        half = HEAD + "\n".join(ROWS[:2])
        self.assertIn("--roi", self.check(half, ok=True))
        self.check(half, flags=("--roi", "2", "1", "2", "2"))
        self.check(flags=("--roi", "2", "1", "0", "2"))

    def test_full_frame(self):
        data = HEAD + "".join(f"CAP00218,,{x},{y},0,,\n" for y in range(120) for x in range(160))
        result = self.check(data, bytes(76800), ok=True)
        self.assertIn("ROI 0 0 160 120，共 19200 点", result)
        self.assertIn("热点 (0, 0)", result)

    def test_bad_rectangles_and_order(self):
        for indexes in ((0, 1, 2), (0, 0, 2, 3), (1, 0, 2, 3), (0, 2, 1, 3), (0, 3)):
            self.check(HEAD + "\n".join(ROWS[i] for i in indexes))
        for coord in ("-1,0", "160,0", "0,120", "0.5,0", "a,0"):
            self.check(HEAD + f"CAP00218,,{coord},0,,")

    def test_schema_and_photo_ids(self):
        for text in ("", HEAD, BODY.replace("current_c", "value"), BODY + "\n", HEAD + '"bad',
                     BODY.replace("CAP00218", "CAP00001"), BODY.replace("CAP00218", "CAP0218"),
                     BODY.replace("CAP00218", "CAP00001", 1), BODY.replace("CAP00218,,", "CAP00218,CAP00218,"),
                     BODY.replace("-3,,", "-3,0,"), BODY.replace("-3,,", "-3,,0"), BODY.replace("-3,,", "-3,")):
            self.check(text)
        self.check(BODY.replace(ROWS[-1], ROWS[-1].replace("CAP00218", "CAP00001")))

    def test_entire_raw_plane_must_be_valid(self):
        self.check(raw=RAW[:-1])
        self.check(raw=RAW + b"x")
        for value in (float("nan"), float("inf"), float("-inf"), -273.16, 3000.001):
            self.check(raw=RAW[:-4] + struct.pack("<f", value))
        self.check(raw=RAW[:-8] + struct.pack("<ff", -273.15, 3000), ok=True)


if __name__ == "__main__":
    unittest.main()
