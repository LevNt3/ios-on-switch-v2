// SPDX-License-Identifier: GPL-2.0-only
/*
 * iOS 27's System volume stays sealed as Apple shipped it. The image builder puts the plain arm64 translation
 * of each of its Mach-O files on Data, at /private/var/Switch/pretranslated/<System path>, and the tree's index
 * (kits/SwitchPretranslated) lists each file's System and Data file ids and the tree's directory ids. A lookup that
 * ends on a listed System file returns its Data copy, so exec and dyld map code that needs no translation at page-in.
 *
 * The tree is captured once, before launchd: its root vnode is kept and its index is read through it, so renaming or
 * replacing /private/var/Switch later changes nothing. The copy is found by its file id, never by a path, and only if
 * it is a regular file whose parent is one of the tree's directories. The boot package lists the CDHashes of the tree's
 * executables in /chosen/switch-pretranslated-cdhashes (and carries them in its static trust cache). Anything wrong
 * turns the redirect off with one log line: the original files then run translated at load time, as without it.
 *
 * Nothing on the device changes the tree, root included: the MAC check wrappers (security/mac_vfs.c, mac_file.c) ask
 * switch_pretranslated_refuse() before any policy, and it refuses with EPERM (one rate-limited log line) whatever
 * switch_pt_denied() says touches a vnode of the tree, the tree's root and its index among them. Only a vnode on the
 * Data mount costs a file id lookup; the hot paths of every other volume compare one pointer.
 *
 * The staged system apps are System files no lookup reaches: installd verifies Apple's bytes against their detached
 * signatures and copies them into app containers. Their translations are in the tree all the same, and the tree's
 * .originals pairs each original CDHash with its translation's, so an image mapped from such a copy takes its code
 * from the translation instead (switch_pretranslated_translation).
 *
 * A deploy keeps Data, and so the tree, but its boot package may translate a file differently (an edit of it): the boot
 * package names each such file, by System path and CDHash, in /chosen (kits/SwitchPretranslated
 * switch_pretranslated_updates.h), and the deploy writes its bytes under Switch/pretranslated-updates. Before the
 * tables are built, pretranslated_updates.c gives each such file the update's bytes, or takes it out of the redirect;
 * never the tree's copy, which this boot package does not trust. The mapping comes from the boot package, not from
 * Data, and the bytes have to be signed as that CDHash before an update stands, so whoever wrote them (a Mac writes the
 * user that mounted the card, uid 501, iOS's mobile) can serve nothing else. Without the /chosen list nothing there
 * runs.
 */
#if CONFIG_A64X
#include <sys/param.h>
#include <sys/file_internal.h>
#include <sys/mman.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/mount_internal.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/vnode_internal.h>
#include <sys/ubc_internal.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <mach/machine.h>
#include <os/atomic_private.h>
#include <pexpert/device_tree.h>

#include <switch/auth_fs.h>
#include <switch/pretranslated.h>

#include "pretranslated_updates.h"

#define SWITCH_PT_TREE            "Switch/pretranslated"
#define SWITCH_PT_INDEX           ".index"
#define SWITCH_PT_TRUST_PROPERTY  "switch-pretranslated-cdhashes"
#define SWITCH_PT_MAX_SIGNATURE   (40u << 20)
#define SWITCH_PT_CACHE_SIZE      2048u
#define SWITCH_PT_CACHE_SHARDS    16u
#define SWITCH_PT_CACHE_VALID     0x01u
#define SWITCH_PT_CACHE_IN_TREE   0x02u
#define SWITCH_PT_CACHE_AUTHENTIC 0x04u
#define SWITCH_PT_CACHE_COPY_OK   0x08u

bool switch_pretranslated_on = false;

struct switch_pt_cache_slot {
    uint32_t seq;
    uint32_t vid;
    vnode_t vp;
    uint64_t data_id;
    uint64_t system_id;
    uint8_t flags;
};

static LCK_GRP_DECLARE(switch_pt_lck_grp, "switch-pretranslated");

struct switch_pt_cache_lock {
    lck_spin_t lock;
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct switch_pt_cache_lock) == 64, "switch_pt_cache_lock must occupy one cache line");

static struct switch_pt_cache_lock switch_pt_cache_locks[SWITCH_PT_CACHE_SHARDS];
static struct switch_pt_cache_slot switch_pt_cache[SWITCH_PT_CACHE_SIZE];

static inline uint32_t switch_pt_cache_index(vnode_t vp)
{
    const uintptr_t bits = (uintptr_t)vp;
    return (uint32_t)(((bits >> 8) ^ (bits >> 19)) & (SWITCH_PT_CACHE_SIZE - 1u));
}

