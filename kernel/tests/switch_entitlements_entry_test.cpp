#include <gtest/gtest.h>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "switch_entitlements_entry_harness.h"

namespace amfi_21h461 {
#include "../switch/include/switch/entitlements_factory_21H461.h"
constexpr intptr_t kFactoryDelta = SWITCH_AMFI_FACTORY_DELTA;
}  // namespace amfi_21h461

#undef SWITCH_AMFI_FACTORY_DELTA

namespace amfi_24b119 {
#include "../switch/include/switch/entitlements_factory_24B119.h"
constexpr intptr_t kFactoryDelta = SWITCH_AMFI_FACTORY_DELTA;
constexpr intptr_t kIdentityDelta = SWITCH_AMFI_IDENTITY_DELTA;
}  // namespace amfi_24b119

#undef SWITCH_AMFI_FACTORY_DELTA
#undef SWITCH_AMFI_IDENTITY_DELTA

namespace {
constexpr uint32_t kNop = 0xd503201fu;
constexpr uint32_t kPacibsp = 0xd503237fu;
constexpr uint32_t kBtiC = 0xd503245fu;

template <size_t N> bool match(const uint32_t *actual, const uint32_t (&expected)[N])
{
    return switch_test_entitlements_entry(reinterpret_cast<uintptr_t>(actual), expected, N);
}

TEST(SwitchEntitlementsEntry, MatchesUnoptimizedAndPacibspToNop)
{
    EXPECT_TRUE(match(amfi_21h461::switch_amfi_anchor_words, amfi_21h461::switch_amfi_anchor_words));
    EXPECT_TRUE(match(amfi_21h461::switch_amfi_factory_words, amfi_21h461::switch_amfi_factory_words));
    EXPECT_TRUE(match(amfi_24b119::switch_amfi_anchor_words, amfi_24b119::switch_amfi_anchor_words));
    EXPECT_TRUE(match(amfi_24b119::switch_amfi_factory_words, amfi_24b119::switch_amfi_factory_words));
    EXPECT_TRUE(match(amfi_24b119::switch_amfi_identity_words, amfi_24b119::switch_amfi_identity_words));

    std::array<uint32_t, 4> anchor_nop{};
    std::memcpy(anchor_nop.data(), amfi_24b119::switch_amfi_anchor_words, sizeof(anchor_nop));
    anchor_nop[1] = kNop;
    EXPECT_TRUE(match(anchor_nop.data(), amfi_24b119::switch_amfi_anchor_words));

    std::array<uint32_t, 8> factory_nop{};
    std::memcpy(factory_nop.data(), amfi_24b119::switch_amfi_factory_words, sizeof(factory_nop));
    factory_nop[1] = kNop;
    EXPECT_TRUE(match(factory_nop.data(), amfi_24b119::switch_amfi_factory_words));
}

TEST(SwitchEntitlementsEntry, MatchesA64OptCompactedIdentityAndPrologues)
{
    const uint32_t compacted_identity[] = {0x17fffe56u, kNop};
    EXPECT_TRUE(match(compacted_identity, amfi_24b119::switch_amfi_identity_words));

    const uint32_t two_hint_expected[] = {kBtiC, kPacibsp, 0x17fffe55u};
    const uint32_t two_hint_compacted[] = {0x17fffe57u, kNop, kNop};
    EXPECT_TRUE(match(two_hint_compacted, two_hint_expected));

    const uint32_t body_branch_expected[] = {kBtiC, 0xaa0003e1u, 0x14000010u};
    const uint32_t body_branch_compacted[] = {0xaa0003e1u, 0x14000011u, kNop};
    EXPECT_TRUE(match(body_branch_compacted, body_branch_expected));

    const uint32_t compacted_anchor[] = {0xa9bf7bfdu, 0x910003fdu, 0xaa0003f3u, 0xb4000080u};
    EXPECT_TRUE(match(compacted_anchor, amfi_24b119::switch_amfi_anchor_words));

    const uint32_t compacted_factory[] = {
        0xd10343ffu, 0xa90a57f6u, 0xa90b4ff4u, 0xa90c7bfdu, 0x910303fdu, 0xaa0103e4u, 0xaa0003e5u, 0x94000001u,
    };
    EXPECT_TRUE(match(compacted_factory, amfi_24b119::switch_amfi_factory_words));
}

TEST(SwitchEntitlementsEntry, VerifiesAmfiDeltasAndRejectsWrongOffsets)
{
    std::vector<uint8_t> image27(static_cast<size_t>(amfi_24b119::kIdentityDelta) + 16u, 0);
    std::memcpy(image27.data(), amfi_24b119::switch_amfi_anchor_words, sizeof(amfi_24b119::switch_amfi_anchor_words));
    std::memcpy(image27.data() + amfi_24b119::kFactoryDelta, amfi_24b119::switch_amfi_factory_words,
                sizeof(amfi_24b119::switch_amfi_factory_words));
    const uint32_t compacted_identity[] = {0x17fffe56u, kNop};
    std::memcpy(image27.data() + amfi_24b119::kIdentityDelta, compacted_identity, sizeof(compacted_identity));

    const auto anchor27 = reinterpret_cast<uintptr_t>(image27.data());
    EXPECT_TRUE(switch_test_entitlements_entry(anchor27, amfi_24b119::switch_amfi_anchor_words, 4));
    EXPECT_TRUE(switch_test_entitlements_entry(anchor27 + amfi_24b119::kFactoryDelta,
                                               amfi_24b119::switch_amfi_factory_words, 8));
    EXPECT_TRUE(switch_test_entitlements_entry(anchor27 + amfi_24b119::kIdentityDelta,
                                               amfi_24b119::switch_amfi_identity_words, 2));
    EXPECT_FALSE(switch_test_entitlements_entry(anchor27 + amfi_24b119::kFactoryDelta + 4,
                                                amfi_24b119::switch_amfi_factory_words, 8));
    EXPECT_FALSE(switch_test_entitlements_entry(anchor27 + amfi_24b119::kIdentityDelta + 4,
                                                amfi_24b119::switch_amfi_identity_words, 2));

    const size_t offset17 = static_cast<size_t>(-amfi_21h461::kFactoryDelta);
    std::vector<uint8_t> image17(offset17 + 16u, 0);
    std::memcpy(image17.data() + offset17, amfi_21h461::switch_amfi_anchor_words,
                sizeof(amfi_21h461::switch_amfi_anchor_words));
    std::memcpy(image17.data(), amfi_21h461::switch_amfi_factory_words, sizeof(amfi_21h461::switch_amfi_factory_words));

    const auto anchor17 = reinterpret_cast<uintptr_t>(image17.data() + offset17);
    EXPECT_TRUE(switch_test_entitlements_entry(anchor17, amfi_21h461::switch_amfi_anchor_words, 2));
    EXPECT_TRUE(switch_test_entitlements_entry(anchor17 + amfi_21h461::kFactoryDelta,
                                               amfi_21h461::switch_amfi_factory_words, 8));
    EXPECT_FALSE(switch_test_entitlements_entry(anchor17 + amfi_21h461::kFactoryDelta + 4,
                                                amfi_21h461::switch_amfi_factory_words, 8));
}

TEST(SwitchEntitlementsEntry, RejectsInvalidPointersWrongTargetsMissingNopAndEdgeCases)
{
    const auto aligned = reinterpret_cast<uintptr_t>(amfi_24b119::switch_amfi_identity_words);
    EXPECT_FALSE(switch_test_entitlements_entry(0, amfi_24b119::switch_amfi_identity_words, 2));
    EXPECT_FALSE(switch_test_entitlements_entry(aligned + 1, amfi_24b119::switch_amfi_identity_words, 2));
    EXPECT_FALSE(switch_test_entitlements_entry(aligned + 2, amfi_24b119::switch_amfi_identity_words, 2));
    EXPECT_FALSE(switch_test_entitlements_entry(aligned, nullptr, 2));
    EXPECT_FALSE(switch_test_entitlements_entry(aligned, amfi_24b119::switch_amfi_identity_words, 0));

    const uint32_t unrelocated[] = {0x17fffe55u, kNop};
    const uint32_t off_plus[] = {0x17fffe57u, kNop};
    const uint32_t off_minus[] = {0x17fffe54u, kNop};
    const uint32_t call_instead_of_b[] = {0x97fffe56u, kNop};
    EXPECT_FALSE(match(unrelocated, amfi_24b119::switch_amfi_identity_words));
    EXPECT_FALSE(match(off_plus, amfi_24b119::switch_amfi_identity_words));
    EXPECT_FALSE(match(off_minus, amfi_24b119::switch_amfi_identity_words));
    EXPECT_FALSE(match(call_instead_of_b, amfi_24b119::switch_amfi_identity_words));

    const uint32_t bad_tail_dup[] = {0x17fffe56u, 0x17fffe56u};
    const uint32_t bad_tail_bti[] = {0x17fffe56u, kBtiC};
    const uint32_t bad_tail_zero[] = {0x17fffe56u, 0u};
    EXPECT_FALSE(match(bad_tail_dup, amfi_24b119::switch_amfi_identity_words));
    EXPECT_FALSE(match(bad_tail_bti, amfi_24b119::switch_amfi_identity_words));
    EXPECT_FALSE(match(bad_tail_zero, amfi_24b119::switch_amfi_identity_words));

    const uint32_t two_hint_expected[] = {kBtiC, kPacibsp, 0x17fffe55u};
    const uint32_t two_hint_short_nop[] = {0x17fffe57u, kNop, 0u};
    EXPECT_FALSE(match(two_hint_short_nop, two_hint_expected));

    const uint32_t max_pos_b_expected[] = {kBtiC, 0x15ffffffu};
    const uint32_t wrapped_neg_b[] = {0x16000000u, kNop};
    EXPECT_FALSE(match(wrapped_neg_b, max_pos_b_expected));

    const uint32_t bti_to_nop[] = {kNop, 0x17fffe55u};
    EXPECT_FALSE(match(bti_to_nop, amfi_24b119::switch_amfi_identity_words));

    const uint32_t partial_strip[] = {kPacibsp, 0xa9bf7bfdu, 0x910003fdu, kNop};
    EXPECT_FALSE(match(partial_strip, amfi_24b119::switch_amfi_anchor_words));

    const uint32_t all_hints[] = {kBtiC, kPacibsp};
    const uint32_t junk[] = {0xdeadbeefu, 0xdeadbeefu};
    EXPECT_FALSE(match(junk, all_hints));

    const uint32_t interior_b_expected[] = {kBtiC, 0x17fffe55u, 0x910003fdu};
    const uint32_t interior_b_actual[] = {0x17fffe56u, 0x910003fdu, kNop};
    EXPECT_FALSE(match(interior_b_actual, interior_b_expected));

    const uint32_t wrong_body_24b119[] = {0xa9bf7bfdu, 0x910003feu, 0u, 0u};
    EXPECT_FALSE(match(wrong_body_24b119, amfi_24b119::switch_amfi_anchor_words));

    const uint32_t wrong_body_21h461[] = {0xb4000140u, 0xa9bf7bfeu};
    EXPECT_FALSE(match(wrong_body_21h461, amfi_21h461::switch_amfi_anchor_words));
}
}  // namespace
