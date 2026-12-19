/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "fakes/fake_clock.h"
#include "fakes/test_assert.h"
#include "transport/wifi_session.h"

static void test_session_lifecycle_and_shutdown_before_detach(void)
{
    e528h_wifi_session_t s;
    e528h_wifi_session_init(&s);
    TEST_CHECK(s.fd == -1);
    TEST_CHECK(!e528h_wifi_session_is_current(&s, 1U));
    TEST_CHECK(!e528h_wifi_session_can_send(&s, 5, 1U));

    /* Generation wrap skips 0. */
    s.generation = UINT32_MAX;
    uint32_t g1 = e528h_wifi_session_open(&s, 12, 100000ULL);
    TEST_CHECK(g1 == 1U);
    TEST_CHECK(e528h_wifi_session_is_current(&s, g1));
    TEST_CHECK(e528h_wifi_session_can_send(&s, 12, g1));
    TEST_CHECK(!e528h_wifi_session_can_send(&s, 13, g1));
    TEST_CHECK(!e528h_wifi_session_can_send(&s, 12, g1 + 1U));

    /* FW-H19: begin_close marks closing and returns fd BEFORE tx_mutex detach so
     * caller can lwip_shutdown(fd, SHUT_RDWR) without stalling behind a sender. */
    int shutdown_fd = e528h_wifi_session_begin_close(&s);
    TEST_CHECK(shutdown_fd == 12);
    TEST_CHECK(s.closing);
    TEST_CHECK(!e528h_wifi_session_is_current(&s, g1));
    TEST_CHECK(!e528h_wifi_session_can_send(&s, 12, g1));

    e528h_wifi_session_detach_fd(&s);
    TEST_CHECK(s.fd == -1);
    TEST_CHECK(s.closing);

    /* Reconnect increments generation cleanly. */
    uint32_t g2 = e528h_wifi_session_open(&s, 15, 200000ULL);
    TEST_CHECK(g2 == 2U);
    TEST_CHECK(!e528h_wifi_session_is_current(&s, g1));
    TEST_CHECK(e528h_wifi_session_is_current(&s, g2));
    TEST_CHECK(e528h_wifi_session_can_send(&s, 15, g2));
}

static void test_partial_send_deadline_and_abort(void)
{
    fake_clock_reset(1000000ULL);
    uint64_t deadline = fake_clock_now_us() + E528H_WIFI_SEND_DEADLINE_US;
    volatile bool abort_flag = false;

    /* Normal partial writes within wall-clock budget continue. */
    TEST_CHECK(e528h_wifi_send_should_continue(fake_clock_now_us(), deadline, false, &abort_flag));
    fake_clock_advance_us(400000ULL);
    TEST_CHECK(e528h_wifi_send_should_continue(fake_clock_now_us(), deadline, false, &abort_flag));

    /* Stream abort or session closing stops partial-write loop immediately. */
    abort_flag = true;
    TEST_CHECK(!e528h_wifi_send_should_continue(fake_clock_now_us(), deadline, false, &abort_flag));
    abort_flag = false;
    TEST_CHECK(!e528h_wifi_send_should_continue(fake_clock_now_us(), deadline, true, &abort_flag));

    /* Trickle-ACK peer exceeding total deadline fails boundedly (FW-H19). */
    fake_clock_advance_us(400000ULL);
    TEST_CHECK(!e528h_wifi_send_should_continue(fake_clock_now_us(), deadline, false, &abort_flag));
    fake_clock_advance_us(100000ULL);
    TEST_CHECK(!e528h_wifi_send_should_continue(fake_clock_now_us(), deadline, false, NULL));
}

static void test_continuous_load_select_plan_no_starvation(void)
{
    /* FW-H18: even when TCP client is continuously readable, UDP discovery and
     * listener handover MUST be scheduled on the same iteration. */
    e528h_wifi_poll_actions_t act = e528h_wifi_plan_poll_actions(3, true, true, true);
    TEST_CHECK(act.handle_udp);
    TEST_CHECK(act.handle_accept);
    TEST_CHECK(act.handle_client_rx);
    TEST_CHECK(!act.check_ip_change);

    /* Timeout triggers IP check and no socket reads. */
    act = e528h_wifi_plan_poll_actions(0, false, false, false);
    TEST_CHECK(!act.handle_udp);
    TEST_CHECK(!act.handle_accept);
    TEST_CHECK(!act.handle_client_rx);
    TEST_CHECK(act.check_ip_change);

    /* Error produces no work. */
    act = e528h_wifi_plan_poll_actions(-1, true, true, true);
    TEST_CHECK(!act.handle_udp);
    TEST_CHECK(!act.handle_accept);
    TEST_CHECK(!act.handle_client_rx);
    TEST_CHECK(!act.check_ip_change);
}

