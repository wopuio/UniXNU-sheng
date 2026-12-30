// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's abnormal power-supply policy (P1-6), adapted from onepluspad-2pro-macos's
// pmrd-external-power-ends-the-low-battery-condition.patch.
//
// A power emergency sets lowBatteryCondition, asks for sleep, and only the end of that sleep
// cleared it. If the sleep never completed (weak charger, dark wake, refused sleep), every
// request to turn the display on was refused with a charger connected until a forced restart.
// External power ends the condition too, and a charger arriving during a low-battery sleep
// always requests user activity so the charging policy can re-evaluate the new adapter.
//
// Pure C11 logic, zero kernel dependency: host-tested by package/tests/sheng_sleep_power_host.cpp.
#pragma once
#include <stdbool.h>

static inline bool sheng_sleep_end_low_battery(bool low_battery, bool external_power)
{
    return low_battery && external_power ? false : low_battery;
}

// power_change: 0 same, 1 connected, 2 disconnected (ShengBattmgr.h BmPower*).
static inline int sheng_sleep_power_user_active(int power_change, int wake_on_ac, int panel_off, bool low_battery)
{
    if (power_change == 0) return 0;
    // A charger arriving ends the low-battery condition and needs the system up to negotiate the
    // adapter, independently of wake-on-ac and the panel state.
    if (power_change == 1 && low_battery) return 1;
    if (!wake_on_ac && panel_off) return 0;
    return 1;
}
