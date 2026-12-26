// SPDX-License-Identifier: GPL-2.0-only
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/malloc.h>
#include <sys/mount_internal.h>
#include <sys/namei.h>
#include <sys/vnode_internal.h>
#include <sys/systm.h>
#include <kern/locks.h>
#include <switch/bootstrap.h>
#include <switch/compat_inject.h>
#include "gpu_addon_rules.h"
#include "sap_sandbox_rules.h"

#if defined(SWITCH_IPSW_KIND_21H461)
#include <switch/bootstrap_policy_21H461.h>
#define SWITCH_SANDBOX_CHECK_CALL  2
#define SWITCH_SANDBOX_FILTER_PATH 1u
#elif defined(SWITCH_IPSW_KIND_24B119)
#include <switch/bootstrap_policy_24B119.h>
#define SWITCH_SANDBOX_CHECK_CALL  2
#define SWITCH_SANDBOX_FILTER_PATH 1u
#else
#error "Bootstrap dyld policy requires the selected IPSW's ABI"
#endif

#define SWITCH_GPU_ADDON_KNOWN        0x80u
#define SWITCH_GPU_ADDON_KIND_MASK    0x03u
#define SWITCH_GPU_ADDON_CACHE_SIZE   512u
#define SWITCH_GPU_ADDON_CACHE_SHARDS 16u

struct switch_gpu_addon_slot {
    uint32_t seq;
    uint32_t vid;
    uint32_t tree_gen;
    vnode_t vp;
    uint8_t state;
};

struct switch_gpu_addon_shard {
    lck_spin_t lock;
    uint32_t gen;
};

extern mount_t bindfs_boot_union_host(mount_t mp);

static LCK_GRP_DECLARE(switch_gpu_addon_lck_grp, "switch-gpu-addon");
static struct switch_gpu_addon_slot switch_gpu_addon_cache[SWITCH_GPU_ADDON_CACHE_SIZE];
static struct switch_gpu_addon_shard switch_gpu_addon_shards[SWITCH_GPU_ADDON_CACHE_SHARDS];
static uint32_t switch_gpu_addon_tree_gen;
static bool switch_gpu_addon_cache_ready;
static mount_t switch_gpu_addons_bind_mp;
static vnode_t switch_gpu_addons_data_vp;

static inline uint32_t switch_gpu_addon_slot_index(vnode_t vp)
{
    const uintptr_t bits = (uintptr_t)vp;
    return (uint32_t)(((bits >> 8) ^ (bits >> 17)) & (SWITCH_GPU_ADDON_CACHE_SIZE - 1u));
}

static bool switch_gpu_addon_bind_mount(mount_t mp)
{
    if (!mp || !(vfs_flags(mp) & MNT_RDONLY) || !bindfs_boot_union_host(mp))
        return false;
    const struct vfsstatfs *sp = vfs_statfs(mp);
    return sp && !strcmp(sp->f_mntonname, "/System/Library/Extensions") &&
           !strcmp(sp->f_mntfromname, "/private/var/ngpu/addons");
}

void switch_gpu_addon_capture(void)
{
    if (!__atomic_load_n(&switch_gpu_addon_cache_ready, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < SWITCH_GPU_ADDON_CACHE_SHARDS; ++i) {
            lck_spin_init(&switch_gpu_addon_shards[i].lock, &switch_gpu_addon_lck_grp, LCK_ATTR_NULL);
        }
        __atomic_store_n(&switch_gpu_addon_cache_ready, true, __ATOMIC_RELEASE);
    }
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    if (!__atomic_load_n(&switch_gpu_addons_bind_mp, __ATOMIC_ACQUIRE) &&
        !vnode_lookup("/System/Library/Extensions", VNODE_LOOKUP_NOFOLLOW, &vp, ctx)) {
        mount_t mp = vnode_mount(vp);
        if (switch_gpu_addon_bind_mount(mp))
            __atomic_store_n(&switch_gpu_addons_bind_mp, mp, __ATOMIC_RELEASE);
        vnode_put(vp);
    }
    vp = NULLVP;
    mount_t data = switch_bootstrap_data_mount();
    if (data && !__atomic_load_n(&switch_gpu_addons_data_vp, __ATOMIC_ACQUIRE) &&
        !vnode_lookup("/private/var/ngpu/addons", VNODE_LOOKUP_NOFOLLOW, &vp, ctx)) {
        if (vnode_mount(vp) == data && vnode_isdir(vp) && !vnode_ref(vp))
            __atomic_store_n(&switch_gpu_addons_data_vp, vp, __ATOMIC_RELEASE);
        vnode_put(vp);
    }
}

