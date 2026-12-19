/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_PROTOCOL_BIN_FRAME_H
#define E528H_PROTOCOL_BIN_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "DAP_config.h"

#define E528H_BIN_MAGIC_0 0xA5U
#define E528H_BIN_MAGIC_1 0x5AU
#define E528H_BIN_PROTO_VERSION 4U

#define E528H_BIN_CMD_PING 0x01U
#define E528H_BIN_CMD_DAP_WIRED 0x02U
#define E528H_BIN_CMD_DAP_SLE 0x03U
#define E528H_BIN_CMD_RETIRED_ROLE 0x04U
#define E528H_BIN_CMD_EXIT_BIN 0x05U
#define E528H_BIN_CMD_SET_PEER 0x06U
#define E528H_BIN_CMD_SET_INTV 0x07U
#define E528H_BIN_CMD_STREAM_CTRL_SLE 0x08U
#define E528H_BIN_CMD_STREAM_CTRL_WIRED 0x09U
#define E528H_BIN_CMD_STREAM_DATA 0x0AU
#define E528H_BIN_CMD_STREAM_HOST_CTRL 0x0BU
#define E528H_BIN_CMD_NEW_SESSION 0x0CU
#define E528H_BIN_CMD_TRANSFER_ABORT 0x0DU
#define E528H_BIN_CMD_SCAN 0x0EU
#define E528H_BIN_CMD_IDENTIFY 0x0FU
#define E528H_BIN_CMD_REBOOT 0x10U

/* 0x04 accepted both one- and two-byte role writes. 0x11 belongs to the RF lab image. */
#define E528H_BIN_CMD_SET_MODE 0x12U

static inline bool e528h_bin_valid_mode_request(const uint8_t *payload, uint16_t len)
{
    return len == 1U && payload != NULL && payload[0] <= 4U;
}

#define E528H_BIN_STATUS_OK 0x00U
#define E528H_BIN_STATUS_SLE_LINK 0x01U
#define E528H_BIN_STATUS_PARAM_ERR 0x02U
#define E528H_BIN_STATUS_CRC_ERR 0x03U
#define E528H_BIN_STATUS_UNKNOWN_CMD 0x04U
#define E528H_BIN_STATUS_BUSY 0x05U

#define E528H_BIN_FLAG_NATIVE_DAP 0x01U

#define E528H_BIN_SESSION_FLAG_WIRED 0x01U
#define E528H_BIN_SESSION_FLAG_SLE_RX_DMA 0x02U

#define E528H_BIN_HEADER_SIZE 8U
#define E528H_BIN_CRC_SIZE 2U
#define E528H_BIN_FRAME_MAX_SIZE (E528H_BIN_HEADER_SIZE + DAP_PACKET_SIZE + E528H_BIN_CRC_SIZE)

#define E528H_BIN_CACHE_SLOTS 8U
#define E528H_BIN_INFLIGHT_SLOTS 8U
#define E528H_BIN_INFLIGHT_EXPIRE_US 3500000ULL
#define E528H_BIN_STOP_INFLIGHT_EXPIRE_US 2200000ULL
#define E528H_BIN_READ_INFLIGHT_EXPIRE_US 2000000ULL
#define E528H_BIN_IDEMPOTENT_INFLIGHT_EXPIRE_US E528H_BIN_READ_INFLIGHT_EXPIRE_US

typedef enum {
    E528H_BIN_PARSE_MAGIC_0 = 0,
    E528H_BIN_PARSE_MAGIC_1,
    E528H_BIN_PARSE_HDR,
    E528H_BIN_PARSE_BODY,
} e528h_bin_parse_state_t;

typedef enum {
    E528H_BIN_EVENT_NONE = 0,
    E528H_BIN_EVENT_FRAME_OK = 1,
    E528H_BIN_EVENT_CRC_ERR = 2,
    E528H_BIN_EVENT_AT_ESCAPE = 3,
} e528h_bin_parse_event_t;

typedef enum {
    E528H_BIN_SEQ_OK = 0,
    E528H_BIN_SEQ_MISMATCH = 1,
} e528h_bin_seq_result_t;

typedef struct {
    uint8_t type;
    uint8_t flags;
    bool native;
    uint16_t seq;
    uint16_t len;
    uint8_t *payload;
} e528h_bin_frame_view_t;

typedef struct {
    e528h_bin_parse_state_t state;
    uint16_t idx;
    uint16_t body_len;
    uint8_t hdr[6];
    uint8_t body[DAP_PACKET_SIZE + E528H_BIN_CRC_SIZE];
    uint8_t resync_buf[DAP_PACKET_SIZE + E528H_BIN_CRC_SIZE];
    uint16_t resync_pos;
    uint16_t resync_len;
    uint8_t esc_win[6];
    uint64_t parse_last_rx_us;
} e528h_bin_parser_t;

typedef struct {
    uint64_t last_valid_rx_us;
    uint32_t quiet_error_streak;
} e528h_bin_rx_err_tracker_t;

