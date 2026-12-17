/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/uart0_state.h"
#include <string.h>
#include "protocol/bin_frame.h"
#include "stream/stream_types.h"

void e528h_uart_stream_observe(e528h_uart_stream_evidence_t *st, uint16_t tag, const uint8_t *data, uint16_t len)
{
    if (len < E528H_STREAM_BATCH_HDR_SIZE || data[0] != E528H_STREAM_PROTO_VERSION) {
        st->discontinuities++;
        return;
    }
    uint32_t frame = e528h_get_u16_le(data + 4U) | ((uint32_t)e528h_get_u16_le(data + 6U) << 16U);
    uint32_t first = e528h_get_u16_le(data + 8U) | ((uint32_t)e528h_get_u16_le(data + 10U) << 16U);
    uint32_t count = e528h_get_u16_le(data + 20U);
    if (count == 0U || data[22] == 0U || len != E528H_STREAM_BATCH_HDR_SIZE + count * data[22] ||
        tag != (uint16_t)frame || (st->samples != 0U && (frame != st->last_frame + 1U || first != st->end_sample))) {
        st->discontinuities++;
    }
    if (st->samples == 0U) {
        st->first_frame = frame;
        st->first_sample = first;
    }
    st->last_frame = frame;
    st->end_sample = first + count;
    st->samples += count;
}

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

void e528h_uart_tx_int_init(e528h_uart_tx_int_t *tx)
{
    if (tx == NULL) {
        return;
    }
    tx->cookie_seq = 0U;
    tx->waiting = 0U;
    tx->completed = 0U;
}

uint32_t e528h_uart_tx_int_alloc_cookie(e528h_uart_tx_int_t *tx)
{
    if (tx == NULL) {
        return 0U;
    }
    if (++tx->cookie_seq == 0U) {
        ++tx->cookie_seq;
    }
    return tx->cookie_seq;
}

void e528h_uart_tx_int_arm_wait(e528h_uart_tx_int_t *tx, uint32_t cookie)
{
    if (tx != NULL) {
        tx->waiting = cookie;
    }
}

bool e528h_uart_tx_int_complete(e528h_uart_tx_int_t *tx, uint32_t cookie)
{
    if (tx == NULL || cookie == 0U) {
        return false;
    }
    if (tx->completed == 0U || (int32_t)(cookie - tx->completed) > 0) {
        tx->completed = cookie;
    }
    uint32_t waiting = tx->waiting;
    return waiting != 0U && (int32_t)(cookie - waiting) >= 0;
}

bool e528h_uart_tx_int_is_reached(const e528h_uart_tx_int_t *tx, uint32_t cookie)
{
    if (tx == NULL || cookie == 0U || tx->completed == 0U) {
        return false;
    }
    return (int32_t)(tx->completed - cookie) >= 0;
}

