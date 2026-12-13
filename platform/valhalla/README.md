# Valhalla platform (proof of concept)

Builds a statically recompiled GBA program as a Valhalla single-module ROM
(`main.wasm`, wasm32-wasip1 reactor, wasi-sdk >= 29). Native builds are unaffected: nothing here is
referenced from `CMakeLists.txt`, and the only shared-source change is that
`src/armv4t/runtime_arm.h` selects the guaranteed-tail-call dispatch macros when
`GBARECOMP_VALHALLA` is defined (as it already does for Emscripten).

    tests/valhalla/run.sh WORKDIR       # gba_recompile -> homebrew ROM -> recompile -> wasm -> pattern.hall
    valhalla run WORKDIR/pattern.hall --frames 300 --screenshot out.png
    valhalla check WORKDIR/pattern.hall

Pieces:

- `build.sh GEN_DIR OUT_DIR`: compiles armv4t + gba + a subset of `src/runtime` + the generated
  code + the files below with `clang++ --target=wasm32-wasip1 -mtail-call -fwasm-exceptions`.
- `valhalla_host.cpp`: replaces `run_game`. `valhalla_update` = one GBA frame (dispatch until the
  next VBlank start, as `step_frame`), buttons -> KEYINPUT, audio drained and resampled to 48 kHz;
  `valhalla_render` converts the latched RGB24 frame to RGBA and calls `fb_present(240x160)`.
  The cartridge is read from `assets/game.gba`.
- `overlay_stub.cpp`: no self-heal overlays (no dlopen/threads/compiler in wasm). Dispatch misses
  fall to the ARMv4T interpreter bridge, which stays counted as interpreted code.
- `wasm_stubs.cpp`: wasi-sdk's libc++abi has no unwinder; a `throw` (invariant violations only)
  becomes a logged trap.
- `pack.sh`, `manifest.toml`: `valhalla pack` wrapper.

BIOS: none. The bus runs with `enable_native_bios()` (no image) and `BiosHleMode::Native`: the native SWI
catalog (including SoftReset and RegisterRamReset) plus the native Halt/IntrWait/VBlankIntrWait firmware
services, boot intro skipped. SWIs outside that set abort loudly: they need a BIOS image.

Save chip: the chip type comes from the SDK signature in the cartridge (SRAM, Flash 512K/1M, EEPROM). Its
contents live in Valhalla save slot 0, flushed once the game has stopped writing for 8 frames, and are seeded
from `game/initial.sav` (the converter puts a same-stem `cart.sav` there) while the player has no slot-0 save.
A 16-byte RTC footer after the chip image is ignored.

Not built/stubbed: SDL window, TCP debug server, threads, overlay compiler, mods, netplay and
link sessions, diagnostic replay, `runtime.cpp`.

## Step 1: converter rune (`converter/`, `gbacc/`)

`valhalla convert gbarecomp-converter.rune cart.gba -o cart.rune` turns a cartridge into a playable
rune. The converter is one wasm32-wasip1 module (`converter/converter.cpp`) containing `gba_recompile`
(analyzer + emitter, `main` renamed) and `gbacc`, a small C-to-wasm compiler (`gbacc/`). A same-stem
`cart.toml` next to the cartridge is used as the reviewed config when present (otherwise entry 0x08000000).

Pipeline inside the converter: emitter (`--lang c --tail musttail --program-blob`) -> plain C + `program.bin`
(names, dispatch table, RAM templates, mp2k, ... as data) -> `gbacc` (prelude `gba_c_abi.h` + `recompiled.h` +
shards, runtime data symbols at the fixed addresses in `abi_addrs.txt`) -> `game/code.wasm`.

Produced rune: `main.wasm` (the shared precompiled runtime, built once with `build.sh --jit`),
`game/code_NNN.wasm` (generated code, one module per window of 256 functions), `game/program.bin`, `game/game.gba`,
`manifest.toml` (`[features] jit`, `[jit] required`, quotas scaled from the function count and clamped to the SPEC 21.6
ceilings: 262144 slots, 16384 modules, 512 MB of wasm, 4096 KB per module, 16384 KB per `vh_code_load` call).

