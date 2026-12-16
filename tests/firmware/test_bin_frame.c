/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "protocol/bin_frame.h"
#include "test_assert.h"

static void test_encode_decode_and_inplace_stream(void)
{
    uint8_t wire[E528H_BIN_FRAME_MAX_SIZE];
    const uint8_t payload[5] = { 0x11U, 0x22U, 0x33U, 0x44U, 0x55U };

    uint16_t wire_len = e528h_bin_encode_frame(wire, E528H_BIN_CMD_DAP_WIRED, E528H_BIN_FLAG_NATIVE_DAP, 0x1234U,
                                               payload, sizeof(payload));
    TEST_CHECK(wire_len == E528H_BIN_HEADER_SIZE + sizeof(payload) + E528H_BIN_CRC_SIZE);

    e528h_bin_parser_t parser;
    e528h_bin_parser_reset(&parser);
    e528h_bin_frame_view_t view = {0};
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
    TEST_CHECK(view.seq == 0x1234U);
    TEST_CHECK(view.len == sizeof(payload));
    TEST_CHECK(memcmp(view.payload, payload, sizeof(payload)) == 0);

    /* In-place stream encoding matches generic frame encoding byte-for-byte. */
    uint8_t inplace[E528H_BIN_HEADER_SIZE + sizeof(payload) + E528H_BIN_CRC_SIZE];
    uint8_t generic[E528H_BIN_HEADER_SIZE + sizeof(payload) + E528H_BIN_CRC_SIZE];
    (void)memcpy(inplace + E528H_BIN_HEADER_SIZE, payload, sizeof(payload));
    uint32_t in_len = e528h_bin_encode_stream_inplace(inplace, 0x0042U, sizeof(payload));
    uint16_t gen_len = e528h_bin_encode_frame(generic, E528H_BIN_CMD_STREAM_DATA, E528H_BIN_STATUS_OK, 0x0042U,
                                              payload, sizeof(payload));
    TEST_CHECK(in_len == gen_len);
    TEST_CHECK(memcmp(inplace, generic, gen_len) == 0);
}

