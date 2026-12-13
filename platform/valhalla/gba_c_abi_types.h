/* gba_c_abi_types.h - types and inline helpers of the generated-code ABI (see gba_abi.def).
 * Plain C99 without macros: gbacc has no preprocessor.  Layouts must match
 * external/arm-recomp-core/profiles/armv4t_gba/runtime_arm_types.h (checked by abi_check.cpp). */
typedef struct ArmCpuState {
    uint32_t R[16];
    uint32_t cpsr;
    uint32_t banked_sp[6];
    uint32_t banked_lr[6];
    uint32_t banked_spsr[6];
    uint32_t r8_12_user[5];
    uint32_t r8_12_fiq[5];
} ArmCpuState;
typedef struct RuntimeWaitTable {
    uint8_t n16[16];
    uint8_t s16[16];
    uint8_t n32[16];
    uint8_t s32[16];
    uint32_t prefetch;
    uint32_t last_prefetched_pc;
} RuntimeWaitTable;
typedef struct VhFastMem {   /* published by the runtime (valhalla_host.cpp): guest-visible RAM/ROM bases, see gba_rd32 */
    uint32_t iwram, ewram, rom, rom_size, ok;
} VhFastMem;
