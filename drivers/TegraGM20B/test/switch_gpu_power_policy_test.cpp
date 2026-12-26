// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include "drivers/TegraGM20B/SwitchGpuPowerPolicy.h"

namespace
{
constexpr uint32_t kMaxKhz = 921600u;
constexpr uint32_t kMinKhz = 76800u;

TEST(GpuPowerPolicy, UncappedReturnsZero)
{
	switch_gpu_power_policy_state s;
	switch_gpu_power_policy_init(&s);
	EXPECT_EQ(s.policy_max_khz, 0u);
	EXPECT_EQ(s.cltm_pct, 100u);
	EXPECT_EQ(s.boost_allowed, 1u);
	EXPECT_EQ(switch_gpu_power_policy_effective_khz(kMaxKhz, kMinKhz, s.policy_max_khz,
							s.cltm_pct, s.user_ceiling_khz),
		  0u);
}

TEST(GpuPowerPolicy, MinimumOfThermalCltmAndUserCeilingApplies)
{
	EXPECT_EQ(switch_gpu_power_policy_effective_khz(kMaxKhz, kMinKhz, 460800u, 100u, 0u),
		  460800u);
	EXPECT_EQ(switch_gpu_power_policy_effective_khz(kMaxKhz, kMinKhz, 460800u, 50u, 0u),
		  460800u);
	EXPECT_EQ(switch_gpu_power_policy_effective_khz(kMaxKhz, kMinKhz, 460800u, 25u, 0u),
		  230400u);
	EXPECT_EQ(switch_gpu_power_policy_effective_khz(kMaxKhz, kMinKhz, 460800u, 50u, 307200u),
		  307200u);
	EXPECT_EQ(switch_gpu_power_policy_effective_khz(kMaxKhz, kMinKhz, 0u, 100u, 921600u), 0u);
}

TEST(GpuPowerPolicy, LowPercentAndLowPolicyClampToIdleFloor)
{
	EXPECT_EQ(switch_gpu_power_policy_clamp_pct(150u), 100u);
	EXPECT_EQ(switch_gpu_power_policy_clamp_pct(42u), 42u);
	EXPECT_EQ(switch_gpu_power_policy_effective_khz(kMaxKhz, kMinKhz, 0u, 0u, 0u), kMinKhz);
	EXPECT_EQ(switch_gpu_power_policy_effective_khz(kMaxKhz, kMinKhz, 1000u, 100u, 0u),
		  kMinKhz);
}
}  // namespace