static void test_fw_m6_nack_policy_resync_and_timeout(void)
{
    /* NACK must exclude one-way STREAM_DATA and TRANSFER_ABORT (FW-M6). */
    TEST_CHECK(e528h_bin_cmd_allows_nack(E528H_BIN_CMD_PING));
    TEST_CHECK(e528h_bin_cmd_allows_nack(E528H_BIN_CMD_DAP_WIRED));
    TEST_CHECK(e528h_bin_cmd_allows_nack(E528H_BIN_CMD_REBOOT));
    TEST_CHECK(!e528h_bin_cmd_allows_nack(E528H_BIN_CMD_STREAM_DATA));
    TEST_CHECK(!e528h_bin_cmd_allows_nack(E528H_BIN_CMD_TRANSFER_ABORT));
    TEST_CHECK(!e528h_bin_cmd_allows_nack(0x00U));
    TEST_CHECK(!e528h_bin_cmd_allows_nack(0x99U));

    /* Truncated frame containing embedded start of next valid frame recovers via unified timeout resync. */
    uint8_t valid_frame[E528H_BIN_FRAME_MAX_SIZE];
    const uint8_t ok_payload[2] = { 0xABU, 0xCDU };
    uint16_t valid_len = e528h_bin_encode_frame(valid_frame, E528H_BIN_CMD_PING, 0U, 7U, ok_payload, sizeof(ok_payload));

    e528h_bin_parser_t parser;
    e528h_bin_parser_reset(&parser);
    e528h_bin_frame_view_t view = {0};

    /* Feed truncated DAP_WIRED header declaring len=32, then embed the full valid_frame inside its body. */
    const uint8_t trunc_hdr[8] = {
        E528H_BIN_MAGIC_0, E528H_BIN_MAGIC_1, E528H_BIN_CMD_DAP_WIRED, 0U, 5U, 0U, 32U, 0U,
    };
    for (size_t i = 0U; i < sizeof(trunc_hdr); i++) {
        TEST_CHECK(e528h_bin_parser_feed_byte(&parser, trunc_hdr[i], &view) == E528H_BIN_EVENT_NONE);
    }
    uint16_t consumed = 0U;
    TEST_CHECK(e528h_bin_parser_feed_body_chunk(&parser, valid_frame, valid_len, &consumed, &view) ==
               E528H_BIN_EVENT_NONE);
    TEST_CHECK(consumed == valid_len);

    uint8_t nack_type = 0U;
    uint16_t nack_seq = 0U;
    TEST_CHECK(e528h_bin_parser_handle_timeout(&parser, &nack_type, &nack_seq));
    TEST_CHECK(nack_type == E528H_BIN_CMD_DAP_WIRED && nack_seq == 5U);
    TEST_CHECK(parser.resync_len == valid_len);

    /* Draining resync buffer recovers the embedded valid frame cleanly. */
    e528h_bin_parse_event_t ev = E528H_BIN_EVENT_NONE;
    while (parser.resync_pos < parser.resync_len) {
        ev = e528h_bin_parser_feed_resync(&parser, &view);
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_FRAME_OK);
    TEST_CHECK(view.type == E528H_BIN_CMD_PING && view.seq == 7U && view.len == sizeof(ok_payload));

    /* Timeout on STREAM_DATA does NOT emit a NACK. */
    const uint8_t stream_hdr[8] = {
        E528H_BIN_MAGIC_0, E528H_BIN_MAGIC_1, E528H_BIN_CMD_STREAM_DATA, 0U, 9U, 0U, 10U, 0U,
    };
    for (size_t i = 0U; i < sizeof(stream_hdr); i++) {
        TEST_CHECK(e528h_bin_parser_feed_byte(&parser, stream_hdr[i], &view) == E528H_BIN_EVENT_NONE);
    }
    TEST_CHECK(!e528h_bin_parser_handle_timeout(&parser, &nack_type, &nack_seq));

    /* Trailing 0xA5 at end of corrupted body is preserved for next byte 0x5A. */
    uint8_t bad_frame[E528H_BIN_FRAME_MAX_SIZE];
    uint16_t bad_len = e528h_bin_encode_frame(bad_frame, E528H_BIN_CMD_PING, 0U, 10U, ok_payload, sizeof(ok_payload));
    bad_frame[bad_len - 1U] = E528H_BIN_MAGIC_0; /* Corrupt CRC and place trailing 0xA5 at end. */
    for (uint16_t i = 0U; i < bad_len; i++) {
        ev = e528h_bin_parser_feed_byte(&parser, bad_frame[i], &view);
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_CRC_ERR);
    TEST_CHECK(parser.resync_len == 1U && parser.resync_buf[0] == E528H_BIN_MAGIC_0);
    TEST_CHECK(e528h_bin_parser_feed_resync(&parser, &view) == E528H_BIN_EVENT_NONE);
    TEST_CHECK(parser.state == E528H_BIN_PARSE_MAGIC_1);
    for (uint16_t i = 1U; i < valid_len; i++) {
        ev = e528h_bin_parser_feed_byte(&parser, valid_frame[i], &view);
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_FRAME_OK && view.seq == 7U);
}

static void test_at_escape_detection(void)
{
    e528h_bin_parser_t parser;
    e528h_bin_parser_reset(&parser);
    e528h_bin_frame_view_t view = {0};

    const char *esc1 = "xxat+e5";
    e528h_bin_parse_event_t ev = E528H_BIN_EVENT_NONE;
    for (size_t i = 0U; esc1[i] != '\0'; i++) {
        ev = e528h_bin_parser_feed_byte(&parser, (uint8_t)esc1[i], &view);
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_AT_ESCAPE);

    const char *esc2 = "AT+RST";
    ev = E528H_BIN_EVENT_NONE;
    for (size_t i = 0U; esc2[i] != '\0'; i++) {
        ev = e528h_bin_parser_feed_byte(&parser, (uint8_t)esc2[i], &view);
    }
    TEST_CHECK(ev == E528H_BIN_EVENT_AT_ESCAPE);
}