static bool switch_pt_cache_get(vnode_t vp, bool *in_tree, uint64_t *data_id, uint64_t *system_id, uint8_t *out_flags)
{
    const uint32_t vid = vnode_vid(vp);
    const struct switch_pt_cache_slot *slot = &switch_pt_cache[switch_pt_cache_index(vp)];
    const uint32_t seq1 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
    if ((seq1 & 1u) != 0u) {
        return false;
    }
    const vnode_t cached_vp = __atomic_load_n(&slot->vp, __ATOMIC_RELAXED);
    const uint32_t cached_vid = __atomic_load_n(&slot->vid, __ATOMIC_RELAXED);
    const uint8_t flags = __atomic_load_n(&slot->flags, __ATOMIC_RELAXED);
    const uint64_t cached_data_id = __atomic_load_n(&slot->data_id, __ATOMIC_RELAXED);
    const uint64_t cached_system_id = __atomic_load_n(&slot->system_id, __ATOMIC_RELAXED);
    /* Address dependency orders the closing seq load after every payload load on ARMv8.0 without a dmb. */
    const uintptr_t dep_bits =
        (uintptr_t)cached_vp ^ cached_vid ^ flags ^ (uintptr_t)cached_data_id ^ (uintptr_t)cached_system_id;
    const os_atomic_dependency_t dep = os_atomic_make_dependency(dep_bits);
    const uint32_t seq2 = os_atomic_load_with_dependency_on(&slot->seq, dep);
    if (seq2 != seq1 || cached_vp != vp || cached_vid != vid || (flags & SWITCH_PT_CACHE_VALID) == 0u) {
        return false;
    }
    if (in_tree) {
        *in_tree = (flags & SWITCH_PT_CACHE_IN_TREE) != 0u;
    }
    if (data_id) {
        *data_id = cached_data_id;
    }
    if (system_id) {
        *system_id = cached_system_id;
    }
    if (out_flags) {
        *out_flags = flags;
    }
    return true;
}

static void switch_pt_cache_put(vnode_t vp, bool in_tree, uint64_t data_id, uint64_t system_id, uint8_t extra_flags)
{
    const uint32_t idx = switch_pt_cache_index(vp);
    lck_spin_t *lock = &switch_pt_cache_locks[idx & (SWITCH_PT_CACHE_SHARDS - 1u)].lock;
    struct switch_pt_cache_slot *slot = &switch_pt_cache[idx];
    const uint32_t vid = vnode_vid(vp);
    lck_spin_lock(lock);
    uint8_t flags = SWITCH_PT_CACHE_VALID | (in_tree ? SWITCH_PT_CACHE_IN_TREE : 0u) | extra_flags;
    if (slot->vp == vp && slot->vid == vid && (slot->flags & SWITCH_PT_CACHE_VALID) != 0u) {
        flags |= slot->flags & (SWITCH_PT_CACHE_AUTHENTIC | SWITCH_PT_CACHE_COPY_OK);
    }
    const uint32_t seq = slot->seq;
    __atomic_store_n(&slot->seq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&slot->vp, vp, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->vid, vid, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->data_id, data_id, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->system_id, system_id, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->flags, flags, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->seq, seq + 2u, __ATOMIC_RELEASE);
    lck_spin_unlock(lock);
}

static struct {
    mount_t system;
    mount_t data;
    vnode_t root;
    uint8_t *raw;
    size_t raw_size;
    void *storage;
    size_t storage_size;
    struct switch_pt_tables tables;
    struct switch_cdhash_list trusted;
    uint8_t *originals_raw;
    size_t originals_size;
    struct switch_pt_originals originals;
    uint32_t *original_files;
    struct switch_pt_applied applied;
} switch_pt;

unsigned int hash_string(const char *cp, int len);

static uint32_t switch_pt_name_hash(const char *name, uint32_t length)
{
    return hash_string(name, (int)length);
}

static bool switch_pt_log_allowed(void)
{
    static uint64_t window;
    static uint32_t lines;
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    const uint64_t second = now / NSEC_PER_SEC;
    if (os_atomic_load(&window, relaxed) != second) {
        os_atomic_store(&window, second, relaxed);
        os_atomic_store(&lines, 0, relaxed);
    }
    return os_atomic_inc_orig(&lines, relaxed) < 4;
}

int switch_pt_owned_by_root(vnode_t vp, enum vtype type, vfs_context_t ctx, uint64_t *id, off_t *size)
{
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_gid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_fileid);
    VATTR_WANTED(&va, va_data_size);
    int error = vnode_getattr(vp, &va, ctx);
    if (error) {
        return error;
    }
    if (vnode_vtype(vp) != type || !VATTR_IS_SUPPORTED(&va, va_fileid) || va.va_uid != 0 || va.va_gid != 0 ||
        (va.va_mode & (S_IWGRP | S_IWOTH))) {
        return EPERM;
    }
    *id = va.va_fileid;
    if (size) {
        *size = (off_t)va.va_data_size;
    }
    return 0;
}

