// Records the PPU's per-line compositor inputs during the emulation tick (see gba_gpu_rec.h) so the
// GPU can compose the frame in valhalla_render. Host presentation bookkeeping: nothing here feeds
// back into the emulated machine.
#include <cstring>
#include "gba_bus.h"
#include "gba_ppu.h"
#include "gba_gpu_rec.h"
#include "gba_gpu_capture.h"
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

namespace {
GbaGpuRec g_rec;   // state memory: written by update only

inline bool same_bytes(const uint8_t* a, const uint8_t* b, size_t n) {
#if defined(__wasm_simd128__)
    v128_t acc = wasm_i32x4_splat(0);
    for (size_t i = 0; i < n; i += 16)
        acc = wasm_v128_or(acc, wasm_v128_xor(wasm_v128_load(a + i), wasm_v128_load(b + i)));
    return !wasm_v128_any_true(acc);
#else
    return std::memcmp(a, b, n) == 0;
#endif
}

inline int32_t s16(const uint8_t* p) { return int16_t(p[0] | (p[1] << 8)); }
inline uint32_t ref28(const uint8_t* p) {   // sign-extended 28-bit reference point
    uint32_t v = (uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24) & 0x0FFFFFFFu;
    if (v & 0x08000000u) v |= 0xF0000000u;
    return v;
}

struct Capture final : gba::GbaPpu::LineSink {
    gba::GbaBus* bus = nullptr;
    bool verify = false;     // compose on the CPU as well (reference for the GPU output)
    bool recording = false;  // lines of the current frame are being recorded
    uint32_t cur_ver = 0;    // mid-frame VRAM changes so far
    uint32_t gpu_lines = 0;

    void begin_frame() {
        g_rec.npal = g_rec.noam = 0; g_rec.nundo = 0; cur_ver = 0; gpu_lines = 0; recording = true;
    }

    // Publish pending VRAM writes at line y. Returns false when the frame must leave the GPU path.
    bool publish_vram(uint32_t y, const uint8_t* vram) {
        if (!bus->vram_dirty_any()) return true;
        const uint64_t* bits = bus->vram_dirty_bits();
        g_rec.stat_dirty_lines++;
        static uint16_t chg[GBAGPU_MAX_UNDO + 1];
        uint32_t n = 0;
        bool overflow = false;
        for (size_t wi = 0; wi < gba::GbaBus::kVramDirtyWords && !overflow; ++wi) {
            uint64_t b = bits[wi];
            while (b) {
                const unsigned bit = __builtin_ctzll(b); b &= b - 1;
                const uint32_t blk = uint32_t(wi * 64 + bit);
                g_rec.stat_blocks++;
                if (same_bytes(vram + blk * 32, g_rec.vram + blk * 32, 32)) continue;
                if (n >= GBAGPU_MAX_UNDO) { overflow = true; break; }
                chg[n++] = uint16_t(blk);
            }
        }
        if (y > 0 && n) {
            if (overflow || g_rec.nundo + n > GBAGPU_MAX_UNDO || cur_ver + 1 >= GBAGPU_MAX_VER) return false;
            ++cur_ver; ++g_rec.stat_changes;
            for (uint32_t i = 0; i < n; ++i) {
                GbaGpuUndo& u = g_rec.undo[g_rec.nundo++];
                u.block = chg[i]; u.ver = uint8_t(cur_ver); u.pad = 0;
                std::memcpy(u.old, g_rec.vram + chg[i] * 32u, 32);
            }
        } else if (overflow) {   // line 0: no undo needed, publish everything that is dirty
            for (size_t wi = 0; wi < gba::GbaBus::kVramDirtyWords; ++wi) {
                uint64_t b = bits[wi];
                while (b) {
                    const unsigned bit = __builtin_ctzll(b); b &= b - 1;
                    const uint32_t blk = uint32_t(wi * 64 + bit);
                    std::memcpy(g_rec.vram + blk * 32, vram + blk * 32, 32);
                }
            }
            bus->vram_dirty_clear();
            return true;
        }
        for (uint32_t i = 0; i < n; ++i) std::memcpy(g_rec.vram + chg[i] * 32u, vram + chg[i] * 32u, 32);
        bus->vram_dirty_clear();
        return true;
    }

    bool line(uint32_t y, uint16_t dispcnt, const uint8_t* io, const uint8_t* vram,
              const uint8_t* oam, const uint8_t* pal) override {
#ifdef GBAGPU_NOCAPTURE   // measurement only: skip recording AND composing (update-cost floor)
        return true;
#endif
        if (y == 0) begin_frame();
        if (!recording) return false;   // frame already left the GPU path: CPU composes this line
        if (!publish_vram(y, vram)) { recording = false; return false; }
        if (y == 0 || !same_bytes(pal, g_rec.pal[g_rec.npal - 1], 1024))
            std::memcpy(g_rec.pal[g_rec.npal++], pal, 1024);
        if (y == 0 || !same_bytes(oam, g_rec.oam[g_rec.noam - 1], 1024))
            std::memcpy(g_rec.oam[g_rec.noam++], oam, 1024);
        GbaGpuLine& L = g_rec.lines[y];
        std::memcpy(L.w, io, 0x60);
        L.w[0] = (L.w[0] & 0xFFFF0000u) | dispcnt;
        const uint32_t yy = y;
        L.w[10] = ref28(io + 0x28) + yy * uint32_t(s16(io + 0x22));
        L.w[11] = ref28(io + 0x2C) + yy * uint32_t(s16(io + 0x26));
        L.w[14] = ref28(io + 0x38) + yy * uint32_t(s16(io + 0x32));
        L.w[15] = ref28(io + 0x3C) + yy * uint32_t(s16(io + 0x36));
        L.w[24] = (g_rec.npal - 1) | ((g_rec.noam - 1) << 8) | (cur_ver << 16);
        gpu_lines = y + 1;
        return !verify;   // verify mode: also compose on the CPU
    }

    bool frame_end() override {
        g_rec.frame++;
        g_rec.nver = cur_ver + 1;
        g_rec.gpu_lines = gpu_lines;
        if (gpu_lines < GBAGPU_LINES) g_rec.stat_hybrid++;
        recording = false;
        return gpu_lines == GBAGPU_LINES && !verify;
    }
};
Capture g_cap;
}  // namespace

void gbagpu_capture_attach(gba::GbaBus* bus, gba::GbaPpu* ppu, bool verify) {
    g_cap.bus = bus; g_cap.verify = verify;
    ppu->set_line_sink(&g_cap);
}
const GbaGpuRec* gbagpu_capture_rec() { return &g_rec; }
