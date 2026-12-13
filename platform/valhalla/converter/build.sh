#!/usr/bin/env bash
# Build the converter rune:  build.sh RUNTIME_DIR OUT.rune
#   RUNTIME_DIR  output of `platform/valhalla/build.sh --jit RUNTIME_DIR` (main.wasm, gba_c_abi.h, abi_addrs.txt)
# Needs wasi-sdk (WASI_SDK, default /home/user/deps/wasi-sdk), toml++ (TOMLPP, a checkout with toml.hpp)
# and the valhalla CLI (VALHALLA) for `pack`.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd)
rt=$(cd "$1" && pwd); out=$2
WASI_SDK=${WASI_SDK:-/home/user/deps/wasi-sdk}
TOMLPP=${TOMLPP:?set TOMLPP to the toml++ include dir (contains toml.hpp)}
VALHALLA=${VALHALLA:-/home/user/valhalla/target/testing/valhalla}
work=${WORK:-$(mktemp -d)}; mkdir -p "$work/obj" "$work/pkg"
core=$root/external/arm-recomp-core/profiles/armv4t_gba
cxx="$WASI_SDK/bin/clang++ --target=wasm32-wasip1 --sysroot=$WASI_SDK/share/wasi-sysroot"
cc="$WASI_SDK/bin/clang --target=wasm32-wasip1 --sysroot=$WASI_SDK/share/wasi-sysroot"
flags="-O2 -std=gnu++20 -fno-exceptions -DTOML_EXCEPTIONS=0 -DNDEBUG -w -ffunction-sections -fdata-sections
 -DGBARECOMP_BUILD_PROFILE=\"quick\" -DGBARECOMP_EXECUTION_PROFILE=\"hle\" -DGBARECOMP_NATIVE_RAM_CODE_VIEWS=1 -DGBARECOMP_QA_STOP=0 -DGBARECOMP_DEBUG_RINGS=1
 -I$root/tools/gba_recompile -I$root/src/recompile -I$root/src/armv4t -I$core -I$root/external/arm-recomp-core/include -I$root/src/gba -I$TOMLPP -I$here/../gbacc"
srcs=("$root/tools/gba_recompile/main.cpp:-Dmain=gba_recompile_main -DGBARECOMP_DMA_RAM_HLE=1 -DGBARECOMP_NATIVE_DRAW_JOBS=1"
 "$root/tools/gba_recompile/config.cpp:" "$here/converter.cpp:"
 $(for f in function_finder callback_discovery emit_function c_emit ram_templates codegen_shards dispatch_table_entries; do echo "$root/src/recompile/$f.cpp:"; done)
 $(for f in arm_decode thumb_decode arm_ir interpreter arm_codegen; do echo "$core/$f.cpp:"; done)
 "$root/src/gba/sha1.cpp:" "$root/src/gba/mp2k_native.cpp:"
 ${EXTRA_SRCS:-})
objs=()
for e in "${srcs[@]}"; do
  s=${e%%:*}; x=${e#*:}; o="$work/obj/$(basename "$s" .cpp).o"; objs+=("$o")
  [ "$(basename "$s")" = arm_codegen.cpp ] && x="$x -include $here/wasm_noexcept.h"
  $cxx $flags $x -c "$s" -o "$o" &
done; wait
$cc -DGBACC_NO_SJLJ -O2 -w -ffunction-sections -fdata-sections -c "$here/../gbacc/gbacc.c" -o "$work/obj/gbacc.o"
$cxx -O2 -Wl,--gc-sections -Wl,--strip-all -Wl,-z,stack-size=1048576 -Wl,--initial-memory=33554432 \
  "${objs[@]}" "$work/obj/gbacc.o" ${EXTRA_OBJS:-} -o "$work/pkg/converter.wasm"
cp "$here/manifest.toml" "$work/pkg/manifest.toml"
# the rune's own files are what the converter sees under /self
cp "$rt/main.wasm" "$work/pkg/runtime.wasm"
cp "$rt/gba_c_abi.h" "$rt/abi_addrs.txt" "$here/game_manifest.toml" "$work/pkg/"
echo "converter.wasm: $(stat -c %s "$work/pkg/converter.wasm") bytes; pack dir $work/pkg"
"$VALHALLA" pack "$work/pkg" --wasm "$work/pkg/converter.wasm" -o "$out"
echo "converter rune: $out ($(stat -c %s "$out") bytes)"
