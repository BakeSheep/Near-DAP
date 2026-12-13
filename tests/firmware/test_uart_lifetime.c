/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include "transport/uart0_state.h"
#include "test_assert.h"

static void test_fw_h2_rx_readonly_pending_never_mutates_head(void)
{
    const uint32_t base = 0x20010000U;
    const uint32_t size = 8192U;
    uint32_t rx_head = 128U;
    uint32_t rx_tail = 128U;

    /* Idle when DMA dest matches tail and resync buffer is empty. */
    TEST_CHECK(!e528h_uart_rx_has_pending_readonly(true, true, base + 128U, base, size, rx_head, rx_tail, 0U, 0U));
    TEST_CHECK(rx_head == 128U);

    /* DMA advances ahead of rx_head: sampler detects pending data without modifying rx_head. */
    TEST_CHECK(e528h_uart_rx_has_pending_readonly(true, true, base + 200U, base, size, rx_head, rx_tail, 0U, 0U));
    TEST_CHECK(rx_head == 128U);

    /* Wrap-around right to base + size maps to offset 0. */
    TEST_CHECK(e528h_uart_rx_dma_calc_head(base + size, base, size, rx_head) == 0U);
    TEST_CHECK(e528h_uart_rx_has_pending_readonly(true, true, base + size, base, size, 128U, 128U, 0U, 0U));

    /* Out-of-bounds DMA register does not corrupt current head or report false pending. */
    TEST_CHECK(e528h_uart_rx_dma_calc_head(base - 4U, base, size, rx_head) == rx_head);
    TEST_CHECK(e528h_uart_rx_dma_calc_head(base + size + 1U, base, size, rx_head) == rx_head);
    TEST_CHECK(!e528h_uart_rx_has_pending_readonly(true, true, base - 4U, base, size, 128U, 128U, 0U, 0U));

    /* Inactive binary mode always returns false. */
    TEST_CHECK(!e528h_uart_rx_has_pending_readonly(false, true, base + 200U, base, size, 0U, 100U, 0U, 10U));

    /* Buffered resync bytes report pending even if rx_head == rx_tail. */
    TEST_CHECK(e528h_uart_rx_has_pending_readonly(true, false, 0U, base, size, 0U, 0U, 0U, 4U));
}

static void test_fw_h6_tx_dma_timeout_and_late_callback_isolation(void)
{
    e528h_uart_tx_tracker_t tr;
    e528h_uart_tx_tracker_init(&tr);
    TEST_CHECK(e528h_uart_tx_tracker_buffer_reusable(&tr));

    /* Normal completion path. */
    uint32_t c1 = e528h_uart_tx_tracker_begin(&tr, 2U);
    TEST_CHECK(c1 == 1U);
    TEST_CHECK(!e528h_uart_tx_tracker_buffer_reusable(&tr));
    TEST_CHECK(e528h_uart_tx_tracker_complete(&tr, c1, true));
    bool ok = false;
    TEST_CHECK(e528h_uart_tx_tracker_is_done(&tr, c1, &ok) && ok);
    TEST_CHECK(e528h_uart_tx_tracker_buffer_reusable(&tr));

    /* Timeout path: buffer is NOT reusable until hardware stop is confirmed. */
    uint32_t c2 = e528h_uart_tx_tracker_begin(&tr, 3U);
    TEST_CHECK(c2 == 2U);
    TEST_CHECK(!e528h_uart_tx_tracker_is_done(&tr, c2, &ok));

    uint8_t ch = 0xFFU;
    TEST_CHECK(e528h_uart_tx_tracker_abort(&tr, c2, &ch));
    TEST_CHECK(ch == 3U);
    TEST_CHECK(!e528h_uart_tx_tracker_buffer_reusable(&tr));

    /* Late callback from c2 while hardware is being stopped must be ignored. */
    TEST_CHECK(!e528h_uart_tx_tracker_complete(&tr, c2, true));
    e528h_uart_tx_tracker_mark_hw_stopped(&tr);
    TEST_CHECK(e528h_uart_tx_tracker_buffer_reusable(&tr));

    /* Next transfer c3 starts cleanly; late c2 callback CANNOT complete c3! */
    uint32_t c3 = e528h_uart_tx_tracker_begin(&tr, 1U);
    TEST_CHECK(c3 == 3U);
    TEST_CHECK(!e528h_uart_tx_tracker_complete(&tr, c2, true));
    TEST_CHECK(!e528h_uart_tx_tracker_is_done(&tr, c3, &ok));
    TEST_CHECK(e528h_uart_tx_tracker_complete(&tr, c3, false));
    TEST_CHECK(e528h_uart_tx_tracker_is_done(&tr, c3, &ok) && !ok);
    TEST_CHECK(e528h_uart_tx_tracker_buffer_reusable(&tr));
}

int main(void)
{
    test_fw_h2_rx_readonly_pending_never_mutates_head();
    test_fw_h6_tx_dma_timeout_and_late_callback_isolation();
    (void)printf("test_uart_lifetime: PASS\n");
    return 0;
}
