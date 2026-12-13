/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include "transport/link_policy.h"
#include "test_assert.h"

static void test_wifi_security_whitelist(void)
{
    /* Allowed personal WPA2/WPA3 security types. */
    TEST_CHECK(e528h_wifi_security_type_allowed(E528H_WIFI_SEC_WPA2PSK));
    TEST_CHECK(e528h_wifi_security_type_allowed(E528H_WIFI_SEC_SAE));
    TEST_CHECK(e528h_wifi_security_type_allowed(E528H_WIFI_SEC_WPA3_WPA2_PSK_MIX));

    /* Rejected downgraded, open, WEP, legacy WPA, enterprise, or unknown modes. */
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_INVALID));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_OPEN));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_WEP));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_WEP_OPEN));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_WPAPSK));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_WPA2_WPA_PSK_MIX));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_WPA));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_WPA2));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_WPA3));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_OWE));
    TEST_CHECK(!e528h_wifi_security_type_allowed(E528H_WIFI_SEC_UNKNOWN));
    TEST_CHECK(!e528h_wifi_security_type_allowed(99));
}

static void test_sle_bond_preservation_policy(void)
{
    const e528h_sle_fail_stage_t stages[] = {
        E528H_SLE_FAIL_AUTH,
        E528H_SLE_FAIL_PAIR,
        E528H_SLE_FAIL_MTU,
        E528H_SLE_FAIL_DISCOVERY,
    };
    for (size_t i = 0U; i < sizeof(stages) / sizeof(stages[0]); i++) {
        TEST_CHECK(!e528h_sle_should_remove_bond(stages[i], true, false, 1U));
        TEST_CHECK(!e528h_sle_should_remove_bond(stages[i], true, true, 1U));
        TEST_CHECK(!e528h_sle_should_remove_bond(stages[i], false, false, 1U));
        TEST_CHECK(!e528h_sle_should_remove_bond(stages[i], false, true, 1U));
        TEST_CHECK(!e528h_sle_should_remove_bond(stages[i], true, false, 0U));
    }
}

int main(void)
{
    test_wifi_security_whitelist();
    test_sle_bond_preservation_policy();
    (void)printf("test_link_policy: PASS\n");
    return 0;
}