/* A root-owned regular file of the tree, read whole into *raw (kalloc_data, *size bytes, the caller's to free). */
static int switch_pt_read_tree_file(vnode_t tree, const char *name, size_t min, size_t max, vfs_context_t ctx,
                                    uint8_t **raw, size_t *size, uint64_t *id)
{
    vnode_t file = NULLVP;
    off_t length = 0;
    int error = vnode_lookupat(name, SWITCH_PT_LOOKUP, &file, ctx, tree);
    if (!error && vnode_mount(file) != switch_pt.data) {
        error = EXDEV;
    }
    if (!error) {
        error = switch_pt_owned_by_root(file, VREG, ctx, id, &length);
    }
    if (!error && (length < (off_t)min || (uint64_t)length > max)) {
        error = EFBIG;
    }
    if (!error) {
        int resid = 0;
        *raw = kalloc_data((vm_size_t)length, Z_WAITOK);
        if (!*raw) {
            error = ENOMEM;
        } else {
            *size = (size_t)length;
            error = vn_rdwr(UIO_READ, file, (caddr_t)*raw, (int)length, 0, UIO_SYSSPACE, IO_NODELOCKED,
                            vfs_context_ucred(ctx), &resid, current_proc());
            if (!error && resid) {
                error = EIO;
            }
        }
    }
    if (file) {
        vnode_put(file);
    }
    return error;
}

static int switch_pt_read_index(vnode_t tree, vfs_context_t ctx, uint64_t *index_id)
{
    return switch_pt_read_tree_file(tree, SWITCH_PT_INDEX, SWITCH_PT_HEADER, SWITCH_PT_MAX_INDEX, ctx, &switch_pt.raw,
                                    &switch_pt.raw_size, index_id);
}

static void switch_pt_release_originals(void)
{
    if (switch_pt.original_files) {
        kfree_data(switch_pt.original_files, (size_t)switch_pt.originals.count * sizeof(uint32_t));
    }
    if (switch_pt.originals_raw) {
        kfree_data(switch_pt.originals_raw, switch_pt.originals_size);
    }
    switch_pt.original_files = NULL;
    switch_pt.originals_raw = NULL;
    switch_pt.originals_size = 0;
    bzero(&switch_pt.originals, sizeof(switch_pt.originals));
}

/* The tree's .originals, protected as its index is; a tree made before there was one has none. */
static int switch_pt_read_originals(vnode_t tree, vfs_context_t ctx)
{
    uint64_t id = 0;
    int error = switch_pt_read_tree_file(tree, SWITCH_PT_ORIGINALS_NAME, SWITCH_PT_ORIGINALS_HEADER,
                                         SWITCH_PT_MAX_ORIGINALS_BYTES, ctx, &switch_pt.originals_raw,
                                         &switch_pt.originals_size, &id);
    if (error == ENOENT) {
        return 0;
    }
    enum switch_pt_error parsed = SWITCH_PT_OK;
    if (!error) {
        parsed = switch_pt_originals_parse(switch_pt.originals_raw, switch_pt.originals_size, &switch_pt.originals);
    }
    if (!error && parsed == SWITCH_PT_OK && switch_pt.originals.count) {
        const size_t scratch_bytes = switch_pt_originals_link_bytes(&switch_pt.tables.index);
        void *scratch = kalloc_data(scratch_bytes, Z_WAITOK);
        switch_pt.original_files = kalloc_data((size_t)switch_pt.originals.count * sizeof(uint32_t), Z_WAITOK | Z_ZERO);
        if (!scratch || !switch_pt.original_files) {
            error = ENOMEM;
        } else {
            parsed = switch_pt_originals_link(&switch_pt.tables.index, &switch_pt.originals, switch_pt.original_files,
                                              scratch, scratch_bytes);
        }
        if (scratch) {
            kfree_data(scratch, scratch_bytes);
        }
    }
    if (!error && parsed == SWITCH_PT_OK && !switch_pt_map_put(&switch_pt.tables.data, id, SWITCH_PT_PROTECTED)) {
        parsed = SWITCH_PT_DUPLICATE_ID;
    }
    if (!error && parsed != SWITCH_PT_OK) {
        error = EINVAL;
    }
    if (error) {
        switch_pt_release_originals();
    }
    return error;
}

static int switch_pt_read_trust(void)
{
    switch_pt.trusted = switch_chosen_cdhashes(SWITCH_PT_TRUST_PROPERTY);
    return switch_pt.trusted.count ? 0 : ENOENT;
}

