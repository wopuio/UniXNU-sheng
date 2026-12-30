// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's RPMh sleep/wake TCS binding: the hardware half of ShengSleepVotes.h and ShengSleepRpmhCache.h.
//
// All addresses are the board's own, already used by CpuFreqProbe.cpp / AdspProbe.cpp / VideoProbe.cpp:
//   apps RSC DRV 2 at 0x17a20000, TCS block at +0xd00, cmd-db at 0x81c60000 (128 KiB).
// Nothing is hard-coded from another SoC: every resource comes from the live cmd-db, and BCM boot-chain
// residue is harvested from the ACTIVE TCSes before this kernel's first transfer (matching Linux
// icc_sync_state / bcm-voter.c and onepluspad-2pro-macos's boot-chain BCM withdrawal).
//
// Entry points (all called by ShengSleep.cpp on the boot core with interrupts masked):
//   sheng_rpmh_sleep_init()             map cmd-db/RSC, seed the unified cache, harvest boot votes
//   sheng_rpmh_sleep_votes_prepare()    refresh the cache from active TCSes and build the sleep/wake table
//   sheng_rpmh_sleep_votes_write()      write the sleep/wake sets (returns the number of votes, <= 0 on refusal)
//   sheng_rpmh_sleep_votes_drop()       disable the sleep/wake sets on wake, restore xo.lvl (clk_rpmh)
//   sheng_rpmh_sleep_vote_count()       how many votes the last prepare() built
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <stdio.h>
#include <string.h>
#include "QcomRpmh.h"
#include "ShengSleepRpmhCache.h"

extern "C" {
#include "ShengSleepRpmh.h"
}

namespace {

constexpr uint64_t kCmdDbBase = 0x81c60000ULL, kCmdDbSize = 0x20000ULL;   // CpuFreqProbe.cpp:117
constexpr uint64_t kRscBase = 0x17a20000ULL, kRscSize = 0x10000ULL;       // CpuFreqProbe.cpp:114
constexpr uint32_t kRscTcsOffset = 0xd00u;                                // CpuFreqProbe.cpp:115
constexpr unsigned kActiveTcsMax = 3u;                                    // CpuFreqProbe.cpp:116 uses TCS 2
constexpr uint32_t kMaxCmdDbEntries = 256u;

uint8_t *gDb = nullptr;
uintptr_t gRsc = 0;
QcomRscLayout gLayout = {};
sheng_votes::TcsConfig gTcs = sheng_votes::kDefaultTcs;
sheng_votes::Memory gMemory;
sheng_votes::Table gTable;
sheng_rpmh::Cache gCache;
int gReady = 0;
int gVoteCount = -1;
uint32_t gLastWakeTicksLo = 0, gLastWakeTicksHi = 0;
// TCS snapshot read back after the last write, for diagnostics (P2-8).
uint32_t gSnapSleep = 0u, gSnapWake = 0u, gSnapBootWords = 0u, gSnapWithdrawn = 0u;

inline uint32_t rd32(uintptr_t base, uint32_t off) {
    return *(volatile uint32_t *)(base + off);
}
inline void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(base + off) = val;
}
inline void barrier() {__asm__ volatile("dsb sy" ::: "memory");}

struct Io {
    uintptr_t base;
    uint32_t rd(uint32_t off) {return rd32(base, off);}
    void wr(uint32_t off, uint32_t val) {wr32(base, off, val);}
};

