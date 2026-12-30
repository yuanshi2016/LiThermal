#!/usr/bin/env python3
"""Run both sides of a USB camera link inside an isolated ARM Linux VM."""
import argparse
import gzip
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from build_uvc_module import FUNCTION, change, prepare
from tina_image import index, read_source, require, run

ROOT = Path(__file__).resolve().parents[1]
TEST = ROOT / "tests" / "usb_vm"


def build_guest(tmp, opt):
    raw = read_source(opt.image)
    _, offset, size = index(raw)[34]
    fex = tmp / "rootfs"
    fex.write_bytes(raw[offset:offset+size])
    original = tmp / "original"
    run("unsquashfs", "-processors", "2", "-no-progress", "-no-xattrs", "-strict-errors",
        "-d", original, fex, "lib", "usr/lib", "bin/busybox")
    linux, env, make = prepare(tmp, opt)

    # Linux 5.4 dummy_hcd rejects all isochronous URBs. This guest-only
    # change carries packet boundaries, without modeling bus timing,
    # errors or the physical controller. It never goes in the card image.
    change(linux / "drivers/usb/gadget/udc/dummy_hcd.c",
           "2c3bed97c90d989433b818f662908c62487ecd7e38e6cebe2c934046979706e3",
           [(150, 150, ""), (153, 155, ""),
            (1927, 1937, (TEST / "dummy_iso.c").read_text().rstrip())])
    shutil.copyfile(TEST / "config", tmp / "guest-config")
    make("KCONFIG_ALLCONFIG=" + str(tmp / "guest-config"), "allnoconfig")
    config = (linux / ".config").read_text().splitlines()
    require("CONFIG_USB_F_UVC=y" not in config and
            all("CONFIG_" + name + "=y" in config for name in
                ("USB_DUMMY_HCD", "USB_VIDEO_CLASS", "USB_ACM", "USB_CONFIGFS_ACM", "MODULES")),
            "unexpected guest config")
    make("zImage")
    module = FUNCTION / "usb_f_uvc.ko"
    make("CONFIG_USB_F_UVC=m", str(module))

    root = tmp / "ramfs"
    for name in ("bin", "lib", "tmp", "dev", "proc", "sys"):
        (root / name).mkdir(parents=True)
    shutil.copyfile(linux / module, root / module.name)
    shutil.copy(TEST / "init", root / "init")
    (root / "init").chmod(0o755)
    (root / "lithermal-vm").touch()
    shutil.copy(original / "bin/busybox", root / "bin/busybox")
    for name in ("sh", "cat", "mount", "mkdir", "ln", "sleep", "insmod", "poweroff", "reboot"):
        (root / "bin" / name).symlink_to("busybox")
    for rel in ("lib/libc.so", "lib/libstdc++.so.6", "lib/libgcc_s.so.1", "usr/lib/libavcodec.so.58",
                "usr/lib/libavutil.so.56", "usr/lib/libfdk-aac.so.1", "usr/lib/libswresample.so.3",
                "usr/lib/libswscale.so.5", "usr/lib/libz.so.1"):
        src = (original / rel).resolve(strict=True)
        require(original in src.parents, "invalid guest library path")
        shutil.copy(src, root / "lib" / Path(rel).name)
    (root / "lib/ld-musl-armhf.so.1").symlink_to("libc.so")

    libs = str(tmp / "target/usr/lib")
    sources = ["src/" + name + ".cpp" for name in ("usbGadget", "usbCamera", "usbGuard", "usbFrames",
                                                   "usbTemperature", "usbFeed", "uvcOutput", "tinyJpeg")]
    subprocess.run([env["CROSS_COMPILE"] + "g++", "-std=c++14", "-O2", "-Wno-psabi", "-Iinclude",
                    "-o", root / "test", TEST / "probe.cpp", *sources, "-pthread",
                    "-L" + libs, "-Wl,-rpath-link," + libs, "-lavcodec", "-lavutil", "-lswscale"],
                   env=env, check=True, cwd=ROOT)
    files = sorted(str(path.relative_to(root)) for path in root.rglob("*"))
    payload = subprocess.run(["cpio", "--quiet", "-o", "-H", "newc", "--null"], cwd=root,
                             input=("\0".join(files) + "\0").encode(), check=True, stdout=subprocess.PIPE)
    ramfs = tmp / "initramfs.gz"
    ramfs.write_bytes(gzip.compress(payload.stdout, compresslevel=1))
    return linux / "arch/arm/boot/zImage", ramfs


def simulate(kernel, ramfs, high):
    cmdline = "console=ttyAMA0 rdinit=/init panic=1 loglevel=5 dummy_hcd.is_high_speed=" + str(int(high))
    guest = subprocess.run(["qemu-system-arm", "-M", "virt", "-cpu", "cortex-a7", "-accel", "tcg",
                            "-smp", "2", "-m", "192", "-nodefaults", "-nographic", "-serial", "stdio",
                            "-nic", "none", "-no-reboot", "-kernel", kernel, "-initrd", ramfs,
                            "-append", cmdline], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=120)
    log = guest.stdout.decode(errors="replace").replace("\r", "")
    print(log)
    require(guest.returncode == 0 and not any(msg in log for msg in
            ("WARNING:", "BUG:", "Kernel panic", "VM-FAIL", "CHECK FAILED")), "guest kernel or test failure")
    require("\nVM-PASS\n" in log and "VM PASS recovery after abrupt exit" in log and
            "VM PASS ACM full RAW and CRC 76832 bytes" in log and "VM PASS host stream and restore" in log and
            "VM PASS stalled ACM while returning to MTP" in log and
            log.count("VM PASS MJPG byte exact") == (5 if high else 3) and
            log.count("VM PASS YUYV byte exact") == (4 if high else 0), "incomplete guest checks")
    print("PASS isolated ARM USB", "high speed" if high else "full speed")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("image", type=Path)
    cli.add_argument("source", type=Path, help="pinned Tina-linux-T113 .tar.gz")
    cli.add_argument("sdk", type=Path, help="LiThermal_Compiler git repository")
    cli.add_argument("--jobs", type=int, default=8)
    args = cli.parse_args()
    require(1 <= args.jobs <= 128, "invalid job count")
    require(shutil.which("qemu-system-arm") and shutil.which("cpio"), "need qemu-system-arm and cpio")
    with tempfile.TemporaryDirectory(prefix="lithermal-vm-", dir="/tmp") as directory:
        kernel, ramfs = build_guest(Path(directory), args)
        for high in (True, False):
            simulate(kernel, ramfs, high)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit("test_usb_vm: " + str(exc))