static void test_fw_h5_and_fw_m7_pipeline_seq_and_inflight(void)
{
    e528h_bin_pipeline_t pipe;
    e528h_bin_pipeline_reset(&pipe, 2U);

    /* Wired in-flight duplicate suppression (FW-H5). */
    TEST_CHECK(!e528h_bin_pipeline_wired_is_inflight(&pipe, 10U));
    TEST_CHECK(e528h_bin_pipeline_wired_mark_inflight(&pipe, 10U));
    TEST_CHECK(e528h_bin_pipeline_wired_is_inflight(&pipe, 10U));
    e528h_bin_pipeline_wired_clear_inflight(&pipe, 10U);
    TEST_CHECK(!e528h_bin_pipeline_wired_is_inflight(&pipe, 10U));

    /* Reply cache stores and replays exact payload/status. */
    const uint8_t reply[3] = { 0x01U, 0x02U, 0x03U };
    e528h_bin_pipeline_store_cache(&pipe, E528H_BIN_CMD_SET_ROLE, 1U, E528H_BIN_STATUS_OK, reply, sizeof(reply));
    uint8_t c_status = 0xFFU;
    uint16_t c_len = 0U;
    uint8_t c_buf[8] = { 0 };
    TEST_CHECK(e528h_bin_pipeline_lookup_cache(&pipe, E528H_BIN_CMD_SET_ROLE, 1U, &c_status, &c_len, c_buf));
    TEST_CHECK(c_status == E528H_BIN_STATUS_OK && c_len == 3U && memcmp(c_buf, reply, 3U) == 0);

    /* Sequence wraparound 0xFFFF -> 1. */
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 0U, true, false) == E528H_BIN_SEQ_MISMATCH);
    TEST_CHECK(e528h_bin_next_seq(0xFFFFU) == 1U);
    TEST_CHECK(e528h_bin_next_seq(1U) == 2U);

    /* A busy RX transition does not cache a reply or advance SET_ROLE. */
    e528h_bin_pipeline_advance_seq(&pipe, 6U);
    TEST_CHECK(e528h_bin_pipeline_accept_ctrl_seq(&pipe, E528H_BIN_CMD_SET_ROLE, 7U, false) == E528H_BIN_SEQ_OK);
    TEST_CHECK(pipe.expected_seq == 7U);
    TEST_CHECK(e528h_bin_pipeline_accept_ctrl_seq(&pipe, E528H_BIN_CMD_SET_ROLE, 7U, false) == E528H_BIN_SEQ_OK);
    e528h_bin_pipeline_advance_seq(&pipe, 7U);
    TEST_CHECK(e528h_bin_pipeline_accept_ctrl_seq(&pipe, E528H_BIN_CMD_SET_ROLE, 7U, false) == E528H_BIN_SEQ_MISMATCH);
    TEST_CHECK(e528h_bin_pipeline_accept_ctrl_seq(&pipe, E528H_BIN_CMD_SET_PEER, 8U, false) == E528H_BIN_SEQ_OK);
    TEST_CHECK(pipe.expected_seq == 9U);

    /* Arm expected_seq = 10. */
    e528h_bin_pipeline_advance_seq(&pipe, 9U);
    TEST_CHECK(pipe.seq_armed && pipe.expected_seq == 10U);

    /* Control command sequence check (FW-M7): exact match allowed. */
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 10U, true, true) == E528H_BIN_SEQ_OK);

    /* Stale/replayed past seq (delta < 0) MUST be rejected even when idle. */
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 8U, true, false) == E528H_BIN_SEQ_MISMATCH);
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 9U, true, false) == E528H_BIN_SEQ_MISMATCH);

    /* Forward seq jump rejected while any command is in flight, allowed when completely idle. */
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 11U, true, true) == E528H_BIN_SEQ_MISMATCH);
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 11U, true, false) == E528H_BIN_SEQ_OK);
    TEST_CHECK(e528h_bin_pipeline_check_ctrl_seq(&pipe, 11U, false, false) == E528H_BIN_SEQ_MISMATCH);

    /* Data command gap NACK fires once per gap window. */
    bool nack_expected = false;
    uint16_t expected_seq = 0U;
    TEST_CHECK(e528h_bin_pipeline_check_data_seq(&pipe, 12U, &nack_expected, &expected_seq) ==
               E528H_BIN_SEQ_MISMATCH);
    TEST_CHECK(nack_expected && expected_seq == 10U);
    TEST_CHECK(e528h_bin_pipeline_check_data_seq(&pipe, 13U, &nack_expected, &expected_seq) ==
               E528H_BIN_SEQ_MISMATCH);
    TEST_CHECK(!nack_expected);

    /* SLE in-flight expiration exceeds PC 2.0s stream control timeout and clears old tags cleanly (Bug SLE-3). */
    TEST_CHECK(E528H_BIN_INFLIGHT_EXPIRE_US >= 3000000ULL);
    TEST_CHECK(e528h_bin_pipeline_sle_mark_inflight(&pipe, E528H_BIN_CMD_DAP_SLE, 10U, 0x1001U, 0x00U, 1U, 1000ULL));
    TEST_CHECK(e528h_bin_pipeline_sle_is_inflight(&pipe, E528H_BIN_CMD_DAP_SLE, 10U, 500000ULL));
    TEST_CHECK(e528h_bin_pipeline_sle_find_by_tag(&pipe, 0x1001U) != NULL);
    TEST_CHECK(!e528h_bin_pipeline_sle_has_active(&pipe, 1000ULL + E528H_BIN_INFLIGHT_EXPIRE_US + 1ULL));
}