typedef struct {
    bool valid;
    uint8_t type;
    uint8_t status;
    uint16_t seq;
    uint16_t len;
    uint8_t data[DAP_PACKET_SIZE];
} e528h_bin_reply_cache_entry_t;

typedef struct {
    bool active;
    uint8_t type;
    uint8_t subcmd;
    uint8_t stream_flags;
    bool completing;
    bool idempotent;
    bool pre_stream_dap_owned;
    uint16_t seq;
    uint16_t expected_sid;
    uint32_t tag;
    uint32_t link_generation;
    uint64_t sent_us;
    uint64_t expire_us;
} e528h_bin_sle_inflight_t;

typedef struct {
    bool remote_dap_owned;
    bool remote_state_unknown;
    uint16_t active_stream_sid;
    uint32_t active_stream_link_gen;
    bool active_stream_port_acquired;
    bool active_stream_keep_connected;
    bool pre_stream_dap_owned;
} e528h_bin_sle_session_t;

typedef struct {
    bool active;
    uint16_t seq;
} e528h_bin_wired_inflight_t;

typedef struct {
    e528h_bin_reply_cache_entry_t cache[E528H_BIN_CACHE_SLOTS];
    uint8_t cache_next;
    /* A session change retires the entire pipeline, including all completing replies. */
    uint32_t wired_generation;
    e528h_bin_sle_inflight_t sle_inflight[E528H_BIN_INFLIGHT_SLOTS];
    e528h_bin_wired_inflight_t wired_inflight[E528H_BIN_INFLIGHT_SLOTS];
    bool seq_armed;
    uint16_t expected_seq;
    bool gap_nacked;
} e528h_bin_pipeline_t;

static inline void e528h_put_u16_le(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8U) & 0xFFU);
}

static inline uint16_t e528h_get_u16_le(const uint8_t *src)
{
    return (uint16_t)src[0] | (uint16_t)((uint16_t)src[1] << 8U);
}

static inline void e528h_put_u32_le(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8U) & 0xFFU);
    dst[2] = (uint8_t)((value >> 16U) & 0xFFU);
    dst[3] = (uint8_t)((value >> 24U) & 0xFFU);
}

static inline void e528h_put_u64_le(uint8_t *dst, uint64_t value)
{
    e528h_put_u32_le(dst, (uint32_t)(value & 0xFFFFFFFFULL));
    e528h_put_u32_le(dst + 4U, (uint32_t)(value >> 32U));
}

uint16_t e528h_bin_crc16_update(uint16_t crc, const uint8_t *data, size_t len);
uint16_t e528h_bin_encode_frame(uint8_t *dst, uint8_t type, uint8_t status, uint16_t seq,
                                const uint8_t *payload, uint16_t len);
uint32_t e528h_bin_encode_stream_inplace(uint8_t *raw, uint16_t seq, uint16_t payload_len);

bool e528h_bin_cmd_allows_nack(uint8_t type);
bool e528h_bin_match_at_escape(uint8_t esc_win[6], uint8_t byte);

void e528h_bin_rx_err_reset(e528h_bin_rx_err_tracker_t *err, uint64_t now_us);
void e528h_bin_rx_err_note_valid(e528h_bin_rx_err_tracker_t *err, uint64_t now_us);
void e528h_bin_rx_err_note_error(e528h_bin_rx_err_tracker_t *err, uint64_t now_us, uint64_t quiet_us);
bool e528h_bin_rx_err_should_fallback(const e528h_bin_rx_err_tracker_t *err, bool bin_active, uint32_t baudrate,
                                      uint64_t now_us, uint64_t quiet_us, uint32_t threshold);

void e528h_bin_parser_reset(e528h_bin_parser_t *parser);
void e528h_bin_parser_resync(e528h_bin_parser_t *parser, const uint8_t *buf, uint16_t len);
bool e528h_bin_parser_handle_timeout(e528h_bin_parser_t *parser, uint8_t *nack_type_out, uint16_t *nack_seq_out);
e528h_bin_parse_event_t e528h_bin_parser_finish_body(e528h_bin_parser_t *parser, e528h_bin_frame_view_t *frame_out);
e528h_bin_parse_event_t e528h_bin_parser_feed_resync(e528h_bin_parser_t *parser, e528h_bin_frame_view_t *frame_out);
e528h_bin_parse_event_t e528h_bin_parser_feed_byte(e528h_bin_parser_t *parser, uint8_t byte,
                                                   e528h_bin_frame_view_t *frame_out);
e528h_bin_parse_event_t e528h_bin_parser_feed_body_chunk(e528h_bin_parser_t *parser, const uint8_t *src,
                                                         uint16_t avail, uint16_t *consumed_out,
                                                         e528h_bin_frame_view_t *frame_out);

uint16_t e528h_bin_next_seq(uint16_t seq);
void e528h_bin_pipeline_reset(e528h_bin_pipeline_t *pipe, uint32_t wired_generation);
void e528h_bin_pipeline_advance_seq(e528h_bin_pipeline_t *pipe, uint16_t seq);
bool e528h_bin_pipeline_lookup_cache(const e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq,
                                     uint8_t *status_out, uint16_t *len_out, uint8_t *buf_out);
