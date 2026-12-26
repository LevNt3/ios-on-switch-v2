// SPDX-License-Identifier: GPL-2.0-only
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

namespace {

using switch_ios::test::Between;
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

void ExpectClearsBusyAfterInsert(const std::string &fn)
{
    ASSERT_FALSE(fn.empty());
    const size_t insert = fn.find("vm_page_insert_wired(");
    const size_t clear = fn.find("m->vmp_busy = FALSE;");
    ASSERT_NE(insert, std::string::npos);
    ASSERT_NE(clear, std::string::npos);
    EXPECT_LT(insert, clear);
}

TEST(XnuVmtcRevalidateSource, WiredSharedRegionPagesClearBusyInBothTrees)
{
    const std::string sr12377 = SourceText("../xnu-12377.121.6/osfmk/vm/vm_shared_region.c");
    ExpectClearsBusyAfterInsert(Body(sr12377, "\nswitch_shared_region_populate_wired_object("));

    const std::string sr10063 = SourceText("../xnu-10063.141.1/osfmk/vm/vm_shared_region.c");
    ExpectClearsBusyAfterInsert(Body(sr10063, "\nswitch_shared_region_populate_wired_object("));
}

TEST(XnuVmtcRevalidateSource, LookupHandlesInterruptedSleepAndBoundsRestartsInBothTrees)
{
    const std::string fault12377 = SourceText("../xnu-12377.121.6/osfmk/vm/vm_fault.c");
    const std::string lookup12377 = Body(fault12377, "\nvmtc_revalidate_lookup(");
    ASSERT_FALSE(lookup12377.empty());
    const std::string restart12377 = Between(lookup12377, "if (page->vmp_restart) {", "if (page->vmp_busy) {");
    const std::string busy12377 = Between(lookup12377, "if (page->vmp_busy) {", "\t\t\tbreak;");
    EXPECT_THAT(restart12377, HasSubstr("if (++restarts > 32)"));
    const char *sleep12377 =
        "wait_result_t wait_result = vm_page_sleep(object, page, THREAD_INTERRUPTIBLE, LCK_SLEEP_UNLOCK);";
    EXPECT_THAT(busy12377, HasSubstr(sleep12377));
    EXPECT_THAT(busy12377, HasSubstr("if (wait_result != THREAD_AWAKENED || ++restarts > 32)"));
    EXPECT_THAT(busy12377, HasSubstr("object = VM_OBJECT_NULL;"));
    EXPECT_THAT(busy12377, HasSubstr("kr = KERN_FAILURE;"));

    const std::string fault10063 = SourceText("../xnu-10063.141.1/osfmk/vm/vm_fault.c");
    const std::string lookup10063 = Body(fault10063, "\nvmtc_revalidate_lookup(");
    ASSERT_FALSE(lookup10063.empty());
    const std::string restart10063 = Between(lookup10063, "if (page->vmp_restart) {", "if (page->vmp_busy) {");
    const std::string busy10063 = Between(lookup10063, "if (page->vmp_busy) {", "\t\t\tbreak;");
    EXPECT_THAT(restart10063, HasSubstr("if (++restarts > 32)"));
    EXPECT_THAT(busy10063, HasSubstr("wait_result_t wait_result = PAGE_SLEEP(object, page, TRUE);"));
    EXPECT_THAT(busy10063, HasSubstr("if (wait_result != THREAD_AWAKENED || ++restarts > 32)"));
    EXPECT_THAT(busy10063, Not(HasSubstr("object = VM_OBJECT_NULL;")));
    EXPECT_THAT(busy10063, HasSubstr("vm_object_unlock(object);"));
    EXPECT_THAT(busy10063, HasSubstr("kr = KERN_FAILURE;"));
}

}  // namespace
