/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdint.h>
#include <string.h>
#include "protocol/bin_frame.h"
#include "test_assert.h"
#include "transport/uart0_state.h"

static void test_crc16_and_frame_encode(void)
{
    const uint8_t check_vec[] = "123456789";
    TEST_CHECK(e528h_bin_crc16_update(0xFFFFU, check_vec, 9U) == 0x29B1U);

    uint8_t wire[E528H_BIN_FRAME_MAX_SIZE];
    const uint8_t payload[3] = { 0x11U, 0x22U, 0x33U };
    uint16_t wire_len =
        e528h_bin_encode_frame(wire, E528H_BIN_CMD_DAP_WIRED, E528H_BIN_FLAG_NATIVE_DAP, 0x0042U, payload, 3U);
    TEST_CHECK(wire_len == E528H_BIN_HEADER_SIZE + 3U + E528H_BIN_CRC_SIZE);

    e528h_bin_parser_t parser;
    e528h_bin_parser_reset(&parser);
    e528h_bin_frame_view_t view;
    e528h_bin_parse_event_t ev = E528H_BIN_EVENT_NONE;
    for (uint16_t i = 0U; i < wire_len; i++) {
        ev = e528h_bin_parser_feed_byte(&parser, wire[i], &view);
        if (i + 1U < wire_len) {
            TEST_CHECK(ev == E528H_BIN_EVENT_NONE);
        }
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_FRAME_OK);
    TEST_CHECK(view.type == E528H_BIN_CMD_DAP_WIRED);
    TEST_CHECK(view.native);
    TEST_CHECK(view.seq == 0x0042U);
    TEST_CHECK(view.len == 3U);
    TEST_CHECK(memcmp(view.payload, payload, 3U) == 0);

    /* In-place stream frame encoding produces valid CRC and header. */
    uint8_t raw[E528H_BIN_HEADER_SIZE + 6U + E528H_BIN_CRC_SIZE];
    (void)memcpy(raw + E528H_BIN_HEADER_SIZE, "STREAM", 6U);
    uint32_t slen = e528h_bin_encode_stream_inplace(raw, 7U, 6U);
    TEST_CHECK(slen == 16U);
    for (uint32_t i = 0U; i < slen; i++) {
        ev = e528h_bin_parser_feed_byte(&parser, raw[i], &view);
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_FRAME_OK);
    TEST_CHECK(view.type == E528H_BIN_CMD_STREAM_DATA && view.seq == 7U && view.len == 6U);
}

