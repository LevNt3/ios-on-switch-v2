#include "common.h"
#include "delta_decoder.h"
#include "delta_encoder.h"
#include "filter_common.h"
#include "filter_decoder.h"
#include "filter_encoder.h"
#include "lzma2_decoder.h"
#include "lzma2_encoder.h"
#include "lzma_decoder.h"
#include "lzma_encoder.h"
#include "simple_decoder.h"
#include "simple_encoder.h"

#include <stddef.h>

_Static_assert(offsetof(lzma_internal, next.code) == 0x18, "lzma_internal.next.code offset");
_Static_assert(offsetof(lzma_internal, supported_actions) == 0x60, "lzma_internal.supported_actions offset");

__attribute__((visibility("hidden"))) extern void *dsc_lzma_alloc(size_t size, const lzma_allocator *allocator);
__attribute__((visibility("hidden"))) extern void *dsc_lzma_alloc_zero(size_t size, const lzma_allocator *allocator);
__attribute__((visibility("hidden"))) extern void dsc_lzma_free(void *ptr, const lzma_allocator *allocator);

void *switch_lzma_malloc(size_t size)
{
    return dsc_lzma_alloc(size, NULL);
}

void *switch_lzma_calloc(size_t nmemb, size_t size)
{
    if (size != 0 && nmemb > SIZE_MAX / size)
        return NULL;
    return dsc_lzma_alloc_zero(nmemb * size, NULL);
}

void switch_lzma_free(void *ptr)
{
    dsc_lzma_free(ptr, NULL);
}

struct switch_filter_dec {
    lzma_init_function init;
    uint64_t (*memusage)(const void *options);
    lzma_ret (*props_decode)(void **options, const lzma_allocator *allocator, const uint8_t *props, size_t props_size);
};

struct switch_filter_enc {
    lzma_init_function init;
    uint64_t (*memusage)(const void *options);
    uint64_t (*block_size)(const void *options);
    lzma_ret (*props_size_get)(uint32_t *size, const void *options);
    uint32_t props_size_fixed;
    lzma_ret (*props_encode)(const void *options, uint8_t *out);
};

static bool find_decoder(lzma_vli id, struct switch_filter_dec *out)
{
    switch (id) {
    case LZMA_FILTER_LZMA1:
    case LZMA_FILTER_LZMA1EXT:
        *out =
            (struct switch_filter_dec){&lzma_lzma_decoder_init, &lzma_lzma_decoder_memusage, &lzma_lzma_props_decode};
        return true;
    case LZMA_FILTER_LZMA2:
        *out = (struct switch_filter_dec){&lzma_lzma2_decoder_init, &lzma_lzma2_decoder_memusage,
                                          &lzma_lzma2_props_decode};
        return true;
    case LZMA_FILTER_X86:
        *out = (struct switch_filter_dec){&lzma_simple_x86_decoder_init, NULL, &lzma_simple_props_decode};
        return true;
    case LZMA_FILTER_POWERPC:
        *out = (struct switch_filter_dec){&lzma_simple_powerpc_decoder_init, NULL, &lzma_simple_props_decode};
        return true;
    case LZMA_FILTER_IA64:
        *out = (struct switch_filter_dec){&lzma_simple_ia64_decoder_init, NULL, &lzma_simple_props_decode};
        return true;
    case LZMA_FILTER_ARM:
        *out = (struct switch_filter_dec){&lzma_simple_arm_decoder_init, NULL, &lzma_simple_props_decode};
        return true;
    case LZMA_FILTER_ARMTHUMB:
        *out = (struct switch_filter_dec){&lzma_simple_armthumb_decoder_init, NULL, &lzma_simple_props_decode};
        return true;
    case LZMA_FILTER_ARM64:
        *out = (struct switch_filter_dec){&lzma_simple_arm64_decoder_init, NULL, &lzma_simple_props_decode};
        return true;
    case LZMA_FILTER_SPARC:
        *out = (struct switch_filter_dec){&lzma_simple_sparc_decoder_init, NULL, &lzma_simple_props_decode};
        return true;
    case LZMA_FILTER_RISCV:
        *out = (struct switch_filter_dec){&lzma_simple_riscv_decoder_init, NULL, &lzma_simple_props_decode};
        return true;
    case LZMA_FILTER_DELTA:
        *out =
            (struct switch_filter_dec){&lzma_delta_decoder_init, &lzma_delta_coder_memusage, &lzma_delta_props_decode};
        return true;
    default:
        return false;
    }
}

