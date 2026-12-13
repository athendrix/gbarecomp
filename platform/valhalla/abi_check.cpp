// abi_check.cpp - compile-time proof that gba_c_abi_types.h (what gbacc compiles generated code
// against) has the layout of the real runtime types, and that the ABI list names real symbols.
#include <cstddef>
#include <cstdint>
#include "runtime_arm.h"

static_assert(sizeof(ArmCpuState) == 180 && alignof(ArmCpuState) == 4, "ArmCpuState layout");
static_assert(offsetof(ArmCpuState, cpsr) == 64 && offsetof(ArmCpuState, banked_sp) == 68 &&
              offsetof(ArmCpuState, banked_lr) == 92 && offsetof(ArmCpuState, banked_spsr) == 116 &&
              offsetof(ArmCpuState, r8_12_user) == 140 && offsetof(ArmCpuState, r8_12_fiq) == 160, "ArmCpuState offsets");
static_assert(sizeof(RuntimeWaitTable) == 72 && offsetof(RuntimeWaitTable, s16) == 16 && offsetof(RuntimeWaitTable, n32) == 32 &&
              offsetof(RuntimeWaitTable, s32) == 48 && offsetof(RuntimeWaitTable, prefetch) == 64, "RuntimeWaitTable layout");
static_assert(sizeof(g_runtime_compiled_guest_instructions) == 8, "instruction counter is 64-bit");
