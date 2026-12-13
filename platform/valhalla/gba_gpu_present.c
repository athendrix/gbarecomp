/* GBA compositor on the GPU (Valhalla GPU tier, WebGPU C API, WGSL).
 *
 * Reproduces the CPU scanline compositor (src/gba/gba_ppu_fast.inc) per output pixel from the
 * per-line record in gba_gpu_rec.h. Needs only WebGL2-level features: vertex+fragment shaders, one
 * small uniform buffer, integer textures read with textureLoad. No compute, no storage.
 *
 *   pass 1  sprite line lists: an 8x160 R32Uint target; per line, 128 "sprite is on this line"
 *           bits (columns 0..3) and 128 "OBJ-window sprite on this line" bits (columns 4..7).
 *   pass 2  the frame: per pixel resolves windows, the BG layers by mode, and only the sprites
 *           listed for that line, keeps the two best candidates by priority key and applies
 *           blend / brightness exactly like the CPU compositor.
 *   verify  (debug): pass 2 goes to a texture, |gpu - cpu| is max-accumulated over all rendered
 *           frames, and the frame shows where any frame ever differed (black = identical).
 */
#include <string.h>
#include "valhalla.h"
#include "valhalla_webgpu.h"
#include "gba_gpu_rec.h"
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

#define W 240
#define H 160
#define VRAM_ROWS 96

