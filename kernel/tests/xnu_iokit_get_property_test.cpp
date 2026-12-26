// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>
#include <cstring>

namespace {

struct IORegistryEntry {
    const char *cls;

    bool metaCast(const char *name) const
    {
        return cls && name && !std::strcmp(cls, name);
    }
};

#include "iokit_get_property_17.h"
#include "iokit_get_property_27.h"

using AllowFn = bool (*)(IORegistryEntry *, const char *);
constexpr AllowFn versions[] = {
    native_sandbox_allow_get_property_17,
    native_sandbox_allow_get_property_27,
};

TEST(XnuIOKitGetProperty, AllowsGpuMetalAndHidUsagePropertiesOnlyOnMatchedClasses)
{
    IORegistryEntry agx{"AGXAccelerator"};
    IORegistryEntry hid{"SwitchHIDDevice"};
    IORegistryEntry buttons{"SwitchJoyConButtons"};
    IORegistryEntry joycon{"SwitchJoyConDevice"};
    IORegistryEntry other{"IOService"};

    for (AllowFn allow : versions) {
        EXPECT_FALSE(allow(nullptr, "gpu-core-count"));
        EXPECT_FALSE(allow(&agx, nullptr));

        for (const char *prop :
             {"gpu-core-count", "MetalPluginName", "MetalPluginClassName", "IOGLESBundleName", "IOClass", "model"}) {
            EXPECT_TRUE(allow(&agx, prop)) << prop;
            EXPECT_FALSE(allow(&hid, prop)) << prop;
            EXPECT_FALSE(allow(&buttons, prop)) << prop;
            EXPECT_FALSE(allow(&joycon, prop)) << prop;
            EXPECT_FALSE(allow(&other, prop)) << prop;
        }

        for (const char *prop : {"PrimaryUsagePage", "PrimaryUsage", "DeviceUsagePairs"}) {
            EXPECT_TRUE(allow(&hid, prop)) << prop;
            EXPECT_TRUE(allow(&buttons, prop)) << prop;
            EXPECT_TRUE(allow(&joycon, prop)) << prop;
            EXPECT_FALSE(allow(&agx, prop)) << prop;
            EXPECT_FALSE(allow(&other, prop)) << prop;
        }

        for (const char *prop : {"SerialNumber", "IOName", "ReportDescriptor", "Transport", ""}) {
            EXPECT_FALSE(allow(&agx, prop)) << prop;
            EXPECT_FALSE(allow(&hid, prop)) << prop;
            EXPECT_FALSE(allow(&buttons, prop)) << prop;
            EXPECT_FALSE(allow(&joycon, prop)) << prop;
            EXPECT_FALSE(allow(&other, prop)) << prop;
        }
    }
}

}  // namespace