static bool find_encoder(lzma_vli id, struct switch_filter_enc *out)
{
    switch (id) {
    case LZMA_FILTER_LZMA1:
    case LZMA_FILTER_LZMA1EXT:
        *out = (struct switch_filter_enc){&lzma_lzma_encoder_init, &lzma_lzma_encoder_memusage, NULL, NULL, 5,
                                          &lzma_lzma_props_encode};
        return true;
    case LZMA_FILTER_LZMA2:
        *out = (struct switch_filter_enc){
            &lzma_lzma2_encoder_init, &lzma_lzma2_encoder_memusage, &lzma_lzma2_block_size, NULL, 1,
            &lzma_lzma2_props_encode};
        return true;
    case LZMA_FILTER_X86:
        *out = (struct switch_filter_enc){&lzma_simple_x86_encoder_init, NULL, NULL,
                                          &lzma_simple_props_size,       0,    &lzma_simple_props_encode};
        return true;
    case LZMA_FILTER_POWERPC:
        *out = (struct switch_filter_enc){&lzma_simple_powerpc_encoder_init, NULL, NULL,
                                          &lzma_simple_props_size,           0,    &lzma_simple_props_encode};
        return true;
    case LZMA_FILTER_IA64:
        *out = (struct switch_filter_enc){&lzma_simple_ia64_encoder_init, NULL, NULL,
                                          &lzma_simple_props_size,        0,    &lzma_simple_props_encode};
        return true;
    case LZMA_FILTER_ARM:
        *out = (struct switch_filter_enc){&lzma_simple_arm_encoder_init, NULL, NULL,
                                          &lzma_simple_props_size,       0,    &lzma_simple_props_encode};
        return true;
    case LZMA_FILTER_ARMTHUMB:
        *out = (struct switch_filter_enc){&lzma_simple_armthumb_encoder_init, NULL, NULL, &lzma_simple_props_size, 0,
                                          &lzma_simple_props_encode};
        return true;
    case LZMA_FILTER_ARM64:
        *out = (struct switch_filter_enc){&lzma_simple_arm64_encoder_init, NULL, NULL,
                                          &lzma_simple_props_size,         0,    &lzma_simple_props_encode};
        return true;
    case LZMA_FILTER_SPARC:
        *out = (struct switch_filter_enc){&lzma_simple_sparc_encoder_init, NULL, NULL,
                                          &lzma_simple_props_size,         0,    &lzma_simple_props_encode};
        return true;
    case LZMA_FILTER_RISCV:
        *out = (struct switch_filter_enc){&lzma_simple_riscv_encoder_init, NULL, NULL,
                                          &lzma_simple_props_size,         0,    &lzma_simple_props_encode};
        return true;
    case LZMA_FILTER_DELTA:
        *out = (struct switch_filter_enc){&lzma_delta_encoder_init, &lzma_delta_coder_memusage, NULL, NULL, 1,
                                          &lzma_delta_props_encode};
        return true;
    default:
        return false;
    }
}

extern LZMA_API(lzma_bool) lzma_filter_decoder_is_supported(lzma_vli id)
{
    struct switch_filter_dec d;
    return find_decoder(id, &d);
}

extern LZMA_API(lzma_bool) lzma_filter_encoder_is_supported(lzma_vli id)
{
    struct switch_filter_enc e;
    return find_encoder(id, &e);
}

extern lzma_ret lzma_raw_decoder_init(lzma_next_coder *next, const lzma_allocator *allocator,
                                      const lzma_filter *options)
{
    size_t count;
    return_if_error(lzma_validate_chain(options, &count));
    lzma_filter_info filters[LZMA_FILTERS_MAX + 1];
    for (size_t i = 0; i < count; ++i) {
        struct switch_filter_dec fd;
        if (!find_decoder(options[i].id, &fd) || fd.init == NULL)
            return LZMA_OPTIONS_ERROR;
        filters[i].id = options[i].id;
        filters[i].init = fd.init;
        filters[i].options = options[i].options;
    }
    filters[count].id = LZMA_VLI_UNKNOWN;
    filters[count].init = NULL;
    lzma_ret ret = lzma_next_filter_init(next, allocator, filters);
    if (ret != LZMA_OK)
        lzma_next_end(next, allocator);
    return ret;
}

extern LZMA_API(lzma_ret) lzma_raw_decoder(lzma_stream *strm, const lzma_filter *options)
{
    lzma_next_strm_init(lzma_raw_decoder_init, strm, options);
    strm->internal->supported_actions[LZMA_RUN] = true;
    strm->internal->supported_actions[LZMA_FINISH] = true;
    return LZMA_OK;
}

