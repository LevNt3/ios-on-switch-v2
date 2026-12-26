#include "zbuild.h"
#include "zlib.h"

#include <stddef.h>
#include <stdint.h>

_Static_assert(sizeof(z_stream) == 0x70, "z_stream size must match 24B119 libz.1.dylib");
_Static_assert(offsetof(z_stream, msg) == 0x30, "z_stream.msg offset");
_Static_assert(offsetof(z_stream, state) == 0x38, "z_stream.state offset");
_Static_assert(offsetof(z_stream, zalloc) == 0x40, "z_stream.zalloc offset");
_Static_assert(offsetof(z_stream, zfree) == 0x48, "z_stream.zfree offset");
_Static_assert(offsetof(z_stream, opaque) == 0x50, "z_stream.opaque offset");

__attribute__((visibility("hidden"))) extern void *dsc_libz_zcalloc(void *opaque, unsigned items, unsigned size);
__attribute__((visibility("hidden"))) extern void dsc_libz_zcfree(void *opaque, void *ptr);
__attribute__((visibility("hidden"))) extern void *dsc_libz_zsetalloc_sentinel(void *opaque, unsigned items,
                                                                               unsigned size);
__attribute__((visibility("hidden"))) extern void dsc_libz_zsetfree_sentinel(void *opaque, void *ptr);

struct apple_z_alloc_info {
    alloc_func alloc;
    free_func free;
    void *opaque;
};

/* Apple's zSetAllocInfo installs sentinel zalloc/zfree and stashes the real allocator struct in opaque. */
static void normalize_apple_alloc(z_streamp strm)
{
    if (!strm)
        return;
    if (strm->zalloc == dsc_libz_zsetalloc_sentinel && strm->zfree == dsc_libz_zsetfree_sentinel) {
        const struct apple_z_alloc_info *info = (const struct apple_z_alloc_info *)strm->opaque;
        if (info && info->alloc) {
            strm->zalloc = info->alloc;
            strm->zfree = info->free ? info->free : dsc_libz_zcfree;
            strm->opaque = info->opaque;
        } else {
            strm->zalloc = NULL;
            strm->zfree = NULL;
            strm->opaque = NULL;
        }
    }
}

void *zcalloc(void *opaque, unsigned items, unsigned size)
{
    return dsc_libz_zcalloc(opaque, items, size);
}

void zcfree(void *opaque, void *ptr)
{
    dsc_libz_zcfree(opaque, ptr);
}

char *switch_z_errmsg(int err)
{
    switch (err) {
    case Z_NEED_DICT:
        return (char *)"need dictionary";
    case Z_STREAM_END:
        return (char *)"stream end";
    case Z_OK:
        return (char *)"";
    case Z_ERRNO:
        return (char *)"file error";
    case Z_STREAM_ERROR:
        return (char *)"stream error";
    case Z_DATA_ERROR:
        return (char *)"data error";
    case Z_MEM_ERROR:
        return (char *)"insufficient memory";
    case Z_BUF_ERROR:
        return (char *)"buffer error";
    case Z_VERSION_ERROR:
        return (char *)"incompatible version";
    default:
        return (char *)"";
    }
}

int switch_inflateInit2_(z_streamp strm, int windowBits, const char *version, int stream_size)
{
    normalize_apple_alloc(strm);
    return inflateInit2_(strm, windowBits, version, stream_size);
}

int switch_inflateInit_(z_streamp strm, const char *version, int stream_size)
{
    normalize_apple_alloc(strm);
    return inflateInit_(strm, version, stream_size);
}

int switch_deflateInit2_(z_streamp strm, int level, int method, int windowBits, int memLevel, int strategy,
                         const char *version, int stream_size)
{
    normalize_apple_alloc(strm);
    return deflateInit2_(strm, level, method, windowBits, memLevel, strategy, version, stream_size);
}

int switch_deflateInit_(z_streamp strm, int level, const char *version, int stream_size)
{
    normalize_apple_alloc(strm);
    return deflateInit_(strm, level, version, stream_size);
}
