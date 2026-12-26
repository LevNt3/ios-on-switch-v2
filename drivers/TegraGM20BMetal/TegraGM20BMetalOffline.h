// SPDX-License-Identifier: MIT
// Libraries and functions with no m2v runtime (translate/NativeMetalOffline.rs): made by the translator alone from a
// metallib's file or bytes, for the pack generator (where probe_states.h and kernel_shapes.h make a corpus line's state,
// so a state's key is made as before) and the shader compiler daemon; and the direct compile of a descriptor of them.
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <string>
#include <vector>
#include "TegraGM20BMetalDirect.h"
#include "translate/NativeMetalTranslate.h"

// The device calls the line parsers make of a library: newLibraryWithURL:error: and newLibraryWithData:error:, each a
// library of its own translator scope; and the shader compiler's newSealedLibraryWithURL:error: of a sealed system
// volume's library and newLibraryWithData:scope:error: of an app's, read in the app's scope (nmb_offline_scope_new).
// Each library reads its file or data in place.
@interface GM20BOfflineDevice : NSObject
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error;
- (id<MTLLibrary>)newSealedLibraryWithURL:(NSURL *)url error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data scope:(uint64_t)scope error:(NSError **)error;
@end

namespace offline {

// The direct compile's translation of descriptors of GM20BOfflineDevice's functions
gm20b::DirectTranslator translator();

// A GM20BOfflineDevice library's translator library, which the translator's own calls take (null for another's)
NmbOfflineLibrary *libraryHandle(id<MTLLibrary> library);

// Whether the m2v runtime makes a compute state of `descriptor` (of GM20BOfflineDevice's functions): its own compile
// device compiles the kernel. False with `why`.
bool kernelMade(MTLComputePipelineDescriptor *descriptor, std::string &why);

// The answers the runtime's compute prepare gives `descriptor`'s state (of GM20BOfflineDevice's functions): its
// maxTotalThreadsPerThreadgroup, threadExecutionWidth, staticThreadgroupMemoryLength and flags (pack.h PackComputeFacts).
// False with `why`.
bool kernelFacts(MTLComputePipelineDescriptor *descriptor, uint32_t facts[4], std::string &why);

// `d`'s descriptor as the bridge's offline exports take it, `linked` holding the handles it points into; false: a function
// of another device, or what the frontend does not represent
bool descriptorOf(MTLRenderPipelineDescriptor *d, NmbOfflineRenderPipelineDescriptor &p,
                  std::vector<NmbOfflineFunction *> &linked);
bool descriptorOf(MTLComputePipelineDescriptor *d, NmbOfflineComputePipelineDescriptor &p,
                  std::vector<NmbOfflineFunction *> &linked, std::vector<switch_linked_group_name> &groupNames);

// The reflection of `descriptor`'s state (of GM20BOfflineDevice's functions) as reflection_blob.h lays it out
// (TegraGM20BMetalOfflineReflection.mm): what the pack and the system shader compiler's store hold of it. False with `why`.
bool renderReflection(MTLRenderPipelineDescriptor *descriptor, std::string &blob, std::string &why);
bool computeReflection(MTLComputePipelineDescriptor *descriptor, std::string &blob, std::string &why);

}  // namespace offline
