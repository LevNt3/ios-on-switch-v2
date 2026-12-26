// SPDX-License-Identifier: MIT
// The system shader compiler's engine (compiler_engine.h, the translator alone: TegraGM20BMetalOffline.h), run in a
// process of its own: it makes a record of every kind a sample of the corpus's states asks for, render and compute,
// refusing only the build's refused function, and each sampled kernel's and render state's reflection is the one this
// Mac's Metal gives the same functions.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "TegraGM20BCompilerABI.h"
#include "bazel/testing/fresh_process.h"
#include "compiler_requests.h"
#include "../compiler/compiler_engine.h"
#include "../compiler/compiler_record.h"
#include "../gm20b_cache.h"
#include "../compile_request.h"
#include "../pack.h"
#include "../record_layout.h"
#include "../TegraGM20BMetalCompileRequest.h"
#include "../TegraGM20BMetalReflection.h"
#include "../reflection_blob.h"
#include "reflection_compare.h"

#include <gtest/gtest.h>
#include <fstream>
#include <regex>
#include <set>

namespace {

std::string dir()
{
    const char *tmp = getenv("TEST_TMPDIR");
    return tmp ? tmp : "/tmp";
}

std::string root()
{
    return compiler_test::systemRoot(getenv("SWITCH_QUARTZCORE"));
}

// The sample: every corpus state linking functions, a few of each other kind, a stride through the rest, a RenderBox
// state's cubic and test-class variants as the device asked for them, the written-format variants the corpus names, Core
// Animation state into b3a8 amplified, states blending an extended-range colour, multisampled VectorKit ground states,
// kernels at an edge of their grid, Core Animation states that may fetch their attachment over a depth attachment and
// multisampled (their storage forms), and a state of the function the build's libraries refuse
// (SWITCH_REFUSED_FRAGMENT_FUNCTION).
// Each kind is drawn from lines both crawls' libraries hold, but for the private linked functions, which only iOS 27's
// libraries have.
std::vector<std::string> sample()
{
    const std::vector<std::string> lines = compiler_test::corpusLines(getenv("SWITCH_CORPUS"));
    std::vector<std::string> out;
    std::map<std::string, size_t> taken;
    const auto take = [&](const std::string &kind, const std::string &line, size_t most) {
        if (taken[kind] < most && std::find(out.begin(), out.end(), line) == out.end()) {
            out.push_back(line);
            taken[kind]++;
        }
    };
    const std::regex linked(R"( \| (fp|vp|fl|vl) )"), msaa("samples=[24] "), depth("ds=(252|260)/"),
        samplers(R"( smp=\S)"), quartzKernel("^D .*QuartzCore"), atOrigin("edge=0,0,0 threads=0"),
        blendedXr(" c0=55[0-5]:15:1:");
    const auto atAnEdge = [&](const std::string &l) {
        return std::regex_replace(l, atOrigin, "edge=7,3,0 threads=1");
    };
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string &l = lines[i];
        const bool regionable = std::regex_search(l, atOrigin);
        if (std::regex_search(l, linked))
            take("linked", l, 8);
        if (l[0] == 'R' && std::regex_search(l, msaa))
            take("msaa", l, 4);
        if (l[0] == 'R' && std::regex_search(l, depth))
            take("depth", l, 6);
        if (l[0] == 'R' && l.find("samples=4 ") != std::string::npos &&
            l.find("| v DaVinci::ground_base_vertex ") != std::string::npos)
            take("VectorKit ground", l, 2);
#ifdef SWITCH_REFUSED_FRAGMENT_FUNCTION
        if (l[0] == 'R' && l.find("| f " SWITCH_REFUSED_FRAGMENT_FUNCTION " ") != std::string::npos)
            take("refused", l, 1);
#endif
        if (l[0] == 'D' && std::regex_search(l, samplers)) {
            take("samplers", l, 6);
            if (regionable && l.find(" lib=/System/") != std::string::npos)
                take("sampler kernel region", atAnEdge(l), 1);
        }
        if (std::regex_search(l, quartzKernel)) {
            take("kernel", l, 4);
            if (regionable)
                take("region", atAnEdge(l), 1);
        }
        if (i % 41 == 0)
            take("stride", l, 64);
        if (l.find("fc_framebuffer_fetch:53:01") != std::string::npos &&
            l.find("samples=1 topo=0 ds=0/0 ") != std::string::npos) {
            take("depth fetch", std::regex_replace(l, std::regex("ds=0/0 "), "ds=252/0 "), 3);
            take("multisampled fetch", std::regex_replace(l, std::regex("samples=1 "), "samples=4 "), 3);
        }
        if (l.find("| v primitive_image_vertex lib=/System/Library/PrivateFrameworks/RenderBox") != std::string::npos &&
            l.find("ds=260/260") != std::string::npos) {
            take("cubic", l + " | cubic s0:0000n t0:80", 1);
            take("tests", l + " | tests=3", 1);
        }
        if (l[0] == 'R' && l.find(" | wtex=") != std::string::npos)
            take("written", l, 2);
        if (l[0] == 'R' && std::regex_search(l, blendedXr))
            take("extended range", l, 8);
        if (l[0] == 'R' && l.find(" c0=550:") != std::string::npos && l.find("QuartzCore") != std::string::npos) {
            const std::string amplified =
                std::regex_replace(l, std::regex(" \\| v "), " amp=2 | v ", std::regex_constants::format_first_only);
            take("amplified", amplified, 1);
        }
    }
    return out;
}

