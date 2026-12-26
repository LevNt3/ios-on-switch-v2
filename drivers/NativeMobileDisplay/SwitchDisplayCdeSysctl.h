// SPDX-License-Identifier: BSD-2-Clause-Patent
// Debug-only Window A CDE flip counter and DC_WINBUF_CDE_PM_COUNTER sysctl for SwitchHWTest.
// Included in NativeLegacyDisplay class body; compiles out of release kernels.

#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
static inline uint32_t cdeWindowAFlips = 0;
static inline struct sysctl_oid cdeFlipsOid = {}, cdePmOid = {};
static inline bool cdeSysctlsRegistered = false;

static int cdePmSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    uint32_t value = 0;
    if (__atomic_load_n(&gPanicRestore.hwClocked, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&gPanicRestore.hwSuspended, __ATOMIC_ACQUIRE) && gPanicRestore.dc)
        value = static_cast<uint32_t>(gPanicRestore.dc[kWinbufABase + switch_display_cde::kRegPmCounter]);
    return sysctl_io_number(req, value, sizeof(value), &value, nullptr);
}

template <typename Words> static void noteWindowACdeFlip(Words buf, const native_planes::CdeState &cde)
{
    if (!cde.enabled())
        return;
    buf[switch_display_cde::kRegPmControl] = switch_display_cde::kPmCtbLookupHit;
    __atomic_fetch_add(&cdeWindowAFlips, 1u, __ATOMIC_RELAXED);
}

static void cdeSysctlsRegister()
{
    if (cdeSysctlsRegistered)
        return;
    switch_sysctl_oid(&cdeFlipsOid, &sysctl__kern_children, "switch_display_cde_flips",
                      static_cast<int>(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED), switch_sysctl_u32, "I",
                      "window A CDE flips since boot");
    cdeFlipsOid.oid_arg1 = &cdeWindowAFlips;
    sysctl_register_oid(&cdeFlipsOid);
    switch_sysctl_oid(&cdePmOid, &sysctl__kern_children, "switch_display_cde_pm",
                      static_cast<int>(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED), cdePmSysctl, "I",
                      "window A DC_WINBUF_CDE_PM_COUNTER");
    sysctl_register_oid(&cdePmOid);
    cdeSysctlsRegistered = true;
}

static void cdeSysctlsUnregister()
{
    if (!cdeSysctlsRegistered)
        return;
    sysctl_unregister_oid(&cdeFlipsOid);
    sysctl_unregister_oid(&cdePmOid);
    cdeFlipsOid = {};
    cdePmOid = {};
    cdeSysctlsRegistered = false;
}
#else
template <typename Words> static void noteWindowACdeFlip(Words, const native_planes::CdeState &)
{}

static void cdeSysctlsRegister()
{}

static void cdeSysctlsUnregister()
{}
#endif
