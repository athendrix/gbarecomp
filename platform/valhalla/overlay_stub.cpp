// The g++/TinyCC "self-heal overlay" DLL path cannot exist in wasm (no dlopen, no threads, no
// compiler): every miss of the static dispatch tables is served by the ARMv4T interpreter
// bridge (arm_cpu_bridge.cpp), exactly as with GBARECOMP_SELFHEAL_RECOMPILE=0 natively.
// Interpreted code stays visible in the coverage counters.
#include <cstdint>
#include <string>
#include "overlay_loader.h"
#include "multiplayer_slice.h"

extern "C" int overlay_try_dispatch(uint32_t, int) { return 0; }
namespace gbarecomp {
void overlay_loader_init(const std::string&, const std::string&, const gba::GbaBios*) {}
void overlay_loader_shutdown() {}
bool overlay_request_compile(uint32_t, bool) { return false; }
void overlay_drain_ready() {}
bool overlay_query(uint32_t, bool, uint64_t*) { return false; }
uint64_t overlay_game_thread_compile_ns() { return 0; }
void overlay_counters(uint64_t* a, uint64_t* b, uint64_t* c, uint64_t* d) {
    if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; if (d) *d = 0;
}
bool overlay_enabled() { return false; }
bool overlay_was_enabled() { return false; }
bool multiplayer_slice_safe(const gba::GbaBus&, const ArmCpuState&) { return false; }
}
