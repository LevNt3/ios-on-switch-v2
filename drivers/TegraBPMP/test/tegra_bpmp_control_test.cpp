// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "bazel/testing/source_text.h"
#include "drivers/TegraBPMP/TegraBPMP.h"
#include "drivers/TegraBPMP/TegraBPMPInternal.h"
#include "drivers/TegraBPMP/test/tegra_bpmp_mock.h"
#include <soc/tegra/bpmp_abi.h>
#include <soc/tegra/bpmp_t210_abi.h>

namespace
{

class TegraBpmpControlTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		tegra_bpmp_mock_reset();
	}

	static void bootMailbox(unsigned int khz = 0, char *line = nullptr, size_t size = 0)
	{
		char scratch[256] = "";
		char *dst = line ? line : scratch;
		const size_t dstSize = line ? size : sizeof(scratch);

		ASSERT_EQ(tegra_bpmp_emc_boot(khz, dst, dstSize), 0);
	}
};

uint32_t readU32Le(const uint8_t *buf)
{
	uint32_t v = 0;
	std::memcpy(&v, buf, sizeof(v));
	return v;
}

int64_t readS64Le(const uint8_t *buf)
{
	int64_t v = 0;
	std::memcpy(&v, buf, sizeof(v));
	return v;
}

const tegra_bpmp_mock_tx &txAt(const tegra_bpmp_mock_state *m, unsigned int idx)
{
	if (idx >= TEGRA_BPMP_MOCK_MAX_LOG) {
		ADD_FAILURE() << "tx index out of range: " << idx;
		return m->tx_log[0];
	}
	return m->tx_log[idx];
}

TEST_F(TegraBpmpControlTest, UninitCallsReturnEnodevWithoutTouchingMailbox)
{
	const auto *m = tegra_bpmp_mock_get();
	tegra_bpmp_emc_latency lat[4] = {};
	int32_t temp = 0;
	uint32_t u32 = 0;
	int64_t rate = 0;

	EXPECT_EQ(tegra_bpmp_abi_mask(), 0u);
	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_EMC_DVFS_LATENCY));
	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_CLK));

	EXPECT_EQ(tegra_bpmp_emc_dvfs_latency(lat, 4), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_set_pasr_mask(0), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_thermal_query_abi(TEGRA_BPMP_THERMAL_CMD_GET_TEMP),
		  -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_thermal_get_temp(0, &temp), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_thermal_get_num_zones(&u32), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_cpu_auto_cc3(0, &u32), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_scx_enable(TEGRA_PM_SC2), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_sclk_skip_set_rate(408000000u), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_clk_get_max_id(&u32), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_clk_get_rate(0, &rate), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_clk_set_rate(0, 1600000000LL, &rate), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(m->tx_count, 0u);
}

TEST_F(TegraBpmpControlTest, BootProbesAbiMaskOnceAndSummarizesInBootLine)
{
	const auto *m = tegra_bpmp_mock_get();
	char line[256] = "";

	bootMailbox(0, line, sizeof(line));
	const unsigned int probesAfterFirstBoot = m->query_abi_calls;
	EXPECT_EQ(probesAfterFirstBoot, 10u);
	EXPECT_EQ(m->doorbell_starts, 1u);
	EXPECT_NE(std::string(line).find("ABI fw_tag,clk,emc_tbl,emc_lat,pasr,thermal,cc3,scx,"
					 "sclk_skip,suspend"),
		  std::string::npos)
		<< line;
	EXPECT_TRUE(tegra_bpmp_mrq_supported(MRQ_EMC_DVFS_LATENCY));
	EXPECT_TRUE(tegra_bpmp_mrq_supported(MRQ_PASR_MASK));
	EXPECT_TRUE(tegra_bpmp_mrq_supported(MRQ_THERMAL));
	EXPECT_TRUE(tegra_bpmp_mrq_supported(MRQ_CPU_AUTO_CC3));
	EXPECT_TRUE(tegra_bpmp_mrq_supported(MRQ_SCX_ENABLE));
	EXPECT_TRUE(tegra_bpmp_mrq_supported(MRQ_SCLK_SKIP_SET_RATE));
	EXPECT_TRUE(tegra_bpmp_mrq_supported(MRQ_CLK));
	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_DEBUGFS));

	char secondLine[256] = "";
	ASSERT_EQ(tegra_bpmp_emc_boot(1600000, secondLine, sizeof(secondLine)), 0);
	EXPECT_EQ(m->query_abi_calls, probesAfterFirstBoot);
	EXPECT_NE(std::string(secondLine).find("204 -> 1600 MHz"), std::string::npos) << secondLine;
	EXPECT_NE(std::string(secondLine).find("; ABI "), std::string::npos) << secondLine;
}

