/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "protocol/bin_frame.h"
#ifdef E528H_RF_LAB
#include "services/rf_lab.h"
#endif
#include <string.h>

#if defined(__GNUC__) && !defined(NEAR_DAP_HOST_TEST)
#define BIN_ITCM_FUNC __attribute__((section(".patch.text.on.itcm")))
#define BIN_SRAM_FUNC __attribute__((section(".patch.text.on.sram")))
#define BIN_SRAM_RODATA __attribute__((section(".patch.rodata.on.sram")))
#else
#define BIN_ITCM_FUNC
#define BIN_SRAM_FUNC
#define BIN_SRAM_RODATA
#endif

static const uint16_t k_crc16_table[256] BIN_SRAM_RODATA = {
    0x0000U, 0x1021U, 0x2042U, 0x3063U, 0x4084U, 0x50A5U, 0x60C6U, 0x70E7U,
    0x8108U, 0x9129U, 0xA14AU, 0xB16BU, 0xC18CU, 0xD1ADU, 0xE1CEU, 0xF1EFU,
    0x1231U, 0x0210U, 0x3273U, 0x2252U, 0x52B5U, 0x4294U, 0x72F7U, 0x62D6U,
    0x9339U, 0x8318U, 0xB37BU, 0xA35AU, 0xD3BDU, 0xC39CU, 0xF3FFU, 0xE3DEU,
    0x2462U, 0x3443U, 0x0420U, 0x1401U, 0x64E6U, 0x74C7U, 0x44A4U, 0x5485U,
    0xA56AU, 0xB54BU, 0x8528U, 0x9509U, 0xE5EEU, 0xF5CFU, 0xC5ACU, 0xD58DU,
    0x3653U, 0x2672U, 0x1611U, 0x0630U, 0x76D7U, 0x66F6U, 0x5695U, 0x46B4U,
    0xB75BU, 0xA77AU, 0x9719U, 0x8738U, 0xF7DFU, 0xE7FEU, 0xD79DU, 0xC7BCU,
    0x48C4U, 0x58E5U, 0x6886U, 0x78A7U, 0x0840U, 0x1861U, 0x2802U, 0x3823U,
    0xC9CCU, 0xD9EDU, 0xE98EU, 0xF9AFU, 0x8948U, 0x9969U, 0xA90AU, 0xB92BU,
    0x5AF5U, 0x4AD4U, 0x7AB7U, 0x6A96U, 0x1A71U, 0x0A50U, 0x3A33U, 0x2A12U,
    0xDBFDU, 0xCBDCU, 0xFBBFU, 0xEB9EU, 0x9B79U, 0x8B58U, 0xBB3BU, 0xAB1AU,
    0x6CA6U, 0x7C87U, 0x4CE4U, 0x5CC5U, 0x2C22U, 0x3C03U, 0x0C60U, 0x1C41U,
    0xEDAEU, 0xFD8FU, 0xCDECU, 0xDDCDU, 0xAD2AU, 0xBD0BU, 0x8D68U, 0x9D49U,
    0x7E97U, 0x6EB6U, 0x5ED5U, 0x4EF4U, 0x3E13U, 0x2E32U, 0x1E51U, 0x0E70U,
    0xFF9FU, 0xEFBEU, 0xDFDDU, 0xCFFCU, 0xBF1BU, 0xAF3AU, 0x9F59U, 0x8F78U,
    0x9188U, 0x81A9U, 0xB1CAU, 0xA1EBU, 0xD10CU, 0xC12DU, 0xF14EU, 0xE16FU,
    0x1080U, 0x00A1U, 0x30C2U, 0x20E3U, 0x5004U, 0x4025U, 0x7046U, 0x6067U,
    0x83B9U, 0x9398U, 0xA3FBU, 0xB3DAU, 0xC33DU, 0xD31CU, 0xE37FU, 0xF35EU,
    0x02B1U, 0x1290U, 0x22F3U, 0x32D2U, 0x4235U, 0x5214U, 0x6277U, 0x7256U,
    0xB5EAU, 0xA5CBU, 0x95A8U, 0x8589U, 0xF56EU, 0xE54FU, 0xD52CU, 0xC50DU,
    0x34E2U, 0x24C3U, 0x14A0U, 0x0481U, 0x7466U, 0x6447U, 0x5424U, 0x4405U,
    0xA7DBU, 0xB7FAU, 0x8799U, 0x97B8U, 0xE75FU, 0xF77EU, 0xC71DU, 0xD73CU,
    0x26D3U, 0x36F2U, 0x0691U, 0x16B0U, 0x6657U, 0x7676U, 0x4615U, 0x5634U,
    0xD94CU, 0xC96DU, 0xF90EU, 0xE92FU, 0x99C8U, 0x89E9U, 0xB98AU, 0xA9ABU,
    0x5844U, 0x4865U, 0x7806U, 0x6827U, 0x18C0U, 0x08E1U, 0x3882U, 0x28A3U,
    0xCB7DU, 0xDB5CU, 0xEB3FU, 0xFB1EU, 0x8BF9U, 0x9BD8U, 0xABBBU, 0xBB9AU,
    0x4A75U, 0x5A54U, 0x6A37U, 0x7A16U, 0x0AF1U, 0x1AD0U, 0x2AB3U, 0x3A92U,
    0xFD2EU, 0xED0FU, 0xDD6CU, 0xCD4DU, 0xBDAAU, 0xAD8BU, 0x9DE8U, 0x8DC9U,
    0x7C26U, 0x6C07U, 0x5C64U, 0x4C45U, 0x3CA2U, 0x2C83U, 0x1CE0U, 0x0CC1U,
    0xEF1FU, 0xFF3EU, 0xCF5DU, 0xDF7CU, 0xAF9BU, 0xBFBAU, 0x8FD9U, 0x9FF8U,
    0x6E17U, 0x7E36U, 0x4E55U, 0x5E74U, 0x2E93U, 0x3EB2U, 0x0ED1U, 0x1EF0U,
};

