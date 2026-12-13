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

BIOS: none. The bus runs with `enable_native_bios()` (no image) and `BiosHleMode::On`: the native SWI
catalog plus the native Halt/IntrWait/VBlankIntrWait firmware services, boot intro skipped.
SWIs outside that set are not available without a BIOS image.

Not built/stubbed: SDL window, TCP debug server, threads, overlay compiler, mods, netplay and
link sessions, save files (no save chip configured yet), diagnostic replay, `runtime.cpp`.

## Step 1: converter rune (`converter/`, `gbacc/`)

`valhalla convert gbarecomp-converter.rune cart.gba -o cart.rune` turns a cartridge into a playable
rune. The converter is one wasm32-wasip1 module (`converter/converter.cpp`) containing `gba_recompile`
(analyzer + emitter, `main` renamed) and `gbacc`, a small C-to-wasm compiler (`gbacc/`). A same-stem
`cart.toml` next to the cartridge is used as the reviewed config when present (otherwise entry 0x08000000).

Pipeline inside the converter: emitter (`--lang c --tail musttail --program-blob`) -> plain C + `program.bin`
(names, dispatch table, RAM templates, mp2k, ... as data) -> `gbacc` (prelude `gba_c_abi.h` + `recompiled.h` +
shards, runtime data symbols at the fixed addresses in `abi_addrs.txt`) -> `game/code.wasm`.

Produced rune: `main.wasm` (the shared precompiled runtime, built once with `build.sh --jit`),
`game/code.wasm` (generated code), `game/program.bin`, `game/game.gba`, `manifest.toml` (`[features] jit`,
`[jit] required`, quotas scaled from the function count).

Link design (SPEC 21): `code.wasm` imports only `env.memory`, `env.table` and `env.jit_<name>` (the runtime
`runtime_*`/`bus_*` C ABI, wrappers in `jit_exports.cpp`, single source `gba_abi.def`); data symbols
(`g_cpu`, ...) are baked as fixed addresses and checked at startup against the runtime's exported globals
(section 10 of `program.bin`). The runtime maps the module with `vh_asset_map_n` and calls `vh_code_load`
once per window of 256 exports (the same bytes, so intra-instance calls are direct; cross-window calls go
through the table), then builds the dispatch table with `fn = table slot`. The link bookkeeping lives in
scratch memory; after a snapshot restore (generation change) the module is relinked from the code cache.

`gbacc` limits: C99 subset only (no floats, strings, local arrays/structs, address-of-local, enum,
initialised globals, goto into nested blocks); no inlining, almost no optimisation. Trampoline tail style
(`--tail trampoline`) is emitted by the emitter but has no runtime driver yet and gbacc needs musttail.

Build/verify: `tests/valhalla/convert.sh WORKDIR [POC.hall]` (needs `TOMLPP`), gbacc self-test:
`tests/valhalla/gbacc/run.sh`.
