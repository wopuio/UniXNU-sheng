/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Xiaomi Pad 6S Pro (sheng, SM8550): the storage controller during a platform sleep.
//
// In a deep sleep the bus votes go and the main rail (CX) sinks. The UFS clocks kept running at full speed then, and in one of the
// sleeps the controller lost its link: no disk any more, the whole system stood still after the wake. So the link hibernates and the clocks
// stop first (ShengUfsParkProto.h). The link, its gear and the registers stay as the boot firmware made them, the power domain is not touched.
//
// park and unpark run on the boot core with interrupts masked and every other core off: polling only, no locks, no prints.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "ShengPowerBus.h"
#include "ShengUfsPark.h"
#include "ShengUfsParkProto.h"

namespace {

constexpr uint64_t kHcPhys = 0x01d84000ULL, kGccPhys = 0x00177000ULL;

volatile uint8_t *gHc, *gGcc;
void (*gBeforeWake)(void);
sheng_ufs_park_proto::State gState;

uint32_t rd(volatile uint8_t *b, uint32_t off) {
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(b + off) : "memory");
    return v;
}
void wr(volatile uint8_t *b, uint32_t off, uint32_t v) {
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(b + off) : "memory");
}
struct Io {
    uint32_t hc(uint32_t off) { return rd(gHc, off); }
    void hc(uint32_t off, uint32_t v) { wr(gHc, off, v); }
    uint32_t gcc(uint32_t off) { return rd(gGcc, off); }
    void gcc(uint32_t off, uint32_t v) { wr(gGcc, off, v); }
    uint64_t us() {   // the counter runs at 19.2 MHz
        uint64_t t = 0;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
        return t * 5u / 96u;
    }
    void waitUs(uint32_t n) { const uint64_t t0 = us(); while (us() - t0 <= n) {} }
    void beforeWake() { if (gBeforeWake) gBeforeWake(); }
};
volatile uint8_t *mapDevice(uint64_t phys, uint32_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    IOMemoryMap *map = mem ? mem->map(static_cast<IOOptionBits>(kIOMapAnywhere) | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    return map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;   // kept for good
}

} // namespace

extern "C" int sheng_ufs_park_init(void) {
    if (!gHc) gHc = mapDevice(kHcPhys, 0x3000u);
    if (!gGcc) gGcc = mapDevice(kGccPhys, 0x1000u);
    if (!gHc || !gGcc) return -1;
    // P2-7: UFS Auto-Hibern8 after 150 ms idle (same as Linux / op2pro), when the controller advertises
    // CAP.AHIT (bit 23). park()/unpark() save and restore AHIT across the sleep link hibernation.
    if (rd(gHc, 0x00u) & SHENG_UFS_CAP_AUTOH8_BIT)
        wr(gHc, sheng_ufs_park_proto::kAhit, sheng_ufs_ahit_encode_ms(150u));
    return 0;
}

extern "C" void sheng_ufs_park_before_wake(void (*fn)(void)) { gBeforeWake = fn; }

extern "C" uint32_t sheng_ufs_link(void) { return !gHc ? ~0u : gState.parked ? 0u : rd(gHc, sheng_ufs_park_proto::kHcs); }

extern "C" int sheng_ufs_park(uint32_t groups) {
    Io io;
    return gHc && gGcc ? sheng_ufs_park_proto::park(io, gState, groups) : -10;
}

extern "C" int sheng_ufs_unpark(void) {
    Io io;
    return sheng_ufs_park_proto::unpark(io, gState);
}

// SM8550 register basis (verified against Linux v6.6 sm8550.dtsi, gcc-sm8550.c, ufs-qcom.c, ufshci.h):
//   UFS HC 0x01d84000 (0x3000) -- ufs_mem_hc@1d84000 in sm8550.dtsi.
//   GCC UFS window 0x00177000 (0x1000) = GCC base 0x00100000 + 0x00077000, covered by gcc@100000 (0x1f4200).
//   CBCR/mux offsets in ShengUfsParkProto.h::kBranches are relative to this window (0x77000 + off in gcc-sm8550.c).
// They differ from OPPO Pad Mini (SM8845P / gcc-alor.c): SM8550's AHB clock is 0x024, while 0x028 is
// gcc_ufs_phy_tx_symbol_0_clk, so the offsets were corrected and sheng_ufs_park_host.cpp models them.
// A live-DTB / hardware check of the UFS clock names is still wise before enabling kShengUfsParkLanes/Axi/Aggre.