TEST_F(TegraBpmpControlTest, UnsupportedMrqsReturnEnosysWithoutTouchingMailbox)
{
	auto *m = tegra_bpmp_mock_get();
	m->abi_supported_mask = TEGRA_BPMP_CAP_QUERY_FW_TAG | TEGRA_BPMP_CAP_CLK |
				TEGRA_BPMP_CAP_EMC_DVFS_TABLE | TEGRA_BPMP_CAP_ENABLE_SUSPEND;
	char line[256] = "";

	bootMailbox(0, line, sizeof(line));
	EXPECT_NE(std::string(line).find("ABI fw_tag,clk,emc_tbl,suspend"), std::string::npos)
		<< line;

	const unsigned int txBefore = m->tx_count;
	tegra_bpmp_emc_latency lat[4] = {};
	int32_t temp = 0;
	uint32_t u32 = 0;

	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_EMC_DVFS_LATENCY));
	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_PASR_MASK));
	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_THERMAL));
	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_CPU_AUTO_CC3));
	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_SCX_ENABLE));
	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_SCLK_SKIP_SET_RATE));

	EXPECT_EQ(tegra_bpmp_emc_dvfs_latency(lat, 4), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(tegra_bpmp_set_pasr_mask(0), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(tegra_bpmp_thermal_query_abi(TEGRA_BPMP_THERMAL_CMD_GET_TEMP),
		  -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(tegra_bpmp_thermal_get_temp(0, &temp), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(tegra_bpmp_thermal_get_num_zones(&u32), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(tegra_bpmp_cpu_auto_cc3(0, &u32), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(tegra_bpmp_scx_enable(TEGRA_PM_SC2), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(tegra_bpmp_sclk_skip_set_rate(408000000u), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(m->tx_count, txBefore);
}

TEST_F(TegraBpmpControlTest, UnsupportedClkReturnsEnosysWithoutTouchingMailbox)
{
	auto *m = tegra_bpmp_mock_get();
	m->abi_supported_mask = TEGRA_BPMP_CAP_QUERY_FW_TAG;
	bootMailbox(0);

	const unsigned int txBefore = m->tx_count;
	uint32_t maxId = 0;
	int64_t rate = 0;

	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_CLK));
	EXPECT_EQ(tegra_bpmp_clk_get_max_id(&maxId), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(tegra_bpmp_clk_get_rate(0, &rate), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(tegra_bpmp_clk_set_rate(0, 1600000000LL, &rate), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(m->tx_count, txBefore);
}

TEST_F(TegraBpmpControlTest, EmcDvfsLatencyUnpacksResponseAndValidatesBounds)
{
	auto *m = tegra_bpmp_mock_get();
	bootMailbox(0);

	tegra_bpmp_emc_latency out[TEGRA_BPMP_EMC_LATENCY_MAX] = {};
	const unsigned int idx = m->tx_count;
	ASSERT_EQ(tegra_bpmp_emc_dvfs_latency(out, TEGRA_BPMP_EMC_LATENCY_MAX), 3);
	const auto &tx = txAt(m, idx);
	EXPECT_EQ(tx.mrq, MRQ_EMC_DVFS_LATENCY);
	EXPECT_EQ(tx.ob_sz, 0);
	EXPECT_EQ(tx.ib_sz, static_cast<int>(sizeof(mrq_emc_dvfs_latency_response)));
	EXPECT_EQ(out[0].freq_khz, 204000u);
	EXPECT_EQ(out[0].latency_ns, 65000u);
	EXPECT_EQ(out[1].freq_khz, 1600000u);
	EXPECT_EQ(out[1].latency_ns, 140000u);
	EXPECT_EQ(out[2].freq_khz, 2133000u);
	EXPECT_EQ(out[2].latency_ns, 210000u);

	tegra_bpmp_emc_latency partial[2] = {};
	EXPECT_EQ(tegra_bpmp_emc_dvfs_latency(partial, 2), 2);
	EXPECT_EQ(partial[1].latency_ns, 140000u);

	EXPECT_EQ(tegra_bpmp_emc_dvfs_latency(nullptr, 2), -TEGRA_BPMP_EINVAL);
	EXPECT_EQ(tegra_bpmp_emc_dvfs_latency(partial, 0), -TEGRA_BPMP_EINVAL);

	m->latency_count = 0;
	EXPECT_EQ(tegra_bpmp_emc_dvfs_latency(out, TEGRA_BPMP_EMC_LATENCY_MAX), -TEGRA_BPMP_EINVAL);
	m->latency_count = EMC_DVFS_LATENCY_MAX_SIZE + 1;
	EXPECT_EQ(tegra_bpmp_emc_dvfs_latency(out, TEGRA_BPMP_EMC_LATENCY_MAX), -TEGRA_BPMP_EINVAL);
}

TEST_F(TegraBpmpControlTest, PasrMaskPacksExactUint32Payload)
{
	auto *m = tegra_bpmp_mock_get();
	bootMailbox(0);

	unsigned int idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_set_pasr_mask(0u), 0);
	const auto &tx0 = txAt(m, idx);
	EXPECT_EQ(tx0.mrq, MRQ_PASR_MASK);
	EXPECT_EQ(tx0.ob_sz, 4);
	EXPECT_EQ(tx0.ib_sz, 0);
	EXPECT_EQ(readU32Le(tx0.ob), 0u);
	EXPECT_EQ(m->last_pasr_mask, 0u);

	idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_set_pasr_mask(0x000000c0u), 0);
	EXPECT_EQ(readU32Le(txAt(m, idx).ob), 0x000000c0u);
	EXPECT_EQ(m->last_pasr_mask, 0x000000c0u);

	m->pasr_err = -BPMP_EINVAL;
	EXPECT_EQ(tegra_bpmp_set_pasr_mask(0u), -BPMP_EINVAL);
}

TEST_F(TegraBpmpControlTest, ThermalRequestsPackPerBpmpAbi)
{
	auto *m = tegra_bpmp_mock_get();
	bootMailbox(0);

	unsigned int idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_thermal_query_abi(TEGRA_BPMP_THERMAL_CMD_GET_TEMP), 0);
	const auto &abiTx = txAt(m, idx);
	EXPECT_EQ(abiTx.mrq, MRQ_THERMAL);
	EXPECT_EQ(abiTx.ob_sz, static_cast<int>(sizeof(mrq_thermal_host_to_bpmp_request)));
	EXPECT_EQ(abiTx.ib_sz, 0);
	EXPECT_EQ(readU32Le(abiTx.ob + 0), static_cast<uint32_t>(CMD_THERMAL_QUERY_ABI));
	EXPECT_EQ(readU32Le(abiTx.ob + 4), static_cast<uint32_t>(CMD_THERMAL_GET_TEMP));

	m->thermal_temp_mc = -12500;
	int32_t millic = 0;
	idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_thermal_get_temp(2u, &millic), 0);
	const auto &tempTx = txAt(m, idx);
	EXPECT_EQ(tempTx.mrq, MRQ_THERMAL);
	EXPECT_EQ(tempTx.ob_sz, static_cast<int>(sizeof(mrq_thermal_host_to_bpmp_request)));
	EXPECT_EQ(tempTx.ib_sz, static_cast<int>(sizeof(mrq_thermal_bpmp_to_host_response)));
	EXPECT_EQ(readU32Le(tempTx.ob + 0), static_cast<uint32_t>(CMD_THERMAL_GET_TEMP));
	EXPECT_EQ(readU32Le(tempTx.ob + 4), 2u);
	EXPECT_EQ(millic, -12500);

	uint32_t zones = 0;
	idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_thermal_get_num_zones(&zones), 0);
	EXPECT_EQ(readU32Le(txAt(m, idx).ob + 0), static_cast<uint32_t>(CMD_THERMAL_GET_NUM_ZONES));
	EXPECT_EQ(zones, 4u);

	EXPECT_EQ(tegra_bpmp_thermal_get_temp(0, nullptr), -TEGRA_BPMP_EINVAL);
	EXPECT_EQ(tegra_bpmp_thermal_get_num_zones(nullptr), -TEGRA_BPMP_EINVAL);

	m->thermal_err = -BPMP_ENOENT;
	EXPECT_EQ(tegra_bpmp_thermal_get_temp(99u, &millic), -BPMP_ENOENT);
}

TEST_F(TegraBpmpControlTest, CpuAutoCc3ScxAndSclkSkipPackPerAbi)
{
	const auto *m = tegra_bpmp_mock_get();
	bootMailbox(0);

	uint32_t cc3 = 0;
	unsigned int idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_cpu_auto_cc3(0u, &cc3), 0);
	const auto &cc3Tx = txAt(m, idx);
	EXPECT_EQ(cc3Tx.mrq, MRQ_CPU_AUTO_CC3);
	EXPECT_EQ(cc3Tx.ob_sz, static_cast<int>(sizeof(mrq_cpu_auto_cc3_request)));
	EXPECT_EQ(cc3Tx.ib_sz, static_cast<int>(sizeof(mrq_cpu_auto_cc3_response)));
	EXPECT_EQ(readU32Le(cc3Tx.ob), 0u);
	EXPECT_EQ(cc3, m->cc3_config);
	EXPECT_NE(cc3 & TEGRA_BPMP_AUTO_CC3_ALLOWED, 0u);
	EXPECT_EQ((cc3 >> TEGRA_BPMP_AUTO_CC3_NDIV_SHIFT) & TEGRA_BPMP_AUTO_CC3_NDIV_MASK, 0x3cu);
	EXPECT_EQ(tegra_bpmp_cpu_auto_cc3(0u, nullptr), -TEGRA_BPMP_EINVAL);

	idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_scx_enable(TEGRA_PM_SC2), 0);
	const auto &scxTx = txAt(m, idx);
	EXPECT_EQ(scxTx.mrq, MRQ_SCX_ENABLE);
	EXPECT_EQ(scxTx.ob_sz, 4);
	EXPECT_EQ(scxTx.ib_sz, 0);
	EXPECT_EQ(readU32Le(scxTx.ob), static_cast<uint32_t>(TEGRA_PM_SC2));

	idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_sclk_skip_set_rate(408000000u), 0);
	const auto &sclkTx = txAt(m, idx);
	EXPECT_EQ(sclkTx.mrq, MRQ_SCLK_SKIP_SET_RATE);
	EXPECT_EQ(sclkTx.ob_sz, 4);
	EXPECT_EQ(sclkTx.ib_sz, 0);
	EXPECT_EQ(readU32Le(sclkTx.ob), 408000000u);
	EXPECT_EQ(m->last_sclk_skip_hz, 408000000u);
}

