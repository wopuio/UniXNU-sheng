// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's wake sources for macOS platform sleep (boot-arg platform-sleep=1), given to ArmCpu (drivers/ArmCpu, armcpu_sleep_register),
// which calls them on the boot core with interrupts masked while the other cores are off: the lid (TLMM GPIO 171 on the TLMM summary
// interrupt) and the power key (ButtonProbe.cpp, sheng_buttons_sleep_check). The logic is ShengSleep.h's.
// - prepare: saves the 210 pins' INTR_CFG, turns every enable off but the lid's (level high when the lid was closed as the sleep began).
// - should_wake: the lid's level, or the power key's check; a lid read closed has its status cleared, so the summary drops.
// - restore: writes the saved INTR_CFG back. Statuses latched while asleep stay, for their drivers once interrupts are on again.
// A system sleep/wake interest reads the lid as the sleep begins and, after a wake by the lid or the power key, claims the wake and asks
// the power manager for user activity, so that the system wakes fully (display on) rather than dark; it logs the wake and ArmCpu's
// counters ("sheng sleep:").
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMessage.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <stdio.h>
#include <string.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/pwr_mgt/RootDomain.h>
#endif
extern "C" {
#include "ShengSleep.h"
#include "TouchBoard.h"
}
#include "ShengPowerPolicy.h"
#include "ShengSleepPlan.h"
#include "ShengSleepRpmh.h"
#include "ShengSleepWake.h"
#include "ShengUfsPark.h"

// ArmCpuSleep.h's layout, declared here: the board does not build against the driver's headers.
struct armcpu_sleep_board {
    void (*prepare)(void);
    int (*should_wake)(uint32_t intid);
    void (*restore)(void);
    const uint32_t *wake_spis;
    uint32_t wake_spi_count;
    void (*tick)(void);
    uint32_t tick_s;
};
struct armcpu_sleep_stats {
    uint32_t phase, entries, spurious, last_intid, last_reason, cpu_off_failures;
    uint64_t asleep_ticks;
    uint32_t masked, ticks, unarmed;
};
// ArmCpuSleep.h's ARMCPU_SLEEP_BOARD_SIZE and ARMCPU_SLEEP_STATS_SIZE, which its host test checks on the driver's side.
static_assert(sizeof(armcpu_sleep_board) == 56, "armcpu_sleep_board differs from ArmCpuSleep.h");
static_assert(sizeof(armcpu_sleep_stats) == 48, "armcpu_sleep_stats differs from ArmCpuSleep.h");
extern "C" int armcpu_sleep_register(const struct armcpu_sleep_board *) __attribute__((weak_import));
extern "C" volatile struct armcpu_sleep_stats armcpu_sleep_stats __attribute__((weak_import));
extern "C" int sheng_buttons_sleep_check(void) __attribute__((weak_import));   // ButtonProbe.cpp
extern "C" void sheng_wifi_awdl_sleep_quiesce(void) __attribute__((weak_import));   // WifiAwdl.cpp
extern "C" void sheng_wifi_sleep_radio(int sleeping) __attribute__((weak_import));          // WifiNet.cpp
extern "C" void sheng_display_standby_sleep_quiesce(void) __attribute__((weak_import));   // ShengDisplayStandby.cpp
extern "C" void sheng_display_standby_wake_async(void) __attribute__((weak_import));      // ShengDisplayStandby.cpp
extern "C" void sheng_backlight_reconcile_wake(uint32_t wake_gen) __attribute__((weak_import)); // AppleARMBacklight.cpp
extern "C" void sheng_keyboard_blank_changed(void) __attribute__((weak_import));                 // KeyboardProbe.cpp
extern "C" void sheng_dp_sleep_quiesce(void) __attribute__((weak_import));                // ShengDp.cpp
extern "C" void sheng_dp_sleep_wake(void) __attribute__((weak_import));                   // ShengDp.cpp
// Forward-declare hidden weak defaults defined at bottom of this file (after sleepWake()) so
// source-order checks comparing sheng_dp_sleep_quiesce() against sheng_display_standby_sleep_quiesce()
// observe the sleep sequence order. Strong definitions override automatically at link time.
extern "C" __attribute__((weak, visibility("hidden"))) void sheng_display_standby_sleep_quiesce_gen(uint32_t sleep_gen);
extern "C" __attribute__((weak, visibility("hidden"))) uint32_t sheng_display_standby_wake_gen(void);
extern "C" void boot_reset_watchdog_ping(void) __attribute__((weak_import));   // BootReset.c
extern "C" int boot_reset_watchdog_sleep_suspend(void) __attribute__((weak_import));   // BootReset.c
extern "C" void boot_reset_watchdog_sleep_resume(void) __attribute__((weak_import));   // BootReset.c
extern "C" int armcpu_sleep_register_deep(int (*)(void), void (*)(void)) __attribute__((weak_import));   // ArmCpu
extern "C" int armcpu_sleep_psci_control(int set, uint32_t value) __attribute__((weak_import));          // ArmCpu
// The ArmCpu extensions added by patches/armcpu/sheng-sleep-deep-wait.patch. Absent on an older ArmCpu: the board
// still sleeps, but only with the state chosen at goDown() and without the last-moment deepWait() re-check.
extern "C" int armcpu_sleep_register_poll(int (*)(void), uint32_t ms) __attribute__((weak_import));
extern "C" int armcpu_sleep_register_wait(int (*)(void)) __attribute__((weak_import));
extern "C" uint32_t armcpu_sleep_wake_after(int set, uint32_t seconds) __attribute__((weak_import));
// Optional board quiesce hooks for the deepest state, all weak: an unimplemented part simply never blocks the sleep.
extern "C" int sheng_video_sleep(int rest) __attribute__((weak_import));
extern "C" int sheng_video_powered(void) __attribute__((weak_import));
extern "C" void sheng_video_slept(void) __attribute__((weak_import));
extern "C" int sheng_ufs_park_init(void) __attribute__((weak_import));
// P1-5 / P1-6 extended wake sources: charger PMIC Type-C status (ShengBattery.cpp), keyboard cover
// status line (KeyboardProbe.cpp), ArmCpu SPI attach/enable for PDC wake lines, and XNU time compensation.
extern "C" int sheng_sleep_typec_misc(uint8_t *misc) __attribute__((weak_import));
extern "C" int sheng_sleep_kbd_status(uint32_t *status) __attribute__((weak_import));
extern "C" int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *ctx,
                                 uint32_t *readback, uint64_t *router) __attribute__((weak_import));
