/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * The EMC (DRAM) clock of the Switch OLED (T210B01), set the way switchroot's L4T kernel sets it: by asking the BPMP
 * firmware over the vendored L4T mailbox (linux/drivers/firmware/tegra).
 *
 * Who owns EMC on T210B01. hekate's launch_l4t() (bootloader/l4t/l4t.c) loads bpmpfw_b01.bin + mtc_tbl_b01.bin into
 * the BPMP carveout at 0xFFE00000 (SECFW_BASE), copies the three MTC tables of this console's DRAM (fuse DRAM id ->
 * mtc_table_idx_t210b01) into the firmware's DTB, sets CC_INIT_OP = OP_TRAIN and a 100 ms periodic-training period,
 * adds a fourth table at the DRAM's rated 1866 or 2133 MHz through Arachne when the ini sets no ram_oc
 * (_l4t_bpmpfw_b01_config), and finally jumps into the firmware on the BPMP itself. switchroot ATF keeps it running on
 * T210B01 (plat_late_platform_setup powers the BPMP off only with an sc7entry-fw, which hekate passes on T210 only),
 * and our loader keeps 0xFFD00000 up to 4 GiB out of XNU's RAM (build_native_loader.py 'secure-low-tail'). The
 * firmware trains every table itself and performs every EMC clock change and the periodic retraining, so the CPU
 * must never touch the EMC clock behind its back. L4T asks it: the T210B01 EMC clock is BPMP clock 0
 * (l4t-hardware-soc-t210 tegra210b01-soc-base.dtsi: bpmp_car "nvidia,tegra-bpmp-staged-clks", bpmp-emc clocks =
 * <&bpmp_car 0>; clk-tegra-bpmp.c tegra_bpmp_of_clk_init registers it as "emc"), and clk_set_rate() on it is
 * clk-nv-bpmp.c clk_bpmp_set_rate(): MRQ_CLK with BPMP_CLK_CMD(MRQ_CLK_SET_RATE, 0) and the rate in Hz.
 *
 * The sequence, each step as L4T does it:
 *   1. bpmp_mail_init(t210_chcfg, t210_mail_ops), as nv_bpmp.c bpmp_init(): per-CPU atomic channels 0-3, thread
 *      channels 4-7, inbound 8-11 (nv_bpmp.c t210_chcfg). mail_t210.c's connect maps the atomics block 0x70016000 and
 *      the arbitration semaphore 0x60001000 (tegra210-soc-base.dtsi bpmp reg), requires the firmware's handshake
 *      (semaphore status non-zero) and reads each channel's shared area from the atomics. Then the four inbound
 *      doorbells are claimed (shim/xnu_glue.cpp).
 *   2. MRQ_PING. nv_bpmp.c pings on a per-CPU atomic channel with interrupts off, busy-waiting for the answer; here
 *      it goes on a thread channel (tegra_bpmp_send_receive), which sleeps until the doorbell interrupt: same MRQ,
 *      same payload, no polling.
 *   3. MRQ_QUERY_ABI(MRQ_QUERY_FW_TAG), then MRQ_QUERY_FW_TAG: the firmware tag, for the log (nv_bpmp.c
 *      bpmp_get_fwtag; its fallback MRQ_QUERY_TAG needs a DMA buffer and is skipped).
 *   4. MRQ_EMC_DVFS_TABLE (tegra210-emc.c tegra210_bpmp_emc_table_get): the firmware's <kHz, mV> pairs; the rate
 *      asked for must be one of them. Their mV is not what the core rail needs. It is each MTC table's min_volt
 *      (hekate copies mtc_tbl_b01.bin into the firmware's DTB, l4t.c:756-763; rate_khz and min_volt sit at 0x40 and
 *      0x44, minerva mtc_table.h), and mtc_tbl_b01.bin (hekate 6.5.4) holds 1100 mV in every row of every DRAM, the
 *      204 MHz row the console boots at 1050 mV included: a placeholder. L4T does not gate on it on T210B01: its core
 *      DVFS builds the "emc" row from emcb01_dvb_dvfs_table (tegra210-dvfs.c:2212-2216; tegra210_predict_emc_rate,
 *      the firmware's mV, is only the fallback without a DVB table), and 1100 mV is above L4T's T210B01 VDD_CORE
 *      ceiling anyway (tegra210-dvfs.c get_coreb01_sku_max_mv: 1050, 1025 or 1000 mV by process). So the rail is
 *      checked against emc_core_mv below (675 mV for 1600 MHz) and never changed: hekate leaves VDD_CORE (MAX77620
 *      SD0) at 1050 mV on T210B01 (bdk/soc/hw_init.c:356).
 *   5. MRQ_CLK on clock 0: GET_ALL_INFO (it must be "emc"), GET_RATE, ENABLE (tegra210_clock_apply_init_table's
 *      clk_prepare_enable(emc)), ROUND_RATE then SET_RATE (clk_bpmp_determine_rate + clk_bpmp_set_rate), GET_RATE.
 *
 * SwitchPMIC.cpp asks for 1600 MHz. 1600 MHz is the
 * highest of hekate's stock MTC tables (mtc_tbl_b01.bin has 204, 1331.2 and 1600 MHz for every DRAM; l4t.c
 * DRAM_T210B01_TBL_MAX_FREQ 1600000) and the last stock row of emcb01_dvb_dvfs_table before "Custom". The Arachne
 * rated-speed table (1866 or 2133 MHz, l4t.c:765-801) shows up in the logged list when the firmware has it.
 */
