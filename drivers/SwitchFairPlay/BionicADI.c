#include "BionicInternal.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void switch_bionic_unimpl(void);

struct SwitchELFSymbol {
    uint32_t name;
    uint8_t info;
    uint8_t other;
    uint16_t section;
    uint64_t value;
    uint64_t size;
};

struct SwitchELFSegment {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t address;
    uint64_t physical;
    uint64_t fileSize;
    uint64_t memorySize;
    uint64_t align;
};

struct SwitchELFSection {
    uint32_t name;
    uint32_t type;
    uint64_t flags;
    uint64_t address;
    uint64_t offset;
    uint64_t size;
    uint32_t link;
    uint32_t info;
    uint64_t align;
    uint64_t entrySize;
};

_Static_assert(sizeof(struct SwitchELFSection) == 64, "ELF64 section header layout");

struct SwitchADILayout {
    size_t symbols;
    size_t symbolCount;
    size_t strings;
    size_t initArray;
    size_t initCount;
};

static uint8_t *switch_adi_image;
static struct SwitchADILayout switch_adi_layout;
static size_t switch_adi_size;
static bool switch_adi_loading;

static uint16_t switch_adi_u16(const uint8_t *image, size_t offset)
{
    uint16_t value;
    memcpy(&value, image + offset, sizeof(value));
    return value;
}

static uint32_t switch_adi_u32(const uint8_t *image, size_t offset)
{
    uint32_t value;
    memcpy(&value, image + offset, sizeof(value));
    return value;
}

static uint64_t switch_adi_u64(const uint8_t *image, size_t offset)
{
    uint64_t value;
    memcpy(&value, image + offset, sizeof(value));
    return value;
}

static void switch_adi_relocations(uint8_t *image, size_t offset, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        size_t entry = offset + i * 24;
        size_t target = switch_adi_u64(image, entry);
        uint64_t info = switch_adi_u64(image, entry + 8);
        uint32_t type = (uint32_t)info;
        uint32_t symbolIndex = info >> 32;
        uint64_t addend = switch_adi_u64(image, entry + 16);
        void *symbol = NULL;
        if (type != 1027) {
            uint32_t symbolName = switch_adi_u32(image, switch_adi_layout.symbols + symbolIndex * 24);
            const char *name = (const char *)image + switch_adi_layout.strings + symbolName;
            char shimName[128];
            if (snprintf(shimName, sizeof(shimName), "switch_bionic_%s", name) < (int)sizeof(shimName))
                symbol = dlsym(RTLD_DEFAULT, shimName);
            if (!symbol && switch_adi_loading)
                symbol = switch_bionic_adi_symbol(name);
            if (!symbol) {
                switch_bionic_log("ADI unresolved import: %s", name);
                symbol = switch_bionic_unimpl;
            }
            switch_bionic_log("ADI import %s -> %p + %#llx", name, symbol, addend);
        }
        uint64_t value = (uint64_t)(type == 1027 ? (uintptr_t)image + addend : (uintptr_t)symbol + addend);
        memcpy(image + target, &value, sizeof(value));
    }
}

SWITCH_BIONIC_EXPORT void *switch_bionic_adi_symbol(const char *name)
{
    if (!switch_adi_image || !name)
        return NULL;
    for (uint32_t i = 0; i < switch_adi_layout.symbolCount; ++i) {
        struct SwitchELFSymbol symbol;
        memcpy(&symbol, switch_adi_image + switch_adi_layout.symbols + i * sizeof(symbol), sizeof(symbol));
        if (symbol.section && !strcmp((const char *)switch_adi_image + switch_adi_layout.strings + symbol.name, name))
            return switch_adi_image + symbol.value;
    }
    return NULL;
}

