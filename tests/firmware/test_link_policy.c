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

static void test_sle_adaptive_rate_policy(void)
{
    /* Symmetric PHY/pilot -> MCS mapping for both Host and Target. */
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_4M, E528H_SLE_PILOT_16_TO_1) == E528H_SLE_MCS_10);
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_4M, E528H_SLE_PILOT_8_TO_1) == E528H_SLE_MCS_06);
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_2M, E528H_SLE_PILOT_16_TO_1) == E528H_SLE_MCS_08);
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_2M, E528H_SLE_PILOT_8_TO_1) == E528H_SLE_MCS_06);
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_2M, E528H_SLE_PILOT_4_TO_1) == E528H_SLE_MCS_04);
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_1M, E528H_SLE_PILOT_16_TO_1) == E528H_SLE_MCS_04);

    e528h_sle_rate_ctrl_t ctrl;
    e528h_sle_rate_ctrl_reset(&ctrl);
    e528h_sle_rate_profile_t prof = {0};

    /* Near-field strong signal (-30 dBm, zero air gaps) stays permanently locked on Tier 0. */
    uint64_t t = 2000000ULL;
    for (int i = 0; i < 10; i++) {
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, -30, 100U, 0U, t, &prof));
        TEST_CHECK(ctrl.tier == 0U);
        t += 2000000ULL;
    }

    /* Through-wall (-90 dBm) steps down Tier 0 -> 1 -> 2 -> 3 with streak & 3 s cooldown. */
    e528h_sle_rate_ctrl_reset(&ctrl);
    t = 2000000ULL;
    TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, -90, 50U, 20U, t, &prof)); /* streak 1 */
    t += 2000000ULL;
    TEST_CHECK(e528h_sle_rate_ctrl_eval(&ctrl, -90, 50U, 20U, t, &prof)); /* streak 2 -> Tier 1 */
    TEST_CHECK(ctrl.tier == 1U && prof.phy == E528H_SLE_PHY_4M && prof.mcs == E528H_SLE_MCS_06 &&
               prof.pilot_density == E528H_SLE_PILOT_8_TO_1);

    /* Within 3 s cooldown, downshift must wait. */
    t += 1000000ULL;
    TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, -90, 50U, 20U, t, &prof));
    t += 1000000ULL;
    TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, -90, 50U, 20U, t, &prof)); /* 2 s < 3 s cooldown */
    t += 2000000ULL;
    TEST_CHECK(e528h_sle_rate_ctrl_eval(&ctrl, -90, 50U, 20U, t, &prof)); /* >= 3 s -> Tier 2 */
    TEST_CHECK(ctrl.tier == 2U && prof.phy == E528H_SLE_PHY_2M && prof.mcs == E528H_SLE_MCS_06 &&
               prof.pilot_density == E528H_SLE_PILOT_8_TO_1);

    t += 2000000ULL;
    TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, -90, 50U, 20U, t, &prof));
    t += 2000000ULL;
    TEST_CHECK(e528h_sle_rate_ctrl_eval(&ctrl, -90, 50U, 20U, t, &prof)); /* -> Tier 3 */
    TEST_CHECK(ctrl.tier == 3U && prof.phy == E528H_SLE_PHY_2M && prof.mcs == E528H_SLE_MCS_04 &&
               prof.pilot_density == E528H_SLE_PILOT_4_TO_1);

    /* Upshift requires zero gaps, hysteresis RSSI, 4 consecutive windows, and 12 s cooldown. */
    for (int i = 0; i < 6; i++) {
        t += 2000000ULL;
        /* Even strong RSSI cannot upshift while gaps remain > 0. */
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, -60, 100U, 1U, t, &prof));
    }
    TEST_CHECK(ctrl.tier == 3U);

    for (int i = 0; i < 3; i++) {
        t += 2000000ULL;
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, -55, 100U, 0U, t, &prof));
    }
    t += 2000000ULL;
    TEST_CHECK(e528h_sle_rate_ctrl_eval(&ctrl, -55, 100U, 0U, t, &prof)); /* 4th clean window -> Tier 2 */
    TEST_CHECK(ctrl.tier == 2U);

    /* Peer rejecting 4M PHY pins min_tier to 2 so controller never bounces back to 4M. */
    e528h_sle_rate_ctrl_reset(&ctrl);
    e528h_sle_rate_ctrl_note_phy_failed(&ctrl, 0U);
    TEST_CHECK(ctrl.min_tier == 2U && ctrl.tier == 2U);
    t = 20000000ULL;
    for (int i = 0; i < 10; i++) {
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, -30, 100U, 0U, t, &prof));
        t += 4000000ULL;
    }
    TEST_CHECK(ctrl.tier == 2U);
}

int main(void)
{
    test_wifi_security_whitelist();
    test_sle_bond_preservation_policy();
    test_sle_adaptive_rate_policy();
    (void)printf("test_link_policy: PASS\n");
    return 0;
}
