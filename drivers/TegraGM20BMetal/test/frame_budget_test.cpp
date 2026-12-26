// SPDX-License-Identifier: MIT
// The frame path's budget, a step at a time, through the facade over the kernel model as the render server (the device
// opened by metal_prepare): the instructions each call Core Animation makes costs the thread that makes it, the submit
// worker's per pass and per draw with the model's own work taken off, and the kernel calls of a frame by who made them.
// Two shapes: a light frame (boot 21's scale animation: 15 passes, 90 draws) and a Control Center shaped one (117
// passes that change target every pass, each element's intermediates made from a heap and handed back). The kernel
// answers compression as the Switch's does, so the targets are compressed memory as the render server's are. Each step has a
// ceiling a little over what it measures, so it cannot creep, and a target in the owner's terms (frame_budget.h
// kInstructionsPerUs): the table printed and written to frame_budget.txt is the gap between them.
#include "frame_budget.h"
#include "../TegraGM20BMetal.h"

#import <IOSurface/IOSurface.h>

#include <gtest/gtest.h>

#include "bazel/testing/fresh_process.h"
#include "bazel/testing/source_text.h"

#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using namespace frame_budget;

enum Step {
    NewCommandBuffer,
    Enqueue,
    AddHandler,
    BeginPass,
    SetState,
    VertexBuffer,
    VertexBufferOffset,
    VertexBytes,
    FragmentBytes,
    TextureSampler,
    Scissor,
    DrawIndexed,
    EndPass,
    Commit,
    WaitScheduled,
    HeapTexture,
    HeapTextureFree,
    kSteps
};

// A step's name, its target in microseconds and each build's ceiling in instructions a call; 0: none
struct Budget {
    const char *name;
    double targetUs;
    uint64_t ceiling[kBuilds];
};

constexpr Budget kBudget[kSteps] = {
    {"new command buffer", 3, {6400, 6400, 6400}},
    {"enqueue", 0.5, {400, 290, 290}},
    {"add a completed handler", 0.5, {1900, 1900, 1900}},
    {"begin a pass", 1, {2600, 2600, 2600}},
    {"set the state", 0.5, {340, 340, 340}},
    {"set a vertex buffer", 0.5, {450, 450, 450}},
    {"set a vertex buffer's offset", 0.3, {260, 260, 260}},
    {"set vertex bytes", 0.3, {180, 180, 180}},
    {"set fragment bytes", 0.3, {170, 170, 170}},
    {"set a texture and sampler", 0.5, {620, 620, 620}},
    {"set the scissor", 0.3, {110, 110, 110}},
    {"draw indexed", 0.5, {1650, 1650, 1650}},
    {"end a pass", 1, {3800, 3800, 3800}},
    {"commit", 5, {14500, 14500, 14500}},
    // it spins and then blocks for the worker: its count is how long the worker took (59 to 12,879), not code of its own
    {"wait until scheduled", 5, {0, 0, 0}},
    {"new heap texture", 2, {3400, 3200, 3200}},
    {"hand a heap texture back", 1, {460, 420, 440}},
};

struct Meter {
    uint64_t spent[kSteps] = {};
    uint32_t calls[kSteps] = {};

    uint64_t total() const
    {
        uint64_t n = 0;
        for (uint64_t s : spent)
            n += s;
        return n;
    }
};

template <typename Call> void step(Meter &m, Step s, Call &&call)
{
    const uint64_t before = instructions();
    call();
    const uint64_t took = instructions() - before;
    m.spent[s] += took > readCost() ? took - readCost() : 0;
    m.calls[s]++;
}

// `passes` passes over four targets that repeat, `draws` draws spread over them sampling the target before, the last
// pass into the framebuffer
void lightFrame(Meter &m, id<MTLCommandBuffer> cb, int passes, int draws, uint32_t frame)
{
    GlassScene &s = glassScene();
    const auto runStep = [&](int st, auto &&fn) {
        step(m, Step(st), fn);
    };
    for (int p = 0; p < passes; p++) {
        const int mine = draws / passes + (p < draws % passes ? 1 : 0);
        id<MTLTexture> target =
            p == passes - 1 ? s.framebuffers[frame % s.framebuffers.size()] : s.targets[size_t(p) % s.targets.size()];
        recordGlassPass(cb, target, p < int(s.targets.size()), p ? s.targets[size_t(p - 1) % s.targets.size()] : nil,
                        mine, frame, s, runStep);
    }
}

