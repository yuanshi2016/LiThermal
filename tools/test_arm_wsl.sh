#!/usr/bin/env bash
# Run the application tests on the compiler repository's ARM libraries.
# The board, application checkout and SDK checkout are left untouched.
set -euo pipefail
src="$(cd -- "$(dirname -- "$0")/.." && pwd -P)"
compiler="${1:-$src/../LiThermal_Compiler}"
sdk_rev=$(git -C "$compiler" rev-parse --verify "${LITHERMAL_SDK_REV:-HEAD}^{commit}")
qemu=$(command -v qemu-arm || command -v qemu-arm-static) || {
    echo 'qemu-arm or qemu-arm-static is required.' >&2
    exit 1
}
work=$(mktemp -d /tmp/lithermal-test.XXXXXXXX)
trap 'if [[ "$work" == /tmp/lithermal-test.???????? ]]; then rm -rf -- "$work"; fi' EXIT
mkdir "$work/sdk" "$work/qemu"
git -C "$compiler" archive "$sdk_rev" -- target toolchain-sunxi-musl | tar -xf - -C "$work/sdk"
printf 'SDK %s\n' "$sdk_rev"
if [[ -n "${LITHERMAL_APP_REV:-}" ]]; then
    app_rev=$(git -C "$src" rev-parse --verify "$LITHERMAL_APP_REV^{commit}")
    mkdir "$work/source"
    git -C "$src" archive "$app_rev" -- include libs linux_include rlottie_inc src tests toolchain.cmake tools/tina_image.py tools/tina/uvc_pump.h |
        tar -xf - -C "$work/source"
    src="$work/source"
    printf 'Application %s\n' "$app_rev"
else
    echo 'Application working tree'
fi
export STAGING_DIR="$work/sdk/target"
toolchain="$work/sdk/toolchain-sunxi-musl/toolchain"
lib="$STAGING_DIR/usr/lib"
if [[ ! -e "$lib/librlottie.so.0" ]]; then
    ln -s "$lib/librlottie.so" "$work/qemu/librlottie.so.0"
fi
# A sysroot passed via -L can redirect open("/") and break openat() on a
# temporary test album. Use an explicit musl loader and keep the host root.
runner="$qemu;-cpu;cortex-a7;-L;/;-E;LD_LIBRARY_PATH=$work/qemu:$lib:$STAGING_DIR/lib:$toolchain/lib;$toolchain/lib/ld-musl-armhf.so.1"
if [[ -n "${LITHERMAL_TINA_IMG:-}" ]]; then
    python3 -B "$src/tools/tina_image.py" "$LITHERMAL_TINA_IMG" --runtime "$work/board"
    sysroot="$work/board/sysroot"
    runner="$qemu;-cpu;cortex-a7;-L;/;-E;LD_LIBRARY_PATH=$sysroot/usr/lib:$sysroot/lib;$sysroot/lib/libc.so"
    echo "Using the original Tina runtime under QEMU"
fi
cmake -S "$src/tests" -B "$work/build" -DLITHERMAL_UI_TESTS=ON -DROOTPATH="$work/sdk" \
    -DCMAKE_TOOLCHAIN_FILE="$src/toolchain.cmake" -DCMAKE_CXX_FLAGS=-O2 \
    -DCMAKE_CROSSCOMPILING_EMULATOR="$runner"
cmake --build "$work/build" --parallel "${JOBS:-8}"
(cd "$work/build" && ctest --output-on-failure --no-tests=error)
