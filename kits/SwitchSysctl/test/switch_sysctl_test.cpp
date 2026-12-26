// switch_sysctl_oid fills what arm64 sysctl_register_oid requires: CTLFLAG_OID2 and SYSCTL_OID_VERSION.
#include "kits/SwitchSysctl/SwitchSysctl.h"
#include "kits/SwitchSysctl/SwitchSysctlBatch.h"

#include <gtest/gtest.h>

struct sysctl_oid_list sysctl__kern_children = {};
unsigned gSysctlRegistered = 0;
unsigned gSysctlUnregistered = 0;

namespace {
int handler(struct sysctl_oid *, void *, int, struct sysctl_req *)
{
    return 0;
}

TEST(SwitchSysctl, OidIsVersioned)
{
    struct sysctl_oid_list parent = {};
    struct sysctl_oid oid;
    memset(&oid, 0x5a, sizeof(oid));
    switch_sysctl_oid(&oid, &parent, "monotonicclock", CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_KERN, handler, "IU", "d");
    EXPECT_EQ(oid.oid_kind, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_KERN | CTLFLAG_OID2);
    EXPECT_EQ(oid.oid_version, SYSCTL_OID_VERSION);
    EXPECT_EQ(oid.oid_number, OID_AUTO);
    EXPECT_EQ(oid.oid_parent, &parent);
    EXPECT_EQ(oid.oid_link.sle_next, nullptr);
    EXPECT_EQ(oid.oid_arg1, nullptr);
    EXPECT_EQ(oid.oid_refcnt, 0);
}

TEST(SwitchSysctl, BatchRegisterIdempotentAndUnregisterClearsNames)
{
    gSysctlRegistered = 0;
    gSysctlUnregistered = 0;
    struct sysctl_oid oids[2] = {};
    uint32_t values[2] = {17, 42};
    static const char *const names[2] = {"switch_test_a", "switch_test_b"};
    switch_sysctl_register_u32_batch(oids, names, values, "test");
    switch_sysctl_register_u32_batch(oids, names, values, "test");
    EXPECT_EQ(gSysctlRegistered, 2u);
    EXPECT_STREQ(oids[0].oid_name, "switch_test_a");
    EXPECT_STREQ(oids[1].oid_name, "switch_test_b");
    EXPECT_EQ(oids[1].oid_arg2, 1);
    struct sysctl_req req = {};
    EXPECT_EQ(oids[1].oid_handler(&oids[1], oids[1].oid_arg1, oids[1].oid_arg2, &req), 0);
    EXPECT_EQ(req.outValue, 42u);
    EXPECT_EQ(req.outSize, sizeof(int));

    switch_sysctl_unregister_batch(oids);
    switch_sysctl_unregister_batch(oids);
    EXPECT_EQ(gSysctlUnregistered, 2u);
    EXPECT_EQ(oids[0].oid_name, nullptr);
    EXPECT_EQ(oids[1].oid_name, nullptr);
}
}  // namespace
