// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchPower.h"

#if DEVELOPMENT || DEBUG
#include <IOKit/IOLib.h>
#include <string.h>
#include <sys/sysctl.h>
#include "../../kits/SwitchSysctl/SwitchSysctl.h"
#include "SwitchEMC.h"

extern "C" {
bool switch_displayport_connected(void);
bool switch_pd_is_docked(void);

struct switch_gpu_dvfs_snapshot {
    uint32_t active_khz;
    int32_t cur_uv;
    uint32_t cap_khz;
    uint32_t opps;
    uint32_t busy_pm;
    int32_t gpu_temp_c;
    bool on;
    bool low;
    bool railed;
    bool boost_allowed;
};

__attribute__((weak)) int switch_gpu_dvfs_snapshot(struct switch_gpu_dvfs_snapshot *out)
{
    if (out)
        memset(out, 0, sizeof(*out));
    return 0;
}
}

namespace {
struct sysctl_oid gPolicyOid;

int policySysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    switch_thermal_policy_snapshot thermal = {};
    const bool haveThermal = switch_thermal_policy_snapshot_read(&thermal);
    struct switch_gpu_dvfs_snapshot gpu = {};
    const bool haveGpu = switch_gpu_dvfs_snapshot(&gpu) != 0;
    uint32_t cltmGpu = 100u;
    uint32_t cltmCpu = 100u;
    const bool cltmReady = switch_cltm_bridge_ready(&cltmGpu, &cltmCpu);
    const bool dp = switch_displayport_connected();
    const bool pdDock = switch_pd_is_docked();
    const bool docked = switch_power_is_docked();
    char line[512];
    snprintf(line, sizeof(line),
             "ready=%d boot_done=%d docked=%d dp=%d pd_dock=%d fan_profile=%s fan_drive=%u fan_stalled=%d tier=%u "
             "soc_mc=%d skin_mc=%d lpm=%d game=%d lla=%d budget_cpu_khz=%u budget_gpu_khz=%u budget_boost=%d "
             "cpu_khz=%u cpu_cap_khz=%u gpu_on=%u gpu_low=%u gpu_railed=%u gpu_khz=%u gpu_mv=%d gpu_cap_khz=%u "
             "gpu_opps=%u gpu_busy_pm=%u gpu_boost_ok=%u gpu_temp_c=%d cltm_ready=%d cltm_gpu_pct=%u cltm_cpu_pct=%u "
             "emc_khz=%u emc_hold_us=%u rail5v=%#x",
             haveThermal && thermal.ready ? 1 : 0, switch_perf_boot_done() ? 1 : 0, docked ? 1 : 0, dp ? 1 : 0,
             pdDock ? 1 : 0, haveThermal && thermal.fan_profile ? thermal.fan_profile : "none", thermal.fan_drive,
             thermal.fan_stalled ? 1 : 0, static_cast<unsigned>(thermal.budget_tier), thermal.soc_mc, thermal.skin_mc,
             switch_perf_low_power_mode() ? 1 : 0, switch_perf_game_mode() ? 1 : 0,
             switch_perf_low_latency_audio() ? 1 : 0, thermal.budget_cpu_khz, thermal.budget_gpu_khz,
             thermal.budget_boost ? 1 : 0, switch_perf_cpu_khz(), switch_perf_cpu_cap_khz(),
             haveGpu ? static_cast<unsigned>(gpu.on) : 0u, haveGpu ? static_cast<unsigned>(gpu.low) : 0u,
             haveGpu ? static_cast<unsigned>(gpu.railed) : 0u, gpu.active_khz, gpu.cur_uv / 1000, gpu.cap_khz, gpu.opps,
             gpu.busy_pm, haveGpu ? static_cast<unsigned>(gpu.boost_allowed) : 0u, gpu.gpu_temp_c, cltmReady ? 1 : 0,
             cltmGpu, cltmCpu, switch_emc_cur_khz(), switch_emc_hold_us(), thermal.rail5v_mask);
    return SYSCTL_OUT(req, line, strlen(line) + 1);
}
}  // namespace

extern "C" void switch_power_policy_sysctl_register(void)
{
    if (gPolicyOid.oid_name)
        return;
    switch_sysctl_oid(&gPolicyOid, &sysctl__kern_children, "switch_power_policy",
                      static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED), policySysctl, "A",
                      "live Switch thermal budget, CPU/GPU/EMC DVFS ceilings, fan state, CLTM bridge, and 5V rail");
    sysctl_register_oid(&gPolicyOid);
}
#endif
