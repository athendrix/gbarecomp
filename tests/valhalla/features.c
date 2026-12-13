/* Original GBA homebrew for exercising the PPU (CC0 / public domain).
 * Cycles through scenes (120 frames each, no input needed) that use: text BGs with scroll and flips,
 * 256-colour tiles, affine BGs (rotation, wrap), sprites (flips, 256 colours, rotation/scaling, double
 * size, semi-transparent, priorities, edges), windows (WIN0, WIN1, OBJ window), alpha / brighten /
 * darken, bitmap modes 3/4/5 with page flipping, an HBlank IRQ that changes scroll, palette and VRAM
 * in the middle of the frame, and HBlank DMA scroll tables.
 * All data is generated at run time; there are no variables in .data/.bss (the linker script drops
 * them), so state lives in EWRAM at a fixed address. */
typedef unsigned short u16; typedef unsigned int u32; typedef signed int s32; typedef unsigned char u8;
#define REG16(a) (*(volatile u16*)(a))
#define REG32(a) (*(volatile u32*)(a))
#define DISPCNT REG16(0x04000000)
#define DISPSTAT REG16(0x04000004)
#define VCOUNT REG16(0x04000006)
#define BGCNT(n) REG16(0x04000008 + 2 * (n))
#define BGHOFS(n) REG16(0x04000010 + 4 * (n))
#define BGVOFS(n) REG16(0x04000012 + 4 * (n))
#define BG2PA REG16(0x04000020)
#define BG2PB REG16(0x04000022)
#define BG2PC REG16(0x04000024)
#define BG2PD REG16(0x04000026)
#define BG2X REG32(0x04000028)
#define BG2Y REG32(0x0400002C)
#define BG3PA REG16(0x04000030)
#define BG3PB REG16(0x04000032)
#define BG3PC REG16(0x04000034)
#define BG3PD REG16(0x04000036)
#define BG3X REG32(0x04000038)
#define BG3Y REG32(0x0400003C)
#define WIN0H REG16(0x04000040)
#define WIN1H REG16(0x04000042)
#define WIN0V REG16(0x04000044)
#define WIN1V REG16(0x04000046)
#define WININ REG16(0x04000048)
#define WINOUT REG16(0x0400004A)
#define MOSAIC REG16(0x0400004C)
#define BLDCNT REG16(0x04000050)
#define BLDALPHA REG16(0x04000052)
#define BLDY REG16(0x04000054)
#define DMA0SAD REG32(0x040000B0)
#define DMA0DAD REG32(0x040000B4)
#define DMA0CNT REG32(0x040000B8)
#define IE REG16(0x04000200)
#define IF REG16(0x04000202)
#define IME REG16(0x04000208)
#define VRAM8 ((volatile u8*)0x06000000)
#define VRAM16 ((volatile u16*)0x06000000)
#define BGPAL ((volatile u16*)0x05000000)
#define OBJPAL ((volatile u16*)0x05000200)
#define OAM ((volatile u16*)0x07000000)

struct St { u32 frame, scene, rng, hb_mode, tick, in_scene; s32 sintab[256]; u16 dmatab[160]; };
#define G ((volatile struct St*)0x02000000)

__attribute__((target("arm"))) static void irq_handler(void) {
    u16 flags = IF;
    IF = flags;
    REG16(0x03007FF8) |= flags;
    if (flags & 2) {                       /* HBlank of the line that was just drawn: set up the next one */
        u32 line = VCOUNT;
        u32 m = G->hb_mode;
        u32 nl = line + 1;
        if (m == 1) {                      /* wavy BG0 */
            BGHOFS(0) = (u16)(G->sintab[(nl * 3 + G->frame * 2) & 255] >> 10);
        } else if (m == 2) {               /* palette + tile data change at a given line */
            if (nl == 60) { BGPAL[1] = 0x001F; BGPAL[2] = 0x7C00; }
            if (nl == 100) { BGPAL[1] = 0x03E0; BGPAL[2] = 0x7FFF; for (int i = 0; i < 8; i++) VRAM16[16 + i] = 0x4321 + (u16)i; }
            if (nl == 130) { BGPAL[0] = 0x7FFF; }
        } else if (m == 3) {               /* VRAM tile word changes every 8 lines: more versions than the GPU path takes */
            if ((nl & 7) == 0) VRAM16[16 + ((nl >> 3) & 7)] = (u16)(0x1111 * ((nl >> 3) & 15) + G->frame);
        } else if (m == 4) {               /* per-line backdrop gradient */
            BGPAL[0] = (u16)((nl >> 3) | ((nl >> 4) << 5) | (((nl >> 2) & 31) << 10));
        } else if (m == 5) {               /* per-line affine matrix and window edge */
            BG2PA = (u16)(0x100 + (G->sintab[(nl * 2 + G->frame) & 255] >> 12));
            WIN0H = (u16)(((nl >> 1) << 8) | (240 - (nl >> 1)));
        } else if (m == 6) {               /* OAM changes mid-frame: move sprite 0 */
            OAM[1] = (u16)((nl & 255) | 0x4000 * 0);
        }
    }
}

