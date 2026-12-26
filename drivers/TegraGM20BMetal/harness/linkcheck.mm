// SPDX-License-Identifier: MIT
// linkcheck: a render state whose fragment function calls a visible function the pipeline links (MTLLinkedFunctions, as
// iconservicesagent's custom effects do) made by the direct compile (runtime/TegraGM20BMetalDirect.h). Its record must be the one of the
// same function with the callee inline (the translator links the callee's AIR and inlines it), and the state without its linked
// function refused.
// usage: linkcheck <pack.bin> <caller.metallib> <callee.metallib> (test/linked/*.metal)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>
#include "../TegraGM20BMetalDirect.h"
#include "../TegraGM20BMetalOffline.h"
#include "../direct_stage_cache.h"
#include "../pack.h"

namespace {

constexpr const char *kKey = "samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0";

MTLRenderPipelineDescriptor *descriptor(id<MTLLibrary> caller, NSString *fragment, id<MTLFunction> linked)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [caller newFunctionWithName:@"linked_vert"];
    d.fragmentFunction = [caller newFunctionWithName:fragment];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    if (linked) {
        MTLLinkedFunctions *functions = [MTLLinkedFunctions linkedFunctions];
        functions.functions = @[ linked ];
        d.fragmentLinkedFunctions = functions;
    }
    return d;
}

bool sameProgram(const gm20b::CapturedProgram &a, const gm20b::CapturedProgram &b)
{
    return a.image == b.image && a.data == b.data && a.cbufTypes == b.cbufTypes;
}

}  // namespace

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 4) {
            fprintf(stderr, "usage: linkcheck <pack.bin> <caller.metallib> <callee.metallib>\n");
            return 2;
        }
        id<MTLDevice> dev = (id<MTLDevice>)[GM20BOfflineDevice new];
        gm20b::Pack pack;
        std::string err;
        if (!pack.load(argv[1], 0, err)) {
            fprintf(stderr, "linkcheck: %s\n", err.c_str());
            return 1;
        }
        NSError *error = nil;
        id<MTLLibrary> caller = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&error];
        id<MTLLibrary> callee = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[3])] error:&error];
        id<MTLFunction> custom = [callee newFunctionWithName:@"custom_fn"];
        if (!caller || !custom) {
            fprintf(stderr, "linkcheck: libraries unread\n");
            return 1;
        }
        gm20b::DirectStageCache cache;
        gm20b::Direct direct(gm20b::PackRules::of(pack), false, offline::translator());
        cache.attach(direct);
        gm20b::RuntimeRecord linked, inlined, unlinked;
        std::string whyLinked, whyInlined, whyUnlinked;
        const gm20b::CompileOutcome made =
            direct.make(descriptor(caller, @"linked_frag", custom), kKey, linked, whyLinked);
        const gm20b::CompileOutcome inl =
            direct.make(descriptor(caller, @"inline_frag", nil), kKey, inlined, whyInlined);
        const gm20b::CompileOutcome alone =
            direct.make(descriptor(caller, @"linked_frag", nil), kKey, unlinked, whyUnlinked);
        int failed = 0;
        if (made != gm20b::CompileOutcome::Made || inl != gm20b::CompileOutcome::Made) {
            printf("FAIL: not made (linked: %s; inline: %s)\n", whyLinked.c_str(), whyInlined.c_str());
            return 1;
        }
        if (!sameProgram(linked.programs[1], inlined.programs[1])) {
            printf("FAIL: the linked state's fragment program is not the inline one's (%zu and %zu bytes)\n",
                   linked.programs[1].image.size(), inlined.programs[1].image.size());
            failed = 1;
        }
        if (!sameProgram(linked.programs[0], inlined.programs[0]) || linked.blob != inlined.blob ||
            memcmp(linked.pipeline.entry, inlined.pipeline.entry, sizeof linked.pipeline.entry) ||
            gm20b::entryCount(linked.pipeline) != gm20b::entryCount(inlined.pipeline)) {
            printf("FAIL: the linked state's record is not the inline one's\n");
            failed = 1;
        }
        if (alone != gm20b::CompileOutcome::Refused || whyUnlinked.find("LinkedFunction") == std::string::npos) {
            printf("FAIL: the state without its linked function was not refused for it (%s)\n", whyUnlinked.c_str());
            failed = 1;
        }
        printf("linkcheck: linked state made, fragment program %zu bytes, %s the inline function's; unlinked refused: "
               "%s\n",
               linked.programs[1].image.size(), failed ? "NOT" : "byte for byte", whyUnlinked.c_str());
        return failed;
    }
}
