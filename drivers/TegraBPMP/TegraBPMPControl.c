/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <linux/kernel.h>
#include <soc/tegra/bpmp_abi.h>
#include <soc/tegra/bpmp_t210_abi.h>
#include <soc/tegra/tegra_bpmp.h>
#include "TegraBPMP.h"
#include "TegraBPMPInternal.h"

int tegra_bpmp_emc_dvfs_latency(struct tegra_bpmp_emc_latency *pairs, unsigned int max)
{
	struct mrq_emc_dvfs_latency_response table;
	unsigned int i = 0;
	unsigned int n = 0;
	int err = 0;

	if (!pairs || !max)
		return -EINVAL;
	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_EMC_DVFS_LATENCY, NULL, 0);
	if (err)
		return err;
	memset(&table, 0, sizeof(table));
	err = tegra_bpmp_send_receive(MRQ_EMC_DVFS_LATENCY, NULL, 0, &table, sizeof(table));
	if (!err && (table.num_pairs == 0 || table.num_pairs > EMC_DVFS_LATENCY_MAX_SIZE))
		err = -EINVAL;
	if (!err) {
		for (i = 0; i < table.num_pairs && n < max; i++) {
			pairs[n].freq_khz = table.pairs[i].freq;
			pairs[n].latency_ns = table.pairs[i].latency;
			n++;
		}
	}
	bpmp_end_request(false);
	return err ? err : (int)n;
}

int tegra_bpmp_set_pasr_mask(uint32_t mask)
{
	uint32_t payload = mask;
	int err = 0;

	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_PASR_MASK, NULL, 0);
	if (err)
		return err;
	err = tegra_bpmp_send_receive(MRQ_PASR_MASK, &payload, sizeof(payload), NULL, 0);
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_thermal_query_abi(uint32_t cmd)
{
	struct mrq_thermal_host_to_bpmp_request req;
	int err = 0;

	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_THERMAL, NULL, 0);
	if (err)
		return err;
	memset(&req, 0, sizeof(req));
	req.type = CMD_THERMAL_QUERY_ABI;
	req.query_abi.type = cmd;
	err = tegra_bpmp_send_receive(MRQ_THERMAL, &req, sizeof(req), NULL, 0);
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_thermal_get_temp(uint32_t zone, int32_t *millic)
{
	struct mrq_thermal_host_to_bpmp_request req;
	union mrq_thermal_bpmp_to_host_response reply;
	int err = 0;

	if (!millic)
		return -EINVAL;
	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_THERMAL, NULL, 0);
	if (err)
		return err;
	memset(&req, 0, sizeof(req));
	memset(&reply, 0, sizeof(reply));
	req.type = CMD_THERMAL_GET_TEMP;
	req.get_temp.zone = zone;
	err = tegra_bpmp_send_receive(MRQ_THERMAL, &req, sizeof(req), &reply, sizeof(reply));
	if (!err)
		*millic = reply.get_temp.temp;
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_thermal_get_num_zones(uint32_t *num_zones)
{
	struct mrq_thermal_host_to_bpmp_request req;
	union mrq_thermal_bpmp_to_host_response reply;
	int err = 0;

	if (!num_zones)
		return -EINVAL;
	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_THERMAL, NULL, 0);
	if (err)
		return err;
	memset(&req, 0, sizeof(req));
	memset(&reply, 0, sizeof(reply));
	req.type = CMD_THERMAL_GET_NUM_ZONES;
	err = tegra_bpmp_send_receive(MRQ_THERMAL, &req, sizeof(req), &reply, sizeof(reply));
	if (!err)
		*num_zones = reply.get_num_zones.num;
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_cpu_auto_cc3(uint32_t cluster_id, uint32_t *auto_cc3_config)
{
	struct mrq_cpu_auto_cc3_request req = {.cluster_id = cluster_id};
	struct mrq_cpu_auto_cc3_response reply = {.auto_cc3_config = 0};
	int err = 0;

	if (!auto_cc3_config)
		return -EINVAL;
	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_CPU_AUTO_CC3, NULL, 0);
	if (err)
		return err;
	err = tegra_bpmp_send_receive(MRQ_CPU_AUTO_CC3, &req, sizeof(req), &reply, sizeof(reply));
	if (!err)
		*auto_cc3_config = reply.auto_cc3_config;
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_scx_enable(uint32_t pm_state)
{
	uint32_t payload = pm_state;
	int err = 0;

	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_SCX_ENABLE, NULL, 0);
	if (err)
		return err;
	err = tegra_bpmp_send_receive(MRQ_SCX_ENABLE, &payload, sizeof(payload), NULL, 0);
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_sclk_skip_set_rate(uint32_t rate_hz)
{
	uint32_t payload = rate_hz;
	int err = 0;

	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_SCLK_SKIP_SET_RATE, NULL, 0);
	if (err)
		return err;
	err = tegra_bpmp_send_receive(MRQ_SCLK_SKIP_SET_RATE, &payload, sizeof(payload), NULL, 0);
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_clk_get_max_id(uint32_t *max_id)
{
	struct cmd_clk_get_max_clk_id_response reply = {.max_id = 0};
	int err = 0;

	if (!max_id)
		return -EINVAL;
	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_CLK, NULL, 0);
	if (err)
		return err;
	err = bpmp_clk_call(0, CMD_CLK_GET_MAX_CLK_ID, NULL, 0, &reply, sizeof(reply));
	if (!err)
		*max_id = reply.max_id;
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_clk_get_rate(uint32_t clk_id, int64_t *rate_hz)
{
	int64_t rate = 0;
	int err = 0;

	if (!rate_hz || clk_id > TEGRA_BPMP_CLK_ID_MAX)
		return -EINVAL;
	err = bpmp_begin_request(false, false, TEGRA_BPMP_CAP_CLK, NULL, 0);
	if (err)
		return err;
	err = bpmp_clk_get_rate(clk_id, &rate);
	if (!err)
		*rate_hz = rate;
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_clk_set_rate(uint32_t clk_id, int64_t rate_hz, int64_t *now_hz)
{
	int64_t after = 0;
	int err = 0;

	if (clk_id > TEGRA_BPMP_CLK_ID_MAX || rate_hz < 0)
		return -EINVAL;
	err = bpmp_begin_request(false, true, TEGRA_BPMP_CAP_CLK, NULL, 0);
	if (err)
		return err;
	err = bpmp_clk_rate(clk_id, CMD_CLK_SET_RATE, rate_hz, &after);
	if (!err && now_hz)
		*now_hz = after;
	bpmp_end_request(true);
	return err;
}