SWITCH_BIONIC_EXPORT void *switch_bionic_adi_dlopen(const char *path)
{
    if (switch_adi_image || !path)
        return switch_adi_image;
    if (switch_adi_loading)
        return NULL;
    switch_adi_loading = true;
    memset(&switch_adi_layout, 0, sizeof(switch_adi_layout));
    size_t pageSize = (size_t)getpagesize();
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        switch_adi_loading = false;
        return NULL;
    }
    struct stat metadata;
    if (fstat(fd, &metadata)) {
        close(fd);
        switch_adi_loading = false;
        return NULL;
    }
    uint8_t *source = mmap(NULL, metadata.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (source == MAP_FAILED) {
        switch_adi_loading = false;
        return NULL;
    }
    uint16_t machine = switch_adi_u16(source, 18);
    uint64_t segmentOffset = switch_adi_u64(source, 32);
    uint16_t segmentSize = switch_adi_u16(source, 54);
    uint16_t segmentCount = switch_adi_u16(source, 56);
    size_t size = 0;
    for (uint16_t i = 0; i < segmentCount; ++i) {
        struct SwitchELFSegment segment;
        memcpy(&segment, source + segmentOffset + i * segmentSize, sizeof(segment));
        if (segment.type == 1 && segment.address + segment.memorySize > size)
            size = segment.address + segment.memorySize;
    }
    size = (size + pageSize - 1) & ~(pageSize - 1);
    if (machine != 183 || !size || segmentSize != sizeof(struct SwitchELFSegment)) {
        munmap(source, metadata.st_size);
        switch_adi_loading = false;
        return NULL;
    }
    uint8_t *image = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (image == MAP_FAILED) {
        switch_adi_loading = false;
        munmap(source, metadata.st_size);
        return NULL;
    }
    for (uint16_t i = 0; i < segmentCount; ++i) {
        struct SwitchELFSegment segment;
        memcpy(&segment, source + segmentOffset + i * segmentSize, sizeof(segment));
        if (segment.type == 1)
            memcpy(image + segment.address, source + segment.offset, segment.fileSize);
    }
    uint64_t sectionTable = switch_adi_u64(source, 40);
    uint16_t sectionSize = switch_adi_u16(source, 58);
    uint16_t sectionCount = switch_adi_u16(source, 60);
    for (uint16_t i = 0; i < sectionCount; ++i) {
        struct SwitchELFSection section;
        memcpy(&section, source + sectionTable + i * sectionSize, sizeof(section));
        if (section.type == 11) {
            switch_adi_layout.symbols = section.address;
            switch_adi_layout.symbolCount = section.size / sizeof(struct SwitchELFSymbol);
            struct SwitchELFSection strings;
            memcpy(&strings, source + sectionTable + section.link * sectionSize, sizeof(strings));
            switch_adi_layout.strings = strings.address;
        }
        if (section.type == 14) {
            switch_adi_layout.initArray = section.address;
            switch_adi_layout.initCount = section.size / 8;
        }
    }
    for (uint16_t i = 0; i < sectionCount; ++i) {
        struct SwitchELFSection section;
        memcpy(&section, source + sectionTable + i * sectionSize, sizeof(section));
        if (section.type == 4)
            switch_adi_relocations(image, section.offset, section.size / section.entrySize);
    }
    for (uint16_t i = 0; i < segmentCount; ++i) {
        struct SwitchELFSegment segment;
        memcpy(&segment, source + segmentOffset + i * segmentSize, sizeof(segment));
        if (segment.type != 1)
            continue;
        uintptr_t start = (uintptr_t)image + segment.address;
        uintptr_t pageStart = start & ~(pageSize - 1);
        uintptr_t end = (start + segment.memorySize + pageSize - 1) & ~(pageSize - 1);
        size_t length = end - pageStart;
        int protection = PROT_READ;
        if (segment.flags & 1)
            protection |= PROT_EXEC;
        if (segment.flags & 2)
            protection |= PROT_WRITE;
        if (mprotect((void *)pageStart, length, protection)) {
            switch_bionic_log("ADI mprotect(%p, %#zx, %#x) failed: %d", (void *)pageStart, length, protection, errno);
            munmap(source, metadata.st_size);
            munmap(image, size);
            switch_adi_loading = false;
            return NULL;
        }
    }
    for (size_t i = 0; i < switch_adi_layout.initCount; ++i) {
        uint64_t address = switch_adi_u64(image, switch_adi_layout.initArray + i * 8);
        ((void (*)(void))(image + address))();
    }
    switch_adi_image = image;
    switch_adi_size = size;
    switch_adi_loading = false;
    munmap(source, metadata.st_size);
    return image;
}

SWITCH_BIONIC_EXPORT void *switch_bionic_adi_dlsym(const char *name)
{
    return switch_bionic_adi_symbol(name);
}

SWITCH_BIONIC_EXPORT uint64_t switch_bionic_adi_read64(uint64_t address)
{
    return switch_adi_image && address < switch_adi_size ? switch_adi_u64(switch_adi_image, address) : 0;
}
