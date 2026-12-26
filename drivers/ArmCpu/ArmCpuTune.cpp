// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "../../kits/SwitchBootArgs/SwitchBootArgs.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "ArmCpuTune.h"

namespace armcpu::tune {
namespace {

bool gEnabled = false;
volatile uint8_t *gMselect = nullptr;

// NOLINTBEGIN(misc-const-correctness): written by inline asm
uint64_t readMidr()
{
    uint64_t value = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(value));
    return value;
}

uint64_t readCpuEctlr()
{
    uint64_t value = 0;
    __asm__ volatile("mrs %0, S3_1_C15_C2_1" : "=r"(value));
    return value;
}

uint64_t readCpuActlr()
{
    uint64_t value = 0;
    __asm__ volatile("mrs %0, S3_1_C15_C2_0" : "=r"(value));
    return value;
}

uint64_t readL2Actlr()
{
    uint64_t value = 0;
    __asm__ volatile("mrs %0, S3_1_C15_C0_0" : "=r"(value));
    return value;
}

// NOLINTEND(misc-const-correctness)

void writeCpuEctlr(uint64_t value)
{
    __asm__ volatile("msr S3_1_C15_C2_1, %0\nisb" ::"r"(value) : "memory");
}

void writeCpuActlr(uint64_t value)
{
    __asm__ volatile("dsb sy\nmsr S3_1_C15_C2_0, %0\nisb" ::"r"(value) : "memory");
}

bool applyCoreRegisters(uint64_t midr, uint64_t *ectlrBefore, uint64_t *ectlrAfter, uint64_t *actlrBefore,
                        uint64_t *actlrAfter)
{
    if (!isCortexA57(midr)) {
        return false;
    }
    const uint64_t curEctlr = readCpuEctlr();
    const uint64_t curActlr = readCpuActlr();
    const CorePlan plan = planCore(true, midr, curEctlr, curActlr);
    if (plan.cpuEctlr != curEctlr) {
        writeCpuEctlr(plan.cpuEctlr);
    }
    if (plan.cpuActlr != curActlr) {
        writeCpuActlr(plan.cpuActlr);
    }
    if (ectlrBefore != nullptr) {
        *ectlrBefore = curEctlr;
    }
    if (ectlrAfter != nullptr) {
        *ectlrAfter = (plan.cpuEctlr != curEctlr) ? readCpuEctlr() : curEctlr;
    }
    if (actlrBefore != nullptr) {
        *actlrBefore = curActlr;
    }
    if (actlrAfter != nullptr) {
        *actlrAfter = (plan.cpuActlr != curActlr) ? readCpuActlr() : curActlr;
    }
    return true;
}

void applyMselectRegisters(volatile uint8_t *base, uint32_t *before, uint32_t *after)
{
    const uint32_t cur = switch_mmio_read32(base, kMselectConfigOffset);
    const MselectPlan plan = planMselect(true, true, cur);
    if (plan.apply && plan.config != cur) {
        switch_mmio_write32_flush(base, kMselectConfigOffset, plan.config);
    }
    if (before != nullptr) {
        *before = cur;
    }
    if (after != nullptr) {
        *after = (plan.apply && plan.config != cur) ? switch_mmio_read32(base, kMselectConfigOffset) : cur;
    }
}

}  // namespace

void initBoot(bool isTegra210)
{
    const bool enabled = !switch_boot_flag("switch-no-a57-tune");
    if (!enabled) {
        __atomic_store_n(&gEnabled, false, __ATOMIC_RELEASE);
        IOLog("ArmCpu: A57/MSELECT tuning disabled (switch-no-a57-tune)\n");
        return;
    }
    const uint64_t midr = readMidr();
    if (!isTegra210 || !isCortexA57(midr)) {
        __atomic_store_n(&gEnabled, false, __ATOMIC_RELEASE);
        return;
    }
    uint64_t ectlrBefore = 0;
    uint64_t ectlrAfter = 0;
    uint64_t actlrBefore = 0;
    uint64_t actlrAfter = 0;
    applyCoreRegisters(midr, &ectlrBefore, &ectlrAfter, &actlrBefore, &actlrAfter);
    const uint64_t l2Actlr = readL2Actlr();

    volatile uint8_t *mselect = switch_mmio_map(kMselectPA, 0x1000);
    uint32_t mselectBefore = 0;
    uint32_t mselectAfter = 0;
    if (mselect != nullptr) {
        applyMselectRegisters(mselect, &mselectBefore, &mselectAfter);
        __atomic_store_n(&gMselect, mselect, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gEnabled, true, __ATOMIC_RELEASE);

    if (mselect != nullptr) {
        IOLog("ArmCpu: A57 tune MIDR=%#llx CPUECTLR=%#llx->%#llx CPUACTLR=%#llx->%#llx L2ACTLR=%#llx "
              "MSELECT=%#x->%#x\n",
              static_cast<unsigned long long>(midr), static_cast<unsigned long long>(ectlrBefore),
              static_cast<unsigned long long>(ectlrAfter), static_cast<unsigned long long>(actlrBefore),
              static_cast<unsigned long long>(actlrAfter), static_cast<unsigned long long>(l2Actlr), mselectBefore,
              mselectAfter);
    } else {
        IOLog("ArmCpu: A57 tune MIDR=%#llx CPUECTLR=%#llx->%#llx CPUACTLR=%#llx->%#llx L2ACTLR=%#llx "
              "MSELECT=unmapped\n",
              static_cast<unsigned long long>(midr), static_cast<unsigned long long>(ectlrBefore),
              static_cast<unsigned long long>(ectlrAfter), static_cast<unsigned long long>(actlrBefore),
              static_cast<unsigned long long>(actlrAfter), static_cast<unsigned long long>(l2Actlr));
    }
}

void applyCore()
{
    if (!__atomic_load_n(&gEnabled, __ATOMIC_ACQUIRE)) {
        return;
    }
    applyCoreRegisters(readMidr(), nullptr, nullptr, nullptr, nullptr);
}

void restoreMselect()
{
    if (!__atomic_load_n(&gEnabled, __ATOMIC_ACQUIRE)) {
        return;
    }
    volatile uint8_t *mselect = __atomic_load_n(&gMselect, __ATOMIC_ACQUIRE);
    if (mselect == nullptr) {
        return;
    }
    applyMselectRegisters(mselect, nullptr, nullptr);
}

}  // namespace armcpu::tune
