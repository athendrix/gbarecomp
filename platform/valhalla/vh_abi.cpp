// vh_abi.cpp - must be the FIRST object on the link line (build.sh): its marker opens the ".rodata.vh_abi" data segment
// that the other ABI variables (GBARECOMP_ABI_VAR) append to, so the region starts at --global-base (vh_abi_layout.h).
#include <cstdint>
extern "C" __attribute__((section(".rodata.vh_abi"), used)) char g_vh_abi_magic[16] = {'V', 'H', 'G', 'B', 'A', 'A', 'B', 'I', '1', 0, 0, 0, 0, 0, 0, 0};
