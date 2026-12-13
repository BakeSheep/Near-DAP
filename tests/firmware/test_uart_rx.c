/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "protocol/bin_frame.h"
#include "transport/uart0_state.h"
#include "test_assert.h"

static void test_rx_irq_ring_wrap_and_overflow(void)
{
    uint8_t ring[16];
    (void)memset(ring, 0xCC, sizeof(ring));

    /* Basic push into empty 16-byte ring (max usable capacity = 15 bytes). */
    const uint8_t msg1[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
    uint32_t head = 0U;
    uint32_t tail = 0U;
    uint32_t copied = e528h_uart_rx_irq_push(ring, sizeof(ring), head, tail, msg1, sizeof(msg1), &head);
    TEST_CHECK(copied == 10U);
    TEST_CHECK(head == 10U);
    TEST_CHECK(memcmp(ring, msg1, 10U) == 0);

    /* Consume 6 bytes -> tail = 6, free = (6 - 10 - 1) & 15 = 11 bytes. */
    tail = 6U;
    const uint8_t msg2[12] = { 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22 };
    copied = e528h_uart_rx_irq_push(ring, sizeof(ring), head, tail, msg2, sizeof(msg2), &head);
    TEST_CHECK(copied == 11U);
    TEST_CHECK(head == 5U); /* (10 + 11) & 15 = 5, preserving 1-byte sentinel before tail=6. */

    /* Verify wraparound bytes at ring[10..15] and ring[0..4]. */
    TEST_CHECK(memcmp(ring + 10U, msg2, 6U) == 0);
    TEST_CHECK(memcmp(ring, msg2 + 6U, 5U) == 0);

    /* Full ring drops additional data without moving head. */
    const uint8_t extra[4] = { 99, 98, 97, 96 };
    copied = e528h_uart_rx_irq_push(ring, sizeof(ring), head, tail, extra, sizeof(extra), &head);
    TEST_CHECK(copied == 0U);
    TEST_CHECK(head == 5U);

    /* Non-power-of-two ring rejected safely. */
    uint32_t bad_head = 3U;
    TEST_CHECK(e528h_uart_rx_irq_push(ring, 12U, 3U, 0U, extra, 2U, &bad_head) == 0U);
    TEST_CHECK(bad_head == 3U);
}

static void test_rx_dma_wrap_and_readonly(void)
{
    const uint32_t base = 0x20020000U;
    const uint32_t size = 8192U;

    TEST_CHECK(e528h_uart_rx_dma_calc_head(base + 0U, base, size, 100U) == 0U);
    TEST_CHECK(e528h_uart_rx_dma_calc_head(base + 8191U, base, size, 0U) == 8191U);
    TEST_CHECK(e528h_uart_rx_dma_calc_head(base + 8192U, base, size, 8191U) == 0U);
    TEST_CHECK(e528h_uart_rx_dma_calc_head(base + 8193U, base, size, 55U) == 55U);

    uint32_t rx_head = 4096U;
    TEST_CHECK(e528h_uart_rx_has_pending_readonly(true, true, base + 4097U, base, size, rx_head, 4096U, 0U, 0U));
    TEST_CHECK(rx_head == 4096U);
    TEST_CHECK(!e528h_uart_rx_has_pending_readonly(true, true, base + 4096U, base, size, rx_head, 4096U, 2U, 2U));
}

static void test_fw_m4_quiet_error_fallback(void)
{
    const uint64_t quiet_us = 250000ULL;
    const uint32_t threshold = 4U;
    e528h_bin_rx_err_tracker_t err;

    e528h_bin_rx_err_reset(&err, 1000000ULL);
    TEST_CHECK(err.last_valid_rx_us == 1000000ULL);
    TEST_CHECK(err.quiet_error_streak == 0U);

    /* Burst of 10 framing errors BEFORE quiet window expires must NOT trigger fallback later. */
    for (uint32_t i = 0U; i < 10U; i++) {
        e528h_bin_rx_err_note_error(&err, 1000000ULL + i * 20000ULL, quiet_us);
    }
    TEST_CHECK(err.quiet_error_streak == 0U);
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, true, 2000000U, 1500000ULL, quiet_us, threshold));

    /* Post-quiet errors count toward threshold. */
    e528h_bin_rx_err_note_error(&err, 1250000ULL, quiet_us);
    e528h_bin_rx_err_note_error(&err, 1260000ULL, quiet_us);
    e528h_bin_rx_err_note_error(&err, 1270000ULL, quiet_us);
    TEST_CHECK(err.quiet_error_streak == 3U);
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, true, 2000000U, 1270000ULL, quiet_us, threshold));

    /* 4th post-quiet error triggers fallback at high baud, but NOT at 115200 or inactive bin mode. */
    e528h_bin_rx_err_note_error(&err, 1280000ULL, quiet_us);
    TEST_CHECK(err.quiet_error_streak == 4U);
    TEST_CHECK(e528h_bin_rx_err_should_fallback(&err, true, 2000000U, 1280000ULL, quiet_us, threshold));
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, true, 115200U, 1280000ULL, quiet_us, threshold));
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, false, 2000000U, 1280000ULL, quiet_us, threshold));

    /* A valid frame resets both streak and quiet timer. */
    e528h_bin_rx_err_note_valid(&err, 1290000ULL);
    TEST_CHECK(err.quiet_error_streak == 0U);
    TEST_CHECK(err.last_valid_rx_us == 1290000ULL);
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, true, 2000000U, 1300000ULL, quiet_us, threshold));
}

int main(void)
{
    test_rx_irq_ring_wrap_and_overflow();
    test_rx_dma_wrap_and_readonly();
    test_fw_m4_quiet_error_fallback();
    (void)printf("test_uart_rx: PASS\n");
    return 0;
}