BIN_ITCM_FUNC uint16_t e528h_bin_crc16_update(uint16_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc = (uint16_t)((crc << 8U) ^ k_crc16_table[(uint8_t)((crc >> 8U) ^ data[i])]);
    }
    return crc;
}

uint16_t e528h_bin_encode_frame(uint8_t *dst, uint8_t type, uint8_t status, uint16_t seq,
                                const uint8_t *payload, uint16_t len)
{
    if (dst == NULL || len > DAP_PACKET_SIZE) {
        return 0U;
    }
    dst[0] = E528H_BIN_MAGIC_0;
    dst[1] = E528H_BIN_MAGIC_1;
    dst[2] = type;
    dst[3] = status;
    e528h_put_u16_le(dst + 4U, seq);
    e528h_put_u16_le(dst + 6U, len);
    if (len > 0U && payload != NULL) {
        (void)memcpy(dst + E528H_BIN_HEADER_SIZE, payload, len);
    }
    uint16_t crc = e528h_bin_crc16_update(0xFFFFU, dst + 2U, 6U + (size_t)len);
    e528h_put_u16_le(dst + E528H_BIN_HEADER_SIZE + len, crc);
    return (uint16_t)(E528H_BIN_HEADER_SIZE + (uint32_t)len + E528H_BIN_CRC_SIZE);
}

BIN_SRAM_FUNC uint32_t e528h_bin_encode_stream_inplace(uint8_t *raw, uint16_t seq, uint16_t payload_len)
{
    raw[0] = E528H_BIN_MAGIC_0;
    raw[1] = E528H_BIN_MAGIC_1;
    raw[2] = E528H_BIN_CMD_STREAM_DATA;
    raw[3] = E528H_BIN_STATUS_OK;
    e528h_put_u16_le(raw + 4U, seq);
    e528h_put_u16_le(raw + 6U, payload_len);
    uint16_t crc = e528h_bin_crc16_update(0xFFFFU, raw + 2U, 6U + (size_t)payload_len);
    e528h_put_u16_le(raw + E528H_BIN_HEADER_SIZE + payload_len, crc);
    return E528H_BIN_HEADER_SIZE + (uint32_t)payload_len + E528H_BIN_CRC_SIZE;
}

bool e528h_bin_cmd_allows_nack(uint8_t type)
{
#ifdef E528H_RF_LAB
    if (type == E528H_BIN_CMD_RF_POWER) {
        return true;
    }
#endif
    return type == E528H_BIN_CMD_SET_MODE ||
           (type >= E528H_BIN_CMD_PING && type <= E528H_BIN_CMD_REBOOT &&
            type != E528H_BIN_CMD_RETIRED_ROLE && type != E528H_BIN_CMD_TRANSFER_ABORT &&
            type != E528H_BIN_CMD_STREAM_DATA);
}

static uint8_t ascii_to_upper(uint8_t byte)
{
    return (byte >= (uint8_t)'a' && byte <= (uint8_t)'z') ? (uint8_t)(byte - (uint8_t)'a' + (uint8_t)'A') : byte;
}

bool e528h_bin_match_at_escape(uint8_t esc_win[6], uint8_t byte)
{
    if (esc_win == NULL) {
        return false;
    }
    (void)memmove(esc_win, esc_win + 1U, 5U);
    esc_win[5] = ascii_to_upper(byte);
    return memcmp(esc_win + 1U, "AT+E5", 5U) == 0 || memcmp(esc_win, "AT+RST", 6U) == 0;
}

void e528h_bin_rx_err_reset(e528h_bin_rx_err_tracker_t *err, uint64_t now_us)
{
    if (err == NULL) {
        return;
    }
    err->last_valid_rx_us = now_us;
    err->quiet_error_streak = 0U;
}

void e528h_bin_rx_err_note_valid(e528h_bin_rx_err_tracker_t *err, uint64_t now_us)
{
    e528h_bin_rx_err_reset(err, now_us);
}

void e528h_bin_rx_err_note_error(e528h_bin_rx_err_tracker_t *err, uint64_t now_us, uint64_t quiet_us)
{
    if (err == NULL) {
        return;
    }
    /* Count only framing errors observed after the quiet period since the last valid frame (FW-M4). */
    if (now_us >= err->last_valid_rx_us && (now_us - err->last_valid_rx_us) >= quiet_us) {
        if (err->quiet_error_streak < UINT32_MAX) {
            err->quiet_error_streak++;
        }
    }
}

bool e528h_bin_rx_err_should_fallback(const e528h_bin_rx_err_tracker_t *err, bool bin_active, uint32_t baudrate,
                                      uint64_t now_us, uint64_t quiet_us, uint32_t threshold)
{
    if (err == NULL || !bin_active || baudrate == 115200U || threshold == 0U) {
        return false;
    }
    return err->quiet_error_streak >= threshold && now_us >= err->last_valid_rx_us &&
           (now_us - err->last_valid_rx_us) >= quiet_us;
}

