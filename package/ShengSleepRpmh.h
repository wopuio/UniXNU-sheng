// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng's RPMh sleep/wake TCS interface (ShengSleepRpmh.cpp).
#ifndef SHENG_SLEEP_RPMH_H
#define SHENG_SLEEP_RPMH_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int  sheng_rpmh_sleep_init(void);
int  sheng_rpmh_sleep_votes_prepare(void);
int  sheng_rpmh_sleep_votes_write(void);
void sheng_rpmh_sleep_votes_drop(void);
int  sheng_rpmh_sleep_vote_count(void);
void sheng_rpmh_next_wake(uint64_t ticks);
/* Per-(voter, rail) proxy vote on an ARC (ADSP/USB/PHY startup); level 0 withdraws it. */
int  sheng_rpmh_proxy_arc(uint32_t voter, uint32_t addr, uint32_t level);
void sheng_rpmh_sleep_format_status(char *buf, size_t cap);
#ifdef __cplusplus
}
#endif
#endif
