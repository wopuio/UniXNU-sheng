// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's sleep/wake votes to the RPMh power controller ( Adapted from OPPO Pad Mini's Opd2515SleepVotes.h, which itself follows
// Linux rpmh-rsc.c / tcs.h / bcm-voter.c ). The controller keeps a "sleep" and a "wake" command set for the application processor:
// it applies the sleep set when the last core is off and the wake set before that core runs again. Without these sets, the active-only
// DVFS votes in QcomRpmh.c stay in force while macOS sleeps, so the CPU powers down but cx.lvl / mmcx.lvl / mx.lvl and the DDR
// bandwidth rails never collapse.
//
// Tables and register order only, no kernel dependency: host-tested by package/tests/sheng_sleep_votes_host.cpp.
#pragma once
#include <stdint.h>
#include "QcomRpmh.h"

namespace sheng_votes {

constexpr uint32_t kBcmCommitBit = QCOM_RPMH_BCM_COMMIT, kBcmValidBit = QCOM_RPMH_BCM_VALID;
constexpr uint32_t kKindRail = 3u, kKindBus = 5u;                       // cmd-db address bits 31:16: ARC, BCM

// The TCS layout of the apps RSC DRV on this board. The defaults are the SM8550 apps-RSC layout; the owner may override them at
// probe time from the live DTB's qcom,tcs-config (never hardcode another SoC's state numbers or TCS indices).
struct TcsConfig {
    uint32_t active_sets, sleep_set, wake_set, sets_each, per_set;
};
constexpr TcsConfig kDefaultTcs = {3u, 3u, 5u, 2u, 16u};

// The last vote of every rail and bus node. RPMh keeps the last word of each processor, but cannot be asked for it.
struct Memory {
    struct Vote { uint32_t addr, val; };
    static constexpr uint32_t kCap = 64u;
    Vote v[kCap];
    uint32_t count, boot;   // all / those the boot firmware left

    void note(uint32_t addr, uint32_t val) {
        const uint32_t kind = addr >> 16;
        if (kind != kKindRail && kind != kKindBus) return;   // not the regulators and clocks
        uint32_t i = 0u;
        while (i < count && v[i].addr != addr) ++i;
        if (i >= kCap) return;
        v[i] = {addr, val};
        if (i == count) count = i + 1u;
    }
};

struct Table {
    struct Vote { uint32_t addr, sleep, wake; };
    static constexpr uint32_t kCap = 32u;   // two command sets of 16 for each direction
    Vote v[kCap];
    uint32_t count;

    int add(uint32_t addr, uint32_t sleep, uint32_t wake) {   // the place in the table, or -28 when it is full
        uint32_t i = 0u;
        while (i < count && v[i].addr != addr) ++i;
        if (i >= kCap) return -28;
        v[i] = {addr, sleep, wake};
        if (i == count) count = i + 1u;
        return static_cast<int>(i);
    }
    // Every entry wakes with what was asked for last, where that is known. A bus node whose last word was "no vote" keeps the value of the
    // table: an unvoted SN4/MM1/IP0/CO0 after the wake ends in a crash.
    uint32_t wakeAsBefore(const Memory &m) {
        uint32_t known = 0u;
        for (uint32_t i = 0u; i < count; ++i) {
            for (uint32_t k = 0u; k < m.count; ++k) {
                if (m.v[k].addr != v[i].addr) continue;
                const bool bus = (v[i].addr >> 16) == kKindBus;
                if (bus && (m.v[k].val & kBcmValidBit) == 0u) continue;
                v[i].wake = bus ? m.v[k].val | kBcmCommitBit : m.v[k].val;
                ++known;
            }
        }
        return known;
    }
};

constexpr uint32_t kMsgWrite = 8u | 1u << 16, kMsgAnswer = 1u << 8;   // rpmh-rsc.c: CMD_MSGID_LEN, _WRITE, _RESP_REQ

template <class Io> void setsOff(Io &io, const QcomRscLayout &l, const TcsConfig &cfg) {
    for (uint32_t t = cfg.sleep_set; t < cfg.wake_set + cfg.sets_each; ++t) {
        io.wr(l.tcs_stride * t + l.cmd_enable, 0u);
    }
}

// Io: uint32_t rd(offset), void wr(offset, value), from the start of the TCS block. Returns how many votes were written, or -16 while a request
// is still under way: it keeps the controller up. The enables come last, so that no half-written set can be applied.
template <class Io> int setsWrite(Io &io, const QcomRscLayout &l, const TcsConfig &cfg, const Table &table) {
    if (table.count == 0u) return 0;
    for (uint32_t t = 0u; t < cfg.active_sets; ++t) {
        const uint32_t at = l.tcs_stride * t;
        if (io.rd(at + l.cmd_enable) != 0u && (io.rd(at + l.status) & 1u) == 0u) return -16;
    }
    setsOff(io, l, cfg);
    for (uint32_t t = cfg.sleep_set; t < cfg.wake_set + cfg.sets_each; ++t) {
        io.wr(l.tcs_stride * t + l.wait_for_cmpl, 0u);
    }
    for (uint32_t i = 0u; i < table.count; ++i) {
        for (uint32_t wake = 0u; wake < 2u; ++wake) {
            const uint32_t set = (wake ? cfg.wake_set : cfg.sleep_set) + i / cfg.per_set;
            const uint32_t cmd = l.tcs_stride * set + l.cmd_stride * (i % cfg.per_set);
            io.wr(cmd + l.cmd_msgid, kMsgWrite | (wake ? kMsgAnswer : 0u));
            io.wr(cmd + l.cmd_addr, table.v[i].addr);
            io.wr(cmd + l.cmd_data, wake ? table.v[i].wake : table.v[i].sleep);
        }
    }
    for (uint32_t t = 0u; t < cfg.sets_each; ++t) {
        const uint32_t have = table.count > cfg.per_set * t ? table.count - cfg.per_set * t : 0u;
        const uint32_t mask = have >= cfg.per_set ? 0xffffu : (1u << have) - 1u;
        // Every wake command has to be done before the next one and before the processor runs: without this the registers behind the
        // configuration network were read while it was still off, which ends in a reset of the SoC.
        io.wr(l.tcs_stride * (cfg.wake_set + t) + l.wait_for_cmpl, mask);
        io.wr(l.tcs_stride * (cfg.sleep_set + t) + l.cmd_enable, mask);
        io.wr(l.tcs_stride * (cfg.wake_set + t) + l.cmd_enable, mask);
    }
    return static_cast<int>(table.count);
}

} // namespace sheng_votes
