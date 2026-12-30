#!/usr/bin/env python3
"""Inspect or rebuild one known T113 PhoenixCard image, without mounting or flashing it."""
import argparse
import array
import hashlib
import io
import json
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import zlib

ORIGINAL = "4a81c474894f8963db5de098f91c7182ec06eb2ecb30e5e3b9066f52aefc4b99"
IMAGE_BYTES = 27075584
UVC_SHA256 = "9de5b30d3e270f6671c95c7f05e78570f839019e2a0080b2f644179d498db0a9"
UVC_PATH = "lib/modules/5.4.61/usb_f_uvc.ko"
SCRIPTS = Path(__file__).resolve().parent / "tina"


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def word_sum(data):
    words = array.array("I")
    require(len(data) % 4 == 0 and words.itemsize == 4, "expected a word-aligned payload")
    words.frombytes(data)
    if sys.byteorder == "big":
        words.byteswap()
    return sum(words) & 0xffffffff


def read_source(path):
    require(path.is_file() and path.stat().st_size == IMAGE_BYTES, "wrong source size or type")
    raw = path.read_bytes()
    require(sha(raw) == ORIGINAL, "unsupported source, expected the original tina_t113-100ask_uart1.img")
    return raw


def index(raw):
    require(len(raw) >= 1024 and raw[:8] == b"IMAGEWTY", "missing Phoenix header")
    require(struct.unpack_from("<Q", raw, 24)[0] == len(raw), "container size mismatch")
    stride, count, first = struct.unpack_from("<III", raw, 0x38)
    require((stride, count, first) == (1024, 36, 1024), "unexpected item table")
    entries = []
    end = first + stride * count
    for i in range(count):
        entry = raw[first + stride*i:first + stride*(i+1)]
        name = entry[36:292].split(b"\0")[0].decode("ascii")
        padded, size, offset = struct.unpack_from("<QQQ", entry, 0x124)
        require(0 < size <= padded and end <= offset and offset + padded <= len(raw),
                "invalid image extent")
        end = offset + padded
        entries.append((name, offset, size))
    # Two copies of the environment deliberately have the same name.
    for i in (26, 28, 30, 32, 34):
        name, start, n = entries[i]
        verify, location, length = entries[i+1]
        require(verify == "V" + name and length == 4, "missing partition checksum")
        require(word_sum(raw[start:start+n]) == struct.unpack_from("<I", raw, location)[0],
                "partition checksum mismatch: " + name)
    require(entries[34][0] == "rootfs.fex" and entries[32][0] == "boot.fex", "unexpected partition order")
    return entries


def kernel_and_config(raw, entries):
    def item(name):
        _, start, n = next(e for e in entries if e[0] == name)
        return raw[start:start+n]

    boot = item("boot.fex")
    require(boot.startswith(b"ANDROID!"), "wrong boot format")
    page = struct.unpack_from("<I", boot, 36)[0]
    kernel = zlib.decompress(boot[page+0x3e0c:], 31)
    conf = zlib.decompress(kernel[kernel.index(b"IKCFG_ST")+8:], 31)
    with tarfile.open(fileobj=io.BytesIO(item("tinaconf.fex")), mode="r:gz") as tar:
        require(conf == tar.extractfile("tinaconf/kernel_config.fex").read(), "kernel configurations disagree")
    return kernel, conf


def kernel_config(raw, entries):
    _, conf = kernel_and_config(raw, entries)
    need = ("ARCH_SUN8IW20", "SMP", "SUNXI_GPADC", "USB_STORAGE", "SQUASHFS_XZ", "USB_NET_CDC_NCM")
    lines = set(conf.decode("ascii").splitlines())
    require(all("CONFIG_" + k + "=y" in lines for k in need), "unsupported kernel features")
    keys = need + ("SUNXI_G2D", "CPU_FREQ", "USB_CONFIGFS_F_FS", "USB_CONFIGFS_F_UVC", "VIDEO_V4L2")
    return {"config_sha256": sha(conf), "kernel": {k: "CONFIG_" + k + "=y" in lines for k in keys}}


