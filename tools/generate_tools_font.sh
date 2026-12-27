#!/usr/bin/env bash
# Developer-only, offline. Input is SourceHanSansCN-Normal.otf from
# https://github.com/adobe-fonts/source-han-sans/tree/a4f7cf94edfb9d7ffbdfc4841de276358bd7e0f2/SubsetOTF/CN
# The converter is lv_font_conv 1.5.3. The generated source is checked in.
set -euo pipefail
cd "$(dirname "$0")/.."
source_file="${1:?Pass an absolute path to SourceHanSansCN-Normal.otf}"
printf '%s  %s\n' 9fc9ad5b64f086a2b342087865623923c216e346f879142a84df37c7ffd323c5 "$source_file" | sha256sum -c -
work=$(mktemp -d /tmp/lithermal-font.XXXXXXXX)
trap 'if [[ "$work" == /tmp/lithermal-font.???????? ]]; then rm -rf -- "$work"; fi' EXIT
cp -- "$source_file" "$work/CN.otf"
symbols=$(python3 - <<'PY'
from pathlib import Path
texts = [Path('src/ui/menu/deviceTools.cpp').read_text('utf-8')]
print(''.join(sorted({c for c in ''.join(texts) if 127 < ord(c)} | {'°'})))
PY
)
(
    cd "$work"
    lv_font_conv --bpp 2 --size 16 --font CN.otf -r 0x20-0x7e --symbols "$symbols" \
        --format lvgl --lv-include lvgl.h --no-kerning --no-compress --no-prefilter -o ui_font_tools16.c
)
{
    echo '/* Derived from Source Han Sans CN. See LICENSE-tools.txt (SIL OFL 1.1). */'
    python3 - "$work/ui_font_tools16.c" <<'PY'
from pathlib import Path
import sys
print("\n".join(line.rstrip() for line in Path(sys.argv[1]).read_text().rstrip().splitlines()))
PY
} > src/fonts/ui_font_tools16.c