static bool switch_gpu_addon_cache_read(vnode_t vp, uint32_t vid, uint32_t tree_gen, uint8_t *kind_out)
{
    const struct switch_gpu_addon_slot *slot = &switch_gpu_addon_cache[switch_gpu_addon_slot_index(vp)];
    const uint32_t seq1 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
    if ((seq1 & 1u) != 0u)
        return false;
    const vnode_t cached_vp = __atomic_load_n(&slot->vp, __ATOMIC_RELAXED);
    const uint32_t cached_vid = __atomic_load_n(&slot->vid, __ATOMIC_RELAXED);
    const uint32_t cached_tree_gen = __atomic_load_n(&slot->tree_gen, __ATOMIC_RELAXED);
    const uint8_t state = __atomic_load_n(&slot->state, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&slot->seq, __ATOMIC_RELAXED) != seq1 || cached_vp != vp || cached_vid != vid ||
        cached_tree_gen != tree_gen || (state & SWITCH_GPU_ADDON_KNOWN) == 0u)
        return false;
    *kind_out = state & SWITCH_GPU_ADDON_KIND_MASK;
    return true;
}

static void switch_gpu_addon_cache_write(vnode_t vp, uint32_t vid, uint32_t gen, uint32_t tree_gen, uint8_t kind)
{
    if (!__atomic_load_n(&switch_gpu_addon_cache_ready, __ATOMIC_ACQUIRE))
        return;
    const uint32_t idx = switch_gpu_addon_slot_index(vp);
    struct switch_gpu_addon_shard *shard = &switch_gpu_addon_shards[idx & (SWITCH_GPU_ADDON_CACHE_SHARDS - 1u)];
    lck_spin_lock(&shard->lock);
    if (shard->gen == gen && __atomic_load_n(&switch_gpu_addon_tree_gen, __ATOMIC_ACQUIRE) == tree_gen &&
        vnode_vid(vp) == vid) {
        struct switch_gpu_addon_slot *slot = &switch_gpu_addon_cache[idx];
        const uint32_t seq = slot->seq;
        __atomic_store_n(&slot->seq, seq + 1u, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&slot->vp, vp, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->vid, vid, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->tree_gen, tree_gen, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->state, (uint8_t)(SWITCH_GPU_ADDON_KNOWN | (kind & SWITCH_GPU_ADDON_KIND_MASK)),
                         __ATOMIC_RELAXED);
        __atomic_store_n(&slot->seq, seq + 2u, __ATOMIC_RELEASE);
    }
    lck_spin_unlock(&shard->lock);
}

void switch_gpu_addon_note_rename(vnode_t fvp, vnode_t tvp)
{
    if (!__atomic_load_n(&switch_gpu_addon_cache_ready, __ATOMIC_ACQUIRE))
        return;
    mount_t data = switch_bootstrap_data_mount();
    if (!data)
        return;
    vnode_t nodes[2] = {fvp, tvp};
    for (size_t i = 0; i < 2; ++i) {
        vnode_t vp = nodes[i];
        if (!vp || vnode_mount(vp) != data)
            continue;
        if (vnode_isdir(vp))
            __atomic_fetch_add(&switch_gpu_addon_tree_gen, 1u, __ATOMIC_ACQ_REL);
        const uint32_t idx = switch_gpu_addon_slot_index(vp);
        struct switch_gpu_addon_shard *shard = &switch_gpu_addon_shards[idx & (SWITCH_GPU_ADDON_CACHE_SHARDS - 1u)];
        lck_spin_lock(&shard->lock);
        ++shard->gen;
        struct switch_gpu_addon_slot *slot = &switch_gpu_addon_cache[idx];
        if (slot->vp == vp) {
            const uint32_t seq = slot->seq;
            __atomic_store_n(&slot->seq, seq + 1u, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_RELEASE);
            __atomic_store_n(&slot->state, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&slot->seq, seq + 2u, __ATOMIC_RELEASE);
        }
        lck_spin_unlock(&shard->lock);
    }
}

