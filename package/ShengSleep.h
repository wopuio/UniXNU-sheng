// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's wake sources for platform sleep (boot-arg platform-sleep=1; drivers/ArmCpu/ArmCpuSleep.h), the logic ShengSleep.cpp and
// ButtonProbe.cpp apply while the boot core waits alone with interrupts masked:
// - the lid: the hall sensor on TLMM GPIO 171 (active low: 0 closed), on the TLMM summary interrupt, SPI 208 (INTID 240). Asleep, every
//   other pin that interrupts the application processor has its INTR_CFG enable off, so that only the lid can raise the summary. When
//   the lid was closed as the sleep began (or is closed when the wait is prepared), the lid pin is level high while asleep: a lid opened
//   before the wait started keeps the interrupt pending, so the wait ends at once.
// - the power key: PMK8550 PON interrupt bit 7, on the SPMI arbiter's interrupt (PDC pin 1, SPI 481, INTID 513). Pressed in its
//   real-time status or in its latched status (a short press may be over before the check runs).
// The press that woke the system and its release are not reported to macOS. Host-tested by tests/sheng_sleep_host.c.
#ifndef SHENG_SLEEP_H
#define SHENG_SLEEP_H
#include <stdint.h>
#include <stddef.h>

// Deep sleep depth of the boot core's wait: 0 WFI, 1 C4 (core power-down), 2 CL5 (cluster), 3 SS3 (system, rails collapsed).
// State words are board-specific and must come from the live DTB's idle-states (or boot-arg platform-sleep-states);
// 0x40000004 is sheng's known-safe core-level power-down (cluster state 0x41000044 reset to fastboot on lid wake).
enum sheng_sleep_depth {ShengSleepWfi = 0u, ShengSleepC4 = 1u, ShengSleepCL5 = 2u, ShengSleepSS3 = 3u};
#define SHENG_SLEEP_STATE_COUNT 4u
#define SHENG_SLEEP_DEFAULT_PSCI_STATE 0x40000004u
#define SHENG_PSCI_CPU_SUSPEND 0xc4000001u
#define SHENG_PSCI_SET_SUSPEND_MODE 0x8400000fu
#define SHENG_PSCI_SYSTEM_RESET 0x84000009u

// Parse "0,40000004,1000054,200b354" (hex without a 0x prefix, or with it) into states[4]. Returns how many entries
// were parsed (1..4), -1 on bad syntax; a leading 0 means WFI for that depth.
static inline int sheng_sleep_parse_states(const char *text, uint32_t states[SHENG_SLEEP_STATE_COUNT])
{
    if (!text || !states) return -1;
    for (uint32_t i = 0u; i < SHENG_SLEEP_STATE_COUNT; ++i) states[i] = 0u;
    uint32_t i = 0u, val = 0u;
    int digits = 0;
    for (const char *p = text; ; ++p) {
        if (*p == 'x' || *p == 'X') {if (digits == 1 && val == 0u) continue; return -1;}
        int d;
        if (*p >= '0' && *p <= '9') d = *p - '0';
        else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
        else {
            if (digits == 0 || i >= SHENG_SLEEP_STATE_COUNT) return -1;
            states[i++] = val;
            if (*p != ',') break;
            val = 0u; digits = 0;
            continue;
        }
        if (val > (0xffffffffu - (uint32_t)d) / 16u) return -1;
        val = val * 16u + (uint32_t)d;
        ++digits;
    }
    return (int)i;
}

// Known-dangerous cluster-level PSCI power_state on sheng: on lid wake it reset the tablet into fastboot
// (porting.toml:2010, revision 732eb51fb83c06f7d7dc0fc62fba09fc4193f0e1). C4 (0x40000004) is the deepest
// state verified safe on hardware. Never emit this state to Gunyah, even when a boot-arg or the live DTB's
// idle-states declares it: it is a firmware-level hazard, not a configuration choice.
#define SHENG_SLEEP_FORBIDDEN_CLUSTER 0x41000044u

// True for a state word that must never reach PSCI CPU_SUSPEND on sheng.
static inline int sheng_sleep_state_forbidden(uint32_t word)
{
    return word == SHENG_SLEEP_FORBIDDEN_CLUSTER;
}

