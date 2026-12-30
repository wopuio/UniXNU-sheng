// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of sheng's abnormal power-supply policy (ShengSleepPower.h).
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "../ShengSleepPower.h"

int main()
{
    // A low-battery emergency ends when external power arrives, or when the sleep completes;
    // it is not cleared by a merely unchanged power state.
    assert(sheng_sleep_end_low_battery(true, false) == true);
    assert(sheng_sleep_end_low_battery(true, true) == false);
    assert(sheng_sleep_end_low_battery(false, true) == false);
    assert(sheng_sleep_end_low_battery(false, false) == false);

    // While low battery is active, a charger arriving with the panel off and wake-on-ac disabled
    // still requests user activity so the system can re-evaluate the adapter and charge.
    assert(sheng_sleep_power_user_active(0, 0, 1, true) == 0);
    assert(sheng_sleep_power_user_active(1, 0, 1, true) == 1);
    assert(sheng_sleep_power_user_active(2, 0, 1, true) == 0);

    // Otherwise wake-on-ac / panel-off rules are unchanged.
    assert(sheng_sleep_power_user_active(1, 0, 1, false) == 0);
    assert(sheng_sleep_power_user_active(2, 0, 1, false) == 0);
    assert(sheng_sleep_power_user_active(1, 1, 1, false) == 1);
    assert(sheng_sleep_power_user_active(2, 1, 1, false) == 1);
    assert(sheng_sleep_power_user_active(1, 0, 0, false) == 1);

    printf("sheng_sleep_power_host: ALL PASS\n");
    return 0;
}