void glassFrame(Meter &m, id<MTLCommandBuffer> cb, uint32_t frame, bool heap = true, int draws = 1,
                bool keptSources = false)
{
    recordGlassFrame(cb, frame, glassScene(), heap, keptSources, draws, [&](int st, auto &&fn) {
        step(m, Step(st), fn);
    });
}

struct Shape {
    int passes, draws;  // passes 0: the glass frame, of `draws` draws an element pass (-1: one)
    bool heap = true, keptSources = false;
};

// What one frame cost: the recording thread by step, the submit worker's instructions less the model's, and the kernel
// calls each made by method
struct Cost {
    Meter meter;
    uint64_t worker = UINT64_MAX, housekeeping = UINT64_MAX;
    uint64_t calls[kCallers][kMethods] = {};
    uint64_t fewestJobs = UINT64_MAX;  // the worker's jobs in the round and process that made fewest
    // other threads' chunk calls (allocation, map, bind, resource set) in the round and process that made fewest
    uint64_t fewestOtherChunkCalls = UINT64_MAX;
};

// `housekeepingTid`: the thread that makes compressed memory and trims what went idle (comp.cpp), 0 before it exists
// The calls that make a chunk: its allocation, CPU mapping, bind and the resource set made again
bool chunkCall(size_t method)
{
    return method == TegraGM20BMethodBoAlloc || method == TegraGM20BMethodMap || method == TegraGM20BMethodVmBind ||
           method == TegraGM20BMethodResourceSetCreate;
}

Cost frame(const Shape &shape, uint32_t number, uint64_t workerTid, uint64_t housekeepingTid = 0)
{
    const GlassOpened &o = glassOpened();
    Cost c;
    KernelCalls &k = kernelCalls();
    @autoreleasepool {
        k.reset();
        const uint64_t worker0 = threadInstructions(workerTid);
        const uint64_t housekeeping0 = housekeepingTid ? threadInstructions(housekeepingTid) : 0;
        id<MTLCommandBuffer> cb = nil;
        step(c.meter, NewCommandBuffer, [&] {
            cb = [o.queue commandBuffer];
        });
        step(c.meter, Enqueue, [&] {
            [cb enqueue];
        });
        step(c.meter, AddHandler, [&] {
            [cb addCompletedHandler:^(id<MTLCommandBuffer>){
            }];
        });
        if (shape.passes)
            lightFrame(c.meter, cb, shape.passes, shape.draws, number);
        else
            glassFrame(c.meter, cb, number, shape.heap, shape.draws < 0 ? 1 : shape.draws, shape.keptSources);
        step(c.meter, Commit, [&] {
            [cb commit];
        });
        step(c.meter, WaitScheduled, [&] {
            [cb waitUntilScheduled];
        });
        [cb waitUntilCompleted];
        EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
        const uint64_t worker1 = threadInstructions(workerTid);
        if (housekeepingTid)
            c.housekeeping = threadInstructions(housekeepingTid) - housekeeping0;
        if (worker0 != UINT64_MAX && worker1 != UINT64_MAX)
            c.worker = worker1 - worker0 - std::min(worker1 - worker0, k.modelWorker.load());
        for (int who = 0; who < kCallers; who++)
            for (size_t i = 0; i < kMethods; i++)
                c.calls[who][i] = k.calls[size_t(who)][i];
        c.fewestJobs = c.calls[CallerWorker][TegraGM20BMethodSubmitJob];
        c.fewestOtherChunkCalls = 0;
        for (size_t i = 0; i < kMethods; i++)
            if (chunkCall(i))
                c.fewestOtherChunkCalls += c.calls[CallerOther][i];
    }
    return c;
}

constexpr int kWarm = 8, kRounds = 24;
// The submit worker's ceilings, in instructions: a light frame, and a pass of the glass frame with all it encodes. What
// a pass and a draw more cost it is printed only: the difference of two frames' counts moves with how much of each
// the worker encoded before its commit.
constexpr double kWorkerLightFrame[kBuilds] = {820000, 720000, 690000},
                 kWorkerGlassPass[kBuilds] = {31000, 28500, 27500};