// Sanitize a parsed states[4] table in place, replacing forbidden states with safe ones; returns how many
// states were blocked. Slot 1 (C4) falls back to SHENG_SLEEP_DEFAULT_PSCI_STATE, deeper slots become 0 (WFI)
// so the caller's depth selection walks back down to C4 rather than issuing a dangerous state. NULL -> 0.
static inline int sheng_sleep_sanitize_states(uint32_t states[SHENG_SLEEP_STATE_COUNT])
{
    if (!states) return 0;
    int blocked = 0;
    for (uint32_t i = 0u; i < SHENG_SLEEP_STATE_COUNT; ++i) {
        if (!sheng_sleep_state_forbidden(states[i])) continue;
        states[i] = (i == (uint32_t)ShengSleepC4) ? SHENG_SLEEP_DEFAULT_PSCI_STATE : 0u;
        ++blocked;
    }
    return blocked;
}

// One-line deep-sleep status for diagnostics (ShengSleep.cpp).
void sheng_sleep_format_status(char *buf, size_t cap);

#define SHENG_SLEEP_GPIO_COUNT 210u
#define SHENG_SLEEP_LID_GPIO 171u
// gpio-reserved-ranges = <36 4> (sm8550-xiaomi-sheng.dts): secure pins, where any access aborts.
#define SHENG_SLEEP_RESERVED_FIRST 36u
#define SHENG_SLEEP_RESERVED_COUNT 4u
#define SHENG_SLEEP_LID_INTID (32u + 208u)
#define SHENG_SLEEP_POWER_INTID (32u + 481u)
// INTR_CFG: bit 0 enable, 1 polarity, 3:2 detection (0 level, 1 rising, 2 falling, 3 both); bit 4 raw status and 7:5 target untouched.
#define SHENG_SLEEP_INTR_ENABLE 1u
#define SHENG_SLEEP_INTR_POLARITY (1u << 1)
#define SHENG_SLEEP_INTR_DETECTION (3u << 2)
// INTR_CFG bits 7:5, the processor the pin interrupts: 3 the application processor (KeyboardProbe.cpp sets it so).
#define SHENG_SLEEP_INTR_TARGET(cfg) (((cfg) >> 5) & 7u)
#define SHENG_SLEEP_TARGET_AP 3u
#define SHENG_SLEEP_POWER_BIT 0x80u
// armcpu_sleep_stats.last_reason (ArmCpuSleep.h: ArmcpuWakeSource, ArmcpuWakeTimer, ArmcpuWakeStorm).
#define SHENG_SLEEP_ARMCPU_SOURCE 1u
#define SHENG_SLEEP_ARMCPU_TIMER 2u
#define SHENG_SLEEP_ARMCPU_STORM 3u

// Wake sources claimed by ShengSleep.cpp. Lid and power keep their original numbers so existing
// telemetry/host tests stay compatible; the extended P1-5 sources follow.
enum sheng_wake_source {
    ShengWakeNone, ShengWakeLid, ShengWakePower,
    ShengWakeUsb, ShengWakeKeyboard, ShengWakeAlarm,
};
#define SHENG_SLEEP_WAKE_SOURCE_COUNT 6u

static inline int sheng_sleep_pin_usable(uint32_t gpio)
{
    return gpio < SHENG_SLEEP_GPIO_COUNT &&
           !(gpio >= SHENG_SLEEP_RESERVED_FIRST && gpio < SHENG_SLEEP_RESERVED_FIRST + SHENG_SLEEP_RESERVED_COUNT);
}

// The INTR_CFG values while asleep: the enable off on every pin that interrupts the application processor, except the lid's, which is
// left as it is (sheng_sleep_lid_cfg sets it). Pins routed to another processor are that processor's and stay as they are.
static inline void sheng_sleep_tlmm_keep(const uint32_t cfg[SHENG_SLEEP_GPIO_COUNT], uint32_t out[SHENG_SLEEP_GPIO_COUNT])
{
    for (uint32_t i = 0; i < SHENG_SLEEP_GPIO_COUNT; ++i) {
        const int ours = i != SHENG_SLEEP_LID_GPIO && SHENG_SLEEP_INTR_TARGET(cfg[i]) == SHENG_SLEEP_TARGET_AP;
        out[i] = ours ? cfg[i] & ~SHENG_SLEEP_INTR_ENABLE : cfg[i];
    }
}

// Clear the lid pin's latched status before every sleep wait.
static inline int sheng_sleep_clear_lid_status(int closed) {(void)closed; return 1;}

// The lid pin's INTR_CFG while asleep: level high and enabled when the lid was closed as the sleep began, else unchanged.
static inline uint32_t sheng_sleep_lid_cfg(uint32_t cfg, int closed_when_sleep_began)
{
    if (!closed_when_sleep_began) return cfg;
    return (cfg & ~SHENG_SLEEP_INTR_DETECTION) | SHENG_SLEEP_INTR_POLARITY | SHENG_SLEEP_INTR_ENABLE;
}