std::vector<gm20b::CompileRequest> requests()
{
    compiler_test::Requests made(root());
    return made.of(sample());
}

// Each request's result and entry, `compile` making them, as `<name>.bin`: per request a u32 result and the entry
template <typename Compile> void writeEntries(const char *name, Compile compile)
{
    switch_compiler::SystemLibraries system(root());
    std::ofstream out(dir() + "/" + name + ".bin", std::ios::binary);
    for (const gm20b::CompileRequest &r : requests()) {
        switch_compiler::Prepared p;
        std::string entry, why;
        int32_t result = -1;
        if (switch_compiler::prepare(gm20b::encodeRequest(r), 0, system, p, why))
            result = compile(p, entry, why);
        const uint32_t head[2] = {uint32_t(result), uint32_t(entry.size())};
        out.write(reinterpret_cast<const char *>(head), sizeof head);
        out.write(entry.data(), std::streamsize(entry.size()));
    }
}

struct Made {
    int32_t result;
    std::string entry;
};

std::vector<Made> readEntries(const char *name)
{
    std::vector<Made> out;
    std::ifstream in(dir() + "/" + name + ".bin", std::ios::binary);
    for (uint32_t head[2]; in.read(reinterpret_cast<char *>(head), sizeof head);) {
        Made m{int32_t(head[0]), std::string(head[1], '\0')};
        in.read(m.entry.data(), std::streamsize(head[1]));
        out.push_back(std::move(m));
    }
    return out;
}

void viaTheEngine()
{
    switch_compiler::Engine engine;
    std::string why;
    ASSERT_TRUE(engine.open(0, {compiler_test::emptyPack(dir()), root(), {}}, why)) << why;
    writeEntries("engine", [&](const switch_compiler::Prepared &p, std::string &entry, std::string &failed) {
        return engine.compile(p, entry, failed);
    });
}

