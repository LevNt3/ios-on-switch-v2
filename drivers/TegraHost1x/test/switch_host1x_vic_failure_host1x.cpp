// SPDX-License-Identifier: BSD-2-Clause-Patent
// The real TegraHost1x of switch_host1x_vic_failure_test: channels, fences, the general interrupt, on a register file.
#include "switch_host1x_fence_stubs.h"
#include "switch_host1x_vic_failure.h"
#define SWITCH_DCACHE_OP(op, address) ((void)(address))
#define SWITCH_DCACHE_BARRIER()       ((void)0)
#include "../TegraHost1x.cpp"
#include "../SwitchHost1xChannels.cpp"
#include "../SwitchHost1xFence.cpp"
#include "../SwitchHost1xErrors.cpp"

namespace {
alignas(16384) uint8_t gHostRegisters[kHost1xSize];
alignas(4096) uint8_t gMcRegisters[0x1000];

// TRM 14.9.5, 14.9.7 and 14.6: HINTSTATUS, HINTSTATUS_EXT and each CPU0 threshold status word clear where a one is
// written; a SYNCPT_CPU_INCR word increments each syncpoint whose bit is set.
bool clearsOnOne(uint32_t offset)
{
    return offset == 0x020 || offset == 0x028 || (offset >= 0xe80 && offset < 0xe80 + kSyncpts / 8);
}

bool increments(uint32_t offset)
{
    return offset >= 0xf60 && offset < 0xf60 + kSyncpts / 8;
}
}  // namespace

extern "C" uint32_t switch_mmio_model_read32(uintptr_t address)
{
    return *reinterpret_cast<uint32_t *>(address);
}

extern "C" void switch_mmio_model_write32(uintptr_t address, uint32_t value)
{
    const uintptr_t sync = reinterpret_cast<uintptr_t>(gHostRegisters) + kSyncOffset;
    const uint32_t offset = static_cast<uint32_t>(address - sync);
    auto &word = *reinterpret_cast<uint32_t *>(address);
    if (address < sync || address >= reinterpret_cast<uintptr_t>(gHostRegisters) + sizeof(gHostRegisters)) {
        word = value;
    } else if (clearsOnOne(offset)) {
        word &= ~value;
    } else if (increments(offset)) {
        for (uint32_t bit = 0; bit < 32; ++bit)
            if (value & (1u << bit))
                ++switch_test_sync(0xf80 + 4 * ((offset - 0xf60) / 4 * 32 + bit));
    } else {
        word = value;
    }
}

uint32_t &switch_test_sync(uint32_t offset)
{
    return *reinterpret_cast<uint32_t *>(gHostRegisters + kSyncOffset + offset);
}

bool switch_test_host1x_start()
{
    return tegra_host1x_start() == TEGRA_HOST1X_OK;
}

#include "switch_host1x_test_platform.h"

extern "C" bool switch_nvdec_host1x_cancelled(uint32_t, uint32_t)
{
    return false;
}

extern "C" void switch_gpu_bridge_gate_close(void)
{}