static const char* kShader =
"struct Params { nver: u32, gpu_lines: u32, a: u32, b: u32 };\n"
"@group(0) @binding(0) var<uniform> P: Params;\n"
"@group(0) @binding(1) var tlines: texture_2d<u32>;\n"
"@group(0) @binding(2) var tvram: texture_2d_array<u32>;\n"
"@group(0) @binding(3) var tpal: texture_2d<u32>;\n"
"@group(0) @binding(4) var toam: texture_2d<u32>;\n"
"@group(0) @binding(5) var tspr: texture_2d<u32>;\n"
"@group(0) @binding(6) var tcpu: texture_2d<f32>;\n"
"@group(0) @binding(7) var tgpu: texture_2d<f32>;\n"
"@group(0) @binding(8) var tacc: texture_2d<f32>;\n"
"\n"
"const NONE: u32 = 0x10000u;\n"
"const VRAM_END: u32 = 98304u;\n"
"var<private> L: array<u32, 32>;\n"
"var<private> dispcnt: u32;\n"
"var<private> vlayer: i32;\n"
"var<private> psnap: i32;\n"
"var<private> osnap: i32;\n"
"\n"
"@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {\n"
"  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));\n"
"  return vec4f(p * 2.0 - 1.0, 0.0, 1.0);\n"
"}\n"
"\n"
"fn load_line(y: i32) {\n"
"  for (var t = 0; t < 7; t++) {\n"
"    let v = textureLoad(tlines, vec2<i32>(t, y), 0);\n"
"    L[t * 4] = v.x; L[t * 4 + 1] = v.y; L[t * 4 + 2] = v.z; L[t * 4 + 3] = v.w;\n"
"  }\n"
"  dispcnt = L[0] & 0xFFFFu;\n"
"  let w24 = L[24];\n"
"  psnap = i32(w24 & 255u); osnap = i32((w24 >> 8u) & 255u);\n"
"  vlayer = i32(P.nver) - 1 - i32((w24 >> 16u) & 255u);\n"
"}\n"
"fn io16(off: u32) -> u32 { return (L[off >> 2u] >> ((off & 2u) * 8u)) & 0xFFFFu; }\n"
"fn sx16(v: u32) -> i32 { return i32(v << 16u) >> 16u; }\n"
"fn vb(off: u32) -> u32 {\n"
"  let w = textureLoad(tvram, vec2<i32>(i32((off >> 2u) & 255u), i32(off >> 10u)), vlayer, 0).x;\n"
"  return (w >> ((off & 3u) * 8u)) & 255u;\n"
"}\n"
"fn vh(off: u32) -> u32 {\n"
"  let w = textureLoad(tvram, vec2<i32>(i32((off >> 2u) & 255u), i32(off >> 10u)), vlayer, 0).x;\n"
"  return (w >> ((off & 2u) * 8u)) & 0xFFFFu;\n"
"}\n"
"fn pal16(h: u32) -> u32 {\n"
"  let w = textureLoad(tpal, vec2<i32>(i32(h >> 1u), psnap), 0).x;\n"
"  return (w >> ((h & 1u) * 16u)) & 0xFFFFu;\n"
"}\n"
"fn oamw(i: u32) -> u32 { return textureLoad(toam, vec2<i32>(i32(i), osnap), 0).x; }\n"
"\n"
"fn spr_dim(shape: u32, size: u32) -> vec2<i32> {\n"
"  var d = array<vec2<i32>, 12>(vec2<i32>(8,8), vec2<i32>(16,16), vec2<i32>(32,32), vec2<i32>(64,64),\n"
"    vec2<i32>(16,8), vec2<i32>(32,8), vec2<i32>(32,16), vec2<i32>(64,32),\n"
"    vec2<i32>(8,16), vec2<i32>(8,32), vec2<i32>(16,32), vec2<i32>(32,64));\n"
"  return d[shape * 4u + size];\n"
"}\n"
"\n"
"// Does sprite i belong to the line list (window = false: drawn sprites, true: OBJ-window sprites)?\n"
"fn spr_on_line(i: u32, y: i32, window: bool) -> bool {\n"
"  if (window) { if ((dispcnt & 0x8000u) == 0u) { return false; } }\n"
"  else { if ((dispcnt & 0x1000u) == 0u) { return false; } }\n"
"  let w0 = oamw(i * 2u); let w1 = oamw(i * 2u + 1u);\n"
"  let a0 = w0 & 0xFFFFu; let a1 = w0 >> 16u; let a2 = w1 & 0xFFFFu;\n"
"  let rot = (a0 & 0x100u) != 0u; let dbl = (a0 & 0x200u) != 0u;\n"
"  if (!rot && dbl) { return false; }\n"
"  let mode = (a0 >> 10u) & 3u;\n"
"  if (window) { if (mode != 2u) { return false; } } else { if (mode >= 2u) { return false; } }\n"
"  let shape = a0 >> 14u;\n"
"  if (shape >= 3u) { return false; }\n"
"  if ((dispcnt & 7u) >= 3u && (a2 & 0x3FFu) < 512u) { return false; }\n"
"  var sy = i32(a0 & 255u);\n"
"  if (sy >= 160) { sy -= 256; }\n"
"  let dim = spr_dim(shape, a1 >> 14u);\n"
"  var h = dim.y;\n"
"  if (rot && dbl) { h = h * 2; }\n"
"  return y >= sy && y < sy + h;\n"
"}\n"
"\n"
"// Palette halfword index (OBJ palette included) of sprite i's texel at (x, y), or NONE.\n"
"fn sprite_texel(i: u32, x: i32, y: i32) -> u32 {\n"
"  let w0 = oamw(i * 2u); let w1 = oamw(i * 2u + 1u);\n"
"  let a0 = w0 & 0xFFFFu; let a1 = w0 >> 16u; let a2 = w1 & 0xFFFFu;\n"
"  let rot = (a0 & 0x100u) != 0u; let dbl = (a0 & 0x200u) != 0u;\n"
"  let dim = spr_dim(a0 >> 14u, a1 >> 14u);\n"
"  let sw = dim.x; let sh = dim.y;\n"
"  var sy = i32(a0 & 255u);\n"
"  if (sy >= 160) { sy -= 256; }\n"
"  var sx = i32(a1 & 0x1FFu);\n"
"  if ((sx & 0x100) != 0) { sx -= 0x200; }\n"
"  var tex_x: i32; var tex_y: i32;\n"
"  if (rot) {\n"
"    var bw = sw; var bh = sh;\n"
"    if (dbl) { bw = sw * 2; bh = sh * 2; }\n"
"    let ii = x - sx; let jj = y - sy;\n"
"    if (ii < 0 || ii >= bw || jj < 0 || jj >= bh) { return NONE; }\n"
"    let g = ((a1 >> 9u) & 31u) * 16u;\n"
"    let pa = sx16(oamHalf(g + 3u)); let pb = sx16(oamHalf(g + 7u));\n"
"    let pc = sx16(oamHalf(g + 11u)); let pd = sx16(oamHalf(g + 15u));\n"
"    let dx = ii - (bw >> 1u); let dy = jj - (bh >> 1u);\n"
"    tex_x = ((pa * dx + pb * dy) >> 8u) + (sw >> 1u);\n"
"    tex_y = ((pc * dx + pd * dy) >> 8u) + (sh >> 1u);\n"
"    if (tex_x < 0 || tex_x >= sw || tex_y < 0 || tex_y >= sh) { return NONE; }\n"
"  } else {\n"
"    let dx = x - sx; let line = y - sy;\n"
"    if (dx < 0 || dx >= sw || line < 0 || line >= sh) { return NONE; }\n"
"    tex_x = select(dx, sw - 1 - dx, (a1 & 0x1000u) != 0u);\n"
"    tex_y = select(line, sh - 1 - line, (a1 & 0x2000u) != 0u);\n"
"  }\n"
"  let c256 = (a0 & 0x2000u) != 0u;\n"
"  let tile_num = a2 & 0x3FFu;\n"
"  let tx = u32(tex_x >> 3u); let ty = u32(tex_y >> 3u);\n"
"  let px = u32(tex_x & 7); let py = u32(tex_y & 7);\n"
"  let mul = select(1u, 2u, c256);\n"
"  var this_tile: u32;\n"
"  if ((dispcnt & 0x40u) != 0u) { this_tile = tile_num + (ty * u32(sw >> 3u) + tx) * mul; }\n"
"  else { this_tile = tile_num + ty * 32u + tx * mul; }\n"
"  let tile_off = 0x10000u + this_tile * 32u;\n"
"  if (c256) {\n"
"    let off = tile_off + py * 8u + px;\n"
"    if (off + 1u > VRAM_END) { return NONE; }\n"
"    let idx = vb(off);\n"
"    if (idx == 0u) { return NONE; }\n"
"    return 256u + idx;\n"
"  }\n"
"  let off = tile_off + py * 4u + (px >> 1u);\n"
"  if (off + 1u > VRAM_END) { return NONE; }\n"
"  let b = vb(off);\n"
"  var idx = select(b & 15u, b >> 4u, (px & 1u) != 0u);\n"
"  if (idx == 0u) { return NONE; }\n"
"  idx = idx | (((a2 >> 12u) & 15u) << 4u);\n"
"  return 256u + idx;\n"
"}\n"
"fn oamHalf(h: u32) -> u32 { return (oamw(h >> 1u) >> ((h & 1u) * 16u)) & 0xFFFFu; }\n"
"\n"
"@fragment fn fs_spr(@builtin(position) p: vec4f) -> @location(0) vec4<u32> {\n"
"  let col = u32(p.x); let y = i32(p.y);\n"
"  load_line(y);\n"
"  let window = col >= 4u;\n"
"  let base = (col & 3u) * 32u;\n"
"  var bits = 0u;\n"
"  for (var k = 0u; k < 32u; k++) {\n"
"    if (spr_on_line(base + k, y, window)) { bits |= 1u << k; }\n"
"  }\n"
"  return vec4<u32>(bits, 0u, 0u, 0u);\n"
"}\n"
"\n"
"fn objwin_hit(x: i32, y: i32) -> bool {\n"
"  for (var w = 0; w < 4; w++) {\n"
"    var b = textureLoad(tspr, vec2<i32>(4 + w, y), 0).x;\n"
"    loop {\n"
"      if (b == 0u) { break; }\n"
"      let t = firstTrailingBit(b);\n"
"      b = b & (b - 1u);\n"
"      if (sprite_texel(u32(w) * 32u + t, x, y) != NONE) { return true; }\n"
"    }\n"
"  }\n"
"  return false;\n"
"}\n"
"\n"
"fn v_row(v: u32, y: i32) -> bool {\n"
"  let y1 = i32((v >> 8u) & 255u); var y2 = i32(v & 255u);\n"
"  if (y2 > 160 || y1 > y2) { y2 = 160; }\n"
"  return y >= y1 && y < y2;\n"
"}\n"
"fn h_in(h: u32, x: i32) -> bool {\n"
"  let x1 = i32((h >> 8u) & 255u); var x2 = i32(h & 255u);\n"
"  if (x2 > 240 || x1 > x2) { x2 = 240; }\n"
"  return x >= x1 && x < x2;\n"
"}\n"
"\n"
"fn bg_text(layer: u32, x: i32, y: i32) -> u32 {\n"
"  let bgcnt = io16(8u + layer * 2u);\n"
"  let char_base = ((bgcnt >> 2u) & 3u) * 0x4000u;\n"
"  let screen_base = ((bgcnt >> 8u) & 31u) * 0x800u;\n"
"  let c256 = (bgcnt & 0x80u) != 0u;\n"
"  let size = (bgcnt >> 14u) & 3u;\n"
"  let hofs = i32(io16(0x10u + layer * 4u) & 0x1FFu);\n"
"  let vofs = i32(io16(0x12u + layer * 4u) & 0x1FFu);\n"
"  let wt = select(32u, 64u, (size & 1u) != 0u);\n"
"  let hpx = select(32u, 64u, (size & 2u) != 0u) * 8u;\n"
"  let wpx = wt * 8u;\n"
"  let tex_y = u32(y + vofs) & (hpx - 1u);\n"
"  let tile_y = tex_y >> 3u;\n"
"  let tex_x = u32(x + hofs) & (wpx - 1u);\n"
"  let tile_x = tex_x >> 3u;\n"
"  let block_cols = wt / 32u;\n"
"  let map_off = screen_base + (tile_y >> 5u) * block_cols * 0x800u + (tile_y & 31u) * 64u + (tile_x >> 5u) * 0x800u + (tile_x & 31u) * 2u;\n"
"  if (map_off + 1u >= VRAM_END) { return NONE; }\n"
"  let entry = vh(map_off);\n"
"  let py = select(tex_y & 7u, 7u - (tex_y & 7u), (entry & 0x800u) != 0u);\n"
"  let px = select(tex_x & 7u, 7u - (tex_x & 7u), (entry & 0x400u) != 0u);\n"
"  let tile_row = char_base + (entry & 0x3FFu) * select(32u, 64u, c256) + py * select(4u, 8u, c256);\n"
"  let addr = tile_row + select(px >> 1u, px, c256);\n"
"  if (addr >= VRAM_END) { return NONE; }\n"
"  let packed = vb(addr);\n"
"  var idx = select(select(packed & 15u, packed >> 4u, (px & 1u) != 0u), packed, c256);\n"
"  if (idx == 0u) { return NONE; }\n"
"  if (!c256) { idx = idx | (((entry >> 12u) & 15u) << 4u); }\n"
"  return pal16(idx);\n"
"}\n"
"\n"
"fn bg_affine(layer: u32, x: i32) -> u32 {\n"
"  let bgcnt = io16(8u + layer * 2u);\n"
"  let char_base = ((bgcnt >> 2u) & 3u) * 0x4000u;\n"
"  let screen_base = ((bgcnt >> 8u) & 31u) * 0x800u;\n"
"  let wrap = (bgcnt & 0x2000u) != 0u;\n"
"  let bgp = 128 << ((bgcnt >> 14u) & 3u);\n"
"  let bgt = bgp / 8;\n"
"  let po = 0x20u + (layer - 2u) * 0x10u;\n"
"  let pa = sx16(io16(po)); let pc = sx16(io16(po + 4u));\n"
"  let xt = i32(L[(po + 8u) >> 2u]) + x * pa;\n"
"  let yt = i32(L[(po + 12u) >> 2u]) + x * pc;\n"
"  var tx = xt >> 8u; var ty = yt >> 8u;\n"
"  if (wrap) { tx = tx & (bgp - 1); ty = ty & (bgp - 1); }\n"
"  else if (tx < 0 || tx >= bgp || ty < 0 || ty >= bgp) { return NONE; }\n"
"  let map_off = screen_base + u32((ty >> 3u) * bgt + (tx >> 3u));\n"
"  if (map_off >= VRAM_END) { return NONE; }\n"
"  let tile_addr = char_base + vb(map_off) * 64u + u32((ty & 7) * 8 + (tx & 7));\n"
"  if (tile_addr >= VRAM_END) { return NONE; }\n"
"  let idx = vb(tile_addr);\n"
"  if (idx == 0u) { return NONE; }\n"
"  return pal16(idx);\n"
"}\n"
"\n"
"fn bg_bitmap(x: i32) -> u32 {\n"
"  let mode = dispcnt & 7u;\n"
"  let direct = mode != 4u;\n"
"  let bw = select(240, 160, mode == 5u); let bh = select(160, 128, mode == 5u);\n"
"  let bpp = select(1u, 2u, direct);\n"
"  let fb = select(0u, 0xA000u, mode != 3u && (dispcnt & 0x10u) != 0u);\n"
"  let pa = sx16(io16(0x20u)); let pc = sx16(io16(0x24u));\n"
"  let xt = i32(L[10]) + x * pa;\n"
"  let yt = i32(L[11]) + x * pc;\n"
"  let tx = xt >> 8u; let ty = yt >> 8u;\n"
"  if (tx < 0 || tx >= bw || ty < 0 || ty >= bh) { return NONE; }\n"
"  let off = fb + (u32(ty) * u32(bw) + u32(tx)) * bpp;\n"
"  if (off + bpp > VRAM_END) { return NONE; }\n"
"  if (direct) { return vh(off); }\n"
"  let idx = vb(off);\n"
"  if (idx == 0u) { return NONE; }\n"
"  return pal16(idx);\n"
"}\n"
"\n"
"struct Cand { color: u32, key: i32, layer: u32, t1: bool, t2: bool, valid: bool };\n"
"fn ins(t: ptr<function, Cand>, s: ptr<function, Cand>, c: Cand) {\n"
"  if (c.key < (*t).key) { *s = *t; *t = c; }\n"
"  else if (c.key < (*s).key) { *s = c; }\n"
"}\n"
"fn ch(c: u32) -> vec3<i32> { return vec3<i32>(i32(c & 31u), i32((c >> 5u) & 31u), i32((c >> 10u) & 31u)); }\n"
"fn g6(c: u32) -> i32 { return i32(((c >> 4u) & 62u) | (c >> 15u)); }\n"
"fn blend_alpha(a: u32, b: u32, eva_in: u32, evb_in: u32) -> u32 {\n"
"  let eva = i32(min(eva_in, 16u)); let evb = i32(min(evb_in, 16u));\n"
"  let r = min(31, (i32(a & 31u) * eva + i32(b & 31u) * evb + 8) >> 4u);\n"
"  let g = min(63, (g6(a) * eva + g6(b) * evb + 8) >> 4u);\n"
"  let bl = min(31, (i32((a >> 10u) & 31u) * eva + i32((b >> 10u) & 31u) * evb + 8) >> 4u);\n"
"  return u32((bl << 10u) | ((g >> 1u) << 5u) | r);\n"
"}\n"
"fn brighten(c: u32, evy: i32) -> u32 {\n"
"  var r = i32(c & 31u); var g = g6(c); var b = i32((c >> 10u) & 31u);\n"
"  r += ((31 - r) * evy + 8) >> 4u; g += ((63 - g) * evy + 8) >> 4u; b += ((31 - b) * evy + 8) >> 4u;\n"
"  return u32((b << 10u) | ((g >> 1u) << 5u) | r);\n"
"}\n"
"fn darken(c: u32, evy: i32) -> u32 {\n"
"  var r = i32(c & 31u); var g = g6(c); var b = i32((c >> 10u) & 31u);\n"
"  r -= (r * evy + 7) >> 4u; g -= (g * evy + 7) >> 4u; b -= (b * evy + 7) >> 4u;\n"
"  return u32((b << 10u) | ((g >> 1u) << 5u) | r);\n"
"}\n"
"\n"
"// The 15-bit colour of pixel (x, y).\n"
"fn compose(x: i32, y: i32) -> u32 {\n"
"  load_line(y);\n"
"  if ((dispcnt & 0x80u) != 0u) { return 0x7FFFu; }\n"
"  let mode = dispcnt & 7u;\n"
"  // window control\n"
"  var ctl = 0x3Fu;\n"
"  if ((dispcnt & 0xE000u) != 0u) {\n"
"    let winin = io16(0x48u); let winout = io16(0x4Au);\n"
"    ctl = winout & 0x3Fu;\n"
"    if ((dispcnt & 0x8000u) != 0u && objwin_hit(x, y)) { ctl = (winout >> 8u) & 0x3Fu; }\n"
"    if ((dispcnt & 0x4000u) != 0u && v_row(io16(0x46u), y) && h_in(io16(0x42u), x)) { ctl = (winin >> 8u) & 0x3Fu; }\n"
"    if ((dispcnt & 0x2000u) != 0u && v_row(io16(0x44u), y) && h_in(io16(0x40u), x)) { ctl = winin & 0x3Fu; }\n"
"  }\n"
"  let bldcnt = io16(0x50u); let alpha = io16(0x52u);\n"
"  let ft = bldcnt & 0x3Fu; let st = (bldcnt >> 8u) & 0x3Fu; let effect = (bldcnt >> 6u) & 3u;\n"
"  var top = Cand(pal16(0u), 0x70000000, 5u, (ctl & 0x20u) != 0u && (ft & 0x20u) != 0u, (st & 0x20u) != 0u, true);\n"
"  var sec = Cand(0u, 0x7FFFFFFF, 5u, false, false, false);\n"
"  for (var layer = 0u; layer < 4u; layer++) {\n"
"    let lon = mode == 0u || (mode == 1u && layer <= 2u) || (mode == 2u && layer >= 2u) || (mode >= 3u && mode <= 5u && layer == 2u);\n"
"    if (!lon || (dispcnt & (0x100u << layer)) == 0u || (ctl & (1u << layer)) == 0u) { continue; }\n"
"    var c = NONE;\n"
"    if (mode == 0u || (mode == 1u && layer < 2u)) { c = bg_text(layer, x, y); }\n"
"    else if (mode <= 2u) { c = bg_affine(layer, x); }\n"
"    else { c = bg_bitmap(x); }\n"
"    if (c == NONE) { continue; }\n"
"    let key = i32((io16(8u + layer * 2u) & 3u) * 256u + 128u + layer);\n"
"    ins(&top, &sec, Cand(c, key, layer, (ctl & 0x20u) != 0u && (ft & (1u << layer)) != 0u, (st & (1u << layer)) != 0u, true));\n"
"  }\n"
"  if ((dispcnt & 0x1000u) != 0u && (ctl & 0x10u) != 0u) {\n"
"    for (var w = 0; w < 4; w++) {\n"
"      var b = textureLoad(tspr, vec2<i32>(w, y), 0).x;\n"
"      loop {\n"
"        if (b == 0u) { break; }\n"
"        let t = firstTrailingBit(b);\n"
"        b = b & (b - 1u);\n"
"        let i = u32(w) * 32u + t;\n"
"        let h = sprite_texel(i, x, y);\n"
"        if (h == NONE) { continue; }\n"
"        let a0 = oamw(i * 2u) & 0xFFFFu; let a2 = oamw(i * 2u + 1u) & 0xFFFFu;\n"
"        ins(&top, &sec, Cand(pal16(h), i32(((a2 >> 10u) & 3u) * 256u + i), 4u, ((a0 >> 10u) & 3u) == 1u, (st & 0x10u) != 0u, true));\n"
"      }\n"
"    }\n"
"  }\n"
"  var color = top.color;\n"
"  let bldy = i32(min(io16(0x54u) & 0x1Fu, 16u));\n"
"  if (top.t1) {\n"
"    if ((effect == 1u || top.layer == 4u) && sec.valid && sec.t2 && !(top.layer == 4u && sec.layer == 4u)) {\n"
"      color = blend_alpha(color, sec.color, alpha & 0x1Fu, (alpha >> 8u) & 0x1Fu);\n"
"    } else if (effect == 2u && bldy != 0) { color = brighten(color, bldy); }\n"
"    else if (effect == 3u && bldy != 0) { color = darken(color, bldy); }\n"
"  }\n"
"  return color;\n"
"}\n"
"\n"
"@fragment fn fs_main(@builtin(position) p: vec4f) -> @location(0) vec4f {\n"
"  let x = i32(p.x); let y = i32(p.y);\n"
"  if (u32(y) >= P.gpu_lines) { return textureLoad(tcpu, vec2<i32>(x, y), 0); }\n"
"  let c = ch(compose(x, y));\n"
"  let r = (c << vec3<u32>(3u)) | (c >> vec3<u32>(2u));\n"
"  return vec4f(vec3f(r) / 255.0, 1.0);\n"
"}\n"
"@fragment fn fs_diff(@builtin(position) p: vec4f) -> @location(0) vec4f {\n"
"  let q = vec2<i32>(p.xy);\n"
"  return vec4f(abs(textureLoad(tgpu, q, 0).rgb - textureLoad(tcpu, q, 0).rgb), 1.0);\n"
"}\n"
"@fragment fn fs_show(@builtin(position) p: vec4f) -> @location(0) vec4f {\n"
"  let a = textureLoad(tacc, vec2<i32>(p.xy), 0).rgb;\n"
"  return vec4f(select(vec3f(0.0), vec3f(1.0), a > vec3f(0.0001)), 1.0);\n"
"}\n";

