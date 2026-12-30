// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the unified RPMh sleep/wake cache (ShengSleepRpmhCache.h + QcomRpmh.c cmd-db enumeration).
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../ShengSleepRpmhCache.h"

extern "C" {
int qcom_cmd_db_enumerate(const uint8_t *db, size_t bytes, QcomRpmhEntry *out, unsigned capacity);
}

// A minimal valid cmd-db: 2 slave records (BCM + ARC), 24-byte entries, 2-byte padded aux level lists.
struct DbBuilder {
    struct Item { uint16_t slave; char id[8]; uint32_t addr; uint16_t levels[8]; uint16_t n; };
    uint8_t buf[1024] = {};
    Item items[16] = {};
    unsigned count[2] = {}, total = 0;
    void put16(size_t at, uint16_t v) { buf[at] = (uint8_t)v; buf[at + 1] = (uint8_t)(v >> 8); }
    void put32(size_t at, uint32_t v) { put16(at, (uint16_t)v); put16(at + 2, (uint16_t)(v >> 16)); }
    void add(uint16_t slave, const char *id, uint32_t addr, const uint16_t *levels, unsigned n)
    {
        Item &it = items[total++];
        it.slave = slave;
        memset(it.id, 0, sizeof it.id);
        memcpy(it.id, id, strnlen(id, 8));
        it.addr = addr;
        it.n = (uint16_t)n;
        for (unsigned i = 0u; i < n && i < 8u; ++i) it.levels[i] = levels[i];
        ++count[slave];
    }
    void finish()
    {
        put32(0, 1u);
        put32(4, QCOM_CMD_DB_MAGIC);
        size_t len[2] = {0u, 0u};
        for (unsigned i = 0u; i < total; ++i)
            len[items[i].slave] += (size_t)items[i].n * 2u + 2u;
        const size_t dataRel[2] = {24u * total, 24u * total + len[0]};   // relative to byte 144, after all entry headers
        for (unsigned s = 0u; s < 2u; ++s) {
            const size_t at = 8u + 16u * s;
            put16(at, (uint16_t)(s == 0u ? 5u : 3u));
            put16(at + 2, (uint16_t)(s == 0u ? 0u : 24u * count[0]));
            put16(at + 4, (uint16_t)dataRel[s]);
            put16(at + 6, (uint16_t)count[s]);
        }
        size_t cur[2] = {0u, 0u};
        for (unsigned s = 0u; s < 2u; ++s) {
            for (unsigned e = 0u; e < count[s]; ++e) {
                unsigned idx = s == 0u ? e : count[0] + e;
                const Item &it = items[idx];
                const size_t head = 144u + (s ? 24u * count[0] : 0u) + 24u * e;
                memcpy(buf + head, it.id, 8);
                put32(head + 16, it.addr);
                put16(head + 20, (uint16_t)(it.n * 2u + 2u));
                put16(head + 22, (uint16_t)cur[s]);
                const size_t aux = 144u + dataRel[s] + cur[s];
                for (unsigned i = 0u; i < it.n; ++i) put16(aux + i * 2u, it.levels[i]);
                cur[s] += (size_t)it.n * 2u + 2u;
            }
        }
    }
};

