// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared Host1x MMIO/CAR/SMMU/DMA/interrupt platform stubs for TegraHost1x host tests.
// Caller defines gHostRegisters and gMcRegisters in scope before including.
#pragma once

extern "C" uintptr_t ml_io_map(uintptr_t pa, uintptr_t)
{
    return reinterpret_cast<uintptr_t>(pa == kHost1xPA ? gHostRegisters : gMcRegisters);
}

extern "C" bool switch_car_clock_enabled(unsigned)
{
    return true;
}

extern "C" bool switch_car_reset_asserted(unsigned)
{
    return false;
}

extern "C" uint32_t switch_car_read(uint32_t)
{
    return SOURCE_PLLP | HOST1X_DIV_2_5;
}

extern "C" void switch_car_write(uint32_t, uint32_t)
{}

extern "C" void switch_car_clock_enable(unsigned)
{}

extern "C" void switch_car_reset_deassert(unsigned)
{}

bool switch_host1x_channels_confine(char *line, size_t size)
{
    snprintf(line, size, "no SMMU in the host test");
    return false;
}

bool switch_host1x_channels_confine_channel(const switch_dma_buffer *, const switch_dma_buffer *)
{
    return true;
}

extern "C" void tegra_mc_hot_reset(uint32_t, uint32_t, bool)
{}

#ifndef SWITCH_HOST1X_CUSTOM_DMA_ALLOC
namespace {
alignas(4096) uint8_t gChannelBuffers[2 * TEGRA_HOST1X_CHANNELS][SWITCH_HOST1X_ARENA_WORDS * 4];
uint32_t gChannelAllocated;
}  // namespace

bool switch_dma_alloc(switch_dma_buffer *out, size_t size, uint64_t, IOOptionBits)
{
    if (gChannelAllocated == 2 * TEGRA_HOST1X_CHANNELS || size > sizeof(gChannelBuffers[0]))
        return false;
    out->va = gChannelBuffers[gChannelAllocated++];
    out->pa = 0x80000000u + gChannelAllocated * 0x10000u;
    out->size = size;
    return true;
}
#endif

void switch_dma_free(switch_dma_buffer *buffer)
{
    if (buffer)
        *buffer = {};
}

IOService *switch_interrupt_nub(uint32_t, bool)
{
    static IOService nub;
    return &nub;
}

void switch_interrupt_describe(uint32_t, char *buffer, size_t size)
{
    snprintf(buffer, size, "host test");
}

#ifndef SWITCH_HOST1X_CUSTOM_EMC_SUBMIT
extern "C" void switch_emc_gpu_submit(void)
{}
#endif
