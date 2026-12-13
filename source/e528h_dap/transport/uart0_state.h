/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TRANSPORT_UART0_STATE_H
#define E528H_TRANSPORT_UART0_STATE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t next_cookie;
    uint32_t active_cookie;
    uint32_t completed_cookie;
    bool in_flight;
    bool succeeded;
    bool hardware_stopped;
    uint8_t dma_channel;
} e528h_uart_tx_tracker_t;

void e528h_uart_tx_tracker_init(e528h_uart_tx_tracker_t *tracker);
uint32_t e528h_uart_tx_tracker_begin(e528h_uart_tx_tracker_t *tracker, uint8_t dma_channel);
bool e528h_uart_tx_tracker_complete(e528h_uart_tx_tracker_t *tracker, uint32_t cookie, bool ok);
bool e528h_uart_tx_tracker_is_done(const e528h_uart_tx_tracker_t *tracker, uint32_t cookie, bool *ok_out);
bool e528h_uart_tx_tracker_abort(e528h_uart_tx_tracker_t *tracker, uint32_t cookie, uint8_t *dma_channel_out);
void e528h_uart_tx_tracker_mark_hw_stopped(e528h_uart_tx_tracker_t *tracker);
bool e528h_uart_tx_tracker_buffer_reusable(const e528h_uart_tx_tracker_t *tracker);

uint32_t e528h_uart_rx_dma_calc_head(uint32_t dest_addr, uint32_t ring_base, uint32_t ring_size,
                                     uint32_t current_head);
bool e528h_uart_rx_has_pending_readonly(bool bin_active, bool dma_active, uint32_t dest_addr, uint32_t ring_base,
                                        uint32_t ring_size, uint32_t rx_head, uint32_t rx_tail,
                                        uint16_t resync_pos, uint16_t resync_len);

#endif