void e528h_bin_parser_reset(e528h_bin_parser_t *parser)
{
    if (parser == NULL) {
        return;
    }
    parser->state = E528H_BIN_PARSE_MAGIC_0;
    parser->idx = 0U;
    parser->body_len = 0U;
    parser->resync_pos = 0U;
    parser->resync_len = 0U;
    parser->parse_last_rx_us = 0ULL;
    (void)memset(parser->esc_win, 0, sizeof(parser->esc_win));
}

void e528h_bin_parser_resync(e528h_bin_parser_t *parser, const uint8_t *buf, uint16_t len)
{
    if (parser == NULL || buf == NULL || len == 0U || parser->resync_pos != parser->resync_len) {
        return;
    }
    uint16_t resync_at = len;
    for (uint16_t k = 0U; k + 1U < len; k++) {
        if (buf[k] == E528H_BIN_MAGIC_0 && buf[k + 1U] == E528H_BIN_MAGIC_1) {
            resync_at = k;
            break;
        }
    }
    if (resync_at == len && buf[len - 1U] == E528H_BIN_MAGIC_0) {
        resync_at = (uint16_t)(len - 1U);
    }
    if (resync_at < len) {
        uint16_t rem_bytes = (uint16_t)(len - resync_at);
        if (rem_bytes <= sizeof(parser->resync_buf)) {
            (void)memcpy(parser->resync_buf, buf + resync_at, rem_bytes);
            parser->resync_pos = 0U;
            parser->resync_len = rem_bytes;
        }
    }
}

bool e528h_bin_parser_handle_timeout(e528h_bin_parser_t *parser, uint8_t *nack_type_out, uint16_t *nack_seq_out)
{
    if (parser == NULL) {
        return false;
    }
    bool emit_nack = false;
    if (parser->state == E528H_BIN_PARSE_BODY) {
        uint8_t type = parser->hdr[0];
        uint16_t seq = e528h_get_u16_le(parser->hdr + 2U);
        if (e528h_bin_cmd_allows_nack(type)) {
            if (nack_type_out != NULL) {
                *nack_type_out = type;
            }
            if (nack_seq_out != NULL) {
                *nack_seq_out = seq;
            }
            emit_nack = true;
        }
        e528h_bin_parser_resync(parser, parser->body, parser->idx);
    } else if (parser->state == E528H_BIN_PARSE_HDR && parser->idx > 0U) {
        e528h_bin_parser_resync(parser, parser->hdr, parser->idx);
    }
    if (parser->state != E528H_BIN_PARSE_MAGIC_0) {
        parser->state = E528H_BIN_PARSE_MAGIC_0;
        parser->idx = 0U;
    }
    parser->parse_last_rx_us = 0ULL;
    return emit_nack;
}

e528h_bin_parse_event_t e528h_bin_parser_finish_body(e528h_bin_parser_t *parser, e528h_bin_frame_view_t *frame_out)
{
    if (parser == NULL || parser->state != E528H_BIN_PARSE_BODY || parser->idx < parser->body_len) {
        return E528H_BIN_EVENT_NONE;
    }
    uint8_t type = parser->hdr[0];
    uint8_t flags = parser->hdr[1];
    uint16_t seq = e528h_get_u16_le(parser->hdr + 2U);
    uint16_t payload_len = e528h_get_u16_le(parser->hdr + 4U);
    uint16_t rx_crc = e528h_get_u16_le(parser->body + payload_len);
    uint16_t calc_crc = e528h_bin_crc16_update(0xFFFFU, parser->hdr, 6U);
    calc_crc = e528h_bin_crc16_update(calc_crc, parser->body, payload_len);

    uint16_t body_len = parser->body_len;
    parser->state = E528H_BIN_PARSE_MAGIC_0;
    parser->idx = 0U;

    if (frame_out != NULL) {
        frame_out->type = type;
        frame_out->flags = flags;
        frame_out->native = (flags & E528H_BIN_FLAG_NATIVE_DAP) != 0U;
        frame_out->seq = seq;
        frame_out->len = payload_len;
        frame_out->payload = parser->body;
    }
    if (rx_crc == calc_crc) {
        return E528H_BIN_EVENT_FRAME_OK;
    }
    e528h_bin_parser_resync(parser, parser->body, body_len);
    return E528H_BIN_EVENT_CRC_ERR;
}

e528h_bin_parse_event_t e528h_bin_parser_feed_body_chunk(e528h_bin_parser_t *parser, const uint8_t *src,
                                                         uint16_t avail, uint16_t *consumed_out,
                                                         e528h_bin_frame_view_t *frame_out)
{
    if (consumed_out != NULL) {
        *consumed_out = 0U;
    }
    if (parser == NULL || src == NULL || avail == 0U || parser->state != E528H_BIN_PARSE_BODY) {
        return E528H_BIN_EVENT_NONE;
    }
    uint16_t rem = (uint16_t)(parser->body_len - parser->idx);
    uint16_t chunk = (rem < avail) ? rem : avail;
    (void)memcpy(parser->body + parser->idx, src, chunk);
    parser->idx = (uint16_t)(parser->idx + chunk);
    if (consumed_out != NULL) {
        *consumed_out = chunk;
    }
    if (parser->idx < parser->body_len) {
        return E528H_BIN_EVENT_NONE;
    }
    return e528h_bin_parser_finish_body(parser, frame_out);
}