static const char *switch_pt_build(vnode_t tree, vfs_context_t ctx, int *error)
{
    uint64_t tree_id = 0, index_id = 0;
    struct switch_pt_index index;
    if ((*error = switch_pt_owned_by_root(tree, VDIR, ctx, &tree_id, NULL))) {
        return "tree";
    }
    if ((*error = switch_pt_read_index(tree, ctx, &index_id))) {
        return "index";
    }
    enum switch_pt_error parsed = switch_pt_index_parse(switch_pt.raw, switch_pt.raw_size, &index);
    if (parsed != SWITCH_PT_OK) {
        *error = (int)parsed;
        return "index contents";
    }
    const struct switch_pt_volumes volumes = {switch_pt.system, switch_pt.data, &switch_pt.trusted};
    if ((*error = switch_pt_apply_updates(tree, switch_pt.raw, &index, &volumes, &switch_pt.applied, ctx))) {
        return "/chosen update list";
    }
    /* the index and .originals: protected files no record lists; the copies the updates replaced; their folders */
    const uint32_t extra = 2 + switch_pt.applied.updates + switch_pt.applied.dir_count;
    switch_pt.storage_size = switch_pt_tables_bytes(&index, extra);
    switch_pt.storage = kalloc_data(switch_pt.storage_size, Z_WAITOK | Z_ZERO);
    if (!switch_pt.storage) {
        *error = ENOMEM;
        return "index storage";
    }
    parsed = switch_pt_tables_build(&switch_pt.tables, &index, extra, switch_pt.storage, switch_pt.storage_size,
                                    switch_pt_name_hash);
    if (parsed == SWITCH_PT_OK && !switch_pt_map_put(&switch_pt.tables.data, index_id, SWITCH_PT_PROTECTED)) {
        parsed = SWITCH_PT_DUPLICATE_ID;
    }
    const struct switch_pt_applied *applied = &switch_pt.applied;
    for (uint32_t i = 0; parsed == SWITCH_PT_OK && i < applied->updates; ++i) {
        if (!switch_pt_map_put(&switch_pt.tables.data, applied->replaced[i], SWITCH_PT_PROTECTED)) {
            parsed = SWITCH_PT_DUPLICATE_ID;
        }
    }
    for (uint32_t i = 0; parsed == SWITCH_PT_OK && i < applied->dir_count; ++i) {
        if (!switch_pt_map_get(&switch_pt.tables.data, applied->dirs[i], NULL) &&
            !switch_pt_map_put(&switch_pt.tables.data, applied->dirs[i], SWITCH_PT_DIRECTORY)) {
            parsed = SWITCH_PT_DUPLICATE_ID;
        }
    }
    uint32_t root_kind = 0;
    if (parsed == SWITCH_PT_OK &&
        (!switch_pt_map_get(&switch_pt.tables.data, tree_id, &root_kind) || root_kind != SWITCH_PT_DIRECTORY)) {
        parsed = SWITCH_PT_DIRECTORY_BAD;
    }
    if (parsed != SWITCH_PT_OK) {
        *error = (int)parsed;
        return "index ids";
    }
    return NULL;
}

static void switch_pt_release(void)
{
    switch_pt_release_originals();
    if (switch_pt.storage) {
        kfree_data(switch_pt.storage, switch_pt.storage_size);
    }
    if (switch_pt.raw) {
        kfree_data(switch_pt.raw, switch_pt.raw_size);
    }
    if (switch_pt.root) {
        vnode_rele(switch_pt.root);
    }
    bzero(&switch_pt, sizeof(switch_pt));
}

/* Before launchd, once Data is mounted at /private/var: nothing else runs yet, so its path is still the one mounted. */
void switch_pretranslated_capture(void)
{
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t data_root = NULLVP, tree = NULLVP;
    const char *failed = NULL;
    int error = vnode_lookup("/private/var", 0, &data_root, ctx);
    if (error || !vnode_isvroot(data_root) || (vfs_flags(vnode_mount(data_root)) & MNT_RDONLY) ||
        vnode_mount(data_root) == rootvnode->v_mount) {
        failed = "Data mount";
        error = error ? error : EINVAL;
    }
    if (!failed && (error = switch_pt_read_trust())) {
        failed = "CDHash list";
    }
    if (!failed) {
        switch_pt.system = rootvnode->v_mount;
        switch_pt.data = vnode_mount(data_root);
        error = vnode_lookupat(SWITCH_PT_TREE, SWITCH_PT_LOOKUP, &tree, ctx, data_root);
        if (!error && vnode_mount(tree) != switch_pt.data) {
            error = EXDEV;
        }
        failed = error ? "tree" : switch_pt_build(tree, ctx, &error);
    }
    if (!failed && (error = vnode_ref(tree))) {
        failed = "tree reference";
    }
    if (!failed && (error = switch_pt_read_originals(tree, ctx))) {
        printf("SwitchPretranslated: installed system apps run translated at load time (%s: %d)\n",
               SWITCH_PT_ORIGINALS_NAME, error);
    }
    if (!failed) {
        switch_pt.root = tree;
    }
    if (tree) {
        vnode_put(tree);
    }
    if (data_root) {
        vnode_put(data_root);
    }
    if (failed) {
        printf("SwitchPretranslated: off (%s: %d); the System files run translated at load time\n", failed, error);
        switch_pt_release();
        return;
    }
    for (uint32_t i = 0; i < SWITCH_PT_CACHE_SHARDS; ++i) {
        lck_spin_init(&switch_pt_cache_locks[i].lock, &switch_pt_lck_grp, LCK_ATTR_NULL);
    }
    const fsid_t fsid = vfs_statfs(switch_pt.data)->f_fsid;
    printf("SwitchPretranslated: %u files from /private/var/" SWITCH_PT_TREE " (fsid %x:%x)\n",
           switch_pt.tables.index.count, (uint32_t)fsid.val[0], (uint32_t)fsid.val[1]);
    os_atomic_store(&switch_pretranslated_on, true, release);
}

