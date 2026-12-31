/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "transport/uart_bridge_state.h"
#include "test_assert.h"

typedef struct {
    uint32_t at_begins;
    uint32_t at_emits;
    uint8_t at_buf[512];
    uint16_t at_len;
    uint8_t pass_buf[512];
    uint16_t pass_len;
} split_capture_t;

static void cap_on_at_begin(void *ctx)
{
    split_capture_t *cap = (split_capture_t *)ctx;
    cap->at_begins++;
}

static void cap_emit_at(void *ctx, const uint8_t *data, uint16_t len)
{
    split_capture_t *cap = (split_capture_t *)ctx;
    cap->at_emits++;
    TEST_CHECK((uint32_t)cap->at_len + (uint32_t)len <= sizeof(cap->at_buf));
    (void)memcpy(cap->at_buf + cap->at_len, data, len);
    cap->at_len = (uint16_t)(cap->at_len + len);
}

static void cap_emit_pass(void *ctx, const uint8_t *data, uint16_t len)
{
    split_capture_t *cap = (split_capture_t *)ctx;
    TEST_CHECK((uint32_t)cap->pass_len + (uint32_t)len <= sizeof(cap->pass_buf));
    (void)memcpy(cap->pass_buf + cap->pass_len, data, len);
    cap->pass_len = (uint16_t)(cap->pass_len + len);
}

static const e528h_uart0_splitter_cbs_t g_cap_cbs = {
    .on_at_begin = cap_on_at_begin,
    .emit_at = cap_emit_at,
    .emit_pass = cap_emit_pass,
};

static void test_byte_ring_wraparound_and_limits(void)
{
    uint8_t storage[16];
    e528h_byte_ring_t ring;
    e528h_byte_ring_init(&ring, storage, sizeof(storage));
    TEST_CHECK(!e528h_byte_ring_has_data(&ring));

    /* Capacity is size - 1 = 15 bytes (keep NUL-terminated char literal for GCC 15 & MSVC). */
    const char src_str[] = "0123456789ABCDEFGHIJ";
    const uint8_t *src = (const uint8_t *)src_str;
    TEST_CHECK(e528h_byte_ring_push(&ring, src, 20U) == 15U);
    TEST_CHECK(e528h_byte_ring_has_data(&ring));

    /* Peek leaves tail untouched so failed TX can retry without data loss. */
    uint8_t out[16];
    TEST_CHECK(e528h_byte_ring_peek(&ring, out, 10U) == 10U);
    TEST_CHECK(memcmp(out, "0123456789", 10U) == 0);
    TEST_CHECK(e528h_byte_ring_peek(&ring, out, 10U) == 10U);
    TEST_CHECK(memcmp(out, "0123456789", 10U) == 0);
    e528h_byte_ring_consume(&ring, 10U);

    /* Push across ring wrap-around boundary, then peek + consume cleanly. */
    TEST_CHECK(e528h_byte_ring_push(&ring, (const uint8_t *)"abcdefghij", 10U) == 10U);
    TEST_CHECK(e528h_byte_ring_peek(&ring, out, sizeof(out)) == 15U);
    TEST_CHECK(memcmp(out, "ABCDEabcdefghij", 15U) == 0);
    e528h_byte_ring_consume(&ring, 5U);
    TEST_CHECK(e528h_byte_ring_pop(&ring, out, sizeof(out)) == 10U);
    TEST_CHECK(memcmp(out, "abcdefghij", 10U) == 0);
    TEST_CHECK(!e528h_byte_ring_has_data(&ring));

    /* Non-power-of-two size is rejected safely. */
    e528h_byte_ring_init(&ring, storage, 12U);
    TEST_CHECK(e528h_byte_ring_push(&ring, src, 4U) == 0U);
}

