#include "BionicInternal.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

SWITCH_BIONIC_EXPORT void switch_bionic_unimpl(void)
{
    fputs("SwitchFairPlay: Android library called an unimplemented import\n", stderr);
    abort();
}

SWITCH_BIONIC_EXPORT int switch_bionic___system_property_get(const char *name, char *value)
{
    switch_bionic_log("system_property_get(%s)", name);
    const char *answer = "0";
    if (name) {
        if (!strcmp(name, "ro.serialno"))
            answer = "SWITCH000001";
        else if (!strcmp(name, "ro.product.model"))
            answer = "Pixel 7";
        else if (!strcmp(name, "ro.build.version.release"))
            answer = "14";
    }
    size_t length = strlen(answer);
    memcpy(value, answer, length + 1);
    return (int)length;
}

static char corefp_path[1024];
static char coreadi_path[1024];

SWITCH_BIONIC_EXPORT void switch_bionic_set_corefp_path(const char *path)
{
    if (!path)
        return;
    strncpy(corefp_path, path, sizeof(corefp_path) - 1);
    corefp_path[sizeof(corefp_path) - 1] = '\0';
}

SWITCH_BIONIC_EXPORT const void *switch_bionic_store_address(const char *name)
{
    return dlsym(RTLD_DEFAULT, name);
}

SWITCH_BIONIC_EXPORT void switch_bionic_set_coreadi_path(const char *path)
{
    if (!path)
        return;
    strncpy(coreadi_path, path, sizeof(coreadi_path) - 1);
    coreadi_path[sizeof(coreadi_path) - 1] = '\0';
}

SWITCH_BIONIC_EXPORT void *switch_bionic_dlopen(const char *path, int mode)
{
    (void)mode;
    const char *actual = path;
    char translated[1024];
    if (path && strstr(path, "libCoreADI.so") && coreadi_path[0]) {
        actual = coreadi_path;
    } else if (path && strstr(path, "libCoreFP.so")) {
        if (corefp_path[0]) {
            actual = corefp_path;
        } else {
            strncpy(translated, path, sizeof(translated) - 1);
            translated[sizeof(translated) - 1] = '\0';
            char *suffix = strstr(translated, ".so");
            if (suffix && (size_t)(suffix - translated) + 7 < sizeof(translated)) {
                strcpy(suffix, ".dylib");
                actual = translated;
            }
        }
    }
    void *handle = coreadi_path[0] && path && strstr(path, "libCoreADI.so") ? switch_bionic_adi_dlopen(coreadi_path)
                                                                            : dlopen(actual, RTLD_NOW | RTLD_LOCAL);
    switch_bionic_log("dlopen(%s -> %s) = %p", path, actual, handle);
    return handle;
}

SWITCH_BIONIC_EXPORT void *switch_bionic_dlsym(void *handle, const char *symbol)
{
    if (handle && handle == switch_bionic_adi_dlopen(NULL)) {
        void *answer = switch_bionic_adi_dlsym(symbol);
        switch_bionic_log("ADI dlsym(%s) = %p", symbol, answer);
        return answer;
    }
    return dlsym(handle, symbol);
}

SWITCH_BIONIC_EXPORT int switch_bionic_dlclose(void *handle)
{
    return handle ? dlclose(handle) : 0;
}
