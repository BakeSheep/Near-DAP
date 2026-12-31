/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "transport/sle_state.h"
#include "test_assert.h"

static void test_nv_config_v2_and_v1_migration(void)
{
    const uint8_t peer[6] = { 0xE2U, 1U, 2U, 3U, 4U, 5U };
    e528h_nv_config_t saved;
    (void)memset(&saved, 0, sizeof(saved));
    TEST_CHECK(sizeof(saved) == 16U);
    TEST_CHECK(!e528h_nv_config_valid(&saved));

    /* Blank flash defaults to WIRED with migrated=false. */
    uint8_t blank[16];
    (void)memset(blank, 0xFF, sizeof(blank));
    e528h_nv_config_t loaded;
    bool migrated = true;
    TEST_CHECK(!e528h_nv_config_load(blank, &loaded, &migrated));
    TEST_CHECK(!migrated && loaded.mode == E528H_MODE_WIRED && loaded.peer_pinned == 0U);

    /* v2 round-trip preserves active modes & peer independently. */
    e528h_nv_config_update(&saved, E528H_MODE_SLE, peer, true);
    TEST_CHECK(e528h_nv_config_valid(&saved));
    const e528h_mode_t modes[] = { E528H_MODE_WIRED, E528H_MODE_SLE, E528H_MODE_WIFI };
    for (size_t i = 0U; i < sizeof(modes) / sizeof(modes[0]); i++) {
        e528h_nv_config_update(&saved, modes[i], NULL, false);
        uint8_t raw[16];
        (void)memcpy(raw, &saved, sizeof(raw));
        TEST_CHECK(e528h_nv_config_load(raw, &loaded, &migrated));
        TEST_CHECK(!migrated && loaded.mode == (uint8_t)modes[i]);
        TEST_CHECK(loaded.peer_pinned == 1U && memcmp(loaded.peer_addr, peer, 6U) == 0);
    }

    /* Legacy v2 IDLE record migrates to WIRED while preserving peer pin. */
    saved.mode = (uint8_t)E528H_MODE_IDLE;
    uint8_t legacy_v2_idle[16];
    (void)memcpy(legacy_v2_idle, &saved, sizeof(legacy_v2_idle));
    TEST_CHECK(e528h_nv_config_load(legacy_v2_idle, &loaded, &migrated));
    TEST_CHECK(migrated && loaded.mode == E528H_MODE_WIRED &&
               loaded.peer_pinned == 1U && memcmp(loaded.peer_addr, peer, 6U) == 0);

    /* v1 migration: HOST/TARGET -> SLE, WIRED -> WIRED, WIFI -> WIFI, DEFAULT+AUTO -> WIRED. */
    uint8_t v1[16];
    (void)memset(v1, 0, sizeof(v1));
    uint32_t magic = E528H_NV_MAGIC;
    (void)memcpy(v1, &magic, sizeof(magic));
    v1[4] = E528H_NV_VERSION_V1;
    v1[6] = 1U; /* peer_pinned */
    (void)memcpy(v1 + 8U, peer, 6U);

    v1[5] = 1U; v1[7] = 2U; /* v1 HOST */
    TEST_CHECK(e528h_nv_config_load(v1, &loaded, &migrated));
    TEST_CHECK(migrated && loaded.mode == E528H_MODE_SLE && loaded.peer_pinned == 1U &&
               memcmp(loaded.peer_addr, peer, 6U) == 0);

    v1[5] = 2U; v1[7] = 3U; /* v1 TARGET */
    TEST_CHECK(e528h_nv_config_load(v1, &loaded, &migrated));
    TEST_CHECK(migrated && loaded.mode == E528H_MODE_SLE);

    v1[5] = 0U; v1[7] = 1U; /* v1 WIRED */
    TEST_CHECK(e528h_nv_config_load(v1, &loaded, &migrated));
    TEST_CHECK(migrated && loaded.mode == E528H_MODE_WIRED);

    v1[5] = 0U; v1[7] = 4U; /* v1 WIFI */
    TEST_CHECK(e528h_nv_config_load(v1, &loaded, &migrated));
    TEST_CHECK(migrated && loaded.mode == E528H_MODE_WIFI);

    v1[5] = 0U; v1[7] = 0U; /* v1 DEFAULT + AUTO */
    TEST_CHECK(e528h_nv_config_load(v1, &loaded, &migrated));
    TEST_CHECK(migrated && loaded.mode == E528H_MODE_WIRED);
}