TEST_F(TegraBpmpControlTest, ClkHelpersPackCmdAndIdAndValidateBounds)
{
	auto *m = tegra_bpmp_mock_get();
	bootMailbox(0);

	uint32_t maxId = 0;
	unsigned int idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_clk_get_max_id(&maxId), 0);
	const auto &maxTx = txAt(m, idx);
	EXPECT_EQ(maxTx.mrq, MRQ_CLK);
	EXPECT_EQ(maxTx.ob_sz, 4);
	EXPECT_EQ(maxTx.ib_sz, static_cast<int>(sizeof(cmd_clk_get_max_clk_id_response)));
	EXPECT_EQ(readU32Le(maxTx.ob), static_cast<uint32_t>(CMD_CLK_GET_MAX_CLK_ID) << 24);
	EXPECT_EQ(maxId, 5u);

	int64_t rate = 0;
	idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_clk_get_rate(1u, &rate), 0);
	const auto &getTx = txAt(m, idx);
	EXPECT_EQ(getTx.mrq, MRQ_CLK);
	EXPECT_EQ(getTx.ob_sz, 4);
	EXPECT_EQ(getTx.ib_sz, 8);
	EXPECT_EQ(readU32Le(getTx.ob), (static_cast<uint32_t>(CMD_CLK_GET_RATE) << 24) | 1u);
	EXPECT_EQ(rate, 408000000LL);

	int64_t nowHz = 0;
	idx = m->tx_count;
	EXPECT_EQ(tegra_bpmp_clk_set_rate(1u, 204000000LL, &nowHz), 0);
	const auto &setTx = txAt(m, idx);
	EXPECT_EQ(setTx.mrq, MRQ_CLK);
	EXPECT_EQ(setTx.ob_sz, 4 + static_cast<int>(sizeof(cmd_clk_set_rate_request)));
	EXPECT_EQ(setTx.ib_sz, 8);
	EXPECT_EQ(readU32Le(setTx.ob), (static_cast<uint32_t>(CMD_CLK_SET_RATE) << 24) | 1u);
	EXPECT_EQ(readU32Le(setTx.ob + 4), 0u);
	EXPECT_EQ(readS64Le(setTx.ob + 8), 204000000LL);
	EXPECT_EQ(nowHz, 204000000LL);
	EXPECT_EQ(m->clk_rates[1], 204000000LL);

	EXPECT_EQ(tegra_bpmp_clk_set_rate(1u, 306000000LL, nullptr), 0);
	EXPECT_EQ(m->clk_rates[1], 306000000LL);

	const unsigned int txBeforeInvalid = m->tx_count;
	EXPECT_EQ(tegra_bpmp_clk_get_max_id(nullptr), -TEGRA_BPMP_EINVAL);
	EXPECT_EQ(tegra_bpmp_clk_get_rate(1u, nullptr), -TEGRA_BPMP_EINVAL);
	EXPECT_EQ(tegra_bpmp_clk_get_rate(0x01000000u, &rate), -TEGRA_BPMP_EINVAL);
	EXPECT_EQ(tegra_bpmp_clk_set_rate(0x01000000u, 1000000LL, &nowHz), -TEGRA_BPMP_EINVAL);
	EXPECT_EQ(tegra_bpmp_clk_set_rate(1u, -1LL, &nowHz), -TEGRA_BPMP_EINVAL);
	EXPECT_EQ(m->tx_count, txBeforeInvalid);

	m->clk_signed_err = -BPMP_ERANGE;
	EXPECT_EQ(tegra_bpmp_clk_get_rate(1u, &rate), -BPMP_ERANGE);
	EXPECT_EQ(tegra_bpmp_clk_set_rate(1u, 1000000LL, &nowHz), -BPMP_ERANGE);
}

