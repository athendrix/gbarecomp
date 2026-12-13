// gba_ppu_fast.inc - included by gba_ppu.cpp inside its anonymous namespace.
//
// Fast scanline compositor for the plain native case (no foreign presentation, no UI-dual jobs,
// 240 wide): the same output as render_scanline_impl<true>() (the "ordered" resolver) by
// construction of the same rules, with compact per-pixel state instead of 12-byte candidate
// structs, no per-pixel std::function-style lambdas over windows, spans for window masks, and a
// straight RGB555->RGB888 output loop when no blend/brightness can apply.
//
// Rules mirrored from the reference (see render_scanline_impl):
//   * layers resolve front to back by key (priority*256 + 128 + layer for BGs, priority*256 + oam
//     index for OBJs); a pixel is "resolved" (cov 2) once its top candidate cannot blend, or its
//     second candidate (the next opaque one, whatever its blend flags) has been seen;
//   * cov 1 = top is blendable and still waits for a second candidate; the backdrop is the
//     implicit last candidate;
//   * window control bits gate each layer per pixel, bit 5 gates the colour effect.
// GBARECOMP_PPU_VERIFY (test builds) renders both and aborts on the first difference.

#if defined(GBARECOMP_SCANLINE_HLE)
struct FastLine {
    uint16_t c1[GbaPpu::kScreenWidth];   // top colour
    uint16_t c2[GbaPpu::kScreenWidth];   // second colour
    uint8_t m1[GbaPpu::kScreenWidth];    // top: layer | target1 << 3
    uint8_t m2[GbaPpu::kScreenWidth];    // second: layer | target2 << 3 | valid << 7
    uint8_t cov[GbaPpu::kScreenWidth];   // 0 empty, 1 waits for a second candidate, 2 resolved
    uint8_t ctl[GbaPpu::kScreenWidth];   // window control (layer enables, bit 5 = colour effect)
};

