#!/usr/bin/env bash
# Build the current application from WSL2 or Linux. Never update either checkout.
set -euo pipefail
umask 022
src="$(cd -- "$(dirname -- "$0")/.." && pwd -P)"
compiler="${1:-$src/../LiThermal_Compiler}"
destination="${2:-$src/build}"
revision=$(git -C "$compiler" rev-parse --verify "${LITHERMAL_SDK_REV:-HEAD}^{commit}")
base=$(git -C "$src" rev-parse --verify "${LITHERMAL_APP_REV:-HEAD}^{commit}")
jobs="${JOBS:-8}"

# NTFS checkouts can flatten Git symlinks and case-sensitive header names.
# Export the exact toolchain tree to a private Linux directory.
work=$(mktemp -d /tmp/lithermal-build.XXXXXXXX)
trap 'if [[ "$work" == /tmp/lithermal-build.???????? ]]; then rm -rf -- "$work"; fi' EXIT
mkdir "$work/sdk" "$work/source" "$work/package" "$work/package/UDISK"
git -C "$compiler" archive "$revision" -- target toolchain-sunxi-musl thermalcamera.sh |
    tar -xf - -C "$work/sdk"

# Default to local edits for development. An explicit revision instead builds
# only committed source, with Git line endings even on a Windows checkout.
inputs=(CMakeLists.txt toolchain.cmake include src linux_include rlottie_inc libs tools/BSOD.c)
if [[ -n "${LITHERMAL_APP_REV:-}" ]]; then
    source_kind=git
    version=${base:0:12}
    git -C "$src" archive "$base" -- "${inputs[@]}" | tar -xf - -C "$work/source"
else
    source_kind=working_tree
    version=${base:0:9}+dev
    (cd "$src" && cp -R --parents -- "${inputs[@]}" "$work/source/")
fi
export STAGING_DIR="$work/sdk/target"
prefix="$work/sdk/toolchain-sunxi-musl/toolchain/bin/arm-openwrt-linux-"
# GCC 6 has no -fmacro-prefix-map. Give the compiler relative project
# paths so __FILE__ in assertions never embeds the random staging name.
cat > "$work/relative.sh" <<'LAUNCHER'
set -euo pipefail
src=$1
shift
relative=$(realpath --relative-to="$PWD" "$src")
exec "${@//"$src"/"$relative"}"
LAUNCHER
launcher="bash;$work/relative.sh;$work/source"
epoch=$(git -C "$src" show -s --format=%ct "$base")
cmake -S "$work/source" -B "$work/build" -DROOTPATH="$work/sdk" \
    -DCMAKE_C_COMPILER_LAUNCHER="$launcher" -DCMAKE_CXX_COMPILER_LAUNCHER="$launcher" \
    -DCMAKE_TOOLCHAIN_FILE="$work/source/toolchain.cmake" -DLITHERMAL_REVISION="$version"
cmake --build "$work/build" --target LiThermal --parallel "$jobs"

package="$work/package"
"${prefix}strip" --strip-unneeded -o "$package/UDISK/LiThermal" "$work/build/LiThermal"
"${prefix}gcc" -Os -s -o "$package/UDISK/BSOD" "$work/source/tools/BSOD.c"
cp -- "$work/sdk/thermalcamera.sh" "$package/UDISK/"
chmod 755 "$package"/UDISK/*
(
    cd "$work/source"
    find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > "$package/source.sha256"
)
(
    cd "$package"
    printf 'app_base=%s\napp_source=%s\nsdk_commit=%s\ngcc=%s\n' "$base" "$source_kind" "$revision" \
        "$("${prefix}gcc" -dumpversion)" > build-info.txt
    notices=()
    if [[ -f "$work/source/src/fonts/LICENSE-tools.txt" ]]; then
        notices=(LICENSE-tools.txt)
        cp -- "$work/source/src/fonts/LICENSE-tools.txt" .
    fi
    sha256sum UDISK/* build-info.txt source.sha256 "${notices[@]}" > SHA256SUMS
    sha256sum -c SHA256SUMS
    tar --sort=name --mtime="@$epoch" --numeric-owner --owner=0 --group=0 \
        -cf - UDISK SHA256SUMS source.sha256 build-info.txt "${notices[@]}" | gzip -n > "$work/LiThermal-armhf.tar.gz"
)
mkdir -p -- "$destination"
output=$(mktemp -d "$destination/LiThermal-armhf.XXXXXXXX")
cp -- "$work/LiThermal-armhf.tar.gz" "$output/"
printf 'Built %s\n' "$output/LiThermal-armhf.tar.gz"