static uint8_t switch_gpu_addon_vnode_kind(vnode_t vp)
{
    if (!vp)
        return SWITCH_GPU_ADDON_NONE;
    mount_t mp = vnode_mount(vp);
    if (!mp)
        return SWITCH_GPU_ADDON_NONE;
    mount_t bind_mp = __atomic_load_n(&switch_gpu_addons_bind_mp, __ATOMIC_ACQUIRE);
    bool on_bind = bind_mp ? (mp == bind_mp) : switch_gpu_addon_bind_mount(mp);
    if (on_bind && !bind_mp)
        __atomic_store_n(&switch_gpu_addons_bind_mp, mp, __ATOMIC_RELEASE);
    vnode_t addons_vp = __atomic_load_n(&switch_gpu_addons_data_vp, __ATOMIC_ACQUIRE);
    const bool on_data = !on_bind && addons_vp != NULLVP && mp == switch_bootstrap_data_mount();
    if (!on_bind && !on_data)
        return SWITCH_GPU_ADDON_NONE;

    const uint32_t vid = vnode_vid(vp);
    const uint32_t tree_gen = __atomic_load_n(&switch_gpu_addon_tree_gen, __ATOMIC_ACQUIRE);
    uint8_t kind = SWITCH_GPU_ADDON_NONE;
    if (switch_gpu_addon_cache_read(vp, vid, tree_gen, &kind))
        return kind;

    const uint32_t idx = switch_gpu_addon_slot_index(vp);
    const uint32_t gen =
        __atomic_load_n(&switch_gpu_addon_shards[idx & (SWITCH_GPU_ADDON_CACHE_SHARDS - 1u)].gen, __ATOMIC_ACQUIRE);

    if (on_bind) {
        if (vnode_isvroot(vp)) {
            kind = SWITCH_GPU_ADDON_ROOT;
        } else {
            char *path = zalloc(ZV_NAMEI);
            int length = MAXPATHLEN;
            if (!vn_getpath(vp, path, &length))
                kind = switch_gpu_addon_path_kind(path);
            zfree(ZV_NAMEI, path);
        }
    } else {
        vnode_t cur = vp;
        bool under_addons = false;
        bool reached_root = false;
        for (unsigned depth = 0; depth < 16; ++depth) {
            if (cur == addons_vp) {
                under_addons = true;
                break;
            }
            if (vnode_isvroot(cur)) {
                reached_root = true;
                break;
            }
            vnode_t parent = vnode_getparent(cur);
            if (cur != vp)
                vnode_put(cur);
            if (parent == vp) {
                vnode_put(parent);
                cur = NULLVP;
                break;
            }
            cur = parent;
            if (!cur)
                break;
        }
        if (cur && cur != vp)
            vnode_put(cur);
        if (under_addons || !reached_root) {
            char *path = zalloc(ZV_NAMEI);
            int length = MAXPATHLEN;
            if (!vn_getpath(vp, path, &length))
                kind = switch_gpu_addon_path_kind(path);
            zfree(ZV_NAMEI, path);
        }
    }

    switch_gpu_addon_cache_write(vp, vid, gen, tree_gen, kind);
    return kind;
}

bool switch_gpu_addon_access(vnode_t vp, int mode)
{
    if (!vp || (mode & (FWRITE | O_TRUNC | O_APPEND)))
        return false;
    const uint8_t kind = switch_gpu_addon_vnode_kind(vp);
    if (kind == SWITCH_GPU_ADDON_BUNDLE)
        return true;
    if (kind == SWITCH_GPU_ADDON_DATA)
        return !(mode & FEXEC) || vnode_isdir(vp);
    return false;
}

bool switch_gpu_addon_bundle(vnode_t vp)
{
    return vp && switch_gpu_addon_vnode_kind(vp) == SWITCH_GPU_ADDON_BUNDLE;
}

bool switch_gpu_addon_root(vnode_t vp)
{
    return vp && switch_gpu_addon_vnode_kind(vp) == SWITCH_GPU_ADDON_ROOT;
}

bool switch_gpu_addon_preflight(vnode_t directory, const char *path, size_t length)
{
    if (!path || !length || length >= MAXPATHLEN)
        return false;
    const size_t size = strnlen(path, MAXPATHLEN);
    if (!size || size == MAXPATHLEN)
        return false;
    if (*path == '/') {
        if (path[1] != 'S' && path[1] != 'p' && path[1] != 'v')
            return false;
        return switch_gpu_addon_preflight_absolute(path);
    }
    if (!directory)
        return false;
    const uint8_t dir_kind = switch_gpu_addon_vnode_kind(directory);
    if (dir_kind == SWITCH_GPU_ADDON_BUNDLE || dir_kind == SWITCH_GPU_ADDON_DATA)
        return switch_gpu_addon_safe_relative(path);
    const char *sep = strchr(path, '/');
    const size_t first_len = sep ? (size_t)(sep - path) : size;
    if (dir_kind == SWITCH_GPU_ADDON_ROOT) {
        if (switch_gpu_addon_name_kind(path, first_len) == SWITCH_GPU_ADDON_NONE)
            return false;
        return !sep || !sep[1] || switch_gpu_addon_safe_relative(sep + 1);
    }
    if (!switch_gpu_addon_component_hint(path, first_len))
        return false;
    char *absolute = zalloc(ZV_NAMEI);
    bool allowed = false;
    int capacity = MAXPATHLEN;
    if (!vn_getpath(directory, absolute, &capacity)) {
        const size_t prefix = strlen(absolute);
        if (prefix + size + 2 <= MAXPATHLEN) {
            if (prefix > 1)
                strlcat(absolute, "/", MAXPATHLEN);
            strlcat(absolute, path, MAXPATHLEN);
            allowed = switch_gpu_addon_preflight_absolute(absolute);
        }
    }
    zfree(ZV_NAMEI, absolute);
    return allowed;
}