/* ------------------------------------------------------------------------------------------- */

static WGPUDevice dev; static WGPUQueue queue;
static WGPUTexture t_lines, t_vram, t_pal, t_oam, t_spr, t_cpu, t_gpu, t_acc;
static WGPUTextureView v_lines, v_vram, v_pal, v_oam, v_spr, v_cpu, v_gpu, v_acc;
static WGPUBuffer u_params;
static WGPURenderPipeline p_spr, p_main, p_main_tex, p_diff, p_show;
static WGPUBindGroup bg_spr, bg_main, bg_diff, bg_show;
static int ready;

/* Render-private state (declared scratch): what the GPU's persistent VRAM layer 0 holds. */
static struct { uint8_t vram[GBAGPU_VRAM_BYTES]; uint8_t img[GBAGPU_VRAM_BYTES]; uint32_t rgba[W * H]; uint32_t params[4]; } S;

static WGPUStringView sv(const char* s) { WGPUStringView v = {s, strlen(s)}; return v; }

static WGPUTexture mk_tex(uint32_t w, uint32_t h, uint32_t layers, WGPUTextureFormat f, WGPUTextureUsage u) {
  WGPUTextureDescriptor d = {.usage = u, .dimension = WGPUTextureDimension_2D, .size = {w, h, layers},
                             .format = f, .mipLevelCount = 1, .sampleCount = 1};
  return wgpuDeviceCreateTexture(dev, &d);
}

