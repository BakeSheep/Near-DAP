/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include "board/resources.h"
#include "transport/uart0_state.h"
#include "test_assert.h"

static void test_fast_r4_uart_isolation(void)
{
    e528h_uart_tx_ring_t tx = { .head = 1U };
    e528h_uart_stream_ring_t stream = { 0 };
    TEST_CHECK(!e528h_uart_tx_drained(&tx, &stream, false, false));
    tx.tail = tx.head;
    TEST_CHECK(!e528h_uart_tx_drained(&tx, &stream, true, false));
    TEST_CHECK(!e528h_uart_tx_drained(&tx, &stream, false, true));
    stream.writing = true;
    TEST_CHECK(!e528h_uart_tx_drained(&tx, &stream, false, false));
    stream.writing = false;
    TEST_CHECK(e528h_uart_tx_drained(&tx, &stream, false, false));
    TEST_CHECK(E528H_BOARD_SLE_RX_DMA == 1U);
    TEST_CHECK(e528h_uart_sle_rx_dma_allowed(2000000U, true, false, true, false));
    TEST_CHECK(!e528h_uart_sle_rx_dma_allowed(2000000U, false, false, true, false));
    TEST_CHECK(!e528h_uart_sle_rx_dma_allowed(2000000U, true, true, true, false));
    TEST_CHECK(!e528h_uart_sle_rx_dma_allowed(2000000U, true, false, false, false));
    TEST_CHECK(!e528h_uart_sle_rx_dma_allowed(2000000U, true, false, true, true));
    TEST_CHECK(!e528h_uart_sle_rx_dma_allowed(921600U, true, false, true, false));
    TEST_CHECK(!e528h_uart_tx_dma_allowed(true, false));
    TEST_CHECK(!e528h_uart_tx_dma_allowed(false, true));
    TEST_CHECK(!e528h_uart_tx_dma_allowed(true, true));
    TEST_CHECK(e528h_uart_tx_dma_allowed(false, false));
}

static void test_fw_h7_irq_tx_cookies_and_deadline(void)
{
    e528h_uart_tx_int_t tx;
    e528h_uart_tx_int_init(&tx);

    uint32_t c1 = e528h_uart_tx_int_alloc_cookie(&tx);
    uint32_t c2 = e528h_uart_tx_int_alloc_cookie(&tx);
    TEST_CHECK(c1 == 1U && c2 == 2U);

    /* Waiting on c2: stale completion for c1 advances completed but does NOT wake c2. */
    e528h_uart_tx_int_arm_wait(&tx, c2);
    TEST_CHECK(!e528h_uart_tx_int_complete(&tx, c1));
    TEST_CHECK(!e528h_uart_tx_int_is_reached(&tx, c2));
    TEST_CHECK(e528h_uart_tx_int_is_reached(&tx, c1));

    /* Completion for c2 wakes waiter. */
    TEST_CHECK(e528h_uart_tx_int_complete(&tx, c2));
    TEST_CHECK(e528h_uart_tx_int_is_reached(&tx, c2));

    /* Cookie wraparound skips 0. */
    tx.cookie_seq = UINT32_MAX;
    uint32_t wrapped = e528h_uart_tx_int_alloc_cookie(&tx);
    TEST_CHECK(wrapped == 1U);

    /* Deadline bounds wait even if hardware continuously reports pending (FW-H7). */
    uint8_t timeouts = 0U;
    uint64_t deadline = 1000000ULL;
    for (uint8_t i = 0U; i < 6U; i++) {
        bool expired = e528h_uart_tx_int_timed_out(500000ULL, deadline, true, &timeouts, 4U);
        TEST_CHECK(!expired);
    }
    TEST_CHECK(e528h_uart_tx_int_timed_out(1000000ULL, deadline, true, &timeouts, 4U));

    /* When hardware is NOT pending, max_timeouts triggers early exit before absolute deadline. */
    timeouts = 0U;
    TEST_CHECK(!e528h_uart_tx_int_timed_out(100000ULL, deadline, false, &timeouts, 2U));
    TEST_CHECK(e528h_uart_tx_int_timed_out(200000ULL, deadline, false, &timeouts, 2U));
}

static void test_fw_m9_tx_ring_atomic_waiter(void)
{
    e528h_uart_tx_ring_t ring;
    e528h_uart_tx_ring_init(&ring, 4U);

    /* Non-full ring does not arm space_waiter (prevents missed wakeup if slot freed concurrently). */
    ring.head = 3U;
    ring.tail = 0U;
    TEST_CHECK(!e528h_uart_tx_ring_try_wait(&ring));
    TEST_CHECK(!ring.space_waiter);

    /* Full ring arms space_waiter; consuming one slot wakes waiter exactly once. */
    ring.head = 4U;
    TEST_CHECK(e528h_uart_tx_ring_try_wait(&ring));
    TEST_CHECK(ring.space_waiter);

    bool wake = false;
    TEST_CHECK(e528h_uart_tx_ring_consume_one(&ring, &wake));
    TEST_CHECK(wake);
    TEST_CHECK(!ring.space_waiter);
    TEST_CHECK(ring.tail == 1U);

    /* Second consume does not double-wake. */
    TEST_CHECK(e528h_uart_tx_ring_consume_one(&ring, &wake));
    TEST_CHECK(!wake);

    /* Reset wakes any waiting producer and empties ring. */
    ring.head = ring.tail + 4U;
    TEST_CHECK(e528h_uart_tx_ring_try_wait(&ring));
    e528h_uart_tx_ring_reset(&ring, &wake);
    TEST_CHECK(wake);
    TEST_CHECK(ring.head == 0U && ring.tail == 0U && !ring.space_waiter);
}