// Which kernel calls a frame makes is a count, not a cost: the most of each kind by each caller. How many jobs the
// worker cuts a frame into is a cost: it splits a committed range at the commit's turn where it had encoded ahead, more
// the further behind a busy host left it (up to 6 in one glass frame), so the fewest is kept.
void keepMostCalls(Cost &best, const Cost &c)
{
    for (int who = 0; who < kCallers; who++)
        for (size_t i = 0; i < kMethods; i++)
            best.calls[who][i] = std::max(best.calls[who][i], c.calls[who][i]);
    best.fewestJobs = std::min(best.fewestJobs, c.fewestJobs);
    best.fewestOtherChunkCalls = std::min(best.fewestOtherChunkCalls, c.fewestOtherChunkCalls);
}

// The cheapest of the measured rounds, each step and thread on its own: a busy host only ever adds. Kernel calls are a
// count, not a cost: the most of each kind any measured round made, so one round's call is never hidden by another's.
Cost fewest(const Shape &shape, uint64_t workerTid, uint64_t housekeepingTid)
{
    Cost best;
    for (uint64_t &s : best.meter.spent)
        s = UINT64_MAX;
    for (int round = 0; round < kWarm + kRounds; round++) {
        const Cost c = frame(shape, uint32_t(round), workerTid, housekeepingTid);
        if (round < kWarm)
            continue;
        for (int s = 0; s < kSteps; s++) {
            best.meter.spent[s] = std::min(best.meter.spent[s], c.meter.spent[s]);
            best.meter.calls[s] = c.meter.calls[s];
        }
        best.worker = std::min(best.worker, c.worker);
        best.housekeeping = round == kWarm ? c.housekeeping : std::max(best.housekeeping, c.housekeeping);
        keepMostCalls(best, c);
    }
    return best;
}

double perCall(const Meter &m, int s)
{
    return m.calls[s] ? double(m.spent[s]) / m.calls[s] : 0;
}

std::string callList(const uint64_t calls[kMethods])
{
    std::string out;
    char item[32];
    for (size_t i = 0; i < kMethods; i++)
        if (calls[i]) {
            snprintf(item, sizeof item, "%s%zu x%llu", out.empty() ? "" : ", ", i, (unsigned long long)calls[i]);
            out += item;
        }
    return out.empty() ? "none" : out;
}

uint64_t sum(const uint64_t calls[kMethods])
{
    uint64_t n = 0;
    for (size_t i = 0; i < kMethods; i++)
        n += calls[i];
    return n;
}

// One process's rounds are one sample of the host, and a busy host has read a step a tenth over in all of them ("end a
// pass" 4,121 against 3,800): each test is the cheapest of `kProcesses` fresh processes, each of which leaves what it
// measured in a file named by the test's process, each cost field by field as a busy host only ever adds, and each
// count the most any process made.
constexpr int kProcesses = 5;

void keepCheaper(Cost &best, const Cost &c)
{
    for (int s = 0; s < kSteps; s++)
        best.meter.spent[s] = std::min(best.meter.spent[s], c.meter.spent[s]);
    best.worker = std::min(best.worker, c.worker);
    best.housekeeping = std::min(best.housekeeping, c.housekeeping);
    keepMostCalls(best, c);
}

// A frame's kernel calls, each accounted by caller and kind, in the process and round that made the most:
// - none from the recording thread, which only enqueues;
// - from the submit worker its one writer promise and its jobs, and nothing else; two jobs in the frame that made fewest;
// - from any other thread at most one chunk made ahead (its allocation, CPU mapping, bind and the resource set made
//   again): the setBytes pool's grow, one in flight at a time, which a completion that left the pool at one chunk asks
//   for and which lands in a measured frame about 1 frame in 1,700 on a busy host (and did at 846a18d80 too); and
//   none at all in the frame that made fewest, so a chunk made and given back every frame cannot pass;
// - the memory release's queue is not the frame's: the host's memory pressure runs it. Its calls are printed only.
void expectFrameCalls(const Cost &c, const char *frame)
{
    EXPECT_EQ(sum(c.calls[CallerRecorder]), 0u)
        << frame << ": the recording thread called the kernel: " << callList(c.calls[CallerRecorder]);
    for (size_t i = 0; i < kMethods; i++) {
        if (i != TegraGM20BMethodSubmitJob)
            EXPECT_LE(c.calls[CallerWorker][i], i == TegraGM20BMethodWriterPromise ? 1u : 0u)
                << frame << ": the worker's method " << i;
    }
    EXPECT_LE(c.fewestJobs, 2u) << frame << ": the worker's jobs in its fewest frame";
    for (size_t i = 0; i < kMethods; i++)
        EXPECT_LE(c.calls[CallerOther][i], chunkCall(i) ? 1u : 0u) << frame << ": another thread's method " << i;
    EXPECT_EQ(c.fewestOtherChunkCalls, 0u) << frame << ": another thread made a chunk in every frame";
}