e528h_bin_parse_event_t e528h_bin_parser_feed_resync(e528h_bin_parser_t *parser, e528h_bin_frame_view_t *frame_out)
{
    if (parser == NULL || parser->resync_pos >= parser->resync_len) {
        return E528H_BIN_EVENT_NONE;
    }
    if (parser->state == E528H_BIN_PARSE_BODY) {
        uint16_t avail = (uint16_t)(parser->resync_len - parser->resync_pos);
        uint16_t rem = (uint16_t)(parser->body_len - parser->idx);
        uint16_t chunk = (rem < avail) ? rem : avail;
        (void)memcpy(parser->body + parser->idx, parser->resync_buf + parser->resync_pos, chunk);
        parser->idx = (uint16_t)(parser->idx + chunk);
        /* Advance resync_pos before finish_body so CRC resync can reuse resync_buf if empty. */
        parser->resync_pos = (uint16_t)(parser->resync_pos + chunk);
        if (parser->idx < parser->body_len) {
            return E528H_BIN_EVENT_NONE;
        }
        return e528h_bin_parser_finish_body(parser, frame_out);
    }
    uint8_t byte = parser->resync_buf[parser->resync_pos++];
    return e528h_bin_parser_feed_byte(parser, byte, frame_out);
}

e528h_bin_parse_event_t e528h_bin_parser_feed_byte(e528h_bin_parser_t *parser, uint8_t byte,
                                                   e528h_bin_frame_view_t *frame_out)
{
    if (parser == NULL) {
        return E528H_BIN_EVENT_NONE;
    }
    switch (parser->state) {
        case E528H_BIN_PARSE_MAGIC_0:
            if (byte == E528H_BIN_MAGIC_0) {
                parser->state = E528H_BIN_PARSE_MAGIC_1;
                (void)memset(parser->esc_win, 0, sizeof(parser->esc_win));
            } else if (e528h_bin_match_at_escape(parser->esc_win, byte)) {
                (void)memset(parser->esc_win, 0, sizeof(parser->esc_win));
                return E528H_BIN_EVENT_AT_ESCAPE;
            }
            return E528H_BIN_EVENT_NONE;
        case E528H_BIN_PARSE_MAGIC_1:
            if (byte == E528H_BIN_MAGIC_1) {
                parser->state = E528H_BIN_PARSE_HDR;
                parser->idx = 0U;
            } else if (byte != E528H_BIN_MAGIC_0) {
                parser->state = E528H_BIN_PARSE_MAGIC_0;
            }
            return E528H_BIN_EVENT_NONE;
        case E528H_BIN_PARSE_HDR:
            parser->hdr[parser->idx++] = byte;
            if (parser->idx == 6U) {
                uint16_t payload_len = e528h_get_u16_le(parser->hdr + 4U);
                if (payload_len > DAP_PACKET_SIZE) {
                    parser->state = E528H_BIN_PARSE_MAGIC_0;
                    parser->idx = 0U;
                    e528h_bin_parser_resync(parser, parser->hdr, 6U);
                } else {
                    parser->body_len = (uint16_t)(payload_len + E528H_BIN_CRC_SIZE);
                    parser->idx = 0U;
                    parser->state = E528H_BIN_PARSE_BODY;
                }
            }
            return E528H_BIN_EVENT_NONE;
        case E528H_BIN_PARSE_BODY: {
            uint16_t consumed = 0U;
            return e528h_bin_parser_feed_body_chunk(parser, &byte, 1U, &consumed, frame_out);
        }
        default:
            parser->state = E528H_BIN_PARSE_MAGIC_0;
            parser->idx = 0U;
            return E528H_BIN_EVENT_NONE;
    }
}

uint16_t e528h_bin_next_seq(uint16_t seq)
{
    return (seq == 0xFFFFU) ? 1U : (uint16_t)(seq + 1U);
}

void e528h_bin_pipeline_reset(e528h_bin_pipeline_t *pipe, uint32_t wired_generation)
{
    if (pipe == NULL) {
        return;
    }
    (void)memset(pipe, 0, sizeof(*pipe));
    pipe->wired_generation = wired_generation;
    pipe->expected_seq = 1U;
}

void e528h_bin_pipeline_advance_seq(e528h_bin_pipeline_t *pipe, uint16_t seq)
{
    if (pipe == NULL) {
        return;
    }
    pipe->seq_armed = true;
    pipe->expected_seq = e528h_bin_next_seq(seq);
    pipe->gap_nacked = false;
}

bool e528h_bin_pipeline_lookup_cache(const e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq,
                                     uint8_t *status_out, uint16_t *len_out, uint8_t *buf_out)
{
    if (pipe == NULL || status_out == NULL || len_out == NULL) {
        return false;
    }
    for (uint8_t i = 0U; i < E528H_BIN_CACHE_SLOTS; i++) {
        if (pipe->cache[i].valid && pipe->cache[i].type == type && pipe->cache[i].seq == seq) {
            *status_out = pipe->cache[i].status;
            *len_out = pipe->cache[i].len;
            if (pipe->cache[i].len > 0U && buf_out != NULL) {
                (void)memcpy(buf_out, pipe->cache[i].data, pipe->cache[i].len);
            }
            return true;
        }
    }
    return false;
}