static WGPUBindGroupLayout mk_bgl(const WGPUBindGroupLayoutEntry* e, uint32_t n) {
  WGPUBindGroupLayoutDescriptor d = {.entryCount = n, .entries = e};
  return wgpuDeviceCreateBindGroupLayout(dev, &d);
}
static WGPUBindGroupLayoutEntry tex_entry(uint32_t b, WGPUTextureSampleType st, WGPUTextureViewDimension vd) {
  WGPUBindGroupLayoutEntry e = {.binding = b, .visibility = WGPUShaderStage_Fragment,
                                .texture = {.sampleType = st, .viewDimension = vd}};
  return e;
}
static WGPUBindGroupEntry bind_tex(uint32_t b, WGPUTextureView v) {
  WGPUBindGroupEntry e = {.binding = b, .textureView = v};
  return e;
}
static WGPURenderPipeline mk_pipe(WGPUShaderModule sm, WGPUBindGroupLayout bgl, const char* fs, WGPUTextureFormat fmt,
                                  const WGPUBlendState* blend) {
  WGPUPipelineLayoutDescriptor pld = {.bindGroupLayoutCount = 1, .bindGroupLayouts = &bgl};
  WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(dev, &pld);
  WGPUColorTargetState target = {.format = fmt, .blend = blend, .writeMask = WGPUColorWriteMask_All};
  WGPUFragmentState fst = {.module = sm, .entryPoint = sv(fs), .targetCount = 1, .targets = &target};
  WGPURenderPipelineDescriptor rpd = {
      .layout = pl,
      .vertex = {.module = sm, .entryPoint = sv("vs")},
      .primitive = {.topology = WGPUPrimitiveTopology_TriangleList, .frontFace = WGPUFrontFace_CCW, .cullMode = WGPUCullMode_None},
      .multisample = {.count = 1, .mask = 0xFFFFFFFF},
      .fragment = &fst,
  };
  WGPURenderPipeline p = wgpuDeviceCreateRenderPipeline(dev, &rpd);
  wgpuPipelineLayoutRelease(pl);
  return p;
}

