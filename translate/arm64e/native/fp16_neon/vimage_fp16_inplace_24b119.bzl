"""24B119 vImage in-place ARMv8.0 B redirects from *_fp16 kernels to zero-FP16 ARMv8.0 siblings."""

_VIMAGE = "/System/Library/Frameworks/Accelerate.framework/Frameworks/vImage.framework/vImage"

# Each entry: (fp16_va, stock_word0, armv80_sibling_va)
# All 10 pairs are dispatched side-by-side in vImage on the ARMv8.2 FP16 feature bit with identical ABIs.
_REDIRECTS = [
    (0x247672568, 0xD503237F, 0x247671550),  # _sHorizontalShear_Planar16F_fp16 -> _sHorizontalShear_Planar16F
    (0x247673FCC, 0xD503237F, 0x247673558),  # _sHorizontalShear_CbCr16F_fp16 -> _sHorizontalShear_CbCr16F
    (0x247802BB8, 0xD503237F, 0x2477CC328),  # _vSepConvolve16Fext_vec_fp16 -> _vSepConvolve16Fext_vec
    (0x2478032DC, 0xD503237F, 0x2477CCA8C),  # _vSepConvolve16Fbgf_vec_fp16 -> _vSepConvolve16Fbgf_vec
    (0x247803A50, 0xD503237F, 0x2477CD29C),  # _vSepConvolve16Fcip_vec_fp16 -> _vSepConvolve16Fcip_vec
    (0x2478042CC, 0xD503237F, 0x2477AC9C8),  # _vHorizontalShear_Planar16F_vec_fp16 -> _vHorizontalShear_Planar16F_vec
    (0x2478051D8, 0xD503237F, 0x2477AD5B8),  # _vHorizontalShear_CbCr16F_vec_fp16 -> _vHorizontalShear_CbCr16F_vec
    (0x247806FDC, 0xD503237F, 0x2477B0114),  # _vVerticalScale_Planar16F_vec_fp16 -> _vVerticalScale_Planar16F_vec
    (0x247807E48, 0xD503237F, 0x2477B0F84),  # _vVerticalScale_CbCr16F_vec_fp16 -> _vVerticalScale_CbCr16F_vec
    (0x247808C04, 0xD503237F, 0x2477B2C14),  # _vVerticalScale_ARGB16F_vec_fp16 -> _vVerticalScale_ARGB16F_vec
]

def _hex32(v):
    return ("00000000" + ("%x" % (v & 0xFFFFFFFF)))[-8:]

def vimage_fp16_24b119_inplace():
    """Return P-spec rows redirecting vImage ARMv8.2 FP16 kernels to Apple's zero-FP16 ARMv8.0 siblings."""
    rows = []
    for src_va, stock_w, dst_va in _REDIRECTS:
        disp = (dst_va - src_va) // 4
        b_word = 0x14000000 | (disp & 0x03FFFFFF)
        rows.append("%s - %x 0 %s %s" % (_VIMAGE, src_va, _hex32(stock_w), _hex32(b_word)))
    return rows