void e528h_bin_pipeline_store_cache(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint8_t status,
                                    const uint8_t *data, uint16_t len)
{
    if (pipe == NULL || len > DAP_PACKET_SIZE) {
        return;
    }
    uint8_t slot = pipe->cache_next;
    for (uint8_t i = 0U; i < E528H_BIN_CACHE_SLOTS; i++) {
        if (pipe->cache[i].valid && pipe->cache[i].type == type && pipe->cache[i].seq == seq) {
            slot = i;
            break;
        }
    }
    if (slot == pipe->cache_next) {
        pipe->cache_next = (uint8_t)((pipe->cache_next + 1U) % E528H_BIN_CACHE_SLOTS);
    }
    pipe->cache[slot].valid = true;
    pipe->cache[slot].type = type;
    pipe->cache[slot].status = status;
    pipe->cache[slot].seq = seq;
    pipe->cache[slot].len = len;
    if (len > 0U && data != NULL) {
        (void)memcpy(pipe->cache[slot].data, data, len);
    }
}

static inline uint32_t get_u32_le(const uint8_t *src)
{
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8U) | ((uint32_t)src[2] << 16U) | ((uint32_t)src[3] << 24U);
}

static bool valid_aligned_mem_read(uint8_t size, uint32_t addr)
{
    if (size != 1U && size != 2U && size != 4U) {
        return false;
    }
    if ((size == 2U && (addr & 1U) != 0U) || (size == 4U && (addr & 3U) != 0U)) {
        return false;
    }
    return e528h_bin_sle_addr_is_safe_reread(addr);
}

bool e528h_bin_sle_addr_is_safe_reread(uint32_t addr)
{
    /* Cortex-M Code (0x00000000..0x1FFFFFFF) and SRAM (0x20000000..0x3FFFFFFF) are side-effect-free on re-read.
     * Peripheral (0x40000000+), External device, and PPB/CoreSight MMIO may have read-clear or FIFO side effects. */
    return addr < 0x40000000U;
}

bool e528h_bin_sle_cmd_is_idempotent(uint8_t type, const uint8_t *payload, uint16_t len)
{
    if (payload == NULL || len == 0U) {
        return false;
    }
    if (type == E528H_BIN_CMD_STREAM_CTRL_SLE) {
        uint8_t subcmd = payload[0];
        if (subcmd == 0x03U) { /* STREAM_SUBCMD_STATS */
            return true;
        }
        if (subcmd == 0x04U) { /* STREAM_SUBCMD_MEM_OP: strictly aligned READ in safe memory */
            if (len < 12U || payload[1] != 0U) {
                return false;
            }
            return valid_aligned_mem_read(payload[2], get_u32_le(payload + 4U));
        }
        if (subcmd == 0x05U) { /* STREAM_SUBCMD_MEM_OP_BATCH: strictly all-READ in safe memory */
            if (len < 4U || payload[3] != 0U) {
                return false;
            }
            uint8_t count = payload[1];
            if (count == 0U || count > 64U || len < (uint16_t)(4U + (uint16_t)count * 10U)) {
                return false;
            }
            for (uint8_t i = 0U; i < count; i++) {
                const uint8_t *ep = payload + 4U + (size_t)i * 10U;
                if (ep[0] != 0U || !valid_aligned_mem_read(ep[1], get_u32_le(ep + 2U))) {
                    return false;
                }
            }
            return true;
        }
        return false;
    }
    if (type == E528H_BIN_CMD_DAP_SLE) {
        switch (payload[0]) {
            case 0x00U: /* ID_DAP_Info */
            case 0x01U: /* ID_DAP_HostStatus */
            case 0x04U: /* ID_DAP_TransferConfigure */
            case 0x11U: /* ID_DAP_SWJ_Clock */
            case 0x13U: /* ID_DAP_SWD_Configure */
                return true;
            default:
                return false;
        }
    }
    return false;
}

uint64_t e528h_bin_sle_cmd_expire_us(uint8_t type, const uint8_t *payload, uint16_t len)
{
    if (type == E528H_BIN_CMD_STREAM_CTRL_SLE && payload != NULL && len >= 1U && payload[0] == 0x02U) {
        /* STREAM_SUBCMD_STOP covers Target 800 ms stop + 600 ms reply retry + 250 ms UART drain + margin. */
        return E528H_BIN_STOP_INFLIGHT_EXPIRE_US;
    }
    if (e528h_bin_sle_cmd_is_idempotent(type, payload, len)) {
        return E528H_BIN_READ_INFLIGHT_EXPIRE_US;
    }
    return E528H_BIN_INFLIGHT_EXPIRE_US;
}

uint32_t e528h_bin_pipeline_expire_sle_ex(e528h_bin_pipeline_t *pipe, uint64_t now_us, bool *expired_unknown_out)
{
    if (expired_unknown_out != NULL) {
        *expired_unknown_out = false;
    }
    if (pipe == NULL) {
        return 0U;
    }
    uint32_t expired = 0U;
    for (uint8_t i = 0U; i < E528H_BIN_INFLIGHT_SLOTS; i++) {
        uint64_t ttl = pipe->sle_inflight[i].expire_us;
        if (ttl == 0ULL) {
            ttl = pipe->sle_inflight[i].idempotent ? E528H_BIN_READ_INFLIGHT_EXPIRE_US : E528H_BIN_INFLIGHT_EXPIRE_US;
        }
        if (pipe->sle_inflight[i].active && !pipe->sle_inflight[i].completing &&
            now_us >= pipe->sle_inflight[i].sent_us && (now_us - pipe->sle_inflight[i].sent_us) > ttl) {
            if (!pipe->sle_inflight[i].idempotent && expired_unknown_out != NULL) {
                *expired_unknown_out = true;
            }
            pipe->sle_inflight[i].active = false;
            expired++;
        }
    }
    return expired;
}