static void test_stale_takeover_and_partial_rx_timeout(void)
{
    /* Active stream blocks stale handover even past 2.5 s. */
    TEST_CHECK(!e528h_wifi_session_allow_takeover(9, false, true, 1000ULL, 1000ULL + E528H_WIFI_STALE_TAKEOVER_US,
                                                  E528H_WIFI_STALE_TAKEOVER_US));
    /* Closing or detached session rejects takeover. */
    TEST_CHECK(!e528h_wifi_session_allow_takeover(9, true, false, 1000ULL, 1000ULL + E528H_WIFI_STALE_TAKEOVER_US,
                                                  E528H_WIFI_STALE_TAKEOVER_US));
    TEST_CHECK(!e528h_wifi_session_allow_takeover(-1, false, false, 1000ULL, 1000ULL + E528H_WIFI_STALE_TAKEOVER_US,
                                                  E528H_WIFI_STALE_TAKEOVER_US));
    /* Below stale threshold: reject takeover. */
    TEST_CHECK(!e528h_wifi_session_allow_takeover(9, false, false, 1000ULL,
                                                  1000ULL + E528H_WIFI_STALE_TAKEOVER_US - 1ULL,
                                                  E528H_WIFI_STALE_TAKEOVER_US));
    /* At/above stale threshold with no active stream: allow takeover. */
    TEST_CHECK(e528h_wifi_session_allow_takeover(9, false, false, 1000ULL,
                                                 1000ULL + E528H_WIFI_STALE_TAKEOVER_US,
                                                 E528H_WIFI_STALE_TAKEOVER_US));

    /* Partial TCP frame timeout does not falsely fire on UDP wakeups at 50 ms. */
    TEST_CHECK(!e528h_wifi_partial_rx_timed_out(0U, 1000ULL, 900000ULL, E528H_WIFI_PARTIAL_RX_TIMEOUT_US));
    TEST_CHECK(!e528h_wifi_partial_rx_timed_out(4U, 1000ULL, 51000ULL, E528H_WIFI_PARTIAL_RX_TIMEOUT_US));
    TEST_CHECK(e528h_wifi_partial_rx_timed_out(4U, 1000ULL, 501000ULL, E528H_WIFI_PARTIAL_RX_TIMEOUT_US));
}

