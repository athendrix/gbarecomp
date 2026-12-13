#!/usr/bin/env bash
# End-to-end: build gba_recompile (native), the homebrew, recompile, build wasm, pack.
#   tests/valhalla/run.sh WORKDIR   -> WORKDIR/pattern.hall
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"; ROOT="$HERE/../.."; W="$(mkdir -p "${1:?workdir}" && cd "$1" && pwd)"
if [ ! -x "$W/native/gba_recompile" ]; then
  cmake -S "$ROOT" -B "$W/native" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ >/dev/null
  ninja -C "$W/native" gba_recompile
fi
"$HERE/build_rom.sh" "$W/rom"
"$W/native/gba_recompile" --rom "$W/rom/pattern.gba" --entry 0x08000000 --config "$W/rom/pattern.toml" --out "$W/gen"
"$ROOT/platform/valhalla/build.sh" "$W/gen" "$W/wasm"
"$ROOT/platform/valhalla/pack.sh" "$W/wasm/main.wasm" "$W/rom/pattern.gba" "$W/pattern.hall"