// The lid pin's IO register: bit 0 the level, high when open.
static inline int sheng_sleep_lid_wakes(uint32_t lid_io) {return (lid_io & 1u) != 0;}

static inline int sheng_sleep_power_wakes(uint8_t rt_sts, uint32_t latched)
{
    return ((rt_sts | latched) & SHENG_SLEEP_POWER_BIT) != 0;
}

// The power state the buttons thread reports. While *pending (the press woke the system), the press and its release are dropped; the
// first look at a released key ends it.
static inline int sheng_sleep_swallow(int *pending, int pressed)
{
    if (!*pending) return pressed;
    if (!pressed) *pending = 0;
    return 0;
}

// For the wake log line: a source the board accepted, else the wake-after timer, a storm (a line kept firing and nothing was left to
// wake the system), or nothing (a sleep that did not wait).
static inline const char *sheng_sleep_woke_by(uint32_t armcpu_reason, int source)
{
    if (source == ShengWakeLid) return "lid";
    if (source == ShengWakePower) return "power";
    if (source == ShengWakeUsb) return "usb";
    if (source == ShengWakeKeyboard) return "keyboard";
    if (source == ShengWakeAlarm) return "alarm";
    if (armcpu_reason == SHENG_SLEEP_ARMCPU_TIMER) return "timer";
    return armcpu_reason == SHENG_SLEEP_ARMCPU_STORM ? "storm" : "nothing";
}

// Generation-scoped pending lid-open wake intent recorded while sheng_system_sleeping stays 1 (PM-owned).
static inline uint32_t sheng_sleep_gen_next(uint32_t current)
{
    const uint32_t next = current + 1u;
    return next == 0u ? 1u : next;
}

static inline uint32_t sheng_sleep_lid_intent_next(
    uint32_t active_sleep_gen,
    uint32_t current_intent_gen,
    int lid_closed,
    int wake_on_clamshell)
{
    if (lid_closed) return 0u;
    if (active_sleep_gen == 0u || !wake_on_clamshell) return current_intent_gen;
    return active_sleep_gen;
}

// Packed 64-bit sleep-generation state so (active_sleep_gen, pending_intent_gen) update atomically:
// upper 32 bits hold active_sleep_gen (0 while awake), lower 32 bits hold pending_intent_gen.
static inline uint64_t sheng_sleep_state_pack(uint32_t active_sleep_gen, uint32_t pending_intent_gen)
{
    return ((uint64_t)active_sleep_gen << 32) | (uint64_t)pending_intent_gen;
}

static inline uint32_t sheng_sleep_state_active(uint64_t state)
{
    return (uint32_t)(state >> 32);
}

static inline uint32_t sheng_sleep_state_intent(uint64_t state)
{
    return (uint32_t)(state & 0xffffffffu);
}

static inline uint64_t sheng_sleep_state_after_lid(uint64_t state, int lid_closed, int wake_on_clamshell)
{
    const uint32_t active = sheng_sleep_state_active(state);
    const uint32_t intent = sheng_sleep_lid_intent_next(
        active, sheng_sleep_state_intent(state), lid_closed, wake_on_clamshell);
    return sheng_sleep_state_pack(active, intent);
}

// Reconcile pending wake intent when WillNotSleep or HasPoweredOn arrives.
// Returns 1 if this wake transition matches a live pending lid-open intent with the lid still open,
// discarding stale intents from superseded sleep generations.
static inline int sheng_sleep_reconcile_wake_intent(
    uint32_t active_sleep_gen,
    uint32_t pending_intent_gen,
    int lid_closed)
{
    if (lid_closed) return 0;
    return (active_sleep_gen != 0u && pending_intent_gen == active_sleep_gen) ? 1 : 0;
}

// Revalidate live lid state and WakeOnClamshell policy before requesting user activity on wake.
static inline int sheng_sleep_should_request_user_active(
    int wake_source,
    int matched_intent,
    int lid_closed,
    int wake_on_clamshell)
{
    if (wake_source == ShengWakePower) return 1;
    if (wake_source == ShengWakeLid || matched_intent) {
        return (!lid_closed && wake_on_clamshell) ? 1 : 0;
    }
    return 0;
}

// Decide whether prepare() must keep the lid armed level-high and preserve pending lid status.
static inline int sheng_sleep_pending_open_wake(
    uint32_t active_sleep_gen,
    uint32_t pending_intent_gen,
    int lid_closed,
    int wake_on_clamshell)
{
    return (wake_on_clamshell && active_sleep_gen != 0u &&
            pending_intent_gen == active_sleep_gen && !lid_closed) ? 1 : 0;
}

#endif