extern LZMA_API(uint64_t) lzma_raw_decoder_memusage(const lzma_filter *filters)
{
    size_t tmp;
    if (lzma_validate_chain(filters, &tmp) != LZMA_OK)
        return UINT64_MAX;
    uint64_t total = 0;
    for (size_t i = 0; filters[i].id != LZMA_VLI_UNKNOWN; ++i) {
        struct switch_filter_dec fd;
        if (!find_decoder(filters[i].id, &fd))
            return UINT64_MAX;
        if (fd.memusage == NULL) {
            total += 1024;
        } else {
            uint64_t u = fd.memusage(filters[i].options);
            if (u == UINT64_MAX)
                return UINT64_MAX;
            total += u;
        }
    }
    return total + LZMA_MEMUSAGE_BASE;
}

extern LZMA_API(lzma_ret) lzma_properties_decode(lzma_filter *filter, const lzma_allocator *allocator,
                                                 const uint8_t *props, size_t props_size)
{
    filter->options = NULL;
    struct switch_filter_dec fd;
    if (!find_decoder(filter->id, &fd))
        return LZMA_OPTIONS_ERROR;
    if (fd.props_decode == NULL)
        return props_size == 0 ? LZMA_OK : LZMA_OPTIONS_ERROR;
    return fd.props_decode(&filter->options, allocator, props, props_size);
}

extern lzma_ret lzma_raw_encoder_init(lzma_next_coder *next, const lzma_allocator *allocator,
                                      const lzma_filter *options)
{
    size_t count;
    return_if_error(lzma_validate_chain(options, &count));
    lzma_filter_info filters[LZMA_FILTERS_MAX + 1];
    for (size_t i = 0; i < count; ++i) {
        size_t j = count - i - 1;
        struct switch_filter_enc fe;
        if (!find_encoder(options[i].id, &fe) || fe.init == NULL)
            return LZMA_OPTIONS_ERROR;
        filters[j].id = options[i].id;
        filters[j].init = fe.init;
        filters[j].options = options[i].options;
    }
    filters[count].id = LZMA_VLI_UNKNOWN;
    filters[count].init = NULL;
    lzma_ret ret = lzma_next_filter_init(next, allocator, filters);
    if (ret != LZMA_OK)
        lzma_next_end(next, allocator);
    return ret;
}

extern LZMA_API(lzma_ret) lzma_raw_encoder(lzma_stream *strm, const lzma_filter *options)
{
    lzma_next_strm_init(lzma_raw_encoder_init, strm, options);
    strm->internal->supported_actions[LZMA_RUN] = true;
    strm->internal->supported_actions[LZMA_SYNC_FLUSH] = true;
    strm->internal->supported_actions[LZMA_FINISH] = true;
    return LZMA_OK;
}

extern LZMA_API(uint64_t) lzma_raw_encoder_memusage(const lzma_filter *filters)
{
    size_t tmp;
    if (lzma_validate_chain(filters, &tmp) != LZMA_OK)
        return UINT64_MAX;
    uint64_t total = 0;
    for (size_t i = 0; filters[i].id != LZMA_VLI_UNKNOWN; ++i) {
        struct switch_filter_enc fe;
        if (!find_encoder(filters[i].id, &fe))
            return UINT64_MAX;
        if (fe.memusage == NULL) {
            total += 1024;
        } else {
            uint64_t u = fe.memusage(filters[i].options);
            if (u == UINT64_MAX)
                return UINT64_MAX;
            total += u;
        }
    }
    return total + LZMA_MEMUSAGE_BASE;
}

extern LZMA_API(lzma_ret) lzma_properties_size(uint32_t *size, const lzma_filter *filter)
{
    struct switch_filter_enc fe;
    if (!find_encoder(filter->id, &fe))
        return filter->id <= LZMA_VLI_MAX ? LZMA_OPTIONS_ERROR : LZMA_PROG_ERROR;
    if (fe.props_size_get == NULL) {
        *size = fe.props_size_fixed;
        return LZMA_OK;
    }
    return fe.props_size_get(size, filter->options);
}

extern LZMA_API(lzma_ret) lzma_properties_encode(const lzma_filter *filter, uint8_t *props)
{
    struct switch_filter_enc fe;
    if (!find_encoder(filter->id, &fe))
        return LZMA_PROG_ERROR;
    if (fe.props_encode == NULL)
        return LZMA_OK;
    return fe.props_encode(filter->options, props);
}
