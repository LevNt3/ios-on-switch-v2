//go:build ios

package main

/*
#include <unicorn/unicorn.h>

static const void *unicorn_keep(void) {
    static const void *const syms[] = {
        (const void *)uc_version,
        (const void *)uc_open,
        (const void *)uc_close,
        (const void *)uc_query,
        (const void *)uc_ctl,
        (const void *)uc_strerror,
        (const void *)uc_mem_map,
        (const void *)uc_mem_unmap,
        (const void *)uc_mem_read,
        (const void *)uc_mem_write,
        (const void *)uc_reg_read,
        (const void *)uc_reg_write,
        (const void *)uc_emu_start,
        (const void *)uc_emu_stop,
        (const void *)uc_hook_add,
        (const void *)uc_hook_del,
    };
    return syms;
}
*/
import "C"

var unicornKeep = C.unicorn_keep()
