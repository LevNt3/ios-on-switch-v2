// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>
#include <cstring>
#include <string>
#include "../../bazel/testing/source_text.h"
#include "../switch/security/gpu_addon_rules.h"

namespace {

TEST(GpuAddonRules, ClassifiesAllowedBundlePackAndSeedPathsAcrossRoots)
{
    for (const char *path : {
             "/System/Library/Extensions/TegraGM20BMetal.bundle",
             "/System/Library/Extensions/TegraGM20BMetal.bundle/",
             "/System/Library/Extensions/TegraGM20BMetal.bundle/TegraGM20BMetal",
             "/System/Library/Extensions/TegraGM20BMetal.bundle/Info.plist",
             "/System/Library/Extensions/TegraGM20BMetal.bundle/_CodeSignature/CodeResources",
             "/private/var/ngpu/addons/TegraGM20BMetal.bundle",
             "/private/var/ngpu/addons/TegraGM20BMetal.bundle/TegraGM20BMetal",
             "/var/ngpu/addons/TegraGM20BMetal.bundle/Info.plist",
         }) {
        EXPECT_EQ(switch_gpu_addon_path_kind(path), SWITCH_GPU_ADDON_BUNDLE) << path;
    }

    for (const char *path : {
             "/System/Library/Extensions/TegraGM20BMetal.pack",
             "/System/Library/Extensions/TegraGM20BMetal.pack/pack.bin",
             "/System/Library/Extensions/TegraGM20BMetal.seed",
             "/System/Library/Extensions/TegraGM20BMetal.seed/seed.bin",
             "/private/var/ngpu/addons/TegraGM20BMetal.pack/pack.bin",
             "/private/var/ngpu/addons/TegraGM20BMetal.seed/seed.bin",
             "/var/ngpu/addons/TegraGM20BMetal.pack/pack.bin",
             "/var/ngpu/addons/TegraGM20BMetal.seed/seed.bin",
         }) {
        EXPECT_EQ(switch_gpu_addon_path_kind(path), SWITCH_GPU_ADDON_DATA) << path;
    }
}

TEST(GpuAddonRules, RejectsEscapesSpoofedNamesAndUnrelatedPaths)
{
    EXPECT_EQ(switch_gpu_addon_path_kind(nullptr), SWITCH_GPU_ADDON_NONE);
    for (const char *path : {
             "",
             "/",
             "/System/Library/Extensions",
             "/System/Library/Extensions/",
             "/System/Library/Extensions/Other.bundle",
             "/System/Library/Extensions/TegraGM20BMetal.bundle.evil/x",
             "/System/Library/Extensions/TegraGM20BMetal.pack2/pack.bin",
             "/System/Library/Extensions/TegraGM20BMetal.bundle/../Other.bundle",
             "/System/Library/Extensions/TegraGM20BMetal.bundle/./Info.plist",
             "/System/Library/Extensions/TegraGM20BMetal.bundle//Info.plist",
             "/private/var/ngpu/addons",
             "/private/var/ngpu/addons/other",
             "/private/var/ngpu/addons/TegraGM20BMetal.pack/../../mobile/secret",
             "/private/var/mobile/TegraGM20BMetal.bundle/TegraGM20BMetal",
             "TegraGM20BMetal.bundle/TegraGM20BMetal",
         }) {
        EXPECT_EQ(switch_gpu_addon_path_kind(path), SWITCH_GPU_ADDON_NONE) << path;
    }
}

TEST(GpuAddonRules, PreflightAndLookupOnlyOpenExactTraversalChain)
{
    for (const char *path : {
             "/System/Library/Extensions",
             "/private/var/ngpu",
             "/private/var/ngpu/addons",
             "/var/ngpu",
             "/var/ngpu/addons",
             "/System/Library/Extensions/TegraGM20BMetal.bundle/TegraGM20BMetal",
             "/System/Library/Extensions/TegraGM20BMetal.pack/pack.bin",
             "/private/var/ngpu/addons/TegraGM20BMetal.seed/seed",
         }) {
        EXPECT_TRUE(switch_gpu_addon_preflight_absolute(path)) << path;
    }

    for (const char *path : {
             "/System",
             "/System/Library",
             "/private/var",
             "/var",
             "/private/var/ngpu/other",
             "/System/Library/Extensions/Apple.kext",
             "/System/Library/Extensions/TegraGM20BMetal.bundle/../Apple.kext",
             "TegraGM20BMetal.bundle",
         }) {
        EXPECT_FALSE(switch_gpu_addon_preflight_absolute(path)) << path;
    }

    EXPECT_TRUE(switch_gpu_addon_lookup_component_allowed("/System/Library", "Extensions", 10));
    EXPECT_FALSE(switch_gpu_addon_lookup_component_allowed("/System/Library", "Frameworks", 10));
    EXPECT_TRUE(switch_gpu_addon_lookup_component_allowed("/private/var", "ngpu", 4));
    EXPECT_TRUE(switch_gpu_addon_lookup_component_allowed("/var", "ngpu", 4));
    EXPECT_FALSE(switch_gpu_addon_lookup_component_allowed("/private/var", "mobile", 6));
    EXPECT_TRUE(switch_gpu_addon_lookup_component_allowed("/private/var/ngpu", "addons", 6));
    EXPECT_FALSE(switch_gpu_addon_lookup_component_allowed("/private/var/ngpu", "cache", 5));

    for (const char *dir : {"/System/Library/Extensions", "/private/var/ngpu/addons", "/var/ngpu/addons"}) {
        EXPECT_TRUE(switch_gpu_addon_lookup_component_allowed(dir, "TegraGM20BMetal.bundle", 22)) << dir;
        EXPECT_TRUE(switch_gpu_addon_lookup_component_allowed(dir, "TegraGM20BMetal.pack", 20)) << dir;
        EXPECT_TRUE(switch_gpu_addon_lookup_component_allowed(dir, "TegraGM20BMetal.seed", 20)) << dir;
        EXPECT_FALSE(switch_gpu_addon_lookup_component_allowed(dir, "Other.bundle", 12)) << dir;
        EXPECT_FALSE(switch_gpu_addon_lookup_component_allowed(dir, "..", 2)) << dir;
        EXPECT_FALSE(switch_gpu_addon_lookup_component_allowed(dir, ".", 1)) << dir;
    }

    EXPECT_TRUE(switch_gpu_addon_lookup_component_allowed("/System/Library/Extensions/TegraGM20BMetal.bundle",
                                                          "TegraGM20BMetal", 15));
    EXPECT_FALSE(
        switch_gpu_addon_lookup_component_allowed("/System/Library/Extensions/TegraGM20BMetal.bundle", "a/b", 3));
    EXPECT_FALSE(
        switch_gpu_addon_lookup_component_allowed("/System/Library/Extensions/TegraGM20BMetal.bundle", "..", 2));
}

TEST(GpuAddonRules, SandboxOperationsAllowReadEverywhereAndMapExecutableOnBundleOnly)
{
    for (const char *op : {"file-read-data", "file-read-metadata", "file-read*"}) {
        EXPECT_TRUE(switch_gpu_addon_sandbox_op_allowed(op, SWITCH_GPU_ADDON_BUNDLE)) << op;
        EXPECT_TRUE(switch_gpu_addon_sandbox_op_allowed(op, SWITCH_GPU_ADDON_DATA)) << op;
        EXPECT_FALSE(switch_gpu_addon_sandbox_op_allowed(op, SWITCH_GPU_ADDON_ROOT)) << op;
        EXPECT_FALSE(switch_gpu_addon_sandbox_op_allowed(op, SWITCH_GPU_ADDON_NONE)) << op;
    }

    EXPECT_TRUE(switch_gpu_addon_sandbox_op_allowed("file-map-executable", SWITCH_GPU_ADDON_BUNDLE));
    EXPECT_FALSE(switch_gpu_addon_sandbox_op_allowed("file-map-executable", SWITCH_GPU_ADDON_DATA));
    EXPECT_FALSE(switch_gpu_addon_sandbox_op_allowed("file-map-executable", SWITCH_GPU_ADDON_ROOT));
    EXPECT_FALSE(switch_gpu_addon_sandbox_op_allowed("file-map-executable", SWITCH_GPU_ADDON_NONE));

    for (const char *op :
         {"file-write*", "file-write-data", "file-write-create", "file-write-unlink", "process-exec"}) {
        EXPECT_FALSE(switch_gpu_addon_sandbox_op_allowed(op, SWITCH_GPU_ADDON_BUNDLE)) << op;
        EXPECT_FALSE(switch_gpu_addon_sandbox_op_allowed(op, SWITCH_GPU_ADDON_DATA)) << op;
    }
    EXPECT_FALSE(switch_gpu_addon_sandbox_op_allowed(nullptr, SWITCH_GPU_ADDON_BUNDLE));
}

TEST(GpuAddonSource, BothKernelsWireMacfHooksWithoutBypassingAmfi)
{
    const auto bootstrap = switch_ios::test::CodeText(switch_ios::test::SourceText("../switch/security/bootstrap.c"));
    EXPECT_TRUE(bootstrap.has("switch_gpu_addon_capture();"));

    for (const char *version : {"10063.141.1", "12377.121.6"}) {
        const std::string base = std::string("../xnu-") + version + "/security/";
        const auto vfs = switch_ios::test::CodeText(switch_ios::test::SourceText(base + "mac_vfs.c"));
        EXPECT_TRUE(vfs.has("switch_gpu_addon_preflight(dvp, path, pathlen)"));
        EXPECT_TRUE(vfs.has("switch_gpu_addon_lookup(dvp, cnp->cn_nameptr, cnp->cn_namelen)"));
        EXPECT_TRUE(vfs.has("switch_gpu_addon_access(vp, (acc_mode & X_OK) ? (FREAD | FEXEC) : FREAD)"));
        EXPECT_TRUE(vfs.has("switch_gpu_addon_root(vp)"));
        EXPECT_TRUE(vfs.has("switch_gpu_addon_note_rename("));

        const auto file = switch_ios::test::CodeText(switch_ios::test::SourceText(base + "mac_file.c"));
        EXPECT_TRUE(file.has(
            "SWITCH_BOOTSTRAP_MAC_CHECK(FILEGLOB_DTYPE(fg) == DTYPE_VNODE && "
            "(switch_bootstrap_access((struct vnode *)fg_get_data(fg), FREAD) || "
            "switch_gpu_addon_bundle((struct vnode *)fg_get_data(fg))), "
            "FILEGLOB_DTYPE(fg) == DTYPE_VNODE && "
            "((switch_app_code_process(proc) && switch_app_code_image((struct vnode *)fg_get_data(fg))) || "
            "(switch_bootstrap_process(proc) && switch_bootstrap_image_cached((struct vnode *)fg_get_data(fg)))), "
            "file_check_library_validation,"));
        EXPECT_TRUE(file.has("const bool addon_bundle = !tweak_read && !package_read && vp && "
                             "(!(flags & MAP_SHARED) || !(prot & VM_PROT_WRITE)) && switch_gpu_addon_bundle(vp);"));
        EXPECT_TRUE(file.has("const bool addon_data = !tweak_read && !package_read && !addon_bundle && vp && "
                             "!(prot & (VM_PROT_WRITE | VM_PROT_EXECUTE)) && switch_gpu_addon_access(vp, FREAD);"));
        EXPECT_TRUE(file.has("if (package_read || addon_data) maxp &= VM_PROT_READ;"));
        EXPECT_TRUE(file.has("vp && ((switch_app_code_process(p) && switch_app_code_image(vp)) || "
                             "(switch_bootstrap_process(p) && switch_bootstrap_image_cached(vp))), file_check_mmap,"));
    }
}

}  // namespace
