// SPDX-License-Identifier: GPL-2.0-only
#include <sys/param.h>
#include <sys/proc_internal.h>
#include <sys/vnode_internal.h>
#include <kern/zalloc.h>
#include <pexpert/pexpert.h>
#include <switch/app_code.h>
#include <switch/bootstrap_rules.h>
#include <switch/compat_inject.h>

_Static_assert((SWITCH_P_LCOMPAT &
                (P_LDELAYTERM | P_LHASTASK | P_LTERM | P_LEXIT | P_LPEXIT | P_LTRANSCOMMIT | P_LINTRANSIT |
                 P_LTRANSWAIT | P_LTRACED | P_LSIGEXC | P_LNOATTACH | P_LPPWAIT | P_LPTHREADJITALLOWLIST |
                 P_LPTHREADJITFREEZELATE | P_LTRACE_WAIT | P_LLIMCHANGE | P_LLIMWAIT | P_LWAITED | P_LINSIGNAL |
                 P_LCUSTOM_STACK | P_LRAGE_VNODES | P_LREGISTER | P_LVMRSRCOWNER | P_LTERM_DECRYPTFAIL |
                 P_LTERM_JETSAM | P_JETSAM_MASK | P_LNSPACE_RESOLVER | SWITCH_P_LAPP_CODE | SWITCH_P_LTWEAKS)) == 0,
               "SWITCH_P_LCOMPAT collides with another p_lflag bit");

static bool switch_compat_boot_disabled(const char *arg, int *cache)
{
    int state = __atomic_load_n(cache, __ATOMIC_RELAXED);
    if (state < 0) {
        uint32_t value = 0;
        state = PE_parse_boot_argn(arg, &value, sizeof(value)) && value ? 1 : 0;
        __atomic_store_n(cache, state, __ATOMIC_RELAXED);
    }
    return state != 0;
}

const char *switch_compat_target(vnode_t vp)
{
    static int location_off = -1;
    static int appleid_off = -1;
    if (!vp || switch_app_code_image(vp))
        return NULL;
    const bool no_location = switch_compat_boot_disabled("switch-no-location-fix", &location_off);
    const bool no_appleid = switch_compat_boot_disabled("switch-no-appleid-fix", &appleid_off);
    if (no_location && no_appleid)
        return NULL;
    char *path = zalloc(ZV_NAMEI);
    int length = MAXPATHLEN;
    const char *library =
        !vn_getpath(vp, path, &length) ? switch_compat_library_for_path(path, no_location, no_appleid) : NULL;
    zfree(ZV_NAMEI, path);
    return library;
}

bool switch_compat_process(proc_t p)
{
    return p && (__atomic_load_n(&p->p_lflag, __ATOMIC_RELAXED) & SWITCH_P_LCOMPAT);
}

void switch_compat_exec(proc_t p, bool enabled)
{
    proc_lock(p);
    if (enabled)
        p->p_lflag |= SWITCH_P_LCOMPAT;
    else
        p->p_lflag &= ~SWITCH_P_LCOMPAT;
    proc_unlock(p);
}