// Each sampled kernel's reflection as the shader compiler makes it (a Reflection request: the translator alone) and as
// this Mac's Metal gives it for the same function and pipeline descriptor, selector by selector
void reflectionsAsMetal()
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    ASSERT_TRUE(device != nil);
    switch_compiler::Engine engine;
    std::string why;
    ASSERT_TRUE(engine.open(0, {compiler_test::emptyPack(dir()), root(), {}}, why)) << why;
    const switch_compiler::Libraries libraries = compiler_test::deviceLibraries(device, root());
    switch_compiler::SystemLibraries system(root());
    std::set<std::string> states;
    for (gm20b::CompileRequest r : requests()) {
        switch_compiler::Prepared kernel;
        if (r.kind != gm20b::RequestKind::Kernel || !r.stages[0].constants.empty() ||
            !switch_compiler::prepare(gm20b::encodeRequest(r), 0, system, kernel, why))
            continue;
        const std::string state = kernel.packKey.substr(0, kernel.packKey.find(" | tg="));
        if (!states.insert(state).second)
            continue;
        id<MTLLibrary> library = libraries(r.libraries[r.stages[0].library], why);
        ASSERT_TRUE(library != nil) << why;
        MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
        d.computeFunction = [library newFunctionWithName:@(r.stages[0].function.c_str())];
        d.maxTotalThreadsPerThreadgroup = r.kernel.maxThreads;
        d.threadGroupSizeIsMultipleOfThreadExecutionWidth = r.kernel.multipleOfWidth;
        MTLComputePipelineReflection *metal = nil;
        NSError *error = nil;
        ASSERT_TRUE([device newComputePipelineStateWithDescriptor:d
                                                          options:MTLPipelineOptionArgumentInfo
                                                       reflection:&metal
                                                            error:&error] != nil)
            << state << ": " << (error ? error.localizedDescription.UTF8String : "");
        r.kind = gm20b::RequestKind::Reflection;
        r.key = gm20b::computeReflectionKey(0, state).key;
        switch_compiler::Prepared p;
        ASSERT_TRUE(switch_compiler::prepare(gm20b::encodeRequest(r), 0, system, p, why)) << why;
        std::string entry, blob;
        ASSERT_EQ(engine.compile(p, entry, why), TegraGM20BCompileMade) << state << ": " << why;
        bool made = false;
        ASSERT_TRUE(gm20b::decodeReflectionEntry(entry, p.content, made, blob) && made) << state << ": " << blob;
        id raw = gm20bReflectionOf(reinterpret_cast<const uint8_t *>(blob.data()), blob.size(), true);
        ASSERT_TRUE(raw != nil) << state;
        reflection_compare::expectSameList(metal.bindings, [raw bindings], state);
    }
    EXPECT_FALSE(states.empty()) << "the sample has no kernel of no constants";
    printf("%zu compute reflections compared\n", states.size());
}

// The sample's render states asked in their full form (RequestForm::Full), as a client asks once a state it made is
// placed: what each adds over its primary record (a fragment program's split, a program variant), written as
// `full.bin`. Each made record is also headed as its primary content, so the state's own lookup reads it.
void fullForms()
{
    switch_compiler::Engine engine;
    std::string why;
    ASSERT_TRUE(engine.open(0, {compiler_test::emptyPack(dir()), root(), {}}, why)) << why;
    switch_compiler::SystemLibraries system(root());
    uint32_t made = 0, split = 0, variants = 0;
    for (gm20b::CompileRequest r : requests()) {
        if (r.kind != gm20b::RequestKind::Render)
            continue;
        r.form = gm20b::RequestForm::Primary;
        switch_compiler::Prepared pp;
        std::string primaryEntry;
        if (!switch_compiler::prepare(gm20b::encodeRequest(r), 0, system, pp, why) ||
            engine.compile(pp, primaryEntry, why) != TegraGM20BCompileMade)
            continue;
        gm20b::RuntimeRecord primaryRec;
        std::string refusal;
        ASSERT_EQ(gm20b::decodeEntry(primaryEntry, pp.content, primaryRec, refusal), gm20b::RecordCache::Found::Record);

        r.form = gm20b::RequestForm::Full;
        switch_compiler::Prepared p;
        std::string entry;
        if (!switch_compiler::prepare(gm20b::encodeRequest(r), 0, system, p, why) ||
            engine.compile(p, entry, why) != TegraGM20BCompileMade)
            continue;
        gm20b::RuntimeRecord record, filed;
        ASSERT_EQ(gm20b::decodeEntry(entry, p.content, record, refusal), gm20b::RecordCache::Found::Record);
        const gm20b::RecordLayout placedLayout = gm20b::layoutOf(primaryRec);
        const gm20b::RecordLayout fullLayout = gm20b::layoutOf(record);
        if (const char *diff = gm20b::layoutDifference(placedLayout, fullLayout)) {
            std::string detail;
            if (!strcmp(diff, "pipeline record")) {
                const auto *a = reinterpret_cast<const uint8_t *>(&placedLayout.pipeline);
                const auto *b = reinterpret_cast<const uint8_t *>(&fullLayout.pipeline);
                for (size_t off = 0; off < sizeof(gm20b::PackPipeline); ++off) {
                    if (a[off] != b[off]) {
                        char buf[48];
                        snprintf(buf, sizeof buf, " @%zu:%02x!=%02x", off, a[off], b[off]);
                        detail += buf;
                    }
                }
            }
            ADD_FAILURE() << r.key << " primary vs full layout differs in " << diff << detail;
        }
        const std::string primary = switch_compiler::asPrimary(p, entry);
        ASSERT_EQ(gm20b::decodeEntry(primary, p.primaryContent, filed, refusal), gm20b::RecordCache::Found::Record);
        EXPECT_EQ(filed.variants.size(), record.variants.size());
        EXPECT_EQ(filed.split, record.split);
        made++;
        split += record.split;
        for (uint32_t i = 0; i < record.variants.size(); ++i)
            variants += !(record.variants[i].assume & gm20b::AssumeTurned);
    }
    printf("%u full forms made: %u split, %u program variants\n", made, split, variants);
    EXPECT_GT(made, 0u);
    EXPECT_GT(split, 0u) << "no state of the sample was split in its full form";
    EXPECT_GT(variants, 0u) << "no state of the sample got a program variant in its full form";
}

