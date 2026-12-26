#include "lzfse_internal.h"

#include <stddef.h>
#include <stdint.h>

/* 24B119 libcompression allocates 0xb910 bytes for LZFSE decode scratch. */
_Static_assert(sizeof(lzfse_decoder_state) <= 0xb910, "lzfse_decoder_state exceeds Apple scratch size");

extern size_t lzfse_decode_buffer_with_scratch(uint8_t *__restrict dst_buffer, size_t dst_size,
                                               const uint8_t *__restrict src_buffer, size_t src_size,
                                               void *__restrict scratch_buffer);
extern size_t lzfse_encode_buffer_with_scratch(uint8_t *__restrict dst_buffer, size_t dst_size,
                                               const uint8_t *__restrict src_buffer, size_t src_size,
                                               void *__restrict scratch_buffer);

__attribute__((visibility("hidden"))) extern size_t dsc_lzfse_decode_buffer_fallback(uint8_t *dst, size_t dst_size,
                                                                                     const uint8_t *src,
                                                                                     size_t src_size, void *scratch,
                                                                                     int algo);
__attribute__((visibility("hidden"))) extern size_t dsc_lzfse_encode_buffer_fallback(uint8_t *dst, size_t dst_size,
                                                                                     const uint8_t *src,
                                                                                     size_t src_size, void *scratch,
                                                                                     int algo);

size_t switch_lzfse_encode_get_scratch_size(int algo)
{
    if (algo == 0x891)
        return 0x8ea60;
    if (algo == 0x802)
        return 0xfd00;
    return sizeof(lzfse_encoder_state);
}

size_t switch_lzfse_decode_buffer(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size, void *scratch,
                                  int algo)
{
    if (algo != 0x801 || !scratch)
        return dsc_lzfse_decode_buffer_fallback(dst, dst_size, src, src_size, scratch, algo);
    return lzfse_decode_buffer_with_scratch(dst, dst_size, src, src_size, scratch);
}

size_t switch_lzfse_encode_buffer(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size, void *scratch,
                                  int algo)
{
    if (algo != 0x801 || !scratch)
        return dsc_lzfse_encode_buffer_fallback(dst, dst_size, src, src_size, scratch, algo);
    return lzfse_encode_buffer_with_scratch(dst, dst_size, src, src_size, scratch);
}