struct Sc7SuspendingCheckState {
	bool ran;
	unsigned int txDelta;
	int latErr;
	int pasrErr;
	int thermAbiErr;
	int thermTempErr;
	int cc3Err;
	int scxErr;
	int sclkErr;
	int maxIdErr;
	int clkGetErr;
	int clkSetErr;
	int emcGetErr;
	int emcSetErr;
};

Sc7SuspendingCheckState gSc7Check;

int verifySuspendingGatingHook(int, const void *, int, void *, int)
{
	const auto *m = tegra_bpmp_mock_get();
	const unsigned int txBefore = m->tx_count;
	tegra_bpmp_emc_latency lat[2] = {};
	int32_t temp = 0;
	uint32_t u32 = 0;
	int64_t rate = 0;
	unsigned int emcKhz = 0;

	gSc7Check.ran = true;
	gSc7Check.latErr = tegra_bpmp_emc_dvfs_latency(lat, 2);
	gSc7Check.pasrErr = tegra_bpmp_set_pasr_mask(0);
	gSc7Check.thermAbiErr = tegra_bpmp_thermal_query_abi(TEGRA_BPMP_THERMAL_CMD_GET_TEMP);
	gSc7Check.thermTempErr = tegra_bpmp_thermal_get_temp(0, &temp);
	gSc7Check.cc3Err = tegra_bpmp_cpu_auto_cc3(0, &u32);
	gSc7Check.scxErr = tegra_bpmp_scx_enable(TEGRA_PM_SC2);
	gSc7Check.sclkErr = tegra_bpmp_sclk_skip_set_rate(408000000u);
	gSc7Check.maxIdErr = tegra_bpmp_clk_get_max_id(&u32);
	gSc7Check.clkGetErr = tegra_bpmp_clk_get_rate(0, &rate);
	gSc7Check.clkSetErr = tegra_bpmp_clk_set_rate(0, 1600000000LL, &rate);
	gSc7Check.emcGetErr = tegra_bpmp_emc_get(&emcKhz);
	gSc7Check.emcSetErr = tegra_bpmp_emc_set(1600000u, &emcKhz);
	gSc7Check.txDelta = m->tx_count - txBefore;
	return 0;
}

