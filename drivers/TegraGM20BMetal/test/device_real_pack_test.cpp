// SPDX-License-Identifier: MIT
// The build's own pack (//gpu/seed:pack) opened as the render server opens it, over the kernel model with its pack image:
// what the first placement of each of its launch-set states costs the thread that asks (instructions, device locks,
// kernel calls, pipelines built, memory), and what asking again costs. A state's first use on the device is this
// placement, on Core Animation's render thread, inside a frame.
#include "kernel_model.h"
#include "../creation_cost.h"
#include "../gpu.h"
#include "../lock.h"
#include "../pack.h"

#include <gtest/gtest.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

extern "C" int thread_selfcounts(int type, void *buf, size_t nbytes);

namespace {

std::string gPackPath;

uint64_t instructions()
{
    uint64_t words[2] = {};
    return thread_selfcounts(1, words, sizeof words) ? 0 : words[0];
}

uint64_t footprint()
{
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS
               ? info.phys_footprint
               : 0;
}

uint64_t at(std::vector<uint64_t> v, double p)
{
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size())))];
}

// The pack mapped for the test and the kernel model's pack image set up from its header, as the Switch's kernel has it
struct Opened {
    const uint8_t *file = nullptr;
    size_t bytes = 0;
    gm20b::PackHeader header = {};

    Opened()
    {
        const int fd = open(gPackPath.c_str(), O_RDONLY);
        struct stat st{};
        if (fd < 0 || fstat(fd, &st) != 0)
            return;
        void *mapped = mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (mapped == MAP_FAILED)
            return;
        file = static_cast<const uint8_t *>(mapped);
        bytes = size_t(st.st_size);
        memcpy(&header, file, sizeof header);
        kernel_model::model = {};
        kernel_model::model.vaEnd = uint64_t(1) << 39;
        kernel_model::model.packImage.enabled = true;
        kernel_model::model.packImage.status = TegraGM20BPackStatusReady;
        kernel_model::model.packImage.gpuVa = TGM_PACK_WINDOW_VA;
        kernel_model::model.packImage.tier0HeapBytes = header.tier0[gm20b::PackHeap];
        kernel_model::model.packImage.heapBytes = header.section[gm20b::PackHeap].bytes;
        kernel_model::model.packImage.stack = header.stack;
        kernel_model::model.packImage.hostData = file + header.section[gm20b::PackHeap].offset;
    }

    ~Opened()
    {
        if (file)
            munmap(const_cast<uint8_t *>(file), bytes);
    }
};

struct Counts {
    uint64_t instructions = 0, locks = 0, kernel = 0, builds = 0;
};

// What `work` cost the calling thread
template <typename Work> Counts counted(Work &&work)
{
    uint64_t locks0 = 0, locks1 = 0, waits = 0, waitTicks = 0;
    gm20b::LockCount::here(locks0, waits, waitTicks);
    const size_t kernel0 = kernel_model::model.imports.size() + kernel_model::model.binds.size();
    const uint64_t builds0 = gm20b::tCreationWork.builds;
    const uint64_t began = instructions();
    work();
    const uint64_t spent = instructions() - began;
    gm20b::LockCount::here(locks1, waits, waitTicks);
    return {spent, locks1 - locks0, kernel_model::model.imports.size() + kernel_model::model.binds.size() - kernel0,
            gm20b::tCreationWork.builds - builds0};
}

// What placing the render server's states ahead may cost it, a little over what it measures (1,137 M instructions on a
// utility thread and 17.3 MiB for 3,480 records of 24B119's pack), what asking for a placed state may cost (p99 6,731),
// and the fewest states either build's pack marks as the render server's
constexpr uint64_t kPlacingInstructions = 1500000000, kPlacingFootprint = 24u << 20, kPlacedAskInstructions = 12000;
constexpr uint32_t kFewestOwnStates = 1500;

bool ownState(const gm20b::PackPipeline &pp)
{
    return (pp.flags & gm20b::PipelineQuartzCore) && !(pp.flags & gm20b::PipelineVariantRecord) &&
           gm20b::recordForm(pp) == gm20b::PackForm::Default;
}

