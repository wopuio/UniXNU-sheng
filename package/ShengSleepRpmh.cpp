// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's RPMh sleep/wake TCS binding: the hardware half of ShengSleepVotes.h.
//
// All addresses are the board's own, already used by CpuFreqProbe.cpp / AdspProbe.cpp / VideoProbe.cpp:
//   apps RSC DRV 2 at 0x17a20000, TCS block at +0xd00, cmd-db at 0x81c60000 (128 KiB).
// Nothing is hard-coded from another SoC: every resource address is looked up in the live cmd-db, and the wake value of every
// vote is the AP's last active vote read back from the RSC TCS registers (the same rule as OPPO's wakeAsBefore()). A resource
// whose wake value cannot be confirmed is left out, so a sleep can never drop a rail that might not come back.
//
// Entry points (all called by ShengSleep.cpp on the boot core with interrupts masked):
//   sheng_rpmh_sleep_init()             map cmd-db/RSC, read layout and optional boot-arg overrides
//   sheng_rpmh_sleep_votes_prepare()    build the sleep/wake table from the live cmd-db and active TCS votes
//   sheng_rpmh_sleep_votes_write()      write the sleep/wake sets (returns the number of votes, <= 0 on refusal)
//   sheng_rpmh_sleep_votes_drop()       disable the sleep/wake sets on wake
//   sheng_rpmh_sleep_vote_count()       how many votes the last prepare() built
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <stdio.h>
#include <string.h>
#include "QcomRpmh.h"
#include "ShengSleepVotes.h"

extern "C" {
#include "ShengSleepRpmh.h"
}

