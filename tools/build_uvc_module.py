#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Cross-build an experimental UVC function for the pinned Tina image, offline."""
import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

from tina_image import SCRIPTS, index, kernel_and_config, read_source, require, run, sha

SDK = "13c313bae173ac08de3ab65ee1261334d6c54697"
# https://github.com/niguang1/Tina-linux-T113/archive/bc0bc425ec5ba18fad02b8ddd77af541e63b4fd1.tar.gz
SOURCE = "ba9b3f6dfd80cf72e5cfb3118b4e23c2e6f88c256fbecfe35dcfb65572cb33dc"
FUNCTION = Path("drivers/usb/gadget/function")
REFERENCE = ("drivers/input/touchscreen/gt9xxnew/gt9xxnew_ts.ko",
             "drivers/media/common/videobuf2/videobuf2-dma-contig.ko")


def change(path, digest, spans):
    """One-based inclusive original source ranges. Reject even minor upstream changes."""
    original = path.read_bytes()
    require(sha(original) == digest, "unexpected source " + path.name)
    lines = original.decode().splitlines(True)
    limit = len(lines) + 1
    for start, end, text in sorted(spans, reverse=True):
        require(0 < start <= end < limit, "invalid patch range")
        lines[start-1:end] = [text + "\n"] if text else []
        limit = start
    path.write_text("".join(lines))


