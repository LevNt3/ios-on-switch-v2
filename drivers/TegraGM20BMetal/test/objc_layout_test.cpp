// SPDX-License-Identifier: MIT
#include "../objc_layout.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

// Metal's own render pass descriptor ivars as macOS 27's runtime encodes them (ivar_getTypeEncoding): the descriptor's
// _private at +48 of a 256-byte instance, an attachment's _private at +8 of a 184-byte one
const char *kDescriptorPrivate =
    "{MTLRenderPassDescriptorPrivate=\"attachments\"@\"MTLRenderPassColorAttachmentDescriptorArrayInternal\""
    "\"visibilityResultBuffer\"@\"<MTLBuffer>\"\"renderTargetWidth\"Q\"renderTargetHeight\"Q"
    "\"defaultColorSampleCount\"Q\"fineGrainedBackgroundVisibilityEnabled\"B\"skipEmptyTilesOnClearEnabled\"B"
    "\"ditherEnabled\"B\"openGLModeEnabled\"B\"renderTargetArrayLength\"Q\"tileWidth\"Q\"tileHeight\"Q"
    "\"\"(?=\"defaultSampleCount\"Q\"defaultRasterSampleCount\"Q)\"imageBlockSampleLength\"Q"
    "\"threadgroupMemoryLength\"Q\"customSamplePositions\"[8{?=\"x\"f\"y\"f}]\"numCustomSamplePositions\"Q"
    "\"rasterizationRateMap\"@\"<MTLRasterizationRateMap>\"\"sampleBufferAttachments\""
    "@\"MTLRenderPassSampleBufferAttachmentDescriptorArrayInternal\"\"pointCoordYFlipEnabled\"B"
    "\"visibilityResultType\"q\"supportColorAttachmentMapping\"B\"useExplicitRenderTargetDimensions\"B}";
const char *kAttachmentPrivate =
    "{MTLRenderPassAttachmentDescriptorPrivate=\"texture\"@\"<MTLTextureImplementation>\"\"level\"Q\"slice\"Q"
    "\"depthPlane\"Q\"loadAction\"Q\"storeAction\"Q\"storeActionOptions\"Q\"clearColor\"{?=\"red\"d\"green\"d"
    "\"blue\"d\"alpha\"d}\"clearDepth\"d\"clearStencil\"I\"stencilResolveFilter\"Q\"resolveTexture\""
    "@\"<MTLTextureImplementation>\"\"resolveLevel\"Q\"resolveSlice\"Q\"resolveDepthPlane\"Q\"resolveFilter\"Q"
    "\"width\"Q\"height\"Q\"yInvert\"B}";

TEST(GM20BObjcLayout, TheDescriptorsPrivateStructFillsItsInstance)
{
    std::vector<gm20b::objc::Field> fields;
    size_t size = 0;
    ASSERT_TRUE(gm20b::objc::structFields(kDescriptorPrivate, fields, size));
    EXPECT_EQ(size, 256u - 48u);
    const auto *attachments = gm20b::objc::field(fields, "attachments", '@');
    const auto *samples = gm20b::objc::field(fields, "sampleBufferAttachments", '@');
    const auto *map = gm20b::objc::field(fields, "rasterizationRateMap", '@');
    ASSERT_TRUE(attachments && samples && map);
    EXPECT_EQ(attachments->offset, 0u);
    EXPECT_EQ(gm20b::objc::field(fields, "renderTargetArrayLength")->offset, 48u);
    EXPECT_EQ(gm20b::objc::field(fields, "customSamplePositions")->size, 64u);
    EXPECT_EQ(map->offset, 168u);
    EXPECT_EQ(samples->offset, 176u);
    EXPECT_EQ(gm20b::objc::field(fields, "useExplicitRenderTargetDimensions")->offset, 201u);
}

TEST(GM20BObjcLayout, AnAttachmentsPrivateStructFillsItsInstance)
{
    std::vector<gm20b::objc::Field> fields;
    size_t size = 0;
    ASSERT_TRUE(gm20b::objc::structFields(kAttachmentPrivate, fields, size));
    EXPECT_EQ(size, 184u - 8u);
    EXPECT_EQ(gm20b::objc::field(fields, "texture", '@')->offset, 0u);
    EXPECT_EQ(gm20b::objc::field(fields, "clearColor", '{')->size, 32u);
    EXPECT_EQ(gm20b::objc::field(fields, "clearStencil")->offset, 96u);
    EXPECT_EQ(gm20b::objc::field(fields, "resolveTexture", '@')->offset, 112u);
    EXPECT_EQ(gm20b::objc::field(fields, "yInvert")->offset, 168u);
}

