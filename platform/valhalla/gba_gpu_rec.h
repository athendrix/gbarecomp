/* The per-frame PPU record the Valhalla GPU path hands from update to render (C and C++).
 *
 * During the emulation tick (valhalla_update) the PPU composes no pixels: gba_gpu_capture.cpp
 * records, for each of the 160 visible lines, every input of the CPU scanline compositor
 * (src/gba/gba_ppu_fast.inc), as latched at the raster boundary. valhalla_render then uploads what
 * changed and gba_gpu_present.c draws the frame with a fragment shader.
 *
 * The record is a pure function of the emulation (it lives in ordinary linear memory, so it is
 * part of the state hash and of snapshots, and a restore brings the matching frame back). The GPU
 * side keeps its own copies in scratch memory and diffs against them, so it never depends on which
 * frames were rendered before.
 *
 * Exactness of the mid-frame bookkeeping (how a line sees VRAM / palette / OAM):
 *   - the 0x60-byte IO image, per line (scroll, BGxCNT, affine, windows, blend, ...). Exact.
 *   - palette and OAM: a full 1 KB snapshot whenever the content differs from the previous line's
 *     (at most one per line, so 160 slots can never overflow). Exact.
 *   - VRAM: a 96 KB shadow holds the content as of the last captured line; VRAM writes are tracked
 *     with a 32-byte dirty bitmap in the bus. A write that changes content mid-frame logs the
 *     OLD 32-byte blocks ("undo" entries) and bumps the version counter, so the images seen by
 *     earlier lines are rebuilt by undoing, newest first. At most GBAGPU_MAX_VER images (7
 *     mid-frame change lines) and GBAGPU_MAX_UNDO blocks (64 KB of changed data) per frame; when a
 *     line would exceed either, that line and every later one of the frame are composed by the CPU
 *     compositor as before (gpu_lines < 160, "hybrid" frame). Output is always exact.
 */
#ifndef GBA_GPU_REC_H
#define GBA_GPU_REC_H

#include <stdint.h>

#define GBAGPU_LINES 160
#define GBAGPU_VRAM_BYTES (96 * 1024)
#define GBAGPU_MAX_VER 8      /* distinct VRAM images (versions) per frame */
#define GBAGPU_MAX_UNDO 2048  /* changed 32-byte VRAM blocks logged per frame */

/* Line record: 32 words = 128 bytes. w[0..23] is the IO page 0x000..0x05F as the compositor sees it
 * (DISPCNT in w[0] low half), except that BG2X/BG2Y/BG3X/BG3Y (w[10], w[11], w[14], w[15]) hold the
 * full 32-bit start coordinate of THIS line (hardware reference + y*PB/PD), so a pixel x samples
 * (w + x*PA/PC) >> 8. w[24] = palette snapshot | OAM snapshot << 8 | VRAM version count << 16
 * (the number of mid-frame VRAM changes at or before this line). */
typedef struct GbaGpuLine { uint32_t w[32]; } GbaGpuLine;

typedef struct GbaGpuUndo {
  uint16_t block;   /* 32-byte block index in VRAM */
  uint8_t ver;      /* the change this block belongs to (1 = first mid-frame change line) */
  uint8_t pad;
  uint8_t old[32];  /* content before the change */
} GbaGpuUndo;

typedef struct GbaGpuRec {
  /* completed frame (valid after the frame is latched at VBlank start) */
  uint32_t frame;      /* frames recorded since power-on */
  uint32_t gpu_lines;  /* lines [0, gpu_lines) are composed by the GPU; the rest by the CPU */
  uint32_t nver;       /* VRAM images in the frame (1 = VRAM did not change mid-frame) */
  uint32_t npal, noam; /* palette / OAM snapshots used */
  uint32_t nundo;      /* undo blocks used */
  uint32_t stat_hybrid;  /* frames that went hybrid (statistics) */
  uint32_t stat_changes; /* mid-frame VRAM change lines seen (statistics) */
  uint32_t stat_dirty_lines, stat_blocks; /* lines with pending VRAM writes / 32-byte blocks compared (statistics) */
  GbaGpuLine lines[GBAGPU_LINES];
  uint8_t pal[GBAGPU_LINES][1024];
  uint8_t oam[GBAGPU_LINES][1024];
  GbaGpuUndo undo[GBAGPU_MAX_UNDO];
  uint8_t vram[GBAGPU_VRAM_BYTES];   /* VRAM as of the last captured line */
} GbaGpuRec;

#ifdef __cplusplus
extern "C" {
#endif

/* Render-side (gba_gpu_present.c). All GPU calls happen in init/render. */
int gbagpu_init(void);                       /* 1 on success, 0 if the GPU resources could not be made */
/* rgb: the CPU compositor's latched frame (240x160 RGB888) or NULL; used for hybrid frames
 * (rows >= gpu_lines) and for verify mode. */
void gbagpu_render(const GbaGpuRec* rec, const uint8_t* rgb, int verify);
/* Scratch regions the renderer writes (one region: declare it with vh_scratch in init). */
void gbagpu_scratch_regions(void** ptrs, uint32_t* sizes, int* n);

#ifdef __cplusplus
}
#endif
#endif