static void test_framing_and_worker_validation(void)
{
    uint8_t hdr[8] = {'D', 'A', 'P', 0U, 0x00U, 0x04U, E528H_WIFI_TCP_TYPE_REQUEST, 0U};
    uint8_t type = 0U;
    uint16_t len = 0U;
    TEST_CHECK(e528h_wifi_parse_req_header(hdr, 1024U, &type, &len) == E528H_WIFI_HDR_OK);
    TEST_CHECK(type == E528H_WIFI_TCP_TYPE_REQUEST);
    TEST_CHECK(len == 1024U);

    hdr[6] = E528H_WIFI_TCP_TYPE_STREAM_CTRL_REQ;
    hdr[4] = 0x10U;
    hdr[5] = 0x00U;
    TEST_CHECK(e528h_wifi_parse_req_header(hdr, 1024U, &type, &len) == E528H_WIFI_HDR_OK);
    TEST_CHECK(type == E528H_WIFI_TCP_TYPE_STREAM_CTRL_REQ);
    TEST_CHECK(len == 16U);

    /* Reject bad sig, bad type, bad flags, zero len, oversized len. */
    hdr[0] = 'X';
    TEST_CHECK(e528h_wifi_parse_req_header(hdr, 1024U, NULL, NULL) == E528H_WIFI_HDR_BAD_SIG);
    hdr[0] = 'D';
    hdr[6] = E528H_WIFI_TCP_TYPE_RESPONSE;
    TEST_CHECK(e528h_wifi_parse_req_header(hdr, 1024U, NULL, NULL) == E528H_WIFI_HDR_BAD_TYPE);
    hdr[6] = E528H_WIFI_TCP_TYPE_REQUEST;
    hdr[7] = 1U;
    TEST_CHECK(e528h_wifi_parse_req_header(hdr, 1024U, NULL, NULL) == E528H_WIFI_HDR_BAD_FLAGS);
    hdr[7] = 0U;
    hdr[4] = 0U;
    hdr[5] = 0U;
    TEST_CHECK(e528h_wifi_parse_req_header(hdr, 1024U, NULL, NULL) == E528H_WIFI_HDR_BAD_LEN);
    hdr[4] = 0x01U;
    hdr[5] = 0x04U;
    TEST_CHECK(e528h_wifi_parse_req_header(hdr, 1024U, NULL, NULL) == E528H_WIFI_HDR_BAD_LEN);

    /* Audit row 301: secondary worker-side message bounds validation. */
    TEST_CHECK(e528h_wifi_validate_cmd_msg(4U + 16U, 4U, E528H_WIFI_TCP_TYPE_REQUEST, 16U, 1024U));
    TEST_CHECK(e528h_wifi_validate_cmd_msg(4U + 1024U, 4U, E528H_WIFI_TCP_TYPE_STREAM_CTRL_REQ, 1024U, 1024U));
    TEST_CHECK(!e528h_wifi_validate_cmd_msg(3U, 4U, E528H_WIFI_TCP_TYPE_REQUEST, 1U, 1024U));
    TEST_CHECK(!e528h_wifi_validate_cmd_msg(4U + 15U, 4U, E528H_WIFI_TCP_TYPE_REQUEST, 16U, 1024U));
    TEST_CHECK(!e528h_wifi_validate_cmd_msg(4U + 0U, 4U, E528H_WIFI_TCP_TYPE_REQUEST, 0U, 1024U));
    TEST_CHECK(!e528h_wifi_validate_cmd_msg(4U + 1025U, 4U, E528H_WIFI_TCP_TYPE_REQUEST, 1025U, 1024U));
    TEST_CHECK(!e528h_wifi_validate_cmd_msg(4U + 8U, 4U, E528H_WIFI_TCP_TYPE_STREAM_DATA, 8U, 1024U));

    /* V3 STATUS_REQ (type=6) requires zero-length payload. */
    uint8_t status_hdr[8] = {'D', 'A', 'P', 0U, 0x00U, 0x00U, E528H_WIFI_TCP_TYPE_STATUS_REQ, 0U};
    TEST_CHECK(e528h_wifi_parse_req_header(status_hdr, 1024U, &type, &len) == E528H_WIFI_HDR_OK);
    TEST_CHECK(type == E528H_WIFI_TCP_TYPE_STATUS_REQ && len == 0U);
    status_hdr[4] = 1U;
    TEST_CHECK(e528h_wifi_parse_req_header(status_hdr, 1024U, NULL, NULL) == E528H_WIFI_HDR_BAD_LEN);
    TEST_CHECK(e528h_wifi_validate_cmd_msg(4U, 4U, E528H_WIFI_TCP_TYPE_STATUS_REQ, 0U, 1024U));
    TEST_CHECK(!e528h_wifi_validate_cmd_msg(5U, 4U, E528H_WIFI_TCP_TYPE_STATUS_REQ, 1U, 1024U));
}

static void test_nv_clear_failure_preserves_saved_flag(void)
{
    /* FW-M12: saved flag clears ONLY when NV overwrite actually succeeds. */
    TEST_CHECK(!e528h_wifi_nv_apply_clear_result(true, true));
    TEST_CHECK(!e528h_wifi_nv_apply_clear_result(false, true));
    TEST_CHECK(e528h_wifi_nv_apply_clear_result(true, false));
    TEST_CHECK(!e528h_wifi_nv_apply_clear_result(false, false));
}

int main(void)
{
    bool save = true;
    TEST_CHECK(e528h_wifi_parse_save("OPEN", NULL, &save) && !save);
    TEST_CHECK(e528h_wifi_parse_save("1234ABCD", NULL, &save) && !save);
    TEST_CHECK(e528h_wifi_parse_save("1234ABCD", "SAVE", &save) && save);
    TEST_CHECK(e528h_wifi_parse_save("save", NULL, &save) && save);
    TEST_CHECK(e528h_wifi_parse_save("OPEN", "SAVE", &save) && save);
    TEST_CHECK(!e528h_wifi_parse_save("OPEN", "invalid", &save));
    test_session_lifecycle_and_shutdown_before_detach();
    test_partial_send_deadline_and_abort();
    test_continuous_load_select_plan_no_starvation();
    test_stale_takeover_and_partial_rx_timeout();
    test_framing_and_worker_validation();
    test_nv_clear_failure_preserves_saved_flag();
    return 0;
}
