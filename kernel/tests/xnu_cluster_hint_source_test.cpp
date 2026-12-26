// osfmk/vm/vm_object.c switch_cluster_hint_align and the shared region pager's hint, both XNU trees.
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::SourceText;

namespace {

const char *const kTrees[] = {
    "../xnu-12377.121.6/osfmk/vm/",
    "../xnu-10063.141.1/osfmk/vm/",
};

size_t Count(const std::string &text, const std::string &needle)
{
    size_t n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) {
        ++n;
    }
    return n;
}

// One 64 KiB block of the shared cache is one card command: the page-in grows to whole blocks through absent pages,
// under the limits the decmpfs chunk alignment already had.
TEST(XnuClusterHintSource, ASharedCacheBlockIsOnePageIn)
{
    for (const char *tree : kTrees) {
        const std::string dir = tree;
        const std::string object = SourceText(dir + "vm_object.c");
        const std::string grow =
            Between(object, "\nswitch_cluster_grow(", "\nstatic void\nswitch_cluster_chunk_align(");
        EXPECT_NE(grow.find("vm_page_free_count + vm_page_cleaned_count < vm_page_free_target"), std::string::npos)
            << dir;
        EXPECT_NE(grow.find("vnode_pager_get_throttle_io_limit("), std::string::npos) << dir;
        EXPECT_NE(grow.find("fault_info->lo_offset"), std::string::npos) << dir;
        EXPECT_NE(grow.find("fault_info->hi_offset"), std::string::npos) << dir;
        EXPECT_NE(grow.find("hi - lo > limit"), std::string::npos) << dir;
        EXPECT_NE(grow.find("vm_page_lookup(object, s - PAGE_SIZE_64) == VM_PAGE_NULL"), std::string::npos) << dir;
        EXPECT_NE(grow.find("vm_page_lookup(object, e) == VM_PAGE_NULL"), std::string::npos) << dir;

        const std::string hint = Between(object, "\nswitch_cluster_hint_align(", "\n#endif\n");
        EXPECT_NE(hint.find("fault_info->cluster_size <= PAGE_SIZE"), std::string::npos) << dir;
        EXPECT_NE(hint.find("fault_info->cluster_size != SWITCH_PMAP_HINT_SIZE"), std::string::npos) << dir;
        EXPECT_NE(hint.find("last + SWITCH_PMAP_HINT_SIZE"), std::string::npos) << dir;
        EXPECT_EQ(Count(hint, "switch_vm_contig_block_start("), 2u) << dir;
        // A file read only through the pager is not marked for blocks: it grows forward over the pager's hint, never
        // backwards, and only for the shared cache.
        const size_t unmarked = hint.find("if (!object->vo_contig_eligible) {");
        const size_t shared = hint.find("if (object->object_is_shared_cache) {", unmarked);
        const size_t forward = hint.find("fault_info, *start,", shared);
        ASSERT_NE(unmarked, std::string::npos) << dir;
        ASSERT_NE(shared, std::string::npos) << dir;
        ASSERT_NE(forward, std::string::npos) << dir;

        const std::string size = Between(object, "\nvm_object_cluster_size(", "DTRACE_VM1(clustersize");
        const size_t align =
            size.find("switch_cluster_hint_align(object, start, length, switch_limit, fault_info, orig_start);");
        const size_t unlock = size.rfind("vm_object_unlock(object);");
        ASSERT_NE(align, std::string::npos) << dir;
        ASSERT_NE(unlock, std::string::npos) << dir;
        EXPECT_LT(align, unlock) << dir;

        // The pager's loop gives each file fault what is left of its request as the hint.
        const std::string pager = SourceText(dir + "vm_shared_region_pager.c");
        const size_t loop = pager.find("/* this page is not in the UPL: skip it */");
        const size_t left = pager.find("fault_info.cluster_size = length - cur_offset;", loop);
        const size_t file_fault = pager.find("vm_fault_page(src_top_object,", loop);
        ASSERT_NE(loop, std::string::npos) << dir;
        ASSERT_NE(left, std::string::npos) << dir;
        ASSERT_NE(file_fault, std::string::npos) << dir;
        EXPECT_LT(left, file_fault) << dir;

        // A file fault on a marked object carries the block's hint.
        const std::string fault = SourceText(dir + "vm_fault.c");
        EXPECT_NE(fault.find("fault_info->cluster_size = SWITCH_PMAP_HINT_SIZE;"), std::string::npos) << dir;
    }
}

}  // namespace