static int switch_pt_copy(uint64_t data_id, vfs_context_t ctx, vnode_t *copy)
{
    struct vnode_attr va;
    uint32_t parent_kind = 0, listed = 0;
    int error = VFS_VGET(switch_pt.data, (ino64_t)data_id, copy, ctx);
    if (error) {
        return error;
    }
    uint64_t cached_data_id = 0;
    uint8_t flags = 0;
    if (vnode_mount(*copy) == switch_pt.data && vnode_isreg(*copy) && !vnode_isnamedstream(*copy) &&
        switch_pt_cache_get(*copy, NULL, &cached_data_id, NULL, &flags) && (flags & SWITCH_PT_CACHE_COPY_OK) != 0u &&
        cached_data_id == data_id) {
        return 0;
    }
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_fileid);
    VATTR_WANTED(&va, va_parentid);
    error = vnode_getattr(*copy, &va, ctx);
    if (!error && (vnode_mount(*copy) != switch_pt.data || !vnode_isreg(*copy) || vnode_isnamedstream(*copy) ||
                   !VATTR_IS_SUPPORTED(&va, va_parentid) || va.va_fileid != data_id ||
                   !switch_pt_map_get(&switch_pt.tables.data, va.va_fileid, &listed) || listed >= SWITCH_PT_PROTECTED ||
                   !switch_pt_map_get(&switch_pt.tables.data, va.va_parentid, &parent_kind) ||
                   parent_kind != SWITCH_PT_DIRECTORY)) {
        error = EPERM;
    }
    if (error) {
        vnode_put(*copy);
        *copy = NULLVP;
    } else {
        const uint64_t system_id = switch_pt_file_at(&switch_pt.tables.index, listed).system_id;
        switch_pt_cache_put(*copy, true, data_id, system_id, SWITCH_PT_CACHE_COPY_OK);
    }
    return error;
}

/* The end of a lookup (lookup(), with an iocount on ni_vp): a listed System file becomes its Data copy, named as the
 * System file is (its parent and name), so paths built from it are the System path. */
void switch_pretranslated_redirect(struct nameidata *ndp)
{
    struct componentname *cnp = &ndp->ni_cnd;
    vnode_t vp = ndp->ni_vp;
    if (!switch_pretranslated_on || vp == NULLVP || vp->v_type != VREG || vp->v_mount != switch_pt.system ||
        cnp->cn_nameiop != LOOKUP || (cnp->cn_flags & CN_WANTSRSRCFORK) || vnode_isnamedstream(vp) ||
        cnp->cn_namelen <= 0) {
        return;
    }
    const uint32_t length = (uint32_t)cnp->cn_namelen;
    const uint32_t hash = cnp->cn_hash ? cnp->cn_hash : hash_string(cnp->cn_nameptr, cnp->cn_namelen);
    if (!switch_pt_name_listed(&switch_pt.tables, hash, cnp->cn_nameptr, length)) {
        return;
    }
    vfs_context_t ctx = cnp->cn_context ? cnp->cn_context : vfs_context_current();
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_fileid);
    if (vnode_getattr(vp, &va, ctx) || !VATTR_IS_SUPPORTED(&va, va_fileid)) {
        return;
    }
    const int64_t file = switch_pt_system_file(&switch_pt.tables, va.va_fileid, hash, cnp->cn_nameptr, length);
    if (file < 0) {
        return;
    }
    const struct switch_pt_file listed = switch_pt_file_at(&switch_pt.tables.index, (uint32_t)file);
    vnode_t copy = NULLVP;
    int error = switch_pt_copy(listed.data_id, ctx, &copy);
    if (error) {
        if (switch_pt_log_allowed()) {
            printf("SwitchPretranslated: %s stays untranslated: %d\n", listed.path, error);
        }
        return;
    }
    if (copy->v_parent != vp->v_parent || copy->v_name == NULL) {
        vnode_t parent = vnode_getparent(vp);
        if (parent != NULLVP) {
            vnode_update_identity(copy, parent, cnp->cn_nameptr, cnp->cn_namelen, hash,
                                  VNODE_UPDATE_PARENT | (copy->v_name ? 0 : VNODE_UPDATE_NAME));
            vnode_put(parent);
        }
    }
    vnode_put(vp);
    ndp->ni_vp = copy;
}

