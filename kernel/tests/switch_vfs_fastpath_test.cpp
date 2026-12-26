#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

namespace {
struct KpiTree {
    const char *path;
    bool hasVerifyKind;
};

constexpr KpiTree kKpiTrees[] = {
    {"../xnu-10063.141.1/bsd/vfs/kpi_vfs.c", false},
    {"../xnu-12377.121.6/bsd/vfs/kpi_vfs.c", true},
};
}  // namespace

TEST(SwitchVfsFastpath, DisablesSplitPageinByDefaultOnXnu12377)
{
    const CodeText cluster(SourceText("../xnu-12377.121.6/bsd/vfs/vfs_cluster.c"));
    EXPECT_TRUE(cluster.has("uint32_t split_pgin = 0;"));
    EXPECT_FALSE(cluster.has("uint32_t split_pgin = 1;"));
    EXPECT_TRUE(
        cluster.has("SYSCTL_INT(_kern, OID_AUTO, split_pagein_io, CTLFLAG_RW | CTLFLAG_LOCKED, &split_pgin, 0,"));
}

TEST(SwitchVfsFastpath, ShortCircuitsVnopVerifyByDefaultWithBootArgOverride)
{
    for (const KpiTree &tree : kKpiTrees) {
        SCOPED_TRACE(tree.path);
        const std::string source = SourceText(tree.path);
        const CodeText helper = Block(source, "switch_sd_verify_skip(void)");
        EXPECT_TRUE(helper.has("os_atomic_load(&switch_sd_verify_mode, relaxed)"));
        EXPECT_TRUE(helper.has("if (PE_state.bootArgs == NULL) { return true; }"));
        EXPECT_TRUE(helper.before("PE_state.bootArgs == NULL", "PE_parse_boot_argn(\"switch-sd-verify\""));
        EXPECT_TRUE(helper.has("PE_parse_boot_argn(\"switch-sd-verify\", &val, (int)sizeof(val)) && val != 0"));
        EXPECT_TRUE(helper.has("os_atomic_store(&switch_sd_verify_mode, mode, relaxed)"));
        EXPECT_TRUE(helper.has("return mode == 1;"));

        const CodeText verify = Block(source, "VNOP_VERIFY(struct vnode *vp,");
        EXPECT_TRUE(verify.before("if (switch_sd_verify_skip()) {", "(*vp->v_op[vnop_verify_desc.vdesc_offset])(&a)"));

        const CodeText shortCircuit = Block(source, "if (switch_sd_verify_skip())");
        EXPECT_TRUE(shortCircuit.has("if (!buf && verify_block_size) { *verify_block_size = 0; }"));
        EXPECT_TRUE(
            shortCircuit.has("if ((flags & VNODE_VERIFY_CONTEXT_ALLOC) && verify_ctxp) { *verify_ctxp = NULL; }"));
        EXPECT_TRUE(shortCircuit.has("return 0;"));

        if (tree.hasVerifyKind) {
            EXPECT_TRUE(shortCircuit.has("if (verify_kind != NULL) { *verify_kind = VK_HASH_NONE; }"));
            EXPECT_TRUE(verify.before("assert(!(flags & VNODE_VERIFY_CONTEXT_ALLOC) || ((foffset >= 0) && bufsize));",
                                      "if (switch_sd_verify_skip()) {"));
            EXPECT_TRUE(verify.before(
                "assert(!(flags & (VNODE_VERIFY_CONTEXT_FREE | VNODE_VERIFY_WITH_CONTEXT)) || verify_ctxp);",
                "if (switch_sd_verify_skip()) {"));
            EXPECT_TRUE(verify.before("assert(!(flags & (VNODE_VERIFY_PRECOMPUTED | VNODE_VERIFY_WITH_CONTEXT)) || "
                                      "((foffset >= 0) && buf && bufsize));",
                                      "if (switch_sd_verify_skip()) {"));
        }
    }
}