int gbagpu_init(void) {
  dev = vh_gpu_device();
  queue = wgpuDeviceGetQueue(dev);
  wgpuDevicePushErrorScope(dev, WGPUErrorFilter_Validation);
  const WGPUTextureUsage tb = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
  const WGPUTextureUsage ra = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_RenderAttachment;
  t_lines = mk_tex(8, H, 1, WGPUTextureFormat_RGBA32Uint, tb);
  t_vram = mk_tex(256, VRAM_ROWS, GBAGPU_MAX_VER, WGPUTextureFormat_R32Uint, tb);
  t_pal = mk_tex(256, GBAGPU_LINES, 1, WGPUTextureFormat_R32Uint, tb);
  t_oam = mk_tex(256, GBAGPU_LINES, 1, WGPUTextureFormat_R32Uint, tb);
  t_spr = mk_tex(8, H, 1, WGPUTextureFormat_R32Uint, ra);
  t_cpu = mk_tex(W, H, 1, WGPUTextureFormat_RGBA8Unorm, tb);
  t_gpu = mk_tex(W, H, 1, WGPUTextureFormat_RGBA8Unorm, ra);
  t_acc = mk_tex(W, H, 1, WGPUTextureFormat_RGBA8Unorm, ra);
  v_lines = wgpuTextureCreateView(t_lines, NULL); v_vram = wgpuTextureCreateView(t_vram, NULL);
  v_pal = wgpuTextureCreateView(t_pal, NULL); v_oam = wgpuTextureCreateView(t_oam, NULL);
  v_spr = wgpuTextureCreateView(t_spr, NULL); v_cpu = wgpuTextureCreateView(t_cpu, NULL);
  v_gpu = wgpuTextureCreateView(t_gpu, NULL); v_acc = wgpuTextureCreateView(t_acc, NULL);
  WGPUBufferDescriptor bd = {.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst, .size = 16};
  u_params = wgpuDeviceCreateBuffer(dev, &bd);

  WGPUShaderSourceWGSL wgsl = {.chain = {.sType = WGPUSType_ShaderSourceWGSL}, .code = sv(kShader)};
  WGPUShaderModuleDescriptor smd = {.nextInChain = &wgsl.chain};
  WGPUShaderModule sm = wgpuDeviceCreateShaderModule(dev, &smd);

  const WGPUTextureSampleType U = WGPUTextureSampleType_Uint, F = WGPUTextureSampleType_Float;
  const WGPUTextureViewDimension D2 = WGPUTextureViewDimension_2D, DA = WGPUTextureViewDimension_2DArray;
  WGPUBindGroupLayoutEntry e_spr[3] = {
      {.binding = 0, .visibility = WGPUShaderStage_Fragment, .buffer = {.type = WGPUBufferBindingType_Uniform, .minBindingSize = 16}},
      tex_entry(1, U, D2), tex_entry(4, U, D2)};
  WGPUBindGroupLayout l_spr = mk_bgl(e_spr, 3);
  WGPUBindGroupLayoutEntry e_main[7] = {
      {.binding = 0, .visibility = WGPUShaderStage_Fragment, .buffer = {.type = WGPUBufferBindingType_Uniform, .minBindingSize = 16}},
      tex_entry(1, U, D2), tex_entry(2, U, DA), tex_entry(3, U, D2), tex_entry(4, U, D2), tex_entry(5, U, D2), tex_entry(6, F, D2)};
  WGPUBindGroupLayout l_main = mk_bgl(e_main, 7);
  WGPUBindGroupLayoutEntry e_diff[2] = {tex_entry(6, F, D2), tex_entry(7, F, D2)};
  WGPUBindGroupLayout l_diff = mk_bgl(e_diff, 2);
  WGPUBindGroupLayoutEntry e_show[1] = {tex_entry(8, F, D2)};
  WGPUBindGroupLayout l_show = mk_bgl(e_show, 1);

  WGPUBindGroupEntry b_spr[3] = {{.binding = 0, .buffer = u_params, .size = 16}, bind_tex(1, v_lines), bind_tex(4, v_oam)};
  WGPUBindGroupDescriptor gd = {.layout = l_spr, .entryCount = 3, .entries = b_spr};
  bg_spr = wgpuDeviceCreateBindGroup(dev, &gd);
  WGPUBindGroupEntry b_main[7] = {{.binding = 0, .buffer = u_params, .size = 16}, bind_tex(1, v_lines), bind_tex(2, v_vram),
                                  bind_tex(3, v_pal), bind_tex(4, v_oam), bind_tex(5, v_spr), bind_tex(6, v_cpu)};
  gd = (WGPUBindGroupDescriptor){.layout = l_main, .entryCount = 7, .entries = b_main};
  bg_main = wgpuDeviceCreateBindGroup(dev, &gd);
  WGPUBindGroupEntry b_diff[2] = {bind_tex(6, v_cpu), bind_tex(7, v_gpu)};
  gd = (WGPUBindGroupDescriptor){.layout = l_diff, .entryCount = 2, .entries = b_diff};
  bg_diff = wgpuDeviceCreateBindGroup(dev, &gd);
  WGPUBindGroupEntry b_show[1] = {bind_tex(8, v_acc)};
  gd = (WGPUBindGroupDescriptor){.layout = l_show, .entryCount = 1, .entries = b_show};
  bg_show = wgpuDeviceCreateBindGroup(dev, &gd);

  const WGPUTextureFormat ff = vh_gpu_frame_format();
  WGPUBlendState max_blend = {.color = {WGPUBlendOperation_Max, WGPUBlendFactor_One, WGPUBlendFactor_One},
                              .alpha = {WGPUBlendOperation_Max, WGPUBlendFactor_One, WGPUBlendFactor_One}};
  p_spr = mk_pipe(sm, l_spr, "fs_spr", WGPUTextureFormat_R32Uint, NULL);
  p_main = mk_pipe(sm, l_main, "fs_main", ff, NULL);
  p_main_tex = mk_pipe(sm, l_main, "fs_main", WGPUTextureFormat_RGBA8Unorm, NULL);
  p_diff = mk_pipe(sm, l_diff, "fs_diff", WGPUTextureFormat_RGBA8Unorm, &max_blend);
  p_show = mk_pipe(sm, l_show, "fs_show", ff, NULL);
  wgpuShaderModuleRelease(sm);
  wgpuBindGroupLayoutRelease(l_spr); wgpuBindGroupLayoutRelease(l_main);
  wgpuBindGroupLayoutRelease(l_diff); wgpuBindGroupLayoutRelease(l_show);

  char msg[1024]; size_t len = 0;
  if (vh_gpu_pop_error_scope(dev, msg, sizeof msg - 1, &len) > WGPUErrorType_NoError) {
    msg[len < sizeof msg - 1 ? len : sizeof msg - 1] = 0;
    vh_log("gbarecomp/valhalla GPU setup failed:"); vh_log(msg);
    return 0;
  }
  ready = 1;
  return 1;
}

