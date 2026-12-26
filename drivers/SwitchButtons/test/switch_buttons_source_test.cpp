// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Body;
using switch_ios::test::Count;
using switch_ios::test::SourceText;
using ::testing::HasSubstr;

TEST(SwitchButtonsSource, SharesWorkLoopWithHidDevice)
{
    const std::string start = Body(SourceText("../SwitchButtons.cpp"), "bool SwitchButtons::start(");
    ASSERT_FALSE(start.empty());
    const size_t loopAt = start.find("loop = IOWorkLoop::workLoop();");
    const size_t createAt = start.find("switch_hid_create(kSwitchHIDButtons, loop)");
    const size_t enableAt = start.find("source->enable();");
    ASSERT_NE(loopAt, std::string::npos);
    ASSERT_NE(createAt, std::string::npos);
    ASSERT_NE(enableAt, std::string::npos);
    EXPECT_EQ(Count(start, "switch_hid_create("), 1u);
    EXPECT_GT(createAt, loopAt);
    EXPECT_LT(createAt, enableAt);
}

TEST(SwitchButtonsSource, LifecycleAndSuspendHooksPresent)
{
    const std::string src = SourceText("../SwitchButtons.cpp");
    EXPECT_THAT(src, HasSubstr("void SwitchButtons::stop("));
    EXPECT_THAT(src, HasSubstr("void switch_buttons_suspend(void)"));
    EXPECT_THAT(src, HasSubstr("void switch_buttons_resume(void)"));
    const std::string service = Body(src, "void SwitchButtons::servicePmic(");
    ASSERT_FALSE(service.empty());
    EXPECT_THAT(service, HasSubstr("TEGRA_I2C_EARB"));
    EXPECT_THAT(service, HasSubstr("pmicRetryTimer->setTimeoutMS("));
    const std::string teardown = Body(src, "void SwitchButtons::teardown(");
    ASSERT_FALSE(teardown.empty());
    EXPECT_THAT(teardown, HasSubstr("watchdog->cancelTimeout()"));
    EXPECT_THAT(teardown, HasSubstr("watchdog->disable()"));
    const std::string suspend = Body(src, "void SwitchButtons::suspend(");
    ASSERT_FALSE(suspend.empty());
    const size_t disableAt = suspend.find("self->pmic->disable();");
    const size_t clearAt = suspend.find("pmicRead(OnOffIrq, &edges)");
    ASSERT_NE(disableAt, std::string::npos);
    ASSERT_NE(clearAt, std::string::npos);
    EXPECT_GT(clearAt, disableAt);
}