#include <linux/kernel.h>
#include <linux/of_address.h>
#include <soc/tegra/bpmp_abi.h>
#include <soc/tegra/bpmp_t210_abi.h>
#include <soc/tegra/tegra_bpmp.h>
#include "bpmp.h"
#include "TegraI2C/TegraI2C.h"
#include "TegraBPMP.h"
#include "TegraBPMPInternal.h"

static const struct channel_cfg t210_chcfg = {
	.channel_mask = 0xfff,
	.per_cpu_ch_0 = 0,
	.per_cpu_ch_cnt = 4,
	.thread_ch_0 = 4,
	.thread_ch_cnt = 4,
	.ib_ch_0 = 8,
	.ib_ch_cnt = 4,
};

static struct device_node bpmp_node = {
	.full_name = "/bpmp",
	.reg = {{0x70016000, 0x2000}, {0x60001000, 0x1000}},
	.nreg = 2,
};

#define EMC_CLOCK 0
#define PMIC_BUS 5
#define MAX77620 0x3c
#define MAX77620_REG_SD0 0x16 /* VDD_CORE: 600 mV + 12.5 mV * bits 6:0 (hekate max7762x.c "sd0") */

/*
 * The VDD_CORE L4T requires for an EMC rate on T210B01: emcb01_dvb_dvfs_table (switch-l4t-kernel-4.9
 * drivers/soc/tegra/tegra210b01-core-dvfs.c:237-262; NVIDIA's rows up to 1600 MHz, CTCaer's above), process 0
 * column, the highest of the three, so the process fuse need not be read. A rate between rows needs the next row up
 * (tegra210-dvfs.c dvb_predict_rate).
 */
static const struct {
	unsigned int khz, mv;
} emc_core_mv[] = {
	{1065600, 637}, {1331200, 650},  {1600000, 675},  {1866000, 700},
	{2133000, 725}, {2400000, 750},  {2533000, 800},  {2666000, 825},
	{2800000, 900}, {2933000, 1000}, {3066000, 1025}, {3200000, 1050},
};

enum bpmp_state {
	BPMP_UNINIT = 0,
	BPMP_INITIALIZING,
	BPMP_READY,
	BPMP_FAILED,
	BPMP_SUSPENDING,
	BPMP_SUSPENDED,
	BPMP_RESUMING,
};

struct bpmp_abi_entry {
	uint32_t mrq;
	uint32_t cap;
	const char *name;
};

static const struct bpmp_abi_entry bpmp_abi_table[] = {
	{MRQ_QUERY_FW_TAG, TEGRA_BPMP_CAP_QUERY_FW_TAG, "fw_tag"},
	{MRQ_CLK, TEGRA_BPMP_CAP_CLK, "clk"},
	{MRQ_EMC_DVFS_TABLE, TEGRA_BPMP_CAP_EMC_DVFS_TABLE, "emc_tbl"},
	{MRQ_EMC_DVFS_LATENCY, TEGRA_BPMP_CAP_EMC_DVFS_LATENCY, "emc_lat"},
	{MRQ_PASR_MASK, TEGRA_BPMP_CAP_PASR_MASK, "pasr"},
	{MRQ_THERMAL, TEGRA_BPMP_CAP_THERMAL, "thermal"},
	{MRQ_CPU_AUTO_CC3, TEGRA_BPMP_CAP_CPU_AUTO_CC3, "cc3"},
	{MRQ_SCX_ENABLE, TEGRA_BPMP_CAP_SCX_ENABLE, "scx"},
	{MRQ_SCLK_SKIP_SET_RATE, TEGRA_BPMP_CAP_SCLK_SKIP_SET_RATE, "sclk_skip"},
	{MRQ_ENABLE_SUSPEND, TEGRA_BPMP_CAP_ENABLE_SUSPEND, "suspend"},
};

