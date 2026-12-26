// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include "../AKSSelectors.h"

TEST(AKSSelectors, BookkeepingAndLockSelectorsSucceedWithZeroOutputs)
{
    uint32_t notifyState = 0;
    for (const uint32_t selector : {0u, 4u, 5u, 8u, 9u, 12u, 13u, 26u, 27u, 32u, 55u, 100u, 101u, 115u}) {
        uint32_t outCount = 2;
        uint64_t out[2] = {0xdead, 0xbeef};
        const auto result = aks::dispatchSimpleSelector(selector, 1, &outCount, out, &notifyState);
        EXPECT_TRUE(result.handled) << selector;
        EXPECT_EQ(result.result, aks::kReturnSuccess) << selector;
        EXPECT_EQ(outCount, 0u) << selector;
    }
    EXPECT_EQ(notifyState, 0u);
}

TEST(AKSSelectors, GenerationReturnsZeroAndValidatesOutputBuffer)
{
    uint32_t notifyState = 0;
    uint32_t outCount = 2;
    uint64_t out[2] = {99, 88};
    auto result = aks::dispatchSimpleSelector(aks::kSelGeneration, 0, &outCount, out, &notifyState);
    EXPECT_TRUE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnSuccess);
    EXPECT_EQ(outCount, 1u);
    EXPECT_EQ(out[0], 0u);

    outCount = 0;
    result = aks::dispatchSimpleSelector(aks::kSelGeneration, 0, &outCount, nullptr, &notifyState);
    EXPECT_TRUE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnSuccess);
    EXPECT_EQ(outCount, 0u);

    outCount = 1;
    result = aks::dispatchSimpleSelector(aks::kSelGeneration, 0, &outCount, nullptr, &notifyState);
    EXPECT_TRUE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnBadArgument);
}

TEST(AKSSelectors, NotifyStateLatchesAcrossSetAndQuery)
{
    uint32_t notifyState = 0;
    uint32_t outCount = 1;
    uint64_t out = 7;

    auto result = aks::dispatchSimpleSelector(aks::kSelNotifyStateIsSet, 0, &outCount, &out, &notifyState);
    EXPECT_TRUE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnSuccess);
    EXPECT_EQ(outCount, 1u);
    EXPECT_EQ(out, 0u);

    outCount = 1;
    result = aks::dispatchSimpleSelector(aks::kSelNotifyStateSet, 0, &outCount, &out, &notifyState);
    EXPECT_TRUE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnSuccess);
    EXPECT_EQ(outCount, 0u);

    outCount = 2;
    result = aks::dispatchSimpleSelector(aks::kSelNotifyStateIsSet, 0, &outCount, &out, &notifyState);
    EXPECT_TRUE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnSuccess);
    EXPECT_EQ(outCount, 1u);
    EXPECT_EQ(out, 1u);

    outCount = 0;
    result = aks::dispatchSimpleSelector(aks::kSelNotifyStateIsSet, 0, &outCount, &out, &notifyState);
    EXPECT_TRUE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnBadArgument);
}

TEST(AKSSelectors, SeSupportAndUnhandledSelectorsAndAsyncWakeRelease)
{
    uint32_t notifyState = 0;
    uint32_t outCount = 1;
    uint64_t out = 1;
    auto result = aks::dispatchSimpleSelector(aks::kSelSeSupportInRecovery, 0, &outCount, &out, &notifyState);
    EXPECT_TRUE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnSuccess);
    EXPECT_EQ(out, 0u);

    result = aks::dispatchSimpleSelector(aks::kSelSeSupportInRecovery, 1, &outCount, &out, &notifyState);
    EXPECT_TRUE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnBadArgument);

    result = aks::dispatchSimpleSelector(aks::kSelWrapKey, 2, &outCount, &out, &notifyState);
    EXPECT_FALSE(result.handled);
    EXPECT_EQ(result.result, aks::kReturnUnsupported);

    EXPECT_TRUE(aks::shouldReleaseAsyncReference(aks::kReturnSuccess, true));
    EXPECT_FALSE(aks::shouldReleaseAsyncReference(aks::kReturnSuccess, false));
    EXPECT_FALSE(aks::shouldReleaseAsyncReference(aks::kReturnBadArgument, true));
}