static void test_sle_reply_lifetime(void)
{
    e528h_bin_pipeline_t pipe;
    const uint8_t type = E528H_BIN_CMD_STREAM_CTRL_SLE;
    const uint8_t rsp[] = {2U, 0U};
    uint8_t status, copy[2];
    uint16_t len;
    e528h_bin_pipeline_reset(&pipe, 3U);
    TEST_CHECK(e528h_bin_pipeline_sle_mark_inflight(&pipe, type, 7U, 42U, 2U, 1U, 0U));
    e528h_bin_pipeline_sle_find_by_tag(&pipe, 42U)->completing = true;
    TEST_CHECK(e528h_bin_pipeline_sle_is_inflight(&pipe, type, 7U, E528H_BIN_INFLIGHT_EXPIRE_US + 1U));
    TEST_CHECK(!e528h_bin_pipeline_sle_finish(&pipe, 42U, 2U, 1U, rsp, sizeof(rsp)));
    TEST_CHECK(!e528h_bin_pipeline_lookup_cache(&pipe, type, 7U, &status, &len, copy));
    TEST_CHECK(e528h_bin_pipeline_sle_finish(&pipe, 42U, 3U, 1U, rsp, sizeof(rsp)));
    TEST_CHECK(!e528h_bin_pipeline_sle_has_active(&pipe, 0U));
    TEST_CHECK(e528h_bin_pipeline_lookup_cache(&pipe, type, 7U, &status, &len, copy));
    TEST_CHECK(status == E528H_BIN_STATUS_OK && len == sizeof(rsp) && memcmp(rsp, copy, len) == 0);
    e528h_bin_pipeline_reset(&pipe, 4U);
    TEST_CHECK(e528h_bin_pipeline_sle_mark_inflight(&pipe, type, 7U, 42U, 2U, 1U, 0U));
    e528h_bin_pipeline_sle_find_by_tag(&pipe, 42U)->completing = true;
    TEST_CHECK(!e528h_bin_pipeline_sle_finish(&pipe, 42U, 3U, 1U, rsp, sizeof(rsp)));
    TEST_CHECK(e528h_bin_pipeline_sle_has_active(&pipe, 0U));
    TEST_CHECK(!e528h_bin_pipeline_sle_finish(&pipe, 42U, 4U, 2U, rsp, sizeof(rsp)));
    TEST_CHECK(!e528h_bin_pipeline_sle_has_active(&pipe, 0U));
    TEST_CHECK(!e528h_bin_pipeline_lookup_cache(&pipe, type, 7U, &status, &len, copy));
}