def adapt(folder):
    # Leave EP0 intact. Release the optional, unused VC notification endpoint
    # for ACM. The fixed descriptor count becomes IAD + VC + VS alt 0.
    change(folder / "f_uvc.c", "6bfb2697eeac1cc637addbdc50607b0a6d77d8458a4e4d68bbda958080e39d1f", [
        (83, 83, "\t.bNumEndpoints\t\t= 0,"),
        (90, 114, ""),
        (213, 213, "\t\tif (req->status || req->actual > sizeof(uvc_event->data.data))\n\t\t\tgoto done;"),
        (220, 220, "done:\n\tcomplete(&uvc->control_idle);\n}"),
        (235, 235, "\tif (le16_to_cpu(ctrl->wLength) > UVC_MAX_REQUEST_SIZE ||\n"
                   "\t    (!(ctrl->bRequestType & USB_DIR_IN) &&\n"
                   "\t     le16_to_cpu(ctrl->wLength) > sizeof(uvc_event->data.data)))"),
        # sunxi_udc acknowledges SET_INTERFACE in the setup IRQ. Let
        # composite complete it once, without a second EP0 status packet
        # from a delayed userspace STREAMON. Record alt 1 before signaling.
        (252, 258, ""),
        (289, 297, ""),
        (324, 324, "\t\t\tlt_disable_ep(&uvc->video);"),
        (341, 341, "\t\tlt_disable_ep(&uvc->video);"),
        (347, 347, "\t\tret = usb_ep_enable(uvc->video.ep);\n\t\tif (ret)\n\t\t\treturn ret;"),
        (349, 349, "\t\tuvc->state = UVC_STATE_STREAMING;\n\t\tmemset(&v4l2_event, 0, sizeof(v4l2_event));"),
        (352, 352, "\t\treturn 0;"),
        (373, 374, "\tlt_disable_ep(&uvc->video);"), (507, 509, ""), (519, 519, ""),
        (522, 527, "\tn_desc = 3;"), (565, 569, ""), (647, 653, ""),
        # This module owns an isolated gadget. usb_function_deactivate()
        # would hold cdev->lock while disconnect re-enters composite_disconnect
        # and takes that same lock on 5.4.61. Use the gadget operations directly.
        (381, 388, "int uvc_function_connect(struct uvc_device *uvc)\n{\n"
                   "\treturn usb_gadget_activate(uvc->func.config->cdev->gadget);\n}"),
        (395, 395, "\tif ((ret = usb_gadget_disconnect(uvc->func.config->cdev->gadget)) < 0)"),
        (745, 745, "\tret = usb_gadget_deactivate(cdev->gadget);\n\tif (ret < 0)\n\t\tgoto error;"),
        (748, 748, "\t\tusb_gadget_activate(cdev->gadget);"),
        # If the app crashed before opening the video node, unbind must
        # also release the initial deactivation before g1 is bound again.
        # USB0 can disconnect while an EP0 data phase is outstanding.
        # The UVC request is private, so composite_dev_cleanup misses it.
        # sunxi also retains ACM's zero-length cdev request without marking
        # setup_pending. UVC is unbound first, while ACM is still alive.
        (886, 886, "\tmutex_lock(&uvc->video.mutex);\n\tuvc->closing = true;\n"
                   "\tmutex_unlock(&uvc->video.mutex);\n"
                   "\tif (!completion_done(&uvc->control_idle))\n"
                   "\t\tusb_ep_dequeue(cdev->gadget->ep0, uvc->control_req);\n"
                   "\twait_for_completion(&uvc->control_idle);\n"
                   "\tif (cdev->req && !strcmp(cdev->gadget->name, \"sunxi_usb_udc\"))\n"
                   "\t\tusb_ep_dequeue(cdev->gadget->ep0, cdev->req);\n"
                   "\tusb_gadget_activate(cdev->gadget);"),
        (945, 945, ""),
        (548, 548, "\t\treturn ERR_PTR(-ENOMEM);"),
        (734, 734, "\tinit_completion(&uvc->control_idle);\n\tcomplete(&uvc->control_idle);\n"
                   "\tuvc->closing = false;"),
        (735, 735, "\tret = v4l2_device_register(&cdev->gadget->dev, &uvc->v4l2_dev);\n\tif (ret) {"),
    ])
    source = folder / "f_uvc.c"
    require("control_ep" not in source.read_text(), "incomplete optional endpoint removal")
    with source.open("a") as out:
        out.write('\nMODULE_VERSION("lithermal-5");\n')

    # Arm EP0 only after userspace has subscribed to the last of the six
    # events. No second opener can disconnect the first owner's stream.
    change(folder / "f_uvc.h", "f0e7ae4222f282283c33993b63a783159734b0b90e7932106f7b24d1992f42a6", [
        (16, 16, "int uvc_function_connect(struct uvc_device *uvc);"),
    ])
    change(folder / "uvc_v4l2.c", "74ad502897e41ddf9a9845ea496a98f83fd64f4cde9a886d9d6df5f998a44d73", [
        (37, 37, "\tint ret;\n\n\tif (uvc->closing)\n\t\treturn -ESHUTDOWN;"),
        (40, 40, "\tif (data->length > sizeof(data->data))\n\t\treturn -EINVAL;\n"
                 "\tif (!try_wait_for_completion(&uvc->control_idle))\n\t\treturn -EBUSY;"),
        # Only sunxi_udc returns -EL2HLT after linking the request. Its
        # completion must return ownership, even if a dequeue raced it.
        (46, 46, "\tret = usb_ep_queue(cdev->gadget->ep0, req, GFP_KERNEL);\n"
                 "\tif (ret == -EL2HLT && !strcmp(cdev->gadget->name, \"sunxi_usb_udc\"))\n"
                 "\t\tusb_ep_dequeue(cdev->gadget->ep0, req);\n"
                 "\telse if (ret < 0)\n\t\tcomplete(&uvc->control_idle);\n\treturn ret;"),
        (201, 207, ""),
        (228, 228, "\tint ret;\n\tstruct uvc_file_handle *h = to_uvc_file_handle(fh);\n\n"
                   "\tif (sub->type < UVC_EVENT_FIRST || sub->type > UVC_EVENT_LAST)"),
        (231, 231, "\tret = v4l2_event_subscribe(fh, sub, 2, NULL);\n"
                   "\tif (ret || sub->type != UVC_EVENT_DATA)\n\t\treturn ret;\n"
                   "\treturn uvc_function_connect(h->device->uvc);"),
        (282, 282, "\tif (test_and_set_bit(0, &uvc->opened))\n\t\treturn -EBUSY;"),
        (293, 293, ""),
    ])

    # This kernel lacks sunxi_udc's conditional UVC/SMP path. Submit ISO
    # requests outside both the VB2 lock and the completion callback.
    change(folder / "uvc.h", "1305f7c8ac7c1a654b1757a53301a098a2d2e0b1dd3927b036ae724ec60a2e9d", [
        (11, 11, "#include <linux/interrupt.h>\n#include <linux/completion.h>"),
        (129, 129, "\tunsigned long opened;\n\tstruct completion control_idle;\n\tbool closing;"),
        (157, 157, ""),
        (159, 159, "extern void lt_disable_ep(struct uvc_video *video);"),
        (160, 160, "extern int uvc_function_connect(struct uvc_device *uvc);"),
        (94, 94, "\tstruct tasklet_struct pump;\n\twait_queue_head_t drained;\n"
                 "\tunsigned int pending;\n\tspinlock_t ep_lock;\n\tbool sending, armed;"),
    ])
    shutil.copyfile(SCRIPTS / "uvc_pump.h", folder / "uvc_pump.h")
    change(folder / "uvc_video.c", "b67d67e48111c21948eefb66761269188698d120839c8276a10e6ee390c07ff4", [
        (128, 224, '#include "uvc_pump.h"'),
        (255, 255, "\tif (video->req_size)\n\t\treturn -EBUSY;"),
        (260, 260, "\tif (req_size < 3 || req_size > 1024)\n\t\treturn -EINVAL;"),
        (291, 350, ""), (356, 356, ""), (366, 369, "\t\tlt_stop(video);"),
        (374, 374, "\tif (video->req_size)\n\t\treturn -EBUSY;"),
        (378, 379, "\tret = uvc_video_alloc_requests(video);\n\tif (ret < 0) {\n"
                   "\t\tuvcg_queue_cancel(&video->queue, 0);\n"
                   "\t\tuvcg_queue_enable(&video->queue, 0);\n\t\treturn ret;\n\t}"),
        (386, 386, "\tlt_start(video);"),
        (397, 397, "\tspin_lock_init(&video->ep_lock);\n\ttasklet_init(&video->pump, lt_pump, (unsigned long)video);\n"
                   "\tinit_waitqueue_head(&video->drained);"),
        (406, 408, "\treturn uvcg_queue_init(&video->queue, V4L2_BUF_TYPE_VIDEO_OUTPUT, &video->mutex);"),
    ])


