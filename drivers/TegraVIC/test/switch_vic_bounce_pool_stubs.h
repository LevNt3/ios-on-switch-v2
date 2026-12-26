// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstdint>
#include <cstdlib>
#include "kits/SwitchEngineIO/test/switch_engine_mutex_lock_stubs.h"

using IOOptionBits = uint32_t;

class IOMemoryDescriptor {
public:
    virtual ~IOMemoryDescriptor() = default;
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {};