static void *bpmp_mutex_slot;
static unsigned int bpmp_state_event;
static enum bpmp_state bpmp_state = BPMP_UNINIT;
static int mailbox_err;
static unsigned int active_requests;
static unsigned int idle_waiters;
static bool clk_set_busy;
static s64 emc_resume_hz;
static uint32_t bpmp_abi_mask;
static char fw_tag[sizeof(struct mrq_query_fw_tag_response) + 1];
static char abi_summary[80];

static void *bpmp_lock(void)
{
	return switch_linux_mutex_of(&bpmp_mutex_slot);
}

static uint32_t bpmp_mrq_cap_bit(uint32_t mrq)
{
	unsigned int i = 0;

	for (i = 0; i < ARRAY_SIZE(bpmp_abi_table); i++) {
		if (bpmp_abi_table[i].mrq == mrq)
			return bpmp_abi_table[i].cap;
	}
	return 0;
}

static void bpmp_format_abi(char *buf, unsigned long size, uint32_t mask)
{
	unsigned long n = 0;
	unsigned int i = 0;

	if (!buf || !size)
		return;
	buf[0] = '\0';
	for (i = 0; i < ARRAY_SIZE(bpmp_abi_table); i++) {
		int wrote = 0;

		if (!(mask & bpmp_abi_table[i].cap))
			continue;
		wrote = snprintf(buf + n, size - n, n ? ",%s" : "%s", bpmp_abi_table[i].name);
		if (wrote < 0)
			break;
		if ((unsigned long)wrote >= size - n) {
			n = size - 1;
			break;
		}
		n += (unsigned long)wrote;
	}
	if (!n)
		snprintf(buf, size, "none");
}

static void bpmp_probe_abi(void)
{
	unsigned int i = 0;
	uint32_t mask = 0;

	for (i = 0; i < ARRAY_SIZE(bpmp_abi_table); i++) {
		struct mrq_query_abi_request req = {.mrq = bpmp_abi_table[i].mrq};
		struct mrq_query_abi_response reply = {.status = -BPMP_ENODEV};
		const int err = tegra_bpmp_send_receive(MRQ_QUERY_ABI, &req, sizeof(req), &reply,
							sizeof(reply));

		if (!err && reply.status == 0)
			mask |= bpmp_abi_table[i].cap;
	}
	__atomic_store_n(&bpmp_abi_mask, mask, __ATOMIC_RELEASE);
	bpmp_format_abi(abi_summary, sizeof(abi_summary), mask);
}

uint32_t tegra_bpmp_abi_mask(void)
{
	return __atomic_load_n(&bpmp_abi_mask, __ATOMIC_ACQUIRE);
}

bool tegra_bpmp_mrq_supported(uint32_t mrq)
{
	const uint32_t cap = bpmp_mrq_cap_bit(mrq);

	return cap != 0 && (tegra_bpmp_abi_mask() & cap) != 0;
}

int bpmp_clk_call(uint32_t clk_id, unsigned int cmd, const void *args, int args_size, void *reply,
		  int reply_size)
{
	u8 request[4 + sizeof(struct cmd_clk_set_rate_request)];
	const u32 cmd_and_id = ((u32)cmd << 24) | (clk_id & TEGRA_BPMP_CLK_ID_MAX);

	if (clk_id > TEGRA_BPMP_CLK_ID_MAX)
		return -EINVAL;
	memcpy(request, &cmd_and_id, sizeof(cmd_and_id));
	if (args_size)
		memcpy(request + 4, args, args_size);
	return tegra_bpmp_send_receive(MRQ_CLK, request, 4 + args_size, reply, reply_size);
}