void render_scanline_fast(uint8_t* rgb, uint32_t y, uint16_t dispcnt, const uint8_t* io,
                          const uint8_t* vram, const uint8_t* oam, const uint8_t* pal) {
    constexpr uint32_t W = GbaPpu::kScreenWidth, H = GbaPpu::kScreenHeight;
    if (y >= H) return;
    uint8_t* const row = rgb + y * W * 3;
    if (dispcnt & 0x0080u) { std::memset(row, 0xFF, W * 3); return; }

    FastLine L;
    uint8_t* const cov = L.cov;
    uint8_t* const ctl = L.ctl;
    uint16_t* const c1 = L.c1;
    uint16_t* const c2 = L.c2;
    uint8_t* const m1 = L.m1;
    uint8_t* const m2 = L.m2;

    // ---- windows -------------------------------------------------------------------------
    const bool win0_en = (dispcnt & 0x2000u) != 0, win1_en = (dispcnt & 0x4000u) != 0;
    const bool objwin_en = (dispcnt & 0x8000u) != 0;
    const bool any_window = win0_en || win1_en || objwin_en;
    if (!any_window) {
        std::memset(ctl, 0x3F, W);
    } else {
        const uint32_t winin = io[0x48] | (io[0x49] << 8), winout = io[0x4A] | (io[0x4B] << 8);
        std::memset(ctl, int(winout & 0x3Fu), W);
        if (objwin_en) {
            bool mask[W] = {};
            mark_obj_window_scanline(mask, y, dispcnt, vram, oam, W, H);
            const uint8_t v = uint8_t((winout >> 8) & 0x3Fu);
            for (uint32_t x = 0; x < W; ++x) if (mask[x]) ctl[x] = v;
        }
        auto v_row = [&](uint32_t reg) {
            const uint32_t v = io[reg] | (io[reg + 1] << 8);
            const uint32_t y1 = (v >> 8) & 0xFFu; uint32_t y2 = v & 0xFFu;
            if (y2 > H || y1 > y2) y2 = H;
            return y >= y1 && y < y2;
        };
        auto span = [&](uint32_t reg, uint8_t value) {
            const uint32_t h = io[reg] | (io[reg + 1] << 8);
            const uint32_t x1 = (h >> 8) & 0xFFu; uint32_t x2 = h & 0xFFu;
            if (x2 > W || x1 > x2) x2 = W;
            for (uint32_t x = x1; x < x2; ++x) ctl[x] = value;
        };
        if (win1_en && v_row(0x46)) span(0x42, uint8_t((winin >> 8) & 0x3Fu));
        if (win0_en && v_row(0x44)) span(0x40, uint8_t(winin & 0x3Fu));
    }

    const uint32_t bldcnt = io[0x50] | (io[0x51] << 8), bldalpha = io[0x52] | (io[0x53] << 8);
    const uint32_t first_targets = bldcnt & 0x3Fu, second_targets = (bldcnt >> 8) & 0x3Fu;
    const uint32_t effect = (bldcnt >> 6) & 0x3u;

    // ---- backdrop --------------------------------------------------------------------------
    const uint16_t backdrop = load_u16_le(&pal[0]);
    for (uint32_t x = 0; x < W; ++x) {
        c1[x] = backdrop;
        m1[x] = uint8_t(5u | (((ctl[x] & 0x20u) && (first_targets & 0x20u)) ? 8u : 0u));
        m2[x] = 0;
        cov[x] = 0;
    }
    uint32_t unresolved = W;
    bool any_semi = false;   // an OBJ pixel with the semi-transparent mode is on the line

    auto submit = [&](uint32_t x, uint16_t color, uint32_t layer, bool t1, bool t2) {
        if (cov[x] == 0) {
            c1[x] = color;
            m1[x] = uint8_t(layer | (t1 ? 8u : 0u));
            if (t1 && (effect == 1 || layer == 4)) cov[x] = 1;
            else { cov[x] = 2; --unresolved; }
        } else {
            c2[x] = color;
            m2[x] = uint8_t(layer | (t2 ? 8u : 0u) | 0x80u);
            cov[x] = 2; --unresolved;
        }
    };

    const uint32_t bg_mode = dispcnt & 7u;

    // ---- regular (text) backgrounds ----------------------------------------------------------
    auto render_regular_bg = [&](uint32_t layer, uint32_t cnt_off, uint32_t scroll_off) {
        if ((dispcnt & (0x0100u << layer)) == 0) return;
        const uint32_t bgcnt = io[cnt_off] | (io[cnt_off + 1] << 8);
        const uint32_t char_base = ((bgcnt >> 2) & 3u) * 0x4000u;
        const uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        const bool color256 = (bgcnt & 0x80u) != 0;
        const uint32_t size_code = (bgcnt >> 14) & 3u;
        const uint32_t hofs = (io[scroll_off] | (io[scroll_off + 1] << 8)) & 0x1FFu;
        const uint32_t vofs = (io[scroll_off + 2] | (io[scroll_off + 3] << 8)) & 0x1FFu;
        const uint32_t width_tiles = (size_code & 1u) ? 64u : 32u;
        const uint32_t height_px = ((size_code & 2u) ? 64u : 32u) * 8u;
        const uint32_t width_px = width_tiles * 8u;
        const uint32_t block_cols = width_tiles / 32u;
        const uint32_t tex_y = (y + vofs) & (height_px - 1u);
        const uint32_t tile_y = tex_y >> 3;
        const uint32_t map_row = screen_base + (tile_y >> 5) * block_cols * 0x800u + (tile_y & 31u) * 64u;
        const bool t1_layer = (first_targets & (1u << layer)) != 0;
        const bool t2 = (second_targets & (1u << layer)) != 0;
        const uint32_t layer_bit = 1u << layer;
        for (uint32_t x = 0; x < W;) {
            const uint32_t tex_x = (x + hofs) & (width_px - 1u);
            const uint32_t tile_x = tex_x >> 3;
            const uint32_t begin = tex_x & 7u;
            const uint32_t count = std::min(8u - begin, W - x);
            const uint32_t map_off = map_row + (tile_x >> 5) * 0x800u + (tile_x & 31u) * 2u;
            if (map_off + 1u >= 96u * 1024u) { x += count; continue; }
            const uint32_t entry = load_u16_le(&vram[map_off]);
            const uint32_t py = (entry & 0x0800u) ? 7u - (tex_y & 7u) : tex_y & 7u;
            const uint32_t tile_row = char_base + (entry & 0x03FFu) * (color256 ? 64u : 32u) + py * (color256 ? 8u : 4u);
            const uint32_t bank = ((entry >> 12) & 15u) << 4;
            const bool hflip = (entry & 0x0400u) != 0;
            for (uint32_t j = 0; j < count; ++j) {
                const uint32_t sx = x + j;
                if (cov[sx] == 2 || !(ctl[sx] & layer_bit)) continue;
                const uint32_t px = hflip ? 7u - (begin + j) : begin + j;
                const uint32_t addr = tile_row + (color256 ? px : px >> 1);
                if (addr >= 96u * 1024u) continue;
                const uint32_t packed = vram[addr];
                uint32_t index = color256 ? packed : ((px & 1u) ? packed >> 4 : packed & 15u);
                if (!index) continue;
                if (!color256) index |= bank;
                submit(sx, load_u16_le(&pal[index * 2]), layer, (ctl[sx] & 0x20u) && t1_layer, t2);
            }
            x += count;
        }
    };

    // ---- affine backgrounds ------------------------------------------------------------------
    auto render_affine_bg = [&](uint32_t layer, uint32_t cnt_off, uint32_t param_off) {
        if ((dispcnt & (0x0100u << layer)) == 0) return;
        const uint32_t bgcnt = io[cnt_off] | (io[cnt_off + 1] << 8);
        const uint32_t char_base = ((bgcnt >> 2) & 3u) * 0x4000u;
        const uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        const bool wrap = (bgcnt & 0x2000u) != 0;
        const int bg_pixels = 128 << ((bgcnt >> 14) & 3u);
        const int bg_tiles = bg_pixels / 8;
        const int32_t pa = read_s16(io, param_off + 0), pb = read_s16(io, param_off + 2);
        const int32_t pc = read_s16(io, param_off + 4), pd = read_s16(io, param_off + 6);
        int32_t xt = read_s28_ref(io, param_off + 8) + int32_t(y) * pb;
        int32_t yt = read_s28_ref(io, param_off + 12) + int32_t(y) * pd;
        const bool t1_layer = (first_targets & (1u << layer)) != 0;
        const bool t2 = (second_targets & (1u << layer)) != 0;
        for (uint32_t x = 0; x < W; ++x) {
            int32_t tex_x = xt >> 8, tex_y = yt >> 8;
            xt += pa; yt += pc;
            if (cov[x] == 2 || !(ctl[x] & (1u << layer))) continue;
            if (wrap) { tex_x &= (bg_pixels - 1); tex_y &= (bg_pixels - 1); }
            else if (tex_x < 0 || tex_x >= bg_pixels || tex_y < 0 || tex_y >= bg_pixels) continue;
            const uint32_t map_off = screen_base + (tex_y >> 3) * bg_tiles + (tex_x >> 3);
            if (map_off >= 96u * 1024u) continue;
            const uint32_t tile_addr = char_base + vram[map_off] * 64u + (tex_y & 7) * 8 + (tex_x & 7);
            if (tile_addr >= 96u * 1024u) continue;
            const uint32_t pal_idx = vram[tile_addr];
            if (pal_idx == 0) continue;
            submit(x, load_u16_le(&pal[pal_idx * 2]), layer, (ctl[x] & 0x20u) && t1_layer, t2);
        }
    };

    // ---- bitmap modes 3/4/5 (BG2) --------------------------------------------------------------
    auto render_bitmap_bg = [&]() {
        if ((dispcnt & 0x0400u) == 0) return;
        constexpr uint32_t layer = 2;
        const bool direct = (bg_mode != 4);
        const int bmp_w = (bg_mode == 5) ? 160 : 240, bmp_h = (bg_mode == 5) ? 128 : 160;
        const uint32_t bpp = direct ? 2u : 1u;
        const uint32_t frame_base = (bg_mode != 3 && (dispcnt & 0x0010u) != 0) ? 0xA000u : 0x0000u;
        const int32_t pa = read_s16(io, 0x20), pb = read_s16(io, 0x22);
        const int32_t pc = read_s16(io, 0x24), pd = read_s16(io, 0x26);
        int32_t xt = read_s28_ref(io, 0x28) + int32_t(y) * pb;
        int32_t yt = read_s28_ref(io, 0x2C) + int32_t(y) * pd;
        const bool t1_layer = (first_targets & (1u << layer)) != 0;
        const bool t2 = (second_targets & (1u << layer)) != 0;
        for (uint32_t x = 0; x < W; ++x) {
            const int32_t tex_x = xt >> 8, tex_y = yt >> 8;
            xt += pa; yt += pc;
            if (cov[x] == 2 || !(ctl[x] & (1u << layer))) continue;
            if (tex_x < 0 || tex_x >= bmp_w || tex_y < 0 || tex_y >= bmp_h) continue;
            const uint32_t off = frame_base + (uint32_t(tex_y) * uint32_t(bmp_w) + uint32_t(tex_x)) * bpp;
            if (off + bpp > 96u * 1024u) continue;
            uint16_t color;
            if (direct) color = load_u16_le(&vram[off]);
            else {
                const uint32_t pal_idx = vram[off];
                if (pal_idx == 0) continue;
                color = load_u16_le(&pal[pal_idx * 2]);
            }
            submit(x, color, layer, (ctl[x] & 0x20u) && t1_layer, t2);
        }
    };

    // ---- objects -------------------------------------------------------------------------------
    constexpr uint32_t obj_tile_base = 0x10000u;
    const bool obj_1d = (dispcnt & 0x0040u) != 0;
    const uint8_t* const obj_pal = pal + 0x200;
    const bool obj_target2 = (second_targets & (1u << 4)) != 0;
    auto render_obj = [&](int idx) {
        const uint8_t* entry = oam + idx * 8;
        const uint32_t attr0 = load_u16_le(&entry[0]), attr1 = load_u16_le(&entry[2]), attr2 = load_u16_le(&entry[4]);
        const bool rot_scale = (attr0 & 0x0100u) != 0, double_size = (attr0 & 0x0200u) != 0;
        if (!rot_scale && double_size) return;
        const uint32_t obj_mode = (attr0 >> 10) & 3u;
        if (obj_mode == 2 || obj_mode == 3) return;
        const uint32_t shape = (attr0 >> 14) & 3u;
        if (shape >= 3) return;
        const int sw = kSpriteWH[shape][(attr1 >> 14) & 3u][0], sh = kSpriteWH[shape][(attr1 >> 14) & 3u][1];
        int sy = int(attr0 & 0xFFu), sx = int(attr1 & 0x1FFu);
        if (sy >= 160) sy -= 256;
        if (sx & 0x100) sx -= 0x200;
        const bool color256 = (attr0 & 0x2000u) != 0;
        const uint32_t tile_num = attr2 & 0x3FFu;
        if (bg_mode >= 3 && tile_num < 512u) return;
        const uint32_t bank = ((attr2 >> 12) & 0xFu) << 4;
        const int tiles_w = sw / 8;
        const bool t1 = obj_mode == 1;
        const uint32_t mul = color256 ? 2u : 1u;
        // One texel of the sprite at (tex_x, tex_y) onto screen column screen_x (0..239).
        auto emit = [&](int tex_x, int tex_y, uint32_t screen_x) {
            if (cov[screen_x] == 2 || !(ctl[screen_x] & 0x10u)) return;
            const uint32_t tx = uint32_t(tex_x >> 3), ty = uint32_t(tex_y >> 3);
            const uint32_t px = uint32_t(tex_x & 7), py = uint32_t(tex_y & 7);
            const uint32_t this_tile = obj_1d ? tile_num + (ty * uint32_t(tiles_w) + tx) * mul
                                              : tile_num + ty * 32u + tx * mul;
            const uint32_t tile_off = obj_tile_base + this_tile * 32u;
            uint32_t pal_index;
            if (color256) {
                const uint32_t off = tile_off + py * 8u + px;
                if (off + 1 > 96u * 1024u) return;
                pal_index = vram[off];
                if (pal_index == 0) return;
            } else {
                const uint32_t off = tile_off + py * 4u + (px >> 1);
                if (off + 1 > 96u * 1024u) return;
                const uint32_t b = vram[off];
                pal_index = (px & 1u) ? (b >> 4) : (b & 0x0Fu);
                if (pal_index == 0) return;
                pal_index |= bank;
            }
            if (t1) any_semi = true;
            submit(screen_x, load_u16_le(&obj_pal[pal_index * 2]), 4, t1, obj_target2);
        };
        if (rot_scale) {
            const int bw = double_size ? sw * 2 : sw, bh = double_size ? sh * 2 : sh;
            const int j = int(y) - sy;
            if (j < 0 || j >= bh) return;
            const uint8_t* ag = oam + ((attr1 >> 9) & 0x1Fu) * 0x20u;
            const int32_t pa = read_s16(ag, 0x06), pb = read_s16(ag, 0x0E);
            const int32_t pc = read_s16(ag, 0x16), pd = read_s16(ag, 0x1E);
            const int half_bw = bw >> 1, half_bh = bh >> 1, half_sw = sw >> 1, half_sh = sh >> 1;
            const int dy = j - half_bh;
            for (int i = 0; i < bw; ++i) {
                const int screen_x = sx + i;
                if (screen_x < 0 || screen_x >= int(W)) continue;
                const int dx = i - half_bw;
                const int tex_x = ((pa * dx + pb * dy) >> 8) + half_sw;
                const int tex_y = ((pc * dx + pd * dy) >> 8) + half_sh;
                if (tex_x < 0 || tex_x >= sw || tex_y < 0 || tex_y >= sh) continue;
                emit(tex_x, tex_y, uint32_t(screen_x));
            }
            return;
        }
        const int line = int(y) - sy;
        if (line < 0 || line >= sh) return;
        const bool hflip = (attr1 & 0x1000u) != 0, vflip = (attr1 & 0x2000u) != 0;
        const int tex_y = vflip ? sh - 1 - line : line;
        const int x_lo = std::max(0, -sx), x_hi = std::min(sw, int(W) - sx);
        for (int dx = x_lo; dx < x_hi; ++dx)
            emit(hflip ? sw - 1 - dx : dx, tex_y, uint32_t(sx + dx));
    };

    // ---- order the layers front to back and resolve ---------------------------------------------
    struct Job { int key; int object; unsigned layer; };
    Job jobs[132];
    unsigned count = 0;
    for (unsigned layer = 0; layer < 4; ++layer) {
        const bool active = bg_mode == 0 || (bg_mode == 1 && layer <= 2) || (bg_mode == 2 && layer >= 2) ||
                            (bg_mode >= 3 && bg_mode <= 5 && layer == 2);
        if (active && (dispcnt & (0x100u << layer))) {
            const uint32_t bgcnt = io[8 + layer * 2] | (io[9 + layer * 2] << 8);
            jobs[count++] = {int((bgcnt & 3u) * 256u + 128u + layer), -1, layer};
        }
    }
    if (dispcnt & 0x1000u) for (unsigned index = 0; index < 128; ++index) {
        const uint8_t* entry = oam + index * 8;
        const uint32_t a0 = load_u16_le(entry), a1 = load_u16_le(entry + 2), a2 = load_u16_le(entry + 4);
        const bool affine = (a0 & 0x100) != 0;
        if ((!affine && (a0 & 0x200)) || ((a0 >> 10) & 3) >= 2) continue;
        const unsigned shape = a0 >> 14, size = a1 >> 14;
        if (shape >= 3 || (bg_mode >= 3 && (a2 & 0x3ff) < 512)) continue;
        int sy = a0 & 255;
        if (sy >= 160) sy -= 256;
        const int height = kSpriteWH[shape][size][1] * ((affine && (a0 & 0x200)) ? 2 : 1);
        if (int(y) < sy || int(y) >= sy + height) continue;
        jobs[count++] = {int(((a2 >> 10) & 3) * 256 + index), int(index), 4};
    }
    // insertion sort by key (few jobs; keys are unique)
    for (unsigned i = 1; i < count; ++i) {
        const Job j = jobs[i]; unsigned k = i;
        while (k > 0 && jobs[k - 1].key > j.key) { jobs[k] = jobs[k - 1]; --k; }
        jobs[k] = j;
    }
    for (unsigned i = 0; i < count && unresolved; ++i) {
        const Job& job = jobs[i];
        if (job.object >= 0) render_obj(job.object);
        else if (bg_mode == 0 || (bg_mode == 1 && job.layer < 2))
            render_regular_bg(job.layer, 8 + job.layer * 2, 0x10 + job.layer * 4);
        else if (bg_mode <= 2)
            render_affine_bg(job.layer, 8 + job.layer * 2, 0x20 + (job.layer - 2) * 0x10);
        else render_bitmap_bg();
    }
    // The backdrop is the implicit last candidate of every pixel still waiting for a second one.
    const uint8_t backdrop_m2 = uint8_t(5u | ((second_targets & 0x20u) ? 8u : 0u) | 0x80u);
    for (uint32_t x = 0; x < W; ++x) if (cov[x] == 1) { c2[x] = backdrop; m2[x] = backdrop_m2; }

    // ---- output ----------------------------------------------------------------------------------
    uint32_t bldy = (io[0x54] | (io[0x55] << 8)) & 0x1Fu;
    if (bldy > 16u) bldy = 16u;
    const uint32_t eva = bldalpha & 0x1Fu, evb = (bldalpha >> 8) & 0x1Fu;
    const bool plain = !any_semi && (effect == 0 || (effect >= 2 && bldy == 0));
    if (plain) {
        for (uint32_t x = 0; x < W; ++x) {
            const uint32_t c = c1[x];
            const uint32_t r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
            row[x * 3 + 0] = uint8_t((r << 3) | (r >> 2));
            row[x * 3 + 1] = uint8_t((g << 3) | (g >> 2));
            row[x * 3 + 2] = uint8_t((b << 3) | (b >> 2));
        }
        return;
    }
    for (uint32_t x = 0; x < W; ++x) {
        const uint32_t m = m1[x], layer = m & 7u;
        const bool t1 = (m & 8u) != 0;
        uint16_t color = c1[x];
        if (t1) {
            const uint32_t n = m2[x];
            if ((effect == 1 || layer == 4) && (n & 0x80u) && (n & 8u) && !(layer == 4 && (n & 7u) == 4u))
                color = blend_alpha_gba555(color, c2[x], eva, evb);
            else if (effect == 2u && bldy != 0u) color = brighten_gba555(color, bldy);
            else if (effect == 3u && bldy != 0u) color = darken_gba555(color, bldy);
        }
        to_rgb888(color, row + x * 3);
    }
}
#endif  // GBARECOMP_SCANLINE_HLE