static inline u16 rgb(int r, int g, int b) { return (u16)((r & 31) | ((g & 31) << 5) | ((b & 31) << 10)); }
static inline void vsync(void) { register int r0 __asm__("r0"); __asm__ volatile("swi 5" : "=r"(r0) : : "r1", "r2", "r3", "memory"); }
static u32 rnd(void) { G->rng = G->rng * 1664525u + 1013904223u; return G->rng >> 8; }
static void zero16(volatile u16* p, u32 n) { for (u32 i = 0; i < n; i++) p[i] = 0; }

static void gen_sin(void) {   /* Minsky circle: sin/cos in Q16, 256 steps per turn */
    s32 c = 65536, s = 0;
    for (int i = 0; i < 256; i++) {
        G->sintab[i] = s;
        c -= (s * 25) >> 10; s += (c * 25) >> 10;   /* eps = 25/1024 ~ 2*pi/256 */
    }
}
static s32 sinq(u32 a) { return G->sintab[a & 255]; }
static s32 cosq(u32 a) { return G->sintab[(a + 64) & 255]; }

static void gen_pal(void) {
    for (int i = 0; i < 256; i++) {
        u16 c = rgb(i * 3, i * 5 + 2, i * 7 + 9);
        if (i & 8) c |= 0x8000;          /* palette bit 15 carries a sixth green bit in blends */
        BGPAL[i] = c; OBJPAL[i] = (u16)(rgb(i * 5 + 4, i * 2, i * 3 + 1) | ((i & 4) ? 0x8000 : 0));
    }
    BGPAL[0] = rgb(2, 4, 10);
    BGPAL[1] = rgb(31, 0, 0);
}
static void gen_tiles(void) {
    /* char block 0 (4bpp, 512 tiles at 0x0000), char blocks 1-2 (8bpp at 0x4000), OBJ tiles (1024 at 0x10000) */
    for (u32 t = 0; t < 512; t++)
        for (u32 y = 0; y < 8; y++) {
            u32 v = 0;
            for (u32 x = 0; x < 8; x++) {
                u32 p = (x * 3 + y * 5 + t) & 15;
                if (((x ^ y) + t) % 8 == 0 || ((t & 3) == 0 && x == y)) p = 0;
                v |= p << (4 * x);
            }
            REG32(0x06000000 + t * 32 + y * 4) = v;
        }
    for (u32 t = 0; t < 256; t++)
        for (u32 y = 0; y < 8; y++) {
            u32 a = 0, b = 0;
            for (u32 x = 0; x < 4; x++) { a |= (((x * 17 + y * 3 + t) & 255) | ((x + y) == 3 ? 0 : 0)) << (8 * x); b |= (((x * 29 + 11 * y + t * 2 + 4) & 255)) << (8 * x); }
            if ((t & 7) == 3) a = 0;
            REG32(0x06004000 + t * 64 + y * 8) = a; REG32(0x06004000 + t * 64 + y * 8 + 4) = b;
        }
    for (u32 t = 0; t < 1024; t++)
        for (u32 y = 0; y < 8; y++) {
            u32 v = 0;
            for (u32 x = 0; x < 8; x++) {
                u32 p = (x + y + (t >> 2) * 3) & 15;
                u32 dx = x * 2 - 7, dy = y * 2 - 7;
                if (dx * dx + dy * dy > 80 + (t & 15) * 2 && (t & 8)) p = 0;
                if (p == 0 && (t & 1)) p = 1 + ((x ^ y) & 7);
                v |= p << (4 * x);
            }
            REG32(0x06010000 + t * 32 + y * 4) = v;
        }
}
static void gen_maps(void) {
    for (u32 i = 0; i < 32 * 32; i++) VRAM16[0xC000 / 2 + i] = (u16)((1 + (rnd() & 255)) | ((rnd() & 1) << 10) | ((rnd() & 1) << 11) | ((i & 3) << 12));
    for (u32 i = 0; i < 64 * 32; i++) {
        u32 blk = (i >> 5) & 1 ? 0 : 0;   /* screen blocks 26-27: 64x32 */
        (void)blk;
        u32 x = i & 63, y = i >> 6;
        u32 o = (x >> 5) * 0x400 + (y * 32 + (x & 31));
        VRAM16[0xD000 / 2 + o] = (u16)((1 + ((i * 7) & 127)) | ((rnd() & 1) << 10));
    }
    for (u32 i = 0; i < 32 * 32; i++) VRAM16[0xE000 / 2 + i] = (u16)(((rnd() & 3) == 0) ? 0 : (1 + (rnd() & 127)) | ((rnd() & 1) << 11));
    /* affine maps (8-bit entries): BG3 at 0xF000 (256x256 -> 32x32 tiles = 1024 bytes), BG2 at 0xE800 sized 128 */
    for (u32 i = 0; i < 1024; i++) VRAM8[0xF000 + i] = (u8)(((i * 13) ^ (i >> 5)) & 0x7F) + (((i & 31) == 0 || (i >> 5) == 0) ? 1 : 0);
    for (u32 i = 0; i < 256; i++) VRAM8[0xE800 + i] = (u8)(((i * 5) + (i >> 4)) & 0x3F);
}