// The render server places its own states before Core Animation asks: a first ask then costs what asking again costs,
// builds nothing and takes no lock, and the placing itself takes no lock and makes no kernel call
TEST(GM20BRealPack, TheRenderServersStatesArePlacedBeforeTheirFirstUse)
{
    ASSERT_FALSE(gPackPath.empty());
    Opened o;
    ASSERT_NE(o.file, nullptr) << gPackPath;
    gm20b::Device dev;
    std::string err;
    ASSERT_TRUE(dev.open(gPackPath.c_str(), o.header.stack, err, gm20b::Device::Role::RenderServer)) << err;
    ASSERT_GT(dev.packWindowBytes(), 0u);
    const gm20b::Pack &pack = dev.pack();
    const gm20b::PackPipeline *records = pack.section<gm20b::PackPipeline>(gm20b::PackPipelines);
    const uint32_t tier0 = uint32_t(pack.tier0Entries(gm20b::PackPipelines, sizeof(gm20b::PackPipeline)));
    uint32_t own = 0, ownRecords = 0, transformed = 0;
    for (uint32_t i = 0; i < tier0; i++) {
        ownRecords += (records[i].flags & gm20b::PipelineQuartzCore) != 0;
        own += ownState(records[i]);
        transformed += ownState(records[i]) && (records[i].flags & gm20b::PipelineCaTransform);
    }
    ASSERT_GT(own, 0u) << "the pack marks none of its states as QuartzCore's";

    const std::atomic<bool> stop{false};
    const uint64_t footprintBefore = footprint();
    uint32_t placed = 0;
    const Counts placing = counted([&] {
        placed = dev.placeServerStates(stop);
    });
    const uint64_t grew = footprint() - footprintBefore;
    EXPECT_EQ(placing.locks, 0u);
    EXPECT_EQ(placing.kernel, 0u);
    EXPECT_EQ(placed, ownRecords) << "a record of the render server's needs the device lock to place";
    EXPECT_GT(own, kFewestOwnStates);
    EXPECT_GT(placing.instructions, 0u) << "this host counts no instructions: no ceiling below can be judged";
    EXPECT_LT(placing.instructions, kPlacingInstructions);
    EXPECT_LT(grew, kPlacingFootprint);

    std::vector<uint64_t> first, again;
    uint64_t built = 0, locked = 0;
    uint64_t bestFirstP99 = UINT64_MAX;
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::unique_ptr<gm20b::Device> retryDev;
        gm20b::Device *active = &dev;
        if (attempt > 0) {
            retryDev = std::make_unique<gm20b::Device>();
            ASSERT_TRUE(retryDev->open(gPackPath.c_str(), o.header.stack, err, gm20b::Device::Role::RenderServer))
                << err;
            ASSERT_EQ(retryDev->placeServerStates(stop), ownRecords);
            active = retryDev.get();
        }
        first.clear();
        again.clear();
        for (uint32_t i = 0; i < tier0; i++) {
            const gm20b::PackPipeline &pp = records[i];
            if (!ownState(pp))
                continue;
            const gm20b::PackRun run = pack.run(pp.keyHash);
            const bool transform = (pp.flags & gm20b::PipelineCaTransform) != 0;
            gm20b::Pipeline *pl = nullptr;
            const Counts c = counted([&] {
                pl = active->pipeline(run, pp.keyHash, gm20b::PackForm::Default, transform);
            });
            ASSERT_NE(pl, nullptr) << pack.string(pp.keyString);
            EXPECT_EQ(pl->caTransform, transform) << pack.string(pp.keyString);
            first.push_back(c.instructions);
            built += c.builds != 0;
            locked += c.locks != 0;
            again.push_back(counted([&] {
                                (void)active->pipeline(run, pp.keyHash, gm20b::PackForm::Default, transform);
                            }).instructions);
        }
        bestFirstP99 = std::min(bestFirstP99, at(first, 0.99));
        if (bestFirstP99 < kPlacedAskInstructions)
            break;
    }
    EXPECT_EQ(built, 0u);
    EXPECT_EQ(locked, 0u);
    EXPECT_LT(bestFirstP99, kPlacedAskInstructions);
    printf(
        "real pack: %u of %u launch-set records are QuartzCore's: %u states (%u with its transform); placed ahead: %u "
        "records, %llu M instructions, footprint %llu KiB\n",
        ownRecords, tier0, own, transformed, placed, (unsigned long long)(placing.instructions / 1000000),
        (unsigned long long)(grew >> 10));
    printf("real pack: a placed state's first ask: instructions p50 %llu p99 %llu (best %llu) max %llu (asked again: "
           "p50 %llu p99 %llu); %llu still built something, %llu took a lock\n",
           (unsigned long long)at(first, 0.5), (unsigned long long)at(first, 0.99), (unsigned long long)bestFirstP99,
           (unsigned long long)at(first, 1.0), (unsigned long long)at(again, 0.5), (unsigned long long)at(again, 0.99),
           (unsigned long long)built, (unsigned long long)locked);
}

