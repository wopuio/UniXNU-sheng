// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of sheng's idle display refresh policy (ShengSleepIdle.h).
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "../ShengSleepIdle.h"

int main()
{
    ShengIdleState s;
    sheng_idle_init(&s, SHENG_IDLE_FULL_HZ, 1000u);
    assert(s.hz == 120u && !s.dropped);

    // Frames still presenting: never drop.
    assert(sheng_idle_decide(&s, 10u, 3000u, 1000u, true, false, false, 4000u, 30u, 120u) == 0u);
    assert(!s.dropped);
    // Static for 4 s with no input: drop to 30 Hz.
    assert(sheng_idle_decide(&s, 10u, 5000u, 1000u, true, false, false, 4000u, 30u, 120u) == 30u);
    assert(s.dropped && s.hz == 30u);
    // Stays at 30 Hz while static.
    assert(sheng_idle_decide(&s, 10u, 7000u, 1000u, true, false, false, 4000u, 30u, 120u) == 0u);
    // A new frame or input restores 120 Hz.
    assert(sheng_idle_decide(&s, 11u, 7100u, 1000u, true, false, false, 4000u, 30u, 120u) == 120u);
    assert(sheng_idle_decide(&s, 12u, 7200u, 1000u, true, false, false, 4000u, 30u, 120u) == 0u);
    // Input at 9000 ms then 4 s of no frames/input: drop; a fresh input restores 120 Hz.
    assert(sheng_idle_decide(&s, 12u, 12000u, 9000u, true, false, false, 4000u, 30u, 120u) == 0u);
    assert(sheng_idle_decide(&s, 12u, 13000u, 9000u, true, false, false, 4000u, 30u, 120u) == 30u);
    assert(sheng_idle_decide(&s, 12u, 13100u, 13000u, true, false, false, 4000u, 30u, 120u) == 120u);

    // Disabled, external display, or sleeping: stay at full rate.
    assert(sheng_idle_decide(&s, 20u, 20000u, 12000u, false, false, false, 4000u, 30u, 120u) == 0u);
    assert(sheng_idle_decide(&s, 20u, 25000u, 12000u, true, true, false, 4000u, 30u, 120u) == 0u);
    assert(sheng_idle_decide(&s, 20u, 30000u, 12000u, true, false, true, 4000u, 30u, 120u) == 0u);
    assert(s.hz == 120u && !s.dropped);

    printf("sheng_sleep_idle_host: ALL PASS\n");
    return 0;
}
