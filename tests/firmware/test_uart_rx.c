/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdint.h>
#include <string.h>
#include "protocol/bin_frame.h"
#include "test_assert.h"
#include "transport/uart0_state.h"

static void test_rx_irq_ring_wraparound_and_full_drop(void)
{
    uint8_t ring[16];
    (void)memset(ring, 0, sizeof(ring));
    uint32_t head = 12U;
    uint32_t tail = 12U;
    uint32_t new_head = 0U;

    const uint8_t part1[6] = { 0x10U, 0x11U, 0x12U, 0x13U, 0x14U, 0x15U };
    uint32_t copied = e528h_uart_rx_irq_push(ring, sizeof(ring), head, tail, part1, sizeof(part1), &new_head);
    TEST_CHECK(copied == 6U);
    TEST_CHECK(new_head == 2U);
    TEST_CHECK(ring[12] == 0x10U && ring[15] == 0x13U && ring[0] == 0x14U && ring[1] == 0x15U);

    head = new_head;
    const uint8_t part2[12] = { 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U, 10U, 11U, 12U };
    /* Only 16 - 1 - 6 = 9 bytes free; remaining 3 bytes must be dropped cleanly. */
    copied = e528h_uart_rx_irq_push(ring, sizeof(ring), head, tail, part2, sizeof(part2), &new_head);
    TEST_CHECK(copied == 9U);
    TEST_CHECK(new_head == 11U);
    TEST_CHECK(ring[2] == 1U && ring[10] == 9U);

    /* Full ring accepts zero bytes without corrupting tail. */
    head = new_head;
    copied = e528h_uart_rx_irq_push(ring, sizeof(ring), head, tail, part1, 1U, &new_head);
    TEST_CHECK(copied == 0U);
    TEST_CHECK(new_head == head);
}

static void test_rx_dma_head_and_readonly_pending(void)
{
    const uint32_t base = 0x20001000U;
    const uint32_t size = 8192U;

    TEST_CHECK(e528h_uart_rx_dma_calc_head(base + 123U, base, size, 0U) == 123U);
    TEST_CHECK(e528h_uart_rx_dma_calc_head(base + size, base, size, 55U) == 0U);
    TEST_CHECK(e528h_uart_rx_dma_calc_head(base - 4U, base, size, 55U) == 55U);
    TEST_CHECK(e528h_uart_rx_dma_calc_head(base + size + 1U, base, size, 55U) == 55U);

    /* Read-only pending check inspects resync_buf, head/tail, and DMA dest without mutating state. */
    TEST_CHECK(!e528h_uart_rx_has_pending_readonly(false, true, base + 10U, base, size, 0U, 0U, 0U, 5U));
    TEST_CHECK(e528h_uart_rx_has_pending_readonly(true, false, 0U, base, size, 0U, 0U, 0U, 4U));
    TEST_CHECK(e528h_uart_rx_has_pending_readonly(true, false, 0U, base, size, 8U, 4U, 0U, 0U));
    TEST_CHECK(!e528h_uart_rx_has_pending_readonly(true, true, base + 4U, base, size, 4U, 4U, 2U, 2U));
    TEST_CHECK(e528h_uart_rx_has_pending_readonly(true, true, base + 12U, base, size, 4U, 4U, 2U, 2U));
}

static void test_rx_quiet_period_error_fallback(void)
{
    const uint64_t quiet_us = 250000ULL;
    const uint32_t threshold = 4U;
    e528h_bin_rx_err_tracker_t err;
    e528h_bin_rx_err_reset(&err, 1000000ULL);

    /* Framing errors within the 250 ms active window after a valid frame must not accumulate (FW-M4). */
    for (uint32_t i = 0U; i < 10U; i++) {
        e528h_bin_rx_err_note_error(&err, 1000000ULL + (uint64_t)i * 20000ULL, quiet_us);
    }
    TEST_CHECK(err.quiet_error_streak == 0U);
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, true, 921600U, 1249999ULL, quiet_us, threshold));

    /* After 250 ms of quiet, 3 errors are below threshold and 4th triggers fallback at high baud. */
    e528h_bin_rx_err_note_error(&err, 1250000ULL, quiet_us);
    e528h_bin_rx_err_note_error(&err, 1260000ULL, quiet_us);
    e528h_bin_rx_err_note_error(&err, 1270000ULL, quiet_us);
    TEST_CHECK(err.quiet_error_streak == 3U);
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, true, 921600U, 1270000ULL, quiet_us, threshold));

    e528h_bin_rx_err_note_error(&err, 1280000ULL, quiet_us);
    TEST_CHECK(err.quiet_error_streak == 4U);
    TEST_CHECK(e528h_bin_rx_err_should_fallback(&err, true, 921600U, 1280000ULL, quiet_us, threshold));
    /* Never fallback at 115200 baud or when binary mode is inactive. */
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, true, 115200U, 1280000ULL, quiet_us, threshold));
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, false, 921600U, 1280000ULL, quiet_us, threshold));

    /* Any valid frame resets the quiet streak immediately. */
    e528h_bin_rx_err_note_valid(&err, 1290000ULL);
    TEST_CHECK(err.quiet_error_streak == 0U);
    TEST_CHECK(!e528h_bin_rx_err_should_fallback(&err, true, 921600U, 1600000ULL, quiet_us, threshold));
}

int main(void)
{
    test_rx_irq_ring_wraparound_and_full_drop();
    test_rx_dma_head_and_readonly_pending();
    test_rx_quiet_period_error_fallback();
    return 0;
}
