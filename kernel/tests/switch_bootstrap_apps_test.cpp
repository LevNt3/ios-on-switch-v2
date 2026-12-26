#include <gtest/gtest.h>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <vector>
#include "../../bazel/testing/source_text.h"
#include "../switch/include/switch/bootstrap_cache.h"
#include "../switch/include/switch/bootstrap_rules.h"

namespace {
#include "switch_bootstrap_test_vfs.h"
#include "bootstrap_membership.h"
#include "bootstrap_app_alias.h"

uint8_t switch_bootstrap_cached_state(vnode_t vp, bool want_app)
{
    if (!switch_bootstrap_on_data(vp))
        return 0u;
    const bool isdir = vnode_isdir(vp);
    const bool alias = !isdir && vnode_islnk(vp) && switch_bootstrap_alias(vp);
    const bool member = !alias && switch_bootstrap_member(vp, isdir);
    uint8_t state = static_cast<uint8_t>(SWITCH_BS_CACHE_MEMBER_KNOWN | SWITCH_BS_CACHE_ALIAS_KNOWN |
                                         (member ? SWITCH_BS_CACHE_MEMBER : 0u) | (alias ? SWITCH_BS_CACHE_ALIAS : 0u));
    if (!member) {
        state |= SWITCH_BS_CACHE_APP_KNOWN;
    } else if (want_app) {
        char *path = zalloc(ZV_NAMEI);
        int length = MAXPATHLEN;
        const bool is_app =
            !vn_getpath(vp, path, &length) && switch_bootstrap_app_path(path, SWITCH_BOOTSTRAP_ROOT, false);
        zfree(ZV_NAMEI, path);
        state |= static_cast<uint8_t>(SWITCH_BS_CACHE_APP_KNOWN | (is_app ? SWITCH_BS_CACHE_APP : 0u));
    }
    return state;
}

struct proc {
    vnode_t p_textvp;
    unsigned flags = 0x22002301;
    bool platform = true;
    int64_t p_textoff = 0;
    bool persona = true;
    char p_comm[17] = "";
};

using proc_t = proc *;
proc current{};

proc_t current_proc()
{
    return &current;
}

unsigned proc_getcsflags(proc_t p)
{
    return p->flags;
}

bool csproc_get_platform_binary(proc_t p)
{
    return p->platform;
}

cs_blob *csproc_get_blob(proc_t p)
{
    return p->p_textvp->blob;
}

cs_blob *csvnode_get_blob(vnode_t vp, int64_t offset)
{
    return vp->blob && offset >= vp->blob->csb_base_offset && offset < vp->blob->csb_base_offset + 8192 ? vp->blob
                                                                                                        : nullptr;
}

unsigned csblob_get_flags(cs_blob *blob)
{
    return blob->flags;
}

bool csblob_get_platform_binary(cs_blob *blob)
{
    return blob->platform;
}

const char *csblob_get_identity(cs_blob *blob)
{
    return blob->identity;
}

proc_t proc_task(proc_t p)
{
    return p;
}

bool IOTaskHasEntitlement(proc_t p, const char *name)
{
    return p->persona && !std::strcmp(name, "com.apple.private.persona-mgmt");
}

#include "bootstrap_app_signature.h"
#include "bootstrap_tool_image.h"
#include "bootstrap_persona_caller.h"
#include "bootstrap_service_caller.h"

bool gpu_addon_allowed;

bool switch_gpu_addon_access(vnode_t, int mode)
{
    return gpu_addon_allowed && !(mode & (FWRITE | O_TRUNC | O_APPEND));
}

bool switch_bootstrap_access(vnode_t, int)
{
    return false;
}

struct image_params {
    bool ip_switch_package_exec = false;
    vnode_t ip_vp, ip_scriptvp = nullptr;
    unsigned ip_flags = 0;
    vnode_attr *ip_vattr, *ip_origvattr;
    uint64_t ip_arch_offset = 0;
};

#include "bootstrap_apps.h"

unsigned int preflight(proc_t p, vnode_t vp)
{
    image_params image{};
    image.ip_vp = vp;
    return switch_bootstrap_exec_preflight(p, &image);
}

class BootstrapApps : public testing::Test {
protected:
    Mount mount, system;
    vnode data{&mount, 1, 1, "/private/var"}, parent{&mount, 2, 1, "/private/var/Switch/bootstrap/TEST"};
    vnode root{&mount, 3, 2, SWITCH_BOOTSTRAP_ROOT};
    vnode applications{&mount, 4, 3, SWITCH_BOOTSTRAP_APPLICATIONS};
    vnode app{&mount, 5, 4, SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app"};
    vnode executable{&mount, 6, 5, SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app/Example"};
    vnode asset{&mount, 7, 5, SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app/Info.plist"};
    vnode launcher{&system, 1, 1, "/usr/libexec/xpcproxy"};
    vnode alias{&mount, 8, 1, "/private/var/jb"};
    cs_blob native, signature{SWITCH_BOOTSTRAP_SIGNATURE};
    vnode_attr attributes{}, original{};
    image_params image{};

    void SetUp() override
    {
        mount.nodes = {&data, &parent, &root, &applications, &app, &executable, &asset, &alias};
        executable.directory = asset.directory = alias.directory = launcher.directory = false;
        alias.symlink = true;
        alias.mode = 0777;
        alias.target = SWITCH_BOOTSTRAP_ROOT;
        launcher.blob = &native;
        current = {&launcher};
        gpu_addon_allowed = false;
        switch_bootstrap_root = &root;
        switch_bootstrap_data = &mount;
        switch_bootstrap_root_id = root.id;
        switch_bootstrap_data_id = data.id;
        image = {true, &executable, nullptr, 0, &attributes, &original, 0};
        executable.blob = &signature;
    }

    void TearDown() override
    {
        for (vnode_t node : mount.nodes)
            EXPECT_EQ(node->references, 0);
    }
};

TEST_F(BootstrapApps, PreflightAcceptsUncachedAppButFinalAdmissionRequiresSelectedSignedSlice)
{
    executable.blob = nullptr;
    ASSERT_TRUE(preflight(&current, &executable));
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    executable.blob = &signature;
    ASSERT_EQ(switch_bootstrap_exec_check(&image), 0);
    image.ip_arch_offset = 4096;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    signature.csb_base_offset = 4096;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), 0);
    EXPECT_FALSE(current.flags & CS_ENTITLEMENTS_VALIDATED);
}

TEST_F(BootstrapApps, ExecAndResourceAdmissionRequireNativeCallerAuthority)
{
    ASSERT_TRUE(switch_bootstrap_app_access(&asset, FREAD));
    ASSERT_TRUE(switch_bootstrap_read_access(&asset, FREAD));
    for (unsigned provenance : {2u, 3u, 4u}) {
        native.csb_reconstituted = provenance;
        EXPECT_FALSE(preflight(&current, &executable));
        EXPECT_FALSE(switch_bootstrap_app_access(&asset, FREAD));
    }
    native.csb_reconstituted = 0;
    for (unsigned flag : {CS_VALID, CS_SIGNED}) {
        current.flags &= ~flag;
        EXPECT_FALSE(preflight(&current, &executable));
        EXPECT_FALSE(switch_bootstrap_app_access(&asset, FREAD));
        current.flags |= flag;
    }
    current.platform = false;
    EXPECT_FALSE(preflight(&current, &executable));
    EXPECT_FALSE(switch_bootstrap_app_access(&asset, FREAD));
    current.platform = true;
    launcher.blob = nullptr;
    EXPECT_FALSE(preflight(&current, &executable));
    EXPECT_FALSE(preflight(nullptr, &executable));
}

TEST_F(BootstrapApps, NativeLifecycleReadersNeedNoServiceNameAllowlistOrTweakReadiness)
{
    for (const char *path : {"/System/Library/CoreServices/iconservicesagent", "/usr/libexec/MTLAssetUpgraderD",
                             "/usr/libexec/lsd", "/usr/libexec/switch-appregd"}) {
        launcher.path = path;
        EXPECT_TRUE(switch_bootstrap_app_access(&asset, FREAD));
        EXPECT_TRUE(switch_bootstrap_app_access(&app, FREAD));
        EXPECT_FALSE(preflight(&current, &executable));
    }
    for (int mode : {FWRITE, FREAD | FWRITE, O_TRUNC, O_APPEND, FEXEC})
        EXPECT_FALSE(switch_bootstrap_app_access(&asset, mode));
    EXPECT_FALSE(switch_bootstrap_app_access(&root, FREAD));
    asset.path = SWITCH_BOOTSTRAP_ROOT "/Library/dpkg/status";
    EXPECT_FALSE(switch_bootstrap_app_access(&asset, FREAD));
    executable.path = "/private/var/containers/Bundle/Application/UUID/Example.app/Example";
    EXPECT_FALSE(preflight(&current, &executable));
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
}

TEST_F(BootstrapApps, NativeLogdHelperReadsBootstrapFilesOnly)
{
    vnode usr_lib{&mount, 20, root.id, SWITCH_BOOTSTRAP_ROOT "/usr/lib"};
    vnode injector{&mount, 21, usr_lib.id, SWITCH_BOOTSTRAP_ROOT "/usr/lib/ellekit/libinjector.dylib"};
    injector.directory = false;
    mount.nodes.push_back(&usr_lib);
    mount.nodes.push_back(&injector);

    launcher.path = "/usr/libexec/lsd";
    EXPECT_FALSE(switch_bootstrap_app_access(&injector, FREAD));
    EXPECT_FALSE(switch_bootstrap_read_access(&injector, FREAD));

    launcher.path = "/usr/libexec/logd_helper";
    EXPECT_TRUE(switch_bootstrap_app_access(&injector, FREAD));
    EXPECT_TRUE(switch_bootstrap_read_access(&injector, FREAD));
    EXPECT_FALSE(switch_bootstrap_app_access(&usr_lib, FREAD));
    EXPECT_FALSE(switch_bootstrap_app_access(&root, FREAD));
    for (int mode : {FWRITE, FREAD | FWRITE, O_TRUNC, O_APPEND, FEXEC})
        EXPECT_FALSE(switch_bootstrap_app_access(&injector, mode));

    native.csb_reconstituted = 2;
    EXPECT_FALSE(switch_bootstrap_app_access(&injector, FREAD));
    native.csb_reconstituted = 0;
    injector.uid = 501;
    EXPECT_FALSE(switch_bootstrap_app_access(&injector, FREAD));
    injector.uid = 0;
    injector.links = 2;
    EXPECT_FALSE(switch_bootstrap_app_access(&injector, FREAD));
}

TEST_F(BootstrapApps, MembershipAndMetadataChangesRevokeBothPhasesAndResourceReads)
{
    for (vnode_t node : {&parent, &root, &applications, &app, &executable}) {
        node->uid = 501;
        EXPECT_FALSE(preflight(&current, &executable));
        EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
        node->uid = 0;
        node->mode |= 0020;
        EXPECT_FALSE(preflight(&current, &executable));
        node->mode &= ~0020u;
        node->acl = true;
        EXPECT_FALSE(preflight(&current, &executable));
        node->acl = false;
    }
    executable.links = 2;
    EXPECT_FALSE(preflight(&current, &executable));
    executable.links = 1;
    executable.parent = parent.id;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    asset.links = 2;
    EXPECT_FALSE(switch_bootstrap_app_access(&asset, FREAD));
    asset.links = 1;
    app.uid = 501;
    EXPECT_FALSE(switch_bootstrap_app_access(&asset, FREAD));
}

TEST_F(BootstrapApps, FinalGateRejectsScriptsSetIdsAndChangedSignatureAuthority)
{
    image.ip_scriptvp = &asset;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    image.ip_scriptvp = nullptr;
    image.ip_flags = IMGPF_INTERPRET;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    image.ip_flags = 0;
    for (unsigned mode : {VSUID, VSGID}) {
        executable.mode |= mode;
        EXPECT_FALSE(preflight(&current, &executable));
        executable.mode &= ~mode;
        original.va_mode = mode;
        EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    }
    original.va_mode = 0;
    for (unsigned flag : {CS_VALID, CS_SIGNED, CS_ENTITLEMENTS_VALIDATED}) {
        signature.flags &= ~flag;
        EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
        signature.flags |= flag;
    }
    for (unsigned provenance : {0u, 1u, 2u}) {
        signature.csb_reconstituted = provenance;
        EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    }
    signature.csb_reconstituted = SWITCH_BOOTSTRAP_SIGNATURE;
    signature.platform = false;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    image.ip_switch_package_exec = false;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), 0);
}

