/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TRANSPORT_UART0_H
#define E528H_TRANSPORT_UART0_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define E528H_UART0_HOST_STATS_PAYLOAD_SIZE 76U
#define E528H_UART0_RX_ERROR_FALLBACK_COUNT 4U
#define E528H_UART0_RX_ERROR_QUIET_US 250000ULL

bool e528h_uart0_init(void);
bool e528h_uart0_is_supported_baud(uint32_t baud);
bool e528h_uart0_enter_binary(uint32_t baudrate);
bool e528h_uart0_select_sle_rx(bool use_dma);
void e528h_uart0_exit_to_at(void);

bool e528h_uart0_is_active(void);
uint32_t e528h_uart0_get_baudrate(void);
bool e528h_uart0_rx_dma_active(void);

void e528h_uart0_rx_sync_head(void);
bool e528h_uart0_rx_has_data(void);
bool e528h_uart0_rx_pop_byte(uint8_t *byte_out);
uint32_t e528h_uart0_rx_pop_chunk(uint8_t *dst, uint32_t max_len);
bool e528h_uart0_rx_has_pending_readonly(uint16_t resync_pos, uint16_t resync_len);

void e528h_uart0_rx_wake(void);
void e528h_uart0_rx_wait_inactive(uint32_t timeout_ms);
void e528h_uart0_rx_wait_dma(uint32_t step_us);
bool e528h_uart0_rx_wait_irq(uint32_t timeout_ms, bool has_pending_work);

void e528h_uart0_note_rx_valid(uint64_t now_us);
uint64_t e528h_uart0_last_rx_us(void);
bool e528h_uart0_should_fallback(uint64_t now_us);

void e528h_uart0_send_frame(uint8_t type, uint8_t status, uint16_t seq, const uint8_t *payload, uint16_t len);
void e528h_uart0_send_sle_reply(uint32_t wired_gen, uint32_t link_gen, uint8_t type, uint16_t seq,
                                const uint8_t *payload, uint16_t len);
bool e528h_uart0_write_bridge(const uint8_t *data, uint16_t len);

bool e528h_uart0_stream_push_sle(uint16_t seq, const uint8_t *payload, uint16_t len, uint16_t expected_sid);
bool e528h_uart0_stream_send_wired(uint16_t seq, const uint8_t *payload, uint16_t len,
                                   const volatile bool *abort_flag);
void e528h_uart0_stream_reset(void);
void e528h_uart0_stream_abort(void);
bool e528h_uart0_stream_tx_idle(void);
bool e528h_uart0_stream_drain(uint32_t timeout_us);

void e528h_uart0_host_stream_set_session_id(uint16_t session_id);
void e528h_uart0_host_stream_set_sink_only(bool sink_only);
void e528h_uart0_host_stream_reset_stats(void);
uint32_t e528h_uart0_host_stream_uart_tx_drops(void);
uint16_t e528h_uart0_host_stream_build_stats(uint8_t out[E528H_UART0_HOST_STATS_PAYLOAD_SIZE]);

#endif
