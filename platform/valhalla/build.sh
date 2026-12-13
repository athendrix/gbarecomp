#!/usr/bin/env bash
# Build a statically recompiled GBA program as a Valhalla single-module ROM
# (wasm32-wasip1, reactor): OUT/main.wasm.  See README.md in this directory.
#
#   build.sh GENERATED_DIR OUT_DIR
#     GENERATED_DIR  output of `gba_recompile --rom X.gba --out GENERATED_DIR`
#     OUT_DIR        gets main.wasm (and objects under OUT_DIR/obj)
#   env: WASI_SDK (default /home/user/deps/wasi-sdk), OPT (default -O2), JOBS
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
GEN="$(cd "${1:?generated dir}" && pwd)"; OUT="${2:?out dir}"; mkdir -p "$OUT/obj"; OUT="$(cd "$OUT" && pwd)"
WASI_SDK="${WASI_SDK:-/home/user/deps/wasi-sdk}"
VALHALLA_SDK="${VALHALLA_SDK:-/home/user/valhalla/guest/sdk-c}"   # valhalla.h (MIT/Apache/Zlib), included, never copied
OPT="${OPT:--O2}"; JOBS="${JOBS:-$(nproc)}"
CXX="$WASI_SDK/bin/clang++"
ARC="$ROOT/external/arm-recomp-core"

# Exceptions: the engine uses throw for invariant violations. wasm EH (exnref) is compiled in;
# libc++abi in wasi-sdk has no unwinder, so wasm_stubs.cpp turns a throw into a trap.
CXXFLAGS=(--target=wasm32-wasip1 -mtail-call $OPT -g0 -std=gnu++20 -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false
 -Wno-everything -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_PROCESS_CLOCKS
  -DGBARECOMP_VALHALLA=1 -DGBARECOMP_NO_THREADS=1
  -DGBARECOMP_DEBUG_RINGS=0 -DGBARECOMP_QA_STOP=0 -DGBARECOMP_BUILD_PROFILE=\"valhalla\" -DGBARECOMP_EXECUTION_PROFILE=\"hle\"
  -DGBARECOMP_NATIVE_RAM_CODE_VIEWS=1 -DGBARECOMP_DMA_RAM_HLE=1 -DGBARECOMP_SCANLINE_HLE=1
  -DGBARECOMP_MP2K_SELECTION_HLE=1 -DGBARECOMP_NATIVE_MEMORY=1 -DGBARECOMP_NATIVE_PRESENTATION=1
  -I"$ROOT/src/armv4t" -I"$ARC/profiles/armv4t_gba" -I"$ARC/include" -I"$ROOT/src/gba" -I"$ROOT/src/debug"
  -I"$ROOT/src/runtime" -I"$ROOT/src/recompile" -I"$GEN" -I"$VALHALLA_SDK")

SRC=(
  "$ARC"/profiles/armv4t_gba/{arm_decode,thumb_decode,arm_ir,interpreter}.cpp
  "$ROOT"/src/armv4t/{runtime_arm,runtime_stats,symbol_lookup}.cpp
  "$ROOT"/src/gba/*.cpp
  "$ROOT"/src/runtime/{runtime_bus_bridge,bios_hle,bios_interrupt_hle,generated_dispatch,arm_cpu_bridge,mp2k_runtime,execution_coverage,self_heal_cluster,heal_gate,runtime_arm_default_aborts,mod_function_hooks,codebreaker}.cpp
  "$ROOT"/src/runtime/generated_bios/bios_dispatch_stub.cpp "$HERE"/overlay_stub.cpp "$HERE"/wasm_stubs.cpp "$HERE"/valhalla_host.cpp
  "$GEN"/*.cpp
)
objname() { echo "$OUT/obj/$(echo "$1" | md5sum | cut -c1-8)_$(basename "$1" .cpp).o"; }
compile() { local o; o="$(objname "$1")"
  if [ ! -f "$o" ] || [ "$1" -nt "$o" ] || [ "$HERE/build.sh" -nt "$o" ]; then "$CXX" @"$OUT/flags.rsp" -c "$1" -o "$o" || { echo "FAILED $1" >&2; return 1; }; fi; }
printf '%s\n' "${CXXFLAGS[@]}" | sed 's/"/\\"/g' > "$OUT/flags.rsp"
export -f compile objname; export CXX OUT HERE
printf '%s\n' "${SRC[@]}" | xargs -P "$JOBS" -I{} bash -c 'compile {}'
objs=(); for s in "${SRC[@]}"; do objs+=("$(objname "$s")"); done
"$CXX" --target=wasm32-wasip1 -mtail-call $OPT -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false -mexec-model=reactor -Wl,--strip-all \
  -Wl,-z,stack-size=2097152 -Wl,--export=valhalla_init,--export=valhalla_update,--export=valhalla_render \
  "${objs[@]}" -lwasi-emulated-signal -lwasi-emulated-process-clocks -Wl,--error-limit=0 -o "$OUT/main.wasm"
ls -l "$OUT/main.wasm"
