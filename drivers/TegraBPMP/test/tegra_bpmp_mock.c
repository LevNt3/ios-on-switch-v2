/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <pthread.h>
#include <stdarg.h>
#include <string.h>
#include <linux/kernel.h>
#include <linux/of_address.h>
#include <soc/tegra/bpmp_abi.h>
#include <soc/tegra/bpmp_t210_abi.h>
#include <soc/tegra/tegra_bpmp.h>
#include "bpmp.h"
#include "TegraI2C/TegraI2C.h"
#include "TegraBPMP/TegraBPMP.h"
#include "TegraBPMP/TegraBPMPInternal.h"
#include "tegra_bpmp_mock.h"

const struct mail_ops t210_mail_ops = {0};

static struct tegra_bpmp_mock_state mock_state;
static pthread_mutex_t mock_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mock_cond = PTHREAD_COND_INITIALIZER;

static uint32_t mock_mrq_cap(uint32_t mrq)
{
	switch (mrq) {
	case MRQ_QUERY_FW_TAG:
		return TEGRA_BPMP_CAP_QUERY_FW_TAG;
	case MRQ_CLK:
		return TEGRA_BPMP_CAP_CLK;
	case MRQ_EMC_DVFS_TABLE:
		return TEGRA_BPMP_CAP_EMC_DVFS_TABLE;
	case MRQ_EMC_DVFS_LATENCY:
		return TEGRA_BPMP_CAP_EMC_DVFS_LATENCY;
	case MRQ_PASR_MASK:
		return TEGRA_BPMP_CAP_PASR_MASK;
	case MRQ_THERMAL:
		return TEGRA_BPMP_CAP_THERMAL;
	case MRQ_CPU_AUTO_CC3:
		return TEGRA_BPMP_CAP_CPU_AUTO_CC3;
	case MRQ_SCX_ENABLE:
		return TEGRA_BPMP_CAP_SCX_ENABLE;
	case MRQ_SCLK_SKIP_SET_RATE:
		return TEGRA_BPMP_CAP_SCLK_SKIP_SET_RATE;
	case MRQ_ENABLE_SUSPEND:
		return TEGRA_BPMP_CAP_ENABLE_SUSPEND;
	default:
		return 0;
	}
}

struct tegra_bpmp_mock_state *tegra_bpmp_mock_get(void)
{
	return &mock_state;
}

void tegra_bpmp_mock_reset(void)
{
	tegra_bpmp_test_reset();
	memset(&mock_state, 0, sizeof(mock_state));
	mock_state.semaphore = TEGRA_BPMP_SIGN_OF_LIFE;
	mock_state.abi_supported_mask =
		TEGRA_BPMP_CAP_QUERY_FW_TAG | TEGRA_BPMP_CAP_CLK | TEGRA_BPMP_CAP_EMC_DVFS_TABLE |
		TEGRA_BPMP_CAP_EMC_DVFS_LATENCY | TEGRA_BPMP_CAP_PASR_MASK |
		TEGRA_BPMP_CAP_THERMAL | TEGRA_BPMP_CAP_CPU_AUTO_CC3 | TEGRA_BPMP_CAP_SCX_ENABLE |
		TEGRA_BPMP_CAP_SCLK_SKIP_SET_RATE | TEGRA_BPMP_CAP_ENABLE_SUSPEND;
	mock_state.abi_transport_err_mrq = ~0u;
	memcpy(mock_state.fw_tag, "t210b01-mock-fw", 16);
	mock_state.emc_table_count = 4;
	mock_state.emc_table_khz[0] = 204000;
	mock_state.emc_table_khz[1] = 1331200;
	mock_state.emc_table_khz[2] = 1600000;
	mock_state.emc_table_khz[3] = 2133000;
	mock_state.clk_rates[0] = 204000000LL;
	mock_state.clk_rates[1] = 408000000LL;
	mock_state.max_clk_id = 5;
	mock_state.latency_count = 3;
	mock_state.latency_freq[0] = 204000;
	mock_state.latency_ns[0] = 65000;
	mock_state.latency_freq[1] = 1600000;
	mock_state.latency_ns[1] = 140000;
	mock_state.latency_freq[2] = 2133000;
	mock_state.latency_ns[2] = 210000;
	mock_state.thermal_temp_mc = 42500;
	mock_state.thermal_num_zones = 4;
	mock_state.cc3_config =
		TEGRA_BPMP_AUTO_CC3_ALLOWED | (0x3cu << TEGRA_BPMP_AUTO_CC3_NDIV_SHIFT);
	mock_state.pmic_sd0 = 0x24;
	mock_state.hook_mrq = -1;
}