def run(*args):
    env = dict(os.environ, LC_ALL="C", TZ="UTC")
    env.pop("SOURCE_DATE_EPOCH", None)
    # On unprivileged extraction unsquashfs 4.5 applies the caller's umask.
    # Inside the private staging directory retain even group-write bits.
    saved = os.umask(0) if args[0] == "unsquashfs" and "-d" in args else None
    try:
        return subprocess.run(args, check=True, stdout=subprocess.PIPE, env=env).stdout
    finally:
        if saved is not None:
            os.umask(saved)


def extract(fex, folder):
    # No loop mount, chroot, root privilege or access to character devices.
    run("unsquashfs", "-processors", "2", "-no-progress", "-no-xattrs", "-strict-errors",
        "-excludes", "-d", folder, fex, "dev/console")
    listing = run("unsquashfs", "-lln", fex)
    nodes = [line.split() for line in listing.splitlines() if line[:1] in (b"c", b"b")]
    require(len(nodes) == 1 and nodes[0][:4] == [b"crw-------", b"0/0", b"5,", b"1"] and
            nodes[0][-1] == b"squashfs-root/dev/console", "unexpected device node")
    for line in listing.decode("utf-8").splitlines():
        if not line:
            continue
        fields = line.split(None, 5)
        require(fields[1] == "0/0", "unexpected owner")
        if fields[0][0] == "c":
            continue
        name = fields[5].split(" -> ", 1)[0]
        rel = Path(name).relative_to("squashfs-root")
        require(stat.filemode((folder / rel).lstat().st_mode) == fields[0],
                "file mode changed during extraction: " + str(rel))


def inventory(root):
    result = {}
    for path in root.rglob("*"):
        meta = path.lstat()
        mode = meta.st_mode
        if stat.S_ISREG(mode):
            content = sha(path.read_bytes())
        elif stat.S_ISLNK(mode):
            content = os.readlink(path)
        else:
            require(stat.S_ISDIR(mode), "unexpected filesystem entry")
            content = ""
        result[path.relative_to(root).as_posix()] = mode, content
    return result


def uvc_startup(script):
    anchor = b"        /sbin/insmod /lib/modules/5.4.61/gt9xxnew_ts.ko\n"
    require(script.count(anchor) == 1, "unknown module startup policy")
    return script.replace(anchor, anchor + b"        /sbin/insmod /" + UVC_PATH.encode() +
                          b" || echo 'LiThermal USB camera unavailable' >&2\n")


def overlay(tree, module=None):
    init = tree / "etc/init.d"
    modules = init / "rc.modules"
    original = modules.read_bytes()
    require(b"xr829.ko" in original and b"gt9xxnew_ts.ko" in original, "unexpected startup scripts")
    require((tree / "lib/modules/5.4.61/gt9xxnew_ts.ko").is_file(), "missing input module")
    require(b"/mnt/UDISK/thermalcamera.sh" in (init / "rc.final").read_bytes(), "unsupported launcher")
    modules.rename(init / "rc.modules.stock")
    changed = {"etc/init.d/rc.modules", "etc/init.d/rc.modules.stock"}
    script = (SCRIPTS / "rc.modules").read_bytes()
    if module is not None:
        require(sha(module) == UVC_SHA256, "unverified UVC module")
        path = tree / UVC_PATH
        with path.open("xb") as out:
            out.write(module)
        path.chmod(0o644)
        changed.add(UVC_PATH)
        script = uvc_startup(script)
    modules.write_bytes(script)
    modules.chmod(0o755)
    run("sh", "-n", modules)
    return changed


def replace_root(raw, entries, packed):
    _, start, n = entries[34]
    _, at, _ = entries[35]
    require(packed[:4] == b"hsqs" and 96 <= len(packed) <= n, "SquashFS does not fit original slot")
    payload = packed.ljust(n, b"\0")
    out = bytearray(raw)
    out[start:start+n] = payload
    struct.pack_into("<I", out, at, word_sum(payload))
    require(out[:start] == raw[:start] and out[start+n:at] == raw[start+n:at] and
            out[at+4:] == raw[at+4:] and index(out) == entries, "unexpected image changes")
    return bytes(out)