static void oam_clear(void) { for (int i = 0; i < 128; i++) { OAM[i * 4] = 0x200; OAM[i * 4 + 1] = 0; OAM[i * 4 + 2] = 0; } }
static void spr(int i, u32 a0, u32 a1, u32 a2) { OAM[i * 4] = (u16)a0; OAM[i * 4 + 1] = (u16)a1; OAM[i * 4 + 2] = (u16)a2; }
static void aff(int g, s32 pa, s32 pb, s32 pc, s32 pd) { OAM[g * 16 + 3] = (u16)pa; OAM[g * 16 + 7] = (u16)pb; OAM[g * 16 + 11] = (u16)pc; OAM[g * 16 + 15] = (u16)pd; }

static void scene_setup(u32 sc) {
    G->hb_mode = 0; DMA0CNT = 0; oam_clear();
    WIN0H = WIN1H = WIN0V = WIN1V = WININ = WINOUT = 0; BLDCNT = BLDALPHA = BLDY = 0;
    for (int i = 0; i < 4; i++) { BGHOFS(i) = 0; BGVOFS(i) = 0; }
    BG2PA = BG2PD = BG3PA = BG3PD = 0x100; BG2PB = BG2PC = BG3PB = BG3PC = 0; BG2X = BG2Y = BG3X = BG3Y = 0;
    BGCNT(0) = 0x1800 | 0x00;               /* sb 24, cb 0, 4bpp, 32x32, prio 0 */
    BGCNT(1) = 0x1A00 | (1 << 2) | 0x80 | 0x4000 | 1;  /* sb 26, cb 1, 8bpp, 64x32, prio 1 */
    BGCNT(2) = 0x1C00 | 2;                  /* sb 28 4bpp text, prio 2 */
    BGCNT(3) = 0x1E00 | (1 << 2) | 0x80 | 3;/* prio 3 (8bpp text unless the scene turns it affine) */
    if (sc == 0) { DISPCNT = 0x0100 | 0x0200 | 0x0400 | 0x0800; G->hb_mode = 1; }
    else if (sc == 1) { DISPCNT = 1 | 0x0100 | 0x0200 | 0x0400; BGCNT(2) = 0x1C00 | (1 << 2) | 0x2000 | 0x4000 | 2; }  /* BG2 affine, wrap, 256x256 map @0xE000.. */
    else if (sc == 2) { DISPCNT = 2 | 0x0400 | 0x0800; BGCNT(2) = (29 << 8) | (2 << 2) | 0x2000 | 0x0000 | 2; BGCNT(3) = (30 << 8) | (2 << 2) | 0x4000 | 0x2000 * 0 | 1; }
    else if (sc == 3) {
        DISPCNT = 0x0040 | 0x0100 | 0x0200 | 0x1000; BLDCNT = 0x0041 | 0x2400 * 0 | 0x0200 * 0 | (1 << 6) * 0;
        BLDALPHA = 0x0A06; BLDCNT = (1 << 6) | 0x01 | 0x10 | (0x02 << 8) | (0x20 << 8);
        for (int i = 0; i < 12; i++) spr(i, 20 + ((i * 21) & 127) | (i & 1) * 0x2000, 8 + i * 17 + (((i & 3) == 3) ? 0x4000 : 0) + ((i & 4) ? 0x1000 : 0) + ((i & 8) ? 0x2000 : 0), 40 + i * 3 + ((i & 3) << 10) + ((i & 1) << 12));
        spr(12, 60 | 0x2000, 30 | 0x8000, 300 | (1 << 10)); /* 256-colour 32x32 */
        spr(13, 100 | (1 << 10), 500 | 0x4000, 90);        /* semi-transparent, near the left edge (x = -12) */
        spr(14, 0x0100 | 80, 140 | 0x4000 | 0, 120);       /* affine group 0 */
        spr(15, 0x0300 | 100 | 0x4000 * 0, 60 | (1 << 9) | 0x8000, 150); /* affine double-size, group 1 */
        spr(16, 0x0100 | 30 | (1 << 10), 190 | (2 << 9) | 0x4000, 200);  /* semi-transparent affine group 2 */
        spr(17, 0x4000 | 120, 10 | 0xC000 * 0 | 0x4000, 64 + 0); /* wide */
        spr(18, 0x8000 | 8, 220 | 0x8000, 70);                 /* tall, near the right edge */
        spr(19, 5, 230 | 0x4000, 66 | (1 << 10 << 0));
    }
    else if (sc == 4) {
        DISPCNT = 0x0100 | 0x0200 | 0x0400 | 0x1000 | 0x2000 | 0x4000 | 0x8000;
        WININ = 0x3B | (0x1D << 8); WINOUT = 0x37 | (0x23 << 8);
        BLDCNT = (1 << 6) * 2 | 0x3F; BLDY = 6;
        spr(0, 40 | (2 << 10), 60 | 0x8000, 10); spr(1, 90 | (2 << 10) | 0x0100, 150 | 0x8000, 30);
        spr(2, 20, 100 | 0x4000, 50); spr(3, 100, 40 | 0x4000, 60 | (1 << 10));
        spr(4, 70 | (1 << 10), 80 | 0x8000, 20 | (1 << 12));
        aff(0, 0x100, 0, 0, 0x100);
    }
    else if (sc == 5) { DISPCNT = 3 | 0x0400 | 0x1000; BG2PA = 0x100; BG2PD = 0x100; spr(0, 40, 40 | 0x4000, 520); spr(1, 90 | (1 << 10), 120 | 0x8000, 530); spr(2, 20, 20, 50); BLDCNT = 0x44 | (0x08 << 8) | 0x40; BLDALPHA = 0x0808; }
    else if (sc == 6) { DISPCNT = 0x0100 | 0x0200 | 0x0400 | 0x1000; G->hb_mode = 2; spr(0, 30, 50 | 0x4000, 60); BLDCNT = 0x40 | 0x03; BLDY = 8; }
    else if (sc == 7) { DISPCNT = 0x0100 | 0x0400 | 0x1000; G->hb_mode = 3; spr(0, 50 | (1 << 10), 80, 12); BLDCNT = 0x0041 | (0x3F << 8) | 0x80 * 0 ; BLDALPHA = 0x0804; }
    else if (sc == 8) { DISPCNT = 0x0100 | 0x0200 | 0x0400 | 0x1000 | 0x0040; G->hb_mode = 4; spr(0, 70, 100, 3); BLDCNT = 0x00C0 | 0x0F; BLDY = 5; }
    else if (sc == 9) { DISPCNT = 2 | 0x0400 | 0x0800 | 0x2000; G->hb_mode = 5; BGCNT(2) = (29 << 8) | (2 << 2) | 0x2000 | 2; WININ = 0x3F; WINOUT = 0x04; }
    else if (sc == 10) { DISPCNT = 0x0100 | 0x1000; G->hb_mode = 6; spr(0, 40, 60 | 0x8000, 4); spr(1, 100, 100, 5); BLDCNT = 0; }
    else if (sc == 11) { DISPCNT = 4 | 0x0400 | 0x1000; BG2PA = BG2PD = 0x100; for (u32 i = 0; i < 38400; i++) VRAM8[i] = (u8)((i * 7 + (i >> 8)) & 255); spr(0, 40, 40, 512); }
    else if (sc == 12) { DISPCNT = 5 | 0x0400; for (u32 i = 0; i < 160 * 128 * 2; i++) VRAM8[i] = (u8)(i * 3 + (i >> 9)); for (u32 i = 0; i < 160 * 128 * 2; i += 2) VRAM16[0xA000 / 2 + i / 2] = (u16)(~VRAM16[i / 2]); }
    else if (sc == 13) { DISPCNT = 1 | 0x0100 | 0x0400 | 0x1000; BGCNT(2) = 0x1C00 | (1 << 2) | 0x4000 | 2; G->hb_mode = 5; spr(0, 0x100 | 60, 100 | 0x8000, 200); aff(0, 0x180, 0x40, -0x40, 0x180); }
}

