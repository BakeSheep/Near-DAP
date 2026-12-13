/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "board/resources.h"
#include "core/arbiter.h"
#include "fakes/serial_service.h"
#include "fakes/test_assert.h"
#include "services/service.h"
#include "stream/tx.h"

/* Second test-only optional service reusing the identical e528h_service_ops_t
 * and board/resources.h lifecycle without touching any SWD or arbiter code. */
#define AUX_TIMER_RES_OWNER_ID 0x1081U

typedef struct {
    e528h_res_manager_t *res_mgr;
    bool open;
    e528h_dap_session_t owner;
    uint32_t submitted;
} aux_timer_ctx_t;

static aux_timer_ctx_t g_aux_timer;

static uint32_t aux_timer_caps(void)
{
    return E528H_SVC_CAP_NON_SWD | E528H_SVC_CAP_USES_DMA;
}

static int aux_timer_open(e528h_dap_session_t session, const void *cfg, size_t cfg_len)
{
    (void)cfg;
    (void)cfg_len;
    if (g_aux_timer.res_mgr == NULL || session.sink == E528H_DAP_NONE || session.generation == 0U) {
        return E528H_SVC_ERR_STALE_SESSION;
    }
    if (g_aux_timer.open) {
        return E528H_SVC_ERR_BUSY;
    }
    if (!e528h_res_acquire(g_aux_timer.res_mgr, AUX_TIMER_RES_OWNER_ID, E528H_RES_AUX_TIMER, 1U)) {
        return E528H_SVC_ERR_CONFLICT;
    }
    g_aux_timer.open = true;
    g_aux_timer.owner = session;
    g_aux_timer.submitted = 0U;
    return E528H_SVC_OK;
}

static int aux_timer_submit(e528h_dap_session_t session, const uint8_t *data, size_t len)
{
    if (!g_aux_timer.open) {
        return E528H_SVC_ERR_NOT_OPEN;
    }
    if (!e528h_dap_same_session(g_aux_timer.owner, session)) {
        return E528H_SVC_ERR_STALE_SESSION;
    }
    if (data == NULL || len == 0U) {
        return E528H_SVC_ERR_PARAM;
    }
    g_aux_timer.submitted++;
    return E528H_SVC_OK;
}

static void aux_timer_cancel(e528h_dap_session_t session)
{
    if (g_aux_timer.open && e528h_dap_same_session(g_aux_timer.owner, session)) {
        g_aux_timer.submitted = 0U;
    }
}

static void aux_timer_close_common(e528h_dap_session_t session)
{
    if (!g_aux_timer.open || !e528h_dap_same_session(g_aux_timer.owner, session)) {
        return;
    }
    (void)e528h_res_release(g_aux_timer.res_mgr, AUX_TIMER_RES_OWNER_ID);
    g_aux_timer.open = false;
    g_aux_timer.owner.sink = E528H_DAP_NONE;
    g_aux_timer.owner.generation = 0U;
    g_aux_timer.submitted = 0U;
}

static const e528h_service_ops_t g_aux_timer_ops = {
    .id = E528H_SERVICE_AUX_TIMER_MOCK,
    .capabilities = aux_timer_caps,
    .open = aux_timer_open,
    .submit = aux_timer_submit,
    .cancel = aux_timer_cancel,
    .close = aux_timer_close_common,
    .on_disconnect = aux_timer_close_common,
};

static bool always_current_session(e528h_dap_session_t session, void *ctx)
{
    (void)ctx;
    return session.sink != E528H_DAP_NONE && session.generation != 0U;
}

