/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Xiaomi Pad 6S Pro (sheng, SM8550): the storage controller during a platform sleep, see ShengUfsPark.cpp.
#ifndef SHENG_UFS_PARK_H
#define SHENG_UFS_PARK_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum {   // what is stopped once the link hibernates
    kShengUfsParkUnipro = 1, kShengUfsParkLanes = 2, kShengUfsParkIce = 4, kShengUfsParkAxi = 8, kShengUfsParkAggre = 16, kShengUfsParkAhb = 32, kShengUfsParkPhyAux = 64, kShengUfsParkRefClk = 128,
    kShengUfsParkAll = 255,
};
int sheng_ufs_park_init(void);
int sheng_ufs_park(uint32_t groups);   // 0 = parked, otherwise the clocks run and the bus votes have to stay
int sheng_ufs_unpark(void);            // 0 = the link is back, 1 = was not parked, negative = the storage is gone
void sheng_ufs_park_before_wake(void (*fn)(void));   // the storage driver's own check, clocks on, link still asleep; nullptr = none
uint32_t sheng_ufs_link(void);         // host controller status, 0 while parked, ~0 = not mapped
#ifdef __cplusplus
}
#endif
#endif
