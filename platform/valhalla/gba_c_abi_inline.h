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
/* GamePak prefetch-buffer stall delta: runtime_wait_model.h rwt_prefetch_stall over g_runtime_waits (the same table the
 * runtime reads), so no call out of the module. */
static inline uint32_t gba_prefetch_delta(uint32_t wait0, uint32_t insn_pc, uint32_t thumb) {
    uint32_t region = insn_pc >> 24;
    if (g_runtime_shadow_tick) return runtime_prefetch_stall_delta(wait0, insn_pc, thumb);
    if (region < 8u || region > 13u) return 0u;
    int32_t wait = (int32_t)wait0;
    uint32_t pc = insn_pc + (thumb ? 4u : 8u);
    int32_t previous_loads = 0;
    int32_t max_loads = 8;
    uint32_t dist = g_runtime_waits.last_prefetched_pc - pc;
    if (dist < 16u) { previous_loads = (int32_t)(dist >> 1); max_loads -= previous_loads; }
    int32_t s = (int32_t)g_runtime_waits.s16[region];
    int32_t stall = s + 1;
    int32_t loads = 1;
    while (stall < wait && loads < max_loads) { stall += s; loads++; }
    g_runtime_waits.last_prefetched_pc = pc + 2u * (uint32_t)(loads + previous_loads - 1);
    if (stall > wait) wait = stall;
    wait -= (int32_t)g_runtime_waits.n16[region] - s;
    wait -= stall;
    return (uint32_t)(wait - (int32_t)wait0);
}
static inline uint32_t runtime_prefetch_adjust(uint32_t wait, uint32_t addr, uint32_t pc, uint32_t thumb) {
    if (!g_runtime_waits.prefetch || addr >= 0x08000000u) return 0u;
    return gba_prefetch_delta(wait, pc, thumb);
}
/* Data-access cycles: gba_waitstates.cpp waits_access_cycles over the same table. */
static inline uint32_t gba_mem_cycles(uint32_t addr, uint32_t width, uint32_t seq) {
    uint32_t region = addr >> 24;
    if (region > 15u) return 1u;
    if (region >= 14u) return 1u + (uint32_t)g_runtime_waits.n16[region];
    if (width == 4u) return 1u + (uint32_t)(seq ? g_runtime_waits.s32[region] : g_runtime_waits.n32[region]);
    return 1u + (uint32_t)(seq ? g_runtime_waits.s16[region] : g_runtime_waits.n16[region]);
}
/* Condition codes and flag setters: runtime_arm.cpp arm_cond_passes / arm_set_*. */
static inline int gba_cond(unsigned cond) {
    uint32_t p = g_cpu.cpsr;
    uint32_t n = (p >> 31) & 1u, z = (p >> 30) & 1u, c = (p >> 29) & 1u, v = (p >> 28) & 1u;
    switch (cond & 15u) {
    case 0: return z != 0u;
    case 1: return z == 0u;
    case 2: return c != 0u;
    case 3: return c == 0u;
    case 4: return n != 0u;
    case 5: return n == 0u;
    case 6: return v != 0u;
    case 7: return v == 0u;
    case 8: return c != 0u && z == 0u;
    case 9: return c == 0u || z != 0u;
    case 10: return n == v;
    case 11: return n != v;
    case 12: return z == 0u && n == v;
    case 13: return z != 0u || n != v;
    case 14: return 1;
    default: return 0;
    }
}
static inline void gba_nz(uint32_t r) {
    uint32_t c = (g_cpu.cpsr & 0x3FFFFFFFu) | (r & 0x80000000u);
    if (r == 0u) c |= 0x40000000u;
    g_cpu.cpsr = c;
}
static inline void gba_nzc_logic(uint32_t r, uint32_t sc) {
    uint32_t c = (g_cpu.cpsr & 0x1FFFFFFFu) | (r & 0x80000000u);
    if (r == 0u) c |= 0x40000000u;
    if (sc) c |= 0x20000000u;
    g_cpu.cpsr = c;
}
static inline void gba_nzcv_add(uint32_t a, uint32_t b, uint32_t r) {
    uint32_t c = (g_cpu.cpsr & 0x0FFFFFFFu) | (r & 0x80000000u);
    if (r == 0u) c |= 0x40000000u;
    if (r < a) c |= 0x20000000u;
    if ((~(a ^ b) & (a ^ r)) & 0x80000000u) c |= 0x10000000u;
    g_cpu.cpsr = c;
}
static inline void gba_nzcv_sub(uint32_t a, uint32_t b, uint32_t r) {
    uint32_t c = (g_cpu.cpsr & 0x0FFFFFFFu) | (r & 0x80000000u);
    if (r == 0u) c |= 0x40000000u;
    if (a >= b) c |= 0x20000000u;
    if (((a ^ b) & (a ^ r)) & 0x80000000u) c |= 0x10000000u;
    g_cpu.cpsr = c;
}
static inline void gba_nzcv_adc(uint32_t a, uint32_t b, uint32_t cin, uint32_t r) {
    uint32_t c = (g_cpu.cpsr & 0x0FFFFFFFu) | (r & 0x80000000u);
    uint64_t wide = (uint64_t)a + (uint64_t)b + (uint64_t)cin;
    if (r == 0u) c |= 0x40000000u;
    if (wide >> 32) c |= 0x20000000u;
    if ((~(a ^ b) & (a ^ r)) & 0x80000000u) c |= 0x10000000u;
    g_cpu.cpsr = c;
}
static inline void gba_nzcv_sbc(uint32_t a, uint32_t b, uint32_t cin, uint32_t r) {
    uint32_t c = (g_cpu.cpsr & 0x0FFFFFFFu) | (r & 0x80000000u);
    uint64_t wide = (uint64_t)a + (uint64_t)(~b) + (uint64_t)cin;
    if (r == 0u) c |= 0x40000000u;
    if (wide >> 32) c |= 0x20000000u;
    if (((a ^ b) & (a ^ r)) & 0x80000000u) c |= 0x10000000u;
    g_cpu.cpsr = c;
}
/* RAM-code guards (see runtime_native_ram_instruction_matches_masked): compare the live IWRAM/EWRAM word/halfword with the
 * compiled opcode directly; any other region, a straddling access or hooked state asks the runtime. */