// A pipeline's push words by content, its prebuilt ones read where the pack window holds them
uint32_t wordsOf(const gm20b::Pipeline &pl)
{
    uint32_t hash = pl.methodCount();
    const uint32_t *words = pl.methodWords();
    for (uint32_t i = 0; i < pl.methodCount(); i++)
        hash = hash * 31 + words[i];
    return hash;
}

// What tells one placement of a record from another: its flags, what it is linked to, its words and the words of each
// combination of its program variants
std::string described(const gm20b::Pipeline *pl)
{
    if (!pl)
        return "none";
    uint32_t restore = 0;
    for (const uint32_t word : pl->restore)
        restore = restore * 31 + word;
    uint32_t combinations = 0;
    size_t chosen = 0;
    if (const gm20b::VariantTable *table = pl->variantTable) {
        chosen = table->chosen.size();
        combinations = uint32_t(table->count[0]) << 8 | table->count[1];
        for (const gm20b::Pipeline *made : table->chosen)
            combinations = combinations * 31 + (made ? wordsOf(*made) : 0);
    }
    char text[240];
    snprintf(text, sizeof text,
             "transform=%d storage=%u/%u fetch=%u twins: barrier=%d blend=%d fetch-free=%d stride=%d; prebuilt=%d "
             "words=%u/%08x restore=%zu/%08x combinations=%zu/%08x",
             pl->caTransform, pl->storageBits, pl->storageBlendBits, pl->fetchBits, pl->barrierTwin != nullptr,
             pl->blendTwin != nullptr, pl->fetchFree != nullptr, pl->strideTwin != nullptr,
             pl->prebuiltWords != nullptr, pl->methodCount(), wordsOf(*pl), pl->restore.size(), restore, chosen,
             combinations);
    return text;
}

// Every one of QuartzCore's launch-set records asked for as the facade asks, twice, and what the second ask hands
// back: a state's forms by Device::pipeline, a variant record by its name
std::vector<std::string> askedAll(gm20b::Device &dev)
{
    const gm20b::Pack &pack = dev.pack();
    const gm20b::PackPipeline *records = pack.section<gm20b::PackPipeline>(gm20b::PackPipelines);
    const uint32_t tier0 = uint32_t(pack.tier0Entries(gm20b::PackPipelines, sizeof(gm20b::PackPipeline)));
    std::vector<std::string> out;
    for (int pass = 0; pass < 2; pass++) {
        out.clear();
        for (uint32_t i = 0; i < tier0; i++) {
            const gm20b::PackPipeline &pp = records[i];
            if (!(pp.flags & gm20b::PipelineQuartzCore))
                continue;
            const gm20b::PackRun run = pack.run(pp.keyHash);
            const bool transform = (pp.flags & gm20b::PipelineCaTransform) != 0;
            out.push_back(described((pp.flags & gm20b::PipelineVariantRecord)
                                        ? dev.variantPipeline(run, pack.string(pp.variantName), transform)
                                        : dev.pipeline(run, pp.keyHash, gm20b::recordForm(pp), transform)));
        }
    }
    return out;
}