TEST_F(BootstrapApps, BundleRoutesPermitAliasesAndNativeExtensionsWhileRejectingEscapes)
{
    for (const char *path : {SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app/PlugIns/Widget.appex/Widget",
                             SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app/XPCServices/Service.xpc/Service"}) {
        executable.path = path;
        EXPECT_TRUE(preflight(&current, &executable));
        EXPECT_EQ(switch_bootstrap_exec_check(&image), 0);
    }
    for (const char *path : {SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app/Frameworks/Kit.framework/Kit",
                             SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app/PlugIns/Bad.app/Bad",
                             SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app/PlugIns/Good.appex/../Bad",
                             SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app/../Outside",
                             SWITCH_BOOTSTRAP_APPLICATIONS "/Example.app/./Example"}) {
        executable.path = path;
        EXPECT_FALSE(preflight(&current, &executable));
    }
    for (const char *path :
         {"/var/Switch/bootstrap/TEST/root/Applications/Example.app/Info.plist",
          "/var/jb/Applications/Example.app/Info.plist", "/private/var/jb/Applications/Example.app/Info.plist"})
        EXPECT_TRUE(switch_bootstrap_app_preflight(&data, path, std::strlen(path)));
    EXPECT_TRUE(switch_bootstrap_app_lookup(&root, "Applications", 12));
    EXPECT_TRUE(switch_bootstrap_app_lookup(&data, "jb", 2));
    EXPECT_FALSE(switch_bootstrap_app_lookup(&root, "Library", 7));
    EXPECT_FALSE(switch_bootstrap_app_lookup(&app, "..", 2));
    EXPECT_FALSE(switch_bootstrap_app_preflight(&app, "../../Library/dpkg/status", 25));
    EXPECT_FALSE(switch_bootstrap_app_preflight(&data, "/var/jb/Library/dpkg/status", 25));
    ASSERT_TRUE(switch_bootstrap_app_access(&alias, FREAD));
    alias.target = SWITCH_BOOTSTRAP_ROOT "/Library";
    EXPECT_FALSE(switch_bootstrap_app_access(&alias, FREAD));
    alias.target = SWITCH_BOOTSTRAP_ROOT;
    alias.uid = 501;
    EXPECT_FALSE(switch_bootstrap_app_access(&alias, FREAD));
}

TEST_F(BootstrapApps, LaunchProxyAndAdmittedCommandCanRunUncachedToolsAndCompiledMaintainers)
{
    executable.path = SWITCH_BOOTSTRAP_ROOT "/usr/bin/dash";
    EXPECT_EQ(preflight(&current, &executable), SWITCH_BOOTSTRAP_EXEC_LAUNCHER);
    executable.path = SWITCH_BOOTSTRAP_ROOT "/Library/dpkg/info/package.postinst";
    EXPECT_EQ(preflight(&current, &executable), SWITCH_BOOTSTRAP_EXEC_LAUNCHER);
    EXPECT_EQ(switch_bootstrap_exec_check(&image), 0);
    vnode caller{&mount, 9, root.id, SWITCH_BOOTSTRAP_ROOT "/usr/bin/sbreload"};
    caller.directory = false;
    caller.blob = &signature;
    current.p_textvp = &caller;
    EXPECT_EQ(preflight(&current, &executable), SWITCH_BOOTSTRAP_EXEC_CALLER);
    executable.blob = nullptr;
    EXPECT_EQ(preflight(&current, &executable), SWITCH_BOOTSTRAP_EXEC_CALLER);
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    executable.blob = &signature;
    caller.uid = 501;
    EXPECT_EQ(preflight(&current, &executable), 0u);
    caller.uid = 0;
    signature.csb_reconstituted = 2;
    EXPECT_EQ(preflight(&current, &executable), 0u);
    signature.csb_reconstituted = SWITCH_BOOTSTRAP_SIGNATURE;
    caller.path = SWITCH_BOOTSTRAP_APPLICATIONS "/Other.app/Other";
    EXPECT_EQ(preflight(&current, &executable), 0u);
}

TEST_F(BootstrapApps, ExactSileoAndNativeHelperReuseTheirExistingAuthority)
{
    executable.path = SWITCH_BOOTSTRAP_ROOT "/usr/bin/dpkg";
    vnode caller{&mount, 9, root.id, SWITCH_BOOTSTRAP_ROOT "/Applications/Sileo.app/Sileo"};
    caller.directory = false;
    caller.blob = &signature;
    current.p_textvp = &caller;
    current.flags |= CS_ENTITLEMENTS_VALIDATED;
    signature.identity = SWITCH_BOOTSTRAP_SILEO_IDENTITY;
    EXPECT_EQ(preflight(&current, &executable), SWITCH_BOOTSTRAP_EXEC_CALLER);
    current.persona = false;
    EXPECT_EQ(preflight(&current, &executable), 0u);
    current.persona = true;
    signature.identity = "other.app";
    EXPECT_EQ(preflight(&current, &executable), 0u);
    current.p_textvp = &launcher;
    launcher.path = SWITCH_BOOTSTRAP_HELPER;
    native.identity = SWITCH_BOOTSTRAP_HELPER_IDENTITY;
    EXPECT_EQ(preflight(&current, &executable), SWITCH_BOOTSTRAP_EXEC_CALLER);
    launcher.path = "/usr/libexec/other-native-service";
    EXPECT_EQ(preflight(&current, &executable), 0u);
}

TEST_F(BootstrapApps, MaintainerScriptsRequireRetainedOwnedOriginalAndSignedInterpreter)
{
    asset.path = SWITCH_BOOTSTRAP_ROOT "/Library/dpkg/info/package.postinst";
    executable.path = SWITCH_BOOTSTRAP_ROOT "/usr/bin/dash";
    image.ip_flags = IMGPF_INTERPRET;
    image.ip_scriptvp = &asset;
    EXPECT_EQ(switch_bootstrap_exec_preflight(&current, &image), SWITCH_BOOTSTRAP_EXEC_LAUNCHER);
    EXPECT_EQ(switch_bootstrap_exec_check(&image), 0);
    asset.uid = 501;
    EXPECT_EQ(switch_bootstrap_exec_preflight(&current, &image), 0u);
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    asset.uid = 0;
    asset.mode |= VSUID;
    EXPECT_EQ(switch_bootstrap_exec_preflight(&current, &image), 0u);
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    asset.mode &= ~VSUID;
    asset.links = 2;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    asset.links = 1;
    executable.mount = &system;
    executable.path = "/usr/bin/env";
    executable.blob = nullptr;
    EXPECT_EQ(switch_bootstrap_exec_preflight(&current, &image), SWITCH_BOOTSTRAP_EXEC_LAUNCHER);
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    executable.blob = &native;
    native.flags = CS_VALID;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), 0);
    for (unsigned provenance : {2u, 3u}) {
        native.csb_reconstituted = provenance;
        EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    }
    native.csb_reconstituted = 0;
    native.flags = 0;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    native.flags = CS_VALID;
    native.platform = false;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    native.platform = true;
    image.ip_arch_offset = 4096;
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
    image.ip_arch_offset = 0;
    image.ip_scriptvp = nullptr;
    EXPECT_EQ(switch_bootstrap_exec_preflight(&current, &image), 0u);
    EXPECT_EQ(switch_bootstrap_exec_check(&image), EPERM);
}