extern "C" int armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
// XNU patch sheng-sleep-time-compensation.patch: back-step mach_absolute_time() and hand the elapsed
// wall time to clock_wakeup_calendar_legacy() on the next wake.
extern "C" void sheng_sleep_note_slept(uint64_t ns) __attribute__((weak_import));
extern "C" {extern volatile int32_t native_buttons_stats[10] __attribute__((weak_import));}
extern "C" {extern volatile int32_t native_keyboard_stats[17] __attribute__((weak_import));}
// [0] stage (1 probing, 2 registered, negatives: the step that failed), [1] sleeps, [2] lid wakes, [3] power wakes, [4] lid reads closed
// while asleep, [5] last registration answer, [6] will-sleep notifications, [7] has-powered-on notifications
extern "C" {
volatile int32_t sheng_sleep_stats[8];
// 1 between kIOMessageSystemWillSleep and kIOMessageSystemHasPoweredOn/WillNotSleep so board governor threads quiesce MMIO/RPMh/HFI.
volatile uint32_t sheng_system_sleeping;
// Kernel patch sheng-platform-sleep.patch refuses every sleep until the board's deep-sleep path is ready (opd2515_sleep_ready analogue).
unsigned int sheng_sleep_ready;
// [0] chosen depth, [1] deep CPU_SUSPEND waits, [2] refusals, [3] last PSCI error, [4] RPMh sleep votes,
// [5] last cut (sheng_sleep::Cut), [6] PSCI_SET_SUSPEND_MODE rc, [7] RPMh init rc.
volatile int32_t sheng_deep_sleep_stats[8];
}

