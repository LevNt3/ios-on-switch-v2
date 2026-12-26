// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_COMPAT_INJECT_H
#define SWITCH_COMPAT_INJECT_H

#include <sys/cdefs.h>
#include <switch/compat_inject_rules.h>

struct vnode;
struct proc;

__BEGIN_DECLS
const char *switch_compat_target(struct vnode *vp);
bool switch_compat_process(struct proc *p);
void switch_compat_exec(struct proc *p, bool enabled);
__END_DECLS

#endif
