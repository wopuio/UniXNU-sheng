// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the extended wake-source policy (ShengSleepWake.h).
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../ShengSleepWake.h"

int main()
{
    using namespace sheng_wake;

    // USB-C: an empty port's role flip must not wake; power coming in or stopping going out does.
    const UsbPower empty = usbPower(SHENG_TYPEC_SOURCE);
    assert(!empty.power_in && !empty.power_out);
    assert(!usbChanged(empty, SHENG_TYPEC_ATTACHED));   // role flip with no partner
    const UsbPower sink = usbPower(SHENG_TYPEC_ATTACHED | SHENG_TYPEC_VBUS);
    assert(sink.power_in && !sink.power_out);
    assert(usbChanged(empty, SHENG_TYPEC_ATTACHED | SHENG_TYPEC_VBUS));
    assert(!usbChanged(sink, SHENG_TYPEC_ATTACHED | SHENG_TYPEC_VBUS));
    assert(!usbChanged(sink, SHENG_TYPEC_ATTACHED | SHENG_TYPEC_VBUS | SHENG_TYPEC_SOURCE));
    const UsbPower source = usbPower(SHENG_TYPEC_ATTACHED | SHENG_TYPEC_SOURCE);
    assert(!source.power_in && source.power_out);
    assert(usbChanged(source, 0u));

    // PDC arming and fast poll: USB-C is read on the 10 s watchdog cadence, never fast-polled.
    const uint32_t want = kShengWakeLidBit | kShengWakePowerBit | kShengWakeUsbBit | kShengWakeKeyboardBit;
    const uint32_t armed = armedMask(want, kShengWakeLidBit | kShengWakePowerBit | kShengWakeUsbBit);
    assert(armed == (kShengWakeLidBit | kShengWakePowerBit | kShengWakeUsbBit));
    assert(needFastPoll(want, armed));   // keyboard not PDC-armed
    assert(needFastPoll(want, armedMask(want, want)) == false);
    assert(needFastPoll(kShengWakeUsbBit | kShengWakeAlarmBit, 0u) == false);

    // PDC IRQ_CFG v3.2 and TLMM wakeup_enable bit rules.
    assert(pdcVersionOk(SHENG_PDC_VERSION_3_2));
    assert(!pdcVersionOk(0x00020100u));
    const uint32_t on = pdcArmCfg(0x00000006u, SHENG_PDC_EDGE_FALLING);
    assert(on == (SHENG_PDC_EDGE_FALLING | SHENG_PDC_IRQ_ENABLE));
    assert(pdcDisarmCfg(on) == SHENG_PDC_EDGE_FALLING);
    const uint32_t gpioOn = pdcArmCfg(SHENG_PDC_GPIO_MASK | 0x1u, SHENG_PDC_EDGE_RISING, true);
    assert((gpioOn & SHENG_PDC_IRQ_ENABLE) != 0u && (gpioOn & SHENG_PDC_GPIO_MASK) == 0u &&
           (gpioOn & SHENG_PDC_GPIO_STS) == 0u);
    assert(pdcDisarmCfg(gpioOn, true) == (SHENG_PDC_EDGE_RISING | SHENG_PDC_GPIO_MASK));
    assert(pdcPinToIntid(0u) == 512u && pdcPinToIntid(94u) == 641u);
    assert(pdcPinToIntid(125u) == 95u && pdcPinToIntid(126u) == 748u && pdcPinToIntid(138u) == 283u);
    assert(pdcPinToIntid(143u) == 0u);
    const uint32_t tlmm = tlmmWakeupCfg(0x73u, 1);
    assert((tlmm & SHENG_TLMM_WAKEUP_RAW) != 0u && (tlmm & SHENG_TLMM_WAKEUP_ENABLE) != 0u);
    assert((tlmm & 1u) == 0u);
    assert(tlmmWakeupValid(tlmm) && tlmmWakeupValid(0x73u));
    assert(!tlmmWakeupValid(SHENG_TLMM_WAKEUP_ENABLE));
    assert(tlmmWakeupCfg(tlmm, 0) == (0x73u & ~1u));

    // Scheduled wake (pmset / wake-by-date) takes the earlier of max_s and the alarm.
    assert(timerSeconds(0u, 0u, 100u) == 0u);
    assert(timerSeconds(300u, 0u, 100u) == 300u);
    assert(timerSeconds(300u, 140u, 100u) == 40u);
    assert(timerSeconds(300u, 90u, 100u) == 300u);   // a past alarm has rung
    assert(timerSeconds(0u, 140u, 100u) == 40u);

    // Time compensation: mach time back, calendar forward.
    const TimeCompensation tc = compensateTime(3600ull * 1000000000ull);
    assert(tc.mach_back_ns == 3600ull * 1000000000ull && tc.calendar_forward_ns == tc.mach_back_ns);

    // Keyboard cover key wakes only while open.
    assert(keyboardWake(kShengWakeKeyboardBit, true, 1u));
    assert(!keyboardWake(kShengWakeKeyboardBit, false, 1u));
    assert(!keyboardWake(kShengWakeUsbBit, true, 1u));

    assert(strcmp(wakeName(1u), "lid") == 0 && strcmp(wakeName(3u), "usb") == 0 &&
           strcmp(wakeName(4u), "keyboard") == 0 && strcmp(wakeName(5u), "alarm") == 0);
    printf("sheng_sleep_wake_host: ALL PASS\n");
    return 0;
}