/* ROUND_RATE / SET_RATE: {int32 unused, int64 rate} in, int64 rate (or a negative BPMP error) out. */
int bpmp_clk_rate(uint32_t clk_id, unsigned int cmd, int64_t hz, int64_t *out)
{
	struct cmd_clk_set_rate_request args;
	int64_t reply = 0;
	int err = 0;

	memset(&args, 0, sizeof(args));
	args.rate = hz;
	err = bpmp_clk_call(clk_id, cmd, &args, sizeof(args), &reply, sizeof(reply));
	if (!err && reply < 0)
		err = (int)reply;
	if (!err)
		*out = reply;
	return err;
}

int bpmp_clk_get_rate(uint32_t clk_id, int64_t *out)
{
	int64_t reply = 0;
	int err = bpmp_clk_call(clk_id, CMD_CLK_GET_RATE, NULL, 0, &reply, sizeof(reply));

	if (!err && reply < 0)
		err = (int)reply;
	if (!err)
		*out = reply;
	return err;
}

static int clk_call(unsigned int cmd, const void *args, int args_size, void *reply, int reply_size)
{
	return bpmp_clk_call(EMC_CLOCK, cmd, args, args_size, reply, reply_size);
}

static int clk_rate(unsigned int cmd, s64 hz, s64 *out)
{
	return bpmp_clk_rate(EMC_CLOCK, cmd, hz, out);
}

static int clk_get_rate(s64 *out)
{
	return bpmp_clk_get_rate(EMC_CLOCK, out);
}

static int mailbox_init_hw(char *line, unsigned long size)
{
	struct mrq_ping_request ping = {.challenge = 0x10101010};
	struct mrq_ping_response pong = {0};
	int err = 0;

	err = bpmp_mail_init(&t210_chcfg, &t210_mail_ops, &bpmp_node);
	if (err) {
		if (line && size) {
			snprintf(line, size,
				 "no BPMP firmware handshake (%d; hekate's bpmpfw_b01.bin not "
				 "running?), EMC left as is",
				 err);
		}
		return err;
	}
	bpxnu_doorbells_start();
	err = tegra_bpmp_send_receive(MRQ_PING, &ping, sizeof(ping), &pong, sizeof(pong));
	if (!err && pong.reply != ping.challenge << 1)
		err = -EINVAL;
	if (err) {
		if (line && size) {
			snprintf(line, size,
				 "BPMP firmware did not answer MRQ_PING (%d, reply %#x), EMC left "
				 "as is",
				 err, pong.reply);
		}
		return err;
	}
	bpmp_probe_abi();
	if (tegra_bpmp_abi_mask() & TEGRA_BPMP_CAP_QUERY_FW_TAG) {
		struct mrq_query_fw_tag_response tag;

		memset(&tag, 0, sizeof(tag));
		if (!tegra_bpmp_send_receive(MRQ_QUERY_FW_TAG, NULL, 0, &tag, sizeof(tag)))
			memcpy(fw_tag, tag.tag, sizeof(tag.tag));
	}
	if (!fw_tag[0])
		memcpy(fw_tag, "?", 2);
	return 0;
}

static int mailbox_up_locked(void *mtx, char *line, unsigned long size)
{
	int err = 0;

	while (bpmp_state == BPMP_INITIALIZING)
		(void)switch_linux_mutex_sleep(mtx, &bpmp_state_event, ~0ULL);
	if (bpmp_state == BPMP_FAILED) {
		if (line && size) {
			snprintf(line, size, "BPMP mailbox unavailable (%d), EMC left as is",
				 mailbox_err);
		}
		return mailbox_err;
	}
	if (bpmp_state != BPMP_UNINIT)
		return 0;

	bpmp_state = BPMP_INITIALIZING;
	switch_linux_mutex_unlock(mtx);
	err = mailbox_init_hw(line, size);
	switch_linux_mutex_lock(mtx);
	if (err) {
		mailbox_err = err;
		bpmp_state = BPMP_FAILED;
	} else {
		bpmp_state = BPMP_READY;
	}
	switch_linux_wakeup(&bpmp_state_event);
	return err;
}