struct FrameCosts {
    Cost light, morePasses, moreDraws, glass, keptGlass, emptyGlass, emptyKeptGlass, keptSourceGlass;
};

void measureFrames(FrameCosts &costs)
{
    ASSERT_TRUE(countsInstructions()) << "this host counts no instructions: no step can be held to its ceiling";
    const GlassOpened &o = glassOpened();
    ASSERT_TRUE(o.device != nil && o.state != nil);
    watchKernel();
    (void)frame({15, 90}, 0, 0);
    const uint64_t worker = threadNamed("com.brunostjohn.switch.gm20b.submit");
    ASSERT_NE(worker, 0u);
    const uint64_t workerSoFar = threadInstructions(worker);
    ASSERT_TRUE(workerSoFar != UINT64_MAX && workerSoFar != 0) << "this host counts no other thread's instructions";

    (void)frame({0, -1}, 0, worker);
    const uint64_t housekeeping = threadNamed("com.brunostjohn.switch.gm20b.comp");
    ASSERT_NE(housekeeping, 0u);
    costs = {fewest({15, 90}, worker, housekeeping),       fewest({30, 90}, worker, housekeeping),
             fewest({15, 180}, worker, housekeeping),      fewest({0, -1}, worker, housekeeping),
             fewest({0, -1, false}, worker, housekeeping), fewest({0, 0}, worker, housekeeping),
             fewest({0, 0, false}, worker, housekeeping),  fewest({0, -1, true, true}, worker, housekeeping)};
    kernel_model::clearHooks();
}

