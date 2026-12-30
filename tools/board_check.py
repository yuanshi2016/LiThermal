#!/usr/bin/env python3
"""LiThermal USB 上板预检。只读，不执行应用，不访问配置内容、媒体或日志。"""

import argparse
import json
import math
import os
import re
import subprocess
import sys
import time


# One fixed command, including the identity gate. Keep below the older ADB
# service string limit. No serial, user input or board output becomes shell code.
# Require ARMv7 and two independent signals (SoC, distro, installed app pair).
PROBE = r"""
exec 2>/dev/null
case "$(uname -m)" in
    armv7l) ;;
    '') echo target=unknown; exit 0 ;;
    *) echo target=other; exit 0 ;;
esac
if [ -e /system/bin/app_process ] || [ -e /system/build.prop ]; then
    echo target=other; exit 0
fi
u=/mnt/UDISK
soc=0; tina=0; app=0
if grep -Eiq '(t113|sun8iw20)([^0-9]|$)' /proc/device-tree/model ||
   tr '\000' '\n' </proc/device-tree/compatible | grep -Eiq '(t113|sun8iw20)([^0-9]|$)'; then soc=1; fi
if [ -e /etc/tina-release ] || grep -iq tina /etc/openwrt_release /etc/os-release /etc/banner; then tina=1; fi
if [ -f "$u/LiThermal" ] && [ -f "$u/thermalcamera.sh" ]; then app=1; fi
if [ $((soc + tina + app)) -lt 2 ]; then echo target=unknown; exit 0; fi
echo target=armv7l
echo t113=$soc
echo tina=$tina
echo project=$app
probe() {
    v=unknown
    if [ -x "$2" ]; then
        if test "$3" "$2/$1"; then v=1; else v=0; fi
    fi
    echo "$1=$v"
}
for n in fb0 disp g2d ion ttyS3; do probe "$n" /dev -c; done
for n in event0 event2; do probe "$n" /dev/input -c; done
probe usb0 /sys/class/net -d
# Optional P8 checks. Never echo the controller name or module metadata.
m=/sys/module/usb_f_uvc
if [ -x /sys/module ] && [ ! -d "$m" ]; then
    echo uvc=0
elif read -r version <"$m/version"; then
    if [ "$version" = lithermal-5 ]; then echo uvc=1; else echo uvc=0; fi
fi
g=/sys/kernel/config/usb_gadget/g1
if read -r bound <"$g/UDC"; then
    if [ -n "$bound" ] && [ -L "$g/configs/c.1/ffs.mtp" ] && [ -L "$g/configs/c.1/ffs.adb" ]; then
        echo usb_files=1
    else echo usb_files=0; fi
fi
fb=/sys/class/graphics/fb0
if read -r bpp <"$fb/bits_per_pixel"; then echo "bpp=$bpp"; fi
if read -r mode <"$fb/mode"; then echo "mode=$mode"; fi
for n in libuapi.so librlottie.so.0 libavcodec.so.58 libavformat.so.58 libavutil.so.56 libswscale.so.5; do
    v=0
    for d in /lib /usr/lib /usr/local/lib; do
        if [ -f "$d/$n" ]; then v=1; break; fi
        if [ -d "$d" ] && [ ! -x "$d" ]; then v=unknown; fi
    done
    echo "$n=$v"
done
if grep -q ' /mnt/UDISK ' /proc/mounts; then
    echo mounted=1
    awk '$2=="/mnt/UDISK" {
        if ($4 ~ /(^|,)ro(,|$)/) print "mount_rw=0"
        else if ($4 ~ /(^|,)rw(,|$)/) print "mount_rw=1"
        exit
    }' /proc/mounts
    df -k "$u" | awk 'END {if (NF>=5 && $NF=="/mnt/UDISK" && $(NF-2) ~ /^[0-9]+$/) print "free_kib=" $(NF-2)}'
    for n in LiThermal thermalcamera.sh BSOD settings.dat; do probe "$n" "$u" -f; done
    probe DCIM "$u" -d
elif [ "$?" = 1 ]; then
    echo mounted=0
fi
if command -v pidof >/dev/null && [ -r /proc/self/status ]; then
    set -- $(pidof LiThermal)
    if [ "$#" = 0 ]; then echo running=0; else echo running=1; fi
    if [ "$#" = 1 ]; then
        p=/proc/$1
        awk '/^VmRSS:/ {print "rss_kib=" $2} /^Threads:/ {print "threads=" $2}' "$p/status"
        if [ -r "$p/fd" ]; then
            set -- "$p"/fd/[0-9]*
            if [ -L "$1" ]; then echo fds=$#; fi
        fi
    fi
fi
echo done=1
"""