// Read the last word of every ACTIVE TCS command, including completed transfers whose CMD_ENABLE was cleared.
// RPMh keeps the DRV's last vote, so a completed boot-chain transfer is still in force while the CPUs sleep.
void collectActiveVotes() {
    gMemory = sheng_votes::Memory();
    for (unsigned t = 0u; t < kActiveTcsMax && t < gTcs.active_sets; ++t) {
        const uint32_t base = gLayout.tcs_stride * t;
        for (unsigned c = 0u; c < gTcs.per_set; ++c) {
            const uint32_t cmd = base + gLayout.cmd_stride * c;
            const uint32_t addr = rd32(gRsc + kRscTcsOffset, cmd + gLayout.cmd_addr);
            const uint32_t val = rd32(gRsc + kRscTcsOffset, cmd + gLayout.cmd_data);
            if (!addr) continue;
            const uint32_t kind = addr >> 16;
            if (kind != sheng_votes::kKindRail && kind != sheng_votes::kKindBus) continue;
            gMemory.note(addr, val);
            (void)sheng_rpmh::updateActiveVote(gCache, addr, val);
        }
    }
    gMemory.boot = gMemory.count;
}

// Harvest boot-chain BCM votes only, before this kernel writes its first active TCS command.
void harvestBootWords() {
    for (unsigned t = 0u; t < kActiveTcsMax && t < gTcs.active_sets; ++t) {
        const uint32_t base = gLayout.tcs_stride * t;
        for (unsigned c = 0u; c < gTcs.per_set; ++c) {
            const uint32_t cmd = base + gLayout.cmd_stride * c;
            const uint32_t addr = rd32(gRsc + kRscTcsOffset, cmd + gLayout.cmd_addr);
            const uint32_t val = rd32(gRsc + kRscTcsOffset, cmd + gLayout.cmd_data);
            if (addr && (addr >> 16) == sheng_rpmh::kSlvBcm) {
                (void)sheng_rpmh::seedBootWord(gCache, addr, val);
            }
        }
    }
    gSnapBootWords = gCache.boot_words;
    gSnapWithdrawn = gCache.withdrawn_bcms;
}

// Append a comma-separated list of cache entries satisfying pred, bounded so an XNU IOLog line never
// exceeds SERIAL_CONS_BUF_SIZE - 2 (254 bytes).
template <typename Pred> size_t appendNames(char *buf, size_t cap, size_t pos, Pred pred) {
    for (uint32_t i = 0u; i < gCache.count; ++i) {
        const sheng_rpmh::Entry &e = gCache.e[i];
        if (!pred(e)) continue;
        if (pos + strlen(e.name) + 3u >= cap) break;
        if (pos > 0u) buf[pos++] = ',', buf[pos++] = ' ';
        const size_t n = strlen(e.name);
        memcpy(buf + pos, e.name, n);
        pos += n;
    }
    buf[pos] = '\0';
    return pos;
}

// One active-only AMC transfer (used only by sheng_rpmh_sleep_votes_drop for xo.lvl after sleep/wake TCS off).
int activeWrite(uint32_t addr, uint32_t val) {
    uint32_t addresses[1] = {addr}, values[1] = {val};
    QcomRpmhWrite writes[12] = {};
    const unsigned n = qcom_rpmh_active_request(&gLayout, 0u, addresses, values, 1u, writes, 12u);
    if (!n) return -1;
    const uintptr_t tcs = gRsc + kRscTcsOffset;
    for (unsigned i = 0u; i < n; ++i) wr32(tcs, writes[i].offset, writes[i].value);
    uint64_t spins = 0;
    while ((rd32(tcs, gLayout.status) & 1u) == 0u && ++spins < 200000u) {}
    if ((rd32(tcs, gLayout.status) & 1u) == 0u) return -2;
    wr32(tcs, gLayout.irq_clear, 1u);
    wr32(tcs, gLayout.control, 0u);
    wr32(tcs, gLayout.cmd_enable, 0u);
    barrier();
    return 0;
}

void captureSnap() {
    gSnapSleep = 0u;
    gSnapWake = 0u;
    for (uint32_t t = gTcs.sleep_set; t < gTcs.wake_set + gTcs.sets_each; ++t) {
        const uint32_t on = rd32(gRsc + kRscTcsOffset, gLayout.tcs_stride * t + gLayout.cmd_enable);
        if (t < gTcs.wake_set) gSnapSleep += on ? 1u : 0u;
        else gSnapWake += on ? 1u : 0u;
    }
}
}  // namespace

