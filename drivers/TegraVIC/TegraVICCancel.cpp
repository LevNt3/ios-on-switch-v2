// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "TegraVICEngine.h"
#include "SwitchVICJobs.h"
#include "../TegraHost1x/TegraHost1x.h"
#include "../../kits/SwitchEngineIO/SwitchEngineCancel.h"

namespace {
SwitchEngineCancel gVICCancel;
thread_call_t gCancel;

void formatTimeout(char *b, size_t n, uint64_t us, int err, int producers)
{
    snprintf(b, n, "not reached in %llu ms (%d, GPU producers %d)", us / 1000, err, producers);
}

void describeHost(char *b, size_t n)
{
    tegra_host1x_describe_channel(TEGRA_HOST1X_CHANNEL_VIC, b, n);
}

void channelTeardown()
{
    tegra_host1x_channel_teardown(TEGRA_HOST1X_CHANNEL_VIC);
}

void channelRestart()
{
    tegra_host1x_channel_restart(TEGRA_HOST1X_CHANNEL_VIC);
}

void cancelEntry(thread_call_param_t, thread_call_param_t)
{
    gVICCancel.run();
}

const SwitchEngineCancelConfig kVICCancelConfig = {
    "TegraVIC",
    "it did not come back, the next job powers it on again: ",
    false,
    switch_vic_power_hold,
    switch_vic_power_release,
    switch_vic_power_lock,
    switch_vic_engine_falcon_failed,
    formatTimeout,
    switch_vic_engine_describe,
    describeHost,
    tegra_host1x_syncpt_read,
    tegra_host1x_syncpt_release_through,
    channelTeardown,
    channelRestart,
    switch_vic_engine_reset,
    switch_vic_engine_boot,
    switch_vic_engine_wedge,
    switch_vic_jobs_cancel,
    switch_vic_jobs_recovered,
};
}  // namespace

bool switch_vic_cancel_start(uint32_t syncpt)
{
    return gVICCancel.start(&kVICCancelConfig, syncpt, cancelEntry, &gCancel);
}

void switch_vic_cancel_stop()
{
    SwitchEngineCancel::stop(&gCancel);
}

void switch_vic_job_stalled(uint64_t fence, int error, uint64_t elapsedUs, int producers)
{
    gVICCancel.stalled(gCancel, fence, error, elapsedUs, producers);
}
