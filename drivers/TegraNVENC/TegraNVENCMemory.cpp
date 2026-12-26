// SPDX-License-Identifier: BSD-2-Clause-Patent
// NVENC's memory, behind the MC SMMU (ASID 122, drivers/TegraSMMU/TegraSMMUEngine.h), as NVDEC's: every buffer a session
// asks for is any RAM pages, wired and mapped into NVENC's window when allocated, and a backing VIC can write as an
// input picture; it is unmapped once the client freed it and VIC holds it no longer. The firmware,
// the setup slots and the scratch buffer are identity-mapped, since the driver points methods at them by physical
// address. What all sessions together may wire is capped (kWiredLimit).
#include <IOKit/IOLib.h>
#include "TegraNVENC.h"
#include "../TegraSMMU/TegraSMMU.h"
#include "../TegraSMMU/TegraSMMUEngine.h"
#include "../TegraGM20B/SwitchGpuBacking.h"
#include "../TegraGM20B/SwitchGpuBackingMaps.h"
#include "../../kits/SwitchDMA/SwitchDMABuffer.h"
#include "../../kits/SwitchDMA/SwitchSlab4M.h"
#include "../../kits/SwitchEngineIO/SwitchEngineBufferPool.h"

namespace {
constexpr uint64_t kWindowBase = 1ULL << 30, kWindowBytes = 1ULL << 30;
constexpr uint32_t kIdentityTables = 6;  // the firmware, setup slots and scratch: at most two 4 MiB sections each
constexpr uint64_t kWiredLimit = 256ULL << 20;

// The swgroup's one ASID register; its two clients' translation bits sit in two registers (nvencsrd, nvencswr).
const TegraSMMUSwgroup kGroups[] = {
    {TEGRA_SMMU_NVENC_ASID, TEGRA_SMMU_TRANSLATION_ENABLE_0, 1u << 28},
    {TEGRA_SMMU_NVENC_ASID, TEGRA_SMMU_TRANSLATION_ENABLE_1, 1u << 11},
};

TegraSMMUEngine gSpace;
SwitchEngineBufferPool<TegraSMMUEngine, switch_dma_pages> gPool{&gSpace, kWiredLimit, 0};

struct NVENCSpace {
    static uint64_t map(const uint64_t *pages, uint32_t count, bool writable)
    {
        return gSpace.map(pages, count, writable);
    }

    static void unmap(uint64_t address, uint32_t count)
    {
        gSpace.unmap(address, count);
    }
};

// Native decoder pictures NVENC reads in place (TegraNVENCDirect.cpp): a decoder's whole pool stays mapped, at 4K too,
// beside NVENC's own buffers (kWiredLimit) in its 1 GiB window, and a job's picture is held until its fence
// (TegraNVENC.cpp: kInFlight jobs).
constinit SwitchGpuBackingMaps<SwitchGpuBackingMap, NVENCSpace, SWITCH_GPU_ENGINE_NVENC, 64, 640ULL << 20> gNative;

void forgetNative(uint64_t allocation)
{
    gNative.forget(allocation);
}

bool allocPages(switch_dma_pages *out, size_t bytes)
{
    return bytes >= kSwitchSlab4MBytes
               ? switch_slab4m_alloc_pages(out, bytes, kSwitchSlab4M34Bit, kIOMemoryKernelUserShared, true)
               : switch_dma_pages_alloc(out, bytes, kIOMemoryKernelUserShared);
}
}  // namespace

extern "C" int tegra_nvenc_memory_init(const switch_dma_buffer *firmware, const switch_dma_buffer *setup,
                                       const switch_dma_buffer *scratch, char *line, size_t size)
{
    if (!gSpace.init(TEGRA_SMMU_ASID_NVENC, kWindowBase, kWindowBytes, kIdentityTables)) {
        snprintf(line, size, "E1 FAIL no contiguous memory below 4 GiB for NVENC's SMMU tables");
        return -1;
    }
    if (!gSpace.identity(firmware->pa, firmware->size, false) || !gSpace.identity(setup->pa, setup->size, false) ||
        !gSpace.identity(scratch->pa, scratch->size, true)) {
        snprintf(line, size, "E1 FAIL the kernel's buffers need more than %u identity tables", kIdentityTables);
        gSpace.release();
        return -1;
    }
    if (!gNative.lock && !gNative.start(forgetNative)) {
        snprintf(line, size, "E1 FAIL no lock for NVENC's map of decoder pictures");
        gSpace.release();
        return -1;
    }
    return tegra_nvenc_memory_attach(line, size);
}

extern "C" int tegra_nvenc_memory_attach(char *line, size_t size)
{
    char why[160];
    if (gSpace.attach(kGroups, sizeof(kGroups) / sizeof(kGroups[0]), why, sizeof(why))) {
        snprintf(line, size, "E1 FAIL nvenc swgroup: %s", why);
        return -1;
    }
    return 0;
}

extern "C" void tegra_nvenc_memory_detach(void)
{
    gSpace.detach();
}

extern "C" void tegra_nvenc_memory_release(void)
{
    gSpace.detach();
    gSpace.release();
}

extern "C" int tegra_nvenc_buffer_alloc(uint64_t size, TegraNVENCBlock *block)
{
    return gPool.alloc(size, block, &TegraSMMUSpace::round, allocPages, &switch_dma_pages_free,
                       &switch_gpu_backing_register);
}

extern "C" void tegra_nvenc_buffer_free(TegraNVENCBlock *block)
{
    gPool.free(block, &switch_gpu_backing_release);
}

extern "C" void *tegra_nvenc_native_map(switch_gpu_backing *backing, uint64_t *iova, uint64_t *bytes)
{
    SwitchGpuBackingMap *map = gSpace.lock ? gNative.acquire(backing, false) : nullptr;
    if (map) {
        *iova = map->address;
        *bytes = static_cast<uint64_t>(map->pages) << 12;
    }
    return map;
}

extern "C" void tegra_nvenc_native_unmap(void *handle)
{
    gNative.release(static_cast<SwitchGpuBackingMap *>(handle));
}

extern "C" void tegra_nvenc_memory_usage(uint64_t *limit, uint64_t *free)
{
    gPool.usage(limit, free);
}