REQUIRED = {
    "fb0": "/dev/fb0", "disp": "/dev/disp", "g2d": "/dev/g2d", "ion": "/dev/ion",
    "ttyS3": "STC8 串口 ttyS3", "event0": "编码器 event0", "event2": "按键 event2",
    "usb0": "网卡 usb0", "mounted": "UDISK 挂载", "LiThermal": "UDISK/LiThermal",
    "thermalcamera.sh": "UDISK/thermalcamera.sh",
}
for _lib in ("libuapi.so", "librlottie.so.0", "libavcodec.so.58", "libavformat.so.58",
             "libavutil.so.56", "libswscale.so.5"):
    REQUIRED[_lib] = _lib
OPTIONAL = {"BSOD": "UDISK/BSOD", "settings.dat": "UDISK/settings.dat", "DCIM": "UDISK/DCIM",
            "running": "LiThermal 运行中", "uvc": "P8 摄像头驱动匹配",
            "usb_files": "MTP 和 ADB 已配置"}


class CheckError(Exception):
    """Only explicit, fixed messages may reach the terminal or JSON report."""


def adb(path, args, deadline):
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise CheckError("ADB 预检超时。")
    env = os.environ.copy()
    for key in ("ADB_SERVER_SOCKET", "ANDROID_ADB_SERVER_ADDRESS", "ANDROID_ADB_SERVER_PORT",
                "ANDROID_SERIAL", "ADB_TRACE"):
        env.pop(key, None)
    try:
        result = subprocess.run([path] + args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.DEVNULL, timeout=remaining, env=env, check=True)
    except subprocess.TimeoutExpired:
        raise CheckError("ADB 预检超时。") from None
    except (OSError, subprocess.CalledProcessError):
        raise CheckError("无法运行 ADB 或设备已断开，请检查连接和 ADB 路径。") from None
    return result.stdout.decode("utf-8", "replace")


def select_device(listing, serial):
    lines = listing.strip().splitlines()
    if not lines or lines[0].strip() != "List of devices attached":
        raise CheckError("无法识别 ADB 设备列表。")
    candidates = []
    possible_usb = []
    for line in lines[1:]:
        fields = line.split()
        if len(fields) < 2 or fields[1] != "device":
            continue
        name = fields[0]
        # TCP endpoints contain a colon, mDNS names a dot. Windows ADB can
        # omit usb: even for a locally attached device.
        if ":" in name or "._adb-" in name:
            continue
        if re.search(r"emulator|simulator|goldfish|ranchu|qemu|sdk_gphone|vbox|genymotion|bluestacks",
                     line, re.I):
            continue
        possible_usb.append(name)
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]{0,127}", name):
            continue
        tags = " ".join(fields[2:])
        board = re.search(r"t113|sun8iw20|100ask|(?:^|[:_-])tina|lithermal", tags, re.I)
        if not board and re.search(r"\b(product|model|device):\S", tags):
            continue
        usb = any(re.fullmatch(r"usb:[A-Za-z0-9_.-]+", tag) for tag in fields[2:])
        transport = re.search(r"(?:^| )transport_id:([1-9][0-9]*)(?: |$)", tags)
        if usb or board or (os.name == "nt" and transport):
            candidates.append((name, usb, transport))
    if serial is not None:
        candidates = [device for device in candidates if device[0] == serial]
    if not candidates:
        return None, "未找到符合条件的本机 USB 板卡，请检查连接、授权和设备选择。"
    if len(candidates) != 1:
        return None, "无法唯一确定 USB 板卡，请用 --serial 指定，或仅保留一块板卡。"
    name, usb, transport = candidates[0]
    if possible_usb.count(name) != 1:
        return None, "存在重名的 USB 设备，请仅保留一块板卡。"
    if usb:
        # Prefer a transport ID to avoid retargeting a replacement device.
        return (["-t", transport.group(1)] if transport else ["-s", name]), None
    # Without a USB tag, constrain ADB itself to the sole USB transport. It
    # refuses ambiguous USB connections and cannot fall back to a TCP device.
    if len(possible_usb) != 1:
        return None, "ADB 未标明 USB 连接类型，请仅保留一块板卡。"
    return ["-d"], None


