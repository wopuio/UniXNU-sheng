// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's unified RPMh sleep/wake cache (SM8550, apps RSC DRV-2 at 0x17a20000).
//
// Adapted from onepluspad-2pro-macos's sm8750_rpmh.h cache/bcm-voter model to sheng's cmd-db based
// ShengSleepRpmh.cpp. Unlike the original fixed resource list, every BCM and rail of the live cmd-db is
// represented so that:
//   - non-keepalive SLV_BCM entries enter the SLEEP set at 0 (Linux bcm-voter.c's SLEEP bucket), instead
//     of being left out and keeping NoC/CX/DDR awake with a boot-chain vote;
//   - completed ACTIVE TCS transfers left by the boot chain (CMD_ENABLE cleared, ADDR/DATA still standing)
//     are harvested once at init as that BCM's awake value, with 0 asleep;
//   - HLOS BCMs nobody has voted for are withdrawn in SLEEP (and stay 0 in WAKE until a driver votes);
//   - a rail's proxy votes (ADSP/USB/PHY startup) are kept as separate voter slots and raise every active
//     write, level 0 withdrawing them (Linux rpmhpd aggregation);
//   - xo.lvl is restored on every wake as Linux clk_rpmh does;
//   - mmcx.lvl stays out of the sleep rail table until display cold-save/restore is ported.
//
// Pure C++17 logic, zero kernel dependency: host-tested by package/tests/sheng_rpmh_cache_host.cpp.
#pragma once
#include <stdint.h>
#include <string.h>
#include "QcomRpmh.h"
#include "ShengSleepVotes.h"

namespace sheng_rpmh {

constexpr uint32_t kSlvArc = 3u, kSlvBcm = 5u;
constexpr uint32_t kBcmCommit = QCOM_RPMH_BCM_COMMIT, kBcmValid = QCOM_RPMH_BCM_VALID;
constexpr uint32_t kBcmSleepZero = 0u;               // BCM_TCS_CMD(0, 0, 0, 0), bcm-voter.c
constexpr uint32_t kVoteNone = QCOM_RPMH_VOTE_NONE;  // ARC "no vote" / withdrawn BCM
constexpr uint32_t kMaxEntries = 128u, kMaxProxies = 8u, kMaxBootWords = 64u;

struct Proxy {
    uint32_t voter, addr, level;
};

struct Entry {
    uint32_t addr;
    uint8_t slv;
    char name[9];
    uint32_t sleep_val, wake_val;
    bool has_wake;
    bool keepalive;
    bool bcm_withdraw;
    bool boot_word;
    bool adsp_proxy;
    bool preserved;   // mmcx.lvl: stays powered through sleep (no display cold-save)
};

struct Cache {
    Entry e[kMaxEntries];
    uint32_t count = 0u;
    Proxy proxies[kMaxProxies];
    uint32_t boot_words = 0u, withdrawn_bcms = 0u, live_bcms = 0u, live_arcs = 0u;
    uint32_t xo_restores = 0u;
};

static inline bool nameEquals(const uint8_t id[8], const char *name)
{
    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint8_t c = static_cast<uint8_t>(name[i]);
        if (id[i] != c) return false;
        if (c == 0u) return true;
    }
    return name[8] == '\0';
}

static inline void nameCopy(char dst[9], const uint8_t id[8])
{
    uint32_t i = 0u;
    for (; i < 8u && id[i] != 0u; ++i) dst[i] = static_cast<char>(id[i]);
    dst[i] = '\0';
}

// HLOS BCMs of Linux drivers/interconnect/qcom/sm8550.c (every qcom_icc_bcm on APPS DRV-2). An unused
// one is 0 asleep and 0 awake, as icc_sync_state leaves it; a boot-chain or driver word names its awake value.
static inline bool isHlosBcm(const uint8_t id[8])
{
    static const char *const bcms[] = {
        "ACV", "CE0", "CN0", "CN1", "CO0", "LP0", "MC0", "MM0", "MM1", "QUP0", "QUP1", "QUP2",
        "SH0", "SH1", "SN0", "SN1", "SN2", "SN3", "SN7",
    };
    for (uint32_t i = 0u; i < sizeof(bcms) / sizeof(bcms[0]); ++i)
        if (nameEquals(id, bcms[i])) return true;
    return false;
}

