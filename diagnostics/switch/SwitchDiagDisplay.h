/* Switch fixed OLED framebuffer renderer. No display-controller access.
 * Addresses are supplied as mapped VAs.
 */
#ifndef SWITCH_DIAG_DISPLAY_H
#define SWITCH_DIAG_DISPLAY_H
#include "../../kits/SwitchFont/SwitchFont5x7.h"
#define SWITCH_FB_PA      SWITCH_OLED_FB_PA
#define SWITCH_FB_BYTES   SWITCH_OLED_FB_BYTES
#define SWITCH_WHITE      UINT32_C(0xffffffff)
#define SWITCH_GREEN      UINT32_C(0xff70ff70)
#define SWITCH_RED        UINT32_C(0xff7070ff)
#define SWITCH_BACKGROUND UINT32_C(0xff20140c)

static inline int switch_diag_video_matches(uint64_t base, uint64_t display, uint64_t row, uint64_t width,
                                            uint64_t height, uint64_t depth)
{
    return base == SWITCH_FB_PA && display == 1 && row == 2880 && width == 720 && height == 1280 && depth == 32;
}

static inline void switch_diag_pixel(volatile uint32_t *pixels, unsigned x, unsigned y, uint32_t color)
{
    if (x < 1280 && y < 720) {
        /* NOLINTNEXTLINE(clang-analyzer-core.NullDereference): drawing starts once the framebuffer is mapped */
        pixels[switch_oled_pixel_index(x, y)] = color;
    }
}

static inline void switch_diag_clear(volatile uint32_t *pixels)
{
    for (unsigned i = 0; i < SWITCH_FB_BYTES / 4; ++i)
        pixels[i] = SWITCH_BACKGROUND;
}

/* Bounded logical 1280x720 text. Returns nonzero if text did not fit. */
static inline int switch_diag_text(volatile uint32_t *pixels, unsigned x, unsigned y, unsigned bottom, const char *text,
                                   unsigned limit, uint32_t color)
{
    const unsigned left = x;
    if (bottom > 704)
        bottom = 704;
    for (unsigned n = 0; n < limit; ++n) {
        char ch = text[n];
        if (!ch)
            return 0;
        if (ch == '\n') {
            x = left;
            y += 20;
            continue;
        }
        if (ch == '\r')
            continue;
        if (ch == '\t')
            ch = ' ';
        if (x + 12 > 1264) {
            x = left;
            y += 20;
        }
        if (y + 14 > bottom)
            return 1;
        const uint8_t *glyph = switch_font5x7_glyph(ch);
        for (unsigned row = 0; row < 7; ++row) {
            for (unsigned col = 0; col < 6; ++col) {
                for (unsigned dy = 0; dy < 2; ++dy) {
                    for (unsigned dx = 0; dx < 2; ++dx) {
                        switch_diag_pixel(pixels, x + col * 2 + dx, y + row * 2 + dy,
                                          col < 5 && (glyph[row] & (1u << (4 - col))) ? color : SWITCH_BACKGROUND);
                    }
                }
            }
        }
        x += 12;
    }
    return 1;
}
#endif