def report(output):
    # Older ADB clients sometimes deliver CR CR LF through a pseudo-terminal.
    lines = output.replace("\r\r\n", "\n").strip().splitlines()
    if lines == ["target=other"]:
        return 2, "设备架构不匹配或检测到 Android，已停止预检。", {}
    if lines == ["target=unknown"]:
        return 2, "无法确认 ARMv7、T113/Tina 或原项目特征，已停止预检。", {}
    if not lines or lines[0] != "target=armv7l" or lines[-1] != "done=1":
        return 2, "板卡未返回完整预检结果。", {}
    data = {}
    for line in lines:
        key, sep, value = line.partition("=")
        if not sep or key in data:
            return 2, "板卡返回格式异常。", {}
        data[key] = value
    if sum(data.get(key) == "1" for key in ("t113", "tina", "project")) < 2:
        return 2, "无法确认目标系统。", {}

    checks = {}

    def add(key, label, status, required=False, value=None):
        checks[key] = {"label": label, "status": status, "required": required}
        if value is not None:
            checks[key]["value"] = value

    add("target", "ARMv7 小端", "ok", True)
    for key, label in (("t113", "T113"), ("tina", "Tina")):
        add(key, label, "ok" if data.get(key) == "1" else "unknown")
    for group in (REQUIRED, OPTIONAL):
        for key, label in group.items():
            status = {"1": "ok", "0": "missing"}.get(data.get(key), "unknown")
            add(key, label, status, group is REQUIRED)
    if data.get("mounted") == "1":
        rw = {"1": "ok", "0": "mismatch"}.get(data.get("mount_rw"), "unknown")
        add("mount_rw", "UDISK 读写挂载", rw, rw != "unknown")

    def integer(key):
        text = data.get(key, "")
        return int(text) if re.fullmatch(r"[0-9]{1,15}", text) else None

    bpp = integer("bpp")
    mode = re.fullmatch(r"(?:[A-Za-z]:)?([0-9]{1,5}x[0-9]{1,5})(?:[pi]-[0-9]+)?",
                        data.get("mode", ""))
    for key, label, value, expected in (("bpp", "色深", bpp, 32),
                                        ("mode", "屏幕", mode.group(1) if mode else None, "320x240")):
        add(key, label, "unknown" if value is None else "ok" if value == expected else "mismatch",
            value is not None, value)
    free = integer("free_kib")
    if data.get("mounted") == "1":
        add("free_kib", "UDISK 可用 KiB", "unknown" if free is None else "ok" if free else "missing",
            free is not None, free)
    if data.get("running") == "1":
        for key, label in (("rss_kib", "RSS KiB"), ("threads", "线程"), ("fds", "文件描述符")):
            value = integer(key)
            add(key, label, "unknown" if value is None else "ok", value=value)
    required = {item["status"] for item in checks.values() if item["required"]}
    if required & {"missing", "mismatch"}:
        return 1, "预检未通过，部分必需项不满足。", checks
    if "unknown" in required:
        return 2, "预检不完整，部分必需项无法检测。", checks
    return 0, "预检通过。仅核对可见状态，未验证硬件功能或动态库加载。", checks


class Parser(argparse.ArgumentParser):
    def error(self, message):
        # Do not echo a serial or other arbitrary arguments in an error.
        self.exit(2, "参数无效，请使用 --help 查看用法。\n")


def main(argv=None):
    parser = Parser(description=__doc__, allow_abbrev=False,
                    epilog="退出码 0 通过，1 必需项不满足，2 无法确认，3 ADB 失败或超时。")
    parser.add_argument("--serial", help="从本机 USB 候选中指定设备，报告不显示序列号")
    parser.add_argument("--adb", default="adb", metavar="PATH", help="ADB 可执行文件路径")
    parser.add_argument("--timeout", type=float, default=10, metavar="SECONDS", help="总超时，默认 10 秒，最多 60 秒")
    parser.add_argument("--json", action="store_true", help="输出 JSON")
    args = parser.parse_args(argv)
    if not math.isfinite(args.timeout) or not 0 < args.timeout <= 60:
        parser.error("timeout")
    if os.name == "nt" and args.adb.lower().endswith((".cmd", ".bat")):
        parser.error("adb")
    deadline = time.monotonic() + args.timeout
    try:
        listing = adb(args.adb, ["devices", "-l"], deadline)
        selector, message = select_device(listing, args.serial)
        if selector:
            code, message, checks = report(adb(args.adb, selector + ["shell", PROBE], deadline))
        else:
            code, checks = 2, {}
    except CheckError as error:
        code, message, checks = 3, str(error), {}
    if args.json:
        print(json.dumps({"code": code, "message": message, "checks": checks}, ensure_ascii=False))
    else:
        print(message)
        for status, title in (("ok", "已确认"), ("missing", "未满足"), ("mismatch", "不匹配"),
                              ("unknown", "无法检测")):
            rows = [item["label"] + (" " + str(item["value"]) if "value" in item else "")
                    + ("（可选）" if not item["required"] and status == "missing" else "")
                    for item in checks.values() if item["status"] == status]
            if rows:
                print(title + "  " + "、".join(rows))
    return code


if __name__ == "__main__":
    # Windows uses the legacy code page for redirected stdout by default.
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8")
    sys.exit(main())