void switch_linux_log(const char *fmt, ...)
{
	(void)fmt;
}

void *switch_linux_mutex_of(void **slot)
{
	if (!*slot)
		*slot = &mock_mutex;
	return *slot;
}

void switch_linux_mutex_lock(void *mutex)
{
	pthread_mutex_lock((pthread_mutex_t *)mutex);
}

void switch_linux_mutex_unlock(void *mutex)
{
	pthread_mutex_unlock((pthread_mutex_t *)mutex);
}

bool switch_linux_mutex_sleep(void *mutex, const void *event, uint64_t deadline_ns)
{
	(void)event;
	(void)deadline_ns;
	pthread_cond_wait(&mock_cond, (pthread_mutex_t *)mutex);
	return true;
}

void switch_linux_wakeup(const void *event)
{
	(void)event;
	pthread_cond_broadcast(&mock_cond);
}

int bpmp_mail_init(const struct channel_cfg *cfg, const struct mail_ops *ops,
		   struct device_node *of_node)
{
	(void)cfg;
	(void)ops;
	(void)of_node;
	return mock_state.mail_init_err;
}

void bpxnu_doorbells_start(void)
{
	mock_state.doorbell_starts++;
}

int tegra_bpmp_suspend(void)
{
	mock_state.suspend_calls++;
	return mock_state.suspend_err;
}

void tegra_bpmp_resume(void)
{
	mock_state.resume_calls++;
}

u32 tegra_bpmp_semaphore(void)
{
	return mock_state.semaphore;
}

int tegra_i2c_init(unsigned int bus)
{
	(void)bus;
	return mock_state.i2c_err;
}

int tegra_i2c_read(unsigned int bus, uint8_t addr, uint8_t reg, void *buf, size_t len)
{
	(void)bus;
	(void)addr;
	(void)reg;
	if (mock_state.i2c_err)
		return mock_state.i2c_err;
	if (buf && len >= 1)
		*(uint8_t *)buf = mock_state.pmic_sd0;
	return 0;
}

static int handle_clk(const void *ob_data, int ob_sz, void *ib_data, int ib_sz)
{
	uint32_t cmd_and_id = 0;
	uint32_t cmd = 0;
	uint32_t clk_id = 0;

	if (!ob_data || ob_sz < 4)
		return -EINVAL;
	if (mock_state.clk_err)
		return mock_state.clk_err;
	memcpy(&cmd_and_id, ob_data, sizeof(cmd_and_id));
	cmd = cmd_and_id >> 24;
	clk_id = cmd_and_id & 0x00ffffffu;
	if (cmd == CMD_CLK_GET_MAX_CLK_ID) {
		struct cmd_clk_get_max_clk_id_response resp = {.max_id = mock_state.max_clk_id};

		if (!ib_data || ib_sz < (int)sizeof(resp))
			return -EINVAL;
		memcpy(ib_data, &resp, sizeof(resp));
		return 0;
	}
	if (clk_id >= TEGRA_BPMP_MOCK_MAX_CLKS)
		return -EINVAL;
	if (cmd == CMD_CLK_GET_ALL_INFO) {
		struct cmd_clk_get_all_info_response info;

		memset(&info, 0, sizeof(info));
		if (clk_id == 0) {
			memcpy(info.name, "emc", 4);
		} else {
			memcpy(info.name, "clk", 4);
		}
		memcpy(ib_data, &info, sizeof(info));
		return 0;
	}
	if (cmd == CMD_CLK_ENABLE || cmd == CMD_CLK_DISABLE)
		return 0;
	if (cmd == CMD_CLK_GET_RATE) {
		int64_t rate = mock_state.clk_signed_err ? mock_state.clk_signed_err
							 : mock_state.clk_rates[clk_id];

		memcpy(ib_data, &rate, sizeof(rate));
		return 0;
	}
	if (cmd == CMD_CLK_ROUND_RATE || cmd == CMD_CLK_SET_RATE) {
		struct cmd_clk_set_rate_request req;
		int64_t reply = 0;

		if (ob_sz < 4 + (int)sizeof(req))
			return -EINVAL;
		memcpy(&req, (const uint8_t *)ob_data + 4, sizeof(req));
		if (mock_state.clk_signed_err) {
			reply = mock_state.clk_signed_err;
		} else {
			if (cmd == CMD_CLK_SET_RATE)
				mock_state.clk_rates[clk_id] = req.rate;
			reply = req.rate;
		}
		memcpy(ib_data, &reply, sizeof(reply));
		return 0;
	}
	return -EINVAL;
}

