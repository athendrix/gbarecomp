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
