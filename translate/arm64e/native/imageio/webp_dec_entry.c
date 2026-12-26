#include "dec_neon_clean.c"

void switch_webp_transform_one(const int16_t *in, uint8_t *dst)
{
    TransformOne_NEON(in, dst);
}

void switch_webp_transform_two(const int16_t *in, uint8_t *dst, int do_two)
{
    TransformTwo_NEON(in, dst, do_two);
}

void switch_webp_transform_ac3(const int16_t *in, uint8_t *dst)
{
    TransformAC3_NEON(in, dst);
}

void switch_webp_transform_dc(const int16_t *in, uint8_t *dst)
{
    TransformDC_NEON(in, dst);
}

void switch_webp_transform_wht(const int16_t *in, int16_t *out)
{
    TransformWHT_NEON(in, out);
}

void switch_webp_vfilter16(uint8_t *p, int stride, int thresh, int ithresh, int hev_thresh)
{
    VFilter16_NEON(p, stride, thresh, ithresh, hev_thresh);
}

void switch_webp_vfilter16i(uint8_t *p, int stride, int thresh, int ithresh, int hev_thresh)
{
    VFilter16i_NEON(p, stride, thresh, ithresh, hev_thresh);
}

void switch_webp_hfilter16(uint8_t *p, int stride, int thresh, int ithresh, int hev_thresh)
{
    HFilter16_NEON(p, stride, thresh, ithresh, hev_thresh);
}

void switch_webp_hfilter16i(uint8_t *p, int stride, int thresh, int ithresh, int hev_thresh)
{
    HFilter16i_NEON(p, stride, thresh, ithresh, hev_thresh);
}

void switch_webp_vfilter8(uint8_t *u, uint8_t *v, int stride, int thresh, int ithresh, int hev_thresh)
{
    VFilter8_NEON(u, v, stride, thresh, ithresh, hev_thresh);
}

void switch_webp_vfilter8i(uint8_t *u, uint8_t *v, int stride, int thresh, int ithresh, int hev_thresh)
{
    VFilter8i_NEON(u, v, stride, thresh, ithresh, hev_thresh);
}

void switch_webp_hfilter8(uint8_t *u, uint8_t *v, int stride, int thresh, int ithresh, int hev_thresh)
{
    HFilter8_NEON(u, v, stride, thresh, ithresh, hev_thresh);
}

void switch_webp_hfilter8i(uint8_t *u, uint8_t *v, int stride, int thresh, int ithresh, int hev_thresh)
{
    HFilter8i_NEON(u, v, stride, thresh, ithresh, hev_thresh);
}

void switch_webp_simple_vfilter16(uint8_t *p, int stride, int thresh)
{
    SimpleVFilter16_NEON(p, stride, thresh);
}

void switch_webp_simple_hfilter16(uint8_t *p, int stride, int thresh)
{
    SimpleHFilter16_NEON(p, stride, thresh);
}

void switch_webp_simple_vfilter16i(uint8_t *p, int stride, int thresh)
{
    SimpleVFilter16i_NEON(p, stride, thresh);
}

void switch_webp_simple_hfilter16i(uint8_t *p, int stride, int thresh)
{
    SimpleHFilter16i_NEON(p, stride, thresh);
}

void switch_webp_dc4(uint8_t *dst)
{
    DC4_NEON(dst);
}

void switch_webp_tm4(uint8_t *dst)
{
    TM4_NEON(dst);
}

void switch_webp_ve4(uint8_t *dst)
{
    VE4_NEON(dst);
}

void switch_webp_rd4(uint8_t *dst)
{
    RD4_NEON(dst);
}

void switch_webp_ld4(uint8_t *dst)
{
    LD4_NEON(dst);
}

void switch_webp_dc16_topleft(uint8_t *dst)
{
    DC16TopLeft_NEON(dst);
}

void switch_webp_tm16(uint8_t *dst)
{
    TM16_NEON(dst);
}

void switch_webp_ve16(uint8_t *dst)
{
    VE16_NEON(dst);
}

void switch_webp_he16(uint8_t *dst)
{
    HE16_NEON(dst);
}

void switch_webp_dc16_notop(uint8_t *dst)
{
    DC16NoTop_NEON(dst);
}

void switch_webp_dc16_noleft(uint8_t *dst)
{
    DC16NoLeft_NEON(dst);
}

void switch_webp_dc16_notopleft(uint8_t *dst)
{
    DC16NoTopLeft_NEON(dst);
}

void switch_webp_dc8uv(uint8_t *dst)
{
    DC8uv_NEON(dst);
}

void switch_webp_tm8uv(uint8_t *dst)
{
    TM8uv_NEON(dst);
}

void switch_webp_ve8uv(uint8_t *dst)
{
    VE8uv_NEON(dst);
}

void switch_webp_he8uv(uint8_t *dst)
{
    HE8uv_NEON(dst);
}

void switch_webp_dc8uv_notop(uint8_t *dst)
{
    DC8uvNoTop_NEON(dst);
}

void switch_webp_dc8uv_noleft(uint8_t *dst)
{
    DC8uvNoLeft_NEON(dst);
}

void switch_webp_dc8uv_notopleft(uint8_t *dst)
{
    DC8uvNoTopLeft_NEON(dst);
}
