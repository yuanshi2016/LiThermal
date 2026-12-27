#!/usr/bin/env python3
"""逐帧核验 LiThermal 的 .t.csv 和同名 .mjpeg，可另存离线测温趋势图。"""

import argparse
import binascii
from contextlib import contextmanager
from dataclasses import dataclass
from html import escape
import os
from pathlib import Path
import re
import stat
import sys


HEADER = (b"frame,elapsed_ms,frame_bytes,video_end,frame_crc32,sample_seq,age_ms,status,"
          b"max_c,min_c,mean_c,max_x,max_y,min_x,min_y\r\n")
MAX_LINE = 256
MAX_FRAME = 1024 * 1024  # VideoRecorder::MaxBytes
MAX_BINS = 160
U32 = 2**32 - 1
DECIMAL = re.compile(rb"-?[0-9]{1,4}\.[0-9]{6}")


@contextmanager
def source(path):
    def identity(info):
        return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns

    before = path.lstat()
    if not stat.S_ISREG(before.st_mode):
        raise ValueError(f"{path.name} 必须是普通文件")
    flags = getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    with open(path, "rb", opener=lambda p, f: os.open(p, f | flags)) as file:
        if identity(os.fstat(file.fileno())) != identity(before):
            raise ValueError(f"{path.name} 已被替换")
        yield file
        if any(identity(s) != identity(before) for s in (os.fstat(file.fileno()), path.lstat())):
            raise ValueError(f"核验期间 {path.name} 发生变化")


def number(raw, limit=2**64 - 1):
    value = int(raw) if raw.isdigit() else -1
    if not 0 <= value <= limit:
        raise ValueError("无符号十进制整数字段格式错误或越界")
    return value


def check_packet(video, size, checksum):
    # The writer uses AV_CRC_32_IEEE_LE with initial and final XOR 0xffffffff.
    # Keep three bytes between reads so even a split JPEG boundary is visible.
    crc, tail = 0, b""
    while size:
        block = video.read(min(size, 65536))
        if not block:
            raise ValueError("录像截断")
        if not tail and not block.startswith(b"\xff\xd8"):
            raise ValueError("MJPEG 帧首标记错误")
        window = tail + block
        if b"\xff\xd9\xff\xd8" in window:
            raise ValueError("单行内出现多个 MJPEG 帧")
        tail = window[-3:]
        crc = binascii.crc32(block, crc)
        size -= len(block)
    if not tail.endswith(b"\xff\xd9"):
        raise ValueError("MJPEG 帧尾标记错误")
    if crc != checksum:
        raise ValueError("十进制 CRC32 与录像帧不符")


def reading(fields, elapsed):
    seq, age, status = fields[5:8]
    values = fields[8:]
    if status == b"missing":
        if seq or age or any(values):
            raise ValueError("缺失样本必须留空序号、年龄和全部测温字段")
        return status, None, None
    if status not in (b"valid", b"frozen", b"stale"):
        raise ValueError("未知测温状态")
    seq, age = number(seq, U32), number(age)
    if not seq:
        raise ValueError("样本序号不能为零")
    # A failed request can produce a new stale sample, even at age zero.
    if status != b"stale" and age >= 500:
        raise ValueError("有效或冻结样本已过期")
    key = (seq, elapsed - age)  # The first sample can predate the first frame.
    if status != b"valid":
        if any(values):
            raise ValueError("冻结或失效样本不能包含测温值或坐标")
        return status, key, None
    if not all(DECIMAL.fullmatch(v) for v in values):
        raise ValueError("测温值及坐标必须保留六位小数")
    # Compare exact millionths, including negative temperatures.
    data = tuple(int(v.replace(b".", b"")) for v in values)
    high, low, mean = data[:3]
    if not -273150000 <= low <= mean <= high <= 3000000000:
        raise ValueError("温度越界或最低、均值、最高的顺序错误")
    if any(not 0 <= v <= 1000000 for v in data[3:]):
        raise ValueError("归一化坐标越界")
    return status, key, data


@dataclass
class Bucket:
    frames: int = 0
    valid: int = 0
    high: int = -273150000
    low: int = 3000000000
    total: int = 0

    def merge(self, other):
        self.frames += other.frames
        self.valid += other.valid
        self.high = max(self.high, other.high)
        self.low = min(self.low, other.low)
        self.total += other.total


