#ifndef SWITCH_HANDOFF_DISPLAY_H
#define SWITCH_HANDOFF_DISPLAY_H
#include "../../kits/SwitchFont/SwitchFont5x7.h"

// The OLED firmware's live framebuffer, as read on hardware:
// 720 x 1280, a8b8g8r8, rot=3, pitch=2880, span=0x384000.
// No controller/MMIO access: only aligned stores inside the pixel buffer.
#define DISPLAY_BASE       SWITCH_OLED_FB_PA
#define DISPLAY_BYTES      SWITCH_OLED_FB_BYTES
#define DISPLAY_WHITE      UINT32_C(0xffffffff)
#define DISPLAY_GREEN      UINT32_C(0xff70ff70)
#define DISPLAY_RED        UINT32_C(0xff7070ff)
#define DISPLAY_BACKGROUND UINT32_C(0xff000000)

static inline void display_pixel(unsigned x, unsigned y, uint32_t color)
{
    if (x >= 1280 || y >= 720)
        return;
    volatile uint32_t *pixels = (volatile uint32_t *)(uintptr_t)DISPLAY_BASE;
    pixels[switch_oled_pixel_index(x, y)] = color;
}

__attribute__((unused)) static void display_clear(void)
{
    volatile uint32_t *pixels = (volatile uint32_t *)(uintptr_t)DISPLAY_BASE;
    for (uint32_t i = 0; i < DISPLAY_BYTES / 4; ++i)
        pixels[i] = DISPLAY_BACKGROUND;
    __asm__ volatile("dsb sy" ::: "memory");
}

__attribute__((unused)) static void display_text(unsigned x, unsigned y, const char *text, uint32_t color)
{
    for (unsigned n = 0; text[n] && n < 104; ++n) {
        const uint8_t *glyph = switch_font5x7_glyph(text[n]);
        for (unsigned row = 0; row < 7; ++row)
            for (unsigned col = 0; col < 5; ++col)
                for (unsigned dy = 0; dy < 2; ++dy)
                    for (unsigned dx = 0; dx < 2; ++dx)
                        display_pixel(x + n * 12 + col * 2 + dx, y + row * 2 + dy,
                                      glyph[row] & (1u << (4 - col)) ? color : DISPLAY_BACKGROUND);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif
