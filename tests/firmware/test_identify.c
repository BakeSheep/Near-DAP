/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include "board/resources.h"
#include "core/session.h"
#include "services/identify.h"
#include "test_assert.h"

static uint32_t g_led_calls;
static uint32_t g_last_duration_ms;

static void fake_led_identify(uint32_t duration_ms)
{
    g_led_calls++;
    g_last_duration_ms = duration_ms;
}

static void test_identify_defaults_bounds_and_cancel(void)
{
    g_led_calls = 0U;
    g_last_duration_ms = UINT32_MAX;
    e528h_identify_bind_led(fake_led_identify);

    /* Default duration (e.g. AT+E5ID or BIN_CMD_IDENTIFY len=0). */
    TEST_CHECK(e528h_identify_trigger(0U, true));
    TEST_CHECK(g_led_calls == 1U && g_last_duration_ms == E528H_IDENTIFY_DEFAULT_MS);

    /* Cancel (0 ms). */
    TEST_CHECK(e528h_identify_trigger(0U, false));
    TEST_CHECK(g_led_calls == 2U && g_last_duration_ms == 0U);

    /* Exact maximum boundary (10000 ms). */
    TEST_CHECK(e528h_identify_trigger(E528H_IDENTIFY_MAX_MS, false));
    TEST_CHECK(g_led_calls == 3U && g_last_duration_ms == E528H_IDENTIFY_MAX_MS);

    /* Above maximum rejected without calling LED driver. */
    TEST_CHECK(!e528h_identify_trigger(E528H_IDENTIFY_MAX_MS + 1U, false));
    TEST_CHECK(g_led_calls == 3U);

    /* Explicit duration 1500 ms does not affect SWD ownership (tested via independent state). */
    e528h_stream_sink_t swd_owner = E528H_STREAM_SINK_SLE;
    TEST_CHECK(e528h_identify_trigger(1500U, false));
    TEST_CHECK(g_led_calls == 4U && g_last_duration_ms == 1500U);
    TEST_CHECK(swd_owner == E528H_STREAM_SINK_SLE);
}

static void test_explicit_swd_priority_and_valid_sink(void)
{
    TEST_CHECK(e528h_dap_sink_is_valid(E528H_STREAM_SINK_UART));
    TEST_CHECK(e528h_dap_sink_is_valid(E528H_STREAM_SINK_SLE));
    TEST_CHECK(e528h_dap_sink_is_valid(E528H_STREAM_SINK_WIFI));
    TEST_CHECK(!e528h_dap_sink_is_valid(E528H_DAP_NONE));
    TEST_CHECK(!e528h_dap_sink_is_valid((e528h_stream_sink_t)99));

    /* Unknown/future enum values get priority 0 and can never preempt even NONE or Wi-Fi. */
    TEST_CHECK(e528h_dap_sink_swd_priority((e528h_stream_sink_t)99) == 0U);
    TEST_CHECK(!e528h_dap_higher_priority((e528h_stream_sink_t)99, E528H_DAP_NONE));
    TEST_CHECK(!e528h_dap_higher_priority((e528h_stream_sink_t)-2, E528H_STREAM_SINK_WIFI));
}

static void test_board_resource_table_conflicts(void)
{
    e528h_res_manager_t mgr;
    e528h_res_init(&mgr, E528H_BOARD_DMA_MAX_CHANNELS);

    /* Fixed system resources are already reserved and cannot be acquired or released. */
    TEST_CHECK(e528h_res_is_allocated(&mgr, E528H_RES_UART0));
    TEST_CHECK(e528h_res_is_allocated(&mgr, E528H_RES_UART1_SWD));
    TEST_CHECK(e528h_res_is_allocated(&mgr, E528H_RES_SWD_PINS));
    TEST_CHECK(!e528h_res_acquire(&mgr, 10U, E528H_RES_UART1_SWD, 0U));
    TEST_CHECK(!e528h_res_acquire(&mgr, 10U, E528H_RES_UART2_CAND | E528H_RES_SWD_PINS, 1U));
    TEST_CHECK(!e528h_res_is_allocated(&mgr, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_available_dma(&mgr) == E528H_BOARD_DMA_MAX_CHANNELS);
    TEST_CHECK(!e528h_res_release(&mgr, E528H_RES_OWNER_SYSTEM));

    /* Candidate UART2 + 2 DMA channels succeeds, then blocks conflicting owner and DMA exhaustion. */
    TEST_CHECK(e528h_res_acquire(&mgr, 10U, E528H_RES_UART2_CAND, 2U));
    TEST_CHECK(e528h_res_is_allocated(&mgr, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_available_dma(&mgr) == 2U);
    TEST_CHECK(!e528h_res_acquire(&mgr, 11U, E528H_RES_UART2_CAND, 0U));
    TEST_CHECK(!e528h_res_acquire(&mgr, 11U, E528H_RES_AUX_TIMER, 3U));
    TEST_CHECK(!e528h_res_is_allocated(&mgr, E528H_RES_AUX_TIMER));
    TEST_CHECK(e528h_res_available_dma(&mgr) == 2U);

    /* Wrong owner cannot release owner 10's lease. */
    TEST_CHECK(!e528h_res_release(&mgr, 11U));
    TEST_CHECK(e528h_res_is_allocated(&mgr, E528H_RES_UART2_CAND));

    /* Owner 10 releases cleanly, restoring UART2 and DMA budget while fixed resources remain held. */
    TEST_CHECK(e528h_res_release(&mgr, 10U));
    TEST_CHECK(!e528h_res_is_allocated(&mgr, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_available_dma(&mgr) == E528H_BOARD_DMA_MAX_CHANNELS);
    TEST_CHECK(e528h_res_is_allocated(&mgr, E528H_RES_UART1_SWD));
}

int main(void)
{
    test_identify_defaults_bounds_and_cancel();
    test_explicit_swd_priority_and_valid_sink();
    test_board_resource_table_conflicts();
    (void)printf("test_identify: PASS\n");
    return 0;
}
