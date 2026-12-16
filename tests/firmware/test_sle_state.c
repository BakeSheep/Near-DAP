/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "transport/sle_state.h"
#include "test_assert.h"

static void test_fw_h16_stacked_pause_disconnect(void)
{
    e528h_sle_pause_state_t st;
    (void)memset(&st, 0, sizeof(st));

    /* Non-disconnecting wired DAP pause on TARGET stops idle advertising only. */
    TEST_CHECK(e528h_sle_pause_update(&st, true, E528H_SLE_PAUSE_WIRED_DAP, true, false) ==
               E528H_SLE_PAUSE_ACT_STOP_IDLE_RADIO);
    TEST_CHECK(e528h_sle_pause_is_paused(&st, true));
    TEST_CHECK(!e528h_sle_pause_requires_disconnect(&st, true));

    /* Stacking Wi-Fi (disconnect-requiring) on top MUST still emit DISCONNECT_TARGET (FW-H16). */
    TEST_CHECK(e528h_sle_pause_update(&st, true, E528H_SLE_PAUSE_WIFI_TARGET, true, true) ==
               E528H_SLE_PAUSE_ACT_DISCONNECT_TARGET);
    TEST_CHECK(e528h_sle_pause_requires_disconnect(&st, true));

    /* Stacking a second disconnect-requiring pause does not redundantly re-disconnect. */
    TEST_CHECK(e528h_sle_pause_update(&st, true, E528H_SLE_PAUSE_WIRED_SESSION, true, true) ==
               E528H_SLE_PAUSE_ACT_NONE);

    /* Clearing Wi-Fi while wired session and wired DAP remain active does NOT resume radio. */
    TEST_CHECK(e528h_sle_pause_update(&st, true, E528H_SLE_PAUSE_WIFI_TARGET, false, true) ==
               E528H_SLE_PAUSE_ACT_NONE);
    TEST_CHECK(e528h_sle_pause_is_paused(&st, true));
    TEST_CHECK(e528h_sle_pause_requires_disconnect(&st, true));

    /* Clearing wired session drops disconnect requirement; wired DAP still keeps radio paused. */
    TEST_CHECK(e528h_sle_pause_update(&st, true, E528H_SLE_PAUSE_WIRED_SESSION, false, true) ==
               E528H_SLE_PAUSE_ACT_NONE);
    TEST_CHECK(!e528h_sle_pause_requires_disconnect(&st, true));
    TEST_CHECK(e528h_sle_pause_is_paused(&st, true));

    /* Clearing last pause flag resumes TARGET advertising. */
    TEST_CHECK(e528h_sle_pause_update(&st, true, E528H_SLE_PAUSE_WIRED_DAP, false, false) ==
               E528H_SLE_PAUSE_ACT_RESUME_RADIO);
    TEST_CHECK(!e528h_sle_pause_is_paused(&st, true));

    /* On HOST role, WIFI_TARGET and WIRED_DAP do NOT pause HOST; only WIRED_STREAM pauses HOST. */
    TEST_CHECK(e528h_sle_pause_update(&st, false, E528H_SLE_PAUSE_WIFI_TARGET, true, true) ==
               E528H_SLE_PAUSE_ACT_NONE);
    TEST_CHECK(!e528h_sle_pause_is_paused(&st, false));
    TEST_CHECK(e528h_sle_pause_update(&st, false, E528H_SLE_PAUSE_WIRED_STREAM, true, false) ==
               E528H_SLE_PAUSE_ACT_STOP_IDLE_RADIO);
    TEST_CHECK(e528h_sle_pause_is_paused(&st, false));
}