static void test_fw_m8_stream_ring_two_phase_copy(void)
{
    e528h_uart_stream_ring_t ring;
    e528h_uart_stream_ring_init(&ring, 2U);

    uint32_t slot0 = 0U;
    uint32_t ep0 = 0U;
    TEST_CHECK(e528h_uart_stream_ring_reserve(&ring, &slot0, &ep0));
    TEST_CHECK(slot0 == 0U);
    TEST_CHECK(ring.writing);

    /* Concurrent reserve rejected while slot0 is being copied outside irq_lock. */
    uint32_t dummy_slot = 0U;
    uint32_t dummy_ep = 0U;
    TEST_CHECK(!e528h_uart_stream_ring_reserve(&ring, &dummy_slot, &dummy_ep));

    /* Normal commit publishes slot0 and clears writing flag. */
    TEST_CHECK(e528h_uart_stream_ring_commit(&ring, slot0, ep0, true));
    TEST_CHECK(!ring.writing);
    TEST_CHECK(ring.head == 1U);

    /* Reset during an in-flight copy invalidates stale epoch and protects a newer writer. */
    uint32_t stale_slot = 0U;
    uint32_t stale_ep = 0U;
    TEST_CHECK(e528h_uart_stream_ring_reserve(&ring, &stale_slot, &stale_ep));
    e528h_uart_stream_ring_reset(&ring);

    uint32_t fresh_slot = 0U;
    uint32_t fresh_ep = 0U;
    TEST_CHECK(e528h_uart_stream_ring_reserve(&ring, &fresh_slot, &fresh_ep));
    TEST_CHECK(fresh_ep != stale_ep);

    /* Stale commit must fail AND must NOT clear fresh writer's writing flag. */
    TEST_CHECK(!e528h_uart_stream_ring_commit(&ring, stale_slot, stale_ep, true));
    TEST_CHECK(ring.writing);
    TEST_CHECK(ring.head == 0U);

    /* Fresh commit succeeds. */
    TEST_CHECK(e528h_uart_stream_ring_commit(&ring, fresh_slot, fresh_ep, true));
    TEST_CHECK(!ring.writing);
    TEST_CHECK(ring.head == 1U);

    /* Paused ring rejects commit and consume wakes space_waiter. */
    uint32_t slot1 = 0U;
    uint32_t ep1 = 0U;
    TEST_CHECK(e528h_uart_stream_ring_reserve(&ring, &slot1, &ep1));
    ring.paused = true;
    TEST_CHECK(!e528h_uart_stream_ring_commit(&ring, slot1, ep1, true));
    TEST_CHECK(!ring.writing);
    TEST_CHECK(ring.head == 1U);

    ring.space_waiter = true;
    bool wake = false;
    TEST_CHECK(e528h_uart_stream_ring_consume(&ring, 1U, &wake) == 1U);
    TEST_CHECK(wake);
    TEST_CHECK(ring.tail == 1U);
}

static void test_fw_m3_enter_reentry_guard(void)
{
    volatile uint32_t pending_baud = 0U;

    /* Reject when already active or baudrate is 0. */
    TEST_CHECK(!e528h_uart_enter_try_schedule(true, &pending_baud, 2000000U));
    TEST_CHECK(!e528h_uart_enter_try_schedule(false, &pending_baud, 0U));

    /* First request succeeds and holds pending_baud non-zero across AT switch delay. */
    TEST_CHECK(e528h_uart_enter_try_schedule(false, &pending_baud, 2000000U));
    TEST_CHECK(pending_baud == 2000000U);

    /* Concurrent second AT+E5BIN during the 25 ms delay is rejected. */
    TEST_CHECK(!e528h_uart_enter_try_schedule(false, &pending_baud, 921600U));
    TEST_CHECK(pending_baud == 2000000U);
}

static void test_host_only_sample_evidence(void)
{
    e528h_uart_stream_evidence_t st = { 0 };
    uint8_t frame[28] = { [0] = 1U, [4] = 0xffU, [5] = 0xffU, [8] = 8U, [20] = 1U, [22] = 4U };
    e528h_uart_stream_observe(&st, 65535U, frame, sizeof(frame));
    frame[4] = 0U;
    frame[5] = 0U;
    frame[6] = 1U;
    frame[8] = 9U;
    e528h_uart_stream_observe(&st, 0U, frame, sizeof(frame));
    TEST_CHECK(st.first_frame == 65535U && st.last_frame == 65536U && st.discontinuities == 0U);
    TEST_CHECK(st.first_sample == 8U && st.end_sample == 10U && st.samples == 2U);
    e528h_uart_stream_observe(&st, 0U, frame, sizeof(frame));
    e528h_uart_stream_observe(&st, 1U, frame, 4U);
    frame[4] = 1U;
    frame[8] = 11U;
    e528h_uart_stream_observe(&st, 1U, frame, sizeof(frame));
    TEST_CHECK(st.discontinuities == 3U);
}

int main(void)
{
    test_host_only_sample_evidence();
    test_fast_r4_uart_isolation();
    test_fw_h7_irq_tx_cookies_and_deadline();
    test_fw_m9_tx_ring_atomic_waiter();
    test_fw_m8_stream_ring_two_phase_copy();
    test_fw_m3_enter_reentry_guard();
    (void)printf("test_uart_tx: PASS\n");
    return 0;
}
