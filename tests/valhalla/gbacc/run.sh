#!/usr/bin/env bash
# gbacc self-test: compile subset.c natively and with gbacc, run both, compare.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"; GB="$HERE/../../../platform/valhalla/gbacc"; W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
clang -O1 -w -o "$W/gbacc" "$GB/gbacc.c" "$GB/gbacc_main.c"
clang -O1 -w -o "$W/native" "$HERE/subset.c" "$HERE/native_main.c"
"$W/native" > "$W/native.out"
printf 'st 0x400\ncounter 0x500\nhooked 0x504\nhook 0x508\n' > "$W/syms.txt"
"$W/gbacc" -s "$W/syms.txt" -o "$W/subset.wasm" "$HERE/subset.c"
wasm-tools validate --features all "$W/subset.wasm"
wasm-tools parse "$HERE/hook.wat" -o "$W/hook.wasm"
node "$HERE/run.mjs" "$W/subset.wasm" "$W/syms.txt" "$W/hook.wasm" > "$W/wasm.out"
if cmp -s "$W/native.out" "$W/wasm.out"; then echo "gbacc self-test: OK ($(wc -l < "$W/native.out") lines identical)"; else diff "$W/native.out" "$W/wasm.out" | head; echo FAIL; exit 1; fi
