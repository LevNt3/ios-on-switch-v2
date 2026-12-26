// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <mach/mach.h>
#include <mach-o/loader.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

static constexpr uint32_t kSwitchMachHeaderInCacheFlag = 0x80000000u;

static inline uintptr_t switch_strip_fn_ptr(const void *ptr)
{
#if __has_feature(ptrauth_calls)
    return reinterpret_cast<uintptr_t>(ptrauth_strip(const_cast<void *>(ptr), ptrauth_key_function_pointer));
#else
    return reinterpret_cast<uintptr_t>(ptr);
#endif
}

static inline void *switch_sign_got_slot(void **slot, void *replacement, bool authSection)
{
#if __has_feature(ptrauth_calls)
    if (authSection) {
        void *raw = ptrauth_strip(replacement, ptrauth_key_function_pointer);
        return ptrauth_sign_unauthenticated(raw, ptrauth_key_function_pointer, ptrauth_blend_discriminator(slot, 0));
    }
#else
    (void)slot;
    (void)authSection;
#endif
    return replacement;
}

static inline bool switch_query_page_protection(vm_address_t page, vm_prot_t *protOut)
{
    natural_t depth = 0;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        vm_address_t region = page;
        vm_size_t regionSize = 0;
        vm_region_submap_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &region, &regionSize, &depth,
                                 reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS) {
            return false;
        }
        if (region > page || page >= region + regionSize)
            return false;
        if (!info.is_submap) {
            *protOut = info.protection;
            return true;
        }
        ++depth;
    }
    return false;
}

static inline bool switch_write_got_slot(void **slot, void *value)
{
    const vm_address_t page = reinterpret_cast<uintptr_t>(slot) & ~(vm_page_size - 1u);
    vm_prot_t origProt = VM_PROT_READ;
    const bool hasOrig = switch_query_page_protection(page, &origProt);
    if (hasOrig && (origProt & VM_PROT_WRITE) != 0) {
        *slot = value;
        return true;
    }
    kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE);
    if (kr != KERN_SUCCESS) {
        kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    }
    if (kr != KERN_SUCCESS)
        return false;
    *slot = value;
    const vm_prot_t restoreProt =
        hasOrig ? (origProt & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)) : VM_PROT_READ;
    (void)vm_protect(mach_task_self(), page, vm_page_size, FALSE, restoreProt);
    return true;
}

static inline bool switch_is_got_segment(const char *segname)
{
    return !strncmp(segname, "__DATA", 16) || !strncmp(segname, "__DATA_CONST", 16) ||
           !strncmp(segname, "__AUTH", 16) || !strncmp(segname, "__AUTH_CONST", 16);
}

static inline bool switch_is_got_section(const struct section_64 *section)
{
    const uint32_t kind = section->flags & SECTION_TYPE;
    if (kind == S_NON_LAZY_SYMBOL_POINTERS || kind == S_LAZY_SYMBOL_POINTERS)
        return true;
    return !strncmp(section->sectname, "__got", 16) || !strncmp(section->sectname, "__auth_got", 16) ||
           !strncmp(section->sectname, "__auth_ptr", 16) || !strncmp(section->sectname, "__la_symbol_ptr", 16);
}

static inline size_t switch_rebind_section_slots(const struct section_64 *section, intptr_t slide, uintptr_t targetAddr,
                                                 void *replacement, size_t *failedOut)
{
    const uintptr_t base = static_cast<uintptr_t>(section->addr) + static_cast<uintptr_t>(static_cast<int64_t>(slide));
    const size_t count = static_cast<size_t>(section->size / sizeof(void *));
    auto *slots = reinterpret_cast<void **>(base);
    const bool authSection = !strncmp(section->sectname, "__auth_", 7);
    size_t rebound = 0;
    for (size_t i = 0; i < count; ++i) {
        if (switch_strip_fn_ptr(slots[i]) != targetAddr)
            continue;
        void *encoded = switch_sign_got_slot(&slots[i], replacement, authSection);
        if (switch_write_got_slot(&slots[i], encoded)) {
            ++rebound;
        } else if (failedOut) {
            ++(*failedOut);
        }
    }
    return rebound;
}

static inline size_t switch_rebind_segment_got(const struct segment_command_64 *seg, uint32_t cmdsize, intptr_t slide,
                                               uintptr_t targetAddr, void *replacement, size_t *failedOut)
{
    const size_t sectBytes = static_cast<size_t>(seg->nsects) * sizeof(struct section_64);
    if (!switch_is_got_segment(seg->segname) || sizeof(struct segment_command_64) + sectBytes > cmdsize)
        return 0;
    const auto *sections = reinterpret_cast<const struct section_64 *>(seg + 1);
    size_t rebound = 0;
    for (uint32_t s = 0; s < seg->nsects; ++s) {
        if (switch_is_got_section(&sections[s]))
            rebound += switch_rebind_section_slots(&sections[s], slide, targetAddr, replacement, failedOut);
    }
    return rebound;
}

// Rebind resolved GOT entries in a single non-cache Mach-O image so dyld shared-cache
// mappings are never unnested (unlike __DATA,__interpose).
static inline size_t switch_rebind_image_got(const struct mach_header *rawHeader, intptr_t slide, const void *target,
                                             void *replacement, size_t *failedOut)
{
    if (failedOut)
        *failedOut = 0;
    if (!rawHeader || !target || !replacement || rawHeader->magic != MH_MAGIC_64)
        return 0;
    if ((rawHeader->flags & kSwitchMachHeaderInCacheFlag) != 0u)
        return 0;

    const auto *header = reinterpret_cast<const struct mach_header_64 *>(rawHeader);
    const auto *cursor = reinterpret_cast<const uint8_t *>(header + 1);
    const auto *end = cursor + header->sizeofcmds;
    const uintptr_t targetAddr = switch_strip_fn_ptr(target);
    size_t rebound = 0;

    for (uint32_t i = 0; i < header->ncmds && cursor + sizeof(struct load_command) <= end; ++i) {
        const auto *cmd = reinterpret_cast<const struct load_command *>(cursor);
        if (cmd->cmdsize < sizeof(struct load_command) || cursor + cmd->cmdsize > end)
            break;
        if (cmd->cmd == LC_SEGMENT_64 && cmd->cmdsize >= sizeof(struct segment_command_64)) {
            const auto *seg = reinterpret_cast<const struct segment_command_64 *>(cursor);
            rebound += switch_rebind_segment_got(seg, cmd->cmdsize, slide, targetAddr, replacement, failedOut);
        }
        cursor += cmd->cmdsize;
    }
    return rebound;
}
