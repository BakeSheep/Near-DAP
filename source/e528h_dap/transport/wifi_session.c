/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/wifi_session.h"

#include <string.h>

static bool is_save(const char *s)
{
    return s != NULL && (s[0] == 'S' || s[0] == 's') && (s[1] == 'A' || s[1] == 'a') &&
           (s[2] == 'V' || s[2] == 'v') && (s[3] == 'E' || s[3] == 'e') && s[4] == '\0';
}

bool e528h_wifi_parse_save(const char *key, const char *option, bool *persist)
{
    if (persist == NULL || (option != NULL && (!is_save(option) || is_save(key)))) {
        return false;
    }
    *persist = option != NULL || is_save(key);
    return true;
}

void e528h_wifi_session_init(e528h_wifi_session_t *session)
{
    if (session == NULL) {
        return;
    }
    session->fd = -1;
    session->generation = 0U;
    session->closing = false;
    session->last_rx_us = 0ULL;
}

uint32_t e528h_wifi_session_open(e528h_wifi_session_t *session, int fd, uint64_t now_us)
{
    if (session == NULL) {
        return 0U;
    }
    uint32_t next_gen = session->generation + 1U;
    if (next_gen == 0U) {
        next_gen = 1U;
    }
    session->generation = next_gen;
    session->fd = fd;
    session->closing = false;
    session->last_rx_us = now_us;
    return next_gen;
}

int e528h_wifi_session_begin_close(e528h_wifi_session_t *session)
{
    if (session == NULL) {
        return -1;
    }
    session->closing = true;
    return session->fd;
}

void e528h_wifi_session_detach_fd(e528h_wifi_session_t *session)
{
    if (session == NULL) {
        return;
    }
    session->closing = true;
    session->fd = -1;
}

bool e528h_wifi_session_can_send(const e528h_wifi_session_t *session, int fd, uint32_t generation)
{
    if (session == NULL || fd < 0 || generation == 0U) {
        return false;
    }
    return !session->closing && session->fd == fd && session->generation == generation;
}

bool e528h_wifi_session_is_current(const e528h_wifi_session_t *session, uint32_t generation)
{
    if (session == NULL || generation == 0U) {
        return false;
    }
    return !session->closing && session->fd >= 0 && session->generation == generation;
}

bool e528h_wifi_session_allow_takeover(int fd, bool closing, bool stream_active, uint64_t last_rx_us,
                                       uint64_t now_us, uint64_t stale_us)
{
    if (fd < 0 || closing || stream_active) {
        return false;
    }
    return now_us >= last_rx_us && (now_us - last_rx_us) >= stale_us;
}

e528h_wifi_poll_actions_t e528h_wifi_plan_poll_actions(int ready, bool udp_ready, bool listener_ready,
                                                       bool client_ready)
{
    e528h_wifi_poll_actions_t actions = {0};
    if (ready < 0) {
        return actions;
    }
    if (ready == 0) {
        actions.check_ip_change = true;
        return actions;
    }
    actions.handle_udp = udp_ready;
    actions.handle_accept = listener_ready;
    actions.handle_client_rx = client_ready;
    return actions;
}

bool e528h_wifi_partial_rx_timed_out(size_t rx_len, uint64_t partial_since_us, uint64_t now_us,
                                     uint64_t timeout_us)
{
    if (rx_len == 0U) {
        return false;
    }
    return now_us >= partial_since_us && (now_us - partial_since_us) >= timeout_us;
}

bool e528h_wifi_send_should_continue(uint64_t now_us, uint64_t deadline_us, bool closing,
                                     const volatile bool *abort_flag)
{
    if (closing || (abort_flag != NULL && *abort_flag)) {
        return false;
    }
    return (int64_t)(now_us - deadline_us) < 0;
}

e528h_wifi_hdr_status_t e528h_wifi_parse_req_header(const uint8_t header[E528H_WIFI_DAP_HEADER_SIZE],
                                                    uint16_t max_packet_size, uint8_t *type_out,
                                                    uint16_t *len_out)
{
    static const uint8_t sig[4] = { 'D', 'A', 'P', 0U };
    if (header == NULL || memcmp(header, sig, sizeof(sig)) != 0) {
        return E528H_WIFI_HDR_BAD_SIG;
    }
    uint16_t length = (uint16_t)header[4] | (uint16_t)((uint16_t)header[5] << 8U);
    uint8_t type = header[6];
    if (type != E528H_WIFI_TCP_TYPE_REQUEST && type != E528H_WIFI_TCP_TYPE_STREAM_CTRL_REQ &&
        type != E528H_WIFI_TCP_TYPE_STATUS_REQ) {
        return E528H_WIFI_HDR_BAD_TYPE;
    }
    if (header[7] != 0U) {
        return E528H_WIFI_HDR_BAD_FLAGS;
    }
    if (type == E528H_WIFI_TCP_TYPE_STATUS_REQ) {
        if (length != 0U) {
            return E528H_WIFI_HDR_BAD_LEN;
        }
    } else if (length == 0U || length > max_packet_size) {
        return E528H_WIFI_HDR_BAD_LEN;
    }
    if (type_out != NULL) {
        *type_out = type;
    }
    if (len_out != NULL) {
        *len_out = length;
    }
    return E528H_WIFI_HDR_OK;
}

bool e528h_wifi_validate_cmd_msg(size_t msg_size, size_t hdr_size, uint8_t type, uint16_t length,
                                 uint16_t max_packet_size)
{
    if (type != E528H_WIFI_TCP_TYPE_REQUEST && type != E528H_WIFI_TCP_TYPE_STREAM_CTRL_REQ &&
        type != E528H_WIFI_TCP_TYPE_STATUS_REQ) {
        return false;
    }
    if (type == E528H_WIFI_TCP_TYPE_STATUS_REQ) {
        if (length != 0U) {
            return false;
        }
    } else if (length == 0U || length > max_packet_size) {
        return false;
    }
    if (msg_size < hdr_size || (msg_size - hdr_size) < (size_t)length) {
        return false;
    }
    return true;
}

bool e528h_wifi_nv_apply_clear_result(bool was_saved, bool nv_write_ok)
{
    return nv_write_ok ? false : was_saved;
}