// A render state as a difference names it: its functions and its key's hash
std::string stateName(const gm20b::CompileRequest &r)
{
    const size_t f = gm20b::fragmentStage(r);
    char hash[24];
    snprintf(hash, sizeof hash, " #%016llx", (unsigned long long)gm20b::Pack::fnv(r.key.data(), r.key.size()));
    return r.stages[0].function + "/" + (f == gm20b::kNoStage ? std::string("-") : r.stages[f].function) + hash;
}

// Each sampled render state's reflection as the shader compiler makes it (a Reflection request of the state's key) and
// as this Mac's Metal gives it for the same functions and descriptor fields, selector by selector: vertex, fragment and
// tile bindings, isUsed and isActive one way (reflection_compare.h Options). A state of linked functions is left out,
// and so is one this Mac's Metal does not make (a function or a field of iOS alone), counted. It prints the GPU and OS
// that answered for Metal, every state by name with its key's prefix, and the differences summarised.
void renderReflectionsAsMetal()
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    ASSERT_TRUE(device != nil);
    printf("Metal of %s, %s\n", device.name.UTF8String,
           NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
    switch_compiler::Engine engine;
    std::string why;
    ASSERT_TRUE(engine.open(0, {compiler_test::emptyPack(dir()), root(), {}}, why)) << why;
    const switch_compiler::Libraries libraries = compiler_test::deviceLibraries(device, root());
    switch_compiler::SystemLibraries system(root());
    std::set<std::string> states;
    size_t unmade = 0;
    reflection_compare::Differences differences;
    const reflection_compare::Options usedOneWay{true};
    for (gm20b::CompileRequest r : requests()) {
        if (r.kind != gm20b::RequestKind::Render || gm20b::firstLinked(r) != r.stages.size() ||
            !states.insert(r.key).second)
            continue;
        std::vector<id<MTLFunction>> made;
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        MTLRenderPipelineReflection *metal = nil;
        NSError *error = nil;
        if (switch_compiler::functions(r, libraries, made, why)) {
            gm20b::applyFields(r.fields, d);
            d.vertexFunction = made[0];
            if (const size_t f = gm20b::fragmentStage(r); f != gm20b::kNoStage)
                d.fragmentFunction = made[f];
        }
        const std::string state = stateName(r);
        if (!d.vertexFunction || ![device newRenderPipelineStateWithDescriptor:d
                                                                       options:MTLPipelineOptionArgumentInfo
                                                                    reflection:&metal
                                                                         error:&error]) {
            printf("not made by this Mac's Metal: %s %s: %s\n", state.c_str(), r.key.substr(0, 160).c_str(),
                   error ? error.localizedDescription.UTF8String : why.c_str());
            unmade++;
            states.erase(r.key);
            continue;
        }
        printf("compared %s %s\n", state.c_str(), r.key.substr(0, 160).c_str());
        r.kind = gm20b::RequestKind::Reflection;
        switch_compiler::Prepared p;
        ASSERT_TRUE(switch_compiler::prepare(gm20b::encodeRequest(r), 0, system, p, why)) << state << ": " << why;
        std::string entry, blob;
        ASSERT_EQ(engine.compile(p, entry, why), TegraGM20BCompileMade) << state << ": " << why;
        bool reflected = false;
        ASSERT_TRUE(gm20b::decodeReflectionEntry(entry, p.content, reflected, blob) && reflected)
            << state << ": " << blob;
        id raw = gm20bReflectionOf(reinterpret_cast<const uint8_t *>(blob.data()), blob.size(), false);
        ASSERT_TRUE(raw != nil) << state;
        differences.state = state;
        reflection_compare::compareRender(metal, raw, usedOneWay, differences);
    }
    EXPECT_FALSE(states.empty()) << "this Mac's Metal made none of the sample's render states";
    printf("%zu render reflections compared, %zu states this Mac's Metal did not make, %zu differences; %zu bindings "
           "raw answers used and Metal's compiler unused (not judged):\n%s",
           states.size(), unmade, differences.found.size(), differences.usedOnlyByRaw.size(),
           reflection_compare::Differences::summary(differences.usedOnlyByRaw).c_str());
    EXPECT_TRUE(differences.found.empty()) << differences.found.size() << " differences\n"
                                           << reflection_compare::Differences::summary(differences.found);
}

