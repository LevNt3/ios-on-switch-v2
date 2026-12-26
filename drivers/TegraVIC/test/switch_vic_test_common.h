// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstdint>

#ifndef SWITCH_VIC_TEST_NO_MAPPING
struct SwitchVICMapping {
    uint64_t address;
    switch_gpu_backing *backing = nullptr;
};

inline uint64_t switch_vic_mapping_address(const SwitchVICMapping *mapping)
{
    return mapping->address;
}
#endif

#ifndef SWITCH_VIC_TEST_CUSTOM_TRAITS
extern "C" inline const TegraVICTraits *tegra_vic_traits()
{
    return &kTegraVICTraits;
}
#endif

extern "C" inline uint64_t tegra_vic_config_address()
{
    return 0x80001000;
}

extern "C" inline uint64_t tegra_vic_filter_address()
{
    return 0x80002000;
}