int main()
{
    DbBuilder db;
    const uint16_t rails[] = {0u, 100u, 200u, 300u};
    db.add(0, "CN1", 0x50000u, nullptr, 0u);
    db.add(0, "ACV", 0x50008u, nullptr, 0u);
    db.add(0, "SN2", 0x50010u, nullptr, 0u);
    db.add(0, "QUP2", 0x50018u, nullptr, 0u);
    db.add(1, "xo.lvl", 0x30000u, rails, 4u);
    db.add(1, "cx.lvl", 0x30010u, rails, 4u);
    db.add(1, "lcx.lvl", 0x30020u, rails, 4u);
    db.add(1, "mmcx.lvl", 0x30030u, rails, 4u);
    db.finish();

    QcomRpmhEntry entries[16] = {};
    const int found = qcom_cmd_db_enumerate(db.buf, sizeof db.buf, entries, 16u);
    assert(found == 8);
    assert(entries[0].slave_id == 5u && memcmp(entries[0].id, "CN1", 3) == 0);
    assert(entries[0].address == 0x50000u && entries[4].slave_id == 3u);
    assert(qcom_cmd_db_enumerate(db.buf, sizeof db.buf, entries, 2u) == 8);   // total, clamped to capacity
    assert(qcom_cmd_db_enumerate(db.buf, 10u, entries, 16u) == QcomRpmhNoDb);

    sheng_rpmh::Cache c;
    assert(sheng_rpmh::seed(c, entries, static_cast<uint32_t>(found)) == 8u);
    sheng_rpmh::Entry *cn1 = sheng_rpmh::findByName(c, "CN1");
    sheng_rpmh::Entry *acv = sheng_rpmh::findByName(c, "ACV");
    sheng_rpmh::Entry *sn2 = sheng_rpmh::findByName(c, "SN2");
    sheng_rpmh::Entry *qup2 = sheng_rpmh::findByName(c, "QUP2");
    sheng_rpmh::Entry *cx = sheng_rpmh::findByName(c, "cx.lvl");
    sheng_rpmh::Entry *lcx = sheng_rpmh::findByName(c, "lcx.lvl");
    sheng_rpmh::Entry *mmcx = sheng_rpmh::findByName(c, "mmcx.lvl");
    sheng_rpmh::Entry *xo = sheng_rpmh::findByName(c, "xo.lvl");
    assert(cn1 && acv && sn2 && qup2 && cx && lcx && mmcx && xo);
    assert(cn1->sleep_val == 0u && cn1->bcm_withdraw && !cn1->keepalive && !cn1->has_wake);
    // SM8550 keepalive list: CN0, MC0, QUP0, QUP1, QUP2, SH0, SN0 (ACV is NOT keepalive on SM8550).
    assert(acv->sleep_val == 0u && acv->bcm_withdraw && !acv->keepalive && !acv->has_wake);
    assert(qup2->keepalive && qup2->has_wake && sn2->bcm_withdraw && !sn2->keepalive);
    assert(cx->sleep_val == 0u && !cx->has_wake && !cx->preserved);
    assert(mmcx->preserved && !mmcx->has_wake);
    assert(lcx->adsp_proxy);

    // Boot chain left a completed transfer on CN1, SN2 and ACV; keepalive QUP2 is ignored.
    assert(sheng_rpmh::seedBootWord(c, 0x50000u, 0x60000123u));
    assert(sheng_rpmh::seedBootWord(c, 0x50010u, 0x60000456u));
    assert(sheng_rpmh::seedBootWord(c, 0x50008u, 0x60000001u));
    assert(!sheng_rpmh::seedBootWord(c, 0x50018u, 0x60000002u));
    assert(!sheng_rpmh::seedBootWord(c, 0x30010u, 7u));
    assert(c.boot_words == 3u && cn1->wake_val == (0x60000123u & ~sheng_rpmh::kBcmCommit) && sn2->wake_val == (0x60000456u & ~sheng_rpmh::kBcmCommit));
    assert(cn1->sleep_val == 0u && sn2->sleep_val == 0u);

    // A later active write must never put a non-keepalive BCM back into the SLEEP set.
    assert(sheng_rpmh::updateActiveVote(c, 0x50010u, 0x60000999u));
    assert(sn2->sleep_val == 0u && sn2->wake_val == (0x60000999u & ~sheng_rpmh::kBcmCommit));
    assert(sheng_rpmh::updateActiveVote(c, 0x30010u, 3u));
    assert(cx->has_wake && cx->wake_val == 3u && cx->sleep_val == 0u);
    assert(!sheng_rpmh::updateActiveVote(c, 0x30030u, 9u));   // mmcx.lvl untouched

    // Proxy votes from two voters on lcx.lvl: max wins, level 0 withdraws only that voter.
    assert(sheng_rpmh::setProxy(c, 1u, 0x30020u, 2u));
    assert(sheng_rpmh::setProxy(c, 2u, 0x30020u, 5u));
    assert(sheng_rpmh::raisedLevel(c, 0x30020u, 1u) == 5u);
    assert(sheng_rpmh::setProxy(c, 2u, 0x30020u, 0u));
    assert(sheng_rpmh::raisedLevel(c, 0x30020u, 1u) == 2u);
    assert(sheng_rpmh::setProxy(c, 1u, 0x30020u, 0u));
    assert(sheng_rpmh::raisedLevel(c, 0x30020u, 1u) == 1u);

    // Active votes for the rails before the plan (host/OSI handoff).
    assert(sheng_rpmh::updateActiveVote(c, 0x30000u, 1u));
    assert(sheng_rpmh::updateActiveVote(c, 0x30020u, 2u));

    // Plan: every known rail/BCM with a confirmed wake + withdrawn unused BCMs, never mmcx.lvl.
    sheng_votes::Table plan;
    const uint32_t n = sheng_rpmh::buildPlan(c, plan, 32u);
    assert(n == 7u);   // CN1, ACV, SN2, QUP2, xo.lvl, cx.lvl, lcx.lvl (no mmcx.lvl)
    bool sawMmcx = false, sawSn2 = false, sawCn1 = false, sawCx = false, sawAcv = false, sawQup2 = false;
    for (uint32_t i = 0u; i < plan.count; ++i) {
        assert(plan.v[i].addr != 0x30030u);
        if (plan.v[i].addr == 0x50010u) { sawSn2 = true; assert(plan.v[i].sleep == 0u && plan.v[i].wake == 0x60000999u); }
        if (plan.v[i].addr == 0x50000u) { sawCn1 = true; assert(plan.v[i].sleep == 0u && plan.v[i].wake == 0x60000123u); }
        if (plan.v[i].addr == 0x50008u) { sawAcv = true; assert(plan.v[i].sleep == 0u && plan.v[i].wake == 0x60000001u); }
        if (plan.v[i].addr == 0x50018u) { sawQup2 = true; assert(plan.v[i].sleep == 0u && (plan.v[i].wake & sheng_rpmh::kBcmValid) != 0u); }
        if (plan.v[i].addr == 0x30010u) { sawCx = true; assert(plan.v[i].sleep == 0u && plan.v[i].wake == 3u); }
        if (plan.v[i].addr == 0x30030u) sawMmcx = true;
    }
    assert(sawSn2 && sawCn1 && sawCx && sawAcv && sawQup2 && !sawMmcx);
    assert(sheng_rpmh::xoWakeRestore(c) == 1u);

    // Capacity is honored (TCS has two sets of 16 commands).
    sheng_votes::Table small;
    assert(sheng_rpmh::buildPlan(c, small, 4u) <= 4u);

    printf("sheng_rpmh_cache_host: ALL PASS (%u entries, %u votes)\n", found, n);
    return 0;
}
