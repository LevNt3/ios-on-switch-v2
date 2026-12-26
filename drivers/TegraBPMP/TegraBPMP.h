// SPDX-License-Identifier: BSD-2-Clause-Patent
// TegraBPMP: the CPU side of the T210 BPMP mailbox (L4T's drivers/firmware/tegra mail.c / mail_t210.c / mailman.c,
// vendored under linux/ with an XNU shim) and T210B01 control-plane services: EMC DVFS, SC7 power/PASR, thermal,
// clocks, and boot-time MRQ_QUERY_ABI discovery.
#ifndef TEGRA_BPMP_PUBLIC_H
#define TEGRA_BPMP_PUBLIC_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Linux/BPMP errno values returned negated by TegraBPMP calls (XNU's <sys/errno.h> uses a different ENOSYS).
#define TEGRA_BPMP_EBUSY 16
#define TEGRA_BPMP_ENODEV 19
#define TEGRA_BPMP_EINVAL 22
#define TEGRA_BPMP_ENOSYS 38

// Cached MRQ_QUERY_ABI capability bits populated once during mailbox bring-up.
#define TEGRA_BPMP_CAP_QUERY_FW_TAG (1u << 0)
#define TEGRA_BPMP_CAP_CLK (1u << 1)
#define TEGRA_BPMP_CAP_EMC_DVFS_TABLE (1u << 2)
#define TEGRA_BPMP_CAP_EMC_DVFS_LATENCY (1u << 3)
#define TEGRA_BPMP_CAP_PASR_MASK (1u << 4)
#define TEGRA_BPMP_CAP_THERMAL (1u << 5)
#define TEGRA_BPMP_CAP_CPU_AUTO_CC3 (1u << 6)
#define TEGRA_BPMP_CAP_SCX_ENABLE (1u << 7)
#define TEGRA_BPMP_CAP_SCLK_SKIP_SET_RATE (1u << 8)
#define TEGRA_BPMP_CAP_ENABLE_SUSPEND (1u << 9)

#define TEGRA_BPMP_EMC_LATENCY_MAX 14u

#define TEGRA_BPMP_THERMAL_CMD_QUERY_ABI 0u
#define TEGRA_BPMP_THERMAL_CMD_GET_TEMP 1u
#define TEGRA_BPMP_THERMAL_CMD_SET_TRIP 2u
#define TEGRA_BPMP_THERMAL_CMD_GET_NUM_ZONES 3u

#define TEGRA_BPMP_AUTO_CC3_ALLOWED (1u << 0)
#define TEGRA_BPMP_AUTO_CC3_NDIV_SHIFT 1u
#define TEGRA_BPMP_AUTO_CC3_NDIV_MASK 0x1ffu

struct tegra_bpmp_emc_latency {
	uint32_t freq_khz;
	uint32_t latency_ns;
};

// Brings the mailbox up (once), then sets the EMC clock to `khz` exactly as L4T's clk_set_rate(emc, ...) does on
// T210B01: MRQ_CLK on BPMP clock 0. Thread context; sleeps on BPMP answers (interrupt-driven) and on I2C5. Fills
// `line` with one console line (before -> after, firmware tag, the BPMP's EMC table, the core-voltage check, ABI
// summary) and returns 0, or a negative errno with `line` saying why the EMC clock was left as it was. A BPMP answer
// whose doorbell interrupt never arrives panics. Call with khz 0 to bring the mailbox up and only report.
int tegra_bpmp_emc_boot(unsigned int khz, char *line, unsigned long size);

// System sleep (drivers/SwitchSuspend), thread context with interrupts on, nothing else using the mailbox: suspend
// brings the mailbox up if it is not, lowers EMC to 204 MHz, tells the firmware the next power-down is SC7 and returns
// -EBUSY unless every mailbox channel is then free (tegra_bpmp_semaphore); resume asks for the EMC rate suspend found.
// Each fills `line` and returns 0 or a negative errno.
int tegra_bpmp_sc7_suspend(char *line, unsigned long size);
int tegra_bpmp_sc7_resume(char *line, unsigned long size);
bool tegra_bpmp_sc7_ready(void);

// The EMC governor (drivers/SwitchPower/SwitchEMC.cpp), once tegra_bpmp_emc_boot has brought the mailbox up; thread
// context, each one MRQ that sleeps on the BPMP's answer. rates: the firmware's EMC table in kHz (MRQ_EMC_DVFS_TABLE),
// up to `max`, returning how many or a negative errno. get: the EMC clock now. set: MRQ_CLK SET_RATE on clock 0 to one
// of those rates, the clock it then runs in *now_khz; -EBUSY from SC7 entry (tegra_bpmp_sc7_suspend) to its resume.
int tegra_bpmp_emc_rates(unsigned int *khz, unsigned int max);
int tegra_bpmp_emc_get(unsigned int *khz);
int tegra_bpmp_emc_set(unsigned int khz, unsigned int *now_khz);

// Lock-free reads of the cached MRQ_QUERY_ABI probe mask (0 before mailbox bring-up).
uint32_t tegra_bpmp_abi_mask(void);
bool tegra_bpmp_mrq_supported(uint32_t mrq);

// Control-plane MRQ helpers: thread context, interrupt-driven, gated on the cached MRQ_QUERY_ABI mask
// (-TEGRA_BPMP_ENOSYS without touching the mailbox when unsupported) and SC7 state (-TEGRA_BPMP_EBUSY).
int tegra_bpmp_emc_dvfs_latency(struct tegra_bpmp_emc_latency *pairs, unsigned int max);
int tegra_bpmp_set_pasr_mask(uint32_t mask);
int tegra_bpmp_thermal_query_abi(uint32_t cmd);
int tegra_bpmp_thermal_get_temp(uint32_t zone, int32_t *millic);
int tegra_bpmp_thermal_get_num_zones(uint32_t *num_zones);
int tegra_bpmp_cpu_auto_cc3(uint32_t cluster_id, uint32_t *auto_cc3_config);
int tegra_bpmp_scx_enable(uint32_t pm_state);
int tegra_bpmp_sclk_skip_set_rate(uint32_t rate_hz);
int tegra_bpmp_clk_get_max_id(uint32_t *max_id);
int tegra_bpmp_clk_get_rate(uint32_t clk_id, int64_t *rate_hz);
int tegra_bpmp_clk_set_rate(uint32_t clk_id, int64_t rate_hz, int64_t *now_hz);

// The mailbox's arbitration semaphore status, two bits a channel; 0 before the mailbox is up. ATF's SYSTEM_SUSPEND
// (switch-l4t-atf plat_psci_handlers.c, drivers/bpmp/bpmp.c tegra_bpmp_init) takes the BPMP firmware for running only
// while this reads SIGN_OF_LIFE, every channel free; otherwise it powers the BPMP off and runs an SC7 entry firmware,
// which this boot chain does not have (hekate passes one on T210 only), and never reaches SC7. Any context.
#define TEGRA_BPMP_SIGN_OF_LIFE 0xAAAAAAAAu
// NOLINTNEXTLINE(readability-redundant-declaration): the drivers that call it never include the port's bpmp.h
unsigned int tegra_bpmp_semaphore(void);

#ifdef __cplusplus
}
#endif
#endif