namespace {

constexpr uint64_t kCmdDbBase = 0x81c60000ULL, kCmdDbSize = 0x20000ULL;   // CpuFreqProbe.cpp:117
constexpr uint64_t kRscBase = 0x17a20000ULL, kRscSize = 0x10000ULL;       // CpuFreqProbe.cpp:114
constexpr uint32_t kRscTcsOffset = 0xd00u;                                // CpuFreqProbe.cpp:115
constexpr unsigned kActiveTcsMax = 3u;                                    // CpuFreqProbe.cpp:116 uses TCS 2

// Resources that decide whether the SoC reaches its deepest state. The bus nodes keep a wake vote (kVoteNone means "no vote"
// only while asleep); rails go to 0 while asleep and come back to their last active level on wake.
// OPPO's note applies here too: mmcx.lvl and cx.lvl are the two that decide -- but only after the display is cold-saved.
// sheng has not ported Opd2515DispCold.cpp yet: collapsing MMCX wipes the DPU/LM0/LM1 blend stages and panel state, and a
// wake would leave the display dead or hang on first access. So mmcx.lvl is deliberately EXCLUDED from the sleep rail table
// (MMCX stays powered through sleep); re-add it only once display cold-save/restore is in place and verified on hardware.
constexpr const char *kBusResources[] = {
    "MC0", "SH0", "MM0", "SN0", "SN2", "SN3", "SN4", "SN5", "SN1", "MM1", "IP0", "CO0",
    "QUP0", "QUP1", "QUP2", "QUP3", "CN0", "CN1", "SH1", "ACV"
};
constexpr const char *kRailResources[] = {
    "xo.lvl", "mx.lvl", "mxc.lvl", "cx.lvl", "lcx.lvl", "lmx.lvl",
    "C1A_E0", "C8A_E0", "C11A_E0"
};

uint8_t *gDb = nullptr;
uintptr_t gRsc = 0;
QcomRscLayout gLayout = {};
sheng_votes::TcsConfig gTcs = sheng_votes::kDefaultTcs;
sheng_votes::Memory gMemory;
sheng_votes::Table gTable;
int gReady = 0;
int gVoteCount = -1;
uint32_t gLastWakeTicksLo = 0, gLastWakeTicksHi = 0;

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

// Read back the last active vote programmed into each of the AP's active TCSs. An active command is MSGID_WRITE_RESPONSE with
// a 32-bit address in cmd_addr and the vote in cmd_data; the RSC keeps the registers after the request completes.
void collectActiveVotes() {
    gMemory = sheng_votes::Memory();
    for (unsigned t = 0u; t < kActiveTcsMax; ++t) {
        if (t >= gTcs.active_sets) break;
        const uint32_t base = gLayout.tcs_stride * t;
        if (rd32(gRsc + kRscTcsOffset, base + gLayout.cmd_enable) == 0u) continue;
        unsigned count = 0u;
        for (unsigned c = 0u; c < 4u; ++c) {
            const uint32_t cmd = base + gLayout.cmd_stride * c;
            if (rd32(gRsc + kRscTcsOffset, cmd + gLayout.cmd_msgid) == 0u) break;
            const uint32_t addr = rd32(gRsc + kRscTcsOffset, cmd + gLayout.cmd_addr);
            const uint32_t val = rd32(gRsc + kRscTcsOffset, cmd + gLayout.cmd_data);
            if ((addr >> 16) == sheng_votes::kKindRail || (addr >> 16) == sheng_votes::kKindBus) {
                gMemory.note(addr, val);
            }
            ++count;
        }
        (void)count;
    }
    gMemory.boot = gMemory.count;
}

bool resourceAddress(const char *name, uint32_t *addr) {
    QcomRpmhResource r = {};
    if (qcom_cmd_db_find(gDb, kCmdDbSize, name, &r) != QcomRpmhOk || !r.address) return false;
    *addr = r.address;
    return true;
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
    gReady = 1;
    IOLog("sheng sleep: rpmh ready (cmd-db %llx, rsc drv %x, sleep tcs %u/%u wake tcs %u/%u)\n",
          (unsigned long long)kCmdDbBase, rd32(gRsc, 0), gTcs.sleep_set, gTcs.sleep_set + gTcs.sets_each - 1u,
          gTcs.wake_set, gTcs.wake_set + gTcs.sets_each - 1u);
    return 0;
}

extern "C" int sheng_rpmh_sleep_votes_prepare(void) {
    if (!gReady) return -1;
    collectActiveVotes();
    gTable = sheng_votes::Table();
    // Bus nodes: asleep at kVoteNone (0x40000000); wake to the last active vote if known.
    for (const char *name : kBusResources) {
        uint32_t addr = 0;
        if (!resourceAddress(name, &addr)) continue;
        if (gTable.add(addr, QCOM_RPMH_VOTE_NONE, QCOM_RPMH_VOTE_NONE) < 0) return -2;
    }
    // Rails: asleep at 0 (colapsed); wake to the last active vote if known.
    for (const char *name : kRailResources) {
        uint32_t addr = 0;
        if (!resourceAddress(name, &addr)) continue;
        if (gTable.add(addr, 0u, 0u) < 0) return -3;
    }
    const uint32_t known = gTable.wakeAsBefore(gMemory);
    if (known == 0u) {   // nothing can be restored safely: do not sleep on the rails at all
        gTable = sheng_votes::Table();
        gVoteCount = 0;
        return -4;
    }
    // Keep only votes with a confirmed wake value.
    sheng_votes::Table safe = {};
    for (uint32_t i = 0u; i < gTable.count; ++i) {
        const auto &v = gTable.v[i];
        const bool bus = (v.addr >> 16) == sheng_votes::kKindBus;
        bool has = false;
        for (uint32_t k = 0u; k < gMemory.count; ++k) {
            if (gMemory.v[k].addr == v.addr && (!bus || (gMemory.v[k].val & sheng_votes::kBcmValidBit) != 0u)) {
                has = true;
                break;
            }
        }
        if (has) (void)safe.add(v.addr, v.sleep, v.wake);
    }
    gTable = safe;
    gVoteCount = static_cast<int>(gTable.count);
    return gVoteCount;
}

extern "C" int sheng_rpmh_sleep_votes_write(void) {
    if (!gReady || gVoteCount <= 0) return 0;
    Io io = {gRsc + kRscTcsOffset};
    const int rc = sheng_votes::setsWrite(io, gLayout, gTcs, gTable);
    barrier();
    if (rc > 0) IOLog("sheng sleep: %d rpmh sleep/wake votes written\n", rc);
    return rc;
}

extern "C" void sheng_rpmh_sleep_votes_drop(void) {
    if (!gReady) return;
    Io io = {gRsc + kRscTcsOffset};
    sheng_votes::setsOff(io, gLayout, gTcs);
    barrier();
    gVoteCount = -1;
}

extern "C" int sheng_rpmh_sleep_vote_count(void) {return gVoteCount;}

extern "C" void sheng_rpmh_next_wake(uint64_t ticks) {
    gLastWakeTicksLo = static_cast<uint32_t>(ticks);
    gLastWakeTicksHi = static_cast<uint32_t>(ticks >> 32);
}

extern "C" void sheng_rpmh_sleep_format_status(char *buf, size_t cap) {
    snprintf(buf, cap, "ready=%d votes=%d tcs=%u/%u wake=%u/%u next_wake=%u%08x",
             gReady, gVoteCount, gTcs.sleep_set, gTcs.sleep_set + gTcs.sets_each - 1u,
             gTcs.wake_set, gTcs.wake_set + gTcs.sets_each - 1u, gLastWakeTicksHi, gLastWakeTicksLo);
}