def exports(kernel):
    # Exact stock ARM Image, __ksymtab followed by __ksymtab_gpl. Entries
    # are (value, name, namespace) absolute addresses, 32 bits each.
    require(sha(kernel) == "253506306090e298bca9c259947929b7af94d29791efe36081840c78f2929110",
            "unknown kernel layout")
    names = set()
    for value, name, namespace in struct.iter_unpack("<III", kernel[0x862e20:0x87b7bc]):
        offset = name - 0xc0008000
        require(0xc0008000 < value < 0xc0c00000 and 0x87b7bc <= offset < 0x8a4000,
                "invalid kernel export")
        if not namespace:
            names.add(kernel[offset:kernel.index(b"\0", offset)].decode("ascii"))
    return names


def verify(tmp, prefix, kernel, module):
    def section(path, name):
        dest = tmp / "section"
        run(prefix + "objcopy", "-O", "binary", "--only-section=" + name, path, dest)
        return dest.read_bytes()

    def vermagic(path):
        fields = section(path, ".modinfo").split(b"\0")
        magic = next((f for f in fields if f.startswith(b"vermagic=")), None)
        require(magic, "missing module metadata")
        return magic

    magic = vermagic(module)
    for rel in REFERENCE:
        old, new = tmp / "original/lib/modules/5.4.61" / Path(rel).name, tmp / "linux" / rel
        original = section(old, ".text")
        require(original and section(new, ".text") == original and vermagic(old) == vermagic(new) == magic,
                "reference driver mismatch: " + rel)
        print(Path(rel).name, ".text", sha(original))
    symbols = {line.split()[-1] for line in run(prefix + "nm", "-u", module).decode().splitlines()}
    missing = symbols - exports(kernel)
    require(symbols and not missing, "unavailable kernel exports: " + ", ".join(sorted(missing)))
    print(magic.decode().strip(), len(symbols), "imports verified")


