// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_SECURITY_SAP_SANDBOX_RULES_H
#define SWITCH_SECURITY_SAP_SANDBOX_RULES_H

#include <stdbool.h>
#include <string.h>

// sapd serves every AMS client (App Store, Music, Podcasts, akd, promotedcontentd, ...) over a
// Mach service. Those clients are sandboxed, so their default profiles deny mach-lookup of a
// custom service name and the connection fails with XPC_ERROR_CONNECTION_INVALID before any
// message reaches sapd. Allow the lookup for exactly our service, nothing else.
#define SWITCH_SAP_SERVICE_NAME "com.brunostjohn.switch.sapd"

static inline bool switch_sap_sandbox_check_allow(const char *operation, const char *path)
{
    if (!operation || !path)
        return false;
    if (strcmp(operation, "mach-lookup"))
        return false;
    return !strcmp(path, SWITCH_SAP_SERVICE_NAME);
}

#endif
