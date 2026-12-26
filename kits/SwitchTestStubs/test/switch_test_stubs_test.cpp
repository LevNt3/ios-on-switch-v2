#include <gtest/gtest.h>

#include "kits/SwitchTestStubs/SwitchTestLocks.h"
#include "kits/SwitchTestStubs/SwitchTestLog.h"
#include "kits/SwitchTestStubs/SwitchTestOS.h"
#include "kits/SwitchTestStubs/SwitchTestTime.h"
#include "kits/SwitchTestStubs/SwitchTestTypes.h"

namespace {

TEST(SwitchTestStubs, TimeAndLogAndPanic)
{
    gNow = 100;
    gDelayedUS = 0;
    gSleptMS = 0;
    IODelay(5);
    IOSleep(2);
    EXPECT_EQ(gNow, 100u + 5000u + 2000000u);
    EXPECT_EQ(gDelayedUS, 5u);
    EXPECT_EQ(gSleptMS, 2u);

    gLog.clear();
    IOLog("hello %d\n", 7);
    os_log(OS_LOG_DEFAULT, "world %u", 9u);
    ASSERT_EQ(gLog.size(), 2u);
    EXPECT_EQ(gLog[0], "IOLog: hello 7");
    EXPECT_EQ(gLog[1], "os_log: world 9");

    EXPECT_THROW(panic("boom %d", 1), Panic);
}

TEST(SwitchTestStubs, CheckedLocksCatchMisuse)
{
    IOLock *lock = IOLockAlloc();
    IOLockLock(lock);
    EXPECT_THROW(IOLockLock(lock), Panic);
    IOLockUnlock(lock);
    EXPECT_THROW(IOLockUnlock(lock), Panic);
    IOLockFree(lock);

    IOSimpleLock *sl = IOSimpleLockAlloc();
    const IOInterruptState st = IOSimpleLockLockDisableInterrupt(sl);
    EXPECT_THROW(IOSimpleLockLockDisableInterrupt(sl), Panic);
    IOSimpleLockUnlockEnableInterrupt(sl, st);
    IOSimpleLockFree(sl);
}

TEST(SwitchTestStubs, OSContainers)
{
    OSDictionary *dict = OSDictionary::withCapacity(4);
    OSNumber *n = OSNumber::withNumber(42, 32);
    OSString *s = OSString::withCString("ok");
    const uint8_t raw[3] = {1, 2, 3};
    OSData *d = OSData::withBytes(raw, 3);
    dict->setObject("n", n);
    dict->setObject("s", s);
    dict->setObject("b", kOSBooleanTrue);
    dict->setObject("d", d);
    n->release();
    s->release();
    d->release();

    EXPECT_EQ(dict->getCount(), 4u);
    EXPECT_EQ(dict->numbers["n"], 42);
    EXPECT_EQ(dict->strings["s"], "ok");
    EXPECT_TRUE(dict->booleans["b"]);
    EXPECT_EQ(OSDynamicCast(OSData, dict->getObject("d"))->getLength(), 3u);
    dict->release();
}

}  // namespace
