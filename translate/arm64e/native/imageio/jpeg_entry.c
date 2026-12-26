#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>

/* Verified 24B119 ImageIO libjpeg struct offsets:
 *   j_decompress_ptr: output_width @ +0x88, max_v_samp_factor @ +0x1a4,
 *                     sample_range_limit @ +0x1b8
 *   j_compress_ptr:   image_width @ +0x30, max_v_samp_factor @ +0x164
 *   jpeg_component_info: width_in_blocks @ +0x1c, DCT_h_scaled_size @ +0x24,
 *                        dct_table @ +0x58 (int32_t[64], not int16_t[64]) */

typedef uint8_t JSAMPLE;
typedef JSAMPLE *JSAMPROW;
typedef JSAMPROW *JSAMPARRAY;
typedef JSAMPARRAY *JSAMPIMAGE;
typedef int16_t JCOEF;
typedef JCOEF *JCOEFPTR;
typedef uint32_t JDIMENSION;

extern void jsimd_idct_islow_neon(void *dct_table, JCOEFPTR coef_block, JSAMPARRAY output_buf, JDIMENSION output_col);
extern void jsimd_idct_ifast_neon(void *dct_table, JCOEFPTR coef_block, JSAMPARRAY output_buf, JDIMENSION output_col);
extern void jsimd_idct_4x4_neon(void *dct_table, JCOEFPTR coef_block, JSAMPARRAY output_buf, JDIMENSION output_col);
extern void jsimd_idct_2x2_neon(void *dct_table, JCOEFPTR coef_block, JSAMPARRAY output_buf, JDIMENSION output_col);
extern void jsimd_fdct_islow_neon(int16_t *data);
extern void jsimd_fdct_ifast_neon(int16_t *data);
extern void jsimd_ycc_rgb_convert_neon(JDIMENSION out_width, JSAMPIMAGE input_buf, JDIMENSION input_row,
                                       JSAMPARRAY output_buf, int num_rows);
extern void jsimd_rgb_ycc_convert_neon(JDIMENSION img_width, JSAMPARRAY input_buf, JSAMPIMAGE output_buf,
                                       JDIMENSION output_row, int num_rows);
extern void jsimd_rgb_gray_convert_neon(JDIMENSION img_width, JSAMPARRAY input_buf, JSAMPIMAGE output_buf,
                                        JDIMENSION output_row, int num_rows);
extern void jsimd_h2v1_merged_upsample_neon(JDIMENSION output_width, JSAMPIMAGE input_buf, JDIMENSION in_row_group_ctr,
                                            JSAMPARRAY output_buf);
extern void jsimd_h2v2_merged_upsample_neon(JDIMENSION output_width, JSAMPIMAGE input_buf, JDIMENSION in_row_group_ctr,
                                            JSAMPARRAY output_buf);
extern void jsimd_h2v1_downsample_neon(JDIMENSION image_width, int max_v_samp_factor, JDIMENSION v_samp_factor,
                                       JDIMENSION width_in_blocks, JSAMPARRAY input_data, JSAMPARRAY output_data);
extern void jsimd_h2v2_downsample_neon(JDIMENSION image_width, int max_v_samp_factor, JDIMENSION v_samp_factor,
                                       JDIMENSION width_in_blocks, JSAMPARRAY input_data, JSAMPARRAY output_data);

static inline uint32_t load_u32(const void *base, size_t off)
{
    uint32_t v;
    __builtin_memcpy(&v, (const uint8_t *)base + off, sizeof(v));
    return v;
}

static inline int32_t load_s32(const void *base, size_t off)
{
    int32_t v;
    __builtin_memcpy(&v, (const uint8_t *)base + off, sizeof(v));
    return v;
}

static inline void *load_ptr(const void *base, size_t off)
{
    void *p;
    __builtin_memcpy(&p, (const uint8_t *)base + off, sizeof(p));
    return p;
}

static inline void narrow_qtbl_64(const int32_t *src, int16_t *dst)
{
    for (int i = 0; i < 64; i += 8) {
        int32x4_t lo = vld1q_s32(src + i);
        int32x4_t hi = vld1q_s32(src + i + 4);
        vst1q_s16(dst + i, vcombine_s16(vmovn_s32(lo), vmovn_s32(hi)));
    }
}