static void test_resource_conflicts_and_dma_rollback(void)
{
    e528h_res_manager_t res;
    e528h_res_init(&res, E528H_BOARD_DMA_MAX_CHANNELS);
    e528h_mock_serial_bind_resources(&res);
    e528h_mock_serial_reset();

    const e528h_service_ops_t *serial = e528h_mock_serial_service_ops();
    const e528h_dap_session_t s1 = { E528H_STREAM_SINK_UART, 1U };

    TEST_CHECK((serial->capabilities() & E528H_SVC_CAP_NON_SWD) != 0U);
    TEST_CHECK(!e528h_res_is_allocated(&res, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_available_dma(&res) == E528H_BOARD_DMA_MAX_CHANNELS);

    /* Reject attempts to claim fixed system SWD / UART1 / UART0 resources. */
    e528h_mock_serial_cfg_t bad_swd = {
        .res_mask = E528H_RES_UART1_SWD,
        .dma_channels = 1U,
        .initial_credits = 4U,
    };
    TEST_CHECK(serial->open(s1, &bad_swd, sizeof(bad_swd)) == E528H_SVC_ERR_CONFLICT);
    TEST_CHECK(e528h_res_available_dma(&res) == E528H_BOARD_DMA_MAX_CHANNELS);

    e528h_mock_serial_cfg_t bad_uart0 = {
        .res_mask = E528H_RES_UART0 | E528H_RES_UART2_CAND,
        .dma_channels = 1U,
        .initial_credits = 4U,
    };
    TEST_CHECK(serial->open(s1, &bad_uart0, sizeof(bad_uart0)) == E528H_SVC_ERR_CONFLICT);
    TEST_CHECK(!e528h_res_is_allocated(&res, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_available_dma(&res) == E528H_BOARD_DMA_MAX_CHANNELS);

    /* Exhaust 3 of 4 DMA channels with another owner; mock serial requesting UART2 + 2 DMA
     * must fail AND atomically roll back UART2 so zero resources leak. */
    TEST_CHECK(e528h_res_acquire(&res, 0x2001U, E528H_RES_NONE, 3U));
    TEST_CHECK(e528h_res_available_dma(&res) == 1U);

    e528h_mock_serial_cfg_t need_2dma = {
        .res_mask = E528H_RES_UART2_CAND,
        .dma_channels = 2U,
        .initial_credits = 4U,
    };
    TEST_CHECK(serial->open(s1, &need_2dma, sizeof(need_2dma)) == E528H_SVC_ERR_NO_DMA);
    TEST_CHECK(!e528h_res_is_allocated(&res, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_available_dma(&res) == 1U);

    /* Succeeds cleanly when requesting UART2 + 1 DMA (within remaining budget). */
    e528h_mock_serial_cfg_t need_1dma = {
        .res_mask = E528H_RES_UART2_CAND,
        .dma_channels = 1U,
        .initial_credits = 2U,
    };
    TEST_CHECK(serial->open(s1, &need_1dma, sizeof(need_1dma)) == E528H_SVC_OK);
    TEST_CHECK(e528h_res_is_allocated(&res, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_available_dma(&res) == 0U);

    serial->close(s1);
    TEST_CHECK(!e528h_res_is_allocated(&res, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_available_dma(&res) == 1U);
    TEST_CHECK(e528h_res_release(&res, 0x2001U));
    TEST_CHECK(e528h_res_available_dma(&res) == E528H_BOARD_DMA_MAX_CHANNELS);
}

static void test_backpressure_and_swd_stream_isolation(void)
{
    e528h_res_manager_t res;
    e528h_res_init(&res, E528H_BOARD_DMA_MAX_CHANNELS);
    e528h_mock_serial_bind_resources(&res);
    e528h_mock_serial_reset();

    e528h_arbiter_t arb;
    e528h_arbiter_init(&arb, always_current_session, NULL);

    static e528h_stream_tx_queue_t stream_tx;
    e528h_stream_tx_queue_reset(&stream_tx, 1U);
    e528h_stream_stats_t stream_stats;
    (void)memset(&stream_stats, 0, sizeof(stream_stats));

    const e528h_service_ops_t *serial = e528h_mock_serial_service_ops();
    const e528h_dap_session_t uart_sess = { E528H_STREAM_SINK_UART, 10U };
    const e528h_dap_session_t sle_sess = { E528H_STREAM_SINK_SLE, 20U };

    /* Opening mock serial NEVER acquires the SWD arbiter. */
    e528h_mock_serial_cfg_t cfg = {
        .res_mask = E528H_RES_UART2_CAND,
        .dma_channels = 1U,
        .initial_credits = 2U,
    };
    TEST_CHECK(serial->open(uart_sess, &cfg, sizeof(cfg)) == E528H_SVC_OK);
    e528h_arbiter_snapshot_t snap;
    e528h_arbiter_snapshot(&arb, &snap);
    TEST_CHECK(snap.owner.sink == E528H_DAP_NONE);

    /* Acquire SWD for SLE DAP + start transfer while mock serial is open on UART. */
    e528h_arb_decision_t dec;
    TEST_CHECK(e528h_arbiter_request(&arb, sle_sess, E528H_ARB_REQ_DAP, true, &dec) == E528H_ARB_GRANTED);
    e528h_arbiter_begin_transfer(&arb, sle_sess);

    /* Saturate mock serial TX credits and verify BUSY backpressure. */
    const uint8_t payload[8] = { 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U };
    TEST_CHECK(serial->submit(uart_sess, payload, sizeof(payload)) == E528H_SVC_OK);
    TEST_CHECK(serial->submit(uart_sess, payload, sizeof(payload)) == E528H_SVC_OK);
    TEST_CHECK(serial->submit(uart_sess, payload, sizeof(payload)) == E528H_SVC_ERR_BUSY);

    /* Grant more credits until TX queue depth (4) itself saturates -> BUSY. */
    e528h_mock_serial_grant_credits(4U);
    TEST_CHECK(serial->submit(uart_sess, payload, sizeof(payload)) == E528H_SVC_OK);
    TEST_CHECK(serial->submit(uart_sess, payload, sizeof(payload)) == E528H_SVC_OK);
    TEST_CHECK(serial->submit(uart_sess, payload, sizeof(payload)) == E528H_SVC_ERR_BUSY);

    /* While mock serial is saturated:
     * 1) DAP TRANSFER_ABORT remains immediately responsive.
     * 2) Stream TX queue enqueue/stop/drain remains immediately responsive.
     * 3) Closing mock serial NEVER alters SWD arbiter ownership. */
    TEST_CHECK(e528h_arbiter_should_abort_transfer(&arb, sle_sess));
    e528h_arbiter_end_transfer(&arb);

    TEST_CHECK(e528h_stream_tx_queue_commit(&stream_tx, 1U, 0U, 0U, 1000ULL, 1U, 8U, 1U, 0U, 32U, &stream_stats));
    TEST_CHECK(e528h_stream_tx_queue_depth(&stream_tx) == 1U);
    uint8_t *payloads[1] = { NULL };
    uint16_t seqs[1] = { 0U };
    uint16_t lens[1] = { 0U };
    uint32_t tail_before = stream_tx.tail;
    TEST_CHECK(e528h_stream_tx_queue_peek_coalesce(&stream_tx, 1U, 1U, payloads, seqs, lens) == 1U);
    TEST_CHECK(payloads[0] != NULL && lens[0] == 32U);
    e528h_stream_tx_queue_finish_send(&stream_tx, 1U, tail_before, 1U, true, false, &stream_stats);
    TEST_CHECK(e528h_stream_tx_queue_is_empty(&stream_tx));

    volatile bool running = true;
    volatile bool poll_active = false;
    volatile uint32_t tick_pending = 2U;
    osal_semaphore tick_sem = {0};
    osal_semaphore tx_sem = {0};
    TEST_CHECK(osal_sem_init(&tick_sem, 0) == OSAL_SUCCESS);
    TEST_CHECK(osal_sem_init(&tx_sem, 0) == OSAL_SUCCESS);
    e528h_stream_stop_and_notify(&running, &poll_active, &tick_pending, &stream_tx, E528H_STREAM_SINK_SLE,
                                 true, NULL, NULL, NULL, &tick_sem, &tx_sem);
    TEST_CHECK(!running && stream_tx.abort && tick_sem.count == 1 && tx_sem.count == 1);
    osal_sem_destroy(&tick_sem);
    osal_sem_destroy(&tx_sem);

    serial->close(uart_sess);
    e528h_arbiter_snapshot(&arb, &snap);
    TEST_CHECK(e528h_dap_same_session(snap.owner, sle_sess));

    e528h_mock_serial_stats_t st;
    e528h_mock_serial_get_stats(&st);
    TEST_CHECK(!st.open);
    TEST_CHECK(st.busy_rejects == 2U);
}

static void test_disconnect_idempotency_and_stale_callbacks(void)
{
    e528h_res_manager_t res;
    e528h_res_init(&res, E528H_BOARD_DMA_MAX_CHANNELS);
    e528h_mock_serial_bind_resources(&res);
    e528h_mock_serial_reset();

    const e528h_service_ops_t *serial = e528h_mock_serial_service_ops();
    const e528h_dap_session_t s1 = { E528H_STREAM_SINK_WIFI, 100U };
    const e528h_dap_session_t s2 = { E528H_STREAM_SINK_WIFI, 101U };
    const uint8_t msg[4] = { 0xAAU, 0xBBU, 0xCCU, 0xDDU };

    TEST_CHECK(serial->open(s1, NULL, 0U) == E528H_SVC_OK);
    TEST_CHECK(serial->submit(s1, msg, sizeof(msg)) == E528H_SVC_OK);
    TEST_CHECK(e528h_mock_serial_inject_rx(s1.generation, msg, sizeof(msg)));

    /* Foreign / stale session cannot submit, cancel, close, or disconnect s1. */
    TEST_CHECK(serial->submit(s2, msg, sizeof(msg)) == E528H_SVC_ERR_STALE_SESSION);
    serial->cancel(s2);
    serial->close(s2);
    serial->on_disconnect(s2);
    TEST_CHECK(e528h_res_is_allocated(&res, E528H_RES_UART2_CAND));

    /* Late HW callback for an old generation is ignored. */
    TEST_CHECK(!e528h_mock_serial_on_hw_complete(99U));
    TEST_CHECK(e528h_mock_serial_on_hw_complete(s1.generation));

    /* RX pop succeeds for owning session. */
    uint8_t rx_buf[16];
    size_t rx_len = 0U;
    TEST_CHECK(e528h_mock_serial_pop_rx(s1, rx_buf, sizeof(rx_buf), &rx_len));
    TEST_CHECK(rx_len == sizeof(msg) && memcmp(rx_buf, msg, sizeof(msg)) == 0);

    /* Disconnect releases resources; duplicate close/disconnect is strictly idempotent. */
    serial->on_disconnect(s1);
    TEST_CHECK(!e528h_res_is_allocated(&res, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_available_dma(&res) == E528H_BOARD_DMA_MAX_CHANNELS);
    serial->close(s1);
    serial->close(s1);
    serial->on_disconnect(s1);
    TEST_CHECK(!e528h_mock_serial_on_hw_complete(s1.generation));

    /* Reconnect with new generation succeeds cleanly and rejects s1's late callbacks. */
    TEST_CHECK(serial->open(s2, NULL, 0U) == E528H_SVC_OK);
    TEST_CHECK(!e528h_mock_serial_inject_rx(s1.generation, msg, sizeof(msg)));
    TEST_CHECK(!e528h_mock_serial_on_hw_complete(s1.generation));
    TEST_CHECK(serial->submit(s2, msg, sizeof(msg)) == E528H_SVC_OK);

    uint8_t tx_buf[16];
    size_t tx_len = 0U;
    TEST_CHECK(e528h_mock_serial_drain_tx(tx_buf, sizeof(tx_buf), &tx_len));
    TEST_CHECK(tx_len == sizeof(msg) && memcmp(tx_buf, msg, sizeof(msg)) == 0);
    serial->close(s2);
    TEST_CHECK(e528h_res_available_dma(&res) == E528H_BOARD_DMA_MAX_CHANNELS);
}

static void test_second_service_requester_coexistence(void)
{
    e528h_res_manager_t res;
    e528h_res_init(&res, E528H_BOARD_DMA_MAX_CHANNELS);
    e528h_mock_serial_bind_resources(&res);
    e528h_mock_serial_reset();
    (void)memset(&g_aux_timer, 0, sizeof(g_aux_timer));
    g_aux_timer.res_mgr = &res;

    const e528h_service_ops_t *serial = e528h_mock_serial_service_ops();
    const e528h_service_ops_t *aux = &g_aux_timer_ops;
    const e528h_dap_session_t s_uart = { E528H_STREAM_SINK_UART, 7U };
    const e528h_dap_session_t s_sle = { E528H_STREAM_SINK_SLE, 8U };
    const uint8_t req[2] = { 0x11U, 0x22U };

    /* Both optional services open simultaneously on distinct board resources. */
    TEST_CHECK(serial->open(s_uart, NULL, 0U) == E528H_SVC_OK);
    TEST_CHECK(aux->open(s_sle, NULL, 0U) == E528H_SVC_OK);
    TEST_CHECK(e528h_res_is_allocated(&res, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_is_allocated(&res, E528H_RES_AUX_TIMER));
    TEST_CHECK(e528h_res_available_dma(&res) == E528H_BOARD_DMA_MAX_CHANNELS - 2U);

    /* Duplicate open on aux_timer is rejected as BUSY. */
    TEST_CHECK(aux->open(s_uart, NULL, 0U) == E528H_SVC_ERR_BUSY);
    TEST_CHECK(aux->submit(s_sle, req, sizeof(req)) == E528H_SVC_OK);
    TEST_CHECK(g_aux_timer.submitted == 1U);

    /* Disconnecting mock serial leaves aux_timer intact and vice versa. */
    serial->on_disconnect(s_uart);
    TEST_CHECK(!e528h_res_is_allocated(&res, E528H_RES_UART2_CAND));
    TEST_CHECK(e528h_res_is_allocated(&res, E528H_RES_AUX_TIMER));
    TEST_CHECK(e528h_res_available_dma(&res) == E528H_BOARD_DMA_MAX_CHANNELS - 1U);

    aux->on_disconnect(s_sle);
    TEST_CHECK(!e528h_res_is_allocated(&res, E528H_RES_AUX_TIMER));
    TEST_CHECK(e528h_res_available_dma(&res) == E528H_BOARD_DMA_MAX_CHANNELS);
    TEST_CHECK(res.allocated_mask == E528H_RES_FIXED_SYSTEM);
}

int main(void)
{
    test_resource_conflicts_and_dma_rollback();
    test_backpressure_and_swd_stream_isolation();
    test_disconnect_idempotency_and_stale_callbacks();
    test_second_service_requester_coexistence();
    return 0;
}