// The shader compiler's reflection of render request `r` (a Reflection request of its key): the facade's object
id engineRenderReflection(switch_compiler::Engine &engine, gm20b::CompileRequest r, const std::string &state)
{
    switch_compiler::SystemLibraries system(root());
    r.kind = gm20b::RequestKind::Reflection;
    switch_compiler::Prepared p;
    std::string why, entry, blob;
    if (!switch_compiler::prepare(gm20b::encodeRequest(r), 0, system, p, why)) {
        ADD_FAILURE() << state << ": " << why;
        return nil;
    }
    if (engine.compile(p, entry, why) != TegraGM20BCompileMade) {
        ADD_FAILURE() << state << ": " << why;
        return nil;
    }
    bool reflected = false;
    if (!gm20b::decodeReflectionEntry(entry, p.content, reflected, blob) || !reflected) {
        ADD_FAILURE() << state << ": no reflection: " << blob;
        return nil;
    }
    return gm20bReflectionOf(reinterpret_cast<const uint8_t *>(blob.data()), blob.size(), false);
}

// The answers Metal gives a vertex binding that a rate map's data is reached through, printed for the record
void printRateMapBinding(id<MTLBinding> b)
{
    printf("  %s: type %lu", b.name.UTF8String, (unsigned long)b.type);
    if (b.type != MTLBindingTypeBuffer) {
        printf("\n");
        return;
    }
    id<MTLBufferBinding> buffer = (id<MTLBufferBinding>)b;
    printf(" data type %lu size %lu alignment %lu\n", (unsigned long)buffer.bufferDataType,
           (unsigned long)buffer.bufferDataSize, (unsigned long)buffer.bufferAlignment);
    for (MTLStructMember *m in buffer.bufferStructType.members) {
        printf("    %s at %lu: data type %lu, id %lu", m.name.UTF8String, (unsigned long)m.offset,
               (unsigned long)m.dataType, (unsigned long)m.argumentIndex);
        if (MTLPointerType *ptr = m.pointerType)
            printf(", element %lu, size %lu, alignment %lu, access %lu, argument buffer %d",
                   (unsigned long)ptr.elementType, (unsigned long)ptr.dataSize, (unsigned long)ptr.alignment,
                   (unsigned long)ptr.access, ptr.elementIsArgumentBuffer);
        printf("\n");
    }
}