// BCMs that keep a wake vote to hold critical infrastructure up (Linux bcm-voter keepalive list).
// Their SLEEP value is still 0; only WAKE differs from an unused HLOS BCM.
static inline bool isKeepaliveBcm(const uint8_t id[8])
{
    // Linux drivers/interconnect/qcom/sm8550.c (.keepalive = true); matches op2pro's sm8750 keepalive list.
    static const char *const bcms[] = {"CN0", "MC0", "QUP0", "QUP1", "QUP2", "SH0", "SN0"};
    for (uint32_t i = 0u; i < sizeof(bcms) / sizeof(bcms[0]); ++i)
        if (nameEquals(id, bcms[i])) return true;
    return false;
}

// Rails whose collapse is allowed in SS3. MMCX is deliberately absent: the display pipeline has no
// cold-save/restore on sheng yet, so mmcx.lvl must stay powered.
static inline bool isSleepRail(const uint8_t id[8])
{
    static const char *const rails[] = {
        "xo.lvl", "mx.lvl", "mxc.lvl", "cx.lvl", "lcx.lvl", "lmx.lvl", "C1A_E0", "C8A_E0", "C11A_E0",
    };
    for (uint32_t i = 0u; i < sizeof(rails) / sizeof(rails[0]); ++i)
        if (nameEquals(id, rails[i])) return true;
    return false;
}

static inline bool isPreservedRail(const uint8_t id[8]) { return nameEquals(id, "mmcx.lvl"); }
static inline bool isAdspProxyRail(const uint8_t id[8]) { return nameEquals(id, "lcx.lvl") || nameEquals(id, "lmx.lvl"); }
static inline bool isXoRail(const uint8_t id[8]) { return nameEquals(id, "xo.lvl"); }

static inline Entry *findByAddr(Cache &c, uint32_t addr)
{
    for (uint32_t i = 0u; i < c.count; ++i)
        if (c.e[i].addr == addr) return &c.e[i];
    return nullptr;
}

static inline Entry *findByName(Cache &c, const char *name)
{
    for (uint32_t i = 0u; i < c.count; ++i)
        if (strcmp(c.e[i].name, name) == 0) return &c.e[i];
    return nullptr;
}

static inline const Entry *findByName(const Cache &c, const char *name)
{
    for (uint32_t i = 0u; i < c.count; ++i)
        if (strcmp(c.e[i].name, name) == 0) return &c.e[i];
    return nullptr;
}

// Seed the cache from the live cmd-db. Every HLOS BCM sleeps at 0 (SLEEP bucket withdrawn); a keepalive
// BCM wakes at 1; an unused HLOS BCM wakes at 0. Rails sleep at 0 and wait for a confirmed wake value.
static inline uint32_t seed(Cache &c, const QcomRpmhEntry *db, uint32_t n)
{
    c = Cache();
    for (uint32_t i = 0u; i < n && c.count < kMaxEntries; ++i) {
        const QcomRpmhEntry &r = db[i];
        if (!r.address || (r.slave_id != kSlvBcm && r.slave_id != kSlvArc)) continue;
        Entry *e = &c.e[c.count++];
        memset(e, 0, sizeof(*e));
        e->addr = r.address;
        e->slv = static_cast<uint8_t>(r.slave_id);
        nameCopy(e->name, r.id);
        if (e->slv == kSlvBcm) {
            if (isHlosBcm(r.id) || isKeepaliveBcm(r.id)) {
                e->bcm_withdraw = true;
                e->sleep_val = kBcmSleepZero;
                e->keepalive = isKeepaliveBcm(r.id);
                e->has_wake = e->keepalive;
                e->wake_val = e->keepalive ? (kBcmValid | kBcmCommit | 1u) : 0u;
                ++c.withdrawn_bcms;
            }
        } else {
            if (isPreservedRail(r.id)) {
                e->preserved = true;
            } else if (isSleepRail(r.id)) {
                e->sleep_val = 0u;
                e->adsp_proxy = isAdspProxyRail(r.id);
            }
        }
    }
    return c.count;
}