int bpmp_begin_request(bool allow_init, bool serialize_set, uint32_t required_cap, char *line,
		       unsigned long size)
{
	void *mtx = bpmp_lock();
	int err = 0;

	switch_linux_mutex_lock(mtx);
	if (allow_init && (bpmp_state == BPMP_UNINIT || bpmp_state == BPMP_INITIALIZING)) {
		err = mailbox_up_locked(mtx, line, size);
		if (err) {
			switch_linux_mutex_unlock(mtx);
			return err;
		}
	}
	for (;;) {
		if (bpmp_state == BPMP_SUSPENDING || bpmp_state == BPMP_SUSPENDED ||
		    bpmp_state == BPMP_RESUMING) {
			if (line && size)
				snprintf(line, size, "BPMP mailbox suspended for SC7");
			switch_linux_mutex_unlock(mtx);
			return -EBUSY;
		}
		if (bpmp_state != BPMP_READY) {
			err = bpmp_state == BPMP_FAILED ? mailbox_err : -ENODEV;
			if (line && size) {
				snprintf(line, size,
					 "BPMP mailbox unavailable (%d), EMC left as is", err);
			}
			switch_linux_mutex_unlock(mtx);
			return err;
		}
		if (required_cap && !(tegra_bpmp_abi_mask() & required_cap)) {
			switch_linux_mutex_unlock(mtx);
			return -ENOSYS;
		}
		if (!serialize_set || !clk_set_busy)
			break;
		(void)switch_linux_mutex_sleep(mtx, &bpmp_state_event, ~0ULL);
	}
	active_requests++;
	if (serialize_set)
		clk_set_busy = true;
	switch_linux_mutex_unlock(mtx);
	return 0;
}

void bpmp_end_request(bool serialize_set)
{
	void *mtx = bpmp_lock();
	bool wake = false;

	switch_linux_mutex_lock(mtx);
	if (serialize_set) {
		clk_set_busy = false;
		wake = true;
	}
	active_requests--;
	if (active_requests == 0 &&
	    (bpmp_state == BPMP_SUSPENDING || bpmp_state == BPMP_RESUMING || idle_waiters > 0))
		wake = true;
	switch_linux_mutex_unlock(mtx);
	if (wake)
		switch_linux_wakeup(&bpmp_state_event);
}

int tegra_bpmp_emc_boot(unsigned int khz, char *line, unsigned long size)
{
	struct mrq_emc_dvfs_table_response table;
	struct cmd_clk_get_all_info_response info;
	char rates[EMC_DVFS_TABLE_MAX_SIZE * 6 + 1] = "";
	unsigned int i = 0;
	unsigned int fw_mv = 0;
	unsigned int need_mv = 0;
	unsigned int have_mv = 0;
	unsigned int n = 0;
	s64 before = 0;
	s64 rounded = 0;
	s64 after = 0;
	uint8_t sd0 = 0;
	int found = 0;
	int err = 0;

	err = bpmp_begin_request(true, true, 0, line, size);
	if (err)
		return err;

	memset(&table, 0, sizeof(table));
	err = tegra_bpmp_send_receive(MRQ_EMC_DVFS_TABLE, NULL, 0, &table, sizeof(table));
	if (!err && (table.num_pairs == 0 || table.num_pairs > EMC_DVFS_TABLE_MAX_SIZE))
		err = -EINVAL;
	if (err) {
		snprintf(
			line, size,
			"BPMP firmware %s has no EMC table (MRQ_EMC_DVFS_TABLE %d), EMC left as is",
			fw_tag, err);
		goto out;
	}
	for (i = 0; i < table.num_pairs; i++) {
		n += snprintf(rates + n, sizeof(rates) - n, i ? " %u" : "%u",
			      table.pairs[i].freq / 1000);
		if (table.pairs[i].freq == khz) {
			found = 1;
			fw_mv = table.pairs[i].mv;
		}
	}

	memset(&info, 0, sizeof(info));
	err = clk_call(CMD_CLK_GET_ALL_INFO, NULL, 0, &info, sizeof(info));
	info.name[sizeof(info.name) - 1] = 0;
	if (!err && strcmp((const char *)info.name, "emc"))
		err = -ENODEV;
	if (!err)
		err = clk_get_rate(&before);
	if (err) {
		snprintf(line, size,
			 "BPMP clock 0 is not a usable EMC clock (%d, \"%s\"), EMC left as is", err,
			 (const char *)info.name);
		goto out;
	}
	if (!khz) {
		snprintf(line, size,
			 "%lld MHz (BPMP firmware %s; EMC tables %s MHz; ABI %s; no rate asked)",
			 before / 1000000, fw_tag, rates, abi_summary);
		goto out;
	}
	if (!found) {
		snprintf(line, size,
			 "%lld MHz kept: %u kHz is not in the BPMP's EMC tables (%s MHz)",
			 before / 1000000, khz, rates);
		err = -EINVAL;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(emc_core_mv) && !need_mv; i++) {
		if (khz <= emc_core_mv[i].khz)
			need_mv = emc_core_mv[i].mv;
	}
	if (!need_mv) {
		snprintf(line, size,
			 "%lld MHz kept: %u MHz is above L4T's T210B01 EMC DVFS table (3200 MHz)",
			 before / 1000000, khz / 1000);
		err = -ERANGE;
		goto out;
	}

	err = tegra_i2c_init(PMIC_BUS);
	if (!err)
		err = tegra_i2c_read(PMIC_BUS, MAX77620, MAX77620_REG_SD0, &sd0, 1);
	have_mv = 600 + (sd0 & 0x7f) * 25 / 2;
	if (err || have_mv < need_mv) {
		snprintf(line, size,
			 "%lld MHz kept: %u MHz needs VDD_CORE %u mV (L4T T210B01), MAX77620 SD0 "
			 "reads %u mV "
			 "(I2C5 %d)",
			 before / 1000000, khz / 1000, need_mv, have_mv, err);
		if (!err)
			err = -ERANGE;
		goto out;
	}

	err = clk_call(CMD_CLK_ENABLE, NULL, 0, NULL, 0);
	if (!err)
		err = clk_rate(CMD_CLK_ROUND_RATE, (s64)khz * 1000, &rounded);
	if (!err && rounded != before)
		err = clk_rate(CMD_CLK_SET_RATE, rounded, &after);
	if (!err)
		err = clk_get_rate(&after);
	if (err) {
		snprintf(line, size, "%lld MHz: the BPMP refused %u MHz (MRQ_CLK %d)",
			 before / 1000000, khz / 1000, err);
		goto out;
	}
	snprintf(line, size,
		 "%lld -> %lld MHz (BPMP firmware %s; EMC tables %s MHz; VDD_CORE %u mV, L4T needs "
		 "%u, firmware table says %u; ABI %s)",
		 before / 1000000, after / 1000000, fw_tag, rates, have_mv, need_mv, fw_mv,
		 abi_summary);
out:
	bpmp_end_request(true);
	return err;
}

