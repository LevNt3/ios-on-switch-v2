#include "brotli/decode.h"

#include <stddef.h>
#include <stdint.h>

__attribute__((visibility("hidden"))) extern void *dsc_brotli_default_alloc(void *opaque, size_t size);
__attribute__((visibility("hidden"))) extern void dsc_brotli_default_free(void *opaque, void *address);

void *BrotliDefaultAllocFunc(void *opaque, size_t size)
{
    return dsc_brotli_default_alloc(opaque, size);
}

void BrotliDefaultFreeFunc(void *opaque, void *address)
{
    dsc_brotli_default_free(opaque, address);
}

void *switch_brotli_malloc(size_t size)
{
    return dsc_brotli_default_alloc(NULL, size);
}

void switch_brotli_free(void *address)
{
    dsc_brotli_default_free(NULL, address);
}

size_t switch_brotli_decode_buffer(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size)
{
    size_t decoded_size = dst_size;
    BrotliDecoderResult res = BrotliDecoderDecompress(src_size, src, &decoded_size, dst);
    return res == BROTLI_DECODER_RESULT_SUCCESS ? decoded_size : 0;
}