TEST_F(BootstrapApps, InactiveOrOffVolumeFastPathsSkipPathAllocation)
{
    zalloc_calls = 0;
    vnode foreign{&system, 10, 1, "/System/Library/Frameworks/Foundation.framework/Foundation"};
    foreign.directory = false;
    EXPECT_FALSE(switch_bootstrap_app_access(&foreign, FREAD));
    EXPECT_FALSE(switch_bootstrap_read_access(&foreign, FREAD));
    EXPECT_FALSE(switch_bootstrap_app_lookup(&foreign, "Foundation", 10));
    EXPECT_EQ(preflight(&current, &foreign), 0u);
    EXPECT_EQ(zalloc_calls, 0);

    vnode ordinary_dir{&mount, 11, data.id, "/private/var/mobile/Library/Caches"};
    vnode ordinary_file{&mount, 12, ordinary_dir.id, "/private/var/mobile/Library/Caches/cache.db"};
    ordinary_file.directory = false;
    ordinary_dir.uid = 501;
    ordinary_file.uid = 501;
    mount.nodes.push_back(&ordinary_dir);
    mount.nodes.push_back(&ordinary_file);
    EXPECT_FALSE(switch_bootstrap_app_access(&ordinary_file, FREAD));
    EXPECT_FALSE(switch_bootstrap_read_access(&ordinary_file, FREAD));
    EXPECT_FALSE(switch_bootstrap_app_lookup(&ordinary_dir, "cache.db", 8));
    EXPECT_FALSE(switch_bootstrap_app_preflight(&ordinary_dir, "cache.db", 8));
    EXPECT_EQ(preflight(&current, &ordinary_file), 0u);
    EXPECT_EQ(zalloc_calls, 0);

    switch_bootstrap_root = nullptr;
    EXPECT_FALSE(switch_bootstrap_app_access(&asset, FREAD));
    EXPECT_FALSE(switch_bootstrap_read_access(&asset, FREAD));
    EXPECT_FALSE(switch_bootstrap_app_lookup(&root, "Applications", 12));
    EXPECT_FALSE(switch_bootstrap_app_preflight(&data, "/var/jb/Applications/Example.app/Info.plist", 43));
    EXPECT_EQ(preflight(&current, &executable), 0u);
    EXPECT_EQ(zalloc_calls, 0);
}