void gbagpu_scratch_regions(void** ptrs, uint32_t* sizes, int* n) {
  ptrs[0] = &S; sizes[0] = sizeof S; *n = 1;
}

static int same_row(const uint8_t* a, const uint8_t* b) {
#if defined(__wasm_simd128__)
  v128_t acc = wasm_i32x4_splat(0);
  for (int i = 0; i < 1024; i += 16) acc = wasm_v128_or(acc, wasm_v128_xor(wasm_v128_load(a + i), wasm_v128_load(b + i)));
  return !wasm_v128_any_true(acc);
#else
  return memcmp(a, b, 1024) == 0;
#endif
}

static void write_tex(WGPUTexture t, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t bytes_per_texel, const void* data) {
  WGPUTexelCopyTextureInfo dst = {.texture = t, .origin = {0, y, z}, .aspect = WGPUTextureAspect_All};
  WGPUTexelCopyBufferLayout layout = {.bytesPerRow = w * bytes_per_texel, .rowsPerImage = h};
  WGPUExtent3D ext = {w, h, 1};
  wgpuQueueWriteTexture(queue, &dst, data, (size_t)w * h * bytes_per_texel, &layout, &ext);
}

static void draw_pass(WGPUCommandEncoder enc, WGPUTextureView view, WGPULoadOp load, WGPURenderPipeline pipe, WGPUBindGroup bg) {
  WGPURenderPassColorAttachment color = {.view = view, .depthSlice = WGPU_DEPTH_SLICE_UNDEFINED, .loadOp = load,
                                         .storeOp = WGPUStoreOp_Store, .clearValue = {0, 0, 0, 1}};
  WGPURenderPassDescriptor rp = {.colorAttachmentCount = 1, .colorAttachments = &color};
  WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(enc, &rp);
  wgpuRenderPassEncoderSetPipeline(pass, pipe);
  wgpuRenderPassEncoderSetBindGroup(pass, 0, bg, 0, NULL);
  wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
  wgpuRenderPassEncoderEnd(pass);
  wgpuRenderPassEncoderRelease(pass);
}