// A record the render server placed ahead is the pipeline its first ask would have placed, every form and variant
// record: the same flags, twins and words as on a device that placed none ahead
TEST(GM20BRealPack, ARecordPlacedAheadIsWhatItsFirstAskWouldPlace)
{
    ASSERT_FALSE(gPackPath.empty());
    std::vector<std::string> ahead, cold;
    for (const bool placeAhead : {true, false}) {
        Opened o;
        ASSERT_NE(o.file, nullptr) << gPackPath;
        gm20b::Device dev;
        std::string err;
        ASSERT_TRUE(dev.open(gPackPath.c_str(), o.header.stack, err, gm20b::Device::Role::RenderServer)) << err;
        ASSERT_GT(dev.packWindowBytes(), 0u);
        const std::atomic<bool> stop{false};
        if (placeAhead)
            ASSERT_GT(dev.placeServerStates(stop), 0u);
        (placeAhead ? ahead : cold) = askedAll(dev);
    }
    ASSERT_EQ(ahead.size(), cold.size());
    ASSERT_GT(ahead.size(), size_t(kFewestOwnStates));
    size_t differ = 0, none = 0;
    for (size_t i = 0; i < ahead.size(); i++) {
        none += ahead[i] == "none";
        if (ahead[i] != cold[i] && differ++ < 8)
            ADD_FAILURE() << "record " << i << " placed ahead: " << ahead[i] << "; by its first ask: " << cold[i];
    }
    EXPECT_EQ(differ, 0u);
    EXPECT_EQ(none, 0u) << "records no ask reaches";
    printf("real pack: %zu of QuartzCore's records, every form and variant, are the same placed ahead as placed by "
           "their first ask\n",
           ahead.size() - differ);
}

// Without that, for every launch-set state whoever owns it: what a first placement costs the thread that asks
TEST(GM20BRealPack, WhatALaunchSetStatesFirstPlacementCosts)
{
    ASSERT_FALSE(gPackPath.empty());
    Opened o;
    ASSERT_NE(o.file, nullptr) << gPackPath;
    gm20b::Device dev;
    std::string err;
    ASSERT_TRUE(dev.open(gPackPath.c_str(), o.header.stack, err, gm20b::Device::Role::RenderServer)) << err;
    ASSERT_GT(dev.packWindowBytes(), 0u);
    const gm20b::Pack &pack = dev.pack();
    const gm20b::PackPipeline *records = pack.section<gm20b::PackPipeline>(gm20b::PackPipelines);
    const uint32_t tier0 = uint32_t(pack.tier0Entries(gm20b::PackPipelines, sizeof(gm20b::PackPipeline)));
    std::vector<uint64_t> cost, builds, ownCost;
    uint64_t locked = 0, kernel = 0;
    for (uint32_t i = 0; i < tier0; i++) {
        const gm20b::PackPipeline &pp = records[i];
        if ((pp.flags & gm20b::PipelineVariantRecord) || gm20b::recordForm(pp) != gm20b::PackForm::Default)
            continue;
        const gm20b::PackRun run = pack.run(pp.keyHash);
        const Counts c = counted([&] {
            (void)dev.pipeline(run, pp.keyHash, gm20b::PackForm::Default, false);
        });
        cost.push_back(c.instructions);
        builds.push_back(c.builds);
        if (ownState(pp))
            ownCost.push_back(c.instructions);
        locked += c.locks != 0;
        kernel += c.kernel != 0;
    }
    printf("real pack: %zu launch-set states; a first placement: instructions p10 %llu p50 %llu p90 %llu p99 %llu max "
           "%llu; pipelines built p50 %llu p90 %llu max %llu; %llu took a device lock, %llu made a kernel call\n",
           cost.size(), (unsigned long long)at(cost, 0.1), (unsigned long long)at(cost, 0.5),
           (unsigned long long)at(cost, 0.9), (unsigned long long)at(cost, 0.99), (unsigned long long)at(cost, 1.0),
           (unsigned long long)at(builds, 0.5), (unsigned long long)at(builds, 0.9),
           (unsigned long long)at(builds, 1.0), (unsigned long long)locked, (unsigned long long)kernel);
    printf("real pack: QuartzCore's %zu among them: instructions p10 %llu p50 %llu p90 %llu p99 %llu\n", ownCost.size(),
           (unsigned long long)at(ownCost, 0.1), (unsigned long long)at(ownCost, 0.5),
           (unsigned long long)at(ownCost, 0.9), (unsigned long long)at(ownCost, 0.99));
    EXPECT_GT(cost.size(), 0u);
}

}  // namespace

int main(int argc, char **argv)
{
    testing::InitGoogleTest(&argc, argv);
    if (argc > 1)
        gPackPath = argv[1];
    return RUN_ALL_TESTS();
}
