#ifndef SWITCH_IMAGEIO_PNG_CONFIG_PNGPRIV_H_
#define SWITCH_IMAGEIO_PNG_CONFIG_PNGPRIV_H_

#include <stddef.h>
#include <stdint.h>

#define PNG_READ_SUPPORTED          1
#define PNG_ARM_NEON_OPT            2
#define PNG_ARM_NEON_IMPLEMENTATION 1

typedef uint8_t png_byte;
typedef png_byte *png_bytep;
typedef const png_byte *png_const_bytep;

typedef struct switch_png_row_info_struct {
    uint32_t width;
    size_t rowbytes;
    uint8_t color_type;
    uint8_t bit_depth;
    uint8_t channels;
    uint8_t pixel_depth;
    uint8_t apple_out_of_place;
} png_row_info;

typedef png_row_info *png_row_infop;

_Static_assert(offsetof(png_row_info, rowbytes) == 0x08, "png_row_info.rowbytes");
_Static_assert(offsetof(png_row_info, pixel_depth) == 0x13, "png_row_info.pixel_depth");
_Static_assert(offsetof(png_row_info, apple_out_of_place) == 0x14, "png_row_info.apple_out_of_place");

#define png_aligncast(type, value)      ((type)(void *)(value))
#define png_aligncastconst(type, value) ((type)(const void *)(value))
#define png_debug(level, msg)           ((void)0)
#define PNG_UNUSED(param)               ((void)(param));

void png_read_filter_row_up_neon(png_row_infop row_info, png_bytep row, png_const_bytep prev_row);
void png_read_filter_row_sub3_neon(png_row_infop row_info, png_bytep row, png_const_bytep prev_row);
void png_read_filter_row_sub4_neon(png_row_infop row_info, png_bytep row, png_const_bytep prev_row);
void png_read_filter_row_avg3_neon(png_row_infop row_info, png_bytep row, png_const_bytep prev_row);
void png_read_filter_row_avg4_neon(png_row_infop row_info, png_bytep row, png_const_bytep prev_row);
void png_read_filter_row_paeth3_neon(png_row_infop row_info, png_bytep row, png_const_bytep prev_row);
void png_read_filter_row_paeth4_neon(png_row_infop row_info, png_bytep row, png_const_bytep prev_row);

#endif