TEST_F(TegraBpmpControlTest, Sc7SuspendingAndSuspendedRejectAllControlPlaneCallsWithEbusy)
{
	auto *m = tegra_bpmp_mock_get();
	bootMailbox(1600000);

	std::memset(&gSc7Check, 0, sizeof(gSc7Check));
	m->hook = verifySuspendingGatingHook;
	m->hook_mrq = MRQ_ENABLE_SUSPEND;

	char line[256] = "";
	ASSERT_EQ(tegra_bpmp_sc7_suspend(line, sizeof(line)), 0);
	EXPECT_TRUE(gSc7Check.ran);
	EXPECT_EQ(gSc7Check.txDelta, 0u);
	EXPECT_EQ(gSc7Check.latErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.pasrErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.thermAbiErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.thermTempErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.cc3Err, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.scxErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.sclkErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.maxIdErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.clkGetErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.clkSetErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.emcGetErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(gSc7Check.emcSetErr, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_semaphore(), TEGRA_BPMP_SIGN_OF_LIFE);

	m->hook = nullptr;
	const unsigned int txWhileSuspended = m->tx_count;
	tegra_bpmp_emc_latency lat[2] = {};
	int32_t temp = 0;
	uint32_t u32 = 0;
	int64_t rate = 0;

	EXPECT_EQ(tegra_bpmp_emc_dvfs_latency(lat, 2), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_set_pasr_mask(0), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_thermal_query_abi(TEGRA_BPMP_THERMAL_CMD_GET_TEMP), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_thermal_get_temp(0, &temp), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_thermal_get_num_zones(&u32), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_cpu_auto_cc3(0, &u32), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_scx_enable(TEGRA_PM_SC2), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_sclk_skip_set_rate(408000000u), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_clk_get_max_id(&u32), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_clk_get_rate(0, &rate), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(tegra_bpmp_clk_set_rate(0, 1600000000LL, &rate), -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(m->tx_count, txWhileSuspended);

	ASSERT_EQ(tegra_bpmp_sc7_resume(line, sizeof(line)), 0);
	EXPECT_EQ(tegra_bpmp_clk_get_rate(0, &rate), 0);
	EXPECT_EQ(rate, 1600000000LL);
	EXPECT_EQ(tegra_bpmp_thermal_get_temp(0, &temp), 0);
	EXPECT_EQ(temp, 42500);
}

TEST_F(TegraBpmpControlTest, Sc7SuspendRefusesNonSignOfLifeAndRecoversToReady)
{
	auto *m = tegra_bpmp_mock_get();
	bootMailbox(1600000);
	m->semaphore = 0xAAAAAABAu;

	char line[256] = "";
	EXPECT_EQ(tegra_bpmp_sc7_suspend(line, sizeof(line)), -TEGRA_BPMP_EBUSY);
	EXPECT_NE(std::string(line).find("not all free"), std::string::npos) << line;

	int32_t temp = 0;
	EXPECT_EQ(tegra_bpmp_thermal_get_temp(0, &temp), 0);
}

TEST_F(TegraBpmpControlTest, PasrFullRetainBeforeSc7SuspendPreservesSignOfLife)
{
	const auto *m = tegra_bpmp_mock_get();
	bootMailbox(1600000);

	ASSERT_EQ(tegra_bpmp_set_pasr_mask(0u), 0);
	const unsigned int pasrTx = m->tx_count - 1;
	char line[256] = "";
	ASSERT_EQ(tegra_bpmp_sc7_suspend(line, sizeof(line)), 0);

	EXPECT_EQ(m->pasr_calls, 1u);
	EXPECT_EQ(m->last_pasr_mask, 0u);
	EXPECT_EQ(txAt(m, pasrTx).mrq, MRQ_PASR_MASK);
	EXPECT_EQ(tegra_bpmp_semaphore(), TEGRA_BPMP_SIGN_OF_LIFE);
}

TEST_F(TegraBpmpControlTest, MailboxInitFailureCachesErrorAndBlocksControlPlaneCalls)
{
	auto *m = tegra_bpmp_mock_get();
	m->mail_init_err = -TEGRA_BPMP_ENODEV;

	char line[256] = "";
	EXPECT_EQ(tegra_bpmp_emc_boot(0, line, sizeof(line)), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(tegra_bpmp_abi_mask(), 0u);

	int32_t temp = 0;
	EXPECT_EQ(tegra_bpmp_thermal_get_temp(0, &temp), -TEGRA_BPMP_ENODEV);
	EXPECT_EQ(m->tx_count, 0u);
}

TEST_F(TegraBpmpControlTest, QueryAbiTransportErrorOnOneMrqDoesNotPoisonOthers)
{
	auto *m = tegra_bpmp_mock_get();
	m->abi_transport_err_mrq = MRQ_CPU_AUTO_CC3;
	m->abi_transport_err = -TEGRA_BPMP_EINVAL;

	bootMailbox(0);
	EXPECT_FALSE(tegra_bpmp_mrq_supported(MRQ_CPU_AUTO_CC3));
	EXPECT_TRUE(tegra_bpmp_mrq_supported(MRQ_EMC_DVFS_LATENCY));

	uint32_t cc3 = 0;
	const unsigned int txBefore = m->tx_count;
	EXPECT_EQ(tegra_bpmp_cpu_auto_cc3(0u, &cc3), -TEGRA_BPMP_ENOSYS);
	EXPECT_EQ(m->tx_count, txBefore);

	tegra_bpmp_emc_latency lat[4] = {};
	EXPECT_EQ(tegra_bpmp_emc_dvfs_latency(lat, 4), 3);
}

struct ConcurrentDrainSync {
	std::mutex mtx;
	std::condition_variable cv;
	bool inFlight = false;
	bool release = false;
};

ConcurrentDrainSync *gDrainSync = nullptr;

int holdClkSetHook(int, const void *ob_data, int ob_sz, void *, int)
{
	if (!ob_data || ob_sz < 4 || !gDrainSync)
		return 0;
	const uint32_t cmd = readU32Le(static_cast<const uint8_t *>(ob_data)) >> 24;
	if (cmd != CMD_CLK_SET_RATE)
		return 0;
	std::unique_lock<std::mutex> lock(gDrainSync->mtx);
	if (gDrainSync->inFlight)
		return 0;
	gDrainSync->inFlight = true;
	gDrainSync->cv.notify_all();
	gDrainSync->cv.wait(lock, [] {
		return gDrainSync->release;
	});
	return 0;
}

TEST_F(TegraBpmpControlTest, Sc7SuspendDrainsInFlightClkSetAndRejectsQueuedWaiterWithEbusy)
{
	auto *m = tegra_bpmp_mock_get();
	bootMailbox(1600000);

	ConcurrentDrainSync sync;
	gDrainSync = &sync;
	m->hook = holdClkSetHook;
	m->hook_mrq = MRQ_CLK;

	int64_t t1After = 0;
	int t1Err = -1;
	std::thread t1([&] {
		t1Err = tegra_bpmp_clk_set_rate(1u, 250000000LL, &t1After);
	});

	{
		std::unique_lock<std::mutex> lock(sync.mtx);
		sync.cv.wait(lock, [&] {
			return sync.inFlight;
		});
	}

	std::atomic<bool> t2Done{false};
	int64_t t2After = 0;
	int t2Err = 0;
	std::thread t2([&] {
		t2Err = tegra_bpmp_clk_set_rate(1u, 300000000LL, &t2After);
		t2Done.store(true, std::memory_order_release);
	});

	std::atomic<bool> suspendDone{false};
	int suspendErr = -1;
	char line[256] = "";
	std::thread t3([&] {
		suspendErr = tegra_bpmp_sc7_suspend(line, sizeof(line));
		suspendDone.store(true, std::memory_order_release);
	});

	while (!t2Done.load(std::memory_order_acquire))
		std::this_thread::yield();

	EXPECT_FALSE(suspendDone.load(std::memory_order_acquire));
	EXPECT_EQ(m->suspend_calls, 0u);

	{
		const std::lock_guard<std::mutex> lock(sync.mtx);
		sync.release = true;
		sync.cv.notify_all();
	}

	t1.join();
	t2.join();
	t3.join();
	m->hook = nullptr;
	gDrainSync = nullptr;

	EXPECT_EQ(t1Err, 0);
	EXPECT_EQ(t1After, 250000000LL);
	EXPECT_EQ(t2Err, -TEGRA_BPMP_EBUSY);
	EXPECT_EQ(suspendErr, 0);
	EXPECT_EQ(m->suspend_calls, 1u);
	EXPECT_EQ(tegra_bpmp_semaphore(), TEGRA_BPMP_SIGN_OF_LIFE);
}

TEST(TegraBpmpSourceGuards, InterruptDrivenOnlyAndSafeFullRetainPasr)
{
	const std::string bpmp = switch_ios::test::SourceText("../TegraBPMP.c");
	const std::string ctrl = switch_ios::test::SourceText("../TegraBPMPControl.c");
	const std::string suspend =
		switch_ios::test::SourceText("../../SwitchSuspend/SwitchSuspend.cpp");
	const std::string emc = switch_ios::test::SourceText("../../SwitchPower/SwitchEMC.cpp");

	EXPECT_EQ(bpmp.find("tegra_bpmp_send_receive_atomic"), std::string::npos);
	EXPECT_EQ(ctrl.find("tegra_bpmp_send_receive_atomic"), std::string::npos);
	EXPECT_NE(suspend.find("tegra_bpmp_set_pasr_mask(0)"), std::string::npos);
	EXPECT_NE(emc.find("tegra_bpmp_emc_dvfs_latency("), std::string::npos);
}

}  // namespace
