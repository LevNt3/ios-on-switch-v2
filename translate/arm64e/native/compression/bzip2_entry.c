#include "bzlib.h"

#include <stddef.h>

_Static_assert(offsetof(bz_stream, state) == 0x30, "bz_stream.state offset");
_Static_assert(offsetof(bz_stream, bzalloc) == 0x38, "bz_stream.bzalloc offset");
_Static_assert(offsetof(bz_stream, bzfree) == 0x40, "bz_stream.bzfree offset");
_Static_assert(offsetof(bz_stream, opaque) == 0x48, "bz_stream.opaque offset");

__attribute__((visibility("hidden"))) extern void *dsc_bz2_default_alloc(void *opaque, int items, int size);
__attribute__((visibility("hidden"))) extern void dsc_bz2_default_free(void *opaque, void *addr);

void *switch_bz2_malloc(size_t n)
{
    return dsc_bz2_default_alloc(NULL, (int)n, 1);
}

void switch_bz2_free(void *p)
{
    dsc_bz2_default_free(NULL, p);
}

void bz_internal_error(int errcode)
{
    (void)errcode;
    __builtin_trap();
}