void switch_jpeg_idct_islow(void *cinfo, void *compptr, JCOEFPTR coef_block, JSAMPARRAY output_buf,
                            JDIMENSION output_col)
{
    (void)cinfo;
    int16_t qtbl16[64] __attribute__((aligned(16)));
    narrow_qtbl_64((const int32_t *)load_ptr(compptr, 0x58), qtbl16);
    jsimd_idct_islow_neon(qtbl16, coef_block, output_buf, output_col);
}

void switch_jpeg_idct_ifast(void *cinfo, void *compptr, JCOEFPTR coef_block, JSAMPARRAY output_buf,
                            JDIMENSION output_col)
{
    (void)cinfo;
    int16_t qtbl16[64] __attribute__((aligned(16)));
    narrow_qtbl_64((const int32_t *)load_ptr(compptr, 0x58), qtbl16);
    jsimd_idct_ifast_neon(qtbl16, coef_block, output_buf, output_col);
}

void switch_jpeg_idct_4x4(void *cinfo, void *compptr, JCOEFPTR coef_block, JSAMPARRAY output_buf, JDIMENSION output_col)
{
    (void)cinfo;
    int16_t qtbl16[64] __attribute__((aligned(16)));
    narrow_qtbl_64((const int32_t *)load_ptr(compptr, 0x58), qtbl16);
    jsimd_idct_4x4_neon(qtbl16, coef_block, output_buf, output_col);
}

void switch_jpeg_idct_2x2(void *cinfo, void *compptr, JCOEFPTR coef_block, JSAMPARRAY output_buf, JDIMENSION output_col)
{
    (void)cinfo;
    int16_t qtbl16[64] __attribute__((aligned(16)));
    narrow_qtbl_64((const int32_t *)load_ptr(compptr, 0x58), qtbl16);
    jsimd_idct_2x2_neon(qtbl16, coef_block, output_buf, output_col);
}

static inline void load_centered_8x8(JSAMPARRAY sample_data, JDIMENSION start_col, int16_t *dst)
{
    int16x8_t center = vdupq_n_s16(128);
    for (int r = 0; r < 8; r++) {
        uint8x8_t row = vld1_u8(sample_data[r] + start_col);
        int16x8_t s = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(row)), center);
        vst1q_s16(dst + r * 8, s);
    }
}

static inline void widen_block_64(const int16_t *src, int32_t *dst)
{
    for (int i = 0; i < 64; i += 8) {
        int16x8_t v = vld1q_s16(src + i);
        vst1q_s32(dst + i, vmovl_s16(vget_low_s16(v)));
        vst1q_s32(dst + i + 4, vmovl_s16(vget_high_s16(v)));
    }
}

/* ImageIO uses IJG libjpeg 8/9 3-arg FDCT (int32_t *data, sample_data, start_col). */
void switch_jpeg_fdct_islow(int32_t *data, JSAMPARRAY sample_data, JDIMENSION start_col)
{
    int16_t tmp[64] __attribute__((aligned(16)));
    load_centered_8x8(sample_data, start_col, tmp);
    jsimd_fdct_islow_neon(tmp);
    widen_block_64(tmp, data);
}

void switch_jpeg_fdct_ifast(int32_t *data, JSAMPARRAY sample_data, JDIMENSION start_col)
{
    int16_t tmp[64] __attribute__((aligned(16)));
    load_centered_8x8(sample_data, start_col, tmp);
    jsimd_fdct_ifast_neon(tmp);
    widen_block_64(tmp, data);
}

void switch_jpeg_ycc_rgb_convert(void *cinfo, JSAMPIMAGE input_buf, JDIMENSION input_row, JSAMPARRAY output_buf,
                                 int num_rows)
{
    if (num_rows < 1)
        return;
    JDIMENSION width = load_u32(cinfo, 0x88);
    if (width == 0)
        return;
    jsimd_ycc_rgb_convert_neon(width, input_buf, input_row, output_buf, num_rows);
}

void switch_jpeg_gray_rgb_convert(void *cinfo, JSAMPIMAGE input_buf, JDIMENSION input_row, JSAMPARRAY output_buf,
                                  int num_rows)
{
    JDIMENSION width = load_u32(cinfo, 0x88);
    while (--num_rows >= 0) {
        const uint8_t *inptr = input_buf[0][input_row++];
        uint8_t *outptr = *output_buf++;
        JDIMENSION col = 0;
        for (; col + 16 <= width; col += 16, outptr += 48) {
            uint8x16_t g = vld1q_u8(inptr + col);
            uint8x16x3_t rgb = {{g, g, g}};
            vst3q_u8(outptr, rgb);
        }
        for (; col < width; col++, outptr += 3) {
            uint8_t g = inptr[col];
            outptr[0] = g;
            outptr[1] = g;
            outptr[2] = g;
        }
    }
}