static void test_fw_h12_credit_timer_start_failure_no_leak(void)
{
    e528h_sle_credit_state_t st;
    (void)memset(&st, 0, sizeof(st));

    /* Single caller fails to start timer -> rolls back own waiter count, wakes 0 waiters (FW-H12). */
    TEST_CHECK(e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(st.timer_armed && st.waiters == 1U);
    TEST_CHECK(e528h_sle_credit_timer_start_failed(&st) == 0U);
    TEST_CHECK(!st.timer_armed && st.waiters == 0U);

    /* Two callers: caller A arms timer, caller B joins before timer_start fails -> wakes ONLY B (1). */
    TEST_CHECK(e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(!e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(st.waiters == 2U);
    TEST_CHECK(e528h_sle_credit_timer_start_failed(&st) == 1U);
    TEST_CHECK(!st.timer_armed && st.waiters == 0U);

    /* Normal timer wakeup clears timer_armed and wakes all waiters. */
    TEST_CHECK(e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(!e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(!e528h_sle_credit_wait_timeout(&st));
    TEST_CHECK(st.waiters == 1U && st.timer_armed);
    TEST_CHECK(e528h_sle_credit_wake_all(&st, true) == 1U);
    TEST_CHECK(!st.timer_armed && st.waiters == 0U);

    /* Last waiter timing out disarms timer_armed so subsequent waits can re-arm (Bug SLE-2). */
    TEST_CHECK(e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(e528h_sle_credit_wait_timeout(&st));
    TEST_CHECK(!st.timer_armed && st.waiters == 0U);

    /* Premature wakeup while TX credits remain 0 must trigger OS yield; normal waits or freed credits must not. */
    TEST_CHECK(e528h_sle_credit_should_yield(0U, 5U, 400U));
    TEST_CHECK(e528h_sle_credit_should_yield(0U, 199U, 400U));
    TEST_CHECK(!e528h_sle_credit_should_yield(0U, 200U, 400U));
    TEST_CHECK(!e528h_sle_credit_should_yield(0U, 400U, 400U));
    TEST_CHECK(!e528h_sle_credit_should_yield(1U, 5U, 400U));
}

static void test_fw_h13_and_fw_h14_handshake_timeout_and_escalation(void)
{
    e528h_sle_handshake_t hs;
    e528h_sle_handshake_reset(&hs);

    /* HOST handshake timeout retries disconnect and escalates to full teardown if peer stays wedged (FW-H14). */
    e528h_sle_handshake_arm(&hs, true, 1000000ULL, 2000000ULL);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 2999999ULL) == E528H_SLE_HS_NONE);

    /* 1st timeout -> disconnect peer, deadline re-armed +500 ms. */
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 3000000ULL) == E528H_SLE_HS_DISCONNECT_PEER);
    TEST_CHECK(hs.active && hs.deadline_us == 3500000ULL);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 3499999ULL) == E528H_SLE_HS_NONE);

    /* 2nd timeout -> retry disconnect peer. */
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 3500000ULL) == E528H_SLE_HS_DISCONNECT_PEER);

    /* 3rd timeout -> escalate to force radio teardown. */
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 4000000ULL) == E528H_SLE_HS_FORCE_TEARDOWN);

    /* TARGET handshake timeout works symmetrically (FW-H13) and clears once MTU/ready completes. */
    e528h_sle_handshake_arm(&hs, false, 5000000ULL, 2000000ULL);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 7000000ULL) == E528H_SLE_HS_DISCONNECT_PEER);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, true, 7100000ULL) == E528H_SLE_HS_NONE);
    TEST_CHECK(!hs.active);
}

static void test_fw_h17_mtu_validation_and_stream_cap(void)
{
    uint16_t eff = 0U;

    /* Reject below minimum MTU (e.g. 0 or 512 when min=1036). */
    TEST_CHECK(!e528h_sle_validate_mtu(0U, 1036U, 1500U, &eff));
    TEST_CHECK(!e528h_sle_validate_mtu(1035U, 1036U, 1500U, &eff));

    /* Accept within range and clamp > 16-bit/max MTU cleanly without truncation wraparound. */
    TEST_CHECK(e528h_sle_validate_mtu(1036U, 1036U, 1500U, &eff) && eff == 1036U);
    TEST_CHECK(e528h_sle_validate_mtu(1500U, 1036U, 1500U, &eff) && eff == 1500U);
    TEST_CHECK(e528h_sle_validate_mtu(0x10020U, 1036U, 1500U, &eff) && eff == 1500U);

    /* Stream payload cap respects effective MTU minus overhead. */
    TEST_CHECK(e528h_sle_max_stream_payload(1500U, 1452U) == 1452U);
    TEST_CHECK(e528h_sle_max_stream_payload(1036U, 1452U) == 1024U);
    TEST_CHECK(e528h_sle_max_stream_payload(0U, 1452U) == 0U);
}