TEST_F(BootstrapApps, LogdHelperGetsReadOnlyBootstrapAccessWithoutWeakeningOtherServices)
{
    vnode usr{&mount, 13, root.id, SWITCH_BOOTSTRAP_ROOT "/usr"};
    vnode lib{&mount, 14, usr.id, SWITCH_BOOTSTRAP_ROOT "/usr/lib"};
    vnode ellekit{&mount, 15, lib.id, SWITCH_BOOTSTRAP_ROOT "/usr/lib/ellekit"};
    vnode injector{&mount, 16, ellekit.id, SWITCH_BOOTSTRAP_ROOT "/usr/lib/ellekit/libinjector.dylib"};
    injector.directory = false;
    mount.nodes.insert(mount.nodes.end(), {&usr, &lib, &ellekit, &injector});

    EXPECT_FALSE(switch_bootstrap_app_access(&injector, FREAD));
    EXPECT_FALSE(switch_bootstrap_app_lookup(&ellekit, "libinjector.dylib", 17));
    EXPECT_FALSE(
        switch_bootstrap_app_preflight(&data, SWITCH_BOOTSTRAP_ROOT "/usr/lib/ellekit/libinjector.dylib",
                                       std::strlen(SWITCH_BOOTSTRAP_ROOT "/usr/lib/ellekit/libinjector.dylib")));

    std::strcpy(current.p_comm, "logd_helper");
    EXPECT_FALSE(switch_bootstrap_app_access(&injector, FREAD));

    launcher.path = "/usr/libexec/logd_helper";
    EXPECT_TRUE(switch_bootstrap_app_access(&injector, FREAD));
    EXPECT_TRUE(switch_bootstrap_read_access(&injector, FREAD));
    for (int mode : {FWRITE, FREAD | FWRITE, O_TRUNC, O_APPEND, FEXEC})
        EXPECT_FALSE(switch_bootstrap_app_access(&injector, mode));

    for (const char *path : {
             SWITCH_BOOTSTRAP_ROOT "/usr/lib/ellekit/libinjector.dylib",
             "/var/Switch/bootstrap/TEST/root/usr/lib/ellekit/libinjector.dylib",
             "/var/jb/usr/lib/ellekit/libinjector.dylib",
             "/private/var/jb/usr/lib/ellekit/libinjector.dylib",
         }) {
        EXPECT_TRUE(switch_bootstrap_app_preflight(&data, path, std::strlen(path))) << path;
    }
    EXPECT_TRUE(switch_bootstrap_app_lookup(&root, "usr", 3));
    EXPECT_TRUE(switch_bootstrap_app_lookup(&ellekit, "libinjector.dylib", 17));
    EXPECT_TRUE(switch_bootstrap_app_preflight(&ellekit, "libinjector.dylib", 17));

    for (const char *bad : {
             SWITCH_BOOTSTRAP_ROOT "/../outside",
             "/var/jb/usr/../etc/passwd",
             "/var/jb//usr/lib/ellekit/libinjector.dylib",
             "/private/var/mobile/Library/Preferences/com.apple.foo.plist",
         }) {
        EXPECT_FALSE(switch_bootstrap_app_preflight(&data, bad, std::strlen(bad))) << bad;
    }

    vnode outside{&mount, 17, data.id, "/private/var/mobile/secret"};
    outside.directory = false;
    mount.nodes.push_back(&outside);
    EXPECT_FALSE(switch_bootstrap_app_access(&outside, FREAD));

    native.csb_reconstituted = 2;
    EXPECT_FALSE(switch_bootstrap_app_access(&injector, FREAD));
    native.csb_reconstituted = 0;

    current.platform = false;
    EXPECT_FALSE(switch_bootstrap_app_access(&injector, FREAD));
    current.platform = true;

    vnode bind_addon{&system, 18, 1, "/System/Library/Extensions/TegraGM20BMetal.pack/pack.bin"};
    bind_addon.directory = false;
    gpu_addon_allowed = true;
    EXPECT_TRUE(switch_bootstrap_read_access(&bind_addon, FREAD));
    EXPECT_FALSE(switch_bootstrap_read_access(&bind_addon, FWRITE));
    EXPECT_FALSE(switch_bootstrap_read_access(&bind_addon, FREAD | O_TRUNC));
}
}

TEST(BootstrapAppsSource, BothKernelsCheckFinalSelectedImageBeforeCommittingItsMap)
{
    for (const char *version : {"10063.141.1", "12377.121.6"}) {
        const std::string base = std::string("../xnu-") + version + "/bsd/";
        const auto exec = switch_ios::test::CodeText(switch_ios::test::SourceText(base + "kern/kern_exec.c"));
        EXPECT_TRUE(exec.before("lret = load_machfile(imgp", "switch_bootstrap_exec_check(imgp)"));
        EXPECT_TRUE(exec.before("switch_bootstrap_exec_check(imgp)", "swap_task_map("));
        EXPECT_TRUE(exec.has("if ((error = switch_bootstrap_exec_check(imgp))) {"
                             "imgp->ip_free_map = map; map = VM_MAP_NULL; goto badtoolate; }"));
        const auto fields = switch_ios::test::CodeText(switch_ios::test::SourceText(base + "sys/imgact.h"));
        EXPECT_TRUE(fields.has("bool ip_switch_package_exec;"));
    }
}