TEST(GM20BFrameBudget, EachStepOfAFrameUnderItsCeiling)
{
    const FrameCosts costs = cheapestOfProcesses<FrameCosts>("frame_budget_frames", kProcesses, measureFrames,
                                                             [](FrameCosts &best, const FrameCosts &c) {
                                                                 keepCheaper(best.light, c.light);
                                                                 keepCheaper(best.morePasses, c.morePasses);
                                                                 keepCheaper(best.moreDraws, c.moreDraws);
                                                                 keepCheaper(best.glass, c.glass);
                                                                 keepCheaper(best.keptGlass, c.keptGlass);
                                                                 keepCheaper(best.emptyGlass, c.emptyGlass);
                                                                 keepCheaper(best.emptyKeptGlass, c.emptyKeptGlass);
                                                                 keepCheaper(best.keptSourceGlass, c.keptSourceGlass);
                                                             });
    const Cost &light = costs.light, &morePasses = costs.morePasses, &moreDraws = costs.moreDraws, &glass = costs.glass,
               &keptGlass = costs.keptGlass, &emptyGlass = costs.emptyGlass, &emptyKeptGlass = costs.emptyKeptGlass,
               &keptSourceGlass = costs.keptSourceGlass;
    const char *at = getenv("TEST_UNDECLARED_OUTPUTS_DIR");
    std::ofstream report(std::string(at ? at : harness::dir().c_str()) + "/frame_budget.txt");
    char line[768];
    const auto put = [&](const char *text) {
        report << text;
        fputs(text, stdout);
    };
    snprintf(line, sizeof line, "frame budget: the plugin's build, whose ceilings these are held to: %s\n",
             kBuildNames[kBuild]);
    put(line);
    put("frame budget: step | instructions a call (light, glass) | us a call at 1785 a us | target us | calls a frame "
        "(light, glass) | us a frame (light, glass)\n");
    for (int s = 0; s < kSteps; s++) {
        const double l = perCall(light.meter, s), g = perCall(glass.meter, s), worst = std::max(l, g);
        snprintf(line, sizeof line, "frame budget: %-30s | %7.0f %7.0f | %6.2f | %4.1f | %4u %4u | %7.1f %7.1f\n",
                 kBudget[s].name, l, g, worst / kInstructionsPerUs, kBudget[s].targetUs, light.meter.calls[s],
                 glass.meter.calls[s], double(light.meter.spent[s]) / kInstructionsPerUs,
                 double(glass.meter.spent[s]) / kInstructionsPerUs);
        put(line);
        if (const uint64_t ceiling = kBudget[s].ceiling[kBuild])
            EXPECT_LE(worst, double(ceiling)) << kBudget[s].name;
    }
    const double workerPass = (double(morePasses.worker) - double(light.worker)) / 15,
                 workerDraw = (double(moreDraws.worker) - double(light.worker)) / 90;
    snprintf(line, sizeof line,
             "frame budget: recording thread %.0f us a light frame, %.0f us a glass frame; submit worker %llu "
             "instructions a light frame (%.0f us), %llu a glass frame (%.0f us, %.0f a pass); a pass more %.0f "
             "instructions (%.1f us), a draw more %.0f (%.2f us)\n",
             double(light.meter.total()) / kInstructionsPerUs, double(glass.meter.total()) / kInstructionsPerUs,
             (unsigned long long)light.worker, double(light.worker) / kInstructionsPerUs,
             (unsigned long long)glass.worker, double(glass.worker) / kInstructionsPerUs, double(glass.worker) / 117,
             workerPass, workerPass / kInstructionsPerUs, workerDraw, workerDraw / kInstructionsPerUs);
    put(line);
    snprintf(line, sizeof line,
             "frame budget: kernel calls a light frame: recording thread %s; worker %s; other threads %s; memory "
             "release %s. A glass frame: recording thread %s; worker %s; other threads %s; memory release %s\n",
             callList(light.calls[CallerRecorder]).c_str(), callList(light.calls[CallerWorker]).c_str(),
             callList(light.calls[CallerOther]).c_str(), callList(light.calls[CallerRelease]).c_str(),
             callList(glass.calls[CallerRecorder]).c_str(), callList(glass.calls[CallerWorker]).c_str(),
             callList(glass.calls[CallerOther]).c_str(), callList(glass.calls[CallerRelease]).c_str());
    put(line);
    snprintf(line, sizeof line,
             "frame budget: a glass frame whose intermediates are kept textures: recording thread %.0f us, worker "
             "%llu instructions (%.0f a pass); one whose element passes draw nothing: recording thread %.0f us, worker "
             "%llu (%.0f a pass)\n",
             double(keptGlass.meter.total()) / kInstructionsPerUs, (unsigned long long)keptGlass.worker,
             double(keptGlass.worker) / 117, double(emptyGlass.meter.total()) / kInstructionsPerUs,
             (unsigned long long)emptyGlass.worker, double(emptyGlass.worker) / 117);
    put(line);
    snprintf(line, sizeof line,
             "frame budget: the worker's instructions a glass frame by what its element passes draw into and sample: "
             "fresh into fresh %llu, kept into kept %llu, kept sources into fresh targets %llu; drawing nothing: fresh "
             "%llu, kept %llu\n",
             (unsigned long long)glass.worker, (unsigned long long)keptGlass.worker,
             (unsigned long long)keptSourceGlass.worker, (unsigned long long)emptyGlass.worker,
             (unsigned long long)emptyKeptGlass.worker);
    put(line);
    snprintf(line, sizeof line,
             "frame budget: the housekeeping thread's most instructions in a frame: light %llu, glass %llu\n",
             (unsigned long long)light.housekeeping, (unsigned long long)glass.housekeeping);
    put(line);
    expectFrameCalls(light, "a light frame");
    expectFrameCalls(glass, "a glass frame");
    EXPECT_GT(light.worker, 0u) << "the worker's instructions read as none";
    EXPECT_LE(double(light.worker), kWorkerLightFrame[kBuild]);
    EXPECT_LE(double(glass.worker) / 117, kWorkerGlassPass[kBuild]);
}

// The objects a frame makes beside its command buffer: a memoryless attachment, a view of a texture under another
// format, the texture over a surface the device has seen, and a render state the pack holds
struct ObjectBudget {
    const char *name;
    double targetUs;
    uint64_t ceiling[kBuilds];
};

constexpr ObjectBudget kObjects[] = {
    {"new memoryless texture", 2, {2600, 2600, 2600}},
    {"new texture view", 2, {5900, 5900, 5900}},
    {"new texture over a known surface", 3, {10500, 10500, 10500}},
    {"new render state the pack holds", 3, {43500, 21200, 21000}},
};
constexpr size_t kObjectCount = sizeof kObjects / sizeof kObjects[0];

struct ObjectCosts {
    uint64_t makes[kObjectCount], frees[kObjectCount];
};

