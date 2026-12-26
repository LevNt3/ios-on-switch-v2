#include "drivers/SwitchFairPlay/BionicInternal.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : getenv("SWITCH_COREADI_PATH");
    if (!path || !path[0]) {
        fputs("CoreADI library path was not provided\n", stderr);
        return 1;
    }
    uint8_t *image = switch_bionic_adi_dlopen(path);
    if (!image) {
        fputs("CoreADI did not load\n", stderr);
        return 1;
    }
    int (*version)(uint32_t *) = (int (*)(uint32_t *))switch_bionic_adi_symbol("cvu8io98wun");
    int (*worker)(void *, void *) = (int (*)(void *, void *))switch_bionic_adi_symbol("vdfut768ig");
    if (!version || !worker) {
        fputs("CoreADI exports are missing\n", stderr);
        return 1;
    }
    uint32_t information[4] = {};
    if (version(information) || information[0] != 1 || information[1] != 33) {
        fputs("CoreADI version call failed\n", stderr);
        return 1;
    }
    if (worker(NULL, NULL) != -45002) {
        fputs("CoreADI rejected a null request with the wrong error\n", stderr);
        return 1;
    }
    if (*(volatile uint64_t *)(image + 0x1b3000) != (uintptr_t)image + 0x1b3000) {
        fputs("CoreADI relative relocation failed\n", stderr);
        return 1;
    }
    mach_vm_address_t address = (mach_vm_address_t)image + 0x1b3000;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info = {};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    memory_object_name_t object = MEMORY_OBJECT_NULL;
    kern_return_t status = mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &count, &object);
    if (status != KERN_SUCCESS ||
        (info.protection & (VM_PROT_READ | VM_PROT_WRITE)) != (VM_PROT_READ | VM_PROT_WRITE)) {
        fputs("CoreADI data is not writable\n", stderr);
        return 1;
    }
    *(volatile uint32_t *)(image + 0x1b3098) = 0x12345678;
    if (*(volatile uint32_t *)(image + 0x1b3098) != 0x12345678) {
        fputs("CoreADI data write failed\n", stderr);
        return 1;
    }
    return 0;
}
