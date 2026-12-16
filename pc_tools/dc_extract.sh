#!/bin/bash
# Extract everything the Dreamcast build needs from baseroms/n64-us/baserom.z64.
# Same steps as the decomp's `make setup assets`, minus `make -C tools` (which also
# downloads the IDO N64 compiler; the Dreamcast build never uses it).
#
# usage: pc_tools/dc_extract.sh            (after pc_tools/dc_check_rom.py <dump>)
set -euo pipefail
cd "$(dirname "$0")/.."

V=n64-us
PY=.venv/bin/python3
EX=extracted/$V
J=$(sysctl -n hw.ncpu 2>/dev/null || nproc)
export PATH=/opt/homebrew/bin:$PATH CPATH=/opt/homebrew/include${CPATH:+:$CPATH} LIBRARY_PATH=/opt/homebrew/lib${LIBRARY_PATH:+:$LIBRARY_PATH}

[ -f baseroms/$V/baserom.z64 ] || { echo "No ROM. Run: python3 pc_tools/dc_check_rom.py /path/to/dump.z64"; exit 1; }
[ -x $PY ] || { python3 -m venv .venv && $PY -m pip install -q -U pip && $PY -m pip install -q -r requirements.txt; }

# Host tools (ZAPD, fado, buildtools, audio): cheap no-ops when already built.
MAKE=${MAKE:-$(command -v gmake || command -v make)}  # GNU make: gmake on macOS, make on Linux
for d in ZAPD fado buildtools audio; do "$MAKE" -s -C tools/$d -j"$J"; done

$PY tools/decompress_baserom.py -v $V
$PY tools/extract_baserom.py baseroms/$V/baserom-decompressed.z64 $EX/baserom -v $V
$PY tools/extract_incbins.py $EX/baserom $EX/incbin -v $V
$PY tools/extract_yars.py $EX/baserom -v $V
$PY tools/extract_assets.py $EX/baserom $EX/assets -j"$J" -Z Wno-hardcoded-pointer -v $V
$PY tools/extract_text.py $EX/baserom $EX/text -v $V
$PY tools/extract_audio.py -b $EX/baserom -o $EX -v $V --read-xml

echo "Extracted to $EX"
