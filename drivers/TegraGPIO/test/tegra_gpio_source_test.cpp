// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(TegraGPIOSource, ServiceBankReadbacksAtomicInitDebounceAutoStartAndSafeTeardown)
{
    const std::string gpio = SourceText("../TegraGPIO.cpp");

    const std::string service = Body(gpio, "void TegraGPIO::serviceBank(");
    const size_t clrPos = service.find("wr(portReg(first, INT_CLR), pending);");
    const size_t readbackPos = service.find("(void)rd(portReg(first, INT_STA));");
    ASSERT_NE(clrPos, std::string::npos);
    ASSERT_NE(readbackPos, std::string::npos);
    EXPECT_LT(clrPos, readbackPos);

    const std::string disable = Body(gpio, "void TegraGPIO::disableVectorHard(");
    EXPECT_THAT(disable, HasSubstr("(void)rd(portReg(pin, INT_ENB));"));

    const std::string freeFn = Body(gpio, "void TegraGPIO::free()");
    const size_t kickPos = freeFn.find("deliveryKick->disable()");
    const size_t timerPos = freeFn.find("deliveryTimer->cancelTimeout()");
    ASSERT_NE(kickPos, std::string::npos);
    ASSERT_NE(timerPos, std::string::npos);
    EXPECT_LT(kickPos, timerPos);
    EXPECT_THAT(freeFn, HasSubstr("IOSimpleLockFree(deliveryLock)"));

    EXPECT_THAT(Body(gpio, "void TegraGPIO::checkDelivery("),
                HasSubstr("IOSimpleLockLockDisableInterrupt(deliveryLock)"));
    EXPECT_THAT(Body(gpio, "void TegraGPIO::runDeliveryChecks()"),
                HasSubstr("IOSimpleLockLockDisableInterrupt(deliveryLock)"));

    EXPECT_THAT(gpio, HasSubstr("__atomic_load_n(&gController, __ATOMIC_ACQUIRE)"));
    EXPECT_THAT(Body(gpio, "extern \"C\" int tegra_gpio_start("),
                HasSubstr("__atomic_store_n(&gController, instance, __ATOMIC_RELEASE)"));
    EXPECT_THAT(gpio, Not(HasSubstr("OSCompareAndSwapPtr")));
    EXPECT_THAT(Body(gpio, "extern \"C\" int tegra_gpio_set_debounce("), HasSubstr("ensureController()"));

    const std::string resume = Body(gpio, "void TegraGPIO::resume()");
    const size_t enbPos = resume.find("switch_mmio_write32(car, kCarClkEnbLSet, kCarGpio);");
    const size_t readClkPos = resume.find("(void)switch_mmio_read32(car, kCarClkOutEnbL);");
    const size_t delayPos = resume.find("IODelay(2);");
    const size_t rstPos = resume.find("switch_mmio_write32(car, kCarRstDevLClr, kCarGpio);");
    ASSERT_NE(enbPos, std::string::npos);
    ASSERT_NE(readClkPos, std::string::npos);
    ASSERT_NE(delayPos, std::string::npos);
    ASSERT_NE(rstPos, std::string::npos);
    EXPECT_LT(enbPos, readClkPos);
    EXPECT_LT(readClkPos, delayPos);
    EXPECT_LT(delayPos, rstPos);
    EXPECT_THAT(resume, Not(HasSubstr("IOSleep(")));
}
