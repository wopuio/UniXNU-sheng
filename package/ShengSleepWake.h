// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's extended wake-source policy (P1-5), adapted from onepluspad-2pro-macos's
// sm8750_pm_policy.h / sm8750_pm_wake_usb / sm8750_pm_timer / sm8750_pm_add_slept.
//
// Adds USB-C power change, keyboard-cover key, and scheduled (pmset / wake-by-date) alarm wake to the
// lid + power key on sheng, and replaces unconditional 1 s polling with PDC-interrupt-driven arming:
// when a source is armed on the PDC, the boot core idles until the 10 s Gunyah watchdog feed instead of
// polling every second. Time spent asleep is subtracted from mach_absolute_time() and added to the
// calendar on wake, as on a Mac.
//
// Pure C++17/C11 logic, zero kernel dependency: host-tested by package/tests/sheng_sleep_wake_host.cpp.
#pragma once
#include <stdint.h>

#define SHENG_WAKE_ALL_BITS 0x3fu

// PDC v3.2 (Linux drivers/irqchip/qcom-pdc.c pdc_v3_2; SM8550 pdc@b220000).
#define SHENG_PDC_BASE 0x0b220000ULL
#define SHENG_PDC_SIZE 0x10000u
#define SHENG_PDC_VERSION_REG 0x1000u
#define SHENG_PDC_IRQ_CFG_BASE 0x110u
#define SHENG_PDC_TYPE_MASK 0x7u
#define SHENG_PDC_LEVEL_HIGH 4u
#define SHENG_PDC_EDGE_FALLING 2u
#define SHENG_PDC_EDGE_RISING 6u
#define SHENG_PDC_EDGE_DUAL 7u
#define SHENG_PDC_IRQ_ENABLE (1u << 3)   // pdc_cfg_v3_2.irq_enable
#define SHENG_PDC_GPIO_MASK (1u << 4)    // pdc_cfg_v3_2.gpio_irq_mask
#define SHENG_PDC_GPIO_STS (1u << 5)     // pdc_cfg_v3_2.gpio_irq_sts
#define SHENG_PDC_VERSION_3_2 0x00030200u

// PMIC TYPE_C_MISC_STATUS (op2pro sm8750_pm_policy.h; SM8550 PMK8550 charger Type-C block).
#define SHENG_TYPEC_ATTACHED 0x01u
#define SHENG_TYPEC_VBUS 0x20u
#define SHENG_TYPEC_SOURCE 0x40u

// TLMM INTR_CFG wakeup bits (Linux pinctrl-msm.c / pinctrl-sm8550.c): bit 6 is raw-status wakeup,
// bit 7 is the peripheral's own wakeup enable and may only be set when bit 6 is set.
#define SHENG_TLMM_WAKEUP_RAW (1u << 6)
#define SHENG_TLMM_WAKEUP_ENABLE (1u << 7)

