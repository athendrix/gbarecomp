#!/usr/bin/env bash
# pack.sh MAIN_WASM GAME.gba OUT.hall  -> Valhalla ROM (uses the valhalla CLI)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
VALHALLA="${VALHALLA:-/home/user/valhalla/target/testing/valhalla}"
D="$(mktemp -d)"; trap 'rm -rf "$D"' EXIT
mkdir -p "$D/assets"; cp "${1:?main.wasm}" "$D/main.wasm"; cp "${2:?game.gba}" "$D/assets/game.gba"
cp "${MANIFEST:-$HERE/manifest.toml}" "$D/manifest.toml"
"$VALHALLA" pack "$D" -o "${3:?out.hall}"
