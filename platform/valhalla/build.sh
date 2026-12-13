#!/usr/bin/env bash
# Build a statically recompiled GBA program as a Valhalla single-module ROM
# (wasm32-wasip1, reactor): OUT/main.wasm.  See README.md in this directory.
#
#   build.sh GENERATED_DIR OUT_DIR     static: one module with the cartridge code linked in (the POC;
#                                      GENERATED_DIR is C++ or, with --lang c, C shards compiled by clang)
#   build.sh --jit OUT_DIR             shared runtime: no cartridge; the code is loaded at startup from
#                                      game/code.wasm with vh_code_load (SPEC 21), see README.md
#     OUT_DIR        gets main.wasm (and objects under OUT_DIR/obj); --jit also abi_addrs.txt, gba_c_abi.h
#   env: WASI_SDK (default /home/user/deps/wasi-sdk), OPT (default -O2 -mbulk-memory -msimd128), JOBS
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
JIT=0; if [ "${1:-}" = "--jit" ]; then JIT=1; shift; GEN=""; else GEN="$(cd "${1:?generated dir}" && pwd)"; shift; fi
OUT="${1:?out dir}"; mkdir -p "$OUT/obj"; OUT="$(cd "$OUT" && pwd)"
WASI_SDK="${WASI_SDK:-/home/user/deps/wasi-sdk}"
VALHALLA_SDK="${VALHALLA_SDK:-/home/user/valhalla/guest/sdk-c}"   # valhalla.h (MIT/Apache/Zlib), included, never copied
OPT="${OPT:--O2 -mbulk-memory -msimd128}"; JOBS="${JOBS:-$(nproc)}"
CXX="$WASI_SDK/bin/clang++"; CC="$WASI_SDK/bin/clang"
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
  -I"$ROOT/src/runtime" -I"$ROOT/src/recompile" -I"$HERE" -I"$VALHALLA_SDK")
[ -n "$GEN" ] && CXXFLAGS+=(-I"$GEN")
# Shared (--jit) runtime: ABI variables are pinned to a fixed region (vh_abi_layout.h), so the addresses baked into generated
# code survive runtime rebuilds. GBARECOMP_ABI_VAR puts them in .rodata.vh_abi; vh_abi.cpp (first object) and
# --no-merge-data-segments + --global-base=VH_ABI_BASE make that segment the first one, at a known address.
VH_ABI_BASE=$(sed -n 's/^#define VH_ABI_BASE  *\(0x[0-9a-fA-F]*\)u.*/\1/p' "$HERE/vh_abi_layout.h"); VH_BOOK_ADDR=$(sed -n 's/^#define VH_BOOK_ADDR  *\(0x[0-9a-fA-F]*\)u.*/\1/p' "$HERE/vh_abi_layout.h")
[ "$JIT" = 1 ] && CXXFLAGS+=(-DGBA_VALHALLA_JIT=1 "-DGBARECOMP_ABI_VAR=__attribute__((section(\".rodata.vh_abi\")))")
[ -n "${VH_FORCE_INTERP:-}" ] && CXXFLAGS+=(-DGBA_VALHALLA_FORCE_INTERP=1)   # reference: interpreter only (generated code unused)
[ -n "${VH_WINDOW:-}" ] && CXXFLAGS+=(-DGBA_VH_WINDOW=$VH_WINDOW)   # test: smaller windows exercise cross-window calls
# GPU tier (SPEC 6.1): the PPU records per-line state in update, render composes on the GPU (gba_gpu_*.c*).
# VH_GPU=1 builds that variant (declare graphics = "webgpu-compat" in its manifest); VH_GPU=verify also composes on the CPU
# and shows where the GPU output ever differed (all black = identical).
[ -n "${VH_GPU:-}" ] && CXXFLAGS+=(-DGBA_VALHALLA_GPU=1 -DGBARECOMP_VRAM_DIRTY=1)
[ -n "${VH_NOCAP:-}" ] && CXXFLAGS+=(-DGBAGPU_NOCAPTURE=1)
[ "${VH_GPU:-}" = verify ] && CXXFLAGS+=(-DGBA_VALHALLA_GPU_VERIFY=1)
[ -n "${VH_TRACE:-}" ] && CXXFLAGS+=(-DGBA_VALHALLA_TRACE=1)   # debug: ring of recent function entries on a fatal dispatch miss