/* The System file a regular file of the Data mount stands in for: its id (0 for none), and the file's own id. known is
 * the caller's attributes, which may already hold the file id. */
static uint64_t switch_pt_system_id_of(vnode_t vp, const struct vnode_attr *known, uint64_t *data_id)
{
    if (!switch_pretranslated_on || vp == NULLVP || vp->v_mount != switch_pt.data || vp->v_type != VREG) {
        return 0;
    }
    if (known != NULL && VATTR_IS_SUPPORTED(known, va_fileid)) {
        *data_id = known->va_fileid;
        return switch_pt_system_id(&switch_pt.tables, *data_id);
    }
    uint64_t system_id = 0;
    if (switch_pt_cache_get(vp, NULL, data_id, &system_id, NULL)) {
        return system_id;
    }
    struct vnode_attr id;
    VATTR_INIT(&id);
    VATTR_WANTED(&id, va_fileid);
    if (vnode_getattr(vp, &id, vfs_context_kernel()) || !VATTR_IS_SUPPORTED(&id, va_fileid)) {
        return 0;
    }
    uint32_t entry = SWITCH_PT_PROTECTED;
    const bool in_tree = switch_pt_map_get(&switch_pt.tables.data, id.va_fileid, &entry);
    system_id =
        (in_tree && entry < SWITCH_PT_PROTECTED) ? switch_pt_file_at(&switch_pt.tables.index, entry).system_id : 0;
    switch_pt_cache_put(vp, in_tree, id.va_fileid, system_id, 0);
    *data_id = id.va_fileid;
    return system_id;
}

/* stat and getattrlist: the System file's device and id, so dev and ino stay one file's (identity.c says why statfs
 * reports the System volume). Not when the caller asks for the real device; the kernel's own vnode_getattr keeps the
 * Data ids the tables are keyed by. */
void switch_pretranslated_identity(vnode_t vp, struct vnode_attr *va)
{
    if ((va->va_vaflags & VA_REALFSID) || !(VATTR_IS_ACTIVE(va, va_fsid) || VATTR_IS_ACTIVE(va, va_fsid64) ||
                                            VATTR_IS_SUPPORTED(va, va_fileid) || VATTR_IS_SUPPORTED(va, va_linkid))) {
        return;
    }
    uint64_t data_id = 0;
    const uint64_t system_id = switch_pt_system_id_of(vp, va, &data_id);
    if (system_id == 0) {
        return;
    }
    const fsid_t system = vfs_statfs(switch_pt.system)->f_fsid;
    if (VATTR_IS_ACTIVE(va, va_fsid)) {
        VATTR_RETURN(va, va_fsid, (uint32_t)system.val[0]);
    }
    if (VATTR_IS_ACTIVE(va, va_fsid64)) {
        VATTR_RETURN(va, va_fsid64, system);
    }
    if (VATTR_IS_SUPPORTED(va, va_fileid)) {
        va->va_fileid = system_id;
    }
    if (VATTR_IS_SUPPORTED(va, va_linkid) && va->va_linkid == data_id) {
        va->va_linkid = system_id;
    }
}

mount_t switch_pretranslated_system_volume(vnode_t vp)
{
    uint64_t data_id = 0;
    return switch_pt_system_id_of(vp, NULL, &data_id) ? switch_pt.system : NULL;
}

static const char *switch_pt_op_name(enum switch_pt_op op)
{
    static const char *const names[SWITCH_PT_OPS] = {
        [SWITCH_PT_OPEN] = "write open",
        [SWITCH_PT_TRUNCATE] = "truncate",
        [SWITCH_PT_SETATTR] = "attribute change",
        [SWITCH_PT_SETEXTATTR] = "xattr write",
        [SWITCH_PT_DELETEEXTATTR] = "xattr removal",
        [SWITCH_PT_UNLINK] = "unlink",
        [SWITCH_PT_RENAME] = "rename",
        [SWITCH_PT_LINK] = "link",
        [SWITCH_PT_CREATE] = "create",
        [SWITCH_PT_EXCHANGEDATA] = "exchangedata",
        [SWITCH_PT_CLONE] = "clone",
        [SWITCH_PT_COPYFILE] = "copyfile",
        [SWITCH_PT_FSCTL] = "fsctl or ioctl",
        [SWITCH_PT_MMAP] = "shared writable mapping",
        [SWITCH_PT_MOUNT] = "mount",
        [SWITCH_PT_GRAFT] = "graft",
    };
    return op < SWITCH_PT_OPS ? names[op] : "change";
}

