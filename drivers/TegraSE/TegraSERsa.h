// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal RSA modular exponentiation interface shared between TegraSE.cpp and TegraSERsa.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace tegra_se {

constexpr unsigned kRsaEngines = 2;

struct RsaExecContext {
    unsigned engine;
    const char *name;
    volatile uint8_t *regs;
    uint8_t *smallInVa;
    uint32_t smallInPa;
    uint32_t *inListVa;
    uint32_t inListPa;
    const char *why;
};

bool rsaAcquire(bool forcedOnly, RsaExecContext *ctx);
void rsaRelease(unsigned engine);
bool rsaRunOp(unsigned engine, uint32_t inListPa, uint32_t outListPa);
bool rsaEngineIsUp(unsigned engine);
bool rsaIsReady();
bool rsaIsForced();
bool rsaCanSleep();

void rsaProbeEngine(unsigned engine, volatile uint8_t *regs);
void rsaWipeEngine(unsigned engine, volatile uint8_t *regs);
void rsaInvalidateCache(unsigned engine);
bool rsaRunKat(unsigned engine, const char *name);
bool rsaEngineReady(unsigned engine);
bool rsaAnyEngineReady();

}  // namespace tegra_se
