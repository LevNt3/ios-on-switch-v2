// SPDX-License-Identifier: BSD-2-Clause-Patent
// USB2 pad 0's remote wake across SC7 (XusbSleepwalk.h): the PMC's sleepwalk on the pad of a suspended device.
#include "XusbHost.h"
#include "XusbPorts.h"
#include "XusbSleepwalk.h"
#include "../../kits/SwitchCAR/SwitchPMC.h"
#include "../../kits/SwitchCAR/SwitchPadctl.h"
#include <IOKit/IOLib.h>

namespace xhost {

// tegra210_pmc_utmi_enable_phy_sleepwalk's order, after AppleUSBXHCI has suspended the port for system sleep: the
// sleepwalk off and its detectors down while it is set up, the speed and pad trims the PMC needs, the phases, the
// detectors up, then the pad's electrical control to the PMC, the trigger on any line change and the wake on.
bool Controller::armRemoteWake(unsigned port)
{
    if (!port)
        return false;
    uint32_t bias = 0;
    uint32_t otg = 0;
    {
        const SwitchPadctlLocked locked;
        const uint32_t id =
            switch_mmio_read32(padctl, XUSB_USB2_VBUS_ID) & (XUSB_VBUS_ID_ID_SRC_OVR | XUSB_VBUS_ID_ID_MASK);
        if (id != (XUSB_VBUS_ID_ID_SRC_OVR | XUSB_VBUS_ID_ID_GROUNDED))
            return false;  // the pad is not in the host role (setHostRole grounds the ID override): not ours to hand over
        bias = switch_mmio_read32(padctl, XUSB_PADCTL_USB2_BIAS_PAD_CTL1);
        otg = switch_mmio_read32(padctl, XUSB_PADCTL_USB2_OTG_PAD0_CTL1);
    }
    uint32_t portsc = 0;
    if (!readPortsc(port, &portsc) || !(portsc & XHCI_PORTSC_CCS))
        return false;
    const enum xusb_utmi_speed speed = xusb_utmi_speed(portsc);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG, XUSB_SLEEP_MASTER_ENABLE, 0);
    switch_pmc_rmw(XUSB_PMC_UTMIP_MASTER_CONFIG, 0, XUSB_MASTER_CONFIG_PWR);
    switch_pmc_rmw(XUSB_PMC_USB_DEBOUNCE_DEL, XUSB_DEBOUNCE_LINE_MASK, XUSB_DEBOUNCE_LINE_TWO);
    switch_pmc_rmw(XUSB_PMC_UTMIP_FAKE, XUSB_FAKE_MASK, 0);
    switch_pmc_rmw(XUSB_PMC_UTMIP_LINE_WAKEUP, XUSB_LINE_WAKEUP_EN, 0);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG, XUSB_SLEEP_WAKE_VAL_MASK, XUSB_SLEEP_WAKE_VAL_NONE);
    switch_pmc_rmw(XUSB_PMC_USB_AO, 0, XUSB_USB_AO_LINE_PD);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SAVED_STATE, XUSB_SAVED_SPEED_MASK, speed);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEPWALK_CFG, 0, XUSB_WALK_EN);
    switch_pmc_rmw(XUSB_PMC_UTMIP_TRIGGERS, 0, XUSB_TRIGGER_ARM);
    switch_pmc_write(XUSB_PMC_UTMIP_TERM_PAD_CFG,
                     xusb_sleepwalk_term(switch_pmc_read(XUSB_PMC_UTMIP_TERM_PAD_CFG), bias));
    switch_pmc_write(XUSB_PMC_UTMIP_PAD_CFG0, xusb_sleepwalk_rpd(switch_pmc_read(XUSB_PMC_UTMIP_PAD_CFG0), otg));
    switch_pmc_write(XUSB_PMC_UTMIP_SLEEPWALK_P0, xusb_sleepwalk_phases(speed));
    switch_pmc_rmw(XUSB_PMC_USB_AO, XUSB_USB_AO_LINE_PD, 0);
    IODelay(1);  // Tegra X1 TRM 22.8.9.2: "Wait 1 µs" after the line-state detectors power up
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG, 0, XUSB_SLEEP_USE_PMC);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG1, 0, XUSB_SLEEP_CFG1_USE_PMC);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG, XUSB_SLEEP_WAKE_VAL_MASK, XUSB_SLEEP_WAKE_VAL_ANY);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG, 0, XUSB_SLEEP_MASTER_ENABLE);
    switch_pmc_rmw(XUSB_PMC_UTMIP_LINE_WAKEUP, 0, XUSB_LINE_WAKEUP_EN);
    return true;
}

// tegra210_pmc_utmi_disable_phy_sleepwalk: the wake off, the pad back to the XUSB, the detectors down, the alarm
// cleared. The PMC keeps its registers through SC7; this runs before the host block is powered again.
void Controller::disarmRemoteWake()
{
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG, XUSB_SLEEP_MASTER_ENABLE, 0);
    switch_pmc_rmw(XUSB_PMC_UTMIP_LINE_WAKEUP, XUSB_LINE_WAKEUP_EN, 0);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG, XUSB_SLEEP_USE_PMC, 0);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG1, XUSB_SLEEP_CFG1_USE_PMC, 0);
    switch_pmc_rmw(XUSB_PMC_UTMIP_SLEEP_CFG, XUSB_SLEEP_WAKE_VAL_MASK, XUSB_SLEEP_WAKE_VAL_NONE);
    switch_pmc_rmw(XUSB_PMC_USB_AO, 0, XUSB_USB_AO_LINE_PD);
    switch_pmc_rmw(XUSB_PMC_UTMIP_TRIGGERS, 0, XUSB_TRIGGER_CLEAR_ALARM);
}

}  // namespace xhost