/* Membership is decided from the vnode's own identity, not by walking paths. A vnode off the Data mount is never in
 * the tree (one pointer, no I/O): every other volume's hot path stops here, so ordinary files are untouched. For a
 * vnode on the Data mount the file id comes from its in-core node (no device read for a resident vnode); if even that
 * cannot be read the write is refused, since the id can only be missing for a vnode we failed to identify. */
static bool switch_pt_in_tree(vnode_t vp)
{
    if (vp == NULLVP || vp->v_mount != switch_pt.data) {
        return false;
    }
    bool in_tree = false;
    if (switch_pt_cache_get(vp, &in_tree, NULL, NULL, NULL)) {
        return in_tree;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_fileid);
    if (vnode_getattr(vp, &va, vfs_context_kernel()) || !VATTR_IS_SUPPORTED(&va, va_fileid)) {
        return true;
    }
    uint32_t entry = SWITCH_PT_PROTECTED;
    in_tree = switch_pt_map_get(&switch_pt.tables.data, va.va_fileid, &entry);
    const uint64_t system_id =
        (in_tree && entry < SWITCH_PT_PROTECTED) ? switch_pt_file_at(&switch_pt.tables.index, entry).system_id : 0;
    switch_pt_cache_put(vp, in_tree, va.va_fileid, system_id, 0);
    return in_tree;
}

int switch_pretranslated_refuse(enum switch_pt_op op, vnode_t v0, vnode_t v1, vnode_t v2, vnode_t v3, uint32_t intent)
{
    if (!switch_pretranslated_on || !switch_pt_denied(op, SWITCH_PT_ANY_VNODE, intent)) {
        return 0;
    }
    const vnode_t vnodes[4] = {v0, v1, v2, v3};
    uint32_t in_tree = 0;
    for (uint32_t i = 0; i < 4 && !switch_pt_denied(op, in_tree, intent); ++i) {
        if (switch_pt_denied(op, SWITCH_PT_VNODE(i), intent) && switch_pt_in_tree(vnodes[i])) {
            in_tree |= SWITCH_PT_VNODE(i);
        }
    }
    if (!switch_pt_denied(op, in_tree, intent)) {
        return 0;
    }
    if (switch_pt_log_allowed()) {
        proc_t p = current_proc();
        printf("SwitchPretranslated: refused %s in /private/var/" SWITCH_PT_TREE " by %s[%d]\n", switch_pt_op_name(op),
               p ? proc_best_name(p) : "kernel", p ? proc_getpid(p) : 0);
    }
    return EPERM;
}

static bool switch_pt_signed_as(vnode_t vp, const uint8_t *cdhash)
{
    bool found = false;
    vnode_lock_spin(vp);
    for (const struct cs_blob *blob = ubc_get_cs_blobs(vp); blob && !found; blob = blob->csb_next) {
        found = memcmp(blob->csb_cdhash, cdhash, SWITCH_PT_CDHASH) == 0;
    }
    vnode_unlock(vp);
    return found;
}

/*
 * The System files the tree stands in for are on the sealed System volume; their Data copies are authenticated by
 * the boot package's CDHash list instead (auth_fs.c). Decided from the vnode alone, never from the path it was found
 * by.
 */
bool switch_pretranslated_authentic(vnode_t vp)
{
    if (!switch_pretranslated_on || vp == NULLVP || vp->v_mount != switch_pt.data || !vnode_isreg(vp)) {
        return false;
    }
    uint64_t cached_system_id = 0;
    uint8_t flags = 0;
    if (switch_pt_cache_get(vp, NULL, NULL, &cached_system_id, &flags)) {
        if (cached_system_id == 0) {
            return false;
        }
        if ((flags & SWITCH_PT_CACHE_AUTHENTIC) != 0u) {
            return true;
        }
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_fileid);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_gid);
    VATTR_WANTED(&va, va_mode);
    if (vnode_getattr(vp, &va, vfs_context_kernel()) || !VATTR_ALL_SUPPORTED(&va)) {
        return false;
    }
    uint32_t file = SWITCH_PT_PROTECTED;
    const bool in_tree = switch_pt_map_get(&switch_pt.tables.data, va.va_fileid, &file);
    if (!in_tree || file >= SWITCH_PT_PROTECTED) {
        switch_pt_cache_put(vp, in_tree, va.va_fileid, 0, 0);
        return false;
    }
    const struct switch_pt_file entry = switch_pt_file_at(&switch_pt.tables.index, file);
    const struct switch_pt_trust_facts facts = {
        .listed = true,
        .regular = true,
        .uid = va.va_uid,
        .gid = va.va_gid,
        .mode = va.va_mode,
        .cdhash_pinned = switch_cdhash_listed(&switch_pt.trusted, entry.cdhash),
        .cdhash_matches = switch_pt_signed_as(vp, entry.cdhash),
    };
    const bool authentic = switch_pt_trusted(&facts);
    switch_pt_cache_put(vp, true, va.va_fileid, entry.system_id, authentic ? SWITCH_PT_CACHE_AUTHENTIC : 0);
    if (!authentic && switch_pt_log_allowed()) {
        printf("SwitchPretranslated: file %llu is not authenticated (%u:%u %o, CDHash pinned %d matches %d)\n",
               (unsigned long long)va.va_fileid, facts.uid, facts.gid, facts.mode, facts.cdhash_pinned,
               facts.cdhash_matches);
    }
    return authentic;
}