// A word the boot chain left in an ACTIVE TCS: CMD_ENABLE is cleared when the transfer completes, but
// ADDR/DATA stay and RPMh keeps the DRV's last vote. Take non-keepalive BCM words as their awake value
// with 0 asleep; ARC and keepalive words are left to the active-vote path.
static inline bool seedBootWord(Cache &c, uint32_t addr, uint32_t data)
{
    Entry *e = findByAddr(c, addr);
    if (!e || e->slv != kSlvBcm || e->keepalive || !e->bcm_withdraw) return false;
    e->wake_val = data & ~kBcmCommit;
    e->has_wake = true;
    e->boot_word = true;
    ++c.boot_words;
    return true;
}

// Record this kernel's own active TCS vote. Non-keepalive BCMs always sleep at 0; rails keep their
// confirmed awake level. Returns true when the entry changed.
static inline bool updateActiveVote(Cache &c, uint32_t addr, uint32_t data)
{
    Entry *e = findByAddr(c, addr);
    if (!e || e->preserved) return false;
    const uint32_t before = e->wake_val;
    const bool had = e->has_wake;
    if (e->slv == kSlvBcm) {
        e->sleep_val = kBcmSleepZero;
        if (!e->keepalive) {
            e->wake_val = data & ~kBcmCommit;
            e->has_wake = true;
        }
    } else if (e->sleep_val == 0u && !e->has_wake) {
        e->wake_val = data;
        e->has_wake = true;
    }
    return !had || before != e->wake_val;
}

// A proxy vote on a rail (ADSP/USB/PHY), one slot per (voter, addr). Level 0 withdraws that voter.
static inline bool setProxy(Cache &c, uint32_t voter, uint32_t addr, uint32_t level)
{
    if (!voter || !addr) return false;
    Proxy *free_slot = nullptr;
    for (uint32_t i = 0u; i < kMaxProxies; ++i) {
        Proxy &p = c.proxies[i];
        if (!p.level) {
            if (!free_slot) free_slot = &p;
        } else if (p.voter == voter && p.addr == addr) {
            p.level = level;
            return true;
        }
    }
    if (level == 0u) return true;   // withdrawing a voter we never had is a no-op
    if (!free_slot) return false;
    *free_slot = {voter, addr, level};
    return true;
}

// What goes out for an ARC active write: the HLOS's own vote raised by every live proxy on the same rail.
static inline uint32_t raisedLevel(const Cache &c, uint32_t addr, uint32_t own)
{
    for (uint32_t i = 0u; i < kMaxProxies; ++i)
        if (c.proxies[i].addr == addr && c.proxies[i].level > own) own = c.proxies[i].level;
    return own;
}

// The xo.lvl wake restore that Linux clk_rpmh sends on every wake (active TCS, not the sleep/wake cache).
static inline uint32_t xoWakeRestore(const Cache &c)
{
    const Entry *e = findByName(c, "xo.lvl");
    if (!e || e->preserved) return 0u;
    return e->has_wake ? e->wake_val : 0u;
}

// Pick the sleep/wake table, in priority order, within the controller's TCS slot capacity.
// Only entries with a confirmed wake value (or a withdrawn HLOS BCM) are written.
static inline uint32_t buildPlan(const Cache &c, sheng_votes::Table &out, uint32_t cap)
{
    out = sheng_votes::Table();
    if (cap > sheng_votes::Table::kCap) cap = sheng_votes::Table::kCap;
    // Pass 0: boot-chain/discovered rails and BCMs with a known awake value. Pass 1: withdrawn unused BCMs.
    for (uint32_t pass = 0u; pass < 2u && out.count < cap; ++pass) {
        for (uint32_t i = 0u; i < c.count && out.count < cap; ++i) {
            const Entry &e = c.e[i];
            if (e.preserved) continue;
            const bool known = e.has_wake && (e.boot_word || e.slv == kSlvArc);
            if (pass == 0u ? !known : (known || !e.bcm_withdraw)) continue;
            const uint32_t wake = e.slv == kSlvBcm ? (e.wake_val | kBcmCommit) : e.wake_val;
            if (out.add(e.addr, e.sleep_val, wake) < 0) break;
        }
    }
    return out.count;
}

}  // namespace sheng_rpmh
