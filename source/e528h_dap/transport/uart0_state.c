/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/uart0_state.h"
#include <stddef.h>

void e528h_uart_tx_tracker_init(e528h_uart_tx_tracker_t *tracker)
{
    if (tracker == NULL) {
        return;
    }
    tracker->next_cookie = 0U;
    tracker->active_cookie = 0U;
    tracker->completed_cookie = 0U;
    tracker->in_flight = false;
    tracker->succeeded = false;
    tracker->hardware_stopped = true;
    tracker->dma_channel = 0xFFU;
}

uint32_t e528h_uart_tx_tracker_begin(e528h_uart_tx_tracker_t *tracker, uint8_t dma_channel)
{
    if (tracker == NULL) {
        return 0U;
    }
    if (++tracker->next_cookie == 0U) {
        ++tracker->next_cookie;
    }
    tracker->active_cookie = tracker->next_cookie;
    tracker->in_flight = true;
    tracker->succeeded = false;
    tracker->hardware_stopped = false;
    tracker->dma_channel = dma_channel;
    return tracker->active_cookie;
}

bool e528h_uart_tx_tracker_complete(e528h_uart_tx_tracker_t *tracker, uint32_t cookie, bool ok)
{
    if (tracker == NULL || cookie == 0U || !tracker->in_flight || cookie != tracker->active_cookie) {
        return false;
    }
    tracker->completed_cookie = cookie;
    tracker->succeeded = ok;
    tracker->in_flight = false;
    tracker->hardware_stopped = true;
    return true;
}

bool e528h_uart_tx_tracker_is_done(const e528h_uart_tx_tracker_t *tracker, uint32_t cookie, bool *ok_out)
{
    if (tracker == NULL || cookie == 0U) {
        return false;
    }
    if (!tracker->in_flight && tracker->completed_cookie == cookie) {
        if (ok_out != NULL) {
            *ok_out = tracker->succeeded;
        }
        return true;
    }
    return false;
}

bool e528h_uart_tx_tracker_abort(e528h_uart_tx_tracker_t *tracker, uint32_t cookie, uint8_t *dma_channel_out)
{
    if (tracker == NULL || cookie == 0U || !tracker->in_flight || cookie != tracker->active_cookie) {
        return false;
    }
    if (dma_channel_out != NULL) {
        *dma_channel_out = tracker->dma_channel;
    }
    tracker->active_cookie = 0U;
    tracker->in_flight = false;
    tracker->succeeded = false;
    tracker->hardware_stopped = false;
    return true;
}

void e528h_uart_tx_tracker_mark_hw_stopped(e528h_uart_tx_tracker_t *tracker)
{
    if (tracker != NULL) {
        tracker->hardware_stopped = true;
        tracker->dma_channel = 0xFFU;
    }
}

bool e528h_uart_tx_tracker_buffer_reusable(const e528h_uart_tx_tracker_t *tracker)
{
    return tracker != NULL && !tracker->in_flight && tracker->hardware_stopped;
}

uint32_t e528h_uart_rx_dma_calc_head(uint32_t dest_addr, uint32_t ring_base, uint32_t ring_size,
                                     uint32_t current_head)
{
    if (ring_size == 0U || (ring_size & (ring_size - 1U)) != 0U) {
        return current_head;
    }
    if (dest_addr < ring_base || dest_addr > ring_base + ring_size) {
        return current_head;
    }
    return (dest_addr - ring_base) & (ring_size - 1U);
}

bool e528h_uart_rx_has_pending_readonly(bool bin_active, bool dma_active, uint32_t dest_addr, uint32_t ring_base,
                                        uint32_t ring_size, uint32_t rx_head, uint32_t rx_tail,
                                        uint16_t resync_pos, uint16_t resync_len)
{
    if (!bin_active) {
        return false;
    }
    if (resync_pos < resync_len || rx_head != rx_tail) {
        return true;
    }
    if (dma_active) {
        uint32_t observed_head = e528h_uart_rx_dma_calc_head(dest_addr, ring_base, ring_size, rx_head);
        if (observed_head != rx_tail) {
            return true;
        }
    }
    return false;
}
