// SPDX-License-Identifier: MIT
// A fresh texture's first contents on gm20b::Device (fresh_fill.h fillFresh), off the copy engine's methods the device
// submitted: every level of a mip chain is filled, level 0 (the texture itself, which chainLevelImage does not name)
// included, each at its own address with the pattern down to the levels whose shorter side is 16 and zeros below.
// Boots 19, 21 and 22's gpu.texture.fresh read bgra8_chain level 0 wrong alone (4096, 640, 4096 of 4096 texels): its fill
// skipped level 0, which kept the pool memory it was given.
#include "device_harness.h"
#include "../fresh_fill.h"
#include "../../../kits/SwitchGM20B/SwitchGM20B.h"
#include "../../../kits/SwitchGM20BEmit/SwitchGM20BPushDecode.h"
#include <map>
#include <vector>

namespace {

constexpr uint32_t kBGRA8 = 80;

using Fill = harness::CopyFillEvent;

class DeviceFreshFill : public harness::DeviceTest {
protected:
    static std::vector<Fill> fills(size_t before)
    {
        return harness::copyFills(before);
    }
};

TEST_F(DeviceFreshFill, EveryLevelOfAChainLevelZeroIncludedIsFilled)
{
    gm20b::Texture t;
    ASSERT_TRUE(dev.createMipTexture(64, 64, kBGRA8, 7, t));
    ASSERT_NE(t.chain, nullptr);
    ASSERT_EQ(t.chain->layout.levels, 7u);
    gm20b::FreshTexel texel;
    gm20b::CopyFill pattern, zero;
    ASSERT_TRUE(gm20b::freshPatternTexel(kBGRA8, texel));
    ASSERT_TRUE(gm20b::copyFillOf(texel.bytes, texel.size, pattern));
    const uint8_t zeros[16] = {};
    ASSERT_TRUE(gm20b::copyFillOf(zeros, 4, zero));
    ASSERT_NE(pattern.constA, zero.constA);
    const uint32_t patterned = gm20b::patternLevels(0x1 | 0x4, true, 64, 64, 7);
    ASSERT_EQ(patterned, 3u);

    const size_t before = kernel_model::model.jobs.size();
    gm20b::CommandBuffer *cb = dev.begin();
    ASSERT_NE(cb, nullptr);
    gm20b::BlitEncoder *b = cb->blit();
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(gm20b::fillFresh(*b, t, patterned, pattern, zero),
              uint64_t(64 * 64 + 32 * 32 + 16 * 16 + 8 * 8 + 16 + 4 + 1) * 4);
    b->end();
    uint32_t seqno = 0;
    ASSERT_TRUE(cb->commit(seqno));

    std::map<uint64_t, uint32_t> byLevel;
    for (const Fill &f : fills(before))
        byLevel[f.va] = f.constA;
    for (uint32_t level = 0; level < 7; level++) {
        const uint64_t va = t.chain->va + t.chain->layout.level[level].offset;
        const auto found = byLevel.find(va);
        ASSERT_NE(found, byLevel.end()) << "level " << level << " at 0x" << std::hex << va << " is not filled";
        EXPECT_EQ(found->second, level < patterned ? pattern.constA : zero.constA) << "level " << level;
    }
    EXPECT_EQ(t.va, t.chain->va + t.chain->layout.level[0].offset) << "level 0 is the texture itself";
}

}  // namespace
