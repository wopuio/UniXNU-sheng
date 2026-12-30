// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of osfmk/arm64/sheng_sleep_time.c extracted from
// patches/xnu-12377/sheng-sleep-time-compensation.patch. Minimal XNU stubs below model the
// architected counter running through suspend while mach_absolute_time() must not count it.
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <arm/cpu_data_internal.h>
#include <arm/machine_routines.h>
#include <arm/rtclock.h>

uint64_t rtclock_base_abstime;

static uint64_t gRaw;
static cpu_data_t gCpu[MAX_CPUS];

uint64_t ml_get_hwclock(void) { return gRaw; }
cpu_data_t *cpu_datap(int c) { return &gCpu[c]; }
uint64_t mach_absolute_time(void) { return gRaw + rtclock_base_abstime; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs) { *abs = ns * 24u; }  // 24 MHz
void clock_get_calendar_microtime(clock_sec_t *s, clock_usec_t *us) {
    const uint64_t t = (mach_absolute_time() - 1000000ull) / 24u;
    *s = (clock_sec_t)(1700000000ull + t / 1000000ull);
    *us = (clock_usec_t)(t % 1000000ull);
}
void commpage_update_timebase(void) {}
void timer_resync_deadlines(void) {}

extern void sheng_sleep_note_slept(uint64_t ns);
extern bool sheng_sleep_take_wake_utc(unsigned long *secs, unsigned int *usecs);

int main(void)
{
    rtclock_base_abstime = 1000000ull;
    for (int i = 0; i < MAX_CPUS; i++) gCpu[i].cpu_base_timebase = rtclock_base_abstime;
    const uint64_t before = mach_absolute_time();
    const uint64_t slept_ns = 3600ull * 1000000000ull;
    gRaw += slept_ns * 24u;  // architected counter ran through the 1 h suspend
    assert(mach_absolute_time() - before == slept_ns * 24u);

    sheng_sleep_note_slept(slept_ns);
    assert(mach_absolute_time() == before);  // mach_absolute_time resumes where it stopped
    for (int i = 0; i < MAX_CPUS; i++) assert(gCpu[i].cpu_base_timebase == rtclock_base_abstime);
    sheng_sleep_note_slept(0);

    unsigned long s = 0;
    unsigned int us = 0;
    assert(sheng_sleep_take_wake_utc(&s, &us));
    assert(s == 1700003600ul && us == 0u);  // calendar advanced by the same 1 h
    assert(!sheng_sleep_take_wake_utc(&s, &us));  // consumed once per wake
    printf("sheng_sleep_time_host: ALL PASS\n");
    return 0;
}