void e528h_bin_pipeline_expire_sle(e528h_bin_pipeline_t *pipe, uint64_t now_us)
{
    (void)e528h_bin_pipeline_expire_sle_ex(pipe, now_us, NULL);
}

bool e528h_bin_pipeline_sle_has_active_ex(e528h_bin_pipeline_t *pipe, uint64_t now_us, bool *expired_unknown_out)
{
    if (pipe == NULL) {
        if (expired_unknown_out != NULL) {
            *expired_unknown_out = false;
        }
        return false;
    }
    (void)e528h_bin_pipeline_expire_sle_ex(pipe, now_us, expired_unknown_out);
    for (uint8_t i = 0U; i < E528H_BIN_INFLIGHT_SLOTS; i++) {
        if (pipe->sle_inflight[i].active) {
            return true;
        }
    }
    return false;
}

bool e528h_bin_pipeline_sle_has_active(e528h_bin_pipeline_t *pipe, uint64_t now_us)
{
    return e528h_bin_pipeline_sle_has_active_ex(pipe, now_us, NULL);
}

bool e528h_bin_pipeline_sle_is_inflight_ex(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint64_t now_us,
                                           bool *expired_unknown_out)
{
    if (pipe == NULL) {
        if (expired_unknown_out != NULL) {
            *expired_unknown_out = false;
        }
        return false;
    }
    (void)e528h_bin_pipeline_expire_sle_ex(pipe, now_us, expired_unknown_out);
    for (uint8_t i = 0U; i < E528H_BIN_INFLIGHT_SLOTS; i++) {
        if (pipe->sle_inflight[i].active && pipe->sle_inflight[i].type == type && pipe->sle_inflight[i].seq == seq) {
            return true;
        }
    }
    return false;
}

bool e528h_bin_pipeline_sle_is_inflight(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint64_t now_us)
{
    return e528h_bin_pipeline_sle_is_inflight_ex(pipe, type, seq, now_us, NULL);
}

bool e528h_bin_pipeline_sle_mark_inflight_meta(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint32_t tag,
                                               uint8_t subcmd, uint8_t stream_flags, uint16_t expected_sid,
                                               bool pre_stream_dap_owned, uint32_t link_generation, uint64_t now_us,
                                               uint64_t expire_us, bool idempotent, bool *expired_unknown_out)
{
    if (pipe == NULL) {
        if (expired_unknown_out != NULL) {
            *expired_unknown_out = false;
        }
        return false;
    }
    (void)e528h_bin_pipeline_expire_sle_ex(pipe, now_us, expired_unknown_out);
    for (uint8_t i = 0U; i < E528H_BIN_INFLIGHT_SLOTS; i++) {
        if (!pipe->sle_inflight[i].active) {
            pipe->sle_inflight[i] = (e528h_bin_sle_inflight_t){
                .active = true,
                .type = type,
                .subcmd = subcmd,
                .stream_flags = stream_flags,
                .completing = false,
                .idempotent = idempotent,
                .pre_stream_dap_owned = pre_stream_dap_owned,
                .seq = seq,
                .expected_sid = expected_sid,
                .tag = tag,
                .link_generation = link_generation,
                .sent_us = now_us,
                .expire_us = expire_us != 0ULL
                                 ? expire_us
                                 : (idempotent ? E528H_BIN_READ_INFLIGHT_EXPIRE_US : E528H_BIN_INFLIGHT_EXPIRE_US),
            };
            return true;
        }
    }
    return false;
}

bool e528h_bin_pipeline_sle_mark_inflight_ex(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint32_t tag,
                                             uint8_t subcmd, uint32_t link_generation, uint64_t now_us,
                                             bool idempotent)
{
    uint64_t expire_us =
        (type == E528H_BIN_CMD_STREAM_CTRL_SLE && subcmd == 0x02U)
            ? E528H_BIN_STOP_INFLIGHT_EXPIRE_US
            : (idempotent ? E528H_BIN_READ_INFLIGHT_EXPIRE_US : E528H_BIN_INFLIGHT_EXPIRE_US);
    return e528h_bin_pipeline_sle_mark_inflight_meta(pipe, type, seq, tag, subcmd, 0U, 0U, false, link_generation,
                                                     now_us, expire_us, idempotent, NULL);
}

bool e528h_bin_pipeline_sle_mark_inflight(e528h_bin_pipeline_t *pipe, uint8_t type, uint16_t seq, uint32_t tag,
                                          uint8_t subcmd, uint32_t link_generation, uint64_t now_us)
{
    return e528h_bin_pipeline_sle_mark_inflight_ex(pipe, type, seq, tag, subcmd, link_generation, now_us, false);
}

void e528h_bin_sle_session_reset(e528h_bin_sle_session_t *sess)
{
    if (sess != NULL) {
        (void)memset(sess, 0, sizeof(*sess));
    }
}

