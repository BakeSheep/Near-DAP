/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TRANSPORT_UART_BRIDGE_STATE_H
#define E528H_TRANSPORT_UART_BRIDGE_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "core/session.h"
#include "transport/sle_state.h"

#define E528H_UART_BRIDGE_BAUD 115200U
#define E528H_UART_BRIDGE_SLE_CHUNK_MAX 256U
#define E528H_UART_BRIDGE_PREFIX_MAX 6U
#define E528H_UART_BRIDGE_AT_LINE_MAX 256U
#define E528H_UART_BRIDGE_PREFIX_TIMEOUT_US 25000ULL
#define E528H_UART_BRIDGE_CRLF_WAIT_US 3000ULL
#define E528H_UART_BRIDGE_AT_LINE_TIMEOUT_US 500000ULL
#define E528H_UART_BRIDGE_AT_GUARD_US 2000000ULL
#define E528H_UART_BRIDGE_IMPLICIT_DAP_PAUSE_US 2000000ULL

/* Lock-free SPSC byte ring (capacity must be a power of two). */
typedef struct {
    uint8_t *buf;
    uint32_t size;
    uint32_t mask;
    volatile uint32_t head;
    volatile uint32_t tail;
} e528h_byte_ring_t;

void e528h_byte_ring_init(e528h_byte_ring_t *ring, uint8_t *storage, uint32_t size_pow2);
void e528h_byte_ring_reset(e528h_byte_ring_t *ring);
uint32_t e528h_byte_ring_push(e528h_byte_ring_t *ring, const uint8_t *data, uint32_t len);
uint32_t e528h_byte_ring_peek(const e528h_byte_ring_t *ring, uint8_t *dst, uint32_t max_len);
void e528h_byte_ring_consume(e528h_byte_ring_t *ring, uint32_t len);
uint32_t e528h_byte_ring_pop(e528h_byte_ring_t *ring, uint8_t *dst, uint32_t max_len);
bool e528h_byte_ring_has_data(const e528h_byte_ring_t *ring);

/* UART0 idle splitter: buffers complete AT+E5... / AT+RST... lines for atomic
 * delivery to the AT engine while passing all other bytes transparently. */
typedef enum {
    E528H_SPLIT_PASS = 0,
    E528H_SPLIT_MATCHING = 1,
    E528H_SPLIT_AT_LINE = 2,
    E528H_SPLIT_AT_WAIT_LF = 3,
} e528h_uart0_split_state_t;

typedef struct {
    void (*on_at_begin)(void *ctx);
    void (*emit_at)(void *ctx, const uint8_t *data, uint16_t len);
    void (*emit_pass)(void *ctx, const uint8_t *data, uint16_t len);
} e528h_uart0_splitter_cbs_t;

typedef struct {
    e528h_uart0_split_state_t state;
    uint8_t prefix[E528H_UART_BRIDGE_PREFIX_MAX];
    uint8_t prefix_len;
    uint8_t at_line[E528H_UART_BRIDGE_AT_LINE_MAX];
    uint16_t at_line_len;
    uint64_t match_start_us;
    uint64_t last_at_rx_us;
} e528h_uart0_splitter_t;

void e528h_uart0_splitter_init(e528h_uart0_splitter_t *sp);
void e528h_uart0_splitter_reset(e528h_uart0_splitter_t *sp);
void e528h_uart0_splitter_feed(e528h_uart0_splitter_t *sp, const uint8_t *data, uint16_t len, uint64_t now_us,
                               const e528h_uart0_splitter_cbs_t *cbs, void *ctx);
void e528h_uart0_splitter_poll(e528h_uart0_splitter_t *sp, uint64_t now_us,
                               const e528h_uart0_splitter_cbs_t *cbs, void *ctx);
bool e528h_uart0_splitter_pending_timeout(const e528h_uart0_splitter_t *sp);

/* Coexistence & routing policy for wired + symmetric SLE UART passthrough. */
typedef enum {
    E528H_UART_ROUTE_NONE = 0,
    E528H_UART_ROUTE_LOCAL = 1,
    E528H_UART_ROUTE_SLE = 2,
} e528h_uart_route_t;

typedef enum {
    E528H_SLE_CTRL_NONE = 0,
    E528H_SLE_CTRL_SEND_PAUSE = 1,
    E528H_SLE_CTRL_SEND_RESUME = 2,
} e528h_uart_bridge_sle_ctrl_action_t;

typedef struct {
    bool uart2_hw_wanted;
    e528h_uart_route_t uart2_rx_route; /* NONE, LOCAL (-> UART0 TX), SLE (-> peer UART0 TX) */
    e528h_uart_route_t uart0_rx_route; /* NONE, LOCAL (-> UART2 TX), SLE (-> peer UART2 TX) */
    bool uart0_tx_from_bridge_allowed;
    bool sle_to_uart2_allowed;
} e528h_uart_bridge_routes_t;

typedef struct {
    uint64_t at_guard_until_us;
    bool remote_explicit_pause;
    uint64_t remote_dap_pause_until_us;
    bool uart0_tx_needs_newline;
    bool peer_pause_sent;
} e528h_uart_bridge_policy_t;

void e528h_uart_bridge_policy_init(e528h_uart_bridge_policy_t *pol);
void e528h_uart_bridge_policy_note_at(e528h_uart_bridge_policy_t *pol, uint64_t now_us);
bool e528h_uart_bridge_policy_take_newline_needed(e528h_uart_bridge_policy_t *pol);
void e528h_uart_bridge_policy_note_uart0_tx(e528h_uart_bridge_policy_t *pol, const uint8_t *data, uint16_t len);
void e528h_uart_bridge_policy_on_sle_ctrl(e528h_uart_bridge_policy_t *pol, bool pause);
void e528h_uart_bridge_policy_on_remote_dap(e528h_uart_bridge_policy_t *pol, uint64_t now_us);
void e528h_uart_bridge_policy_on_sle_disconnect(e528h_uart_bridge_policy_t *pol);
bool e528h_uart_bridge_policy_at_muted(const e528h_uart_bridge_policy_t *pol, uint64_t now_us);
bool e528h_uart_bridge_policy_remote_paused(const e528h_uart_bridge_policy_t *pol, uint64_t now_us);
e528h_uart_bridge_sle_ctrl_action_t e528h_uart_bridge_policy_next_sle_ctrl(const e528h_uart_bridge_policy_t *pol,
                                                                           e528h_mode_t mode,
                                                                           bool sle_link_ready,
                                                                           bool busy,
                                                                           uint64_t now_us);
void e528h_uart_bridge_policy_commit_sle_ctrl(e528h_uart_bridge_policy_t *pol,
                                              e528h_uart_bridge_sle_ctrl_action_t sent_action);
e528h_uart_bridge_routes_t e528h_uart_bridge_eval_routes(const e528h_uart_bridge_policy_t *pol,
                                                         e528h_mode_t mode,
                                                         bool bin_active,
                                                         e528h_stream_sink_t swd_owner,
                                                         e528h_stream_sink_t stream_sink,
                                                         bool mode_changing,
                                                         bool sle_link_ready,
                                                         uint64_t now_us);

#endif