def prepare(tmp, opt):
    # Verify the exact private copy used by tar before extracting or building.
    archive = tmp / "linux.tar.gz"
    shutil.copyfile(opt.source, archive)
    require(sha(archive.read_bytes()) == SOURCE, "unexpected kernel source tarball")
    linux = tmp / "linux"
    linux.mkdir()
    run("tar", "-xzf", archive, "--strip-components=1", "-C", linux, "--no-same-owner")
    adapt(linux / FUNCTION)
    toolchain = tmp / "toolchain.tar"
    run("git", "-C", opt.sdk.resolve(), "archive", "-o", toolchain, SDK, "--", "target", "toolchain-sunxi-musl")
    run("tar", "-xf", toolchain, "-C", tmp)
    prefix = str(tmp / "toolchain-sunxi-musl/toolchain/bin/arm-openwrt-linux-")
    env = dict(os.environ, ARCH="arm", CROSS_COMPILE=prefix, STAGING_DIR=str(tmp / "target"),
               KBUILD_BUILD_USER="builder", KBUILD_BUILD_HOST="linux", LC_ALL="C",
               KBUILD_BUILD_TIMESTAMP="Thu Feb 16 03:22:55 UTC 2023")
    for key in ("KBUILD_OUTPUT", "KCONFIG_CONFIG", "KBUILD_EXTMOD", "LOCALVERSION", "MAKEFLAGS"):
        env.pop(key, None)

    def make(*args):
        subprocess.run(["make", "-j" + str(opt.jobs), *args], env=env, cwd=linux, check=True)

    return linux, env, make


def build(tmp, opt):
    image = read_source(opt.image)
    entries = index(image)
    kernel, config = kernel_and_config(image, entries)
    _, offset, size = entries[34]
    fex = tmp / "rootfs"
    fex.write_bytes(image[offset:offset+size])
    run("unsquashfs", "-no-progress", "-d", tmp / "original", fex, "lib/modules/5.4.61")
    linux, env, make = prepare(tmp, opt)
    prefix = env["CROSS_COMPILE"]
    (linux / ".config").write_bytes(config)
    make("olddefconfig")
    # This public BSP revision differs on LCD, GPU, UBI and OV5640 options.
    # Reject other config drift, including toolchain drift.
    require(sha((linux / ".config").read_bytes()) ==
            "e7a7676de80f09a0cfc2ff62c1ca9e8ea21f800c551b65ba66f5acd6677170d2",
            "unexpected kernel configuration after olddefconfig")
    make("modules_prepare")
    module = FUNCTION / "usb_f_uvc.ko"
    make("CONFIG_USB_F_UVC=m", str(module), *REFERENCE)
    verify(tmp, prefix, kernel, linux / module)
    data = (linux / module).read_bytes()
    with opt.output.open("xb") as out:
        out.write(data)
    require(opt.output.read_bytes() == data, "module read-back failed")
    print("usb_f_uvc.ko", sha(data))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("image", type=Path, help="unmodified stock PhoenixCard IMG")
    cli.add_argument("source", type=Path, help="local pinned Tina-linux-T113 .tar.gz")
    cli.add_argument("sdk", type=Path, help="local LiThermal_Compiler git repository")
    cli.add_argument("output", type=Path, help="new .ko file")
    cli.add_argument("--jobs", type=int, default=8)
    opt = cli.parse_args()
    require(1 <= opt.jobs <= 128, "invalid job count")
    require(opt.output.suffix == ".ko" and not opt.output.exists(), "choose a new .ko output")
    with tempfile.TemporaryDirectory(prefix="lithermal-module-", dir="/tmp") as work:
        build(Path(work), opt)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        sys.exit("build_uvc_module: " + str(exc))