// A bare object field's quoted text after it is the next field's name, not a class name
TEST(GM20BObjcLayout, AnObjectWithNoClassNameIsFollowedByTheNextFieldsName)
{
    std::vector<gm20b::objc::Field> fields;
    size_t size = 0;
    ASSERT_TRUE(gm20b::objc::structFields("{S=\"a\"@\"b\"Q\"c\"@\"NSObject\"}", fields, size));
    ASSERT_EQ(fields.size(), 3u);
    EXPECT_EQ(fields[1].name, "b");
    EXPECT_EQ(fields[1].offset, 8u);
    EXPECT_EQ(fields[2].offset, 16u);
    EXPECT_EQ(size, 24u);
}

TEST(GM20BObjcLayout, WhatTheEncodingCannotLayOutIsRefused)
{
    std::vector<gm20b::objc::Field> fields;
    size_t size = 0;
    EXPECT_FALSE(gm20b::objc::structFields("{S=\"a\"b3\"b\"Q}", fields, size));
    EXPECT_FALSE(gm20b::objc::structFields("{S=\"a\"{Incomplete}}", fields, size));
    EXPECT_FALSE(gm20b::objc::structFields("Q", fields, size));
    EXPECT_TRUE(gm20b::objc::structFields("{S=\"p\"^{Incomplete}\"c\"c}", fields, size));
    EXPECT_EQ(size, 16u);
    EXPECT_TRUE(gm20b::objc::structFields("{S=\"p\"^v\"c\"c}", fields, size));
    EXPECT_EQ(size, 16u);
}

TEST(GM20BObjcLayout, AnonymousUnionsAndBitfieldUnionsExposePlainMembers)
{
    const char *kTexturePrivate =
        "{MTLTextureDescriptorPrivate=\"textureType\"Q\"pixelFormat\"Q\"width\"Q\"height\"Q\"depth\"Q"
        "\"mipmapLevelCount\"Q\"sampleCount\"Q\"arrayLength\"Q\"zeroFill\"B\"rotation\"Q\"framebufferOnly\"B"
        "\"isDrawable\"B\"swizzle\"I\"writeSwizzleEnabled\"B\"compressionMode\"Q\"\"(?=\"textureUsage\"Q\"usage\"Q)"
        "\"resourceOptions\"Q\"sparseSurfaceDefaultValue\"Q\"allowGPUOptimizedContents\"B\"forceResourceIndex\"B"
        "\"resourceIndex\"Q\"protectionOptions\"Q\"compressionFootprint\"Q\"compressionType\"q"
        "\"colorSpaceConversionMatrix\"Q\"writeAccessPattern\"q\"placementSparsePageSize\"q\"resolvedUsage\"Q"
        "\"cpuCacheMode\"Q\"storageMode\"Q}";
    std::vector<gm20b::objc::Field> fields;
    size_t size = 0;
    ASSERT_TRUE(gm20b::objc::structFields(kTexturePrivate, fields, size));
    EXPECT_EQ(size, 232u - 16u);
    ASSERT_NE(gm20b::objc::field(fields, "usage", 'Q'), nullptr);
    ASSERT_NE(gm20b::objc::field(fields, "storageMode", 'Q'), nullptr);
    ASSERT_NE(gm20b::objc::field(fields, "swizzle", 'I'), nullptr);

    const char *kBitfieldUnion =
        "{P=\"a\"Q\"\"(?=\"miscHash\"[2I]\"\"{?=\"x\"b2\"y\"b1})\"pad\"^v\"label\"@\"NSString\"}";
    EXPECT_FALSE(gm20b::objc::structFields(kBitfieldUnion, fields, size));
    ASSERT_TRUE(gm20b::objc::structFieldsAllowBitfieldUnions(kBitfieldUnion, fields, size));
    EXPECT_EQ(size, 32u);
    ASSERT_NE(gm20b::objc::field(fields, "miscHash", '['), nullptr);
    EXPECT_EQ(gm20b::objc::field(fields, "miscHash", '[')->offset, 8u);
    ASSERT_NE(gm20b::objc::field(fields, "label", '@'), nullptr);
    EXPECT_EQ(gm20b::objc::field(fields, "label", '@')->offset, 24u);
    EXPECT_FALSE(gm20b::objc::structFieldsAllowBitfieldUnions("{P=\"\"(?=\"\"{?=\"x\"b2})}", fields, size));
}

}  // namespace
