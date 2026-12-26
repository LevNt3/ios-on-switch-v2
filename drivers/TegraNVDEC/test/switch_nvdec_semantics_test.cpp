// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <algorithm>
#include <vector>
#include "drivers/TegraGM20B/test/switch_gpu_event_fixture.h"
#include "drivers/TegraNVDEC/SwitchNVDECSemantics.h"
#include "drivers/TegraHost1x/SwitchHost1xResults.h"

namespace {
switch_gpu_backing_semantics adapter;
std::vector<switch_gpu_event_waits *> retired;

void recordRetired(uint32_t, switch_gpu_event_waits *batch)
{
    retired.push_back(batch);
}
}

extern "C" int switch_gpu_backing_register_semantics(uint32_t engine, const switch_gpu_backing_semantics *operations)
{
    EXPECT_EQ(engine, SWITCH_GPU_ENGINE_NVDEC);
    adapter = *operations;
    return 0;
}

// An event producer's failure ends the decode's wait as its completion does, and a consumer of the decode runs after it
TEST_F(Events, AProducersFailureEndsTheDecodesWaitAcrossHardwareCompletedConsumers)
{
    using Results = SwitchHost1xResults<SWITCH_GPU_ENGINE_NVDEC>;
    ASSERT_TRUE(switch_nvdec_semantics_start(162, recordRetired));
    statusEngine = SWITCH_GPU_ENGINE_NVDEC;
    statusOverride = Results::status;
    physicalOverride = Results::physicalStatus;
    auto source = token();
    signal(19, source);
    auto *use = resolve(19);
    switch_gpu_backing_token first{}, independent{}, dependent{};
    auto *ra = Results::allocate(), *rb = Results::allocate(), *rc = Results::allocate();
    ASSERT_EQ(Results::prepare(ra, 1, 1, &first), 0);
    ASSERT_EQ(Results::prepare(rb, 2, 2, &independent), 0);
    ASSERT_EQ(Results::prepare(rc, 3, 3, &dependent), 0);
    tokens[key(first)] = {};
    tokens[key(independent)] = {};
    tokens[key(dependent)] = {};
    auto *a = batch(use, first), *b = batch(nullptr, independent);
    switch_gpu_event_use_release(&use);
    switch_gpu_event_waits *c = nullptr;
    ASSERT_EQ(switch_gpu_event_waits_prepare_tokens(&first, 1, &c), 0);
    ASSERT_EQ(switch_gpu_event_waits_bind(c, &dependent), 0);
    SwitchNVDECSemantic *node = nullptr;
    ASSERT_EQ(switch_nvdec_semantics_bind(a, &first, 0, &node), 0);
    commit(a);
    ASSERT_EQ(switch_nvdec_semantics_bind(b, &independent, 1, &node), 0);
    commit(b);
    ASSERT_EQ(switch_nvdec_semantics_bind(c, &dependent, 2, &node), 0);
    commit(c);
    Results::physical(ra, 1);
    Results::physical(rb, 1);
    Results::physical(rc, 1);
    switch_nvdec_semantics_physical(3);
    pump();
    EXPECT_EQ(switch_gpu_event_waits_status(a), 0);
    EXPECT_EQ(switch_gpu_event_waits_status(b), 1);
    EXPECT_EQ(switch_gpu_event_waits_status(c), 0);
    EXPECT_EQ(Results::status(&independent), 1);
    finish(source, -5);
    EXPECT_EQ(switch_gpu_event_waits_status(a), 1);
    EXPECT_EQ(switch_gpu_event_waits_status(c), 1);
    EXPECT_EQ(Results::status(&first), 1);
    EXPECT_EQ(Results::status(&dependent), 1);
    EXPECT_EQ(Results::status(&independent), 1);
    EXPECT_EQ(adapter.physical_status(&first, 0), 1);
    switch_gpu_event_waits *captured = nullptr;
    EXPECT_EQ(adapter.snapshot(&first, &captured), 0);
    EXPECT_EQ(adapter.snapshot(&independent, &captured), 0);
    EXPECT_EQ(native->value, 19u) << "the failed signal moved the value";
    EXPECT_EQ(std::count(retired.begin(), retired.end(), a), 1);
    EXPECT_EQ(std::count(retired.begin(), retired.end(), b), 1);
    EXPECT_EQ(std::count(retired.begin(), retired.end(), c), 1);
    Results::complete(&ra, 0);
    Results::complete(&rb, 0);
    Results::complete(&rc, 0);
    EXPECT_EQ(Results::waitLegacy(1), 0);
    EXPECT_EQ(Results::waitLegacy(2), 0);
    switch_gpu_event_waits_release(&a);
    switch_gpu_event_waits_release(&b);
    switch_gpu_event_waits_release(&c);
    pump();
}

// A cancelled decode's last step comes with no help: its batch, bound to the decode alone, takes the decode's recorded
// failure as its outcome once the physical result is in, so the job ends and its completion (the AVD plug-in's
// picture) runs with the failure instead of waiting for an outcome nothing would bring.
TEST_F(Events, ACancelledDecodesSemanticOutcomeIsItsRecordedFailure)
{
    using Results = SwitchHost1xResults<SWITCH_GPU_ENGINE_NVDEC>;
    ASSERT_TRUE(switch_nvdec_semantics_start(162, recordRetired));
    statusEngine = SWITCH_GPU_ENGINE_NVDEC;
    statusOverride = Results::status;
    physicalOverride = Results::physicalStatus;
    auto *record = Results::allocate();
    switch_gpu_backing_token decode{};
    ASSERT_EQ(Results::prepare(record, 11, 11, &decode), 0);
    tokens[key(decode)] = {};
    auto *own = batch(nullptr, decode);
    SwitchNVDECSemantic *node = nullptr;
    ASSERT_EQ(switch_nvdec_semantics_bind(own, &decode, 0, &node), 0);
    commit(own);
    switch_nvdec_semantics_physical(0);
    pump();
    EXPECT_EQ(switch_gpu_event_waits_status(own), 0) << "the decode is still running";
    Results::physical(record, -5);
    switch_nvdec_semantics_physical(0);
    pump();
    EXPECT_EQ(switch_gpu_event_waits_status(own), -5);
    EXPECT_EQ(std::count(retired.begin(), retired.end(), own), 1);
    EXPECT_EQ(Results::status(&decode), -5);
    Results::complete(&record, -5);
    EXPECT_EQ(Results::waitLegacy(11), -5);
    switch_gpu_event_waits_release(&own);
    pump();
}