static void test_parser_resync_on_crc_timeout_and_trailing_magic(void)
{
    uint8_t valid[E528H_BIN_FRAME_MAX_SIZE];
    const uint8_t p1[2] = { 0xAAU, 0xBBU };
    uint16_t valid_len = e528h_bin_encode_frame(valid, E528H_BIN_CMD_PING, 0U, 9U, p1, 2U);

    /* 1. Corrupt frame whose body contains an embedded valid frame starting with A5 5A (FW-M6). */
    e528h_bin_parser_t parser;
    e528h_bin_parser_reset(&parser);
    e528h_bin_frame_view_t view;

    uint8_t stream[64];
    uint16_t pos = 0U;
    stream[pos++] = E528H_BIN_MAGIC_0;
    stream[pos++] = E528H_BIN_MAGIC_1;
    stream[pos++] = E528H_BIN_CMD_DAP_WIRED;
    stream[pos++] = 0U;
    e528h_put_u16_le(stream + pos, 3U);
    pos += 2U;
    e528h_put_u16_le(stream + pos, (uint16_t)(valid_len + 2U));
    pos += 2U;
    stream[pos++] = 0x01U;
    stream[pos++] = 0x02U;
    (void)memcpy(stream + pos, valid, valid_len);
    pos = (uint16_t)(pos + valid_len);
    stream[pos++] = 0xFFU; /* Bad CRC bytes */
    stream[pos++] = 0xFFU;

    bool saw_crc_err = false;
    bool saw_recovered = false;
    for (uint16_t i = 0U; i < pos; i++) {
        e528h_bin_parse_event_t ev = e528h_bin_parser_feed_byte(&parser, stream[i], &view);
        if (ev == E528H_BIN_EVENT_CRC_ERR) {
            saw_crc_err = true;
            TEST_CHECK(view.type == E528H_BIN_CMD_DAP_WIRED && view.seq == 3U);
        }
        while (parser.resync_pos < parser.resync_len) {
            e528h_bin_parse_event_t rev = e528h_bin_parser_feed_resync(&parser, &view);
            if (rev == E528H_BIN_EVENT_FRAME_OK) {
                saw_recovered = true;
                TEST_CHECK(view.type == E528H_BIN_CMD_PING && view.seq == 9U && view.len == 2U);
            }
        }
    }
    TEST_CHECK(saw_crc_err && saw_recovered);

    /* 2. Partial body timeout emits NACK for allowed commands AND resyncs embedded valid frame (FW-M6). */
    e528h_bin_parser_reset(&parser);
    uint8_t partial[32];
    pos = 0U;
    partial[pos++] = E528H_BIN_MAGIC_0;
    partial[pos++] = E528H_BIN_MAGIC_1;
    partial[pos++] = E528H_BIN_CMD_DAP_SLE;
    partial[pos++] = 0U;
    e528h_put_u16_le(partial + pos, 11U);
    pos += 2U;
    e528h_put_u16_le(partial + pos, 40U); /* Truncated: fewer than 42 bytes will arrive */
    pos += 2U;
    partial[pos++] = 0x00U;
    (void)memcpy(partial + pos, valid, valid_len);
    pos = (uint16_t)(pos + valid_len);
    for (uint16_t i = 0U; i < pos; i++) {
        TEST_CHECK(e528h_bin_parser_feed_byte(&parser, partial[i], &view) == E528H_BIN_EVENT_NONE);
    }
    uint8_t nack_type = 0U;
    uint16_t nack_seq = 0U;
    TEST_CHECK(e528h_bin_parser_handle_timeout(&parser, &nack_type, &nack_seq));
    TEST_CHECK(nack_type == E528H_BIN_CMD_DAP_SLE && nack_seq == 11U);
    saw_recovered = false;
    while (parser.resync_pos < parser.resync_len) {
        if (e528h_bin_parser_feed_resync(&parser, &view) == E528H_BIN_EVENT_FRAME_OK) {
            saw_recovered = (view.type == E528H_BIN_CMD_PING && view.seq == 9U);
        }
    }
    TEST_CHECK(saw_recovered);

    /* 3. STREAM_DATA (0x0A) and TRANSFER_ABORT (0x0D) must NOT emit NACKs (FW-M6). */
    TEST_CHECK(!e528h_bin_cmd_allows_nack(E528H_BIN_CMD_STREAM_DATA));
    TEST_CHECK(!e528h_bin_cmd_allows_nack(E528H_BIN_CMD_TRANSFER_ABORT));
    TEST_CHECK(e528h_bin_cmd_allows_nack(E528H_BIN_CMD_DAP_WIRED));
    TEST_CHECK(e528h_bin_cmd_allows_nack(E528H_BIN_CMD_REBOOT));

    /* 4. Trailing 0xA5 at end of corrupt body followed by 0x5A... recovers next frame. */
    e528h_bin_parser_reset(&parser);
    uint8_t bad_trailing[16] = {
        E528H_BIN_MAGIC_0, E528H_BIN_MAGIC_1, E528H_BIN_CMD_PING, 0U, 1U, 0U, 1U, 0U, 0x00U, 0x00U, E528H_BIN_MAGIC_0,
    };
    e528h_bin_parse_event_t ev = E528H_BIN_EVENT_NONE;
    for (uint16_t i = 0U; i < 11U; i++) {
        ev = e528h_bin_parser_feed_byte(&parser, bad_trailing[i], &view);
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_CRC_ERR);
    TEST_CHECK(parser.resync_len == 1U && parser.resync_buf[0] == E528H_BIN_MAGIC_0);
    TEST_CHECK(e528h_bin_parser_feed_resync(&parser, &view) == E528H_BIN_EVENT_NONE);
    TEST_CHECK(parser.state == E528H_BIN_PARSE_MAGIC_1);
    for (uint16_t i = 1U; i < valid_len; i++) {
        ev = e528h_bin_parser_feed_byte(&parser, valid[i], &view);
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_FRAME_OK && view.seq == 9U);
}

