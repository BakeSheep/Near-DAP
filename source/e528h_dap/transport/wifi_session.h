/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TRANSPORT_WIFI_SESSION_H
#define E528H_TRANSPORT_WIFI_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define E528H_WIFI_DAP_HEADER_SIZE 8U
#define E528H_WIFI_TCP_TYPE_REQUEST 1U
#define E528H_WIFI_TCP_TYPE_RESPONSE 2U
#define E528H_WIFI_TCP_TYPE_STREAM_CTRL_REQ 3U
#define E528H_WIFI_TCP_TYPE_STREAM_CTRL_RSP 4U
#define E528H_WIFI_TCP_TYPE_STREAM_DATA 5U
#define E528H_WIFI_TCP_TYPE_STATUS_REQ 6U
#define E528H_WIFI_TCP_TYPE_STATUS_RSP 7U

/* FW-H19: total wall-clock budget for a single send_frame / send_iov call so a
 * trickling peer doing 1-byte partial writes cannot stall teardown or stream stop. */
#define E528H_WIFI_SEND_DEADLINE_US 800000ULL
#define E528H_WIFI_STALE_TAKEOVER_US 2500000ULL
#define E528H_WIFI_PARTIAL_RX_TIMEOUT_US 500000ULL

typedef enum {
    E528H_WIFI_HDR_OK = 0,
    E528H_WIFI_HDR_BAD_SIG = 1,
    E528H_WIFI_HDR_BAD_TYPE = 2,
    E528H_WIFI_HDR_BAD_FLAGS = 3,
    E528H_WIFI_HDR_BAD_LEN = 4,
} e528h_wifi_hdr_status_t;

typedef struct {
    volatile int fd;
    volatile uint32_t generation;
    volatile bool closing;
    volatile uint64_t last_rx_us;
} e528h_wifi_session_t;

typedef struct {
    bool handle_udp;
    bool handle_accept;
    bool handle_client_rx;
    bool check_ip_change;
} e528h_wifi_poll_actions_t;

void e528h_wifi_session_init(e528h_wifi_session_t *session);

/* Opens a new client connection under the TX mutex; returns the new non-zero generation. */
uint32_t e528h_wifi_session_open(e528h_wifi_session_t *session, int fd, uint64_t now_us);

/* Marks closing and returns the active fd so the caller can lwip_shutdown(fd, SHUT_RDWR)
 * BEFORE locking the TX mutex (FW-H19). */
int e528h_wifi_session_begin_close(e528h_wifi_session_t *session);

/* Detaches fd (-1) and marks closing while holding the TX mutex. */
void e528h_wifi_session_detach_fd(e528h_wifi_session_t *session);

bool e528h_wifi_session_can_send(const e528h_wifi_session_t *session, int fd, uint32_t generation);
bool e528h_wifi_session_is_current(const e528h_wifi_session_t *session, uint32_t generation);

/* Stale client takeover rule: allow replacement only when
 * no stream is active and at least stale_us elapsed since the last valid RX. */
bool e528h_wifi_session_allow_takeover(int fd, bool closing, bool stream_active, uint64_t last_rx_us,
                                       uint64_t now_us, uint64_t stale_us);

/* FW-H18: unified select() action planner ensuring UDP discovery and listener accept
 * are never starved under continuous TCP traffic. */
e528h_wifi_poll_actions_t e528h_wifi_plan_poll_actions(int ready, bool udp_ready, bool listener_ready,
                                                       bool client_ready);

/* Partial TCP frame timeout guard that does not reset on UDP/listener select wakeups. */
bool e528h_wifi_partial_rx_timed_out(size_t rx_len, uint64_t partial_since_us, uint64_t now_us,
                                     uint64_t timeout_us);

/* FW-H19: total wall-clock send budget and abort/closing check for partial-write loops. */
bool e528h_wifi_send_should_continue(uint64_t now_us, uint64_t deadline_us, bool closing,
                                     const volatile bool *abort_flag);

/* Validates incoming TCP request header ("DAP\0", len, type, reserved=0). */
e528h_wifi_hdr_status_t e528h_wifi_parse_req_header(const uint8_t header[E528H_WIFI_DAP_HEADER_SIZE],
                                                    uint16_t max_packet_size, uint8_t *type_out,
                                                    uint16_t *len_out);

/* Audit row 301: secondary worker-side message size and command length validation. */
bool e528h_wifi_validate_cmd_msg(size_t msg_size, size_t hdr_size, uint8_t type, uint16_t length,
                                 uint16_t max_packet_size);

/* SAVE is allowed as the second argument for open APs, or after the key. */
bool e528h_wifi_parse_save(const char *key, const char *option, bool *persist);

/* NV clear only clears the saved flag if the NV write actually succeeded. */
bool e528h_wifi_nv_apply_clear_result(bool was_saved, bool nv_write_ok);

#endif
