#!/usr/bin/env python3
"""在已开启温度串口且 UVC 正在取流时，读取一张 160×120 原始温度图。"""
import argparse
import binascii
import json
import math
from pathlib import Path
import secrets
import struct
import sys
import time

HEADER = struct.Struct("<4sIIQHHI")
WIDTH, HEIGHT = 160, 120
SIZE = WIDTH * HEIGHT * 4


def decode(packet, request_id):
    if len(packet) < HEADER.size + 4:
        raise ValueError("回复不完整")
    magic, tag, state, stamp, width, height, size = HEADER.unpack_from(packet)
    if magic != b"LTR1" or tag != request_id or len(packet) != HEADER.size + size + 4:
        raise ValueError("响应标识或长度不匹配")
    if binascii.crc32(packet[:-4]) != struct.unpack_from("<I", packet, len(packet)-4)[0]:
        raise ValueError("回复校验失败")
    if state:
        if state not in (1, 2) or stamp or width or height or size:
            raise ValueError("无效的状态包")
        raise ValueError("相机忙，请至少间隔 1 秒再读" if state == 1 else "未获得有效的新温度图")
    if (width, height, size) != (WIDTH, HEIGHT, SIZE) or not stamp:
        raise ValueError("无效的温度图尺寸或时间")
    raw = packet[HEADER.size:-4]
    values = struct.unpack("<" + str(WIDTH*HEIGHT) + "f", raw)
    if not all(-273.15 <= v <= 3000 for v in values):
        raise ValueError("无效温度值")
    cold, hot = min(values), max(values)

    def position(value):
        index = values.index(value)
        return [index % WIDTH, index // WIDTH]

    return raw, dict(device_monotonic_ms=stamp, width=width, height=height,
                     min_c=cold, min_xy=position(cold), max_c=hot, max_xy=position(hot),
                     mean_c=math.fsum(values)/len(values))


def fetch(port):
    tag = secrets.randbits(32)
    request = struct.pack("<4sI", b"LTQ1", tag)
    if port.write(request) != len(request):
        raise ValueError("串口请求未完整发送")
    prefix = struct.pack("<4sI", b"LTR1", tag)
    data = bytearray()
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        chunk = port.read(min(8192, max(port.in_waiting, 1)))
        if not chunk:
            continue
        data.extend(chunk)
        start = data.find(prefix)
        if start < 0:
            del data[:-7]
            continue
        del data[:start]
        if len(data) >= HEADER.size:
            size = HEADER.unpack_from(data)[-1]
            if size not in (0, SIZE):
                raise ValueError("温度包长度错误")
            end = HEADER.size + size + 4
            if len(data) >= end:
                return decode(bytes(data[:end]), tag)
    raise ValueError("读取超时，请确认已启用温度串口且主机正在打开视频")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="例如 COM7 或 /dev/ttyACM0")
    parser.add_argument("--output", type=Path, help="可选，另存到新 .raw 文件")
    opt = parser.parse_args()
    if opt.output and opt.output.suffix.lower() != ".raw":
        parser.error("请指定 .raw 文件")
    try:
        import serial
    except ImportError:
        sys.exit("串口读取需安装 pyserial")
    with serial.Serial(opt.port, 115200, timeout=0.1, write_timeout=1) as port:
        raw, summary = fetch(port)
    if opt.output:
        with opt.output.open("xb") as out:
            out.write(raw)
    print(json.dumps(summary, sort_keys=True, allow_nan=False))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as exc:
        sys.exit("usb_temperature: " + str(exc))