static void test_at_escape_and_enter_guard(void)
{
    e528h_bin_parser_t parser;
    e528h_bin_parser_reset(&parser);
    e528h_bin_frame_view_t view;

    const char *esc = "at+e5";
    e528h_bin_parse_event_t ev = E528H_BIN_EVENT_NONE;
    for (size_t i = 0U; esc[i] != '\0'; i++) {
        ev = e528h_bin_parser_feed_byte(&parser, (uint8_t)esc[i], &view);
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_AT_ESCAPE);

    /* Re-entry guard rejects second enter while already pending or active (FW-M3). */
    volatile uint32_t pending = 0U;
    TEST_CHECK(e528h_uart_enter_try_schedule(false, &pending, 921600U));
    TEST_CHECK(pending == 921600U);
    TEST_CHECK(!e528h_uart_enter_try_schedule(false, &pending, 1500000U));
    TEST_CHECK(pending == 921600U);
    pending = 0U;
    TEST_CHECK(!e528h_uart_enter_try_schedule(true, &pending, 921600U));
}

static void test_pipeline_wired_inflight_and_ctrl_seq(void)
{
    e528h_bin_pipeline_t pipe;
    e528h_bin_pipeline_reset(&pipe);

    /* Armed at seq=1 -> advance to expecting 2. */
    e528h_bin_pipeline_advance_seq(&pipe, 1U);
    TEST_CHECK(pipe.seq_armed && pipe.expected_seq == 2U);

    /* Wired in-flight duplicate tracking prevents false CRC_ERR while slow SWD executes (FW-H5). */
    TEST_CHECK(e528h_bin_pipeline_wired_mark_inflight(&pipe, 2U));
    TEST_CHECK(e528h_bin_pipeline_wired_is_inflight(&pipe, 2U));
    e528h_bin_pipeline_wired_clear_inflight(&pipe, 2U);
    TEST_CHECK(!e528h_bin_pipeline_wired_is_inflight(&pipe, 2U));

    /* Control commands reject stale seq and out-of-order seq when commands are in flight (FW-M7). */
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 1U, true, false) == E528H_BIN_SEQ_MISMATCH);
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 5U, true, true) == E528H_BIN_SEQ_MISMATCH);
    /* Forward resync allowed when idle; exact expected seq always allowed. */
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 5U, true, false) == E528H_BIN_SEQ_OK);
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 2U, true, true) == E528H_BIN_SEQ_OK);

    /* Data sequence gap NACK fires only once per gap. */
    bool nack_expected = false;
    uint16_t exp = 0U;
    TEST_CHECK(e528h_bin_pipeline_check_data_seq(&pipe, 4U, &nack_expected, &exp) == E528H_BIN_SEQ_MISMATCH);
    TEST_CHECK(nack_expected && exp == 2U);
    TEST_CHECK(e528h_bin_pipeline_check_data_seq(&pipe, 5U, &nack_expected, &exp) == E528H_BIN_SEQ_MISMATCH);
    TEST_CHECK(!nack_expected);

    /* Reply cache hit for control and DAP retries. */
    const uint8_t rsp[2] = { 0xDEU, 0xADU };
    e528h_bin_pipeline_store_cache(&pipe, E528H_BIN_CMD_SET_ROLE, 2U, E528H_BIN_STATUS_OK, rsp, 2U);
    uint8_t status = 0xFFU;
    uint16_t len = 0U;
    uint8_t out[DAP_PACKET_SIZE];
    TEST_CHECK(e528h_bin_pipeline_lookup_cache(&pipe, E528H_BIN_CMD_SET_ROLE, 2U, &status, &len, out));
    TEST_CHECK(status == E528H_BIN_STATUS_OK && len == 2U && out[0] == 0xDEU && out[1] == 0xADU);

    /* SLE in-flight expiration frees stale slots. */
    TEST_CHECK(e528h_bin_pipeline_sle_mark_inflight(&pipe, E528H_BIN_CMD_DAP_SLE, 3U, 0x1001U, 0x00U, 1U, 1000ULL));
    TEST_CHECK(e528h_bin_pipeline_sle_has_active(&pipe, 500000ULL));
    TEST_CHECK(!e528h_bin_pipeline_sle_has_active(&pipe, 1000ULL + E528H_BIN_INFLIGHT_EXPIRE_US + 1ULL));
}

int main(void)
{
    test_crc16_and_frame_encode();
    test_parser_resync_on_crc_timeout_and_trailing_magic();
    test_at_escape_and_enter_guard();
    test_pipeline_wired_inflight_and_ctrl_seq();
    return 0;
}