Link design (SPEC 21): the functions (program.bin name order) are cut into windows of 256. Each window is its own
module `game/code_NNN.wasm` that exports exactly its functions and imports only `env.memory`, `env.table` and
`env.jit_<name>` (the runtime `runtime_*`/`bus_*` C ABI, wrappers in `jit_exports.cpp`, single source `gba_abi.def`).
A call into another window is a stub in the caller's module doing `return_call_indirect` through the table slot the
loader keeps at `g_vh_book.slot[function index]`; static prelude helpers are copied into every window. Data symbols
(`g_cpu`, ...) are baked as fixed addresses and checked at startup against the runtime's exported globals (section 10
of `program.bin`), so a converter and a runtime from different builds refuse to start.

The runtime maps one window at a time into a single buffer (`vh_asset_map_n`) and calls `vh_code_load` per window. Compiling
is deterministic and blocks the calling tick (SPEC 21.4); the only `BUSY` is the byte budget `jit.max_kb_per_call`, after which
linking continues on later ticks and `valhalla_update` skips the tick until every window is in; the dispatch tables and the
native RAM image are bound only then. Compiled windows are cached on disk across runs (`$VALHALLA_HOME/jitcache`,
`VH_NO_JIT_CACHE=1` disables). After a snapshot restore (generation change) the windows are relinked from the host's cache by
hash. All link bookkeeping lives in scratch memory.

### Stable ABI region (`vh_abi_layout.h`, `gba_abi.def`)

Generated code bakes in the addresses of the runtime variables it touches (`VAR` entries of `gba_abi.def`). They no longer
depend on how the rest of the runtime is laid out, so rebuilding the runtime (any source change, flags, a new wasi-sdk) does
not invalidate generated code or force a regeneration:

- the link book (`g_vh_book`, one table slot per function, up to `VH_MAX_SLOTS` = 262144) is a fixed region at `VH_BOOK_ADDR`
  that the linker never touches (`--global-base` starts above it);
- every other ABI variable is defined with `GBARECOMP_ABI_VAR` (a `.rodata.vh_abi` section attribute in `--jit` builds, empty
  elsewhere). `vh_abi.cpp` is the first object on the link line and `-Wl,--no-merge-data-segments -Wl,--global-base=VH_ABI_BASE`
  make that segment the first data segment, so the variables sit at fixed offsets from `VH_ABI_BASE`;
- `build.sh --jit` compares the resulting `abi_addrs.txt` with the checked-in `abi_addrs.expected` and fails on any difference
  (`VH_ABI_UPDATE=1` rewrites it when a `VAR` is added on purpose; cartridges must then be regenerated). Startup still checks
  the addresses baked into `program.bin` against the runtime, so a mismatch refuses to start instead of misbehaving.

`build.sh` now also rebuilds every object when the compile flags change (it used to need a clean build).

`gbacc` limits: C99 subset only (no floats, strings, local arrays/structs, address-of-local, enum, initialised globals,
goto into nested blocks); almost no optimisation. gbacc inlines small static callees (the prelude helpers
below) into their call sites; the converter turns that on (`gbacc_inline`; CLI `--inline` / `--no-inline`): speed first, roughly
70 % more code on a retail-size game for a few percent to ~10 % lower ms/tick. Trampoline tail
style (`--tail trampoline`) is emitted by the emitter but has no runtime driver yet and gbacc needs musttail.

Retail-size notes (measured on a 16 MiB Thumb cartridge): with gbacc inlining, generated wasm is about 3 KB per function
(197 MB for 56 k functions; 303 MB in 392 windows for 88 k functions once mid-function return/switch targets seen as
self-heal dispatch misses are added as `[[extra_func]]` seeds, which also removes most interpreter time: interpreted
instructions fell from ~10 % to ~4 % of the run, all of it in the intro/title). Cold Cranelift compile of the first load is
about a minute (cache hits afterwards: ~0.5 s); a restore relinks every window from the host cache, but the per-call byte
budget (`max_kb_per_call`, at most 16 MB, cache hits counted) spreads that over ~20-30 ticks during which `valhalla_update`
skips the tick, so `valhalla check` (rollback determinism) cannot pass on a cartridge this large until Valhalla stops
charging cache hits against that budget. Valhalla's epoch interruption (checks at every function entry and loop header) costs
about 10 % on the small test ROM and about 20 % on the retail-size game (2.6 -> 2.1 ms/tick in the overworld).
Build switches: `VH_TRACE=1` (ring of recent function entries on a fatal dispatch miss,
self-heal per-PC diagnostics), `VH_FORCE_INTERP=1` (interpreter-only reference), `VH_WINDOW=N` (smaller windows to exercise
cross-window calls). The host logs static vs interpreted instruction counts every 600 frames.

