// vh_abi_layout.h - fixed linear-memory layout of the generated-code ABI (see gba_abi.def and README "Stable ABI region").
//
// Generated code bakes in the addresses of the runtime variables it touches. So that rebuilding the runtime does not
// invalidate generated code, these addresses do not come from the linker's data layout:
//
//   [0x00000, 0x01000)   unused (null guard)
//   [VH_BOOK_ADDR, +VH_BOOK_SIZE)  the link book (program_loader.cpp): per-function table slots first, read by the
//                        generated cross-window stubs. Not defined by the linker: a fixed region of scratch memory.
//   VH_ABI_BASE ...      the "ABI region": every variable declared GBARECOMP_ABI_VAR (gba_abi.def VAR list), laid out
//                        by the linker first in the first data segment (vh_abi.cpp is the first object, the section is
//                        .rodata.vh_abi, link flags -Wl,--no-merge-data-segments -Wl,--global-base=VH_ABI_BASE).
//                        The ordering depends only on the ABI variables, not on the rest of the runtime;
//                        build.sh checks the result against abi_addrs.expected.
//   above                the rest of the runtime's data, heap and stack.
#pragma once
#define VH_BOOK_ADDR  0x1000u
#define VH_BOOK_SIZE  0x10F000u
#define VH_ABI_BASE   0x110000u   // < 2 MiB: a 3-byte LEB128 offset in generated code, as before
#define VH_MAX_SLOTS  262144u   // = SPEC 21.6 max_slots ceiling