static void test_splitter_routes_at_and_passthrough(void)
{
    e528h_uart0_splitter_t sp;
    split_capture_t cap;
    e528h_uart0_splitter_init(&sp);
    (void)memset(&cap, 0, sizeof(cap));

    /* 1. Plain text & binary bytes pass straight through. */
    const uint8_t raw[] = { 'h', 'e', 'l', 'l', 'o', 0x00U, 0xA5U, 0x5AU, '\r', '\n' };
    e528h_uart0_splitter_feed(&sp, raw, sizeof(raw), 1000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(cap.at_begins == 0U && cap.at_len == 0U);
    TEST_CHECK(cap.pass_len == sizeof(raw) && memcmp(cap.pass_buf, raw, sizeof(raw)) == 0);

    /* 2. Target MCU's own AT commands (not AT+E5 / AT+RST) pass straight through! */
    (void)memset(&cap, 0, sizeof(cap));
    const char target_at[] = "AT\r\nAT+CGMI\r\nAT+E4=1\r\n";
    e528h_uart0_splitter_feed(&sp, (const uint8_t *)target_at, (uint16_t)(sizeof(target_at) - 1U),
                              2000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(cap.at_begins == 0U && cap.at_len == 0U);
    TEST_CHECK(cap.pass_len == sizeof(target_at) - 1U &&
               memcmp(cap.pass_buf, target_at, sizeof(target_at) - 1U) == 0);

    /* 3. Near-DAP AT+E5... (byte-by-byte with CRLF) emits as a single atomic AT line. */
    (void)memset(&cap, 0, sizeof(cap));
    const char host_cmd1[] = "AT+E5STAT?\r\n";
    for (size_t i = 0U; i < sizeof(host_cmd1) - 1U; i++) {
        e528h_uart0_splitter_feed(&sp, (const uint8_t *)&host_cmd1[i], 1U, 10000ULL + i * 100ULL, &g_cap_cbs, &cap);
    }
    TEST_CHECK(cap.at_begins == 1U && cap.at_emits == 1U && cap.pass_len == 0U);
    TEST_CHECK(cap.at_len == sizeof(host_cmd1) - 1U &&
               memcmp(cap.at_buf, host_cmd1, sizeof(host_cmd1) - 1U) == 0);

    /* Lowercase at+rst followed immediately by passthrough data emits atomically in one chunk. */
    (void)memset(&cap, 0, sizeof(cap));
    const char mixed[] = "at+rst\r\nxyz";
    e528h_uart0_splitter_feed(&sp, (const uint8_t *)mixed, (uint16_t)(sizeof(mixed) - 1U), 20000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(cap.at_begins == 1U && cap.at_emits == 1U);
    TEST_CHECK(cap.at_len == 8U && memcmp(cap.at_buf, "at+rst\r\n", 8U) == 0);
    TEST_CHECK(cap.pass_len == 3U && memcmp(cap.pass_buf, "xyz", 3U) == 0);

    /* 4. Repeated leading 'A' before AT+E5 flushes first 'A' to passthrough and catches AT+E5 cleanly. */
    (void)memset(&cap, 0, sizeof(cap));
    const char rep_a[] = "AAT+E5BIN=2000000\r\n";
    e528h_uart0_splitter_feed(&sp, (const uint8_t *)rep_a, (uint16_t)(sizeof(rep_a) - 1U), 30000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(cap.at_begins == 1U && cap.at_emits == 1U);
    TEST_CHECK(cap.pass_len == 1U && cap.pass_buf[0] == 'A');
    TEST_CHECK(cap.at_len == sizeof(rep_a) - 2U && memcmp(cap.at_buf, "AT+E5BIN=2000000\r\n", sizeof(rep_a) - 2U) == 0);

    /* 5. Isolated 'A' flushes to passthrough after 25 ms timeout. */
    (void)memset(&cap, 0, sizeof(cap));
    const uint8_t lone_a = 'A';
    e528h_uart0_splitter_feed(&sp, &lone_a, 1U, 100000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(cap.pass_len == 0U && e528h_uart0_splitter_pending_timeout(&sp));
    e528h_uart0_splitter_poll(&sp, 120000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(cap.pass_len == 0U);
    e528h_uart0_splitter_poll(&sp, 125000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(cap.pass_len == 1U && cap.pass_buf[0] == 'A' && !e528h_uart0_splitter_pending_timeout(&sp));

    /* 6. Stale incomplete AT line discards cleanly after 500 ms without emitting partial bytes to AT. */
    (void)memset(&cap, 0, sizeof(cap));
    const char half_at[] = "AT+E5ST";
    e528h_uart0_splitter_feed(&sp, (const uint8_t *)half_at, (uint16_t)(sizeof(half_at) - 1U),
                              200000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(sp.state == E528H_SPLIT_AT_LINE && cap.at_len == 0U && cap.at_emits == 0U);
    e528h_uart0_splitter_poll(&sp, 700000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(sp.state == E528H_SPLIT_PASS && cap.at_len == 0U && cap.at_emits == 0U);

    /* Next valid AT command immediately after stale timeout dispatches cleanly. */
    e528h_uart0_splitter_feed(&sp, (const uint8_t *)host_cmd1, (uint16_t)(sizeof(host_cmd1) - 1U),
                              710000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(cap.at_emits == 1U && cap.at_len == sizeof(host_cmd1) - 1U &&
               memcmp(cap.at_buf, host_cmd1, sizeof(host_cmd1) - 1U) == 0);

    /* 7. CR-only AT command flushes after 3 ms CRLF wait or immediately on non-LF byte. */
    (void)memset(&cap, 0, sizeof(cap));
    const char cr_only[] = "AT+E5STAT?\r";
    e528h_uart0_splitter_feed(&sp, (const uint8_t *)cr_only, (uint16_t)(sizeof(cr_only) - 1U),
                              800000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(sp.state == E528H_SPLIT_AT_WAIT_LF && cap.at_emits == 0U);
    e528h_uart0_splitter_poll(&sp, 803000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(sp.state == E528H_SPLIT_PASS && cap.at_emits == 1U &&
               cap.at_len == sizeof(cr_only) - 1U && memcmp(cap.at_buf, cr_only, sizeof(cr_only) - 1U) == 0);

    (void)memset(&cap, 0, sizeof(cap));
    const char cr_plus_pass[] = "AT+RST\rhi";
    e528h_uart0_splitter_feed(&sp, (const uint8_t *)cr_plus_pass, (uint16_t)(sizeof(cr_plus_pass) - 1U),
                              810000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(cap.at_emits == 1U && cap.at_len == 7U && memcmp(cap.at_buf, "AT+RST\r", 7U) == 0);
    TEST_CHECK(cap.pass_len == 2U && memcmp(cap.pass_buf, "hi", 2U) == 0);

    /* 8. Oversized non-terminated AT+E5 stream aborts cleanly without emitting garbage to AT. */
    (void)memset(&cap, 0, sizeof(cap));
    uint8_t noise[270];
    (void)memcpy(noise, "AT+E5", 5U);
    (void)memset(noise + 5U, 'Z', sizeof(noise) - 5U);
    e528h_uart0_splitter_feed(&sp, noise, (uint16_t)sizeof(noise), 900000ULL, &g_cap_cbs, &cap);
    TEST_CHECK(sp.state == E528H_SPLIT_PASS && cap.at_emits == 0U && cap.at_len == 0U);
}

static void test_bridge_routing_and_coexistence_policy(void)
{
    e528h_uart_bridge_policy_t pol;
    e528h_uart_bridge_policy_init(&pol);

    /* WIRED idle: full local bidirectional bridge. */
    e528h_uart_bridge_routes_t r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_WIRED, false, E528H_DAP_NONE, E528H_DAP_NONE, false, false, 1000000ULL);
    TEST_CHECK(r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_LOCAL &&
               r.uart0_rx_route == E528H_UART_ROUTE_LOCAL && r.uart0_tx_from_bridge_allowed);

    /* Binary mode or SWD owner or active stream disables UART bridge completely. */
    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_WIRED, true, E528H_DAP_NONE, E528H_DAP_NONE, false, false, 1000000ULL);
    TEST_CHECK(!r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_NONE && !r.uart0_tx_from_bridge_allowed);

    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_WIRED, false, E528H_STREAM_SINK_UART, E528H_DAP_NONE, false, false, 1000000ULL);
    TEST_CHECK(!r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_NONE);

    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_WIRED, false, E528H_DAP_NONE, E528H_STREAM_SINK_UART, false, false, 1000000ULL);
    TEST_CHECK(!r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_NONE);

    /* WIFI mode never enables UART2 passthrough. */
    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_WIFI, false, E528H_DAP_NONE, E528H_DAP_NONE, false, true, 1000000ULL);
    TEST_CHECK(!r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_NONE &&
               r.uart0_rx_route == E528H_UART_ROUTE_NONE && !r.uart0_tx_from_bridge_allowed);

    /* AT guard mutes UART2->UART0 output and injects CRLF if last raw TX lacked a newline. */
    e528h_uart_bridge_policy_note_uart0_tx(&pol, (const uint8_t *)"partial", 7U);
    e528h_uart_bridge_policy_note_at(&pol, 2000000ULL);
    TEST_CHECK(e528h_uart_bridge_policy_take_newline_needed(&pol));
    TEST_CHECK(!e528h_uart_bridge_policy_take_newline_needed(&pol));
    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_WIRED, false, E528H_DAP_NONE, E528H_DAP_NONE, false, false, 3000000ULL);
    TEST_CHECK(r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_NONE && !r.uart0_tx_from_bridge_allowed);
    /* After 2 s AT guard expires, UART2->UART0 resumes automatically. */
    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_WIRED, false, E528H_DAP_NONE, E528H_DAP_NONE, false, false, 4000000ULL);
    TEST_CHECK(r.uart2_rx_route == E528H_UART_ROUTE_LOCAL && r.uart0_tx_from_bridge_allowed);

    /* SLE mode: requires link_ready, routes symmetrically over SLE air frames. */
    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_SLE, false, E528H_DAP_NONE, E528H_DAP_NONE, false, false, 5000000ULL);
    TEST_CHECK(!r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_NONE);

    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_SLE, false, E528H_DAP_NONE, E528H_DAP_NONE, false, true, 5000000ULL);
    TEST_CHECK(r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_SLE &&
               r.uart0_rx_route == E528H_UART_ROUTE_SLE && r.uart0_tx_from_bridge_allowed && r.sle_to_uart2_allowed);

    /* SLE PAUSE/RESUME retry state machine: uncommitted ctrl keeps retrying until confirmed. */
    TEST_CHECK(e528h_uart_bridge_policy_next_sle_ctrl(&pol, E528H_MODE_SLE, true, false, 5000000ULL) ==
               E528H_SLE_CTRL_NONE);
    e528h_uart_bridge_policy_note_at(&pol, 5000000ULL);
    TEST_CHECK(e528h_uart_bridge_policy_next_sle_ctrl(&pol, E528H_MODE_SLE, true, false, 5000000ULL) ==
               E528H_SLE_CTRL_SEND_PAUSE);
    /* Simulate failed PAUSE TX (no commit): still requests PAUSE on next check / bin_enter. */
    TEST_CHECK(e528h_uart_bridge_policy_next_sle_ctrl(&pol, E528H_MODE_SLE, true, true, 5010000ULL) ==
               E528H_SLE_CTRL_SEND_PAUSE);
    e528h_uart_bridge_policy_commit_sle_ctrl(&pol, E528H_SLE_CTRL_SEND_PAUSE);
    TEST_CHECK(e528h_uart_bridge_policy_next_sle_ctrl(&pol, E528H_MODE_SLE, true, true, 5020000ULL) ==
               E528H_SLE_CTRL_NONE);
    /* After AT guard expires and idle, requests RESUME and retries until committed. */
    TEST_CHECK(e528h_uart_bridge_policy_next_sle_ctrl(&pol, E528H_MODE_SLE, true, false, 7100000ULL) ==
               E528H_SLE_CTRL_SEND_RESUME);
    TEST_CHECK(e528h_uart_bridge_policy_next_sle_ctrl(&pol, E528H_MODE_SLE, true, false, 7120000ULL) ==
               E528H_SLE_CTRL_SEND_RESUME);
    e528h_uart_bridge_policy_commit_sle_ctrl(&pol, E528H_SLE_CTRL_SEND_RESUME);
    TEST_CHECK(e528h_uart_bridge_policy_next_sle_ctrl(&pol, E528H_MODE_SLE, true, false, 7140000ULL) ==
               E528H_SLE_CTRL_NONE);

    /* SLE remote PAUSE stops UART2 air TX until RESUME or disconnect. */
    e528h_uart_bridge_policy_on_sle_ctrl(&pol, true);
    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_SLE, false, E528H_DAP_NONE, E528H_DAP_NONE, false, true, 8000000ULL);
    TEST_CHECK(!r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_NONE && !r.sle_to_uart2_allowed);

    e528h_uart_bridge_policy_on_sle_ctrl(&pol, false);
    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_SLE, false, E528H_DAP_NONE, E528H_DAP_NONE, false, true, 8000000ULL);
    TEST_CHECK(r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_SLE);

    /* Implicit legacy remote DAP activity pauses UART2 for 2 s and auto-resumes. */
    e528h_uart_bridge_policy_on_remote_dap(&pol, 9000000ULL);
    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_SLE, false, E528H_DAP_NONE, E528H_DAP_NONE, false, true, 10000000ULL);
    TEST_CHECK(!r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_NONE);
    r = e528h_uart_bridge_eval_routes(
        &pol, E528H_MODE_SLE, false, E528H_DAP_NONE, E528H_DAP_NONE, false, true, 11000000ULL);
    TEST_CHECK(r.uart2_hw_wanted && r.uart2_rx_route == E528H_UART_ROUTE_SLE);

    /* SLE disconnect clears remote pause cleanly. */
    e528h_uart_bridge_policy_on_sle_ctrl(&pol, true);
    e528h_uart_bridge_policy_on_sle_disconnect(&pol);
    TEST_CHECK(!e528h_uart_bridge_policy_remote_paused(&pol, 11000000ULL));
}

int main(void)
{
    test_byte_ring_wraparound_and_limits();
    test_splitter_routes_at_and_passthrough();
    test_bridge_routing_and_coexistence_policy();
    (void)printf("test_uart_bridge: PASS\n");
    return 0;
}
