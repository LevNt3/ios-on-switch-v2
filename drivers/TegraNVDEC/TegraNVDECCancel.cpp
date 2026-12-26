// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "TegraNVDECEngine.h"
#include "SwitchNVDECJobs.h"
#include "../TegraHost1x/TegraHost1x.h"
#include "../../kits/SwitchEngineIO/SwitchEngineCancel.h"

extern "C" IOLock *tegra_nvdec_power_lock(void);

namespace {
SwitchEngineCancel gNVDECCancel;
thread_call_t gCancel;

void formatTimeout(char *b, size_t n, uint64_t us, int err, int)
{
    snprintf(b, n, "not reached in %llu ms (%d)", us / 1000, err);
}

void channelTeardown()
{
    tegra_host1x_channel_teardown(TEGRA_HOST1X_CHANNEL_DEFAULT);
}

void channelRestart()
{
    tegra_host1x_channel_restart(TEGRA_HOST1X_CHANNEL_DEFAULT);
}

void cancelEntry(thread_call_param_t, thread_call_param_t)
{
    gNVDECCancel.run();
}

const SwitchEngineCancelConfig kNVDECCancelConfig = {
    "TegraNVDEC",
    "it did not come back, the next decode powers it on again: ",
    true,
    switch_nvdec_power_hold,
    switch_nvdec_power_release,
    tegra_nvdec_power_lock,
    switch_nvdec_engine_falcon_failed,
    formatTimeout,
    switch_nvdec_engine_describe,
    tegra_host1x_describe,
    tegra_host1x_syncpt_read,
    tegra_host1x_syncpt_release_through,
    channelTeardown,
    channelRestart,
    switch_nvdec_engine_reset,
    switch_nvdec_engine_boot,
    switch_nvdec_engine_wedge,
    switch_nvdec_jobs_cancel,
    switch_nvdec_jobs_recovered,
};
}  // namespace

bool switch_nvdec_cancel_start(uint32_t syncpt)
{
    return gNVDECCancel.start(&kNVDECCancelConfig, syncpt, cancelEntry, &gCancel);
}

void switch_nvdec_cancel_stop()
{
    SwitchEngineCancel::stop(&gCancel);
}

void switch_nvdec_job_stalled(uint32_t fence, int error, uint64_t elapsedUs)
{
    gNVDECCancel.stalled(gCancel, fence, error, elapsedUs);
}
