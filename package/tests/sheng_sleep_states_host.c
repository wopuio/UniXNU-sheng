// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of sheng's PSCI state-word parser (package/ShengSleep.h).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ShengSleep.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)

int main(void) {
    uint32_t s[SHENG_SLEEP_STATE_COUNT] = {};

    CHECK(sheng_sleep_parse_states("0,40000004", s) == 2);
    CHECK(s[0] == 0u && s[1] == SHENG_SLEEP_DEFAULT_PSCI_STATE && s[2] == 0u && s[3] == 0u);

    CHECK(sheng_sleep_parse_states("0,0x40000004,0x01000054,0x0200b354", s) == 4);
    CHECK(s[0] == 0u && s[1] == 0x40000004u && s[2] == 0x01000054u && s[3] == 0x0200b354u);

    CHECK(sheng_sleep_parse_states("40000004", s) == 1);
    CHECK(s[0] == 0x40000004u && s[1] == 0u);

    CHECK(sheng_sleep_parse_states("0,40000004,1000054", s) == 3);
    CHECK(s[2] == 0x01000054u && s[3] == 0u);

    CHECK(sheng_sleep_parse_states("", s) == -1);
    CHECK(sheng_sleep_parse_states(",40000004", s) == -1);
    CHECK(sheng_sleep_parse_states("0,40000004,", s) == -1);
    CHECK(sheng_sleep_parse_states("0,zzzz", s) == -1);
    CHECK(sheng_sleep_parse_states("0,40000004,1000054,200b354,30000000", s) == -1);
    CHECK(sheng_sleep_parse_states("fffffffffffffff", s) == -1);
    CHECK(sheng_sleep_parse_states(NULL, s) == -1);
    CHECK(sheng_sleep_parse_states("0,40000004", NULL) == -1);

    // The known-dangerous cluster state must never survive into a PSCI CPU_SUSPEND state table.
    CHECK(sheng_sleep_state_forbidden(SHENG_SLEEP_FORBIDDEN_CLUSTER) == 1);
    CHECK(sheng_sleep_state_forbidden(0x4100c344u) == 0);
    CHECK(sheng_sleep_state_forbidden(SHENG_SLEEP_DEFAULT_PSCI_STATE) == 0);
    CHECK(sheng_sleep_sanitize_states(NULL) == 0);
    CHECK(sheng_sleep_parse_states("0,40000004,41000044,200b354", s) == 4);
    CHECK(sheng_sleep_sanitize_states(s) == 1);
    CHECK(s[0] == 0u && s[1] == 0x40000004u && s[2] == 0u && s[3] == 0x0200b354u);
    CHECK(sheng_sleep_sanitize_states(s) == 0);
    CHECK(sheng_sleep_parse_states("0,41000044,41000044,41000044", s) == 4);
    CHECK(sheng_sleep_sanitize_states(s) == 3);
    CHECK(s[0] == 0u && s[1] == SHENG_SLEEP_DEFAULT_PSCI_STATE && s[2] == 0u && s[3] == 0u);
    CHECK(sheng_sleep_parse_states("0,40000004,4100c344,200b354", s) == 4);
    CHECK(sheng_sleep_sanitize_states(s) == 0);
    CHECK(s[2] == 0x4100c344u && s[3] == 0x0200b354u);

    printf("sheng sleep states host: %u checks PASS\n", checks);
    return 0;
}
