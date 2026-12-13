/* Inline helpers (after the declarations): semantics of runtime_arm.h / runtime_wait_inline.h. */
static inline uint32_t cpsr_n(void) { return (g_cpu.cpsr & 0x80000000u) ? 1u : 0u; }
static inline uint32_t cpsr_z(void) { return (g_cpu.cpsr & 0x40000000u) ? 1u : 0u; }
static inline uint32_t cpsr_c(void) { return (g_cpu.cpsr & 0x20000000u) ? 1u : 0u; }
static inline uint32_t cpsr_v(void) { return (g_cpu.cpsr & 0x10000000u) ? 1u : 0u; }
static inline int runtime_trace_enabled(void) { return g_runtime_trace_enabled != 0u; }
static inline uint32_t runtime_refill_cycles(uint32_t target_pc, uint32_t thumb) {
    uint32_t region = target_pc >> 24;
    if (region > 15u) return 0u;
    if (thumb) return (uint32_t)g_runtime_waits.n16[region] + (uint32_t)g_runtime_waits.s16[region];
    return (uint32_t)g_runtime_waits.n32[region] + (uint32_t)g_runtime_waits.s32[region];
}
static inline uint32_t runtime_prefetch_adjust(uint32_t wait, uint32_t addr, uint32_t pc, uint32_t thumb) {
    if (!g_runtime_waits.prefetch || addr >= 0x08000000u) return 0u;
    return runtime_prefetch_stall_delta(wait, pc, thumb);
}
