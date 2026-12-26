// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>
#include <string>
#include "../../bazel/testing/source_text.h"

namespace {

#include "vm_purgeable_wired_17.h"
#include "vm_purgeable_wired_27.h"

using AllWiredFn = bool (*)(unsigned int, unsigned int, unsigned int);
constexpr AllWiredFn versions[] = {
    switch_vm_object_all_wired_unpurgeable_17,
    switch_vm_object_all_wired_unpurgeable_27,
};

TEST(XnuVmPurgeableWired, IdentifiesAllWiredObjectsWithoutReapableOrCompressedPages)
{
    for (AllWiredFn unpurgeable : versions) {
        EXPECT_FALSE(unpurgeable(0, 0, 0));
        EXPECT_FALSE(unpurgeable(16, 0, 0));
        EXPECT_FALSE(unpurgeable(16, 15, 0));
        EXPECT_TRUE(unpurgeable(16, 16, 0));
        EXPECT_TRUE(unpurgeable(1, 1, 0));
        EXPECT_FALSE(unpurgeable(16, 16, 1));
        EXPECT_FALSE(unpurgeable(16, 16, 4));
    }
}

TEST(XnuVmPurgeableWiredSource, BothKernelsKeepAllWiredObjectsOutOfVolatileQueuesAndPreserveEmptyInvariant)
{
    for (const char *version : {"10063.141.1", "12377.121.6"}) {
        const auto text = switch_ios::test::CodeText(
            switch_ios::test::SourceText(std::string("../xnu-") + version + "/osfmk/vm/vm_object.c"));

        EXPECT_TRUE(text.has("if (object->resident_page_count > object->wired_page_count || "
                             "object->paging_in_progress != 0) { vm_object_reap_pages(object, REAP_PURGEABLE); }"));
        EXPECT_TRUE(text.has("assert(object->purgable == VM_PURGABLE_EMPTY);"));

        EXPECT_TRUE(text.before("if (old_state == VM_PURGABLE_EMPTY)",
                                "if (switch_vm_object_all_wired_unpurgeable(object->resident_page_count, "
                                "object->wired_page_count, compressed_page_count)) { "
                                "new_state = VM_PURGABLE_NONVOLATILE; }"));
        EXPECT_TRUE(text.before("if (object->volatile_empty)",
                                "if (switch_vm_object_all_wired_unpurgeable(object->resident_page_count, "
                                "object->wired_page_count, compressed_page_count)) { "
                                "new_state = VM_PURGABLE_NONVOLATILE; }"));
        EXPECT_TRUE(text.before("if (switch_vm_object_all_wired_unpurgeable(object->resident_page_count, "
                                "object->wired_page_count, compressed_page_count)) { "
                                "new_state = VM_PURGABLE_NONVOLATILE; }",
                                "switch (new_state)"));
    }
}

}  // namespace
