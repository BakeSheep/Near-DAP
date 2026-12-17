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
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_4M, E528H_SLE_PILOT_4_TO_1) == E528H_SLE_MCS_06);
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_2M, E528H_SLE_PILOT_16_TO_1) == E528H_SLE_MCS_06);
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_2M, E528H_SLE_PILOT_4_TO_1) == E528H_SLE_MCS_04);
    TEST_CHECK(e528h_sle_mcs_for_phy_pilot(E528H_SLE_PHY_1M, E528H_SLE_PILOT_16_TO_1) == E528H_SLE_MCS_04);

    e528h_sle_rate_ctrl_t ctrl;
    e528h_sle_rate_profile_t prof = {0};

    /* 1. P1.4 audit regression: single -83 dBm reading followed by unknown (0) / idle for 72 s
     *    must NEVER step down from Tier 0 (4M/MCS10/16:1). */
    e528h_sle_rate_ctrl_reset(&ctrl);
    uint64_t t = 2000000ULL;
    e528h_sle_rate_eval_input_t in = {
        .rssi = -83, .rssi_seq = 1U, .rssi_ts_us = t,
        .rx_frames_delta = 0U, .seq_gaps_delta = 0U, .streaming = false, .tx_overloaded = false,
    };
    TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof));
    for (int i = 0; i < 36; i++) { /* 72 seconds at 2 s tick */
        t += 2000000ULL;
        in.rssi = 0; /* unknown */
        in.rssi_seq = 1U; /* unchanged */
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof));
        TEST_CHECK(ctrl.confirmed_tier == 0U && ctrl.tier == 0U && !ctrl.phy_pending);
    }

    /* 2. Stale / duplicate RSSI seq during 4 s poll must not double-count or trigger 2M downshift. */
    e528h_sle_rate_ctrl_reset(&ctrl);
    t = 2000000ULL;
    /* First push to Tier 1 via sustained independent streaming loss at -88 dBm. */
    in = (e528h_sle_rate_eval_input_t){
        .rssi = -88, .rssi_seq = 1U, .rssi_ts_us = t,
        .rx_frames_delta = 80U, .seq_gaps_delta = 10U, .streaming = true, .tx_overloaded = false,
    };
    TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof)); /* streak 1 */
    t += 2000000ULL;
    in.rssi_seq = 2U;
    in.rssi_ts_us = t;
    TEST_CHECK(e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof)); /* streak 2 -> request Tier 1 */
    TEST_CHECK(ctrl.phy_pending && ctrl.pending_tier == 1U && ctrl.confirmed_tier == 0U);
    TEST_CHECK(prof.phy == E528H_SLE_PHY_4M && prof.mcs == E528H_SLE_MCS_06 &&
               prof.pilot_density == E528H_SLE_PILOT_4_TO_1);

    /* Confirm only when PHY + pilot + MCS all succeed! */
    TEST_CHECK(!e528h_sle_rate_ctrl_on_phy_confirmed(&ctrl, E528H_SLE_PHY_4M, E528H_SLE_PILOT_4_TO_1, false, t));
    TEST_CHECK(ctrl.confirmed_tier == 0U && ctrl.last_confirm_mismatch);
    TEST_CHECK(e528h_sle_rate_ctrl_begin_request(&ctrl, 1U, t, &prof));
    TEST_CHECK(e528h_sle_rate_ctrl_on_phy_confirmed(&ctrl, E528H_SLE_PHY_4M, E528H_SLE_PILOT_4_TO_1, true, t));
    TEST_CHECK(ctrl.confirmed_tier == 1U && ctrl.tier == 1U && !ctrl.phy_pending);

    /* 3. Boundary test: -87 dBm and -88 dBm (and unknown 0) must stay on 4M (Tier 1), NEVER drop to 2M! */
    for (int i = 0; i < 6; i++) {
        t += 2000000ULL;
        in.rssi = (i % 2 == 0) ? -87 : -88;
        in.rssi_seq++;
        in.rssi_ts_us = t;
        in.rx_frames_delta = 50U;
        in.seq_gaps_delta = 20U;
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof));
        TEST_CHECK(ctrl.confirmed_tier == 1U);
    }
    /* Unknown RSSI (0) also stays on 4M. */
    for (int i = 0; i < 4; i++) {
        t += 2000000ULL;
        in.rssi = 0;
        in.rx_frames_delta = 50U;
        in.seq_gaps_delta = 20U;
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof));
        TEST_CHECK(ctrl.confirmed_tier == 1U);
    }

    /* 4. Pure overload gaps (tx_overloaded = true) at -89 dBm must NOT downshift! */
    for (int i = 0; i < 4; i++) {
        t += 2000000ULL;
        in.rssi = -89;
        in.rssi_seq++;
        in.rssi_ts_us = t;
        in.tx_overloaded = true;
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof));
        TEST_CHECK(ctrl.confirmed_tier == 1U);
    }

    /* 5. Sustained -89 dBm (< -88 dBm) + non-overload loss drops Tier 1 -> Tier 2 (2M/MCS6/16:1) -> Tier 3. */
    in.tx_overloaded = false;
    t += 2000000ULL;
    in.rssi = -90;
    in.rssi_seq++;
    in.rssi_ts_us = t;
    TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof)); /* streak 1 */
    t += 2000000ULL;
    in.rssi = -90;
    in.rssi_seq++;
    in.rssi_ts_us = t;
    TEST_CHECK(e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof)); /* streak 2 -> Tier 2 */
    TEST_CHECK(prof.phy == E528H_SLE_PHY_2M && prof.mcs == E528H_SLE_MCS_06 &&
               prof.pilot_density == E528H_SLE_PILOT_16_TO_1);
    TEST_CHECK(e528h_sle_rate_ctrl_on_phy_confirmed(&ctrl, prof.phy, prof.pilot_density, true, t));
    TEST_CHECK(ctrl.confirmed_tier == 2U);

    /* Within 3 s cooldown, downshift to Tier 3 must wait. */
    t += 1000000ULL;
    in.rssi = -91;
    in.rssi_seq++;
    in.rssi_ts_us = t;
    TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof));
    t += 1000000ULL;
    in.rssi_seq++;
    in.rssi_ts_us = t;
    TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof)); /* 2 s < 3 s cooldown */
    t += 2000000ULL;
    in.rssi_seq++;
    in.rssi_ts_us = t;
    TEST_CHECK(e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof)); /* >= 3 s -> Tier 3 */
    TEST_CHECK(prof.phy == E528H_SLE_PHY_2M && prof.mcs == E528H_SLE_MCS_04 &&
               prof.pilot_density == E528H_SLE_PILOT_4_TO_1);
    TEST_CHECK(e528h_sle_rate_ctrl_on_phy_confirmed(&ctrl, prof.phy, prof.pilot_density, true, t));
    TEST_CHECK(ctrl.confirmed_tier == 3U);

    /* 6. STREAM_STOP resets streaks and immediately schedules recovery back to Tier 0 (4M/MCS10/16:1). */
    e528h_sle_rate_ctrl_on_stream_stop(&ctrl);
    TEST_CHECK(ctrl.recovery_pending);
    t += 500000ULL;
    TEST_CHECK(e528h_sle_rate_ctrl_take_pending_request(&ctrl, t, &prof));
    TEST_CHECK(prof.phy == E528H_SLE_PHY_4M && prof.mcs == E528H_SLE_MCS_10 &&
               prof.pilot_density == E528H_SLE_PILOT_16_TO_1);
    TEST_CHECK(e528h_sle_rate_ctrl_on_phy_confirmed(&ctrl, prof.phy, prof.pilot_density, true, t));
    TEST_CHECK(ctrl.confirmed_tier == 0U && !ctrl.recovery_pending);

    /* 7. Flash-freeze blocks all adaptive downshifts even under weak RSSI + gaps. */
    e528h_sle_rate_ctrl_set_flash_freeze(&ctrl, true);
    for (int i = 0; i < 6; i++) {
        t += 2000000ULL;
        in.rssi = -92;
        in.rssi_seq++;
        in.rssi_ts_us = t;
        in.streaming = true;
        in.rx_frames_delta = 50U;
        in.seq_gaps_delta = 25U;
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof));
        TEST_CHECK(ctrl.confirmed_tier == 0U);
    }
    e528h_sle_rate_ctrl_set_flash_freeze(&ctrl, false);

    /* 8. Transient 4M failure uses bounded backoff and STILL recovers at -30 dBm! */
    e528h_sle_rate_ctrl_reset(&ctrl);
    t = 1000000ULL;
    TEST_CHECK(e528h_sle_rate_ctrl_begin_request(&ctrl, 0U, t, &prof));
    e528h_sle_rate_ctrl_note_phy_failed(&ctrl, 0U, false, t); /* transient fail */
    TEST_CHECK(ctrl.min_tier == 0U && ctrl.fallback_pending && ctrl.retry_4m_after_us > t);
    TEST_CHECK(e528h_sle_rate_ctrl_take_pending_request(&ctrl, t, &prof));
    TEST_CHECK(prof.phy == E528H_SLE_PHY_2M);
    TEST_CHECK(e528h_sle_rate_ctrl_on_phy_confirmed(&ctrl, prof.phy, prof.pilot_density, true, t));
    TEST_CHECK(ctrl.confirmed_tier == 2U);
    /* After backoff + 12 s cooldown & 4 fresh -30 dBm clean windows, recovers back toward 4M! */
    e528h_sle_rate_ctrl_on_stream_stop(&ctrl);
    t = ctrl.retry_4m_after_us + 1000ULL;
    TEST_CHECK(e528h_sle_rate_ctrl_take_pending_request(&ctrl, t, &prof));
    TEST_CHECK(prof.phy == E528H_SLE_PHY_4M && prof.mcs == E528H_SLE_MCS_10);
    TEST_CHECK(e528h_sle_rate_ctrl_on_phy_confirmed(&ctrl, prof.phy, prof.pilot_density, true, t));
    TEST_CHECK(ctrl.confirmed_tier == 0U && ctrl.transient_4m_fails == 0U);

    /* 9. Explicit capability-unsupported 4M failure pins min_tier=2 permanently for this link. */
    e528h_sle_rate_ctrl_reset(&ctrl);
    t = 1000000ULL;
    TEST_CHECK(e528h_sle_rate_ctrl_begin_request(&ctrl, 0U, t, &prof));
    e528h_sle_rate_ctrl_note_phy_failed(&ctrl, 0U, true, t); /* capability unsupported */
    TEST_CHECK(ctrl.min_tier == 2U && ctrl.fallback_pending);
    TEST_CHECK(e528h_sle_rate_ctrl_take_pending_request(&ctrl, t, &prof));
    TEST_CHECK(prof.phy == E528H_SLE_PHY_2M);
    TEST_CHECK(e528h_sle_rate_ctrl_on_phy_confirmed(&ctrl, prof.phy, prof.pilot_density, true, t));
    TEST_CHECK(ctrl.confirmed_tier == 2U);
    e528h_sle_rate_ctrl_on_stream_stop(&ctrl);
    t = 20000000ULL;
    TEST_CHECK(!e528h_sle_rate_ctrl_take_pending_request(&ctrl, t, &prof));
    for (int i = 0; i < 6; i++) {
        t += 4000000ULL;
        in = (e528h_sle_rate_eval_input_t){
            .rssi = -30, .rssi_seq = (uint32_t)(10 + i), .rssi_ts_us = t,
            .rx_frames_delta = 100U, .seq_gaps_delta = 0U, .streaming = true, .tx_overloaded = false,
        };
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof));
    }
    TEST_CHECK(ctrl.confirmed_tier == 2U);

    /* 10. Test-only FIXED mode pins target tier and ignores adaptive downshift/upshift. */
    e528h_sle_rate_ctrl_reset(&ctrl);
    e528h_sle_rate_ctrl_set_mode(&ctrl, E528H_SLE_RATE_MODE_FIXED, 1U);
    t = 1000000ULL;
    TEST_CHECK(e528h_sle_rate_ctrl_take_pending_request(&ctrl, t, &prof));
    TEST_CHECK(prof.phy == E528H_SLE_PHY_4M && prof.mcs == E528H_SLE_MCS_06);
    TEST_CHECK(e528h_sle_rate_ctrl_on_phy_confirmed(&ctrl, prof.phy, prof.pilot_density, true, t));
    for (int i = 0; i < 5; i++) {
        t += 2000000ULL;
        in = (e528h_sle_rate_eval_input_t){
            .rssi = -95, .rssi_seq = (uint32_t)(1 + i), .rssi_ts_us = t,
            .rx_frames_delta = 20U, .seq_gaps_delta = 20U, .streaming = true, .tx_overloaded = false,
        };
        TEST_CHECK(!e528h_sle_rate_ctrl_eval(&ctrl, &in, t, &prof));
    }
    TEST_CHECK(ctrl.confirmed_tier == 1U);
}

