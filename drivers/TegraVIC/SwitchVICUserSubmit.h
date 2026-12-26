// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_VIC_USER_SUBMIT_H
#define SWITCH_VIC_USER_SUBMIT_H

#include <IOKit/IOReturn.h>
#include <kern/task.h>
#include "SwitchVICUserABI.h"

IOReturn switch_vic_user_transform(const SwitchVICUserTransformRequest *request, task_t task);
IOReturn switch_vic_user_compose(const SwitchVICUserComposeRequest *request, task_t task);

#endif