static inline int gba_ram_match_m(uint32_t pc, uint32_t op, uint32_t size, uint32_t mask) {
    if (g_vh_fast.ok) {
        uint32_t r = pc >> 24, base = 0, o = 0, lim = 0;
        if (r == 3u) { base = g_vh_fast.iwram; o = pc & 0x7FFFu; lim = 0x8000u; }
        else if (r == 2u) { base = g_vh_fast.ewram; o = pc & 0x3FFFFu; lim = 0x40000u; }
        if (base && o + size <= lim) {
            if (size == 4u) return ((*(uint32_t*)(base + o) ^ op) & mask) == 0u;
            if (size == 2u) return ((*(uint16_t*)(base + o) ^ op) & mask) == 0u;
        }
    }
    return runtime_native_ram_instruction_matches_masked(pc, op, size, mask);
}
static inline int gba_ram_match(uint32_t pc, uint32_t op, uint32_t size) {
    return gba_ram_match_m(pc, op, size, 0xFFFFFFFFu);
}
/* Guest memory fast paths (g_vh_fast is published by the runtime): IWRAM/EWRAM and plain cartridge ROM are read and
 * written straight in linear memory; everything else (and any state with bus hooks installed) goes through the bus. */
static inline uint32_t gba_rd32(uint32_t a) {
    uint32_t r = a >> 24;
    if (g_vh_fast.ok) {
        if (r == 3u) { uint32_t o = a & 0x7FFFu; if (o <= 0x7FFCu) return *(uint32_t*)(g_vh_fast.iwram + o); }
        else if (r == 2u) { uint32_t o = a & 0x3FFFFu; if (o <= 0x3FFFCu) return *(uint32_t*)(g_vh_fast.ewram + o); }
        else if (r >= 8u && r <= 12u) { uint32_t o = a & 0x1FFFFFFu; if (o + 4u <= g_vh_fast.rom_size && (o < 0xC0u || o >= 0xCCu)) return *(uint32_t*)(g_vh_fast.rom + o); }
    }
    return bus_read_u32(a);
}
static inline uint16_t gba_rd16(uint32_t a) {
    uint32_t r = a >> 24;
    if (g_vh_fast.ok) {
        if (r == 3u) { uint32_t o = a & 0x7FFFu; if (o <= 0x7FFEu) return *(uint16_t*)(g_vh_fast.iwram + o); }
        else if (r == 2u) { uint32_t o = a & 0x3FFFFu; if (o <= 0x3FFFEu) return *(uint16_t*)(g_vh_fast.ewram + o); }
        else if (r >= 8u && r <= 12u) { uint32_t o = a & 0x1FFFFFFu; if (o + 2u <= g_vh_fast.rom_size && (o < 0xC0u || o >= 0xCCu)) return *(uint16_t*)(g_vh_fast.rom + o); }
    }
    return bus_read_u16(a);
}
static inline uint8_t gba_rd8(uint32_t a) {
    uint32_t r = a >> 24;
    if (g_vh_fast.ok) {
        if (r == 3u) return *(uint8_t*)(g_vh_fast.iwram + (a & 0x7FFFu));
        else if (r == 2u) return *(uint8_t*)(g_vh_fast.ewram + (a & 0x3FFFFu));
        else if (r >= 8u && r <= 12u) { uint32_t o = a & 0x1FFFFFFu; if (o + 1u <= g_vh_fast.rom_size && (o < 0xC0u || o >= 0xCCu)) return *(uint8_t*)(g_vh_fast.rom + o); }
    }
    return bus_read_u8(a);
}
static inline void gba_wr32(uint32_t a, uint32_t v) {
    uint32_t r = a >> 24;
    if (g_vh_fast.ok) {
        if (r == 3u) { uint32_t o = a & 0x7FFFu; if (o <= 0x7FFCu) { *(uint32_t*)(g_vh_fast.iwram + o) = v; g_idle_disturb_epoch += 1u; return; } }
        else if (r == 2u) { uint32_t o = a & 0x3FFFFu; if (o <= 0x3FFFCu) { *(uint32_t*)(g_vh_fast.ewram + o) = v; g_idle_disturb_epoch += 1u; return; } }
    }
    bus_write_u32(a, v);
}
static inline void gba_wr16(uint32_t a, uint16_t v) {
    uint32_t r = a >> 24;
    if (g_vh_fast.ok) {
        if (r == 3u) { uint32_t o = a & 0x7FFFu; if (o <= 0x7FFEu) { *(uint16_t*)(g_vh_fast.iwram + o) = v; g_idle_disturb_epoch += 1u; return; } }
        else if (r == 2u) { uint32_t o = a & 0x3FFFFu; if (o <= 0x3FFFEu) { *(uint16_t*)(g_vh_fast.ewram + o) = v; g_idle_disturb_epoch += 1u; return; } }
    }
    bus_write_u16(a, v);
}
static inline void gba_wr8(uint32_t a, uint8_t v) {
    uint32_t r = a >> 24;
    if (g_vh_fast.ok) {
        if (r == 3u) { *(uint8_t*)(g_vh_fast.iwram + (a & 0x7FFFu)) = v; g_idle_disturb_epoch += 1u; return; }
        else if (r == 2u) { *(uint8_t*)(g_vh_fast.ewram + (a & 0x3FFFFu)) = v; g_idle_disturb_epoch += 1u; return; }
    }
    bus_write_u8(a, v);
}
