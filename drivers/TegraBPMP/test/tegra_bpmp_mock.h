/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef TEGRA_BPMP_MOCK_H
#define TEGRA_BPMP_MOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TEGRA_BPMP_MOCK_MAX_LOG 64u
#define TEGRA_BPMP_MOCK_MAX_BYTES 120u
#define TEGRA_BPMP_MOCK_MAX_CLKS 16u

struct tegra_bpmp_mock_tx {
	int mrq;
	int ob_sz;
	int ib_sz;
	uint8_t ob[TEGRA_BPMP_MOCK_MAX_BYTES];
};

typedef int (*tegra_bpmp_mock_hook)(int mrq, const void *ob_data, int ob_sz, void *ib_data,
				    int ib_sz);

struct tegra_bpmp_mock_state {
	int mail_init_err;
	int ping_err;
	int suspend_err;
	uint32_t semaphore;
	uint32_t abi_supported_mask;
	uint32_t abi_transport_err_mrq;
	int abi_transport_err;
	char fw_tag[32];

	uint32_t emc_table_khz[14];
	unsigned int emc_table_count;
	int64_t clk_rates[TEGRA_BPMP_MOCK_MAX_CLKS];
	uint32_t max_clk_id;
	int clk_err;
	int64_t clk_signed_err;

	uint32_t latency_freq[14];
	uint32_t latency_ns[14];
	uint32_t latency_count;
	int latency_err;

	int pasr_err;
	uint32_t last_pasr_mask;
	unsigned int pasr_calls;

	int thermal_err;
	int32_t thermal_temp_mc;
	uint32_t thermal_num_zones;
	uint32_t last_thermal_cmd;
	uint32_t last_thermal_arg;

	int cc3_err;
	uint32_t cc3_config;
	uint32_t last_cc3_cluster;

	int scx_err;
	uint32_t last_scx_state;

	int sclk_skip_err;
	uint32_t last_sclk_skip_hz;

	uint8_t pmic_sd0;
	int i2c_err;

	unsigned int query_abi_calls;
	unsigned int doorbell_starts;
	unsigned int suspend_calls;
	unsigned int resume_calls;
	unsigned int tx_count;
	struct tegra_bpmp_mock_tx tx_log[TEGRA_BPMP_MOCK_MAX_LOG];

	tegra_bpmp_mock_hook hook;
	int hook_mrq;
};

struct tegra_bpmp_mock_state *tegra_bpmp_mock_get(void);
void tegra_bpmp_mock_reset(void);

#ifdef __cplusplus
}
#endif
#endif