def rebuild(raw, entries, module=None):
    _, start, n = entries[34]
    with tempfile.TemporaryDirectory(prefix="lithermal-image-") as folder:
        tmp = Path(folder)
        tree, fex, new = tmp / "tree", tmp / "rootfs", tmp / "rebuilt"
        fex.write_bytes(raw[start:start+n])
        extract(fex, tree)
        before = inventory(tree)
        changed = overlay(tree, module)
        expected = inventory(tree)
        delta = {p for p in set(before) | set(expected) if before.get(p) != expected.get(p)}
        require(delta == changed, "unexpected tree changes")
        timestamp = run("unsquashfs", "-mkfs-time", fex).strip().decode("ascii")
        run("mksquashfs", tree, new, "-noappend", "-comp", "xz", "-b", "262144", "-processors", "4",
            "-no-xattrs", "-all-root", "-all-time", timestamp, "-mkfs-time", timestamp, "-reproducible",
            "-Xbcj", "arm", "-p", "dev/console c 600 0 0 5 1", "-no-progress")
        out = replace_root(raw, entries, new.read_bytes())
        # Re-open the padded payload from the finished container.
        fex.write_bytes(out[start:start+n])
        extract(fex, tmp / "check")
        require(inventory(tmp / "check") == expected, "read-back of rebuilt rootfs failed")
        return out, {"changed_paths": sorted(changed), "rootfs_bytes": new.stat().st_size,
                     "rootfs_slot_bytes": n, "checked_paths": len(expected) + 1}


def write_new(output, data):
    require(output.suffix.lower() == ".img", "choose a new .img file")
    with output.open("xb") as dest:
        dest.write(data)
        dest.flush()
        os.fsync(dest.fileno())
    require(output.read_bytes() == data, "output verification failed")


def extract_runtime(raw, entries, dest):
    # Keep the emulator on a private copy of the exact shipping userspace.
    dest.mkdir(mode=0o700)
    _, start, n = entries[34]
    with tempfile.TemporaryDirectory(prefix="lithermal-libs-") as folder:
        fex = Path(folder) / "rootfs"
        fex.write_bytes(raw[start:start+n])
        run("unsquashfs", "-processors", "2", "-no-progress", "-no-xattrs", "-strict-errors",
            "-d", dest / "sysroot", fex, "lib", "usr/lib")
    for lib in ("lib/libc.so", "usr/lib/libavcodec.so.58", "usr/lib/librlottie.so.0"):
        target = (dest / "sysroot" / lib).resolve()
        require((dest / "sysroot").resolve() in target.parents and target.is_file(),
                "missing local runtime dependency")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="original tina_t113-100ask_uart1.img only")
    cmd = parser.add_mutually_exclusive_group()
    cmd.add_argument("--output", type=Path, help="write a new local image, never overwrite")
    cmd.add_argument("--check", type=Path, help="rebuild from source and byte-compare an existing image")
    cmd.add_argument("--runtime", type=Path, help="extract runtime libraries into a new directory")
    parser.add_argument("--uvc-module", type=Path, help="include only the verified P8 driver in --output/--check")
    opt = parser.parse_args()
    if opt.uvc_module and not (opt.output or opt.check):
        parser.error("--uvc-module requires --output or --check")
    raw = read_source(opt.source)
    entries = index(raw)
    summary = dict(source_sha256=sha(raw), entries=len(entries), **kernel_config(raw, entries))
    if opt.runtime:
        extract_runtime(raw, entries, opt.runtime)
    if opt.output or opt.check:
        module = None
        if opt.uvc_module:
            require(opt.uvc_module.is_file() and opt.uvc_module.stat().st_size <= 128*1024, "invalid module")
            module = opt.uvc_module.read_bytes()
            summary["uvc_module_sha256"] = sha(module)
        image, details = rebuild(raw, entries, module)
        if opt.output:
            write_new(opt.output, image)
        else:
            require(opt.check.is_file() and opt.check.stat().st_size == len(image) and
                    opt.check.read_bytes() == image, "image does not match this rebuild")
        summary.update(details, image_sha256=sha(image), image_bytes=len(image))
    print(json.dumps(summary, sort_keys=True, indent=2))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError, tarfile.TarError, zlib.error) as exc:
        sys.exit("tina_image: " + str(exc))