static void test_sle_idempotent_classification_and_expiry(void)
{
    const uint8_t stop_cmd[] = { 0x02U };
    const uint8_t stats_cmd[] = { 0x03U };
    const uint8_t start_cmd[] = { 0x01U, 0x01U };
    const uint8_t mem_read[] = { 0x04U, 0x00U, 0x04U, 0x00U };
    const uint8_t mem_write[] = { 0x04U, 0x01U, 0x04U, 0x00U };
    uint8_t batch_read[4U + 2U * 10U] = { 0x05U, 2U, 0U, 0U };
    uint8_t batch_write[4U + 2U * 10U] = { 0x05U, 2U, 0U, 0U };
    batch_write[4U + 10U] = 1U; /* 2nd entry is WRITE */
    const uint8_t dap_connect[] = { 0x02U, 0x01U };
    const uint8_t dap_transfer[] = { 0x05U, 0x00U, 0x01U, 0x00U };

    TEST_CHECK(e528h_bin_sle_cmd_is_idempotent(E528H_BIN_CMD_STREAM_CTRL_SLE, stop_cmd, sizeof(stop_cmd)));
    TEST_CHECK(e528h_bin_sle_cmd_is_idempotent(E528H_BIN_CMD_STREAM_CTRL_SLE, stats_cmd, sizeof(stats_cmd)));
    TEST_CHECK(!e528h_bin_sle_cmd_is_idempotent(E528H_BIN_CMD_STREAM_CTRL_SLE, start_cmd, sizeof(start_cmd)));
    TEST_CHECK(e528h_bin_sle_cmd_is_idempotent(E528H_BIN_CMD_STREAM_CTRL_SLE, mem_read, sizeof(mem_read)));
    TEST_CHECK(!e528h_bin_sle_cmd_is_idempotent(E528H_BIN_CMD_STREAM_CTRL_SLE, mem_write, sizeof(mem_write)));
    TEST_CHECK(e528h_bin_sle_cmd_is_idempotent(E528H_BIN_CMD_STREAM_CTRL_SLE, batch_read, sizeof(batch_read)));
    TEST_CHECK(!e528h_bin_sle_cmd_is_idempotent(E528H_BIN_CMD_STREAM_CTRL_SLE, batch_write, sizeof(batch_write)));
    TEST_CHECK(e528h_bin_sle_cmd_is_idempotent(E528H_BIN_CMD_DAP_SLE, dap_connect, sizeof(dap_connect)));
    TEST_CHECK(!e528h_bin_sle_cmd_is_idempotent(E528H_BIN_CMD_DAP_SLE, dap_transfer, sizeof(dap_transfer)));

    /* Idempotent SLE ops expire at 1.2 s so lost replies unblock retries, while non-idempotent ops keep 3.5 s. */
    e528h_bin_pipeline_t pipe;
    e528h_bin_pipeline_reset(&pipe, 1U);
    TEST_CHECK(e528h_bin_pipeline_sle_mark_inflight_ex(&pipe, E528H_BIN_CMD_STREAM_CTRL_SLE, 10U, 0x53430001U,
                                                       0x02U, 1U, 1000ULL, true));
    TEST_CHECK(e528h_bin_pipeline_sle_mark_inflight_ex(&pipe, E528H_BIN_CMD_STREAM_CTRL_SLE, 11U, 0x53430002U,
                                                       0x01U, 1U, 1000ULL, false));
    TEST_CHECK(e528h_bin_pipeline_sle_is_inflight(&pipe, E528H_BIN_CMD_STREAM_CTRL_SLE, 10U, 1000ULL + 1000000ULL));
    TEST_CHECK(!e528h_bin_pipeline_sle_is_inflight(&pipe, E528H_BIN_CMD_STREAM_CTRL_SLE, 10U,
                                                   1000ULL + E528H_BIN_IDEMPOTENT_INFLIGHT_EXPIRE_US + 1ULL));
    TEST_CHECK(e528h_bin_pipeline_sle_is_inflight(&pipe, E528H_BIN_CMD_STREAM_CTRL_SLE, 11U,
                                                  1000ULL + E528H_BIN_IDEMPOTENT_INFLIGHT_EXPIRE_US + 1ULL));
    TEST_CHECK(!e528h_bin_pipeline_sle_has_active(&pipe, 1000ULL + E528H_BIN_INFLIGHT_EXPIRE_US + 1ULL));
}

int main(void)
{
    test_sle_reply_lifetime();
    test_encode_decode_and_inplace_stream();
    test_fw_m6_nack_policy_resync_and_timeout();
    test_at_escape_detection();
    test_fw_h5_and_fw_m7_pipeline_seq_and_inflight();
    test_sle_idempotent_classification_and_expiry();
    (void)printf("test_bin_frame: PASS\n");
    return 0;
}