void gbagpu_render(const GbaGpuRec* rec, const uint8_t* rgb, int verify) {
  uint32_t* rgba = S.rgba;
  if (!ready) return;
  WGPUTextureView frame = vh_gpu_frame_view();
  const uint32_t gpu_lines = rec->gpu_lines;

  /* uploads: what differs from what this renderer last put on the GPU */
  write_tex(t_lines, 0, 0, 8, H, 16, rec->lines);
  if (rec->npal) write_tex(t_pal, 0, 0, 256, rec->npal, 4, rec->pal);
  if (rec->noam) write_tex(t_oam, 0, 0, 256, rec->noam, 4, rec->oam);
  /* VRAM layer 0 = the final image: upload the rows that differ from what the GPU holds */
  for (uint32_t r = 0; r < VRAM_ROWS;) {
    if (same_row(rec->vram + r * 1024, S.vram + r * 1024)) { ++r; continue; }
    uint32_t r1 = r + 1;
    while (r1 < VRAM_ROWS && !same_row(rec->vram + r1 * 1024, S.vram + r1 * 1024)) ++r1;
    write_tex(t_vram, r, 0, 256, r1 - r, 4, rec->vram + r * 1024);
    memcpy(S.vram + r * 1024, rec->vram + r * 1024, (size_t)(r1 - r) * 1024);
    r = r1;
  }
  /* earlier images of a frame with mid-frame VRAM changes: undo newest first; layer = nver-1 - count */
  if (rec->nver > 1 && gpu_lines) {
    memcpy(S.img, rec->vram, GBAGPU_VRAM_BYTES);
    int32_t i = (int32_t)rec->nundo - 1;
    for (uint32_t j = rec->nver - 1; j >= 1; --j) {
      while (i >= 0 && rec->undo[i].ver == j) { memcpy(S.img + (size_t)rec->undo[i].block * 32, rec->undo[i].old, 32); --i; }
      write_tex(t_vram, 0, rec->nver - j, 256, VRAM_ROWS, 4, S.img);
    }
  }
  /* CPU-composed rows: the tail of a hybrid frame, or the whole frame for verify */
  uint32_t cpu_from = verify ? 0 : gpu_lines;
  if (cpu_from < H && rgb) {
    for (uint32_t i = cpu_from * W; i < (uint32_t)(W * H); ++i)
      rgba[i] = 0xFF000000u | rgb[3 * i] | (rgb[3 * i + 1] << 8) | (rgb[3 * i + 2] << 16);
    write_tex(t_cpu, cpu_from, 0, W, H - cpu_from, 4, rgba + cpu_from * W);
  }
  S.params[0] = rec->nver; S.params[1] = gpu_lines; S.params[2] = 0; S.params[3] = 0;
  wgpuQueueWriteBuffer(queue, u_params, 0, S.params, 16);

  WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(dev, NULL);
  draw_pass(enc, v_spr, WGPULoadOp_Clear, p_spr, bg_spr);
  if (!verify) {
    draw_pass(enc, frame, WGPULoadOp_Clear, p_main, bg_main);
  } else {
    draw_pass(enc, v_gpu, WGPULoadOp_Clear, p_main_tex, bg_main);
    draw_pass(enc, v_acc, WGPULoadOp_Load, p_diff, bg_diff);
    draw_pass(enc, frame, WGPULoadOp_Clear, p_show, bg_show);
  }
  WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, NULL);
  wgpuQueueSubmit(queue, 1, &cmd);
  wgpuCommandBufferRelease(cmd);
  wgpuCommandEncoderRelease(enc);
}
