/* Original GBA homebrew for the Valhalla proof of concept (public domain / CC0).
 * Mode 3: an animated gradient; a square moves with the D-pad, A recolours it.
 * Uses SWI 5 (VBlankIntrWait) so the BIOS HLE path is exercised. */
typedef unsigned short u16; typedef unsigned int u32;
#define REG16(a) (*(volatile u16*)(a))
#define REG32(a) (*(volatile u32*)(a))
#define VRAM ((volatile u16*)0x06000000)
#define KEYINPUT REG16(0x04000130)
#define DISPCNT REG16(0x04000000)
#define DISPSTAT REG16(0x04000004)
#define IE REG16(0x04000200)
#define IME REG16(0x04000208)

/* The BIOS calls the user IRQ handler in ARM state, so it must be ARM code. Like any GBA
 * handler it acknowledges IF and, for VBlankIntrWait/IntrWait, ORs the flags into BIOS_IF. */
__attribute__((target("arm"))) static void irq_handler(void) {
    u16 flags = REG16(0x04000202);
    REG16(0x04000202) = flags;
    REG16(0x03007FF8) |= flags;
}

static inline void vblank_wait(void) {
    register int r0 __asm__("r0");
    __asm__ volatile("swi 5" : "=r"(r0) : : "r1", "r2", "r3", "memory");
}

static inline u16 rgb(int r, int g, int b) { return (u16)((r & 31) | ((g & 31) << 5) | ((b & 31) << 10)); }

static inline u16 bg(int i, int j) { return rgb(i >> 3, j >> 2, (i ^ j) >> 3); }

int main(void) {
    REG32(0x03007FFC) = (u32)irq_handler;
    DISPSTAT = 8;           /* VBlank IRQ enable */
    IE = 1;                 /* VBlank */
    IME = 1;
    REG16(0x04000020) = 0x100; REG16(0x04000026) = 0x100; /* BG2PA/PD: identity (bitmap modes sample through the affine matrix) */
    DISPCNT = 0x0403;       /* mode 3, BG2 */
    for (int j = 0; j < 160; j++)
        for (int i = 0; i < 240; i++) VRAM[j * 240 + i] = bg(i, j);
    int x = 100, y = 70, color = 31, t = 0, bar = 0;
    u16 prev_keys = 0;
    for (;;) {
        vblank_wait();
        u16 k = ~KEYINPUT;
        /* erase the square and the bar, then redraw them (cheap enough for one frame) */
        for (int j = 0; j < 16; j++)
            for (int i = 0; i < 16; i++) VRAM[(y + j) * 240 + x + i] = bg(x + i, y + j);
        for (int i = 0; i < 240; i++) VRAM[bar * 240 + i] = bg(i, bar);
        if (k & 0x10) x += 2; if (k & 0x20) x -= 2;
        if (k & 0x40) y -= 2; if (k & 0x80) y += 2;
        if ((k & 1) && !(prev_keys & 1)) color = (color + 7) & 31;
        prev_keys = k;
        if (x < 0) x = 0; if (x > 224) x = 224;
        if (y < 0) y = 0; if (y > 144) y = 144;
        t++;
        bar += 2; if (bar >= 160) bar = 0;
        for (int i = 0; i < 240; i++) VRAM[bar * 240 + i] = rgb(31, 31, 31);
        for (int j = 0; j < 16; j++)
            for (int i = 0; i < 16; i++)
                VRAM[(y + j) * 240 + x + i] = rgb(color, 31 - color, (k & 1) ? 31 : 0);
    }
}
