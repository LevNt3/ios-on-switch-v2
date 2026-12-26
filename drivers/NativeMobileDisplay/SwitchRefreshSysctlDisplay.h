// SPDX-License-Identifier: BSD-2-Clause-Patent
// display.refresh_dictionary's view of IOMFBDisplayRefresh (debug kernels): the app's sandbox denies it the property
// (iokit-get-properties on AppleCLCD), so the display serves the six values the family published, read back once after
// the publish, as kern.switch_display_refresh_<field> (-1: the family published no such key). Included in the class
// body.

#if SWITCH_FRAME_TIMELINE
static constexpr unsigned kRefreshKeys = 6;
static inline int64_t refreshValues[kRefreshKeys] = {-1, -1, -1, -1, -1, -1};
static inline struct sysctl_oid refreshOids[kRefreshKeys] = {};

void refreshValuesRegister()
{
    static const char *const keys[kRefreshKeys] = {"displayMinRefreshInterval", "displayMinRefreshIntervalMachTime",
                                                   "displayMaxRefreshInterval", "displayMaxRefreshIntervalMachTime",
                                                   "displayRefreshStep",        "displayRefreshStepMachTime"};
    static const char *const names[kRefreshKeys] = {"switch_display_refresh_min",  "switch_display_refresh_min_mach",
                                                    "switch_display_refresh_max",  "switch_display_refresh_max_mach",
                                                    "switch_display_refresh_step", "switch_display_refresh_step_mach"};
    const OSDictionary *refresh = OSDynamicCast(OSDictionary, getProperty("IOMFBDisplayRefresh"));
    for (unsigned i = 0; i < kRefreshKeys; ++i) {
        const OSNumber *number = refresh ? OSDynamicCast(OSNumber, refresh->getObject(keys[i])) : nullptr;
        __atomic_store_n(&refreshValues[i], number ? static_cast<int64_t>(number->unsigned64BitValue()) : -1,
                         __ATOMIC_RELAXED);
    }
    switch_sysctl_register_batch(refreshOids, names, static_cast<int>(CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED),
                                 switch_sysctl_i64, "Q", "IOMFBDisplayRefresh as the family published it",
                                 refreshValues, sizeof(refreshValues[0]));
}

static void refreshValuesUnregister()
{
    switch_sysctl_unregister_batch(refreshOids);
}
#else
void refreshValuesRegister()
{}

static void refreshValuesUnregister()
{}
#endif