static void test_fw_m18_unknown_rssi_filtering(void)
{
    const uint8_t local[E528H_SLE_ADDR_LEN] = { 0xE2, 0x00, 0x00, 0x00, 0x00, 0x01 };
    const uint8_t other[E528H_SLE_ADDR_LEN] = { 0xE2, 0x00, 0x00, 0x00, 0x00, 0x02 };

    /* 0x7F (+127) unknown RSSI is rejected and ranks strictly below any real negative dBm RSSI. */
    TEST_CHECK(!e528h_sle_rssi_is_valid((int8_t)0x7F));
    TEST_CHECK(e528h_sle_rssi_is_valid(-45));
    TEST_CHECK(e528h_sle_rssi_is_valid(-95));
    TEST_CHECK(e528h_sle_rssi_rank_value(-95) > e528h_sle_rssi_rank_value((int8_t)0x7F));
    TEST_CHECK(e528h_sle_rssi_rank_value(-95) > e528h_sle_rssi_rank_value(0));

    /* Measured -80 dBm beats unknown 0x7F among unpinned peers; peer pinned to us beats unpinned. */
    TEST_CHECK(e528h_sle_scan_candidate_better(false, NULL, -80, 100U, false, NULL, (int8_t)0x7F, 10U, local));
    TEST_CHECK(!e528h_sle_scan_candidate_better(false, NULL, (int8_t)0x7F, 10U, false, NULL, -80, 100U, local));
    TEST_CHECK(e528h_sle_scan_candidate_better(true, local, -90, 500U, false, NULL, -30, 10U, local));
    TEST_CHECK(e528h_sle_scan_candidate_better(false, NULL, -90, 500U, true, other, -30, 10U, local));
}

static void test_fw_m19_interval_boost_lifecycle(void)
{
    e528h_sle_intv_boost_t st;
    (void)memset(&st, 0, sizeof(st));
    st.pre_stream_interval = 0x0CU;
    uint16_t target = 0U;

    /* Boost from 0x0C -> 0x20 remembers pre_stream_interval. */
    TEST_CHECK(e528h_sle_intv_boost_begin(&st, true, true, false, 0x0CU, 0x20U, 0x0CU, &target));
    TEST_CHECK(st.boosted && !st.restore_pending && target == 0x20U && st.pre_stream_interval == 0x0CU);

    /* Duplicate begin is a no-op. */
    TEST_CHECK(!e528h_sle_intv_boost_begin(&st, true, true, false, 0x20U, 0x20U, 0x0CU, &target));

    /* Ending boost restores 0x0C and marks restore_pending until callback confirms 0x0C. */
    TEST_CHECK(e528h_sle_intv_boost_end(&st, true, true, false, 0x20U, 0x0CU, &target));
    TEST_CHECK(!st.boosted && st.restore_pending && target == 0x0CU);

    /* Back-to-back START while 0x0C restore is still in flight (g_conn_interval still 0x20) reclaims boost (Bug SLE-1). */
    TEST_CHECK(e528h_sle_intv_boost_begin(&st, true, true, false, 0x20U, 0x20U, 0x0CU, &target));
    TEST_CHECK(st.boosted && !st.restore_pending && target == 0x20U && st.pre_stream_interval == 0x0CU);

    /* Stale 0x0C callback landing while boosted triggers bounded reapply to 0x20. */
    TEST_CHECK(e528h_sle_intv_boost_on_updated(&st, true, true, false, 0x0CU, 0x0CU, &target));
    TEST_CHECK(target == 0x20U);
    TEST_CHECK(!e528h_sle_intv_boost_on_updated(&st, true, true, false, 0x20U, 0x0CU, &target));

    /* Ending boost and receiving stale 0x20 re-applies 0x0C; receiving 0x0C clears restore_pending. */
    TEST_CHECK(e528h_sle_intv_boost_end(&st, true, true, false, 0x20U, 0x0CU, &target));
    TEST_CHECK(st.restore_pending && target == 0x0CU);
    TEST_CHECK(e528h_sle_intv_boost_on_updated(&st, true, true, false, 0x20U, 0x0CU, &target));
    TEST_CHECK(target == 0x0CU);
    TEST_CHECK(!e528h_sle_intv_boost_on_updated(&st, true, true, false, 0x0CU, 0x0CU, &target));
    TEST_CHECK(!st.restore_pending);

    /* Reapply count is bounded so a rejecting peer cannot cause an infinite callback loop. */
    TEST_CHECK(e528h_sle_intv_boost_begin(&st, true, true, false, 0x0CU, 0x20U, 0x0CU, &target));
    for (uint8_t i = 0U; i < E528H_SLE_INTV_BOOST_MAX_REAPPLY; i++) {
        TEST_CHECK(e528h_sle_intv_boost_on_updated(&st, true, true, false, 0x0CU, 0x0CU, &target));
    }
    TEST_CHECK(!e528h_sle_intv_boost_on_updated(&st, true, true, false, 0x0CU, 0x0CU, &target));

    /* Manual override clears boost and restore_pending state cleanly. */
    e528h_sle_intv_boost_clear(&st, 0x0CU);
    TEST_CHECK(!st.boosted && !st.restore_pending);
    TEST_CHECK(!e528h_sle_intv_boost_end(&st, true, true, false, 0x20U, 0x0CU, &target));
}

