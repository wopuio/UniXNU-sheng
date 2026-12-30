// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's idle display refresh policy (P2-7), adapted from onepluspad-2pro-macos's
// static 120 -> 30 Hz drop (~0.87 W saved on the SM8750 panel).
//
// The board's frame counter and input heartbeat are sampled on a slow timer (2 s). When nothing
// has presented for idle_ms and the cover is open with no external display, the panel drops to
// idle_hz (30). Any input, a new frame, a sleep or a standby transition restores the full rate.
//
// Pure C11 logic, zero kernel dependency: host-tested by package/tests/sheng_sleep_idle_host.cpp.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SHENG_IDLE_FULL_HZ 120u
#define SHENG_IDLE_DROP_HZ 30u
#define SHENG_IDLE_DEFAULT_MS 4000u

typedef struct {
    uint32_t last_frames;
    uint64_t last_activity_ms;
    uint32_t hz;
    bool dropped;
} ShengIdleState;

static inline void sheng_idle_init(ShengIdleState *s, uint32_t full_hz, uint64_t now_ms)
{
    s->last_frames = 0u;
    s->last_activity_ms = now_ms;
    s->hz = full_hz ? full_hz : SHENG_IDLE_FULL_HZ;
    s->dropped = false;
}

// Returns the refresh rate to apply (0 = no change), and updates *s.
// enabled: boot-arg / sysctl switch; external_display / sleeping: never drop in those states.
static inline uint32_t sheng_idle_decide(ShengIdleState *s, uint32_t frames, uint64_t now_ms,
                                         uint64_t activity_ms, bool enabled, bool external_display,
                                         bool sleeping, uint32_t idle_ms, uint32_t idle_hz, uint32_t full_hz)
{
    if (full_hz == 0u) full_hz = SHENG_IDLE_FULL_HZ;
    if (idle_hz == 0u) idle_hz = SHENG_IDLE_DROP_HZ;
    const bool frame_changed = frames != s->last_frames;
    s->last_frames = frames;
    if (activity_ms > s->last_activity_ms) s->last_activity_ms = activity_ms;
    const bool may_drop = enabled && !external_display && !sleeping && !frame_changed &&
                          (now_ms >= s->last_activity_ms ? now_ms - s->last_activity_ms : 0u) >= idle_ms;
    const uint32_t want = may_drop ? idle_hz : full_hz;
    uint32_t apply = 0u;
    if (want != s->hz) {
        s->hz = want;
        apply = want;
    }
    s->dropped = may_drop;
    return apply;
}