/* The file's embedded signature, as exec and F_ADDFILESIGS load one: AMFI admits it by its trust-cached CDHash. */
static int switch_pt_load_signature(vnode_t vp, off_t slice_offset, off_t signature_offset, uint32_t signature_size)
{
    if (ubc_cs_blob_get(vp, CPU_TYPE_ANY, CPU_SUBTYPE_ANY, slice_offset)) {
        return 0;
    }
    if (signature_size == 0 || signature_size > SWITCH_PT_MAX_SIGNATURE) {
        return EBADMACHO;
    }
    vm_offset_t addr = 0;
    vm_size_t size = signature_size;
    if (ubc_cs_blob_allocate(&addr, &size) != KERN_SUCCESS) {
        return ENOMEM;
    }
    int resid = 0;
    int error = vn_rdwr(UIO_READ, vp, (caddr_t)addr, (int)signature_size, signature_offset, UIO_SYSSPACE, 0,
                        vfs_context_ucred(vfs_context_kernel()), &resid, current_proc());
    if (!error && resid) {
        error = EBADMACHO;
    }
    struct cs_blob *blob = NULL;
    if (!error) {
        error = ubc_cs_blob_add(vp, proc_platform(current_proc()), CPU_TYPE_ANY, CPU_SUBTYPE_ANY, slice_offset, &addr,
                                signature_size, NULL, 0, &blob, CS_BLOB_ADD_ALLOW_MAIN_BINARY);
    }
    if (addr) {
        ubc_cs_blob_deallocate(addr, size);
    }
    return error;
}

vnode_t switch_pretranslated_translation(vnode_t vp, off_t slice_offset, off_t signature_offset,
                                         uint32_t signature_size)
{
    if (!switch_pretranslated_on || !switch_pt.originals.count || vp == NULLVP || vp->v_mount != switch_pt.data) {
        return NULLVP;
    }
    const struct cs_blob *blob = ubc_cs_blob_get(vp, CPU_TYPE_ANY, CPU_SUBTYPE_ANY, slice_offset);
    const int64_t file =
        blob ? switch_pt_original_file(&switch_pt.originals, switch_pt.original_files, blob->csb_cdhash) : -1;
    if (file < 0) {
        return NULLVP;
    }
    const struct switch_pt_file listed = switch_pt_file_at(&switch_pt.tables.index, (uint32_t)file);
    vnode_t copy = NULLVP;
    int error = switch_pt_copy(listed.data_id, vfs_context_kernel(), &copy);
    if (!error) {
        error = switch_pt_load_signature(copy, slice_offset, signature_offset, signature_size);
    }
    if (!error && !switch_pretranslated_authentic(copy)) {
        error = EPERM;
    }
    if (error) {
        if (switch_pt_log_allowed()) {
            printf("SwitchPretranslated: %s stays translated at load time: %d\n", listed.path, error);
        }
        if (copy) {
            vnode_put(copy);
        }
        return NULLVP;
    }
    return copy;
}

int switch_pretranslated_data_vget(uint64_t data_id, vnode_t *vp_out)
{
    if (switch_pt.data == NULL || data_id == 0 || vp_out == NULL) {
        return ENXIO;
    }
    *vp_out = NULLVP;
    int error = VFS_VGET(switch_pt.data, (ino64_t)data_id, vp_out, vfs_context_kernel());
    if (!error && (vnode_mount(*vp_out) != switch_pt.data || !vnode_isreg(*vp_out) || vnode_isnamedstream(*vp_out))) {
        vnode_put(*vp_out);
        *vp_out = NULLVP;
        return EINVAL;
    }
    return error;
}

int switch_pretranslated_mmap_check(struct fileglob *fg, int flags, int prot, int maxprot)
{
    if (FILEGLOB_DTYPE(fg) == DTYPE_VNODE && (flags & MAP_SHARED) &&
        ((prot & PROT_WRITE) || (maxprot & VM_PROT_WRITE))) {
        return switch_pretranslated_check(SWITCH_PT_MMAP, (vnode_t)fg_get_data(fg), NULL, NULL, NULL, SWITCH_PT_WRITES);
    }
    return 0;
}
#endif