/*
 * SC7, as L4T runs it around the BPMP: pm-tegra210.c's syscore suspend tells the firmware which state the next CCPLEX
 * power-down is (MRQ_ENABLE_SUSPEND {TEGRA_PM_SC7, 0}); tegra210-emc.c tegra210b01_emc_suspend drops EMC to 204 MHz
 * (EMC_SUSPEND_RATE, the rate hekate's saved SDRAM parameters bring the DRAM back at) and its resume asks for the saved
 * rate again. ATF restarts the firmware at PMC_SCRATCH39 after SC7 and both sides keep the channel areas, so the
 * mailbox needs nothing new (t210_mail_ops has no resume).
 */
#define EMC_SUSPEND_HZ 204000000LL

bool tegra_bpmp_sc7_ready(void)
{
	void *mtx = bpmp_lock();
	bool ready = false;

	switch_linux_mutex_lock(mtx);
	if (bpmp_state == BPMP_UNINIT || bpmp_state == BPMP_INITIALIZING)
		(void)mailbox_up_locked(mtx, NULL, 0);
	while (bpmp_state == BPMP_READY && active_requests > 0) {
		idle_waiters++;
		(void)switch_linux_mutex_sleep(mtx, &bpmp_state_event, ~0ULL);
		idle_waiters--;
	}
	ready = (bpmp_state == BPMP_READY || bpmp_state == BPMP_SUSPENDED) &&
		tegra_bpmp_semaphore() == TEGRA_BPMP_SIGN_OF_LIFE;
	switch_linux_mutex_unlock(mtx);
	return ready;
}