void switch_jpeg_dec_rgb_gray_convert(void *cinfo, JSAMPIMAGE input_buf, JDIMENSION input_row, JSAMPARRAY output_buf,
                                      int num_rows)
{
    JDIMENSION width = load_u32(cinfo, 0x88);
    uint16x4_t c_r = vdup_n_u16(19595);
    uint16x4_t c_g = vdup_n_u16(38470);
    uint16x4_t c_b = vdup_n_u16(7471);
    uint32x4_t half = vdupq_n_u32(32768);
    while (--num_rows >= 0) {
        const uint8_t *rptr = input_buf[0][input_row];
        const uint8_t *gptr = input_buf[1][input_row];
        const uint8_t *bptr = input_buf[2][input_row];
        input_row++;
        uint8_t *outptr = *output_buf++;
        JDIMENSION col = 0;
        for (; col + 8 <= width; col += 8) {
            uint16x8_t r = vmovl_u8(vld1_u8(rptr + col));
            uint16x8_t g = vmovl_u8(vld1_u8(gptr + col));
            uint16x8_t b = vmovl_u8(vld1_u8(bptr + col));
            uint32x4_t lo =
                vmlal_u16(vmlal_u16(vmlal_u16(half, vget_low_u16(r), c_r), vget_low_u16(g), c_g), vget_low_u16(b), c_b);
            uint32x4_t hi = vmlal_u16(vmlal_u16(vmlal_u16(half, vget_high_u16(r), c_r), vget_high_u16(g), c_g),
                                      vget_high_u16(b), c_b);
            uint16x8_t y16 = vcombine_u16(vshrn_n_u32(lo, 16), vshrn_n_u32(hi, 16));
            vst1_u8(outptr + col, vmovn_u16(y16));
        }
        for (; col < width; col++) {
            uint32_t y =
                (uint32_t)rptr[col] * 19595u + (uint32_t)gptr[col] * 38470u + (uint32_t)bptr[col] * 7471u + 32768u;
            outptr[col] = (uint8_t)(y >> 16);
        }
    }
}

void switch_jpeg_ycck_cmyk_convert(void *cinfo, JSAMPIMAGE input_buf, JDIMENSION input_row, JSAMPARRAY output_buf,
                                   int num_rows)
{
    JDIMENSION width = load_u32(cinfo, 0x88);
    int32x4_t c_cr_r = vdupq_n_s32(91881);
    int32x4_t c_cb_b = vdupq_n_s32(116130);
    int32x4_t c_cr_g = vdupq_n_s32(-46802);
    int32x4_t c_cb_g = vdupq_n_s32(-22553);
    int32x4_t c_half = vdupq_n_s32(32768);
    int16x8_t c_128 = vdupq_n_s16(128);
    int16x8_t c_255 = vdupq_n_s16(255);
    while (--num_rows >= 0) {
        const uint8_t *yptr = input_buf[0][input_row];
        const uint8_t *cbptr = input_buf[1][input_row];
        const uint8_t *crptr = input_buf[2][input_row];
        const uint8_t *kptr = input_buf[3][input_row];
        input_row++;
        uint8_t *outptr = *output_buf++;
        JDIMENSION col = 0;
        for (; col + 8 <= width; col += 8, outptr += 32) {
            int16x8_t y = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(yptr + col)));
            int16x8_t cb = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(cbptr + col))), c_128);
            int16x8_t cr = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(crptr + col))), c_128);
            uint8x8_t k = vld1_u8(kptr + col);

            int32x4_t cb_lo = vmovl_s16(vget_low_s16(cb));
            int32x4_t cb_hi = vmovl_s16(vget_high_s16(cb));
            int32x4_t cr_lo = vmovl_s16(vget_low_s16(cr));
            int32x4_t cr_hi = vmovl_s16(vget_high_s16(cr));

            int16x8_t dr = vcombine_s16(vshrn_n_s32(vmlaq_s32(c_half, cr_lo, c_cr_r), 16),
                                        vshrn_n_s32(vmlaq_s32(c_half, cr_hi, c_cr_r), 16));
            int16x8_t db = vcombine_s16(vshrn_n_s32(vmlaq_s32(c_half, cb_lo, c_cb_b), 16),
                                        vshrn_n_s32(vmlaq_s32(c_half, cb_hi, c_cb_b), 16));
            int16x8_t dg = vcombine_s16(vshrn_n_s32(vmlaq_s32(vmlaq_s32(c_half, cr_lo, c_cr_g), cb_lo, c_cb_g), 16),
                                        vshrn_n_s32(vmlaq_s32(vmlaq_s32(c_half, cr_hi, c_cr_g), cb_hi, c_cb_g), 16));

            int16x8_t inv_y = vsubq_s16(c_255, y);
            uint8x8x4_t cmyk;
            cmyk.val[0] = vqmovun_s16(vsubq_s16(inv_y, dr));
            cmyk.val[1] = vqmovun_s16(vsubq_s16(inv_y, dg));
            cmyk.val[2] = vqmovun_s16(vsubq_s16(inv_y, db));
            cmyk.val[3] = k;
            vst4_u8(outptr, cmyk);
        }
        for (; col < width; col++, outptr += 4) {
            int y = 255 - (int)yptr[col];
            int cb = (int)cbptr[col] - 128;
            int cr = (int)crptr[col] - 128;
            int c = y - ((cr * 91881 + 32768) >> 16);
            int m = y - ((cr * -46802 + cb * -22553 + 32768) >> 16);
            int yel = y - ((cb * 116130 + 32768) >> 16);
            outptr[0] = (uint8_t)(c < 0 ? 0 : (c > 255 ? 255 : c));
            outptr[1] = (uint8_t)(m < 0 ? 0 : (m > 255 ? 255 : m));
            outptr[2] = (uint8_t)(yel < 0 ? 0 : (yel > 255 ? 255 : yel));
            outptr[3] = kptr[col];
        }
    }
}

