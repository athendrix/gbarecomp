// wasm32-wasip1 support shims for the gbarecomp runtime (Valhalla build only).
//
// wasi-sdk's libc++abi has no unwinder: the engine's `throw`s (invariant violations only)
// become a trap with the message in the ROM log.
#include <cstdio>
#include <cstdlib>
#include "valhalla.h"

extern "C" {
void* __cxa_allocate_exception(size_t n) { return std::malloc(n); }
void __cxa_free_exception(void* p) { std::free(p); }
[[noreturn]] void __cxa_throw(void*, void*, void (*)(void*)) {
    vh_log("gbarecomp: C++ exception thrown (invariant violation); aborting");
    std::abort();
}
}

// Landing-pad plumbing referenced by compiled catch blocks; unreachable because __cxa_throw traps.
extern "C" {
void* __cxa_begin_catch(void*) { std::abort(); }
void __cxa_end_catch(void) {}
[[noreturn]] void __cxa_rethrow(void) { std::abort(); }
unsigned _Unwind_CallPersonality(void*) { return 0; }
struct { void* a; unsigned b; void* c; } __wasm_lpad_context;
// WASI has no processes; run-time artefact names only.
int getpid(void) { return 1; }
}