static int bpmp_sc7_begin_suspend(char *line, unsigned long size)
{
	void *mtx = bpmp_lock();
	int err = 0;

	switch_linux_mutex_lock(mtx);
	if (bpmp_state == BPMP_UNINIT || bpmp_state == BPMP_INITIALIZING) {
		err = mailbox_up_locked(mtx, line, size);
		if (err) {
			switch_linux_mutex_unlock(mtx);
			return err;
		}
	}
	if (bpmp_state == BPMP_FAILED) {
		if (line && size) {
			snprintf(line, size, "BPMP mailbox unavailable (%d), EMC left as is",
				 mailbox_err);
		}
		err = mailbox_err;
		switch_linux_mutex_unlock(mtx);
		return err;
	}
	if (bpmp_state != BPMP_READY) {
		if (line && size)
			snprintf(line, size, "BPMP mailbox busy (%d)", (int)bpmp_state);
		switch_linux_mutex_unlock(mtx);
		return -EBUSY;
	}
	bpmp_state = BPMP_SUSPENDING;
	switch_linux_wakeup(&bpmp_state_event);
	while (active_requests > 0)
		(void)switch_linux_mutex_sleep(mtx, &bpmp_state_event, ~0ULL);
	emc_resume_hz = 0;
	switch_linux_mutex_unlock(mtx);
	return 0;
}

static void bpmp_sc7_rollback_suspend(bool mailbox_suspended)
{
	s64 after = 0;

	if (mailbox_suspended)
		tegra_bpmp_resume();
	if (emc_resume_hz) {
		(void)clk_rate(CMD_CLK_SET_RATE, emc_resume_hz, &after);
		emc_resume_hz = 0;
	}
}

static void bpmp_sc7_end_suspend(int err)
{
	void *mtx = bpmp_lock();

	switch_linux_mutex_lock(mtx);
	bpmp_state = err ? BPMP_READY : BPMP_SUSPENDED;
	switch_linux_mutex_unlock(mtx);
	switch_linux_wakeup(&bpmp_state_event);
}

static int bpmp_sc7_begin_resume(char *line, unsigned long size, s64 *resume_hz,
				 bool *was_suspended)
{
	void *mtx = bpmp_lock();

	*was_suspended = false;
	switch_linux_mutex_lock(mtx);
	while (bpmp_state == BPMP_SUSPENDING || bpmp_state == BPMP_INITIALIZING)
		(void)switch_linux_mutex_sleep(mtx, &bpmp_state_event, ~0ULL);
	if (bpmp_state == BPMP_UNINIT || bpmp_state == BPMP_FAILED) {
		switch_linux_mutex_unlock(mtx);
		if (line && size)
			snprintf(line, size, "BPMP mailbox not up");
		return 0;
	}
	if (bpmp_state == BPMP_READY && !emc_resume_hz) {
		switch_linux_mutex_unlock(mtx);
		if (line && size)
			snprintf(line, size, "BPMP mailbox already ready");
		return 0;
	}
	if (bpmp_state == BPMP_RESUMING) {
		switch_linux_mutex_unlock(mtx);
		if (line && size)
			snprintf(line, size, "BPMP mailbox resume already in progress");
		return -EBUSY;
	}
	*was_suspended = (bpmp_state == BPMP_SUSPENDED);
	bpmp_state = BPMP_RESUMING;
	switch_linux_wakeup(&bpmp_state_event);
	while (active_requests > 0)
		(void)switch_linux_mutex_sleep(mtx, &bpmp_state_event, ~0ULL);
	*resume_hz = emc_resume_hz;
	emc_resume_hz = 0;
	switch_linux_mutex_unlock(mtx);
	return 1;
}

static void bpmp_sc7_end_resume(void)
{
	void *mtx = bpmp_lock();

	switch_linux_mutex_lock(mtx);
	bpmp_state = BPMP_READY;
	switch_linux_mutex_unlock(mtx);
	switch_linux_wakeup(&bpmp_state_event);
}

