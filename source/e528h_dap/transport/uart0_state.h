/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TRANSPORT_UART0_STATE_H
#define E528H_TRANSPORT_UART0_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Optional Host-only receive evidence. The SLE tag carries just the low 16 bits. */
typedef struct {
    uint32_t first_frame;
    uint32_t last_frame;
    uint32_t first_sample;
    uint32_t end_sample;
    uint32_t samples;
    uint32_t discontinuities;
} e528h_uart_stream_evidence_t;

void e528h_uart_stream_observe(e528h_uart_stream_evidence_t *st, uint16_t tag, const uint8_t *data, uint16_t len);

typedef enum {
    E528H_UART_RX_MODE_OFF = 0,
    E528H_UART_RX_MODE_DMA = 1,
    E528H_UART_RX_MODE_IRQ = 2,
} e528h_uart_rx_mode_t;

static inline bool e528h_uart_sle_rx_dma_allowed(uint32_t baud, bool requested, bool wired,
                                                bool host, bool local_busy)
{
    return requested && !wired && host && !local_busy && baud == 2000000U;
}

static inline bool e528h_uart_tx_dma_allowed(bool wired_session, bool local_stream)
{
    return !wired_session && !local_stream;
}

typedef struct {
    uint32_t next_cookie;
    uint32_t active_cookie;
    uint32_t completed_cookie;
    bool in_flight;
    bool succeeded;
    bool hardware_stopped;
    uint8_t dma_channel;
} e528h_uart_tx_tracker_t;

typedef struct {
    uint32_t cookie_seq;
    volatile uint32_t waiting;
    volatile uint32_t completed;
} e528h_uart_tx_int_t;

typedef struct {
    uint32_t slots;
    volatile uint32_t head;
    volatile uint32_t tail;
    volatile bool space_waiter;
} e528h_uart_tx_ring_t;

typedef struct {
    uint32_t slots;
    volatile uint32_t head;
    volatile uint32_t tail;
    uint32_t epoch;
    volatile bool writing;
    volatile bool paused;
    volatile bool space_waiter;
} e528h_uart_stream_ring_t;

static inline bool e528h_uart_tx_drained(const e528h_uart_tx_ring_t *tx, const e528h_uart_stream_ring_t *stream,
                                         bool busy, bool stream_in_flight)
{
    return !busy && tx->head == tx->tail && stream->head == stream->tail && !stream->writing && !stream_in_flight;
}

void e528h_uart_tx_tracker_init(e528h_uart_tx_tracker_t *tracker);
uint32_t e528h_uart_tx_tracker_begin(e528h_uart_tx_tracker_t *tracker, uint8_t dma_channel);
bool e528h_uart_tx_tracker_complete(e528h_uart_tx_tracker_t *tracker, uint32_t cookie, bool ok);
bool e528h_uart_tx_tracker_is_done(const e528h_uart_tx_tracker_t *tracker, uint32_t cookie, bool *ok_out);
bool e528h_uart_tx_tracker_abort(e528h_uart_tx_tracker_t *tracker, uint32_t cookie, uint8_t *dma_channel_out);
void e528h_uart_tx_tracker_mark_hw_stopped(e528h_uart_tx_tracker_t *tracker);
bool e528h_uart_tx_tracker_buffer_reusable(const e528h_uart_tx_tracker_t *tracker);

void e528h_uart_tx_int_init(e528h_uart_tx_int_t *tx);
uint32_t e528h_uart_tx_int_alloc_cookie(e528h_uart_tx_int_t *tx);
void e528h_uart_tx_int_arm_wait(e528h_uart_tx_int_t *tx, uint32_t cookie);
bool e528h_uart_tx_int_complete(e528h_uart_tx_int_t *tx, uint32_t cookie);
bool e528h_uart_tx_int_is_reached(const e528h_uart_tx_int_t *tx, uint32_t cookie);
bool e528h_uart_tx_int_timed_out(uint64_t now_us, uint64_t deadline_us, bool hw_pending,
                                 uint8_t *timeout_count, uint8_t max_timeouts);

uint32_t e528h_uart_rx_dma_calc_head(uint32_t dest_addr, uint32_t ring_base, uint32_t ring_size,
                                     uint32_t current_head);
bool e528h_uart_rx_has_pending_readonly(bool bin_active, bool dma_active, uint32_t dest_addr, uint32_t ring_base,
                                        uint32_t ring_size, uint32_t rx_head, uint32_t rx_tail,
                                        uint16_t resync_pos, uint16_t resync_len);
static inline uint32_t e528h_uart_rx_irq_push(uint8_t *ring, uint32_t ring_size, uint32_t head, uint32_t tail,
                                              const uint8_t *src, uint32_t len, uint32_t *new_head_out)
{
    if (new_head_out != NULL) {
        *new_head_out = head;
    }
    if (ring == NULL || src == NULL || len == 0U || ring_size < 2U || (ring_size & (ring_size - 1U)) != 0U) {
        return 0U;
    }
    uint32_t mask = ring_size - 1U;
    uint32_t free_space = (tail - head - 1U) & mask;
    uint32_t to_copy = (len < free_space) ? len : free_space;
    if (to_copy > 0U) {
        uint32_t first = ring_size - head;
        if (first > to_copy) {
            first = to_copy;
        }
        (void)memcpy(ring + head, src, first);
        if (to_copy > first) {
            (void)memcpy(ring, src + first, to_copy - first);
        }
        if (new_head_out != NULL) {
            *new_head_out = (head + to_copy) & mask;
        }
    }
    return to_copy;
}

void e528h_uart_tx_ring_init(e528h_uart_tx_ring_t *ring, uint32_t slots);
bool e528h_uart_tx_ring_try_wait(e528h_uart_tx_ring_t *ring);
bool e528h_uart_tx_ring_consume_one(e528h_uart_tx_ring_t *ring, bool *wake_waiter_out);
void e528h_uart_tx_ring_reset(e528h_uart_tx_ring_t *ring, bool *wake_waiter_out);

void e528h_uart_stream_ring_init(e528h_uart_stream_ring_t *ring, uint32_t slots);
bool e528h_uart_stream_ring_reserve(e528h_uart_stream_ring_t *ring, uint32_t *slot_idx_out, uint32_t *epoch_out);
bool e528h_uart_stream_ring_commit(e528h_uart_stream_ring_t *ring, uint32_t slot_idx, uint32_t epoch, bool active);
uint32_t e528h_uart_stream_ring_consume(e528h_uart_stream_ring_t *ring, uint32_t count, bool *wake_waiter_out);
void e528h_uart_stream_ring_reset(e528h_uart_stream_ring_t *ring);

bool e528h_uart_enter_try_schedule(bool bin_active, volatile uint32_t *pending_baud, uint32_t baudrate);

#endif
