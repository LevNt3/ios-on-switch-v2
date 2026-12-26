// XNU's struct sysctl_oid and the constants switch_sysctl_oid sets (bsd/sys/sysctl.h, xnu-10063.141.1).
#ifndef SWITCH_TEST_SWITCH_SYSCTL_STUBS_H
#define SWITCH_TEST_SWITCH_SYSCTL_STUBS_H

#include <stdint.h>

#define OID_AUTO           (-1)
#define CTLTYPE_INT        2
#define CTLTYPE_QUAD       4
#define CTLFLAG_RD         0x80000000
#define CTLFLAG_KERN       0x01000000
#define CTLFLAG_LOCKED     0x00800000
#define CTLFLAG_OID2       0x00400000
#define SYSCTL_OID_VERSION 1

struct sysctl_req {
    uint64_t outValue;
    size_t outSize;
};
struct sysctl_oid;
#define SYSCTL_HANDLER_ARGS (struct sysctl_oid * oidp, void *arg1, int arg2, struct sysctl_req *req)

struct sysctl_oid_list {
    struct sysctl_oid *slh_first;
};

extern struct sysctl_oid_list sysctl__kern_children;
extern unsigned gSysctlRegistered;
extern unsigned gSysctlUnregistered;

static inline void sysctl_register_oid(struct sysctl_oid *oid)
{
    (void)oid;
    ++gSysctlRegistered;
}

static inline void sysctl_unregister_oid(struct sysctl_oid *oid)
{
    (void)oid;
    ++gSysctlUnregistered;
}

static inline int switch_test_sysctl_out(struct sysctl_req *req, const void *ptr, size_t len)
{
    req->outValue = 0;
    if (len == sizeof(int))
        req->outValue = (uint64_t)(unsigned int)(*(const int *)ptr);
    else if (len == sizeof(int64_t))
        req->outValue = (uint64_t)(*(const int64_t *)ptr);
    req->outSize = len;
    return 0;
}

#define SYSCTL_OUT(req, ptr, len) switch_test_sysctl_out((req), (ptr), (len))

struct sysctl_oid {
    struct sysctl_oid_list *oid_parent;

    struct {
        struct sysctl_oid *sle_next;
    } oid_link;

    int oid_number;
    int oid_kind;
    void *oid_arg1;
    int oid_arg2;
    const char *oid_name;
    int(*oid_handler) SYSCTL_HANDLER_ARGS;
    const char *oid_fmt;
    const char *oid_descr;
    int oid_version;
    int oid_refcnt;
};

#endif