static void test_sle_air_seq_tracker(void)
{
    e528h_sle_air_seq_t seq;
    e528h_sle_air_seq_reset(&seq, 5U, 100U);

    /* Wrong epoch or wrong/zero SID are rejected cleanly without advancing expected_seq. */
    TEST_CHECK(!e528h_sle_air_seq_observe(&seq, 4U, 100U, 1U));
    TEST_CHECK(!e528h_sle_air_seq_observe(&seq, 5U, 0U, 1U));
    TEST_CHECK(!e528h_sle_air_seq_observe(&seq, 5U, 101U, 1U));
    TEST_CHECK(seq.sid_rejected == 3U && seq.rx_frames == 0U && !seq.armed);

    /* Normal 16-bit wraparound across 0xFFFE -> 0xFFFF -> 0x0000 -> 0x0001 has zero gaps. */
    TEST_CHECK(e528h_sle_air_seq_observe(&seq, 5U, 100U, 0xFFFEU));
    TEST_CHECK(e528h_sle_air_seq_observe(&seq, 5U, 100U, 0xFFFFU));
    TEST_CHECK(e528h_sle_air_seq_observe(&seq, 5U, 100U, 0x0000U));
    TEST_CHECK(e528h_sle_air_seq_observe(&seq, 5U, 100U, 0x0001U));
    TEST_CHECK(seq.rx_frames == 4U && seq.seq_gaps == 0U && seq.expected_seq == 0x0002U);

    /* Duplicate frame (0x0001 again) must NOT wind expected_seq backward! */
    TEST_CHECK(e528h_sle_air_seq_observe(&seq, 5U, 100U, 0x0001U));
    TEST_CHECK(seq.dup_frames == 1U && seq.seq_gaps == 0U && seq.expected_seq == 0x0002U);

    /* Small forward gap of 3 frames (0x0002, 0x0003, 0x0004 missing -> arrives 0x0005). */
    TEST_CHECK(e528h_sle_air_seq_observe(&seq, 5U, 100U, 0x0005U));
    TEST_CHECK(seq.seq_gaps == 3U && seq.expected_seq == 0x0006U);

    /* Late/out-of-order frame (0x0003) classifies as reorder without shrinking expected_seq. */
    TEST_CHECK(e528h_sle_air_seq_observe(&seq, 5U, 100U, 0x0003U));
    TEST_CHECK(seq.reorder_frames == 1U && seq.seq_gaps == 3U && seq.expected_seq == 0x0006U);

    /* Huge jump (>= 256) classifies separately and re-anchors without polluting seq_gaps. */
    TEST_CHECK(e528h_sle_air_seq_observe(&seq, 5U, 100U, 0x0500U));
    TEST_CHECK(seq.huge_jumps == 1U && seq.seq_gaps == 3U && seq.expected_seq == 0x0501U);
}

int main(void)
{
    test_wifi_security_whitelist();
    test_sle_bond_preservation_policy();
    test_sle_adaptive_rate_policy();
    test_sle_air_seq_tracker();
    (void)printf("test_link_policy: PASS\n");
    return 0;
}