SRC=(
  "$ARC"/profiles/armv4t_gba/{arm_decode,thumb_decode,arm_ir,interpreter}.cpp
  "$ROOT"/src/armv4t/{runtime_arm,runtime_stats,symbol_lookup}.cpp
  "$ROOT"/src/gba/*.cpp
  "$ROOT"/src/runtime/{runtime_bus_bridge,bios_hle,bios_interrupt_hle,generated_dispatch,arm_cpu_bridge,mp2k_runtime,execution_coverage,self_heal_cluster,heal_gate,runtime_arm_default_aborts,mod_function_hooks,codebreaker}.cpp
  "$ROOT"/src/runtime/generated_bios/bios_dispatch_stub.cpp "$HERE"/overlay_stub.cpp "$HERE"/wasm_stubs.cpp "$HERE"/valhalla_host.cpp
)
if [ "$JIT" = 1 ]; then SRC=("$HERE"/vh_abi.cpp "${SRC[@]}" "$HERE"/program_loader.cpp "$HERE"/jit_exports.cpp "$HERE"/abi_check.cpp)
else SRC+=("$GEN"/*.cpp); fi
CSRC=(); if [ -n "$GEN" ]; then shopt -s nullglob; CSRC=("$GEN"/*.c); shopt -u nullglob; fi
[ -n "${VH_GPU:-}" ] && SRC+=("$HERE"/gba_gpu_capture.cpp) && CSRC+=("$HERE"/gba_gpu_present.c "$VALHALLA_SDK"/valhalla_webgpu.c)
objname() { echo "$OUT/obj/$(echo "$1" | md5sum | cut -c1-8)_$(basename "$1" | sed "s/\\.[a-z]*$//").o"; }
compile() { local o; o="$(objname "$1")"
  if [ ! -f "$o" ] || [ "$1" -nt "$o" ] || [ "$HERE/build.sh" -nt "$o" ]; then "$CXX" @"$OUT/flags.rsp" -c "$1" -o "$o" || { echo "FAILED $1" >&2; return 1; }; fi; }
# changed flags invalidate every object (the objects themselves do not depend on build.sh's mtime for flag-only changes)
printf '%s\n' "${CXXFLAGS[@]}" | sed 's/"/\\"/g' > "$OUT/flags.new"
if ! cmp -s "$OUT/flags.new" "$OUT/flags.rsp" 2>/dev/null; then rm -f "$OUT"/obj/*.o; fi
mv "$OUT/flags.new" "$OUT/flags.rsp"
# C shards (--lang c) go through clang as C99 with the same target and defines.
CFLAGS=(); for f in "${CXXFLAGS[@]}"; do case "$f" in -std=*|-fwasm-exceptions|-mllvm|-wasm-use-legacy-eh=false) ;; *) CFLAGS+=("$f");; esac; done
printf '%s\n' "${CFLAGS[@]}" -std=gnu11 -Wno-everything | sed 's/"/\\"/g' > "$OUT/cflags.rsp"
compile_c() { local o; o="$(objname "$1")"
  if [ ! -f "$o" ] || [ "$1" -nt "$o" ] || [ "$HERE/build.sh" -nt "$o" ]; then "$CC" @"$OUT/cflags.rsp" -x c -c "$1" -o "$o" || { echo "FAILED $1" >&2; return 1; }; fi; }
export -f compile compile_c objname; export CXX CC OUT HERE
printf '%s\n' "${SRC[@]}" | xargs -P "$JOBS" -I{} bash -c 'compile {}'
[ ${#CSRC[@]} -gt 0 ] && printf '%s\n' "${CSRC[@]}" | xargs -P "$JOBS" -I{} bash -c 'compile_c {}'
objs=(); for s in "${SRC[@]}" "${CSRC[@]}"; do objs+=("$(objname "$s")"); done
LINKX=(); if [ "$JIT" = 1 ]; then
  LINKX+=(-Wl,--export-table,--growable-table -Wl,--no-merge-data-segments "-Wl,--global-base=$((VH_ABI_BASE))")
  # data symbols generated code reads/writes: exported as immutable globals so their addresses can be read back
  # (g_vh_book is not a linker symbol: it is the fixed region at VH_BOOK_ADDR)
  while read -r name; do [ "$name" = g_vh_book ] || LINKX+=("-Wl,--export=$name"); done < <(sed -n 's/^VAR(\([A-Za-z0-9_]*\),.*/\1/p' "$HERE/gba_abi.def")
fi
"$CXX" --target=wasm32-wasip1 -mtail-call $OPT -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false -mexec-model=reactor -Wl,--strip-all \
  -Wl,-z,stack-size=2097152 -Wl,--export=valhalla_init,--export=valhalla_update,--export=valhalla_render \
  "${LINKX[@]}" "${objs[@]}" -lwasi-emulated-signal -lwasi-emulated-process-clocks -Wl,--error-limit=0 -o "$OUT/main.wasm"
ls -l "$OUT/main.wasm"

if [ "$JIT" = 1 ]; then
  # abi_addrs.txt: `name 0xADDR` per VAR (generated code is compiled against these fixed addresses).
  "${WASM_TOOLS:-wasm-tools}" print "$OUT/main.wasm" > "$OUT/main.wat"
  : > "$OUT/abi_addrs.txt"
  while read -r name; do
    if [ "$name" = g_vh_book ]; then printf '%s 0x%x\n' "$name" "$((VH_BOOK_ADDR))" >> "$OUT/abi_addrs.txt"; continue; fi
    g="$(grep -o "(export \"$name\" (global [0-9]*))" "$OUT/main.wat" | grep -o '[0-9]*' | tail -1)"
    addr="$(grep -E "^\s*\(global \(;$g;\)" "$OUT/main.wat" | grep -o 'i32.const [0-9]*' | grep -o '[0-9]*$')"
    [ -n "$addr" ] || { echo "no address for $name" >&2; exit 1; }
    printf '%s 0x%x\n' "$name" "$addr" >> "$OUT/abi_addrs.txt"
  done < <(sed -n 's/^VAR(\([A-Za-z0-9_]*\),.*/\1/p' "$HERE/gba_abi.def")
  rm -f "$OUT/main.wat"
  # The layout is part of the generated-code ABI: refuse a runtime whose ABI variables moved (new/changed VARs need the table
  # updated on purpose: copy abi_addrs.txt over abi_addrs.expected and regenerate cartridges).
  if ! cmp -s "$OUT/abi_addrs.txt" "$HERE/abi_addrs.expected"; then
    echo "ABI address table differs from $HERE/abi_addrs.expected:" >&2; diff "$HERE/abi_addrs.expected" "$OUT/abi_addrs.txt" >&2 || true
    [ -n "${VH_ABI_UPDATE:-}" ] && cp "$OUT/abi_addrs.txt" "$HERE/abi_addrs.expected" || exit 1
  fi
  # gba_c_abi.h: the prelude gbacc compiles generated code against (declarations from gba_abi.def).
  "$CC" -E -P -x c - -o "$OUT/gba_c_abi.h" <<EOP
#define FN(ret, name, params, args) ret name params;
#define VAR(name, ...) extern __VA_ARGS__;
#include "$HERE/gba_c_abi_types.h"
#include "$HERE/gba_abi.def"
#include "$HERE/gba_c_abi_inline.h"
EOP
  cat "$OUT/abi_addrs.txt"
fi