Build/verify: `tests/valhalla/convert.sh WORKDIR [POC.hall]` (needs `TOMLPP`), gbacc self-test:
`tests/valhalla/gbacc/run.sh`.

## Generated-code prelude (`gba_c_abi_types.h`, `gba_c_abi_inline.h`)

The emitter (`--lang c`) calls static-inline helpers defined in the prelude instead of runtime functions, so nothing crosses
the module boundary on the hot paths: `gba_rd8/16/32`, `gba_wr8/16/32` (IWRAM, EWRAM and plain cartridge ROM are accessed
directly in linear memory, everything else goes through `bus_*`), `gba_mem_cycles`, `gba_cond`, the flag setters `gba_nz`,
`gba_nzc_logic`, `gba_nzcv_add/sub/adc/sbc`, `cpsr_n/z/c/v`, `runtime_prefetch_adjust` and the RAM-code guards
`gba_ram_match(_m)`. `g_vh_fast` (`vh_fast_mem.h`, an ABI variable) is published by the runtime each tick with the guest-visible
IWRAM/EWRAM/ROM bases; `g_vh_fast.ok` is 0 whenever bus hooks are installed, which sends every access through the bus.
Emitter switches: `--c-exact` keeps every per-instruction guard of the exact emission (block-boundary checks on non-leader
instructions); `--c-keep-trace` keeps the memory-write trace calls. The default drops both because the Valhalla host has no
per-instruction observers.

## GPU tier (`VH_GPU=1`): record in update, compose in render

`VH_GPU=1 build.sh GEN OUT` builds a variant whose PPU no longer composes pixels during `valhalla_update`.
Pack it with `manifest_gpu.toml` (`graphics = "webgpu-compat"`); the default build and manifest are unchanged
CPU (fb2d) builds. `tests/valhalla/gpu_verify.sh WORKDIR` builds and checks both on the CC0 homebrews.

- **Record** (`gba_gpu_capture.cpp`, `gba_gpu_rec.h`; hooks `GbaPpu::LineSink`, `GBARECOMP_VRAM_DIRTY`): per
  scanline a 128-byte record (IO 0x00-0x5F, DISPCNT, and the *per-line latched* BG2/BG3 affine start
  coordinates as full int32), plus palette/OAM 1 KB snapshots stored only when they differ from the previous
  line (at most 160 each), and VRAM versions. VRAM is shadowed (96 KB); the bus keeps a 32-byte-block dirty
  bitmap, and a mid-frame change logs the old block contents as undo entries and bumps a version counter, so
  render can reconstruct VRAM as of any line. Limits: 8 VRAM versions and 2048 changed blocks per frame; a frame
  exceeding them is "hybrid": lines already recorded go through the GPU, the rest are composed by the CPU
  compositor and uploaded as RGB rows. So output is always exact. The record is scratch (zeroed in
  snapshots, never read by guest code), so state hashes, rollback and replay are unaffected.
- **Render** (`gba_gpu_present.c`, WGSL, webgpu.h only, WebGL2/GLES3.0 limits: vertex+fragment, a 16-byte
  uniform, integer textures via `textureLoad`, no compute/storage): pass 1 builds per-line sprite lists, pass 2
  is a fragment shader per pixel (text/affine BG, modes 0-5, sprites incl. affine/semi-transparent/OBJ window,
  windows, blend/brighten/darken). Only changed 1 KB VRAM rows are uploaded.
- **Exactness**: mirrors the CPU fast compositor including its quirks. Mosaic is not implemented by the CPU
  renderer, so it is not by the GPU path either (same output). `VH_GPU=verify` also composes on the CPU and
  accumulates |GPU-CPU| over all frames; the last frame is all black iff every rendered frame was identical.
- `VH_NOCAP=1` (measurement only) skips recording and composing, giving the update-cost floor.
- Valhalla has no GPU->fb2d fallback within one ROM (a GPU-tier ROM fails to instantiate without an adapter), so
  ship the fb2d build as the fallback ROM.