#define NSCENES 14

int main(void) {
    REG32(0x03007FFC) = (u32)irq_handler;
    G->frame = 0; G->rng = 12345; gen_sin();
    DISPCNT = 0x80;                         /* forced blank while loading */
    gen_pal(); gen_tiles(); gen_maps();
    DISPSTAT = 8 | 0x10;                    /* VBlank + HBlank IRQ */
    IE = 1 | 2; IME = 1;
    G->scene = 0xFFFF;
    for (;;) {
        vsync();
        G->frame++;
        u32 f = G->frame;
        if (++G->in_scene >= 60) { G->in_scene = 0; G->tick++; if (G->tick >= NSCENES) G->tick = 0; }
        u32 sc = G->tick;
        if (sc != G->scene) { G->scene = sc; scene_setup(sc); if (sc == 11 || sc == 5) { /* bitmap content */ if (sc == 5) for (u32 j = 0; j < 160; j++) for (u32 i = 0; i < 240; i++) VRAM16[j * 240 + i] = rgb(i >> 3, j >> 2, (i ^ j) >> 3); } }
        u32 t = f & 255;
        /* per-scene animation */
        if (sc == 0) { BGHOFS(1) = (u16)(f * 2); BGVOFS(1) = (u16)(f); BGHOFS(2) = (u16)(f >> 1); BGVOFS(2) = (u16)(f * 3); BGVOFS(0) = (u16)(f >> 2); BGHOFS(3) = (u16)(-(s32)f); }
        if (sc == 1 || sc == 13) {
            s32 c = cosq(t * 2) >> 8, s = sinq(t * 2) >> 8;
            BG2PA = (u16)c; BG2PB = (u16)-s; BG2PC = (u16)s; BG2PD = (u16)c;
            BG2X = (u32)((120 << 8) - (c * 120 + -s * 80)); BG2Y = (u32)((80 << 8) - (s * 120 + c * 80));
            BGHOFS(0) = (u16)f; BGHOFS(1) = (u16)(f * 2);
            if (sc == 13) { aff(0, cosq(t * 3) >> 8, -(sinq(t * 3) >> 8), sinq(t * 3) >> 8, cosq(t * 3) >> 8); spr(0, 0x100 | 0x200 | (f & 63) + 40, 100 + (f & 31) | 0x8000, 200); }
        }
        if (sc == 2) {
            s32 sh = 0x100 + (sinq(t) >> 9);
            BG2PA = (u16)sh; BG2PD = (u16)sh; BG2X = (u32)(f << 6); BG2Y = (u32)((s32)0 - (s32)(f << 5));
            BG3PA = (u16)(0x200 - (sh >> 1)); BG3PB = (u16)(cosq(t) >> 10); BG3PC = (u16)(sinq(t) >> 10); BG3PD = (u16)0x100; BG3X = (u32)(-(s32)(f << 7)); BG3Y = (u32)(f << 4);
        }
        if (sc == 3) {
            aff(0, cosq(t * 2) >> 8, -(sinq(t * 2) >> 8), sinq(t * 2) >> 8, cosq(t * 2) >> 8);
            aff(1, 0x80 + (cosq(t) >> 9), 0, 0, 0x180 - (sinq(t) >> 9));
            aff(2, 0x100, sinq(t * 3) >> 8, 0, 0x100);
            for (int i = 0; i < 12; i++) { OAM[i * 4 + 1] = (u16)((OAM[i * 4 + 1] & 0xFE00) | ((u32)(20 + ((i * 21) & 127) + (f >> 1)) & 255)); }
            BGHOFS(0) = (u16)(f >> 1);
            BLDALPHA = (u16)((f & 15) | (((f >> 1) & 15) << 8) * 1); if (BLDALPHA == 0) BLDALPHA = 0x1010;
        }
        if (sc == 4) {
            u32 x0 = 20 + (f & 127), y0 = 20 + ((f >> 1) & 63);
            WIN0H = (u16)((x0 << 8) | (x0 + 80)); WIN0V = (u16)((y0 << 8) | (y0 + 70));
            WIN1H = (u16)(((200 - (f & 127)) << 8) | 239); WIN1V = (u16)((10 << 8) | (130 + (f & 15)));
            OAM[1] = (u16)((OAM[1] & 0xFE00) | (60 + (f & 63))); OAM[5] = (u16)((OAM[5] & 0xFE00) | ((150 + (f & 63)) & 0x1FF));
            BGHOFS(0) = (u16)f; BGVOFS(1) = (u16)(f * 2);
            BLDCNT = (u16)(((f >> 5) & 3) << 6 | 0x3F | (0x1F << 8)); BLDALPHA = 0x0C04; BLDY = (u16)(f & 15);
        }
        if (sc == 5) {
            for (u32 i = 0; i < 240; i++) VRAM16[((f * 2) & 127) * 240 + i] = rgb(31, 31, 31);
            s32 c = cosq(t) >> 9, s = sinq(t) >> 9;
            BG2PA = (u16)(0x100 + c); BG2PB = (u16)s; BG2PC = (u16)-s; BG2PD = (u16)(0x100 + c);
            BG2X = (u32)(-(s32)(c * 20)); BG2Y = (u32)(s * 20);
            OAM[1] = (u16)((OAM[1] & 0xFE00) | ((40 + (f & 127)) & 0x1FF));
        }
        if (sc == 6 || sc == 7 || sc == 8 || sc == 10) {
            BGHOFS(0) = (u16)(f >> 1); BGVOFS(2) = (u16)f;
            OAM[1] = (u16)((OAM[1] & 0xFE00) | ((40 + (f & 127)) & 0x1FF));
            if (sc == 10) { OAM[5] = (u16)((OAM[5] & 0xFE00) | ((20 + (f & 127)) & 0x1FF)); }
            if (sc == 6) { BGPAL[0] = rgb(2, 4, 10); BGPAL[1] = rgb(31, 0, 0); BGPAL[2] = rgb(0, 31, 0); }
        }
        if (sc == 9) {
            BG2X = (u32)(f << 7); BG2Y = (u32)(f << 6);
        }
        if (sc == 11) { DISPCNT = (u16)(4 | 0x0400 | 0x1000 | ((f & 16) ? 0x10 : 0)); OAM[1] = (u16)((OAM[1] & 0xFE00) | ((40 + (f & 63)) & 0x1FF)); }
        if (sc == 12) { DISPCNT = (u16)(5 | 0x0400 | ((f & 8) ? 0x10 : 0)); BG2PA = 0x100; BG2PD = 0x100; BG2X = (u32)((f & 15) << 8); }
        if (sc == 12 || sc == 11) { if ((f & 31) == 0) DISPCNT |= 0; }
        if ((f & 127) == 100) DISPCNT |= 0x80 * 0;
        /* HBlank DMA scroll table: every other scene instance uses DMA instead of the IRQ for BG0 scroll */
        if (sc == 3 || sc == 4) {
            for (u32 i = 0; i < 160; i++) G->dmatab[i] = (u16)((sinq(i * 3 + f * 2) >> 11) & 0x1FF);
            DMA0CNT = 0; DMA0SAD = (u32)(&G->dmatab[1]); DMA0DAD = 0x04000010;
            DMA0CNT = 0x80000000u | (2u << 21) | (1u << 25) | (2u << 28) | 1u;   /* enable, dest fixed, repeat, HBlank, 1 halfword */
        }
    }
}
