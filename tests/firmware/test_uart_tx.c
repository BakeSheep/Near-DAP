/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdint.h>
#include "test_assert.h"
#include "transport/uart0_state.h"

static void test_tx_dma_abort_and_late_cb(void)
{
    e528h_uart_tx_tracker_t tracker;
    e528h_uart_tx_tracker_init(&tracker);
    TEST_CHECK(e528h_uart_tx_tracker_buffer_reusable(&tracker));

    uint32_t c1 = e528h_uart_tx_tracker_begin(&tracker, 2U);
    TEST_CHECK(c1 != 0U);
    TEST_CHECK(!e528h_uart_tx_tracker_buffer_reusable(&tracker));

    uint8_t abort_ch = 0xFFU;
    TEST_CHECK(e528h_uart_tx_tracker_abort(&tracker, c1, &abort_ch));
    TEST_CHECK(abort_ch == 2U);
    /* Buffer remains non-reusable until DMA hardware transfer is explicitly ended (FW-H6). */
    TEST_CHECK(!e528h_uart_tx_tracker_buffer_reusable(&tracker));

    /* Late callback from aborted transfer must be ignored. */
    TEST_CHECK(!e528h_uart_tx_tracker_complete(&tracker, c1, true));
    e528h_uart_tx_tracker_mark_hw_stopped(&tracker);
    TEST_CHECK(e528h_uart_tx_tracker_buffer_reusable(&tracker));

    uint32_t c2 = e528h_uart_tx_tracker_begin(&tracker, 3U);
    TEST_CHECK(c2 != c1);
    TEST_CHECK(e528h_uart_tx_tracker_complete(&tracker, c2, true));
    bool ok = false;
    TEST_CHECK(e528h_uart_tx_tracker_is_done(&tracker, c2, &ok));
    TEST_CHECK(ok);
    TEST_CHECK(e528h_uart_tx_tracker_buffer_reusable(&tracker));
}

static void test_tx_irq_cookie_and_deadline(void)
{
    e528h_uart_tx_int_t tx;
    e528h_uart_tx_int_init(&tx);

    uint32_t c1 = e528h_uart_tx_int_alloc_cookie(&tx);
    uint32_t c2 = e528h_uart_tx_int_alloc_cookie(&tx);
    TEST_CHECK(c1 == 1U && c2 == 2U);

    e528h_uart_tx_int_arm_wait(&tx, c2);
    /* Stale completion for c1 does not wake waiter for c2. */
    TEST_CHECK(!e528h_uart_tx_int_complete(&tx, c1));
    TEST_CHECK(!e528h_uart_tx_int_is_reached(&tx, c2));

    /* Reaching c2 wakes waiter. */
    TEST_CHECK(e528h_uart_tx_int_complete(&tx, c2));
    TEST_CHECK(e528h_uart_tx_int_is_reached(&tx, c2));

    /* Deadline bounds waiting even when hardware keeps reporting pending transmissions (FW-H7). */
    uint8_t timeouts = 0U;
    uint64_t deadline = 1000000ULL;
    TEST_CHECK(!e528h_uart_tx_int_timed_out(250000ULL, deadline, true, &timeouts, 4U));
    TEST_CHECK(!e528h_uart_tx_int_timed_out(500000ULL, deadline, true, &timeouts, 4U));
    TEST_CHECK(!e528h_uart_tx_int_timed_out(750000ULL, deadline, true, &timeouts, 4U));
    TEST_CHECK(!e528h_uart_tx_int_timed_out(999999ULL, deadline, true, &timeouts, 4U));
    TEST_CHECK(e528h_uart_tx_int_timed_out(1000000ULL, deadline, true, &timeouts, 4U));

    /* When hardware is no longer pending, reaching max_timeouts breaks early. */
    timeouts = 0U;
    for (uint8_t i = 0U; i < 3U; i++) {
        TEST_CHECK(!e528h_uart_tx_int_timed_out(100000ULL, deadline, false, &timeouts, 4U));
    }
    TEST_CHECK(e528h_uart_tx_int_timed_out(100000ULL, deadline, false, &timeouts, 4U));
}

static void test_stream_ring_two_phase_and_epoch(void)
{
    e528h_uart_stream_ring_t ring;
    e528h_uart_stream_ring_init(&ring, 2U);

    uint32_t slot0 = 0U;
    uint32_t ep0 = 0U;
    TEST_CHECK(e528h_uart_stream_ring_reserve(&ring, &slot0, &ep0));
    TEST_CHECK(slot0 == 0U && ring.writing);
    /* Concurrent reserve rejected while payload copy is in progress outside irq_lock (FW-M8). */
    TEST_CHECK(!e528h_uart_stream_ring_reserve(&ring, NULL, NULL));
    TEST_CHECK(e528h_uart_stream_ring_commit(&ring, slot0, ep0, true));
    TEST_CHECK(!ring.writing && ring.head == 1U);

    /* Reset mid-copy bumps epoch so stale commit is rejected cleanly. */
    uint32_t slot1 = 0U;
    uint32_t ep1 = 0U;
    TEST_CHECK(e528h_uart_stream_ring_reserve(&ring, &slot1, &ep1));
    e528h_uart_stream_ring_reset(&ring);
    TEST_CHECK(!e528h_uart_stream_ring_commit(&ring, slot1, ep1, true));
    TEST_CHECK(ring.head == 0U && ring.tail == 0U);

    /* Space waiter wakes on consume. */
    ring.space_waiter = true;
    TEST_CHECK(e528h_uart_stream_ring_reserve(&ring, &slot0, &ep0));
    TEST_CHECK(e528h_uart_stream_ring_commit(&ring, slot0, ep0, true));
    bool wake = false;
    TEST_CHECK(e528h_uart_stream_ring_consume(&ring, 1U, &wake) == 1U);
    TEST_CHECK(wake && !ring.space_waiter);
}

static void test_tx_ring_space_waiter_atomicity(void)
{
    e528h_uart_tx_ring_t ring;
    e528h_uart_tx_ring_init(&ring, 2U);

    /* Non-full ring does not arm space_waiter (FW-M9). */
    ring.head = 1U;
    TEST_CHECK(!e528h_uart_tx_ring_try_wait(&ring));
    TEST_CHECK(!ring.space_waiter);

    /* Full ring arms space_waiter; consumer consumes one and requests wake. */
    ring.head = 2U;
    TEST_CHECK(e528h_uart_tx_ring_try_wait(&ring));
    TEST_CHECK(ring.space_waiter);

    bool wake = false;
    TEST_CHECK(e528h_uart_tx_ring_consume_one(&ring, &wake));
    TEST_CHECK(wake && !ring.space_waiter && ring.tail == 1U);

    /* Reset while waiter is armed also wakes waiter. */
    ring.head = 3U;
    TEST_CHECK(e528h_uart_tx_ring_try_wait(&ring));
    wake = false;
    e528h_uart_tx_ring_reset(&ring, &wake);
    TEST_CHECK(wake && !ring.space_waiter && ring.head == 0U && ring.tail == 0U);
}

int main(void)
{
    test_tx_dma_abort_and_late_cb();
    test_tx_irq_cookie_and_deadline();
    test_stream_ring_two_phase_and_epoch();
    test_tx_ring_space_waiter_atomicity();
    return 0;
}