bool switch_gpu_addon_lookup(vnode_t directory, const char *name, size_t length)
{
    if (!directory || !name || !length || length >= MAXPATHLEN || memchr(name, '/', length) ||
        memchr(name, '\0', length) || (length == 1 && name[0] == '.') || (length == 2 && !memcmp(name, "..", 2)))
        return false;
    const uint8_t dir_kind = switch_gpu_addon_vnode_kind(directory);
    if (dir_kind == SWITCH_GPU_ADDON_BUNDLE || dir_kind == SWITCH_GPU_ADDON_DATA)
        return true;
    if (dir_kind == SWITCH_GPU_ADDON_ROOT)
        return switch_gpu_addon_name_kind(name, length) != SWITCH_GPU_ADDON_NONE;
    if (!switch_gpu_addon_component_hint(name, length))
        return false;
    char *dir_path = zalloc(ZV_NAMEI);
    int capacity = MAXPATHLEN;
    const bool allowed = !vn_getpath(directory, dir_path, &capacity) &&
                         switch_gpu_addon_lookup_component_allowed(dir_path, name, length);
    zfree(ZV_NAMEI, dir_path);
    return allowed;
}

bool switch_gpu_addon_sandbox_check_allow(const char *operation, const char *path)
{
    const uint8_t kind = switch_gpu_addon_path_kind(path);
    if (!switch_gpu_addon_sandbox_op_allowed(operation, kind))
        return false;
    vnode_t vp = NULLVP;
    if (vnode_lookup(path, 0, &vp, vfs_context_kernel()) != 0)
        return false;
    const uint8_t actual = switch_gpu_addon_vnode_kind(vp);
    vnode_put(vp);
    return actual == kind;
}

int switch_bootstrap_dyld_result(struct proc *p, const char *policy, int call, uint64_t argument, int result)
{
    if (result)
        return result;

    if (!strcmp(policy, "Sandbox") && call == SWITCH_SANDBOX_CHECK_CALL) {
        struct {
            user_addr_t out_result;
            int64_t pid;
            user_addr_t operation;
            uint64_t filter_type;
            user_addr_t filter_arg;
            uint64_t flags;
        } request;

        if (!argument || copyin(argument, &request, sizeof(request)))
            return 0;
        if (!request.out_result || !request.operation || !request.filter_arg)
            return 0;
        uint64_t verdict = 0;
        if (copyin(request.out_result, &verdict, sizeof(verdict)) || verdict == 0)
            return 0;
        char operation[40];
        char path[384];
        size_t done = 0;
        if (copyinstr(request.operation, operation, sizeof(operation), &done) ||
            copyinstr(request.filter_arg, path, sizeof(path), &done))
            return 0;
        if (switch_sap_sandbox_check_allow(operation, path)) {
#if defined(DEVELOPMENT) || defined(DEBUG)
            static bool logged_sap_lookup;
            if (!logged_sap_lookup) {
                logged_sap_lookup = true;
                printf("SwitchSAP: allowing %s of %s for pid %lld (filter_type %llu)\n", operation, path, request.pid,
                       (unsigned long long)request.filter_type);
            }
#endif
            const uint64_t allow = 0;
            (void)copyout(&allow, request.out_result, sizeof(allow));
            return 0;
        }
        if (request.filter_type != SWITCH_SANDBOX_FILTER_PATH)
            return 0;
        if (switch_gpu_addon_sandbox_check_allow(operation, path)) {
            const uint64_t allow = 0;
            (void)copyout(&allow, request.out_result, sizeof(allow));
        }
        return 0;
    }

    if ((!switch_bootstrap_process(p) && !switch_compat_process(p)) || strcmp(policy, "AMFI") ||
        call != SWITCH_BOOTSTRAP_AMFI_DYLD_CALL)
        return result;

    struct {
        uint64_t input;
        user_addr_t output;
    } request;

    if (copyin(argument, &request, sizeof(request)))
        return EFAULT;
    uint64_t flags = 0;
    if (copyin(request.output, &flags, sizeof(flags)))
        return EFAULT;
    flags |= SWITCH_BOOTSTRAP_AMFI_DYLD_FLAGS;
    return copyout(&flags, request.output, sizeof(flags)) ? EFAULT : 0;
}