class Summary:
    def __init__(self):
        self.duration = self.size = self.samples = 0
        self.count = {b"valid": 0, b"missing": 0, b"frozen": 0, b"stale": 0}
        self.overall = Bucket()
        self.previous = (None, None, None)
        self.gaps = self.run = self.longest = 0
        self.bins = []
        self.width = 1

    def compress(self):
        for i in range(1, len(self.bins), 2):
            self.bins[i - 1].merge(self.bins[i])
        self.bins = self.bins[::2]
        self.width *= 2

    def add(self, elapsed, sample, chart):
        status, key, data = sample
        old_status, old_key, old_data = self.previous
        if key and old_key and key[0] == old_key[0]:
            if key != old_key or (status != b"stale" and (old_status != status or old_data != data)):
                raise ValueError("同一序号的采样时间、状态或测温值不一致")
        if key:
            self.previous = sample
        self.count[status] += 1
        if data:
            self.samples += key != old_key
            self.run = 0
            point = Bucket(1, 1, data[0], data[1], data[2])
        else:
            self.gaps += self.run == 0
            self.run += 1
            self.longest = max(self.longest, self.run)
            point = Bucket(1)
        self.overall.merge(point)
        self.duration = elapsed
        if chart:
            # Merge neighbouring time bins as the clip grows. No second pass.
            while elapsed >= self.width * MAX_BINS:
                self.compress()
            index = elapsed // self.width
            while len(self.bins) <= index:
                self.bins.append(Bucket())
            self.bins[index].merge(point)

    @property
    def coverage(self):
        value = f"{self.overall.valid / self.overall.frames:.1%}"
        if value == "100.0%" and self.overall.valid < self.overall.frames:
            return "超过 99.9%"
        if value == "0.0%" and self.overall.valid:
            return "不足 0.1%"
        return value

    @property
    def extremes(self):
        if not self.overall.valid:
            return "无有效测温值"
        return f"最低 {degrees(self.overall.low)} °C，最高 {degrees(self.overall.high)} °C"


def degrees(value):
    return f"{value / 1000000:.6f}".rstrip("0").rstrip(".")


