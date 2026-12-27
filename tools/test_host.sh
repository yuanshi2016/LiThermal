#!/usr/bin/env bash
# Run all native CTest targets, including the LVGL memory display and Python tools.
set -euo pipefail

usage() {
    printf 'Usage: bash tools/test_host.sh [normal|asan|ubsan|soak]\n'
}

if (( $# > 1 )); then
    usage >&2
    exit 2
fi
mode=${1:-normal}
case "$mode" in
    normal) flags=-O2 ;;
    soak)
        flags=-O2
        minutes=${LITHERMAL_SOAK_MINUTES:-10}
        if [[ ! "$minutes" =~ ^([1-9][0-9]?|1[01][0-9]|120)$ ]]; then
            echo 'LITHERMAL_SOAK_MINUTES must be an integer from 1 through 120' >&2
            exit 2
        fi
        ;;
    asan)
        # A non-PIE test executable avoids ASan shadow collisions under WSL.
        flags='-O1 -g -fno-pie -fno-omit-frame-pointer -fsanitize=address'
        export LDFLAGS="${LDFLAGS:-} -no-pie"
        export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1
        export LSAN_OPTIONS=exitcode=23
        ;;
    ubsan)
        flags='-O1 -g -fno-omit-frame-pointer -fsanitize=undefined -fno-sanitize-recover=all'
        export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
        ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
esac

src="$(cd -- "$(dirname -- "$0")/.." && pwd -P)"
work=$(mktemp -d /tmp/lithermal-host.XXXXXXXX)
trap 'if [[ "$work" == /tmp/lithermal-host.???????? ]]; then rm -rf -- "$work"; fi' EXIT
if [[ -n "${LITHERMAL_APP_REV:-}" ]]; then
    app_rev=$(git -C "$src" rev-parse --verify "$LITHERMAL_APP_REV^{commit}")
    mkdir "$work/source"
    git -C "$src" archive "$app_rev" -- include libs linux_include rlottie_inc src tests tools |
        tar -xf - -C "$work/source"
    src="$work/source"
    printf 'Application %s\n' "$app_rev"
else
    echo 'Application working tree'
fi

# The CMake project also supports ARM builds without Python. Require it on
# the host so a missing interpreter cannot silently drop the tool tests.
python=$(command -v python3) || { echo 'Python 3.7+ required' >&2; exit 1; }
"$python" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 7) else "Python 3.7+ required")'
printf 'Host test mode %s\n' "$mode"
export CFLAGS="${CFLAGS:-} $flags"
export CXXFLAGS="${CXXFLAGS:-} $flags"
cmake -S "$src/tests" -B "$work/build" -DLITHERMAL_UI_TESTS=ON -DPython3_EXECUTABLE="$python"
if [[ "$mode" == soak ]]; then
    cmake --build "$work/build" --target preview_tests --parallel "${JOBS:-4}"
    timeout -k 10 "$((minutes * 60 + 90))" "$work/build/preview_tests" --soak "$minutes"
    exit 0
fi
cmake --build "$work/build" --parallel "${JOBS:-4}"
(cd "$work/build" && ctest --output-on-failure --no-tests=error --parallel 1)