static void test_ctrl_reply_credit_priority_and_weak_rssi_restore_gate(void)
{
    /* Stream TX yields when control replies are pending and credits are scarce (<= 2). */
    TEST_CHECK(!e528h_sle_stream_should_yield_for_ctrl(0U, 0U));
    TEST_CHECK(!e528h_sle_stream_should_yield_for_ctrl(0U, 1U));
    TEST_CHECK(e528h_sle_stream_should_yield_for_ctrl(1U, 0U));
    TEST_CHECK(e528h_sle_stream_should_yield_for_ctrl(1U, 2U));
    TEST_CHECK(!e528h_sle_stream_should_yield_for_ctrl(1U, 3U));

    /* Control reply retries remain bounded by connection state and deadline. */
    TEST_CHECK(e528h_sle_ctrl_reply_should_retry(true, false, 100ULL, 600100ULL));
    TEST_CHECK(!e528h_sle_ctrl_reply_should_retry(true, false, 600100ULL, 600100ULL));
    TEST_CHECK(!e528h_sle_ctrl_reply_should_retry(false, false, 100ULL, 600100ULL));
    TEST_CHECK(!e528h_sle_ctrl_reply_should_retry(true, true, 100ULL, 600100ULL));

    /* Weak-signal RSSI (< -75 dBm) suppresses restoring 0x20 -> 0x0C; strong or unknown RSSI allows restore. */
    TEST_CHECK(e528h_sle_intv_should_restore(-35, 0x0CU, 0x20U));
    TEST_CHECK(e528h_sle_intv_should_restore(-75, 0x0CU, 0x20U));
    TEST_CHECK(!e528h_sle_intv_should_restore(-76, 0x0CU, 0x20U));
    TEST_CHECK(!e528h_sle_intv_should_restore(-90, 0x0CU, 0x20U));
    TEST_CHECK(e528h_sle_intv_should_restore(0, 0x0CU, 0x20U));
    TEST_CHECK(e528h_sle_intv_should_restore((int8_t)E528H_SLE_RSSI_UNKNOWN, 0x0CU, 0x20U));
    TEST_CHECK(!e528h_sle_intv_should_restore(-35, 0x20U, 0x20U));
}

int main(void)
{
    test_fw_h16_stacked_pause_disconnect();
    test_fw_h12_credit_timer_start_failure_no_leak();
    test_fw_h13_and_fw_h14_handshake_timeout_and_escalation();
    test_fw_h17_mtu_validation_and_stream_cap();
    test_fw_m18_unknown_rssi_filtering();
    test_fw_m19_interval_boost_lifecycle();
    test_ctrl_reply_credit_priority_and_weak_rssi_restore_gate();
    (void)printf("test_sle_state: PASS\n");
    return 0;
}
