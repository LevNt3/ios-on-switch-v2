// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_SYSCTL_BATCH_H
#define SWITCH_SYSCTL_BATCH_H

#include <stddef.h>
#include <stdint.h>
#include "SwitchSysctl.h"

#ifdef __cplusplus

inline int switch_sysctl_u32(struct sysctl_oid *, void *arg1, int, struct sysctl_req *req)
{
    const int value = static_cast<int>(__atomic_load_n(static_cast<const uint32_t *>(arg1), __ATOMIC_RELAXED));
    return SYSCTL_OUT(req, &value, sizeof(value));
}

inline int switch_sysctl_i64(struct sysctl_oid *, void *arg1, int, struct sysctl_req *req)
{
    const int64_t value = __atomic_load_n(static_cast<const int64_t *>(arg1), __ATOMIC_RELAXED);
    return SYSCTL_OUT(req, &value, sizeof(value));
}

template <unsigned N>
inline void switch_sysctl_register_batch(struct sysctl_oid (&oids)[N], const char *const (&names)[N], int kind,
                                         int(*handler) SYSCTL_HANDLER_ARGS, const char *format, const char *description,
                                         void *values = nullptr, size_t stride = 0,
                                         struct sysctl_oid_list *parent = &sysctl__kern_children)
{
    if (oids[0].oid_name)
        return;
    for (unsigned i = 0; i < N; ++i) {
        switch_sysctl_oid(&oids[i], parent, names[i], kind, handler, format, description);
        if (values)
            oids[i].oid_arg1 = static_cast<char *>(values) + i * stride;
        oids[i].oid_arg2 = static_cast<int>(i);
        sysctl_register_oid(&oids[i]);
    }
}

template <unsigned N>
inline void switch_sysctl_register_u32_batch(struct sysctl_oid (&oids)[N], const char *const (&names)[N],
                                             uint32_t (&values)[N], const char *description,
                                             struct sysctl_oid_list *parent = &sysctl__kern_children)
{
    switch_sysctl_register_batch(oids, names, static_cast<int>(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED),
                                 switch_sysctl_u32, "I", description, values, sizeof(values[0]), parent);
}

template <unsigned N> inline void switch_sysctl_unregister_batch(struct sysctl_oid (&oids)[N])
{
    if (!oids[0].oid_name)
        return;
    for (unsigned i = 0; i < N; ++i) {
        sysctl_unregister_oid(&oids[i]);
        oids[i].oid_name = nullptr;
    }
}

#endif
#endif