void e528h_bin_sle_session_note_dap_sent(e528h_bin_sle_session_t *sess, uint8_t dap_cmd)
{
    if (sess == NULL) {
        return;
    }
    /* ID_DAP_Info (0x00) is read-only; ID_DAP_Disconnect (0x03) releases ownership on confirmed reply. */
    if (dap_cmd != 0x00U && dap_cmd != 0x03U) {
        sess->remote_dap_owned = true;
    }
}

bool e528h_bin_sle_session_note_dap_reply(e528h_bin_sle_session_t *sess, uint8_t dap_cmd, const uint8_t *rsp,
                                          uint16_t rsp_len, bool has_other_inflight)
{
    if (sess == NULL || dap_cmd != 0x03U) {
        return false;
    }
    if (rsp == NULL || rsp_len < 2U || rsp[0] != 0x03U || rsp[1] != 0x00U) {
        sess->remote_state_unknown = true;
        return false;
    }
    if (sess->active_stream_sid == 0U && !has_other_inflight) {
        sess->remote_dap_owned = false;
        return true;
    }
    return false;
}

void e528h_bin_sle_session_note_start_reply(e528h_bin_sle_session_t *sess, uint32_t link_gen, uint8_t stream_flags,
                                            bool pre_stream_dap_owned, const uint8_t *rsp, uint16_t rsp_len)
{
    if (sess == NULL) {
        return;
    }
    bool ok = (rsp != NULL && rsp_len >= 10U && rsp[0] == 0x01U && rsp[1] == 0x00U);
    uint16_t sid = ok ? e528h_get_u16_le(rsp + 8U) : 0U;
    if (ok && sid != 0U) {
        /* E528H_STREAM_FLAG_KEEP_CONNECTED = (1<<2), E528H_STREAM_FLAG_SYNTHETIC = (1<<3). */
        bool port_acquired = (stream_flags & (1U << 3U)) == 0U;
        bool keep_connected = (stream_flags & (1U << 2U)) != 0U;
        sess->active_stream_sid = sid;
        sess->active_stream_link_gen = link_gen;
        sess->active_stream_port_acquired = port_acquired;
        sess->active_stream_keep_connected = keep_connected;
        sess->pre_stream_dap_owned = pre_stream_dap_owned;
        if (port_acquired) {
            sess->remote_dap_owned = true;
        }
        return;
    }
    if (sess->active_stream_sid == 0U) {
        /* Failed START preserves pre-existing DAP ownership (aligned with arbiter.c FW-M21). */
        sess->remote_dap_owned = pre_stream_dap_owned;
    }
}

bool e528h_bin_sle_session_note_stop_reply(e528h_bin_sle_session_t *sess, uint32_t link_gen, uint16_t expected_sid,
                                           const uint8_t *rsp, uint16_t rsp_len, bool uart_drained,
                                           bool finished_ok)
{
    if (sess == NULL) {
        return false;
    }
    bool valid_hdr = (finished_ok && uart_drained && rsp != NULL && rsp_len >= 6U && rsp[0] == 0x02U &&
                      rsp[1] == 0x00U && rsp[2] == 0U);
    if (!valid_hdr) {
        sess->remote_state_unknown = true;
        return false;
    }
    uint16_t rsp_sid = e528h_get_u16_le(rsp + 4U);
    if (expected_sid == 0U) {
        /* Duplicate or idle STOP must never clear independent DAP ownership. */
        return true;
    }
    if (sess->active_stream_sid != expected_sid || sess->active_stream_link_gen != link_gen ||
        rsp_sid != expected_sid) {
        sess->remote_state_unknown = true;
        return false;
    }
    sess->active_stream_sid = 0U;
    sess->active_stream_link_gen = 0U;
    if (!sess->active_stream_port_acquired) {
        /* Synthetic stream never acquired or released the SWD port. */
        sess->remote_dap_owned = sess->pre_stream_dap_owned;
    } else if (sess->active_stream_keep_connected) {
        /* KEEP_CONNECTED retains Target SWD ownership until explicit valid DAP_Disconnect. */
        sess->remote_dap_owned = true;
    } else {
        /* AUTO_ATTACH non-KEEP_CONNECTED released Target SWD port on clean STOP. */
        sess->remote_dap_owned = false;
    }
    sess->active_stream_port_acquired = false;
    sess->active_stream_keep_connected = false;
    sess->pre_stream_dap_owned = false;
    return true;
}

void e528h_bin_sle_session_note_unknown(e528h_bin_sle_session_t *sess)
{
    if (sess != NULL) {
        sess->remote_state_unknown = true;
    }
}

void e528h_bin_sle_session_on_disconnect(e528h_bin_sle_session_t *sess)
{
    /* Target aborts stream and releases SWD automatically on SLE disconnect. */
    e528h_bin_sle_session_reset(sess);
}

bool e528h_bin_sle_session_is_dirty(const e528h_bin_sle_session_t *sess, bool has_sle_inflight)
{
    if (sess == NULL) {
        return has_sle_inflight;
    }
    return sess->remote_dap_owned || sess->remote_state_unknown || sess->active_stream_sid != 0U || has_sle_inflight;
}

e528h_bin_sle_inflight_t *e528h_bin_pipeline_sle_find_by_tag(e528h_bin_pipeline_t *pipe, uint32_t tag)
{
    if (pipe == NULL) {
        return NULL;
    }
    for (uint8_t i = 0U; i < E528H_BIN_INFLIGHT_SLOTS; i++) {
        if (pipe->sle_inflight[i].active && pipe->sle_inflight[i].tag == tag) {
            return &pipe->sle_inflight[i];
        }
    }
    return NULL;
}