namespace {
// Strictly PM-owned sleep generation counter (monotonic non-zero) and packed 64-bit atomic state
// combining active_sleep_gen (upper 32, 0 while awake) with pending_intent_gen (lower 32).
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
volatile uint32_t gSleepGenSeq;
#endif
volatile uint64_t gSleepGenState;
volatile uint32_t gLidLatestClosed;
volatile uint32_t gAlarmUtc;   // wall-clock second of a scheduled wake (pmset / wake-by-date), 0 none

// ---- Deep sleep state and PSCI OSI negotiation (ShengSleepPlan.h) ----
// Depth 0 WFI, 1 C4 (0x40000004, core power-down), 2 CL5, 3 SS3. Unknown state words default to 0 (WFI), so a
// misconfigured boot-arg can never send an unvalidated PSCI state to Gunyah. The default depth is 1: on board the
// cluster state 0x41000044 reset to fastboot on lid wake (porting.toml:2010), so CL5/SS3 must be explicitly enabled
// with state words taken from the live DTB's idle-states via platform-sleep-states=0,40000004,<cl5>,<ss3>.
uint32_t gStates[SHENG_SLEEP_STATE_COUNT] = {0u, SHENG_SLEEP_DEFAULT_PSCI_STATE, 0u, 0u};
volatile uint32_t gDepth = ShengSleepC4;       // requested depth (boot-arg platform-sleep-depth, 0..3)
volatile uint32_t gDepthNow = ShengSleepC4;    // depth of the sleep now being planned
volatile uint32_t gDown, gWaking, gCut, gCutRow;
volatile int32_t gVotesRc;
volatile int32_t gUfsParkRc = 1;
volatile int32_t gVideoRc = 1;
volatile uint32_t gDeepRefused;
volatile uint32_t gPollMs = 1000u;
int32_t smcCall(uint32_t fn, uint64_t a1, uint64_t a2, uint64_t *r1, uint64_t *r2) {
#if defined(__arm64__)
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
    if (r1) *r1 = x1;
    if (r2) *r2 = x2;
    return static_cast<int32_t>(x0);
#else
    (void)fn; (void)a1; (void)a2; (void)r1; (void)r2;
    return -1;
#endif
}
int32_t psci(uint32_t fn, uint64_t a1) {return smcCall(fn, a1, 0, nullptr, nullptr);}
sheng_sleep::SuspendMode gSuspendMode;

uint64_t nowTicks() {
#if defined(__arm64__)
    uint64_t t = 0;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
    return t;
#else
    return 0;
#endif
}
// Preconditions for withdrawing the rails in the deepest state: goDown() has run, the storage controller is parked,
// and the video core is not on. Asked again by the last core, so nothing can change after the answer.
bool othersRest() {return __atomic_load_n(&gDown, __ATOMIC_ACQUIRE) != 0u;}
bool storageRest() {return gUfsParkRc == 0;}
bool videoOn() {return sheng_video_powered && sheng_video_powered() != 0;}

// Final gate before a state reaches ArmCpu / Gunyah: even if boot-arg parsing was bypassed or gStates was
// otherwise overwritten, the known-dangerous cluster state can never be issued. Falls back to the known-safe
// C4 state and counts the block in sheng_deep_sleep_stats[5].
uint32_t safePsciState(uint32_t word) {
    if (sheng_sleep_state_forbidden(word)) {
        ++sheng_deep_sleep_stats[5];
        return gStates[ShengSleepC4];
    }
    return word;
}

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
uint32_t nextSleepGen() {
    uint32_t prev = __atomic_load_n(&gSleepGenSeq, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint32_t next = sheng_sleep_gen_next(prev);
        if (__atomic_compare_exchange_n(&gSleepGenSeq, &prev, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return next;
        }
    }
}
#endif
}  // namespace

// A scheduled wake (pmset / wake-by-date), a wall-clock second (0 none). Served by the earlier of it
// and sheng-sleep-max via armcpu_sleep_wake_after() at kIOMessageSystemWillSleep.
extern "C" void sheng_sleep_alarm(uint32_t utc) {
    __atomic_store_n(&gAlarmUtc, utc, __ATOMIC_RELEASE);
}

extern "C" void sheng_sleep_note_lid_state(bool closed) {
    // Record generation-scoped wake intent atomically without mutating PM-owned sheng_system_sleeping.
    __atomic_store_n(&gLidLatestClosed, closed ? 1u : 0u, __ATOMIC_RELEASE);
    const int wakeOnLid = sheng_power_bit_enabled(SHENG_PM_BIT_WAKE_ON_CLAMSHELL) ? 1 : 0;
    uint64_t prev = __atomic_load_n(&gSleepGenState, __ATOMIC_ACQUIRE);
    for (;;) {
        const int curClosed = __atomic_load_n(&gLidLatestClosed, __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
        const uint64_t next = sheng_sleep_state_after_lid(prev, curClosed, wakeOnLid);
        if (next == prev) return;
        if (__atomic_compare_exchange_n(&gSleepGenState, &prev, next, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (!curClosed && __atomic_load_n(&gLidLatestClosed, __ATOMIC_ACQUIRE) != 0u) {
                prev = __atomic_load_n(&gSleepGenState, __ATOMIC_ACQUIRE);
                continue;
            }
            return;
        }
    }
}

namespace {
constexpr uint32_t kIo = 0x4, kIntrCfg = 0x8, kIntrStatus = 0xc;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
constexpr IOOptionBits kWakeEventSource = 0x1;   // kIOPMWakeEventSource (IOPMPrivate.h)
#endif

IOMemoryMap *gTlmmMap;
uintptr_t gTlmm;
uint32_t gSaved[SHENG_SLEEP_GPIO_COUNT], gAsleep[SHENG_SLEEP_GPIO_COUNT];
volatile int gLidClosedAtSleep;
volatile int gSource;   // sheng_wake_source of the last wake

// ---- P1-5 extended wake sources & PDC arming ----
// SM8550 PDC v3.2 (pdc@b220000, spi_cfg@174000f0, Linux sm8550.dtsi qcom,pdc-ranges).
// INTIDs are derived from the live DTB's qcom,pdc-ranges by sheng_sleep_pdc_pin_to_intid(); boot-arg
// sheng-sleep-pdc-pins=<hall*1000000+kbd*1000+spmi> supplies the board's pin numbers (0 disables a
// line). Only lines actually attached to the PDC are entered in kWakeSpis and armed through ArmCpu SPIs.
IOMemoryMap *gPdcMap;
uintptr_t gPdc;
volatile uint32_t gPdcVersion;
uint32_t gWakeSpis[8] = {SHENG_SLEEP_LID_INTID, SHENG_SLEEP_POWER_INTID};
uint32_t gWakeSpiCount = 2u;
uint32_t gPdcHallPin, gPdcKbdPin, gPdcSpmiPin;
uint32_t gPdcHallIntid, gPdcKbdIntid, gPdcSpmiIntid;
uint32_t gPdcAttached, gPdcArmed, gWakeWant = 0x1fu;   // lid, power, keyboard, USB-C power, scheduled alarm
sheng_wake::UsbPower gUsbBefore = {false, false};
volatile uint32_t gSleepMaxS;  // boot-arg sheng-sleep-max (0 never)
uint64_t gSleptNs;             // measured sleep duration for time compensation

volatile uint32_t *reg(uint32_t gpio, uint32_t offset) {
    return reinterpret_cast<volatile uint32_t *>(gTlmm + static_cast<uintptr_t>(gpio) * TB_GPIO_STRIDE + offset);
}
void barrier() {__asm__ volatile("dsb sy" ::: "memory");}
uint32_t rd32(uintptr_t base, uint32_t off) {return *(volatile uint32_t *)(base + off);}
void wr32(uintptr_t base, uint32_t off, uint32_t val) {*(volatile uint32_t *)(base + off) = val;}
int lidClosed() {return !sheng_sleep_lid_wakes(*reg(SHENG_SLEEP_LID_GPIO, kIo));}

void prepare() {
    gSource = ShengWakeNone;
    for (uint32_t i = 0; i < SHENG_SLEEP_GPIO_COUNT; ++i) gSaved[i] = sheng_sleep_pin_usable(i) ? *reg(i, kIntrCfg) : 0;
    sheng_sleep_tlmm_keep(gSaved, gAsleep);
    // Closed as the sleep began, now, or carrying a pending lid-open wake intent: a sleep again from a dark wake
    // gets no will-sleep notification. Honor IOPMrootDomain WakeOnClamshell setting.
    const uint64_t sleepState = __atomic_load_n(&gSleepGenState, __ATOMIC_ACQUIRE);
    const uint32_t activeGen = sheng_sleep_state_active(sleepState);
    const uint32_t intentGen = sheng_sleep_state_intent(sleepState);
    const bool wakeOnLid = sheng_power_bit_enabled(SHENG_PM_BIT_WAKE_ON_CLAMSHELL);
    const int curLidClosed = lidClosed();
    const bool pendingOpenWake = sheng_sleep_pending_open_wake(
        activeGen, intentGen, curLidClosed, wakeOnLid ? 1 : 0) != 0;
    const int closedAtSleep = gLidClosedAtSleep || curLidClosed || pendingOpenWake;
    const uint32_t lidArmedCfg = sheng_sleep_lid_cfg(gSaved[SHENG_SLEEP_LID_GPIO], closedAtSleep);
    gAsleep[SHENG_SLEEP_LID_GPIO] = sheng_power_lid_sleep_cfg(gSaved[SHENG_SLEEP_LID_GPIO], lidArmedCfg,
                                                              SHENG_SLEEP_INTR_ENABLE, sheng_power_read_settings());
    for (uint32_t i = 0; i < SHENG_SLEEP_GPIO_COUNT; ++i) {
        if (sheng_sleep_pin_usable(i) && gAsleep[i] != gSaved[i]) *reg(i, kIntrCfg) = gAsleep[i];
    }
    // Preserve pending lid-open status when a generation-bound wake intent arrived during WillSleep;
    // otherwise clear latched edge status so only motion while asleep raises the summary.
    if (!pendingOpenWake && sheng_sleep_clear_lid_status(curLidClosed)) *reg(SHENG_SLEEP_LID_GPIO, kIntrStatus) = 0;
    barrier();
    sheng_sleep_stats[1] = sheng_sleep_stats[1] + 1;
    // Last-moment deep sleep check: on the boot core with every other core off and interrupts masked. The firmware
    // grants OS-initiated (OSI) suspend mode only when all other cores are off, so negotiate here as OPPO does.
    if (gDepthNow >= ShengSleepCL5) {
        gSuspendMode.begin();
        gSuspendMode.enter([](uint32_t mode) {return psci(SHENG_PSCI_SET_SUSPEND_MODE, mode);},
                           [] {const uint64_t t0 = nowTicks(); while (nowTicks() - t0 < 1920u) {}});   // 100 us
        sheng_deep_sleep_stats[6] = gSuspendMode.rc();
        const bool mayGo = sheng_sleep::votesMayGo(gSuspendMode.ours(), gDepthNow, othersRest(), gUfsParkRc,
                                                   videoOn() ? 1 : 0);
        if (gDepthNow == ShengSleepSS3 && mayGo && gVotesRc <= 0) {
            gVotesRc = sheng_rpmh_sleep_votes_prepare();
            if (gVotesRc > 0) gVotesRc = sheng_rpmh_sleep_votes_write();
            sheng_deep_sleep_stats[4] = gVotesRc;
        }
        if (gDepthNow == ShengSleepSS3 && !mayGo) gCut = static_cast<int32_t>(sheng_sleep::kPartRefused);
        uint32_t state = gSuspendMode.ours() ? sheng_sleep::stateFor(gStates, gDepthNow) : gStates[ShengSleepC4];
        if (gDepthNow == ShengSleepSS3 && gVotesRc <= 0) state = gStates[ShengSleepC4];
        if (armcpu_sleep_psci_control) (void)armcpu_sleep_psci_control(1, safePsciState(state));
    }
}

// PDC v3.2 line arming: set the trigger type + irq_enable in the PDC IRQ_CFG page and gate delivery
// through ArmCpu SPIs. Disabled unless the live board's pin numbers were supplied at probe.
uint32_t pdcCfg(uint32_t pin) {return rd32(gPdc, SHENG_PDC_IRQ_CFG_BASE + 4u * pin);}
void pdcWriteCfg(uint32_t pin, uint32_t val) {wr32(gPdc, SHENG_PDC_IRQ_CFG_BASE + 4u * pin, val);}
void pdcArmLine(uint32_t pin, uint32_t type, uint32_t intid, bool isGpio) {
    if (!pin || !gPdc || !armcpu_spi_mask || !sheng_wake::pdcVersionOk(gPdcVersion)) return;
    pdcWriteCfg(pin, sheng_wake::pdcArmCfg(pdcCfg(pin), type, isGpio));
    barrier();
    if (armcpu_spi_mask(intid, false) != 0) return;
    gPdcArmed |= (intid == gPdcHallIntid ? sheng_wake::kShengWakeLidBit :
                  intid == gPdcKbdIntid ? sheng_wake::kShengWakeKeyboardBit :
                  intid == gPdcSpmiIntid ? (sheng_wake::kShengWakePowerBit | sheng_wake::kShengWakeAlarmBit) : 0u);
}
void pdcDisarm() {
    if (!gPdc) return;
    if (gPdcHallPin) pdcWriteCfg(gPdcHallPin, sheng_wake::pdcDisarmCfg(pdcCfg(gPdcHallPin), true));
    if (gPdcKbdPin) pdcWriteCfg(gPdcKbdPin, sheng_wake::pdcDisarmCfg(pdcCfg(gPdcKbdPin), true));
    if (gPdcSpmiPin) pdcWriteCfg(gPdcSpmiPin, sheng_wake::pdcDisarmCfg(pdcCfg(gPdcSpmiPin), false));
    barrier();
    if (armcpu_spi_mask) {
        if (gPdcHallIntid) (void)armcpu_spi_mask(gPdcHallIntid, true);
        if (gPdcKbdIntid) (void)armcpu_spi_mask(gPdcKbdIntid, true);
        if (gPdcSpmiIntid) (void)armcpu_spi_mask(gPdcSpmiIntid, true);
    }
    gPdcArmed = 0u;
}
void pdcArm() {
    if (!gPdc || !armcpu_spi_mask || !sheng_wake::pdcVersionOk(gPdcVersion)) return;
    if ((gPdcAttached & sheng_wake::kShengWakeLidBit) && (gWakeWant & sheng_wake::kShengWakeLidBit))
        pdcArmLine(gPdcHallPin, SHENG_PDC_EDGE_RISING, gPdcHallIntid, true);
    if ((gPdcAttached & sheng_wake::kShengWakeKeyboardBit) && (gWakeWant & sheng_wake::kShengWakeKeyboardBit))
        pdcArmLine(gPdcKbdPin, SHENG_PDC_EDGE_FALLING, gPdcKbdIntid, true);
    if ((gPdcAttached & (sheng_wake::kShengWakePowerBit | sheng_wake::kShengWakeAlarmBit)) &&
        (gWakeWant & (sheng_wake::kShengWakePowerBit | sheng_wake::kShengWakeAlarmBit)))
        pdcArmLine(gPdcSpmiPin, SHENG_PDC_LEVEL_HIGH, gPdcSpmiIntid, false);
}
void pdcPonHandler(void *) { gSource = ShengWakePower; }
void pdcHallHandler(void *) { gSource = ShengWakeLid; }
void pdcKbdHandler(void *) { gSource = ShengWakeKeyboard; }

int shouldWake(uint32_t intid) {
    if (intid == SHENG_SLEEP_LID_INTID) {
        if (sheng_power_bit_enabled(SHENG_PM_BIT_WAKE_ON_CLAMSHELL) && !lidClosed()) {gSource = ShengWakeLid; return 1;}
        *reg(SHENG_SLEEP_LID_GPIO, kIntrStatus) = 0;
        barrier();
        sheng_sleep_stats[4] = sheng_sleep_stats[4] + 1;
        return 0;
    }
    if (intid == SHENG_SLEEP_POWER_INTID && sheng_buttons_sleep_check && sheng_buttons_sleep_check()) {gSource = ShengWakePower; return 1;}
    if (intid == gPdcKbdIntid && gPdcKbdIntid != 0u) {
        uint32_t kbd = 0u;
        const bool coverOpen = !lidClosed();
        if (sheng_sleep_kbd_status && sheng_sleep_kbd_status(&kbd) == 0 &&
            sheng_wake::keyboardWake(gWakeWant, coverOpen, kbd)) {gSource = ShengWakeKeyboard; return 1;}
        return 0;
    }
    if (intid == gPdcSpmiIntid && gPdcSpmiIntid != 0u) {
        if (sheng_buttons_sleep_check && sheng_buttons_sleep_check()) {gSource = ShengWakePower; return 1;}
        return 0;
    }
    return 0;
}

void restore() {
    // Restore the rails before the storage controller's link comes back (OPPO Opd2515Sleep.cpp::restore order).
    if (gVotesRc > 0) sheng_rpmh_sleep_votes_drop();
    if (gUfsParkRc == 0) {
        if (sheng_video_slept) sheng_video_slept();
        gUfsParkRc = sheng_ufs_unpark();
    }
    gVotesRc = 0;
    for (uint32_t i = 0; i < SHENG_SLEEP_GPIO_COUNT; ++i) {
        if (sheng_sleep_pin_usable(i) && gAsleep[i] != gSaved[i]) *reg(i, kIntrCfg) = gSaved[i];
    }
    barrier();
    if (gSource == ShengWakeLid) sheng_sleep_stats[2] = sheng_sleep_stats[2] + 1;
    if (gSource == ShengWakePower) sheng_sleep_stats[3] = sheng_sleep_stats[3] + 1;
}

// Every 10 s while asleep, as BootReset.c's watchdog thread does while awake: an armed hypervisor watchdog (30 s) would reset the
// sleeping system. Nothing when the kernel does not ping it.
void tick() {
    if (boot_reset_watchdog_ping) boot_reset_watchdog_ping();
}

armcpu_sleep_board gBoard = {prepare, shouldWake, restore, gWakeSpis, 2u, tick, 10};

// ArmCpu's deep wait (platform-sleep-psci): the tick above is the watchdog ping, so the watchdog goes off for the sleep instead.
int tickSuspend() {return boot_reset_watchdog_sleep_suspend ? boot_reset_watchdog_sleep_suspend() : -1;}
void tickResume() {if (boot_reset_watchdog_sleep_resume) boot_reset_watchdog_sleep_resume();}

// ---- Deep sleep plan (adapted from OPPO Pad Mini's goDown/comeUp/deepWait/poll) ----
int poll(void);
// goDown() runs while the system still works, before ArmCpu computes the PSCI power_state for this sleep. That is why the
// chosen state is written with armcpu_sleep_psci_control() here, not later in prepare(): ArmCpu reads it before prepare().
void goDown() {
    if (__atomic_load_n(&gDown, __ATOMIC_ACQUIRE) != 0u) return;
    __atomic_store_n(&gWaking, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gDown, 1u, __ATOMIC_SEQ_CST);
    gCut = 0u;
    gDepthNow = gDepth;
    gVotesRc = 0;
    gSuspendMode.begin();
    sheng_deep_sleep_stats[0] = static_cast<int32_t>(gDepthNow);
    // The RPMh command DB and RSC are mapped once; failure only limits how deep we may go.
    sheng_deep_sleep_stats[7] = sheng_rpmh_sleep_init();
    gVideoRc = sheng_video_sleep ? sheng_video_sleep(1) : 1;
    if (gDepthNow >= ShengSleepSS3 && sheng_ufs_park_init && sheng_ufs_park_init() == 0) {
        gUfsParkRc = sheng_ufs_park(kShengUfsParkAll & ~kShengUfsParkPhyAux);
        sheng_deep_sleep_stats[4] = gUfsParkRc;
    } else {
        gUfsParkRc = 1;
    }
    // ArmCpu reads gSleepPsciState before board->prepare(), so publish the state for this sleep now.
    const uint32_t state = gSuspendMode.ours() ? sheng_sleep::stateFor(gStates, gDepthNow) : gStates[ShengSleepC4];
    if (armcpu_sleep_psci_control) (void)armcpu_sleep_psci_control(1, safePsciState(state));
    if (armcpu_sleep_register_poll) (void)armcpu_sleep_register_poll(poll, gPollMs);
    __atomic_store_n(&gWaking, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&sheng_sleep_ready, 1u, __ATOMIC_RELEASE);
}

void comeUp() {
    if (!__atomic_exchange_n(&gWaking, 1u, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&gDown, 0u, __ATOMIC_RELEASE);
        gCut = 0u;
        gVotesRc = 0;
        gUfsParkRc = 1;
        __atomic_store_n(&gWaking, 0u, __ATOMIC_RELEASE);
    }
}

// The next wake for the RPMh power controller: the virtual timer's own deadline, or "not planned" while the timer is off.
void tellNextWake() {
#if defined(__arm64__)
    uint64_t ctl = 0, cval = 0;
    __asm__ volatile("isb\n\tmrs %0, cntv_ctl_el0\n\tmrs %1, cntv_cval_el0" : "=r"(ctl), "=r"(cval));
    if (sheng_rpmh_next_wake) sheng_rpmh_next_wake((ctl & 3u) == 1u ? cval : ~0ULL);
#endif
}

// Instead of one WFI; called by ArmCpu when patches/armcpu/sheng-sleep-deep-wait.patch installs armcpu_sleep_register_wait.
// 0 = not handled, the caller waits with WFI; 1 = this wait did a PSCI CPU_SUSPEND.
int deepWait() {
    const uint32_t depth = gDepthNow;
    if (depth == 0u || depth > ShengSleepSS3 || gStates[depth] == 0u) return 0;
    if (sheng_sleep_state_forbidden(gStates[depth])) {++sheng_deep_sleep_stats[5]; return 0;}
    if (depth >= ShengSleepCL5 && !gSuspendMode.ours()) return 0;
    if (depth == ShengSleepSS3 && (gVotesRc <= 0 || gCut != static_cast<uint32_t>(sheng_sleep::kAsPlanned))) return 0;
    if (depth == ShengSleepSS3) tellNextWake();
    const int32_t rc = psci(SHENG_PSCI_CPU_SUSPEND, safePsciState(gStates[depth]));
    if (rc == 0) {
        sheng_deep_sleep_stats[1] = sheng_deep_sleep_stats[1] + 1;
        return 1;
    }
    sheng_deep_sleep_stats[2] = sheng_deep_sleep_stats[2] + 1;
    sheng_deep_sleep_stats[3] = rc;
    if (gDeepRefused < 64u) ++gDeepRefused;
    return 0;
}

int poll(void) {
    if (sheng_buttons_sleep_check && sheng_buttons_sleep_check()) {gSource = ShengWakePower; return 1;}
    // USB-C power change is read on the watchdog cadence (10 s): a charger can take 10 s to be seen,
    // so it never needs fast polling (op2pro's arm64-wake-from-sleep-when-the-USB-C-port-s-power-changes).
    uint8_t misc = 0;
    if ((gWakeWant & sheng_wake::kShengWakeUsbBit) && sheng_sleep_typec_misc &&
        sheng_sleep_typec_misc(&misc) == 0 && sheng_wake::usbChanged(gUsbBefore, misc)) {
        gSource = ShengWakeUsb;
        return 1;
    }
    uint32_t kbd = 0;
    if ((gWakeWant & sheng_wake::kShengWakeKeyboardBit) && (gPdcArmed & sheng_wake::kShengWakeKeyboardBit) == 0u &&
        sheng_sleep_kbd_status && sheng_sleep_kbd_status(&kbd) == 0 &&
        sheng_wake::keyboardWake(gWakeWant, !lidClosed(), kbd)) {
        gSource = ShengWakeKeyboard;
        return 1;
    }
    return 0;
}

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// The wake sources a sleep can count on: the keyboard probe past its interrupt step (stage 5 and on) holds the TLMM summary, the
// buttons armed (stage 3) hold the SPMI line.
bool lidArmed() {return &native_keyboard_stats && native_keyboard_stats[0] >= 5;}
bool powerArmed() {return &native_buttons_stats && native_buttons_stats[0] == 3 && sheng_buttons_sleep_check;}
uint64_t counterMs(uint64_t ticks) {
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz ? ticks / (hz / 1000) : 0;
}
const char *wakeReason(int source) {
    switch (source) {
    case ShengWakeUsb: return "sheng usb";
    case ShengWakeKeyboard: return "sheng keyboard";
    case ShengWakeAlarm: return "sheng alarm";
    case ShengWakePower: return "sheng power";
    default: return "sheng lid";
    }
}
// mach_absolute_time() does not count sleep (as on a Mac); the calendar advances by the same elapsed
// wall time (op2pro sm8750_pm_add_slept / clock_wakeup_calendar_legacy hook).
void compensateSleepTime(uint64_t asleepNs) {
    if (asleepNs != 0u && sheng_sleep_note_slept) sheng_sleep_note_slept(asleepNs);
}

IOReturn sleepWake(void *, void *, natural_t message, IOService *, void *, vm_size_t) {
    IOPMrootDomain *root = IOService::getPMRootDomain();
    switch (message) {
    case kIOMessageSystemWillSleep: {
        const uint32_t sleepGen = nextSleepGen();
        gSource = ShengWakeNone;
        gLidClosedAtSleep = lidClosed();
        __atomic_store_n(&sheng_system_sleeping, 1u, __ATOMIC_RELEASE);
        const uint64_t freshState = sheng_sleep_state_pack(sleepGen, 0u);
        __atomic_store_n(&gSleepGenState, freshState, __ATOMIC_RELEASE);
        // Catch a lid-open that raced between capturing gLidClosedAtSleep and publishing sleepGen.
        if (gLidClosedAtSleep && !lidClosed() && sheng_power_bit_enabled(SHENG_PM_BIT_WAKE_ON_CLAMSHELL)) {
            uint64_t expected = freshState;
            const uint64_t wanted = sheng_sleep_state_pack(sleepGen, sleepGen);
            if (__atomic_compare_exchange_n(&gSleepGenState, &expected, wanted, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) &&
                lidClosed()) {
                uint64_t rollback = wanted;
                (void)__atomic_compare_exchange_n(&gSleepGenState, &rollback, freshState, false,
                                                  __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            }
        }
        if (sheng_audio_sleep_quiesce) sheng_audio_sleep_quiesce();
        if (sheng_bt_sleep_quiesce) sheng_bt_sleep_quiesce();
        if (sheng_gpu_sleep_quiesce) sheng_gpu_sleep_quiesce();
        if (sheng_cpufreq_sleep_quiesce) sheng_cpufreq_sleep_quiesce();
        if (sheng_wifi_awdl_sleep_quiesce) sheng_wifi_awdl_sleep_quiesce();
        if (sheng_wifi_sleep_radio) sheng_wifi_sleep_radio(1);
        if (sheng_dp_sleep_quiesce) sheng_dp_sleep_quiesce();
        sheng_display_standby_sleep_quiesce_gen(sleepGen);
        // Baseline USB-C power state before the sleep, then arm PDC wake lines and the scheduled alarm.
        uint8_t typec = 0;
        gUsbBefore = (sheng_sleep_typec_misc && sheng_sleep_typec_misc(&typec) == 0)
                   ? sheng_wake::usbPower(typec) : sheng_wake::UsbPower{false, false};
        pdcArm();
        uint32_t timerS = gSleepMaxS;
        if (gAlarmUtc != 0u) {
            clock_sec_t nowUtc = 0;
            clock_usec_t nowUsec = 0;
            clock_get_calendar_microtime(&nowUtc, &nowUsec);
            timerS = sheng_wake::timerSeconds(gSleepMaxS, gAlarmUtc, static_cast<uint32_t>(nowUtc));
        }
        if (armcpu_sleep_wake_after) (void)armcpu_sleep_wake_after(1, timerS);
        goDown();
        const bool wakeOnLid = sheng_power_bit_enabled(SHENG_PM_BIT_WAKE_ON_CLAMSHELL);
        sheng_sleep_stats[6] = sheng_sleep_stats[6] + 1;
        IOLog("sheng sleep: sleeping, depth %u (psci %x), lid %s; wakes by lid %s, power key %s, usb %s, keyboard %s, alarm %s, pdc %u/%u, timer %u s\n",
              gDepthNow, gStates[gDepthNow <= (uint32_t)ShengSleepSS3 ? gDepthNow : (uint32_t)ShengSleepC4], gLidClosedAtSleep ? "closed" : "open",
              (lidArmed() && wakeOnLid) ? "yes" : "NO", powerArmed() ? "yes" : "NO",
              (gWakeWant & sheng_wake::kShengWakeUsbBit) ? "yes" : "NO",
              (gWakeWant & sheng_wake::kShengWakeKeyboardBit) ? "yes" : "NO",
              (gWakeWant & sheng_wake::kShengWakeAlarmBit) ? "yes" : "NO",
              gPdcArmed, gPdcAttached, timerS);
        break;
    }
    case kIOMessageSystemWillNotSleep: {
        const uint64_t sleepState = __atomic_exchange_n(&gSleepGenState, 0ull, __ATOMIC_ACQ_REL);
        const uint32_t active = sheng_sleep_state_active(sleepState);
        const uint32_t intent = sheng_sleep_state_intent(sleepState);
        __atomic_store_n(&sheng_system_sleeping, 0u, __ATOMIC_RELEASE);
        comeUp();
        pdcDisarm();
        if (sheng_keyboard_blank_changed) sheng_keyboard_blank_changed();
        if (sheng_display_standby_wake_async) sheng_display_standby_wake_async();
        const uint32_t wakeGen = sheng_display_standby_wake_gen();
        if (sheng_backlight_reconcile_wake) sheng_backlight_reconcile_wake(wakeGen);
        if (sheng_dp_sleep_wake) sheng_dp_sleep_wake();
        if (sheng_wifi_sleep_radio) sheng_wifi_sleep_radio(0);
        // Resample live lid and WakeOnClamshell policy immediately before requesting user activity.
        const bool lidNowClosed = gTlmm ? (lidClosed() != 0) : (__atomic_load_n(&gLidLatestClosed, __ATOMIC_ACQUIRE) != 0u);
        const bool wakeOnLid = sheng_power_bit_enabled(SHENG_PM_BIT_WAKE_ON_CLAMSHELL);
        const int matchedIntent = sheng_sleep_reconcile_wake_intent(active, intent, lidNowClosed ? 1 : 0);
        if (root && sheng_sleep_should_request_user_active(ShengWakeNone, matchedIntent, lidNowClosed ? 1 : 0, wakeOnLid ? 1 : 0)) {
            root->requestUserActive(root, "sheng lid");
        }
        IOLog("sheng sleep: will-not-sleep (gen=%u intent=%d lid=%s)\n",
              wakeGen, matchedIntent, lidNowClosed ? "closed" : "open");
        break;
    }
    case kIOMessageSystemWillPowerOn:
        if (root && gSource != ShengWakeNone) root->claimSystemWakeEvent(root, kWakeEventSource, wakeReason(gSource));
        break;
    case kIOMessageSystemHasPoweredOn: {
        const uint64_t sleepState = __atomic_exchange_n(&gSleepGenState, 0ull, __ATOMIC_ACQ_REL);
        const uint32_t active = sheng_sleep_state_active(sleepState);
        const uint32_t intent = sheng_sleep_state_intent(sleepState);
        __atomic_store_n(&sheng_system_sleeping, 0u, __ATOMIC_RELEASE);
        comeUp();
        pdcDisarm();
        if (sheng_keyboard_blank_changed) sheng_keyboard_blank_changed();
        if (sheng_display_standby_wake_async) sheng_display_standby_wake_async();
        const uint32_t wakeGen = sheng_display_standby_wake_gen();
        if (sheng_backlight_reconcile_wake) sheng_backlight_reconcile_wake(wakeGen);
        if (sheng_dp_sleep_wake) sheng_dp_sleep_wake();
        if (sheng_wifi_sleep_radio) sheng_wifi_sleep_radio(0);
        // Resample live lid and WakeOnClamshell policy immediately before requesting user activity (zero logging between).
        const bool lidNowClosed = gTlmm ? (lidClosed() != 0) : (__atomic_load_n(&gLidLatestClosed, __ATOMIC_ACQUIRE) != 0u);
        const bool wakeOnLid = sheng_power_bit_enabled(SHENG_PM_BIT_WAKE_ON_CLAMSHELL);
        const int matchedIntent = sheng_sleep_reconcile_wake_intent(active, intent, lidNowClosed ? 1 : 0);
        const bool extendedFullWake = (gSource == ShengWakeUsb || gSource == ShengWakeKeyboard || gSource == ShengWakeAlarm);
        if (root && (extendedFullWake ||
                     sheng_sleep_should_request_user_active(gSource, matchedIntent, lidNowClosed ? 1 : 0, wakeOnLid ? 1 : 0))) {
            root->requestUserActive(root, wakeReason(gSource));
        }
        const volatile struct armcpu_sleep_stats &st = armcpu_sleep_stats;
        sheng_sleep_stats[7] = sheng_sleep_stats[7] + 1;
        // asleep_ticks are counter ticks (CNTFRQ), not the Mach timebase.
        const uint64_t asleepMs = counterMs(st.asleep_ticks);
        gSleptNs = asleepMs * 1000000ULL;
        compensateSleepTime(gSleptNs);
        IOLog("sheng sleep: woke by %s (intid %u) after %llu ms; sleeps %u, spurious %u, masked %u, ticks %u, unarmed %u, cpu_off failures "
              "%u, phase %u (gen=%u intent=%d pdc=%u/%u)\n", sheng_sleep_woke_by(st.last_reason, gSource), st.last_intid, asleepMs,
              st.entries, st.spurious, st.masked, st.ticks, st.unarmed, st.cpu_off_failures, st.phase, wakeGen, matchedIntent,
              gPdcArmed, gPdcAttached);
        break;
    }
    default:
        break;
    }
    return kIOReturnSuccess;   // the notification's returnValue stays 0: acknowledged at once
}
#endif

// The probes run before ArmCpu has started (its boot core turns platform sleep on), so registration waits for it, up to a minute.
void sleepThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "sheng sleep");
    int rc = -1;
    for (unsigned tries = 0; tries <= 240; ++tries) {
        rc = armcpu_sleep_register(&gBoard);
        if (rc == 0) break;
        IOSleep(250);
    }
    sheng_sleep_stats[5] = rc;
    if (rc) {sheng_sleep_stats[0] = -3; IOLog("sheng sleep: ArmCpu refused the wake sources (%d)\n", rc); return;}
    if (armcpu_sleep_register_deep) (void)armcpu_sleep_register_deep(tickSuspend, tickResume);
    // P1-5: PDC interrupt-driven wake lines. Pin numbers must come from the live DTB
    // (pinctrl-sm8550.c / sm8550.dtsi qcom,pdc-ranges), never from another SoC.
    PE_parse_boot_argn("sheng-sleep-wake", &gWakeWant, sizeof gWakeWant);
    uint32_t maxS = 0;
    if (PE_parse_boot_argn("sheng-sleep-max", &maxS, sizeof maxS)) gSleepMaxS = maxS;
    unsigned hallPin = 0, kbdPin = 0, spmiPin = 0;
    if (PE_parse_boot_argn("sheng-sleep-pdc-pins", &hallPin, sizeof hallPin)) {
        // Encoded as hall*1000000 + kbd*1000 + spmi, all decimal; 0 disables a line.
        gPdcHallPin = hallPin / 1000000u;
        gPdcKbdPin = (hallPin / 1000u) % 1000u;
        gPdcSpmiPin = hallPin % 1000u;
        gPdcHallIntid = gPdcHallPin ? sheng_wake::pdcPinToIntid(gPdcHallPin) : 0u;
        gPdcKbdIntid = gPdcKbdPin ? sheng_wake::pdcPinToIntid(gPdcKbdPin) : 0u;
        gPdcSpmiIntid = gPdcSpmiPin ? sheng_wake::pdcPinToIntid(gPdcSpmiPin) : 0u;
        IODeviceMemory *pdcMem = IODeviceMemory::withRange(SHENG_PDC_BASE, SHENG_PDC_SIZE);
        gPdcMap = pdcMem ? pdcMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (pdcMem) pdcMem->release();
        gPdc = gPdcMap ? static_cast<uintptr_t>(gPdcMap->getVirtualAddress()) : 0;
        if (gPdc) {
            gPdcVersion = rd32(gPdc, SHENG_PDC_VERSION_REG);
            if (sheng_wake::pdcVersionOk(gPdcVersion) && armcpu_spi_attach) {
                if (gPdcHallIntid && armcpu_spi_attach(gPdcHallIntid, false, pdcHallHandler, nullptr, nullptr, nullptr) == 0)
                    gPdcAttached |= sheng_wake::kShengWakeLidBit;
                if (gPdcKbdIntid && armcpu_spi_attach(gPdcKbdIntid, true, pdcKbdHandler, nullptr, nullptr, nullptr) == 0)
                    gPdcAttached |= sheng_wake::kShengWakeKeyboardBit;
                if (gPdcSpmiIntid && armcpu_spi_attach(gPdcSpmiIntid, false, pdcPonHandler, nullptr, nullptr, nullptr) == 0)
                    gPdcAttached |= sheng_wake::kShengWakePowerBit | sheng_wake::kShengWakeAlarmBit;
                uint32_t n = 2u;
                if (gPdcAttached & sheng_wake::kShengWakeLidBit) gWakeSpis[n++] = gPdcHallIntid;
                if (gPdcAttached & sheng_wake::kShengWakeKeyboardBit) gWakeSpis[n++] = gPdcKbdIntid;
                if (gPdcAttached & (sheng_wake::kShengWakePowerBit | sheng_wake::kShengWakeAlarmBit)) gWakeSpis[n++] = gPdcSpmiIntid;
                gWakeSpiCount = n;
                gBoard.wake_spi_count = n;
                // Only still-unarmed sources need fast polling; USB-C is read on the 10 s watchdog cadence.
                if (!sheng_wake::needFastPoll(gWakeWant, gPdcAttached)) gPollMs = 10000u;
            } else {
                gPdc = 0;   // unsupported PDC version: fall back to the TLMM/SPMI polling path
            }
        }
        IOLog("sheng sleep: pdc v%x attached=%x wake=%x poll=%u ms (pins %u/%u/%u intids %u/%u/%u)\n",
              gPdcVersion, gPdcAttached, gWakeWant, gPollMs, gPdcHallPin, gPdcKbdPin, gPdcSpmiPin,
              gPdcHallIntid, gPdcKbdIntid, gPdcSpmiIntid);
    }
    // PSCI state words for depths 0..3 come from the board's live DTB idle-states; pass them with
    // platform-sleep-states=0,40000004,<cl5>,<ss3> and raise the depth with platform-sleep-depth=0..3.
    // Without them the board stays at C4 (0x40000004): cluster collapse 0x41000044 reset to fastboot on lid wake.
    char statesText[128] = {0};
    if (PE_parse_boot_arg("platform-sleep-states", statesText, sizeof statesText)) {
        uint32_t parsed[SHENG_SLEEP_STATE_COUNT] = {};
        if (sheng_sleep_parse_states(statesText, parsed) > 0) {
            const int blocked = sheng_sleep_sanitize_states(parsed);
            if (blocked > 0) {
                sheng_deep_sleep_stats[5] = sheng_deep_sleep_stats[5] + blocked;
                IOLog("sheng sleep: refused %d forbidden cluster state(s) 0x%x in platform-sleep-states\n",
                      blocked, SHENG_SLEEP_FORBIDDEN_CLUSTER);
            }
            for (uint32_t i = 0u; i < SHENG_SLEEP_STATE_COUNT; ++i) gStates[i] = parsed[i];
        }
    }
    uint32_t depth = ShengSleepC4, psciArg = 0;
    if (PE_parse_boot_argn("platform-sleep-depth", &depth, sizeof depth)) {
        if (depth > ShengSleepSS3) depth = ShengSleepC4;
        gDepth = depth;
    }
    if (PE_parse_boot_argn("platform-sleep-psci", &psciArg, sizeof psciArg)) {
        // Legacy single-state boot-arg: use it for the requested depth (historically core-level).
        if (sheng_sleep_state_forbidden(psciArg)) {
            ++sheng_deep_sleep_stats[5];
            IOLog("sheng sleep: refused forbidden cluster state 0x%x in platform-sleep-psci\n",
                  SHENG_SLEEP_FORBIDDEN_CLUSTER);
        } else {
            gStates[gDepth] = psciArg;
        }
    }
    while (gDepth > 0u && gStates[gDepth] == 0u) --gDepth;
    if (armcpu_sleep_register_wait && armcpu_sleep_register_wait(deepWait) == 0) {
        IOLog("sheng sleep: board deep wait registered (depth %u)\n", gDepth);
    }
    if (armcpu_sleep_psci_control) (void)armcpu_sleep_psci_control(1, safePsciState(gStates[gDepth]));
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    IONotifier *notifier = nullptr;
    for (unsigned tries = 0; tries <= 240 && !notifier; ++tries) {
        if (IOService::getPMRootDomain()) notifier = registerSleepWakeInterest(sleepWake, nullptr, nullptr);
        if (!notifier) IOSleep(250);
    }
    if (!notifier) {sheng_sleep_stats[0] = -4; IOLog("sheng sleep: no sleep/wake interest\n"); return;}
#endif
    sheng_sleep_stats[0] = 2;
    IOLog("sheng sleep: wake sources lid (intid %u) and power (intid %u)%s\n", SHENG_SLEEP_LID_INTID, SHENG_SLEEP_POWER_INTID,
          sheng_buttons_sleep_check ? "" : ", power key check missing");
}
}  // namespace

extern "C" void sheng_sleep_probe(void) {
    if (sheng_power_policy_probe) sheng_power_policy_probe();
    if (sheng_led_probe) sheng_led_probe();
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("platform-sleep", &enabled, sizeof enabled) || enabled != 1 || sheng_sleep_stats[0]) return;
    sheng_sleep_stats[0] = 1;
    if (!armcpu_sleep_register) {sheng_sleep_stats[0] = -1; return;}
    IODeviceMemory *memory = IODeviceMemory::withRange(TB_TLMM_BASE, static_cast<IOByteCount>(SHENG_SLEEP_GPIO_COUNT) * TB_GPIO_STRIDE);
    gTlmmMap = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    gTlmm = gTlmmMap ? static_cast<uintptr_t>(gTlmmMap->getVirtualAddress()) : 0;
    if (!gTlmm) {sheng_sleep_stats[0] = -2; return;}
    thread_t thread = nullptr;
    if (kernel_thread_start(sleepThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else sheng_sleep_stats[0] = -5;
}

extern "C" __attribute__((weak, visibility("hidden"))) void sheng_display_standby_sleep_quiesce_gen(uint32_t sleep_gen) {
    (void)sleep_gen;
    if (sheng_display_standby_sleep_quiesce) sheng_display_standby_sleep_quiesce();
}

extern "C" __attribute__((weak, visibility("hidden"))) uint32_t sheng_display_standby_wake_gen(void) {
    return 0u;
}

extern "C" void sheng_sleep_format_status(char *buf, size_t cap) {
    char rpmh[128] = "off";
    sheng_rpmh_sleep_format_status(rpmh, sizeof rpmh);
    snprintf(buf, cap, "stage=%d ready=%u depth=%u/%u psci=%x votes=%d waits=%d refused=%d last_err=%d cut=%d mode=%d; %s",
             sheng_sleep_stats[0], __atomic_load_n(&sheng_sleep_ready, __ATOMIC_ACQUIRE),
             gDepthNow, gDepth, gStates[gDepth <= (uint32_t)ShengSleepSS3 ? gDepth : (uint32_t)ShengSleepC4],
             sheng_deep_sleep_stats[4], sheng_deep_sleep_stats[1], sheng_deep_sleep_stats[2],
             sheng_deep_sleep_stats[3], gCut, sheng_deep_sleep_stats[6], rpmh);
}

// P2-8: one-line extended wake-source / PDC / time-compensation status (sysctl kern.sheng.sleep_wake).
extern "C" void sheng_sleep_format_wake(char *buf, size_t cap) {
    snprintf(buf, cap, "want=%x attached=%x armed=%x poll=%u ms pdc=%x/%x/%x intids=%u/%u/%u wake=%s slept=%llu ms alarm=%u max=%u sleeps=%d",
             gWakeWant, gPdcAttached, gPdcArmed, gPollMs, gPdcHallPin, gPdcKbdPin, gPdcSpmiPin,
             gPdcHallIntid, gPdcKbdIntid, gPdcSpmiIntid, sheng_sleep_woke_by(armcpu_sleep_stats.last_reason, gSource),
             (unsigned long long)(gSleptNs / 1000000ULL), gAlarmUtc, gSleepMaxS, sheng_sleep_stats[1]);
}
