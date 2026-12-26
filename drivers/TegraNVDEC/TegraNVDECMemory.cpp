// SPDX-License-Identifier: BSD-2-Clause-Patent
// NVDEC's memory, behind the MC SMMU (ASID 123, drivers/TegraSMMU/TegraSMMUEngine.h). Every buffer a session asks for is
// any RAM pages, wired and mapped into NVDEC's 1 GiB window when allocated and unmapped when freed, so a 4K stream's
// pictures (12.5 MB each, as many as its DPB declares) need no contiguous memory. The firmware and the kernel's setup
// slots are identity-mapped: the falcon fetches its apps and the driver points SET_DRV_PIC_SETUP_OFFSET by physical
// address. What all sessions together may wire is capped (kWiredLimit), as the arena this replaces capped it.
#include <IOKit/IOLib.h>
#include "TegraNVDEC.h"
#include "../TegraSMMU/TegraSMMU.h"
#include "../TegraSMMU/TegraSMMUEngine.h"
#include "../TegraGM20B/SwitchGpuBacking.h"
#include "../../kits/SwitchDMA/SwitchDMABuffer.h"
#include "../../kits/SwitchDMA/SwitchSlab4M.h"
#include "../../kits/SwitchEngineIO/SwitchEngineBufferPool.h"

namespace {
constexpr uint64_t kWindowBase = 1ULL << 30, kWindowBytes = 1ULL << 30;
constexpr uint32_t kIdentityTables = 4;  // the firmware and the setup slots: at most two 4 MiB sections each
constexpr uint64_t kWiredLimit = 512ULL << 20;
constexpr uint32_t kTranslation = (1u << 24) | (1u << 25);  // nvdecsrd, nvdecswr
constexpr uint32_t kMaxStaticSlices = 4;

// NVDEC's only memory clients are nvdecsrd and nvdecswr, both in swgroup "nvdec". MC_SMMU_NVDEC1_ASID (0xae0) has no
// client, and on the T210B01 it drops ENABLE when written, which failed N1 on every boot.
const TegraSMMUSwgroup kGroups[] = {
    {TEGRA_SMMU_NVDEC_ASID, TEGRA_SMMU_TRANSLATION_ENABLE_3, kTranslation},
};

TegraSMMUEngine gSpace;
SwitchEngineBufferPool<TegraSMMUEngine, switch_dma_pages> gPool{&gSpace, kWiredLimit, 0};
SwitchSlab4M gStaticSlab;
SwitchSlab4MSlice gStaticSlices[kMaxStaticSlices];
uint32_t gStaticSliceCount;
bool gStaticSlabTried;

bool allocPages(switch_dma_pages *out, size_t bytes)
{
    return bytes >= kSwitchSlab4MBytes
               ? switch_slab4m_alloc_pages(out, bytes, kSwitchSlab4M34Bit, kIOMemoryKernelUserShared, true)
               : switch_dma_pages_alloc(out, bytes, kIOMemoryKernelUserShared);
}
}  // namespace

extern "C" bool tegra_nvdec_static_alloc(size_t bytes, switch_dma_buffer *out)
{
    *out = {};
    if (!bytes)
        return false;
    if (!gStaticSlabTried) {
        gStaticSlabTried = true;
        (void)gStaticSlab.init(kSwitchSlab4MBelow4G);
    }
    if (gStaticSlab.valid() && gStaticSliceCount < kMaxStaticSlices) {
        SwitchSlab4MSlice slice = {};
        if (gStaticSlab.allocSlice(bytes, &slice)) {
            gStaticSlices[gStaticSliceCount++] = slice;
            *out = {nullptr, slice.va, slice.pa, bytes};
            return true;
        }
    }
    return switch_dma_alloc(out, bytes);
}

extern "C" int tegra_nvdec_memory_init(const switch_dma_buffer *firmware, const switch_dma_buffer *setup, char *line,
                                       size_t size)
{
    if (!gSpace.init(TEGRA_SMMU_ASID_NVDEC, kWindowBase, kWindowBytes, kIdentityTables)) {
        snprintf(line, size, "N1 FAIL no contiguous memory below 4 GiB for NVDEC's SMMU tables");
        return -1;
    }
    const bool identityOk =
        gStaticSlab.valid() && gStaticSlab.contains(firmware->pa, firmware->size) &&
                gStaticSlab.contains(setup->pa, setup->size)
            ? gSpace.identity(gStaticSlab.buffer.pa, kSwitchSlab4MBytes, false)
            : (gSpace.identity(firmware->pa, firmware->size, false) && gSpace.identity(setup->pa, setup->size, false));
    if (!identityOk) {
        snprintf(line, size, "N1 FAIL the firmware and setup slots need more than %u identity tables", kIdentityTables);
        gSpace.release();
        return -1;
    }
    return tegra_nvdec_memory_attach(line, size);
}

extern "C" int tegra_nvdec_memory_attach(char *line, size_t size)
{
    char why[160];
    if (gSpace.attach(kGroups, sizeof(kGroups) / sizeof(kGroups[0]), why, sizeof(why))) {
        snprintf(line, size, "N1 FAIL nvdec swgroup: %s", why);
        return -1;
    }
    return 0;
}

extern "C" void tegra_nvdec_memory_detach(void)
{
    gSpace.detach();
}

extern "C" void tegra_nvdec_memory_release(void)
{
    gSpace.detach();
    gSpace.release();
    for (uint32_t i = 0; i < gStaticSliceCount; ++i)
        (void)gStaticSlab.freeSlice(&gStaticSlices[i]);
    gStaticSliceCount = 0;
    gStaticSlab.release();
    gStaticSlabTried = false;
}

extern "C" int tegra_nvdec_buffer_alloc(uint64_t size, TegraNVDECBlock *block)
{
    return gPool.alloc(size, block, &TegraSMMUSpace::round, allocPages, &switch_dma_pages_free,
                       &switch_gpu_backing_register);
}

extern "C" void tegra_nvdec_buffer_free(TegraNVDECBlock *block)
{
    gPool.free(block, &switch_gpu_backing_release);
}

extern "C" void tegra_nvdec_memory_usage(uint64_t *limit, uint64_t *free)
{
    gPool.usage(limit, free);
}