static void test_symmetric_sle_rendezvous(void)
{
    const uint8_t mac_a[6] = { 0xE2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x10U }; /* lower */
    const uint8_t mac_b[6] = { 0xE2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x20U }; /* higher */
    const uint8_t mac_c[6] = { 0xE2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x30U };

    /* Strict total order tie-breaker: higher MAC always initiates, lower MAC responds. */
    TEST_CHECK(e528h_sle_should_initiate(mac_b, mac_a));
    TEST_CHECK(!e528h_sle_should_initiate(mac_a, mac_b));
    TEST_CHECK(!e528h_sle_should_initiate(mac_a, mac_a));

    /* Peer compatibility enforces mutual/one-sided pinning and blocks self-connect. */
    TEST_CHECK(!e528h_sle_peer_compatible(mac_a, false, NULL, mac_a, false, NULL));
    TEST_CHECK(e528h_sle_peer_compatible(mac_a, false, NULL, mac_b, false, NULL));
    TEST_CHECK(e528h_sle_peer_compatible(mac_a, true, mac_b, mac_b, false, NULL));
    TEST_CHECK(!e528h_sle_peer_compatible(mac_a, true, mac_c, mac_b, false, NULL));
    TEST_CHECK(!e528h_sle_peer_compatible(mac_a, false, NULL, mac_b, true, mac_c));
    TEST_CHECK(e528h_sle_peer_compatible(mac_a, true, mac_b, mac_b, true, mac_a));

    /* Pinned rendezvous: B (> A) stays in SCAN, A (< B) stays in ADV deterministically. */
    e528h_sle_rendezvous_t rv_a;
    e528h_sle_rendezvous_t rv_b;
    e528h_sle_rendezvous_init(&rv_a, mac_a);
    e528h_sle_rendezvous_init(&rv_b, mac_b);
    TEST_CHECK(e528h_sle_rendezvous_poll(&rv_a, mac_a, true, mac_b, 100000ULL) == E528H_SLE_PHASE_ADV);
    TEST_CHECK(e528h_sle_rendezvous_poll(&rv_b, mac_b, true, mac_a, 100000ULL) == E528H_SLE_PHASE_SCAN);

    /* Unpinned rendezvous: alternates ADV/SCAN and supports yield-to-initiator extended ADV. */
    e528h_sle_rendezvous_reset(&rv_a);
    e528h_sle_rendezvous_phase_t p0 = e528h_sle_rendezvous_poll(&rv_a, mac_a, false, NULL, 1000000ULL);
    TEST_CHECK(p0 == E528H_SLE_PHASE_ADV || p0 == E528H_SLE_PHASE_SCAN);
    uint64_t next_t = rv_a.phase_until_us;
    e528h_sle_rendezvous_phase_t p1 = e528h_sle_rendezvous_poll(&rv_a, mac_a, false, NULL, next_t);
    TEST_CHECK(p1 != p0 && (p1 == E528H_SLE_PHASE_ADV || p1 == E528H_SLE_PHASE_SCAN));

    /* Lower-MAC board sees higher-MAC ADV -> yields immediately into extended ADV window. */
    e528h_sle_rendezvous_yield_to_initiator(&rv_a, next_t + 10000ULL, E528H_SLE_YIELD_ADV_MS);
    TEST_CHECK(rv_a.yield_adv_active);
    TEST_CHECK(e528h_sle_rendezvous_poll(&rv_a, mac_a, false, NULL, next_t + 1000000ULL) == E528H_SLE_PHASE_ADV);
    TEST_CHECK(e528h_sle_rendezvous_poll(&rv_a, mac_a, false, NULL, next_t + 1510000ULL) == E528H_SLE_PHASE_SCAN);
    TEST_CHECK(!rv_a.yield_adv_active);
}

static void test_fw_h12_credit_timer_start_failure_no_leak(void)
{
    e528h_sle_credit_state_t st;
    (void)memset(&st, 0, sizeof(st));

    TEST_CHECK(e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(st.timer_armed && st.waiters == 1U);
    TEST_CHECK(e528h_sle_credit_timer_start_failed(&st) == 0U);
    TEST_CHECK(!st.timer_armed && st.waiters == 0U);

    TEST_CHECK(e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(!e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(st.waiters == 2U);
    TEST_CHECK(e528h_sle_credit_timer_start_failed(&st) == 1U);
    TEST_CHECK(!st.timer_armed && st.waiters == 0U);

    TEST_CHECK(e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(!e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(!e528h_sle_credit_wait_timeout(&st));
    TEST_CHECK(st.waiters == 1U && st.timer_armed);
    TEST_CHECK(e528h_sle_credit_wake_all(&st, true) == 1U);
    TEST_CHECK(!st.timer_armed && st.waiters == 0U);

    TEST_CHECK(e528h_sle_credit_begin_wait(&st));
    TEST_CHECK(e528h_sle_credit_wait_timeout(&st));
    TEST_CHECK(!st.timer_armed && st.waiters == 0U);

    TEST_CHECK(e528h_sle_credit_should_yield(0U, 5U, 400U));
    TEST_CHECK(!e528h_sle_credit_should_yield(0U, 200U, 400U));
    TEST_CHECK(!e528h_sle_credit_should_yield(1U, 5U, 400U));
}

static void test_fw_h13_and_fw_h14_handshake_timeout_and_escalation(void)
{
    e528h_sle_handshake_t hs;
    e528h_sle_handshake_reset(&hs);

    e528h_sle_handshake_arm(&hs, true, 1000000ULL, 2000000ULL);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 2999999ULL) == E528H_SLE_HS_NONE);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 3000000ULL) == E528H_SLE_HS_DISCONNECT_PEER);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 3500000ULL) == E528H_SLE_HS_DISCONNECT_PEER);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 4000000ULL) == E528H_SLE_HS_FORCE_TEARDOWN);

    e528h_sle_handshake_arm(&hs, false, 5000000ULL, 2000000ULL);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, false, 7000000ULL) == E528H_SLE_HS_DISCONNECT_PEER);
    TEST_CHECK(e528h_sle_handshake_poll(&hs, true, true, 7100000ULL) == E528H_SLE_HS_NONE);
    TEST_CHECK(!hs.active);
}