int tegra_bpmp_sc7_suspend(char *line, unsigned long size)
{
	u32 enable[2] = {TEGRA_PM_SC7, 0};
	s64 now = 0;
	s64 rounded = 0;
	s64 after = 0;
	unsigned int channels = 0;
	bool mailbox_suspended = false;
	int err = 0;

	err = bpmp_sc7_begin_suspend(line, size);
	if (err)
		return err;
	err = clk_get_rate(&now);
	if (!err && now > EMC_SUSPEND_HZ) {
		err = clk_rate(CMD_CLK_ROUND_RATE, EMC_SUSPEND_HZ, &rounded);
		if (!err)
			err = clk_rate(CMD_CLK_SET_RATE, rounded, &after);
		if (!err)
			emc_resume_hz = now;
	}
	if (err) {
		bpmp_sc7_end_suspend(err);
		if (line && size) {
			snprintf(line, size,
				 "EMC not lowered to 204 MHz for SC7 (MRQ_CLK %d, at %lld MHz)",
				 err, now / 1000000);
		}
		return err;
	}
	err = tegra_bpmp_send_receive(MRQ_ENABLE_SUSPEND, enable, sizeof(enable), NULL, 0);
	if (!err) {
		err = tegra_bpmp_suspend();
		mailbox_suspended = (err == 0);
	}
	channels = tegra_bpmp_semaphore();
	if (line && size) {
		snprintf(line, size,
			 "EMC %lld -> %lld MHz, MRQ_ENABLE_SUSPEND SC7 %s (%d), mailbox channels "
			 "%#x%s",
			 now / 1000000, (emc_resume_hz ? after : now) / 1000000,
			 err ? "failed" : "sent", err, channels,
			 channels == TEGRA_BPMP_SIGN_OF_LIFE
				 ? ""
				 : " (not all free: ATF will not see the firmware)");
	}
	if (!err && channels != TEGRA_BPMP_SIGN_OF_LIFE)
		err = -EBUSY;
	if (err)
		bpmp_sc7_rollback_suspend(mailbox_suspended);
	bpmp_sc7_end_suspend(err);
	return err;
}

int tegra_bpmp_sc7_resume(char *line, unsigned long size)
{
	s64 target_hz = 0;
	s64 now = 0;
	s64 after = 0;
	bool was_suspended = false;
	int ready = 0;
	int err = 0;

	ready = bpmp_sc7_begin_resume(line, size, &target_hz, &was_suspended);
	if (ready <= 0)
		return ready;
	if (was_suspended)
		tegra_bpmp_resume();
	err = clk_get_rate(&now);
	if (!err && target_hz && now != target_hz)
		err = clk_rate(CMD_CLK_SET_RATE, target_hz, &after);
	if (!err)
		err = clk_get_rate(&after);
	bpmp_sc7_end_resume();
	if (line && size) {
		snprintf(line, size, "EMC %lld -> %lld MHz after SC7 (MRQ_CLK %d)", now / 1000000,
			 after / 1000000, err);
	}
	return err;
}

int tegra_bpmp_emc_rates(unsigned int *khz, unsigned int max)
{
	struct mrq_emc_dvfs_table_response table;
	unsigned int i = 0;
	unsigned int n = 0;
	int err = 0;

	err = bpmp_begin_request(false, false, 0, NULL, 0);
	if (err)
		return err;
	memset(&table, 0, sizeof(table));
	err = tegra_bpmp_send_receive(MRQ_EMC_DVFS_TABLE, NULL, 0, &table, sizeof(table));
	if (!err && (table.num_pairs == 0 || table.num_pairs > EMC_DVFS_TABLE_MAX_SIZE))
		err = -EINVAL;
	if (!err) {
		for (i = 0; i < table.num_pairs && n < max; i++)
			khz[n++] = table.pairs[i].freq;
	}
	bpmp_end_request(false);
	return err ? err : (int)n;
}

int tegra_bpmp_emc_get(unsigned int *khz)
{
	s64 now = 0;
	int err = 0;

	err = bpmp_begin_request(false, false, 0, NULL, 0);
	if (err)
		return err;
	err = clk_get_rate(&now);
	if (!err)
		*khz = (unsigned int)(now / 1000);
	bpmp_end_request(false);
	return err;
}

int tegra_bpmp_emc_set(unsigned int khz, unsigned int *now_khz)
{
	s64 after = 0;
	int err = 0;

	err = bpmp_begin_request(false, true, 0, NULL, 0);
	if (err)
		return err;
	err = clk_rate(CMD_CLK_SET_RATE, (s64)khz * 1000, &after);
	if (!err)
		*now_khz = (unsigned int)(after / 1000);
	bpmp_end_request(true);
	return err;
}

#ifdef TEGRA_BPMP_HOST_TEST
void tegra_bpmp_test_reset(void)
{
	bpmp_mutex_slot = NULL;
	bpmp_state_event = 0;
	bpmp_state = BPMP_UNINIT;
	mailbox_err = 0;
	active_requests = 0;
	clk_set_busy = false;
	emc_resume_hz = 0;
	__atomic_store_n(&bpmp_abi_mask, 0u, __ATOMIC_RELEASE);
	memset(fw_tag, 0, sizeof(fw_tag));
	memset(abi_summary, 0, sizeof(abi_summary));
}
#endif
