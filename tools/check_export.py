#!/usr/bin/env python3
"""只读核验 LiThermal 导出的 CSV 与原始测温照片。坐标从左上角 (0, 0) 开始。"""

import argparse
import csv
from decimal import Decimal
import math
from pathlib import Path
import re
import struct
import sys


WIDTH, HEIGHT = 160, 120
PLANE = struct.Struct("<%df" % (WIDTH * HEIGHT))
HEADER = "source_id,reference_id,x,y,current_c,reference_c,current_minus_ref_c".split(",")
CAP = re.compile(r"CAP[0-9]{5}")
NUMBER = re.compile(r"[+-]?[0-9]+(?:\.[0-9]+)?(?:[eE][+-]?[0-9]{1,3})?")


def load(album, name):
    if not CAP.fullmatch(name):
        raise ValueError("照片编号必须是 CAP 和五位数字")
    with (album / (name + ".raw")).open("rb") as file:
        data = file.read(PLANE.size + 1)
    if len(data) != PLANE.size:
        raise ValueError(f"{name}.raw 应为 {PLANE.size} 字节")
    values = PLANE.unpack(data)
    if not all(-273.15 <= v <= 3000 for v in values):
        raise ValueError(f"{name}.raw 含有非有限或越界温度")
    return values


def verify(path, album, roi):
    points = []
    with path.open("r", encoding="utf-8-sig", newline="") as file:
        rows = csv.reader(file, strict=True)
        if next(rows, None) != HEADER:
            raise ValueError("CSV 表头与导出格式不符")
        for line, row in enumerate(rows, 2):
            if len(row) != len(HEADER) or len(points) >= WIDTH * HEIGHT:
                raise ValueError(f"第 {line} 行列数错误或数据过多")
            if not points:
                source, ref = row[:2]
                prefix = path.stem.partition("-")[0]
                if CAP.fullmatch(prefix) and prefix != source:
                    raise ValueError("文件名与照片编号不一致")
                if ref == source:
                    raise ValueError("参考照片与当前照片编号相同")
                current = load(album, source)
                baseline = load(album, ref) if ref else None
            if row[:2] != [source, ref]:
                raise ValueError(f"第 {line} 行照片编号发生变化")
            if not all(re.fullmatch(r"[0-9]{1,3}", s) for s in row[2:4]):
                raise ValueError(f"第 {line} 行坐标格式错误")
            x, y = map(int, row[2:4])
            if x >= WIDTH or y >= HEIGHT:
                raise ValueError(f"第 {line} 行坐标越界")
            i = y * WIDTH + x
            points.append(i)
            expected = [current[i]]
            if baseline is not None:
                # The exporter subtracts the original samples before rounding.
                expected.extend([baseline[i], current[i] - baseline[i]])
            elif row[5:] != ["", ""]:
                raise ValueError(f"第 {line} 行无参考照片时参考温度和温差必须留空")
            for col, value in enumerate(expected, 4):
                text = row[col]
                if not NUMBER.fullmatch(text) or Decimal(text) != Decimal(format(value, ".9g")):
                    raise ValueError(f"第 {line} 行 {HEADER[col]} 与 RAW 不符，应为 {value:.9g}")

    if not points:
        raise ValueError("CSV 没有测温数据")
    y, x = divmod(points[0], WIDTH)
    end_y, end_x = divmod(points[-1], WIDTH)
    w, h = end_x - x + 1, end_y - y + 1
    if w <= 0 or h <= 0 or len(points) != w * h or any(
            p != (y + n // w) * WIDTH + x + n % w for n, p in enumerate(points)):
        raise ValueError("测温点未按行从左到右完整覆盖矩形")
    if roi is not None and tuple(roi) != (x, y, w, h):
        raise ValueError(f"实际矩形 {x} {y} {w} {h} 与 --roi 不符")

    print(f"核验通过  ROI {x} {y} {w} {h}，共 {len(points)} 点")
    for name, values in ((source, current), (ref, baseline)):
        if values is None:
            continue
        hot = max(points, key=values.__getitem__)
        low = min(values[i] for i in points)
        mean = math.fsum(values[i] for i in points) / len(points)
        print(f"{name}  {low:.6g} 至 {values[hot]:.6g} °C，热点 ({hot % WIDTH}, {hot // WIDTH})，均值 {mean:.6g} °C")
    if baseline is not None:
        delta = math.fsum(current[i] - baseline[i] for i in points) / len(points)
        print(f"平均温差（当前减参考） {delta:+.6g} °C")
    if roi is None:
        print("矩形由 CSV 推算。核对是否缺少整行请指定 --roi。")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path, help="设备导出的 CSV 文件")
    parser.add_argument("--album", type=Path, metavar="PATH", help="RAW 所在目录，默认是 CSV 所在目录的上一级")
    parser.add_argument("--roi", type=int, nargs=4, metavar=("X", "Y", "W", "H"), help="已知矩形的左上坐标、宽和高")
    args = parser.parse_args(argv)
    try:
        verify(args.csv, args.album or args.csv.parent.parent, args.roi)
    except (OSError, ValueError, csv.Error) as error:
        print(f"核验失败  {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8")
    sys.exit(main())
