// <switch/protection_rules.h>: which class an unlabelled vnode reads as, the label a new one needs, the label kept out
// of listxattr; and where 12377's hooks sit: after authorization and the MAC check, before the filesystem sees a
// class, with every failed label write failing its call.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <string>

#include "kernel/tests/test_text.h"

#include <switch/protection.h>
#include <switch/protection_rules.h>

using switch_ios::test::Body;
using switch_ios::test::ReadRunfile;
using testing::HasSubstr;
using testing::Not;

namespace {

size_t Hide(std::string *names)
{
    return switch_protection_hide(names->data(), names->size(), SWITCH_PROTECTION_XATTR);
}

const std::string kLabel = std::string(SWITCH_PROTECTION_XATTR) + '\0';

TEST(SwitchProtection, UnlabelledVnodesBeforeTheEpochReadAsD)
{
    EXPECT_EQ(switch_protection_unlabelled(false, true, 99, 100), SWITCH_PROTECTION_D);
    EXPECT_EQ(switch_protection_unlabelled(true, true, 99, 100), SWITCH_PROTECTION_D);
}

TEST(SwitchProtection, UnlabelledVnodesSinceTheEpochReadAsNewOnes)
{
    EXPECT_EQ(switch_protection_unlabelled(false, true, 100, 100), SWITCH_PROTECTION_C);
    EXPECT_EQ(switch_protection_unlabelled(true, true, 101, 100), SWITCH_PROTECTION_DIR_NONE);
    EXPECT_EQ(switch_protection_unlabelled(false, false, 0, 100), SWITCH_PROTECTION_C);
}

TEST(SwitchProtection, ANewVnodeIsLabelledOnlyWhenItWouldReadOtherwise)
{
    EXPECT_EQ(switch_protection_created_label(false, SWITCH_PROTECTION_DEFAULT, false, 0), SWITCH_PROTECTION_DEFAULT);
    EXPECT_EQ(switch_protection_created_label(false, SWITCH_PROTECTION_C, false, 0), SWITCH_PROTECTION_DEFAULT);
    EXPECT_EQ(switch_protection_created_label(false, SWITCH_PROTECTION_D, false, 0), SWITCH_PROTECTION_D);
    EXPECT_EQ(switch_protection_created_label(false, 1, true, SWITCH_PROTECTION_D), 1);
    EXPECT_EQ(switch_protection_created_label(true, SWITCH_PROTECTION_DIR_NONE, false, 0), SWITCH_PROTECTION_DEFAULT);
}

TEST(SwitchProtection, ANewVnodeTakesItsLabelledDirectorysClass)
{
    EXPECT_EQ(switch_protection_created_label(false, SWITCH_PROTECTION_DEFAULT, true, SWITCH_PROTECTION_D),
              SWITCH_PROTECTION_D);
    EXPECT_EQ(switch_protection_created_label(true, SWITCH_PROTECTION_DEFAULT, true, SWITCH_PROTECTION_C),
              SWITCH_PROTECTION_C);
    EXPECT_EQ(switch_protection_created_label(false, SWITCH_PROTECTION_DEFAULT, true, SWITCH_PROTECTION_C),
              SWITCH_PROTECTION_DEFAULT);
    EXPECT_EQ(switch_protection_created_label(false, SWITCH_PROTECTION_DEFAULT, true, SWITCH_PROTECTION_DIR_NONE),
              SWITCH_PROTECTION_DEFAULT);
    EXPECT_EQ(switch_protection_created_label(true, SWITCH_PROTECTION_DEFAULT, true, SWITCH_PROTECTION_DIR_NONE),
              SWITCH_PROTECTION_DEFAULT);
}

TEST(SwitchProtection, ListxattrLosesOnlyTheLabel)
{
    std::string names = std::string("a\0", 2) + kLabel + std::string("b\0", 2);
    EXPECT_EQ(Hide(&names), 4u);
    EXPECT_EQ(names.substr(0, 4), std::string("a\0b\0", 4));

    names = kLabel + std::string("b\0", 2);
    EXPECT_EQ(Hide(&names), 2u);
    EXPECT_EQ(names.substr(0, 2), std::string("b\0", 2));

    names = kLabel;
    EXPECT_EQ(Hide(&names), 0u);

    names = std::string(SWITCH_PROTECTION_XATTR) + "X" + '\0' + "c";
    EXPECT_EQ(Hide(&names), names.size());
}

TEST(SwitchProtection, TheLabelIsInTheNamespaceUserlandCannotTouch)
{
    EXPECT_EQ(strncmp(SWITCH_PROTECTION_XATTR, "com.apple.system.", 17), 0);
    const std::string xattr = ReadRunfile(VFS_XATTR_12377);
    EXPECT_THAT(Body(xattr, "\nxattr_protected(const char *attrname)\n"),
                HasSubstr("return !strncmp(attrname, \"com.apple.system.\", 17);"));
    const std::string check = Body(ReadRunfile(VFS_SYSCALLS_12377), "\nxattr_entitlement_check(");
    EXPECT_THAT(check, HasSubstr("if (strcmp(attrname, KAUTH_FILESEC_XATTR) == 0) {"));
    EXPECT_THAT(check, HasSubstr("return EPERM;"));
}

TEST(SwitchProtection, SetattrlistLabelsAfterAuthorizationAndTheMacCheck)
{
    const std::string body = Body(ReadRunfile(VFS_ATTRLIST_12377), "\nsetattrlist_internal(vnode_t vp,");
    const size_t unpack =
        body.find("ATTR_UNPACK(va.va_dataprotect_class);\n"
                  "\t\tVATTR_SET_ACTIVE(&va, va_dataprotect_class);\n"
                  "#if CONFIG_MACF\n"
                  "\t\tif ((error = mac_vnode_check_dataprotect_set(ctx, vp, &va.va_dataprotect_class)))");
    const size_t authorize = body.find("vnode_authorize(vp, NULL, action, ctx)");
    const size_t begin = body.find("switch_protection_setattr_begin(vp, &va, &switch_class, ctx)");
    const size_t setattr = body.find("vnode_setattr(vp, &va, ctx)");
    const size_t end = body.find("if ((error = switch_protection_setattr_end(vp, switch_class, ctx)) != 0) {");
    ASSERT_NE(unpack, std::string::npos);
    ASSERT_NE(end, std::string::npos);
    EXPECT_LT(unpack, authorize);
    EXPECT_LT(authorize, begin);
    EXPECT_LT(begin, setattr);
    EXPECT_LT(setattr, end);
    EXPECT_THAT(body, Not(HasSubstr("switch_protection_set(")));
}

TEST(SwitchProtection, FcntlLabelsAfterTheWriteRightAndTheMacCheck)
{
    const std::string source = ReadRunfile(KERN_DESCRIP_12377);
    const size_t set = source.find("\tcase F_SETPROTECTIONCLASS: {");
    ASSERT_NE(set, std::string::npos);
    const std::string body = source.substr(set, source.find("\tcase F_TRANSCODEKEY: {", set) - set);
    const size_t right = body.find("(KAUTH_VNODE_ACCESS | KAUTH_VNODE_WRITE_DATA)");
    const size_t mac = body.find("mac_vnode_check_dataprotect_set(ctx, vp, &dataprotect_class)");
    const size_t label = body.find("error = switch_protection_set(vp, (int32_t)tmp, ctx);");
    ASSERT_NE(label, std::string::npos);
    EXPECT_LT(right, mac);
    EXPECT_LT(mac, label);
}

TEST(SwitchProtection, ACreateWhoseLabelFailsFails)
{
    const std::string body = Body(ReadRunfile(VFS_SUBR_12377), "\nvn_create(vnode_t dvp,");
    const size_t begin = body.find("if ((error = switch_protection_create_begin(dvp, vap, &switch_class)) != 0) {");
    const size_t create = body.find("error = vn_create_reg(");
    const size_t end = body.find("error = switch_protection_create_end(dvp, *vpp, switch_class, ctx);");
    const size_t cleanup = body.find("if ((error != 0) && (vp != (vnode_t)0)) {");
    ASSERT_NE(end, std::string::npos);
    EXPECT_LT(begin, create);
    EXPECT_LT(create, end);
    EXPECT_LT(end, cleanup);
}

TEST(SwitchProtection, BulkClassRequestsKeepNativeGetattrlistbulkAndPatchUncachedEntries)
{
    const std::string source = ReadRunfile(VFS_ATTRLIST_12377);
    const std::string body = Body(source, "\ngetattrlistbulk(proc_t p,");
    EXPECT_THAT(body, Not(HasSubstr("switch_protection_bulk_by_entry")));
    const size_t begin = body.find("switch_protection_bulk_begin(dvp, al.commonattr, va, auio,");
    const size_t vnop = body.find("VNOP_GETATTRLISTBULK(dvp,");
    const size_t end = body.find("switch_protection_bulk_end(&switch_bulk, dvp, auio,");
    const size_t fallback = body.find("readdirattr(dvp, fvdata, auio,");
    ASSERT_NE(begin, std::string::npos);
    ASSERT_NE(vnop, std::string::npos);
    ASSERT_NE(end, std::string::npos);
    ASSERT_NE(fallback, std::string::npos);
    EXPECT_LT(begin, vnop);
    EXPECT_LT(vnop, end);
    EXPECT_LT(end, fallback);

    const std::string pack = Body(source, "\nvfs_attr_pack_internal(mount_t mp,");
    EXPECT_THAT(pack, HasSubstr("switch_protection_getattr_bulk("));
    EXPECT_THAT(pack, HasSubstr("switch_protection_bulk_packed(auio,"));
}

TEST(SwitchProtection, BulkDecideResolvesNoXattrsAndCacheHitsInlineAndQueuesMisses)
{
    int32_t pclass = -1;
    EXPECT_EQ(switch_protection_bulk_decide(false, true, false, false, 0, 100, false, false, 0, &pclass),
              SWITCH_PROTECTION_BULK_RESOLVED);
    EXPECT_EQ(pclass, SWITCH_PROTECTION_D);

    EXPECT_EQ(switch_protection_bulk_decide(true, false, false, true, 200, 100, false, false, 0, &pclass),
              SWITCH_PROTECTION_BULK_RESOLVED);
    EXPECT_EQ(pclass, SWITCH_PROTECTION_D);

    EXPECT_EQ(switch_protection_bulk_decide(true, true, false, true, 99, 100, true, false, 0, &pclass),
              SWITCH_PROTECTION_BULK_RESOLVED);
    EXPECT_EQ(pclass, SWITCH_PROTECTION_D);

    EXPECT_EQ(switch_protection_bulk_decide(true, true, false, true, 150, 100, true, false, 0, &pclass),
              SWITCH_PROTECTION_BULK_RESOLVED);
    EXPECT_EQ(pclass, SWITCH_PROTECTION_C);

    EXPECT_EQ(switch_protection_bulk_decide(true, false, true, true, 150, 100, true, false, 0, &pclass),
              SWITCH_PROTECTION_BULK_RESOLVED);
    EXPECT_EQ(pclass, SWITCH_PROTECTION_DIR_NONE);

    EXPECT_EQ(
        switch_protection_bulk_decide(true, true, false, true, 150, 100, false, true, SWITCH_PROTECTION_D, &pclass),
        SWITCH_PROTECTION_BULK_RESOLVED);
    EXPECT_EQ(pclass, SWITCH_PROTECTION_D);

    EXPECT_EQ(switch_protection_bulk_decide(true, true, false, true, 150, 100, false, false, 0, &pclass),
              SWITCH_PROTECTION_BULK_FIXUP);
    EXPECT_EQ(pclass, SWITCH_PROTECTION_C);

    EXPECT_EQ(switch_protection_bulk_decide(true, true, false, false, 0, 100, true, false, 0, &pclass),
              SWITCH_PROTECTION_BULK_FALLBACK);
    EXPECT_EQ(switch_protection_bulk_decide(true, true, false, false, 0, 100, false, false, 0, &pclass),
              SWITCH_PROTECTION_BULK_FALLBACK);
}

TEST(SwitchProtection, InodeSeqlockCacheStoresInvalidatesAndRejectsOddSeq)
{
    struct switch_protection_ino_slot slots[SWITCH_PROTECTION_INO_CACHE_SIZE] = {};
    uint8_t out = 0;
    EXPECT_FALSE(switch_protection_ino_read(slots, 4242, &out));

    const uint32_t idx = switch_protection_ino_index(4242);
    const uint8_t state =
        SWITCH_PROT_LABEL_KNOWN | SWITCH_PROT_LABELLED | SWITCH_PROT_CLASS_KNOWN | SWITCH_PROTECTION_D;
    switch_protection_ino_write_locked(&slots[idx], 4242, state);
    EXPECT_TRUE(switch_protection_ino_read(slots, 4242, &out));
    EXPECT_EQ(out, state);
    EXPECT_FALSE(switch_protection_ino_read(slots, 4243, &out));

    slots[idx].seq |= 1u;
    EXPECT_FALSE(switch_protection_ino_read(slots, 4242, &out));
    slots[idx].seq &= ~1u;
    EXPECT_TRUE(switch_protection_ino_read(slots, 4242, &out));

    switch_protection_ino_write_locked(&slots[idx], 0, 0);
    EXPECT_FALSE(switch_protection_ino_read(slots, 4242, &out));
}

TEST(SwitchProtection, ListxattrAndStatfsGoThroughTheHooks)
{
    const std::string syscalls = ReadRunfile(VFS_SYSCALLS_12377);
    for (const char *signature : {"\nlistxattr(proc_t p,", "\nflistxattr(proc_t p,"}) {
        const std::string body = Body(syscalls, signature);
        EXPECT_THAT(body, HasSubstr("error = switch_protection_listxattr(vp, auio, &attrsize, uap->options,"))
            << signature;
        EXPECT_THAT(body, Not(HasSubstr("vn_listxattr("))) << signature;
    }
    const std::string flags = "f_flags = (mp->mnt_flag & MNT_VISFLAGMASK) | switch_protection_mount_flags(mp);";
    for (const char *path : {VFS_SYSCALLS_12377, VFS_SUBR_12377}) {
        const std::string source = ReadRunfile(path);
        EXPECT_THAT(source, Not(HasSubstr("f_flags = mp->mnt_flag & MNT_VISFLAGMASK;"))) << path;
        EXPECT_THAT(source, HasSubstr(flags)) << path;
    }
}

TEST(SwitchProtection, RawEncryptedOpenClearsEncryptedModeOnData)
{
    const std::string open = Body(ReadRunfile(VFS_VNOPS_12377), "\nvn_open_auth(struct nameidata *ndp,");
    const size_t compound_strip = open.find("int open_fmode = switch_protection_open_mode(dvp, fmode);\n"
                                            "\t\t\t\tuint32_t stripped_cn = (open_fmode != fmode) ? "
                                            "(ndp->ni_cnd.cn_flags & CN_RAW_ENCRYPTED) : 0;");
    const size_t compound_open =
        open.find("error = VNOP_COMPOUND_OPEN(dvp, &ndp->ni_vp, ndp, 0, open_fmode, NULL, NULL, ctx);", compound_strip);
    const size_t restore_cn = open.find("ndp->ni_cnd.cn_flags |= stripped_cn;", compound_open);
    const size_t direct_strip = open.find("fmode = switch_protection_open_mode(vp, fmode);");
    const size_t direct_open = open.find("error = VNOP_OPEN(vp, fmode, ctx);");
    ASSERT_NE(compound_strip, std::string::npos);
    ASSERT_NE(compound_open, std::string::npos);
    ASSERT_NE(restore_cn, std::string::npos);
    ASSERT_NE(direct_strip, std::string::npos);
    EXPECT_LT(compound_strip, compound_open);
    EXPECT_LT(compound_open, restore_cn);
    EXPECT_LT(direct_strip, direct_open);

    const std::string lookup = ReadRunfile(VFS_LOOKUP_12377);
    EXPECT_THAT(lookup, HasSubstr("if ((cnp->cn_flags & CN_RAW_ENCRYPTED) && !switch_protection_volume(dp)) {\n"
                                  "\t\tnsflags |= NS_GETRAWENCRYPTED;"));

    const std::string vnop_lookup = Body(ReadRunfile(KPI_VFS_12377), "\nVNOP_LOOKUP(vnode_t dvp,");
    const size_t lookup_strip =
        vnop_lookup.find("if (cnp != NULL && (cnp->cn_flags & CN_RAW_ENCRYPTED) && switch_protection_volume(dvp)) {\n"
                         "\t\tstripped_cn = CN_RAW_ENCRYPTED;\n"
                         "\t\tcnp->cn_flags &= ~stripped_cn;");
    const size_t lookup_call = vnop_lookup.find("_err = (*dvp->v_op[vnop_lookup_desc.vdesc_offset])(&a);");
    const size_t lookup_restore =
        vnop_lookup.find("if (stripped_cn) {\n\t\tcnp->cn_flags |= stripped_cn;", lookup_call);
    ASSERT_NE(lookup_strip, std::string::npos);
    ASSERT_NE(lookup_call, std::string::npos);
    ASSERT_NE(lookup_restore, std::string::npos);
    EXPECT_LT(lookup_strip, lookup_call);
    EXPECT_LT(lookup_call, lookup_restore);
}

TEST(SwitchProtection, ClassKeybagFsctlSucceedsForUnlockedAndReturnsEnotsupOtherwise)
{
    EXPECT_EQ(SWITCH_APFSIOC_VOLUME_CLASSKB_OP, 0x80284a5au);

    int error = -1;
    EXPECT_TRUE(switch_protection_fsctl_decide(true, SWITCH_APFSIOC_VOLUME_CLASSKB_OP, true,
                                               SWITCH_APFSIOC_CLASSKB_OP_WAIT_UNLOCKED, ENOTSUP, EINVAL, &error));
    EXPECT_EQ(error, 0);

    error = -1;
    EXPECT_TRUE(switch_protection_fsctl_decide(true, SWITCH_APFSIOC_VOLUME_CLASSKB_OP, true,
                                               SWITCH_APFSIOC_CLASSKB_OP_WAIT_LOCKED, ENOTSUP, EINVAL, &error));
    EXPECT_EQ(error, ENOTSUP);

    for (const uint32_t unknown_op : {0u, 1u, 6u, 99u}) {
        error = -1;
        EXPECT_TRUE(switch_protection_fsctl_decide(true, SWITCH_APFSIOC_VOLUME_CLASSKB_OP, true, unknown_op, ENOTSUP,
                                                   EINVAL, &error))
            << unknown_op;
        EXPECT_EQ(error, ENOTSUP) << unknown_op;
    }

    error = -1;
    EXPECT_TRUE(switch_protection_fsctl_decide(true, SWITCH_APFSIOC_VOLUME_CLASSKB_OP, false,
                                               SWITCH_APFSIOC_CLASSKB_OP_WAIT_UNLOCKED, ENOTSUP, EINVAL, &error));
    EXPECT_EQ(error, EINVAL);

    error = -1;
    EXPECT_FALSE(switch_protection_fsctl_decide(false, SWITCH_APFSIOC_VOLUME_CLASSKB_OP, true,
                                                SWITCH_APFSIOC_CLASSKB_OP_WAIT_UNLOCKED, ENOTSUP, EINVAL, &error));
    EXPECT_EQ(error, -1);

    error = -1;
    EXPECT_FALSE(switch_protection_fsctl_decide(true, 0x80284a5bu, true, SWITCH_APFSIOC_CLASSKB_OP_WAIT_UNLOCKED,
                                                ENOTSUP, EINVAL, &error));
    EXPECT_EQ(error, -1);

    const std::string fsctl = Body(ReadRunfile(VFS_SYSCALLS_12377), "\nfsctl_internal(proc_t p,");
    const size_t copyin = fsctl.find("error = copyin(udata, data, size);");
    const size_t reject = fsctl.find("case F_RELEASE_BG_ACCESS:");
    const size_t hook = fsctl.find("if (switch_protection_fsctl(vp, cmd, data, &error)) {\n\t\t\tbreak;");
    const size_t ioctl = fsctl.find("error = VNOP_IOCTL(vp, cmd, data, (int)options, ctx);", hook);
    const size_t diag = fsctl.find("switch_fsctl_failed(vp, cmd, data, error, ctx);", ioctl);
    ASSERT_NE(copyin, std::string::npos);
    ASSERT_NE(reject, std::string::npos);
    ASSERT_NE(hook, std::string::npos);
    ASSERT_NE(ioctl, std::string::npos);
    ASSERT_NE(diag, std::string::npos);
    EXPECT_LT(copyin, reject);
    EXPECT_LT(reject, hook);
    EXPECT_LT(hook, ioctl);
    EXPECT_LT(ioctl, diag);
}

TEST(SwitchProtection, BackgroundAccessFcntlRunsAfterAuthorizationAndCopyinOnData)
{
    int error = -1;
    EXPECT_TRUE(switch_protection_bg_access_decide(true, &error));
    EXPECT_EQ(error, 0);

    error = -1;
    EXPECT_FALSE(switch_protection_bg_access_decide(false, &error));
    EXPECT_EQ(error, -1);

    const std::string source = ReadRunfile(KERN_DESCRIP_12377);
    const size_t start = source.find("\tcase F_ASSERT_BG_ACCESS:");
    ASSERT_NE(start, std::string::npos);
    const std::string body = source.substr(start, source.find("\tcase F_DIRLSEEK: {", start) - start);
    const size_t platform = body.find("if (!csproc_get_platform_binary(p))");
    const size_t isreg = body.find("if (!vnode_isreg(vp))");
    const size_t auth =
        body.find("vnode_authorize(vp, NULLVP, (KAUTH_VNODE_ACCESS | KAUTH_VNODE_READ_DATA), &context)");
    const size_t copyin = body.find("copyin(argp, (caddr_t)&args, sizeof(args))");
    const size_t assert_hook = body.find("if (!switch_protection_bg_access(vp, &error)) {", copyin);
    const size_t assert_ioctl = body.find("VNOP_IOCTL(vp, F_ASSERT_BG_ACCESS,", assert_hook);
    const size_t release_hook = body.find("if (!switch_protection_bg_access(vp, &error)) {", assert_ioctl);
    const size_t release_ioctl = body.find("VNOP_IOCTL(vp, F_RELEASE_BG_ACCESS,", release_hook);
    ASSERT_NE(platform, std::string::npos);
    ASSERT_NE(isreg, std::string::npos);
    ASSERT_NE(auth, std::string::npos);
    ASSERT_NE(copyin, std::string::npos);
    ASSERT_NE(assert_hook, std::string::npos);
    ASSERT_NE(assert_ioctl, std::string::npos);
    ASSERT_NE(release_hook, std::string::npos);
    ASSERT_NE(release_ioctl, std::string::npos);
    EXPECT_LT(platform, isreg);
    EXPECT_LT(isreg, auth);
    EXPECT_LT(auth, copyin);
    EXPECT_LT(copyin, assert_hook);
    EXPECT_LT(assert_hook, assert_ioctl);
    EXPECT_LT(assert_ioctl, release_hook);
    EXPECT_LT(release_hook, release_ioctl);
}

}  // namespace