def verify(path, chart=False):
    if not path.name.endswith(".t.csv") or len(path.name) <= 6:
        raise ValueError("请选择录像旁的 .t.csv 文件")
    video_path = path.with_name(path.name[:-6] + ".mjpeg")
    result = Summary()
    with source(path) as log, source(video_path) as video:
        if log.readline(MAX_LINE) != HEADER:
            raise ValueError("CSV 表头或换行格式与设备输出不符")
        while True:
            raw = log.readline(MAX_LINE)
            if not raw:
                break
            try:
                if len(raw) >= MAX_LINE or not raw.endswith(b"\r\n"):
                    raise ValueError("行过长或缺少 CRLF 行尾")
                fields = raw[:-2].split(b",")
                if len(fields) != 15:
                    raise ValueError("应有 15 列")
                frame, elapsed, size, end = map(number, fields[:4])
                checksum = number(fields[4], U32)
                if frame != result.overall.frames:
                    raise ValueError("帧号必须从零开始连续递增")
                if (not frame and elapsed) or not 0 <= elapsed - result.duration <= 10000:
                    raise ValueError("首帧时间须为零，相邻帧时间差须在 0 到 10000 毫秒之间")
                if not 4 <= size <= MAX_FRAME or end != result.size + size:
                    raise ValueError("帧字节数或累计偏移错误")
                check_packet(video, size, checksum)
                result.add(elapsed, reading(fields, elapsed), chart)
                result.size = end
            except ValueError as error:
                raise ValueError(f"CSV 第 {result.overall.frames + 2} 行，{error}") from error
        if not result.overall.frames:
            raise ValueError("录像时间表没有数据帧")
        if video.read(1):
            raise ValueError("录像尾部还有时间表未记录的字节")
    while len(result.bins) > max(result.overall.frames, result.duration // 500 + 1):
        result.compress()
    return result


def quality(result):
    return (f"缺失 {result.count[b'missing']} 帧，冻结 {result.count[b'frozen']} 帧，"
            f"失效 {result.count[b'stale']} 帧。共 {result.gaps} 段测温空档，最长 {result.longest} 帧。")


def trend(result):
    if not result.overall.valid:
        return '<p class="empty">全程没有有效测温值，无法绘制温度曲线。</p>'
    low, high = result.overall.low, result.overall.high
    pad = max(500000, (high - low) * .08)
    low, high = low - pad, high + pad
    svg = ['<svg viewBox="0 0 940 338" role="img" aria-label="按时间分组的温度趋势与空档">']
    for tick in range(5):
        y = 26 + 59 * tick
        value = high - (high - low) * tick / 4
        svg.append(f'<path d="M88 {y}H914" stroke="#dce5e9"/>'
                   f'<text x="77" y="{y+5}" text-anchor="end">{value / 1e6:.2f}°</text>')
        if result.duration or not tick:
            anchor = "start" if tick == 0 else "end" if tick == 4 else "middle"
            svg.append(f'<text x="{88 + 206.5 * tick}" y="320" text-anchor="{anchor}">'
                       f'{result.duration * tick / 4000:.3f}s</text>')
    lines = [[], [], []]
    tips = []
    joined = False
    for i, bucket in enumerate(result.bins):
        start = i * result.width
        end = min(result.duration + 1, start + result.width)
        scale = 826 / (result.duration + 1)
        left, width = 88 + start * scale, (end - start) * scale
        center = left + width / 2
        complete = bucket.frames and bucket.valid == bucket.frames
        color = "#167568" if complete else "#cf8120" if bucket.frames else "#b6c2c9"
        svg.append(f'<rect x="{left:.2f}" y="280" width="{width:.2f}" height="8" fill="{color}"/>')
        if not complete:
            svg.append(f'<rect x="{left:.2f}" y="26" width="{width:.2f}" height="236" '
                       f'fill="{color}" opacity=".13"/>')
        tip = f"{start/1000:.3f}–{(end-1)/1000:.3f} 秒，有效 {bucket.valid}/{bucket.frames} 帧"
        if bucket.valid:
            values = bucket.high, bucket.total / bucket.valid, bucket.low
            for path, number in zip(lines, values):
                y = 26 + 236 * (high - number) / (high - low)
                # A separate round dot keeps isolated readings visible. Do
                # not interpolate across mixed buckets or gaps.
                cmd = "L" if joined and complete else "M"
                path.append(f"{cmd}{center:.2f} {y:.2f}h.01")
            tip += "，最高 / 均值 / 最低 " + " / ".join(degrees(v) for v in values) + " °C"
        joined = complete
        tips.append(f'<rect x="{left:.2f}" y="26" width="{width:.2f}" height="262" '
                    f'fill="transparent"><title>{tip}</title></rect>')
    for path, color in zip(lines, ("#c44529", "#167568", "#3369ad")):
        svg.append(f'<path d="{"".join(path)}" fill="none" stroke="{color}" '
                   'stroke-width="2.6" stroke-linecap="round" stroke-linejoin="round"/>')
    return "".join(svg + tips) + "</svg>"


def report(path, result):
    legend = ("底部色条以绿色表示全部有效，橙色表示含无效读数，灰色表示无录像帧。空档处断线。"
              if result.overall.valid else "")
    return f"""<!doctype html>
<html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline'">
<title>LiThermal 录像测温核验</title>
<style>
body{{background:#f0f4f6;color:#183340;font:16px/1.65 system-ui,"Microsoft YaHei",sans-serif;margin:0}}
main{{max-width:1000px;padding:4vw;margin:auto}}small{{color:#167568;font-weight:700;letter-spacing:.08em}}
h1{{font-size:clamp(25px,4vw,36px);margin:.3em 0}}h2{{font-size:20px;margin:0}}
p{{color:#49636f;margin:.5em 0;overflow-wrap:anywhere}}
section,.stats div{{background:white;border:1px solid #dae4e9;border-radius:12px;padding:18px}}
.stats{{display:grid;grid-template-columns:repeat(auto-fit,minmax(155px,1fr));gap:12px;margin:24px 0}}
.stats div{{font-size:14px;color:#49636f}}strong{{display:block;font-size:25px;color:#183340}}
.plot{{overflow:auto}}svg{{display:block;width:100%;min-width:620px;font-size:14px;fill:#49636f}}
.empty{{padding:36px 0;text-align:center;background:#f9f3e9}}b{{margin-right:1em}}
footer{{font-size:14px;color:#49636f;margin-top:16px}}
</style><main><small>LITHERMAL　/　逐帧核验通过</small><h1>录像测温趋势</h1>
<p>{escape(path.name)}　·　{result.size:,} 字节　·　帧序、时间、偏移及 CRC32 一致</p>
<div class="stats"><div>录像时长<strong>{result.duration / 1000:.3f} 秒</strong></div>
<div>有效帧 / 总帧数<strong>{result.overall.valid:,} / {result.overall.frames:,}</strong></div>
<div>有效帧占比<strong>{result.coverage}</strong></div>
<div>独立有效样本<strong>{result.samples:,} 条</strong></div></div>
<section><h2>{result.extremes}</h2>
<p><b style="color:#c44529">● 最高</b><b style="color:#167568">● 均温</b>
<b style="color:#3369ad">● 最低</b>单位 °C</p>
<div class="plot">{trend(result)}</div><h2>数据质量</h2>
<p>{quality(result)}</p>
<p>{legend}</p>
</section><footer>按 {result.width} 毫秒分组，各组保留最高温、最低温和有效帧均温的平均值。
同一测温样本可供多帧使用。录像时长按首末帧的时间差计算。</footer></main></html>"""


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path, help="设备的录像时间表，例如 CAP00218.t.csv")
    parser.add_argument("--html", type=Path, metavar="PATH", help="核验通过后新建本地 HTML 报告，不覆盖已有文件")
    args = parser.parse_args(argv)
    try:
        result = verify(args.csv, args.html is not None)
    except (OSError, ValueError) as error:
        print(f"核验失败  {error}", file=sys.stderr)
        return 1
    print(f"核验通过  {result.overall.frames} 帧，时长 {result.duration/1000:.3f} 秒，{result.size} 字节")
    print(f"测温有效 {result.overall.valid} 帧（{result.coverage}），独立有效样本 {result.samples} 条。{result.extremes}")
    print(quality(result))
    if args.html is not None:
        try:
            page = report(args.csv, result)
            with args.html.open("x", encoding="utf-8", newline="\n") as file:
                file.write(page)
        except FileExistsError:
            print("导出失败  HTML 路径已存在，未覆盖。请指定新文件。", file=sys.stderr)
            return 1
        except (OSError, ValueError) as error:
            print(f"导出失败  {error}", file=sys.stderr)
            return 1
        print(f"趋势图已保存  {args.html}")
    return 0


if __name__ == "__main__":
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8")
    sys.exit(main())