static void test_fw_h17_mtu_validation_and_stream_cap(void)
{
    uint16_t eff = 0U;
    TEST_CHECK(!e528h_sle_validate_mtu(0U, 1036U, 1500U, &eff));
    TEST_CHECK(!e528h_sle_validate_mtu(1035U, 1036U, 1500U, &eff));
    TEST_CHECK(e528h_sle_validate_mtu(1036U, 1036U, 1500U, &eff) && eff == 1036U);
    TEST_CHECK(e528h_sle_validate_mtu(1500U, 1036U, 1500U, &eff) && eff == 1500U);
    TEST_CHECK(e528h_sle_validate_mtu(0x10020U, 1036U, 1500U, &eff) && eff == 1500U);
    TEST_CHECK(e528h_sle_max_stream_payload(1500U, 1452U) == 1452U);
    TEST_CHECK(e528h_sle_max_stream_payload(1036U, 1452U) == 1024U);
    TEST_CHECK(e528h_sle_max_stream_payload(0U, 1452U) == 0U);
}

static void test_fw_m18_unknown_rssi_filtering(void)
{
    const uint8_t local[E528H_SLE_ADDR_LEN] = { 0xE2, 0x00, 0x00, 0x00, 0x00, 0x01 };
    const uint8_t other[E528H_SLE_ADDR_LEN] = { 0xE2, 0x00, 0x00, 0x00, 0x00, 0x02 };

    TEST_CHECK(!e528h_sle_rssi_is_valid((int8_t)0x7F));
    TEST_CHECK(e528h_sle_rssi_is_valid(-45));
    TEST_CHECK(e528h_sle_rssi_rank_value(-95) > e528h_sle_rssi_rank_value((int8_t)0x7F));
    TEST_CHECK(e528h_sle_scan_candidate_better(false, NULL, -80, 100U, false, NULL, (int8_t)0x7F, 10U, local));
    TEST_CHECK(e528h_sle_scan_candidate_better(true, local, -90, 500U, false, NULL, -30, 10U, local));
    TEST_CHECK(e528h_sle_scan_candidate_better(false, NULL, -90, 500U, true, other, -30, 10U, local));
}

static void test_p1_2_param_ctrl_and_stream_tx_gate(void)
{
    TEST_CHECK(e528h_sle_stream_tx_gate(0U, 0U) == E528H_SLE_STREAM_TX_WAIT_CREDIT);
    TEST_CHECK(e528h_sle_stream_tx_gate(0U, 1U) == E528H_SLE_STREAM_TX_OK);
    TEST_CHECK(e528h_sle_stream_tx_gate(1U, 2U) == E528H_SLE_STREAM_TX_YIELD_CTRL);
    TEST_CHECK(e528h_sle_stream_tx_gate(1U, 3U) == E528H_SLE_STREAM_TX_OK);

    e528h_sle_param_ctrl_t ctrl;
    bool stable = false;
    e528h_sle_param_ctrl_reset(&ctrl, 1U, 0U, 0x0CU);
    TEST_CHECK(e528h_sle_param_begin_request(&ctrl, 1U, 0U, 0x20U, E528H_SLE_PARAM_REASON_USER, 0U, 1000ULL,
                                             500000ULL, &stable));
    TEST_CHECK(!stable && ctrl.inflight);
    TEST_CHECK(e528h_sle_param_on_event(&ctrl, 1U, 0U, true, 0U, true, 0x20U));
    TEST_CHECK(!ctrl.inflight && ctrl.current_confirmed && ctrl.current_intv == 0x20U);

    TEST_CHECK(e528h_sle_profile_target_interval(1U, true, -50) == 0x0CU);
    TEST_CHECK(e528h_sle_profile_target_interval(1U, true, -80) == 0x20U);
    TEST_CHECK(e528h_sle_profile_wants_flash_freeze(1U));
}

int main(void)
{
    test_nv_config_v2_and_v1_migration();
    test_symmetric_sle_rendezvous();
    test_fw_h12_credit_timer_start_failure_no_leak();
    test_fw_h13_and_fw_h14_handshake_timeout_and_escalation();
    test_fw_h17_mtu_validation_and_stream_cap();
    test_fw_m18_unknown_rssi_filtering();
    test_p1_2_param_ctrl_and_stream_tx_gate();
    (void)printf("test_sle_state: PASS\n");
    return 0;
}