static int handle_thermal(const void *ob_data, int ob_sz, void *ib_data, int ib_sz)
{
	struct mrq_thermal_host_to_bpmp_request req;
	union mrq_thermal_bpmp_to_host_response resp;

	if (!ob_data || ob_sz != (int)sizeof(req))
		return -EINVAL;
	memcpy(&req, ob_data, sizeof(req));
	mock_state.last_thermal_cmd = req.type;
	if (mock_state.thermal_err)
		return mock_state.thermal_err;
	memset(&resp, 0, sizeof(resp));
	if (req.type == CMD_THERMAL_QUERY_ABI) {
		mock_state.last_thermal_arg = req.query_abi.type;
		return 0;
	}
	if (req.type == CMD_THERMAL_GET_TEMP) {
		mock_state.last_thermal_arg = req.get_temp.zone;
		if (!ib_data || ib_sz < (int)sizeof(resp))
			return -EINVAL;
		resp.get_temp.temp = mock_state.thermal_temp_mc;
		memcpy(ib_data, &resp, sizeof(resp));
		return 0;
	}
	if (req.type == CMD_THERMAL_GET_NUM_ZONES) {
		if (!ib_data || ib_sz < (int)sizeof(resp))
			return -EINVAL;
		resp.get_num_zones.num = mock_state.thermal_num_zones;
		memcpy(ib_data, &resp, sizeof(resp));
		return 0;
	}
	return -EINVAL;
}

static int handle_query_abi(const void *ob_data, int ob_sz, void *ib_data, int ib_sz)
{
	struct mrq_query_abi_request req;
	struct mrq_query_abi_response resp;
	uint32_t cap = 0;

	if (!ob_data || ob_sz != (int)sizeof(req) || !ib_data || ib_sz != (int)sizeof(resp))
		return -EINVAL;
	mock_state.query_abi_calls++;
	memcpy(&req, ob_data, sizeof(req));
	if (req.mrq == mock_state.abi_transport_err_mrq)
		return mock_state.abi_transport_err;
	cap = mock_mrq_cap(req.mrq);
	resp.status = (cap && (mock_state.abi_supported_mask & cap)) ? 0 : -BPMP_ENODEV;
	memcpy(ib_data, &resp, sizeof(resp));
	return 0;
}

static int handle_emc_latency(void *ib_data, int ib_sz)
{
	struct mrq_emc_dvfs_latency_response resp;
	unsigned int i = 0;

	if (mock_state.latency_err)
		return mock_state.latency_err;
	if (!ib_data || ib_sz != (int)sizeof(resp))
		return -EINVAL;
	memset(&resp, 0, sizeof(resp));
	resp.num_pairs = mock_state.latency_count;
	for (i = 0; i < mock_state.latency_count && i < EMC_DVFS_LATENCY_MAX_SIZE; i++) {
		resp.pairs[i].freq = mock_state.latency_freq[i];
		resp.pairs[i].latency = mock_state.latency_ns[i];
	}
	memcpy(ib_data, &resp, sizeof(resp));
	return 0;
}

static int handle_emc_table(void *ib_data, int ib_sz)
{
	struct mrq_emc_dvfs_table_response resp;
	unsigned int i = 0;

	if (!ib_data || ib_sz != (int)sizeof(resp))
		return -EINVAL;
	memset(&resp, 0, sizeof(resp));
	resp.num_pairs = mock_state.emc_table_count;
	for (i = 0; i < mock_state.emc_table_count && i < EMC_DVFS_TABLE_MAX_SIZE; i++) {
		resp.pairs[i].freq = mock_state.emc_table_khz[i];
		resp.pairs[i].mv = 1100;
	}
	memcpy(ib_data, &resp, sizeof(resp));
	return 0;
}

