// SPDX-License-Identifier: MIT
#pragma once
#import "TegraGM20BMetalInternal.h"
#import "TegraGM20BMetalPassCache.h"

// The render pass attachments the driver takes (TegraGM20BMetalEncoder.mm renderCommandEncoderWithDescriptor:)

// The pass's depth/stencil texture: its depth attachment's, else its stencil attachment's
id<MTLTexture> gm20bZetaAttachment(const SwitchMetalPassDesc &pass);
// Whether store action `a` resolves
bool gm20bResolvesStore(MTLStoreAction a);
// What a store action keeps of the attachment itself: a resolve's as DontCare (MultisampleResolve) or Store
MTLStoreAction gm20bKeptStore(MTLStoreAction a);
gm20b::StencilSample gm20bStencilPick(const SwitchMetalPassDesc &pass);
bool gm20bSeparateZeta(const SwitchMetalPassDesc &pass);

enum class SwitchMetalZetaForm : uint8_t {
    Raw,
    NotRaw,   // an attachment the driver holds no zeta of
    Unbuilt,  // a form not built (*why)
};
SwitchMetalZetaForm gm20bRawDepthStencil(const SwitchMetalPassDesc &pass, bool separate, const char **why);
const gm20b::Texture *gm20bZetaPart(SwitchMetalTexture *t, NSUInteger level, NSUInteger slice, gm20b::Texture &part);
uint32_t gm20bZetaPartTic(SwitchMetalTexture *t, NSUInteger level, NSUInteger slice, const gm20b::Texture &part);
bool gm20bRawResolve(SwitchMetalCommandBuffer *cb, const SwitchMetalPassDesc::Attachment &a, SwitchMetalTexture *from,
                     SwitchMetalPass::Color &facts);
bool gm20bFormatTarget(SwitchMetalTexture *x);
bool gm20bWholeViewTarget(SwitchMetalTexture *x);
const char *gm20bColorTargetMissing(SwitchMetalTexture *x, NSUInteger level, NSUInteger slice);
const char *gm20bColorPartMissing(SwitchMetalTexture *x, NSUInteger level, NSUInteger slice, bool resolving);
const char *gm20bPlanarTargetRefusal(SwitchMetalTexture *x, const SwitchMetalPassDesc::Attachment &a);