/* Caller holds the pipeline mutex. Publish the response and retire its slot atomically. */
bool e528h_bin_pipeline_sle_finish(e528h_bin_pipeline_t *pipe, uint32_t tag, uint32_t wired_generation,
                                    uint32_t link_generation, const uint8_t *data, uint16_t len)
{
    e528h_bin_sle_inflight_t *op = e528h_bin_pipeline_sle_find_by_tag(pipe, tag);
    if (op == NULL || !op->completing || pipe->wired_generation != wired_generation) {
        return false;
    }
    bool valid = op->link_generation == link_generation && len <= DAP_PACKET_SIZE && (len == 0U || data != NULL);
    if (valid) {
        e528h_bin_pipeline_store_cache(pipe, op->type, op->seq, E528H_BIN_STATUS_OK, data, len);
    }
    op->active = false;
    return valid;
}

void e528h_bin_pipeline_sle_clear_by_tag(e528h_bin_pipeline_t *pipe, uint32_t tag)
{
    e528h_bin_sle_inflight_t *op = e528h_bin_pipeline_sle_find_by_tag(pipe, tag);
    if (op != NULL) {
        op->active = false;
    }
}

bool e528h_bin_pipeline_wired_is_inflight(const e528h_bin_pipeline_t *pipe, uint16_t seq)
{
    if (pipe == NULL) {
        return false;
    }
    for (uint8_t i = 0U; i < E528H_BIN_INFLIGHT_SLOTS; i++) {
        if (pipe->wired_inflight[i].active && pipe->wired_inflight[i].seq == seq) {
            return true;
        }
    }
    return false;
}

bool e528h_bin_pipeline_wired_mark_inflight(e528h_bin_pipeline_t *pipe, uint16_t seq)
{
    if (pipe == NULL) {
        return false;
    }
    for (uint8_t i = 0U; i < E528H_BIN_INFLIGHT_SLOTS; i++) {
        if (!pipe->wired_inflight[i].active) {
            pipe->wired_inflight[i].active = true;
            pipe->wired_inflight[i].seq = seq;
            return true;
        }
    }
    return false;
}

void e528h_bin_pipeline_wired_clear_inflight(e528h_bin_pipeline_t *pipe, uint16_t seq)
{
    if (pipe == NULL) {
        return;
    }
    for (uint8_t i = 0U; i < E528H_BIN_INFLIGHT_SLOTS; i++) {
        if (pipe->wired_inflight[i].active && pipe->wired_inflight[i].seq == seq) {
            pipe->wired_inflight[i].active = false;
            return;
        }
    }
}

e528h_bin_seq_result_t e528h_bin_pipeline_check_data_seq(e528h_bin_pipeline_t *pipe, uint16_t seq,
                                                         bool *nack_expected_out, uint16_t *expected_seq_out)
{
    if (nack_expected_out != NULL) {
        *nack_expected_out = false;
    }
    if (expected_seq_out != NULL) {
        *expected_seq_out = (pipe != NULL) ? pipe->expected_seq : 0U;
    }
    if (pipe == NULL) {
        return E528H_BIN_SEQ_MISMATCH;
    }
    if (!pipe->seq_armed || seq == pipe->expected_seq) {
        return E528H_BIN_SEQ_OK;
    }
    if (nack_expected_out != NULL) {
        int16_t delta = (int16_t)(seq - pipe->expected_seq);
        if (delta > 0 && delta <= 16 && !pipe->gap_nacked) {
            pipe->gap_nacked = true;
            *nack_expected_out = true;
        }
    }
    return E528H_BIN_SEQ_MISMATCH;
}

e528h_bin_seq_result_t e528h_bin_pipeline_check_ctrl_seq(const e528h_bin_pipeline_t *pipe, uint16_t seq,
                                                         bool allow_idle_forward_resync, bool any_inflight)
{
    if (pipe == NULL || seq == 0U) {
        return E528H_BIN_SEQ_MISMATCH;
    }
    if (!pipe->seq_armed || seq == pipe->expected_seq) {
        return E528H_BIN_SEQ_OK;
    }
    int16_t delta = (int16_t)(seq - pipe->expected_seq);
    /* Reject stale/replayed sequences and out-of-order sequences while DAP commands are in flight (FW-M7). */
    if (allow_idle_forward_resync && !any_inflight && delta > 0) {
        return E528H_BIN_SEQ_OK;
    }
    return E528H_BIN_SEQ_MISMATCH;
}

e528h_bin_seq_result_t e528h_bin_pipeline_accept_ctrl_seq(e528h_bin_pipeline_t *pipe, uint8_t type,
                                                          uint16_t seq, bool any_inflight)
{
    e528h_bin_seq_result_t res = e528h_bin_pipeline_check_ctrl_seq(pipe, seq, true, any_inflight);
    /* Retirement resets the pipeline. SET_MODE commits after the last
     * possible BUSY return so the same sequence can be retried. */
    if (res == E528H_BIN_SEQ_OK && type != E528H_BIN_CMD_EXIT_BIN && type != E528H_BIN_CMD_REBOOT &&
        type != E528H_BIN_CMD_SET_MODE) {
        e528h_bin_pipeline_advance_seq(pipe, seq);
    }
    return res;
}