// Weather's VFX particle functions hold a rasterization rate map's data in an argument buffer (`constant
// rasterization_rate_map_data *` at an argument id, which the AIR states with no size or alignment), and a function may
// bind it directly: the shader compiler's reflection of such a state is this Mac's Metal's, selector by selector. On
// 24B119 the device's own Weather states (testdata/weather_vfx_24B119.corpus, linked functions, which this Mac's Metal
// is not asked for) each have a reflection too.
void rateMapReflectionAsMetal()
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    ASSERT_TRUE(device != nil);
    printf("Metal of %s, %s\n", device.name.UTF8String,
           NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
    switch_compiler::Engine engine;
    std::string why;
    ASSERT_TRUE(engine.open(0, {compiler_test::emptyPack(dir()), root(), {}}, why)) << why;
    const std::string library = "/test/rate_map.metallib";
    compiler_test::Requests made(root(), {{library, getenv("SWITCH_RATE_MAP_METALLIB")}});
    const switch_compiler::Libraries libraries = compiler_test::deviceLibraries(device, root());
    reflection_compare::Differences differences;
    for (const char *vertex : {"rate_map_held_vertex", "rate_map_direct_vertex"}) {
        const std::string line = "R ok=1 samples=1 topo=0 ds=0/0 c0=70:15:0:1:0:0:1:0:0 | v " + std::string(vertex) +
                                 " lib=" + library + " | f rate_map_fragment lib=" + library;
        gm20b::CompileRequest r;
        ASSERT_TRUE(made.render(line, r, why)) << vertex << ": " << why;
        std::vector<id<MTLFunction>> functions;
        ASSERT_TRUE(switch_compiler::functions(r, libraries, functions, why)) << vertex << ": " << why;
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        gm20b::applyFields(r.fields, d);
        d.vertexFunction = functions[0];
        d.fragmentFunction = functions[gm20b::fragmentStage(r)];
        MTLRenderPipelineReflection *metal = nil;
        NSError *error = nil;
        ASSERT_TRUE([device newRenderPipelineStateWithDescriptor:d
                                                         options:MTLPipelineOptionArgumentInfo
                                                      reflection:&metal
                                                           error:&error] != nil)
            << vertex << ": this Mac's Metal made no state: " << (error ? error.localizedDescription.UTF8String : "");
        printf("%s, as Metal reflects it:\n", vertex);
        for (id<MTLBinding> b in metal.vertexBindings)
            printRateMapBinding(b);
        id raw = engineRenderReflection(engine, r, vertex);
        ASSERT_TRUE(raw != nil) << vertex;
        differences.state = vertex;
        reflection_compare::compareRender(metal, raw, reflection_compare::Options{true}, differences);
    }
    EXPECT_TRUE(differences.found.empty()) << differences.found.size() << " differences\n"
                                           << reflection_compare::Differences::summary(differences.found);
#ifdef SWITCH_WEATHER_VFX_STATES
    compiler_test::Requests system(root());
    size_t reflected = 0;
    for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_WEATHER_VFX"))) {
        gm20b::CompileRequest r;
        ASSERT_TRUE(system.render(line, r, why)) << line.substr(0, 160) << ": " << why;
        reflected += engineRenderReflection(engine, r, stateName(r)) != nil;
    }
    EXPECT_EQ(reflected, 4u) << "Weather's VFX states without a reflection";
#endif
}

}  // namespace

TEST(CompilerCompileOnly, AKernelsReflectionIsMetalsSelectorForSelector)
{
    ASSERT_FALSE(root().empty());
    switch_ios::test::ExpectPassesInFreshProcess(reflectionsAsMetal);
}

TEST(CompilerCompileOnly, ARenderStatesReflectionIsMetalsSelectorForSelector)
{
    ASSERT_FALSE(root().empty());
    switch_ios::test::ExpectPassesInFreshProcess(renderReflectionsAsMetal);
}

TEST(CompilerCompileOnly, AStatesFullFormHasTheSplitAndVariantsAPackBuildGivesIt)
{
    ASSERT_FALSE(root().empty());
    switch_ios::test::ExpectPassesInFreshProcess(fullForms);
}