extern "C" int sheng_rpmh_sleep_init(void) {
    if (gReady) return 0;
    gDb = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    IODeviceMemory *dbMem = IODeviceMemory::withRange(kCmdDbBase, kCmdDbSize);
    IOMemoryMap *dbMap = dbMem ? dbMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (dbMem) dbMem->release();
    if (!gDb || !dbMap || !dbMap->getVirtualAddress()) {
        if (dbMap) dbMap->release();
        if (gDb) {IOFreeData(gDb, kCmdDbSize); gDb = nullptr;}
        return -1;
    }
    // cmd-db is read through uncached MMIO words, exactly as AdspProbe.cpp / VideoProbe.cpp do.
    const volatile uint32_t *dbWords = reinterpret_cast<const volatile uint32_t *>(dbMap->getVirtualAddress());
    for (size_t i = 0u; i < kCmdDbSize / 4u; ++i) {
        const uint32_t w = dbWords[i];
        memcpy(gDb + i * 4u, &w, 4u);
    }
    dbMap->release();
    if (gDb[4] != 0xdb || gDb[5] != 0x30 || gDb[6] != 0x03 || gDb[7] != 0x0c) {   // QCOM_CMD_DB_MAGIC, little endian
        IOFreeData(gDb, kCmdDbSize);
        gDb = nullptr;
        return -2;
    }
    IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscBase, kRscSize);
    IOMemoryMap *rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (rscMem) rscMem->release();
    if (!rscMap) {
        IOFreeData(gDb, kCmdDbSize);
        gDb = nullptr;
        return -3;
    }
    gRsc = static_cast<uintptr_t>(rscMap->getVirtualAddress());
    gLayout = qcom_rsc_layout(rd32(gRsc, 0));
    unsigned sleepSet = 0, wakeSet = 0, setsEach = 0;
    if (PE_parse_boot_argn("sheng-sleep-tcs", &sleepSet, sizeof sleepSet) &&
        PE_parse_boot_argn("sheng-wake-tcs", &wakeSet, sizeof wakeSet) &&
        PE_parse_boot_argn("sheng-sleep-tcs-sets", &setsEach, sizeof setsEach)) {
        if (sleepSet < 8u && wakeSet < 8u && setsEach >= 1u && setsEach <= 2u && wakeSet >= sleepSet + setsEach) {
            gTcs.sleep_set = sleepSet;
            gTcs.wake_set = wakeSet;
            gTcs.sets_each = setsEach;
        }
    }
    static QcomRpmhEntry entries[kMaxCmdDbEntries];
    const int total = qcom_cmd_db_enumerate(gDb, kCmdDbSize, entries, kMaxCmdDbEntries);
    if (total <= 0) return -4;
    const uint32_t cached = sheng_rpmh::seed(gCache, entries,
                                             total > static_cast<int>(kMaxCmdDbEntries) ? kMaxCmdDbEntries : static_cast<uint32_t>(total));
    // Boot-chain harvest must happen before the first transfer of this kernel.
    harvestBootWords();
    gReady = 1;
    IOLog("sheng sleep: rpmh ready (cmd-db %llx, rsc drv %x, %u entries, sleep tcs %u/%u wake tcs %u/%u)\n",
          (unsigned long long)kCmdDbBase, rd32(gRsc, 0), cached, gTcs.sleep_set,
          gTcs.sleep_set + gTcs.sets_each - 1u, gTcs.wake_set, gTcs.wake_set + gTcs.sets_each - 1u);
    char line[254] = {0};
    size_t p = snprintf(line, sizeof line, "sheng sleep: rpmh boot bus votes (%u, 0 asleep, restored at wake): ",
                        gCache.boot_words);
    if (p < sizeof line - 1u) {
        appendNames(line, sizeof line, p, [](const sheng_rpmh::Entry &e) { return e.boot_word; });
        IOLog("%s\n", line);
    }
    p = snprintf(line, sizeof line, "sheng sleep: rpmh unused HLOS BCMs (%u, 0 asleep and awake): ",
                 gCache.withdrawn_bcms > gCache.boot_words ? gCache.withdrawn_bcms - gCache.boot_words : 0u);
    if (p < sizeof line - 1u) {
        appendNames(line, sizeof line, p, [](const sheng_rpmh::Entry &e) {
            return e.bcm_withdraw && !e.has_wake;
        });
        IOLog("%s\n", line);
    }
    return 0;
}

