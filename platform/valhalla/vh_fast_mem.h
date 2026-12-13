// vh_fast_mem.h - guest-visible memory bases for the inline fast paths in generated code (gba_rd32 etc. in
// gba_c_abi_inline.h; layout mirrored in gba_c_abi_types.h). Defined in valhalla_host.cpp.
#pragma once
#include <cstdint>
struct VhFastMem { uint32_t iwram, ewram, rom, rom_size, ok; };
static_assert(sizeof(VhFastMem) == 20, "VhFastMem layout (gba_c_abi_types.h)");
extern "C" VhFastMem g_vh_fast;
