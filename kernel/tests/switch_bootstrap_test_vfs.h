// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared VFS/vnode/uio host test model for switch_bootstrap_test and switch_bootstrap_apps_test.
// Include inside an anonymous namespace after bootstrap_cache.h and bootstrap_rules.h.
#pragma once
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <vector>

#define SWITCH_BOOTSTRAP_ROOT         "/private/var/Switch/bootstrap/TEST/root"
#define SWITCH_BOOTSTRAP_APPLICATIONS SWITCH_BOOTSTRAP_ROOT "/Applications"
#define SWITCH_BOOTSTRAP_HELPER       "/usr/libexec/switch-bootstrap"

constexpr unsigned MAXPATHLEN = 1024;
constexpr int ZV_NAMEI = 0, UIO_SYSSPACE = 0, UIO_READ = 0;
constexpr unsigned CS_VALID = 1, CS_SIGNED = 0x20000000, CS_ENTITLEMENTS_VALIDATED = 0x4000;
constexpr unsigned CS_PLATFORM_BINARY = 0x4000000;
constexpr unsigned VSUID = 04000, VSGID = 02000, IMGPF_INTERPRET = 1;
#ifndef FREAD
constexpr int FREAD = 1, FWRITE = 2;
#endif
#ifndef FEXEC
constexpr int FEXEC = 0x40000000;
#endif
using ino64_t = uint64_t;
using user_addr_t = uintptr_t;

struct cs_blob {
    unsigned csb_reconstituted = 0;
    const char *identity = "native.code";
    unsigned flags = CS_VALID | CS_SIGNED | CS_ENTITLEMENTS_VALIDATED;
    bool platform = true;
    int64_t csb_base_offset = 0;
    const void *csb_cd = this;
};

struct vnode;

struct Mount {
    std::vector<vnode *> nodes;
};

struct vnode {
    Mount *mount;
    uint64_t id, parent;
    const char *path = "";
    bool directory = true, symlink = false, acl = false, supported = true;
    uint32_t uid = 0, gid = 0, mode = 0755;
    uint64_t links = 1;
    int references = 0;
    cs_blob *blob = nullptr;
    const char *target = "";
    const char *unsupported = "";
    int read_error = 0;
};

using vnode_t = vnode *;
constexpr vnode_t NULLVP = nullptr;

struct vnode_attr {
    uint32_t va_uid, va_gid, va_mode;
    uint64_t va_nlink, va_fileid, va_parentid;
    void *va_acl;
    bool supported;
    const char *unsupported;
};

#define VATTR_INIT(value)                (*(value) = {})
#define VATTR_WANTED(...)                ((void)0)
#define VATTR_IS_SUPPORTED(value, field) ((value)->supported && std::strcmp((value)->unsupported, #field))

int vfs_context_kernel()
{
    return 0;
}

int vnode_getattr(vnode_t vp, vnode_attr *va, int)
{
    *va = {vp->uid,       vp->gid,        vp->mode, vp->links, vp->id, vp->parent, vp->acl ? vp : nullptr,
           vp->supported, vp->unsupported};
    return 0;
}

bool vnode_isdir(vnode_t vp)
{
    return vp->directory;
}

bool vnode_isreg(vnode_t vp)
{
    return !vp->directory && !vp->symlink;
}

bool vnode_islnk(vnode_t vp)
{
    return vp->symlink;
}

bool vnode_isnamedstream(vnode_t)
{
    return false;
}

Mount *vnode_mount(vnode_t vp)
{
    return vp->mount;
}

int vnode_get(vnode_t vp)
{
    ++vp->references;
    return 0;
}

void vnode_put(vnode_t vp)
{
    --vp->references;
}

void kauth_acl_free(void *)
{}

int VFS_VGET(Mount *mount, ino64_t id, vnode_t *out, int)
{
    for (vnode_t node : mount->nodes) {
        if (node->id == id) {
            *out = node;
            return vnode_get(node);
        }
    }
    return ENOENT;
}

vnode_t switch_bootstrap_root;
Mount *switch_bootstrap_data;
uint64_t switch_bootstrap_root_id, switch_bootstrap_data_id;

int zalloc_calls;

char *zalloc(int)
{
    ++zalloc_calls;
    return static_cast<char *>(std::malloc(MAXPATHLEN));
}

void zfree(int, void *memory)
{
    std::free(memory);
}

int vn_getpath(vnode_t vp, char *path, int *length)
{
    const size_t size = std::strlen(vp->path) + 1;
    if (size > static_cast<size_t>(*length))
        return ENAMETOOLONG;
    std::memcpy(path, vp->path, size);
    *length = static_cast<int>(size);
    return 0;
}

bool switch_bootstrap_named(vnode_t vp, const char *path)
{
    return vp && !std::strcmp(vp->path, path);
}

struct uio {
    char *buffer = nullptr;
    size_t remaining = 0;
};

using uio_t = uio *;
#define UIO_STACKBUF(name, count) uio name[1]
#ifndef CAST_USER_ADDR_T
#define CAST_USER_ADDR_T(value) reinterpret_cast<uintptr_t>(value)
#endif

uio_t uio_createwithbuffer(int, int, int, int, void *buffer, size_t)
{
    return static_cast<uio_t>(buffer);
}

int uio_addiov(uio_t io, uintptr_t target, size_t size)
{
    io->buffer = reinterpret_cast<char *>(target);
    io->remaining = size;
    return 0;
}

size_t uio_resid(uio_t io)
{
    return io->remaining;
}

int VNOP_READLINK(vnode_t vp, uio_t io, int)
{
    if (!vp->symlink)
        return EINVAL;
    if (vp->read_error)
        return vp->read_error;
    const size_t count = std::min(io->remaining, std::strlen(vp->target));
    std::memcpy(io->buffer, vp->target, count);
    io->remaining -= count;
    return 0;
}