void measureObjects(ObjectCosts &costs)
{
    ASSERT_TRUE(countsInstructions()) << "this host counts no instructions: no object can be held to its ceiling";
    const GlassOpened &o = glassOpened();
    ASSERT_TRUE(o.device != nil && o.state != nil);
    GlassScene &s = glassScene();
    MTLTextureDescriptor *memoryless = glassDescriptor(kGlassWidth, kGlassHeight);
    memoryless.storageMode = MTLStorageModeMemoryless;
    memoryless.usage = MTLTextureUsageRenderTarget;
    IOSurfaceRef surface = s.framebuffers[0].iosurface;
    MTLTextureDescriptor *over = glassDescriptor(kGlassWidth, kGlassHeight);
    over.storageMode = MTLStorageModeShared;
    id (^const makers[kObjectCount])(void) = {^id{
        return [o.device newTextureWithDescriptor:memoryless];
}

,
    ^id {
        return [s.targets[0] newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
    },
    ^id {
        return [o.device newTextureWithDescriptor:over iosurface:surface plane:0];
    },
    ^id {
        return [o.device newRenderPipelineStateWithDescriptor:o.descriptor error:nil];
    },
};

for (size_t k = 0; k < kObjectCount; k++) {
    uint64_t makes = UINT64_MAX, frees = UINT64_MAX;
    for (int round = 0; round < kWarm + kRounds; round++)
        @autoreleasepool {
            const uint64_t a = instructions();
            id made = makers[k]();
            const uint64_t b = instructions();
            ASSERT_NE(made, nil) << kObjects[k].name;
            const uint64_t c = instructions();
            made = nil;
            const uint64_t d = instructions();
            if (round >= kWarm) {
                makes = std::min(makes, b - a - std::min(b - a, readCost()));
                frees = std::min(frees, d - c - std::min(d - c, readCost()));
            }
        }
    costs.makes[k] = makes;
    costs.frees[k] = frees;
}
}

TEST(GM20BFrameBudget, EachObjectAFrameMakesUnderItsCeiling)
{
    const ObjectCosts costs = cheapestOfProcesses<ObjectCosts>(
        "frame_budget_objects", kProcesses, measureObjects, [](ObjectCosts &best, const ObjectCosts &c) {
            for (size_t k = 0; k < kObjectCount; k++) {
                best.makes[k] = std::min(best.makes[k], c.makes[k]);
                best.frees[k] = std::min(best.frees[k], c.frees[k]);
            }
        });
    const char *at = getenv("TEST_UNDECLARED_OUTPUTS_DIR");
    std::ofstream report(std::string(at ? at : harness::dir().c_str()) + "/frame_budget_objects.txt");
    for (size_t k = 0; k < kObjectCount; k++) {
        const ObjectBudget &object = kObjects[k];
        char line[256];
        snprintf(line, sizeof line,
                 "frame budget: %-34s | %8llu instructions (%.1f us at 1785 a us), its release %llu (%.1f us) | "
                 "target %.0f us\n",
                 object.name, (unsigned long long)costs.makes[k], double(costs.makes[k]) / kInstructionsPerUs,
                 (unsigned long long)costs.frees[k], double(costs.frees[k]) / kInstructionsPerUs, object.targetUs);
        report << line;
        fputs(line, stdout);
        EXPECT_LE(costs.makes[k], object.ceiling[kBuild]) << object.name;
    }
}

// A debug build's recording thread does what a release one's does: no call of an encoder compiles work for
// diagnostics alone. A count only the rates line prints is a stats build's (SWITCH_METAL_STAT, off by default).
TEST(GM20BFrameBudget, AnEncodersCallsCarryNoDiagnosticOnlyWork)
{
    for (const char *file : {"../TegraGM20BMetalRenderEncoder.mm", "../TegraGM20BMetalBindings.mm"}) {
        const std::string source = switch_ios::test::SourceText(file);
        ASSERT_FALSE(source.empty()) << file;
        EXPECT_EQ(source.find("SWITCH_METAL_DIAGNOSTIC("), std::string::npos) << file;
        EXPECT_EQ(source.find("#if SWITCH_METAL_DIAGNOSTICS"), std::string::npos) << file;
        EXPECT_EQ(source.find("defined(SWITCH_DEBUG) || SWITCH_DEBUG"), std::string::npos) << file;
    }
}

}  // namespace