void switch_jpeg_rgb_ycc_convert(void *cinfo, JSAMPARRAY input_buf, JSAMPIMAGE output_buf, JDIMENSION output_row,
                                 int num_rows)
{
    if (num_rows < 1)
        return;
    JDIMENSION width = load_u32(cinfo, 0x30);
    if (width == 0)
        return;
    jsimd_rgb_ycc_convert_neon(width, input_buf, output_buf, output_row, num_rows);
}

void switch_jpeg_enc_rgb_gray_convert(void *cinfo, JSAMPARRAY input_buf, JSAMPIMAGE output_buf, JDIMENSION output_row,
                                      int num_rows)
{
    if (num_rows < 1)
        return;
    JDIMENSION width = load_u32(cinfo, 0x30);
    if (width == 0)
        return;
    jsimd_rgb_gray_convert_neon(width, input_buf, output_buf, output_row, num_rows);
}

static inline void dup_row_2x(const uint8_t *src, uint8_t *dst, JDIMENSION out_width)
{
    JDIMENSION x = 0;
    for (; x + 32 <= out_width; x += 32, src += 16) {
        uint8x16_t v = vld1q_u8(src);
        vst1q_u8(dst + x, vzip1q_u8(v, v));
        vst1q_u8(dst + x + 16, vzip2q_u8(v, v));
    }
    for (; x < out_width; x += 2) {
        uint8_t b = *src++;
        dst[x] = b;
        dst[x + 1] = b;
    }
}

void switch_jpeg_h2v1_upsample(void *cinfo, void *compptr, JSAMPARRAY input_data, JSAMPARRAY *output_data_ptr)
{
    (void)compptr;
    int max_v = load_s32(cinfo, 0x1a4);
    JDIMENSION width = load_u32(cinfo, 0x88);
    JSAMPARRAY output_data = *output_data_ptr;
    for (int row = 0; row < max_v; row++) {
        if (width != 0)
            dup_row_2x(input_data[row], output_data[row], width);
    }
}

void switch_jpeg_h2v2_upsample(void *cinfo, void *compptr, JSAMPARRAY input_data, JSAMPARRAY *output_data_ptr)
{
    (void)compptr;
    int max_v = load_s32(cinfo, 0x1a4);
    JDIMENSION width = load_u32(cinfo, 0x88);
    JSAMPARRAY output_data = *output_data_ptr;
    int inrow = 0;
    for (int outrow = 0; outrow < max_v; outrow += 2, inrow++) {
        if (width != 0) {
            uint8_t *row0 = output_data[outrow];
            uint8_t *row1 = output_data[outrow + 1];
            dup_row_2x(input_data[inrow], row0, width);
            JDIMENSION x = 0;
            for (; x + 16 <= width; x += 16)
                vst1q_u8(row1 + x, vld1q_u8(row0 + x));
            for (; x < width; x++)
                row1[x] = row0[x];
        }
    }
}