void e528h_bin_pipeline_store_cache(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint8_t status,
                                    const uint8_t *data, uint16_t len);

bool e528h_bin_sle_addr_is_safe_reread(uint32_t addr);
bool e528h_bin_sle_cmd_is_idempotent(uint8_t type, const uint8_t *payload, uint16_t len);
uint64_t e528h_bin_sle_cmd_expire_us(uint8_t type, const uint8_t *payload, uint16_t len);
uint32_t e528h_bin_pipeline_expire_sle_ex(e528h_bin_pipeline_t *pipe, uint64_t now_us, bool *expired_unknown_out);
void e528h_bin_pipeline_expire_sle(e528h_bin_pipeline_t *pipe, uint64_t now_us);
bool e528h_bin_pipeline_sle_has_active(e528h_bin_pipeline_t *pipe, uint64_t now_us);
bool e528h_bin_pipeline_sle_has_active_ex(e528h_bin_pipeline_t *pipe, uint64_t now_us, bool *expired_unknown_out);
bool e528h_bin_pipeline_sle_is_inflight(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint64_t now_us);
bool e528h_bin_pipeline_sle_is_inflight_ex(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint64_t now_us,
                                           bool *expired_unknown_out);
bool e528h_bin_pipeline_sle_mark_inflight(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint32_t tag,
                                          uint8_t subcmd, uint32_t link_generation, uint64_t now_us);
bool e528h_bin_pipeline_sle_mark_inflight_ex(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint32_t tag,
                                             uint8_t subcmd, uint32_t link_generation, uint64_t now_us,
                                             bool idempotent);
bool e528h_bin_pipeline_sle_mark_inflight_meta(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint32_t tag,
                                               uint8_t subcmd, uint8_t stream_flags, uint16_t expected_sid,
                                               bool pre_stream_dap_owned, uint32_t link_generation, uint64_t now_us,
                                               uint64_t expire_us, bool idempotent, bool *expired_unknown_out);
e528h_bin_sle_inflight_t *e528h_bin_pipeline_sle_find_by_tag(e528h_bin_pipeline_t *pipe, uint32_t tag);
bool e528h_bin_pipeline_sle_finish(e528h_bin_pipeline_t *pipe, uint32_t tag, uint32_t wired_generation,
                                    uint32_t link_generation, const uint8_t *data, uint16_t len);
void e528h_bin_pipeline_sle_clear_by_tag(e528h_bin_pipeline_t *pipe, uint32_t tag);

void e528h_bin_sle_session_reset(e528h_bin_sle_session_t *sess);
void e528h_bin_sle_session_note_dap_sent(e528h_bin_sle_session_t *sess, uint8_t dap_cmd);
bool e528h_bin_sle_session_note_dap_reply(e528h_bin_sle_session_t *sess, uint8_t dap_cmd, const uint8_t *rsp,
                                          uint16_t rsp_len, bool has_other_inflight);
void e528h_bin_sle_session_note_start_reply(e528h_bin_sle_session_t *sess, uint32_t link_gen, uint8_t stream_flags,
                                            bool pre_stream_dap_owned, const uint8_t *rsp, uint16_t rsp_len);
bool e528h_bin_sle_session_note_stop_reply(e528h_bin_sle_session_t *sess, uint32_t link_gen, uint16_t expected_sid,
                                           const uint8_t *rsp, uint16_t rsp_len, bool uart_drained,
                                           bool finished_ok);
void e528h_bin_sle_session_note_unknown(e528h_bin_sle_session_t *sess);
void e528h_bin_sle_session_on_disconnect(e528h_bin_sle_session_t *sess);
bool e528h_bin_sle_session_is_dirty(const e528h_bin_sle_session_t *sess, bool has_sle_inflight);

bool e528h_bin_pipeline_wired_is_inflight(const e528h_bin_pipeline_t *pipe, uint16_t seq);
bool e528h_bin_pipeline_wired_mark_inflight(e528h_bin_pipeline_t *pipe, uint16_t seq);
void e528h_bin_pipeline_wired_clear_inflight(e528h_bin_pipeline_t *pipe, uint16_t seq);

e528h_bin_seq_result_t e528h_bin_pipeline_check_data_seq(e528h_bin_pipeline_t *pipe, uint16_t seq,
                                                         bool *nack_expected_out, uint16_t *expected_seq_out);
e528h_bin_seq_result_t e528h_bin_pipeline_check_ctrl_seq(const e528h_bin_pipeline_t *pipe, uint16_t seq,
                                                         bool allow_idle_forward_resync, bool any_inflight);
e528h_bin_seq_result_t e528h_bin_pipeline_accept_ctrl_seq(e528h_bin_pipeline_t *pipe, uint8_t type,
                                                          uint16_t seq, bool any_inflight);

#endif