namespace sheng_wake {

enum sheng_wake_bit : uint32_t {
    kShengWakeLidBit = 1u << 0,
    kShengWakePowerBit = 1u << 1,
    kShengWakeKeyboardBit = 1u << 2,
    kShengWakeUsbBit = 1u << 3,
    kShengWakeAlarmBit = 1u << 4,
    kShengWakeVolumeDownBit = 1u << 5,
};

struct UsbPower {
    bool power_in;   // a charger attached and supplying VBUS to the tablet
    bool power_out;  // the tablet is sourcing power to a dock/accessory
};

// A port with nothing in it changes role all the time; only an attached partner's bits count.
static inline UsbPower usbPower(uint8_t typec_misc) {
    const bool attached = (typec_misc & SHENG_TYPEC_ATTACHED) != 0;
    const bool source = (typec_misc & SHENG_TYPEC_SOURCE) != 0;
    return {attached && !source && (typec_misc & SHENG_TYPEC_VBUS) != 0, attached && source};
}

// Wake only when power starts to come in (charging needs the system up) or stops going out to a dock;
// an empty port's role flip must never wake the tablet.
static inline bool usbChanged(const UsbPower &before, uint8_t now_misc) {
    const UsbPower now = usbPower(now_misc);
    return (now.power_in && !before.power_in) || (before.power_out && !now.power_out);
}

// True when the boot core must poll wake sources faster than the 10 s watchdog feed. Only sources
// without PDC arming need fast polling: USB-C power is read on the watchdog cadence (a charger can
// take 10 s to be seen), and PDC-armed lid/power/keyboard/rtc wake by interrupt.
static inline bool needFastPoll(uint32_t want, uint32_t pdc_armed) {
    const uint32_t unarmed = want & ~pdc_armed;
    const uint32_t fast = kShengWakeLidBit | kShengWakePowerBit | kShengWakeKeyboardBit | kShengWakeVolumeDownBit;
    return (unarmed & fast) != 0u;
}

// A wake source is PDC-armed only if both the caller wants it and the PDC line was attached.
static inline uint32_t armedMask(uint32_t want, uint32_t attached) { return want & attached; }

// Seconds until a suspend that begins now ends by itself, 0 never: after max_s (0 never), or at
// the wall-clock second alarm_utc (0 none; a past alarm has rung).
static inline uint32_t timerSeconds(uint32_t max_s, uint32_t alarm_utc, uint32_t now_utc) {
    const uint32_t left = alarm_utc > now_utc ? alarm_utc - now_utc : 0u;
    return left != 0u && (max_s == 0u || left < max_s) ? left : max_s;
}

// PDC IRQ_CFG word (Linux drivers/irqchip/qcom-pdc.c spi_configure_type + pdc_cfg_v3_2):
// set the trigger type and irq_enable, preserving the other bits. For GPIO lines, arming clears
// gpio_irq_mask/gpio_irq_sts and disarming restores gpio_irq_mask so the PDC can latch the wake.
static inline uint32_t pdcArmCfg(uint32_t cfg, uint32_t type, bool is_gpio = false) {
    uint32_t v = (cfg & ~SHENG_PDC_TYPE_MASK) | (type & SHENG_PDC_TYPE_MASK) | SHENG_PDC_IRQ_ENABLE;
    if (is_gpio) v &= ~(SHENG_PDC_GPIO_MASK | SHENG_PDC_GPIO_STS);
    return v;
}
static inline uint32_t pdcDisarmCfg(uint32_t cfg, bool is_gpio = false) {
    uint32_t v = cfg & ~SHENG_PDC_IRQ_ENABLE;
    if (is_gpio) v |= SHENG_PDC_GPIO_MASK;
    return v;
}
static inline bool pdcVersionOk(uint32_t version) { return version >= SHENG_PDC_VERSION_3_2; }

// SM8550 qcom,pdc-ranges = <0 480 94>, <94 609 31>, <125 63 1>, <126 716 12>, <138 251 5>;
// Linux qcom-pdc.c adds 32 to the GIC SPI number to obtain the INTID.
static inline uint32_t pdcPinToIntid(uint32_t pin) {
    uint32_t spi = 0u;
    if (pin < 94u) spi = 480u + pin;
    else if (pin < 125u) spi = 609u + (pin - 94u);
    else if (pin == 125u) spi = 63u;
    else if (pin < 138u) spi = 716u + (pin - 126u);
    else if (pin < 143u) spi = 251u + (pin - 138u);
    else return 0u;
    return spi + 32u;
}

// TLMM INTR_CFG (Linux pinctrl-msm.c): wakeup_enable (bit 7) may only be set when the hardware
// wakeup-present bit 6 is set; arming clears INTR_ENABLE (bit 0) so the PDC owns wake delivery,
// and disarming clears wakeup_enable + INTR_ENABLE while leaving the hardware bit 6 intact.
static inline uint32_t tlmmWakeupCfg(uint32_t cfg, int wake) {
    if (!wake) return cfg & ~(SHENG_TLMM_WAKEUP_ENABLE | 1u);
    return (cfg | SHENG_TLMM_WAKEUP_RAW | SHENG_TLMM_WAKEUP_ENABLE) & ~1u;
}
static inline bool tlmmWakeupValid(uint32_t cfg) {
    return (cfg & SHENG_TLMM_WAKEUP_ENABLE) == 0u || (cfg & SHENG_TLMM_WAKEUP_RAW) != 0u;
}

// Time compensation: mach_absolute_time does not count sleep (as on a Mac), while the calendar does
// advance by the elapsed wall time. Both quantities are the same asleep_ns.
struct TimeCompensation {
    uint64_t mach_back_ns;
    uint64_t calendar_forward_ns;
};
static inline TimeCompensation compensateTime(uint64_t asleep_ns) {
    return {asleep_ns, asleep_ns};
}

// A key of the keyboard cover wakes only while the cover is open (keys press against the glass when closed).
static inline bool keyboardWake(uint32_t want, bool cover_open, uint32_t kbd_status) {
    return (want & kShengWakeKeyboardBit) != 0u && cover_open && (kbd_status & 1u) != 0u;
}

static inline const char *wakeName(uint32_t source) {
    switch (source) {
    case 1u: return "lid";
    case 2u: return "power";
    case 3u: return "usb";
    case 4u: return "keyboard";
    case 5u: return "alarm";
    default: return "none";
    }
}

}  // namespace sheng_wake