void switch_jpeg_h2v1_merged_upsample(void *cinfo, JSAMPIMAGE input_buf, JDIMENSION in_row_group_ctr,
                                      JSAMPARRAY output_buf)
{
    JDIMENSION width = load_u32(cinfo, 0x88);
    if (width == 0)
        return;
    jsimd_h2v1_merged_upsample_neon(width, input_buf, in_row_group_ctr, output_buf);
}

void switch_jpeg_h2v2_merged_upsample(void *cinfo, JSAMPIMAGE input_buf, JDIMENSION in_row_group_ctr,
                                      JSAMPARRAY output_buf)
{
    JDIMENSION width = load_u32(cinfo, 0x88);
    if (width == 0)
        return;
    jsimd_h2v2_merged_upsample_neon(width, input_buf, in_row_group_ctr, output_buf);
}

static inline void expand_right_edge_rows(JSAMPARRAY image_data, int num_rows, JDIMENSION input_cols,
                                          JDIMENSION output_cols)
{
    int32_t numcols = (int32_t)(output_cols - input_cols);
    if (numcols <= 0)
        return;
    for (int row = 0; row < num_rows; row++) {
        uint8_t *ptr = image_data[row] + input_cols;
        uint8_t pixval = ptr[-1];
        for (int32_t c = 0; c < numcols; c++)
            ptr[c] = pixval;
    }
}

void switch_jpeg_h2v1_downsample(void *cinfo, void *compptr, JSAMPARRAY input_data, JSAMPARRAY output_data)
{
    JDIMENSION width_in_blocks = load_u32(compptr, 0x1c);
    JDIMENSION dct_h = load_u32(compptr, 0x24);
    JDIMENSION output_cols = width_in_blocks * dct_h;
    int max_v = load_s32(cinfo, 0x164);
    JDIMENSION image_width = load_u32(cinfo, 0x30);
    if (max_v < 1)
        return;
    if (dct_h == 8 && output_cols * 2 >= image_width && (output_cols * 2 - image_width) < 16) {
        jsimd_h2v1_downsample_neon(image_width, max_v, (JDIMENSION)max_v, width_in_blocks, input_data, output_data);
        return;
    }
    expand_right_edge_rows(input_data, max_v, image_width, output_cols * 2);
    for (int row = 0; row < max_v; row++) {
        const uint8_t *inptr = input_data[row];
        uint8_t *outptr = output_data[row];
        int bias = 0;
        for (JDIMENSION col = 0; col < output_cols; col++, inptr += 2) {
            outptr[col] = (uint8_t)(((int)inptr[0] + (int)inptr[1] + bias) >> 1);
            bias ^= 1;
        }
    }
}

void switch_jpeg_h2v2_downsample(void *cinfo, void *compptr, JSAMPARRAY input_data, JSAMPARRAY output_data)
{
    JDIMENSION width_in_blocks = load_u32(compptr, 0x1c);
    JDIMENSION dct_h = load_u32(compptr, 0x24);
    JDIMENSION output_cols = width_in_blocks * dct_h;
    int max_v = load_s32(cinfo, 0x164);
    JDIMENSION image_width = load_u32(cinfo, 0x30);
    if (max_v < 1)
        return;
    if (dct_h == 8 && (max_v & 1) == 0 && output_cols * 2 >= image_width && (output_cols * 2 - image_width) < 16) {
        jsimd_h2v2_downsample_neon(image_width, max_v, (JDIMENSION)(max_v >> 1), width_in_blocks, input_data,
                                   output_data);
        return;
    }
    expand_right_edge_rows(input_data, max_v, image_width, output_cols * 2);
    int inrow = 0;
    for (int outrow = 0; inrow < max_v; outrow++, inrow += 2) {
        const uint8_t *in0 = input_data[inrow];
        const uint8_t *in1 = input_data[inrow + 1];
        uint8_t *outptr = output_data[outrow];
        int bias = 1;
        for (JDIMENSION col = 0; col < output_cols; col++, in0 += 2, in1 += 2) {
            outptr[col] = (uint8_t)(((int)in0[0] + (int)in0[1] + (int)in1[0] + (int)in1[1] + bias) >> 2);
            bias ^= 3;
        }
    }
}
