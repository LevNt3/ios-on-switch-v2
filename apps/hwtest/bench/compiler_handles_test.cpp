// SPDX-License-Identifier: MIT
#include "apps/hwtest/bench/compiler_handles.h"
#include <array>
#include <gtest/gtest.h>

TEST(CompilerHandles, ImagesAndBothSampledKindsCanInterleave)
{
    std::array<uint32_t, 4> table{};
    bench::compiler::HandleWriter handles(table.data(), {3, 1, 6, 3, 2, 7}, false);
    handles.image(31);
    handles.combined(11);
    handles.image(32);
    handles.sampled(22);
    EXPECT_EQ(table, (std::array<uint32_t, 4>{11, 22, 31, 32}));
}

TEST(CompilerHandles, RenderBoxPlacesCombinedSamplersBeforeSampledImages)
{
    std::array<uint32_t, 17> table{};
    bench::compiler::HandleWriter handles(table.data(), {2, 1, 1, 3}, true);
    handles.sampled(88);
    handles.combined(91);
    handles.combined(92);
    handles.image(31);
    EXPECT_EQ(table[0], 91u);
    EXPECT_EQ(table[1], 92u);
    EXPECT_EQ(table[2], 88u);
    EXPECT_EQ(table[3], 0u);
    EXPECT_EQ(table[16], 31u);
}

TEST(CompilerHandles, RenderBoxKeepsItsVertexStorageGap)
{
    std::array<uint32_t, 17> table{};
    bench::compiler::HandleWriter handles(table.data(), {3, 2}, true);
    handles.image(31);
    handles.sampled(22);
    EXPECT_EQ(table[0], 22u);
    EXPECT_EQ(table[1], 0u);
    EXPECT_EQ(table[16], 31u);
}