bool e528h_uart_tx_int_timed_out(uint64_t now_us, uint64_t deadline_us, bool hw_pending,
                                 uint8_t *timeout_count, uint8_t max_timeouts)
{
    /* Absolute deadline prevents unbounded wait even if HW keeps reporting pending or sem wakes early (FW-H7). */
    if (now_us >= deadline_us) {
        return true;
    }
    if (timeout_count != NULL) {
        if (*timeout_count < UINT8_MAX) {
            (*timeout_count)++;
        }
        if (*timeout_count >= max_timeouts && !hw_pending) {
            return true;
        }
    }
    return false;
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

/* e528h_uart_rx_irq_push is defined static inline in uart0_state.h for SRAM ISR locality. */

void e528h_uart_tx_ring_init(e528h_uart_tx_ring_t *ring, uint32_t slots)
{
    if (ring == NULL) {
        return;
    }
    ring->slots = slots;
    ring->head = 0U;
    ring->tail = 0U;
    ring->space_waiter = false;
}

bool e528h_uart_tx_ring_try_wait(e528h_uart_tx_ring_t *ring)
{
    if (ring == NULL || ring->slots == 0U) {
        return false;
    }
    if ((ring->head - ring->tail) < ring->slots) {
        return false;
    }
    ring->space_waiter = true;
    return true;
}

bool e528h_uart_tx_ring_consume_one(e528h_uart_tx_ring_t *ring, bool *wake_waiter_out)
{
    if (wake_waiter_out != NULL) {
        *wake_waiter_out = false;
    }
    if (ring == NULL || ring->tail == ring->head) {
        return false;
    }
    ring->tail = ring->tail + 1U;
    if (ring->space_waiter) {
        ring->space_waiter = false;
        if (wake_waiter_out != NULL) {
            *wake_waiter_out = true;
        }
    }
    return true;
}

void e528h_uart_tx_ring_reset(e528h_uart_tx_ring_t *ring, bool *wake_waiter_out)
{
    if (wake_waiter_out != NULL) {
        *wake_waiter_out = false;
    }
    if (ring == NULL) {
        return;
    }
    ring->head = 0U;
    ring->tail = 0U;
    if (ring->space_waiter) {
        ring->space_waiter = false;
        if (wake_waiter_out != NULL) {
            *wake_waiter_out = true;
        }
    }
}

void e528h_uart_stream_ring_init(e528h_uart_stream_ring_t *ring, uint32_t slots)
{
    if (ring == NULL) {
        return;
    }
    ring->slots = slots;
    ring->head = 0U;
    ring->tail = 0U;
    ring->epoch = 1U;
    ring->writing = false;
    ring->paused = false;
    ring->space_waiter = false;
}

bool e528h_uart_stream_ring_reserve(e528h_uart_stream_ring_t *ring, uint32_t *slot_idx_out, uint32_t *epoch_out)
{
    if (ring == NULL || ring->slots == 0U || ring->paused || ring->writing) {
        return false;
    }
    uint32_t head = ring->head;
    if ((head - ring->tail) >= ring->slots) {
        return false;
    }
    ring->writing = true;
    if (slot_idx_out != NULL) {
        *slot_idx_out = head;
    }
    if (epoch_out != NULL) {
        *epoch_out = ring->epoch;
    }
    return true;
}

bool e528h_uart_stream_ring_commit(e528h_uart_stream_ring_t *ring, uint32_t slot_idx, uint32_t epoch, bool active)
{
    if (ring == NULL || epoch != ring->epoch) {
        return false;
    }
    ring->writing = false;
    if (!active || ring->paused || slot_idx != ring->head) {
        return false;
    }
    ring->head = slot_idx + 1U;
    return true;
}

uint32_t e528h_uart_stream_ring_consume(e528h_uart_stream_ring_t *ring, uint32_t count, bool *wake_waiter_out)
{
    if (wake_waiter_out != NULL) {
        *wake_waiter_out = false;
    }
    if (ring == NULL || count == 0U) {
        return 0U;
    }
    uint32_t avail = ring->head - ring->tail;
    uint32_t consumed = (count < avail) ? count : avail;
    if (consumed > 0U) {
        ring->tail = ring->tail + consumed;
        if (ring->space_waiter) {
            ring->space_waiter = false;
            if (wake_waiter_out != NULL) {
                *wake_waiter_out = true;
            }
        }
    }
    return consumed;
}

void e528h_uart_stream_ring_reset(e528h_uart_stream_ring_t *ring)
{
    if (ring == NULL) {
        return;
    }
    ring->epoch++;
    ring->head = 0U;
    ring->tail = 0U;
    ring->writing = false;
    ring->paused = false;
}

bool e528h_uart_enter_try_schedule(bool bin_active, volatile uint32_t *pending_baud, uint32_t baudrate)
{
    if (pending_baud == NULL || baudrate == 0U || bin_active || *pending_baud != 0U) {
        return false;
    }
    *pending_baud = baudrate;
    return true;
}