extern "C" int sheng_rpmh_sleep_votes_prepare(void) {
    if (!gReady) return -1;
    collectActiveVotes();
    const uint32_t cap = gTcs.sets_each * gTcs.per_set;
    const uint32_t n = sheng_rpmh::buildPlan(gCache, gTable, cap);
    // Refuse sleep when no rail has a confirmed wake value (nothing safe to collapse).
    bool hasRail = false;
    for (uint32_t i = 0u; i < gTable.count; ++i)
        if ((gTable.v[i].addr >> 16) == sheng_rpmh::kSlvArc) hasRail = true;
    if (!hasRail) {
        gTable = sheng_votes::Table();
        gVoteCount = 0;
        return -4;
    }
    gVoteCount = static_cast<int>(n);
    return gVoteCount;
}

extern "C" int sheng_rpmh_sleep_votes_write(void) {
    if (!gReady || gVoteCount <= 0) return 0;
    Io io = {gRsc + kRscTcsOffset};
    const int rc = sheng_votes::setsWrite(io, gLayout, gTcs, gTable);
    barrier();
    if (rc > 0) {
        captureSnap();
        IOLog("sheng sleep: %d rpmh sleep/wake votes written (boot=%u withdrawn=%u tcs=%u/%u)\n",
              rc, gSnapBootWords, gSnapWithdrawn, gSnapSleep, gSnapWake);
    }
    return rc;
}

extern "C" void sheng_rpmh_sleep_votes_drop(void) {
    if (!gReady) return;
    Io io = {gRsc + kRscTcsOffset};
    sheng_votes::setsOff(io, gLayout, gTcs);
    barrier();
    gVoteCount = -1;
    // Linux clk_rpmh votes xo.lvl on at every wake so PDC/RTC/SPMI stay supplied after CX collapse.
    const uint32_t xo = sheng_rpmh::xoWakeRestore(gCache);
    if (xo != 0u) {
        const sheng_rpmh::Entry *e = sheng_rpmh::findByName(gCache, "xo.lvl");
        if (e && activeWrite(e->addr, xo) == 0) ++gCache.xo_restores;
    }
}

extern "C" int sheng_rpmh_sleep_vote_count(void) {return gVoteCount;}
extern "C" void sheng_rpmh_next_wake(uint64_t ticks) {
    gLastWakeTicksLo = static_cast<uint32_t>(ticks);
    gLastWakeTicksHi = static_cast<uint32_t>(ticks >> 32);
}
extern "C" int sheng_rpmh_proxy_arc(uint32_t voter, uint32_t addr, uint32_t level) {
    if (!gReady) return -1;
    return sheng_rpmh::setProxy(gCache, voter, addr, level) ? 0 : -2;
}
extern "C" void sheng_rpmh_sleep_format_status(char *buf, size_t cap) {
    snprintf(buf, cap, "ready=%d votes=%d tcs=%u/%u wake=%u/%u boot=%u withdrawn=%u xo=%u snap=%u/%u next_wake=%u%08x",
             gReady, gVoteCount, gTcs.sleep_set, gTcs.sleep_set + gTcs.sets_each - 1u,
             gTcs.wake_set, gTcs.wake_set + gTcs.sets_each - 1u, gSnapBootWords, gSnapWithdrawn,
             gCache.xo_restores, gSnapSleep, gSnapWake, gLastWakeTicksHi, gLastWakeTicksLo);
}