TEST(CompilerCompileOnly, ARateMapsDataReflectsAsMetals)
{
    ASSERT_FALSE(root().empty());
    switch_ios::test::ExpectPassesInFreshProcess(rateMapReflectionAsMetal);
}

TEST(CompilerCompileOnly, ItMakesARecordOfEveryKindTheSampleAsks)
{
    ASSERT_FALSE(root().empty());
    switch_ios::test::ExpectPassesInFreshProcess(viaTheEngine);
    const std::vector<gm20b::CompileRequest> asked = requests();
    const std::vector<Made> engine = readEntries("engine");
    ASSERT_EQ(engine.size(), asked.size());
    switch_compiler::SystemLibraries system(root());
    std::map<std::string, size_t> covered;
    const std::regex blendedXr(" c0=55[0-5]:15:1:");
    for (size_t i = 0; i < asked.size(); ++i) {
        const gm20b::CompileRequest &r = asked[i];
        if (engine[i].result == TegraGM20BCompileRefused)
            covered["refused"]++;
        if (engine[i].result != TegraGM20BCompileMade)
            continue;
        switch_compiler::Prepared p;
        std::string why;
        ASSERT_TRUE(switch_compiler::prepare(gm20b::encodeRequest(r), 0, system, p, why)) << why;
        if (r.kind == gm20b::RequestKind::Kernel) {
            covered["kernel"]++;
            covered["kernel with textures and samplers"] += !r.kernel.textures.empty() && !r.kernel.samplers.empty();
            covered["region kernel"] += r.kernel.regionMode;
            continue;
        }
        gm20b::RuntimeRecord record;
        ASSERT_EQ(gm20b::decodeEntry(engine[i].entry, p.content, record, why), gm20b::RecordCache::Found::Record)
            << why;
        covered["render"]++;
        covered["constexpr samplers"] += !record.samplers.empty();
        covered["storage form"] += (record.pipeline.flags & gm20b::PipelineStorageMetadata) != 0;
        covered["cubic"] += !r.variant.cubic.empty();
        covered["test class"] += r.variant.fragmentTests != 0;
        covered["written"] += !r.variant.written.empty();
        // its RGBA16Float stand-in, which the ROP blends: no storage form for the blend
        covered["extended range blended by the ROP"] +=
            std::regex_search(r.key, blendedXr) &&
            !(record.pipeline.flags & (gm20b::PipelineStorageMetadata | gm20b::PipelineBarrierForm));
        covered["amplified"] += r.fields.amplification > 1;
        covered["multisampled"] += r.fields.samples > 1;
        covered["specialized"] += std::any_of(r.stages.begin(), r.stages.end(), [](const gm20b::RequestStage &s) {
            return !s.constants.empty();
        });
        covered["private linked"] += std::any_of(r.stages.begin(), r.stages.end(), [](const gm20b::RequestStage &s) {
            return s.tag == "fp" || s.tag == "vp";
        });
    }
    for (const char *kind : {"render", "constexpr samplers", "storage form", "cubic", "test class", "written",
                             "extended range blended by the ROP", "multisampled", "specialized", "kernel",
                             "kernel with textures and samplers", "region kernel"})
        EXPECT_GT(covered[kind], 0u) << "the sample made no " << kind << " record";
#if SWITCH_LIBRARIES_LINK_PRIVATE_FUNCTIONS
    EXPECT_GT(covered["private linked"], 0u) << "the sample made no private linked record";
#endif
#ifdef SWITCH_REFUSED_FRAGMENT_FUNCTION
    EXPECT_GT(covered["refused"], 0u) << "the sample made no refused record";
#else
    EXPECT_EQ(covered["refused"], 0u) << "a request was refused on a build that names no refused state: give the build "
                                         "its SWITCH_REFUSED_FRAGMENT_FUNCTION (test/BUILD.bazel)";
#endif
    std::string counts;
    for (const auto &[kind, n] : covered)
        counts += " " + kind + "=" + std::to_string(n);
    printf("%zu requests:%s\n", asked.size(), counts.c_str());
}