static int handle_simple_u32(int mrq, const void *ob_data, int ob_sz)
{
	uint32_t value = 0;

	if (!ob_data || ob_sz != (int)sizeof(value))
		return -EINVAL;
	memcpy(&value, ob_data, sizeof(value));
	if (mrq == MRQ_PASR_MASK) {
		mock_state.pasr_calls++;
		mock_state.last_pasr_mask = value;
		return mock_state.pasr_err;
	}
	if (mrq == MRQ_SCX_ENABLE) {
		mock_state.last_scx_state = value;
		return mock_state.scx_err;
	}
	mock_state.last_sclk_skip_hz = value;
	return mock_state.sclk_skip_err;
}

int tegra_bpmp_send_receive(int mrq, void *ob_data, int ob_sz, void *ib_data, int ib_sz)
{
	if (mock_state.tx_count < TEGRA_BPMP_MOCK_MAX_LOG) {
		struct tegra_bpmp_mock_tx *slot = &mock_state.tx_log[mock_state.tx_count];

		slot->mrq = mrq;
		slot->ob_sz = ob_sz;
		slot->ib_sz = ib_sz;
		memset(slot->ob, 0, sizeof(slot->ob));
		if (ob_data && ob_sz > 0) {
			const size_t n =
				(size_t)ob_sz < sizeof(slot->ob) ? (size_t)ob_sz : sizeof(slot->ob);
			memcpy(slot->ob, ob_data, n);
		}
	}
	mock_state.tx_count++;

	if (mock_state.hook && (mock_state.hook_mrq < 0 || mock_state.hook_mrq == mrq)) {
		const int hook_err = mock_state.hook(mrq, ob_data, ob_sz, ib_data, ib_sz);

		if (hook_err)
			return hook_err;
	}

	switch (mrq) {
	case MRQ_PING: {
		struct mrq_ping_request req;
		struct mrq_ping_response resp;

		if (mock_state.ping_err)
			return mock_state.ping_err;
		if (!ob_data || ob_sz != (int)sizeof(req) || !ib_data || ib_sz != (int)sizeof(resp))
			return -EINVAL;
		memcpy(&req, ob_data, sizeof(req));
		resp.reply = req.challenge << 1;
		memcpy(ib_data, &resp, sizeof(resp));
		return 0;
	}
	case MRQ_QUERY_ABI:
		return handle_query_abi(ob_data, ob_sz, ib_data, ib_sz);
	case MRQ_QUERY_FW_TAG:
		if (!ib_data || ib_sz < (int)sizeof(struct mrq_query_fw_tag_response))
			return -EINVAL;
		memcpy(ib_data, mock_state.fw_tag, sizeof(struct mrq_query_fw_tag_response));
		return 0;
	case MRQ_EMC_DVFS_TABLE:
		return handle_emc_table(ib_data, ib_sz);
	case MRQ_EMC_DVFS_LATENCY:
		return handle_emc_latency(ib_data, ib_sz);
	case MRQ_CLK:
		return handle_clk(ob_data, ob_sz, ib_data, ib_sz);
	case MRQ_PASR_MASK:
	case MRQ_SCX_ENABLE:
	case MRQ_SCLK_SKIP_SET_RATE:
		return handle_simple_u32(mrq, ob_data, ob_sz);
	case MRQ_THERMAL:
		return handle_thermal(ob_data, ob_sz, ib_data, ib_sz);
	case MRQ_CPU_AUTO_CC3: {
		struct mrq_cpu_auto_cc3_request req;
		struct mrq_cpu_auto_cc3_response resp = {.auto_cc3_config = mock_state.cc3_config};

		if (!ob_data || ob_sz != (int)sizeof(req) || !ib_data || ib_sz != (int)sizeof(resp))
			return -EINVAL;
		memcpy(&req, ob_data, sizeof(req));
		mock_state.last_cc3_cluster = req.cluster_id;
		if (mock_state.cc3_err)
			return mock_state.cc3_err;
		memcpy(ib_data, &resp, sizeof(resp));
		return 0;
	}
	case MRQ_ENABLE_SUSPEND:
		return 0;
	default:
		return -ENOSYS;
	}
}
