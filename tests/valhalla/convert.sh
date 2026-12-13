#!/usr/bin/env bash
# Step 1 end to end: build the JIT-linked runtime and the converter rune, convert the CC0 homebrew,
# run/check it, verify reproducibility, and compare frames with the POC (static C++) build.
#   tests/valhalla/convert.sh WORKDIR POC_HALL      (POC_HALL from tests/valhalla/run.sh)
# Env: TOMLPP (toml++ include dir), VALHALLA, WASI_SDK.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"; ROOT="$HERE/../.."; W="$(mkdir -p "${1:?workdir}" && cd "$1" && pwd)"
POC="${2:-}"; V="${VALHALLA:-/home/user/valhalla/target/testing/valhalla}"
"$HERE/build_rom.sh" "$W/rom"
"$ROOT/platform/valhalla/build.sh" --jit "$W/jit"
WORK="$W/conv" "$ROOT/platform/valhalla/converter/build.sh" "$W/jit" "$W/gbarecomp-converter.rune"
mkdir -p "$W/in"; cp "$W/rom/pattern.gba" "$W/in/"
time "$V" convert "$W/gbarecomp-converter.rune" "$W/in/pattern.gba" -o "$W/pattern.rune"
"$V" convert "$W/gbarecomp-converter.rune" "$W/in/pattern.gba" --verify "$W/pattern.rune"
"$V" check "$W/pattern.rune"
PRESS=20-60:RIGHT,80-120:DOWN+A
if [ -n "$POC" ]; then
  for n in 1 10 100 300; do
    "$V" run "$POC" --frames $n --press $PRESS --screenshot "$W/a.png" >/dev/null 2>&1
    "$V" run "$W/pattern.rune" --frames $n --press $PRESS --screenshot "$W/b.png" >/dev/null 2>&1
    cmp "$W/a.png" "$W/b.png" && echo "frame $n identical to the POC build"
  done
fi
