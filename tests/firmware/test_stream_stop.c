/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "DAP_config.h"
#include "DAP.h"
#include "fake_clock.h"
#include "fake_osal.h"
#include "stream/tx.h"
#include "stream/swd_wait.h"
#include "test_assert.h"

/* Minimal SWD stubs so DAP.c links cleanly on host for FW-H9 / FW-M16 verification. */
void SWJ_Sequence(uint32_t count, const uint8_t *data)
{
    (void)count;
    (void)data;
}

void SWD_Sequence(uint32_t info, const uint8_t *swdo, uint8_t *swdi)
{
    (void)info;
    (void)swdo;
    (void)swdi;
}

static uint32_t g_fake_wait_polls;
static uint32_t g_fake_wait_until;

uint8_t SWD_Transfer(uint32_t request, uint32_t *data)
{
    (void)request;
    if (g_fake_wait_polls < g_fake_wait_until) {
        g_fake_wait_polls++;
        fake_clock_advance_us(1000U);
        return DAP_TRANSFER_WAIT;
    }
    if (data != NULL) {
        *data = 0x12345678U;
    }
    return DAP_TRANSFER_OK;
}

typedef struct {
    uint32_t hw_stop_calls;
    uint32_t hw_stop_irq_depth;
    uint32_t notify_calls;
    uint32_t notify_irq_depth;
    e528h_stream_sink_t last_sink;
    bool last_abort;
} stop_probe_t;

static void probe_hw_stop(void *ctx)
{
    stop_probe_t *p = (stop_probe_t *)ctx;
    p->hw_stop_calls++;
    p->hw_stop_irq_depth = fake_osal_irq_depth();
}

static void probe_notify_transport(e528h_stream_sink_t sink, bool abort, void *ctx)
{
    stop_probe_t *p = (stop_probe_t *)ctx;
    p->notify_calls++;
    p->notify_irq_depth = fake_osal_irq_depth();
    p->last_sink = sink;
    p->last_abort = abort;
}

static void test_fw_h1_stop_never_wakes_sem_inside_irq_lock(void)
{
    fake_osal_reset();
    fake_osal_set_abort_on_irq_violation(true);

    volatile bool running = true;
    volatile bool poll_active = true;
    volatile uint32_t tick_pending = 5U;
    e528h_stream_tx_queue_t q;
    (void)memset(&q, 0, sizeof(q));
    e528h_stream_tx_queue_reset(&q, 1U);

    osal_semaphore tick_sem;
    osal_semaphore tx_sem;
    TEST_CHECK(osal_sem_init(&tick_sem, 0) == OSAL_SUCCESS);
    TEST_CHECK(osal_sem_init(&tx_sem, 0) == OSAL_SUCCESS);

    stop_probe_t probe;
    (void)memset(&probe, 0, sizeof(probe));

    e528h_stream_stop_and_notify(&running, &poll_active, &tick_pending, &q, E528H_STREAM_SINK_UART, true,
                                 probe_hw_stop, probe_notify_transport, &probe, &tick_sem, &tx_sem);

    TEST_CHECK(fake_osal_irq_depth() == 0U);
    TEST_CHECK(fake_osal_irq_violations() == 0U);
    TEST_CHECK(!running && !poll_active && tick_pending == 0U);
    TEST_CHECK(q.abort);
    TEST_CHECK(probe.hw_stop_calls == 1U && probe.hw_stop_irq_depth == 1U);
    TEST_CHECK(probe.notify_calls == 1U && probe.notify_irq_depth == 0U);
    TEST_CHECK(probe.last_sink == E528H_STREAM_SINK_UART && probe.last_abort);
    TEST_CHECK(tick_sem.up_count == 1U);
    TEST_CHECK(tx_sem.up_count == 1U);
}

static void test_finish_conditions_and_keep_connected(void)
{
    e528h_stream_finish_inputs_t in = {
        .session_active = true,
        .running = false,
        .sampler_busy = false,
        .tx_empty = true,
        .uart_tx_idle = true,
        .tx_abort = false,
        .cfg_flags = E528H_STREAM_FLAG_KEEP_CONNECTED,
        .sink = E528H_STREAM_SINK_UART,
    };

    /* Cannot finish while sampler busy, TX ring non-empty, or UART stream TX still draining. */
    in.sampler_busy = true;
    TEST_CHECK(!e528h_stream_eval_finish(&in).can_finish);
    in.sampler_busy = false;

    in.tx_empty = false;
    TEST_CHECK(!e528h_stream_eval_finish(&in).can_finish);
    in.tx_empty = true;

    in.uart_tx_idle = false;
    TEST_CHECK(!e528h_stream_eval_finish(&in).can_finish);
    in.uart_tx_idle = true;

    /* Graceful stop honors KEEP_CONNECTED. */
    e528h_stream_finish_plan_t plan = e528h_stream_eval_finish(&in);
    TEST_CHECK(plan.can_finish && !plan.aborted && plan.keep_connected);

    /* Forced preemption overrides KEEP_CONNECTED. */
    in.tx_abort = true;
    plan = e528h_stream_eval_finish(&in);
    TEST_CHECK(plan.can_finish && plan.aborted && !plan.keep_connected);

    /* Non-UART sink ignores uart_tx_idle. */
    in.sink = E528H_STREAM_SINK_SLE;
    in.uart_tx_idle = false;
    in.tx_abort = false;
    plan = e528h_stream_eval_finish(&in);
    TEST_CHECK(plan.can_finish && plan.keep_connected);
}

static void test_fw_m22_keepalive_timeout(void)
{
    /* Keepalive disabled when keepalive_us == 0. */
    TEST_CHECK(!e528h_stream_keepalive_is_expired(9000000ULL, 0ULL, 1000ULL, 1000ULL));

    /* Refreshed by newer transport RX timestamp. */
    TEST_CHECK(!e528h_stream_keepalive_is_expired(1400000ULL, 500000ULL, 500000ULL, 1000000ULL));
    TEST_CHECK(e528h_stream_keepalive_is_expired(1500000ULL, 500000ULL, 500000ULL, 1000000ULL));

    /* Refreshed by newer control timestamp. */
    TEST_CHECK(!e528h_stream_keepalive_is_expired(1500000ULL, 500000ULL, 1200000ULL, 1000000ULL));
    TEST_CHECK(e528h_stream_keepalive_is_expired(1700000ULL, 500000ULL, 1200000ULL, 1000000ULL));
}

static void test_fw_h11_mem_op_cancel_and_late_completion(void)
{
    e528h_stream_mem_op_ctrl_t ctrl;
    e528h_stream_mem_op_init(&ctrl);

    e528h_stream_mem_op_t req = {
        .op_id = 0U,
        .op = E528H_STREAM_MEM_OP_READ,
        .size = 4U,
        .ap_index = 0U,
        .ack = 0U,
        .addr = 0x20000000U,
        .value = 0U,
        .ok = false,
    };

    /* 1) Normal round-trip. */
    uint32_t id1 = 0U;
    TEST_CHECK(e528h_stream_mem_op_submit(&ctrl, true, &req, &id1));
    TEST_CHECK(id1 == 1U && ctrl.state == E528H_MEM_OP_PENDING);

    e528h_stream_mem_op_t taken;
    TEST_CHECK(e528h_stream_mem_op_take(&ctrl, &taken));
    TEST_CHECK(taken.op_id == id1 && ctrl.state == E528H_MEM_OP_RUNNING);
    taken.ok = true;
    taken.ack = DAP_TRANSFER_OK;
    taken.value = 0xCAFEBABEU;
    TEST_CHECK(e528h_stream_mem_op_complete(&ctrl, &taken));
    TEST_CHECK(ctrl.state == E528H_MEM_OP_DONE);

    e528h_stream_mem_op_t res;
    TEST_CHECK(e528h_stream_mem_op_collect(&ctrl, id1, &res));
    TEST_CHECK(res.ok && res.value == 0xCAFEBABEU && ctrl.state == E528H_MEM_OP_IDLE);

    /* 2) Timeout while PENDING cancels cleanly. */
    uint32_t id2 = 0U;
    TEST_CHECK(e528h_stream_mem_op_submit(&ctrl, true, &req, &id2));
    TEST_CHECK(!e528h_stream_mem_op_collect(&ctrl, id2, &res));
    TEST_CHECK(ctrl.state == E528H_MEM_OP_IDLE);

    /* 3) Sampler stops while PENDING -> cancel_pending wakes waiter with ok=false. */
    uint32_t id3 = 0U;
    TEST_CHECK(e528h_stream_mem_op_submit(&ctrl, true, &req, &id3));
    TEST_CHECK(e528h_stream_mem_op_cancel_pending(&ctrl));
    TEST_CHECK(e528h_stream_mem_op_collect(&ctrl, id3, &res));
    TEST_CHECK(!res.ok && ctrl.state == E528H_MEM_OP_IDLE);

    /* 4) FW-H11: Caller times out while RUNNING; late sampler completion discards stale result & resets IDLE. */
    uint32_t id4 = 0U;
    TEST_CHECK(e528h_stream_mem_op_submit(&ctrl, true, &req, &id4));
    TEST_CHECK(e528h_stream_mem_op_take(&ctrl, &taken));
    TEST_CHECK(taken.op_id == id4);

    /* Caller times out and walks away while sampler is still RUNNING. */
    TEST_CHECK(!e528h_stream_mem_op_collect(&ctrl, id4, &res));
    TEST_CHECK(ctrl.state == E528H_MEM_OP_RUNNING);

    /* Sampler completes id4 late: MUST return false (no wakeup) and reset state to IDLE! */
    taken.ok = true;
    taken.value = 0xDEADBEEFU;
    TEST_CHECK(!e528h_stream_mem_op_complete(&ctrl, &taken));
    TEST_CHECK(ctrl.state == E528H_MEM_OP_IDLE);

    /* Next MEM_OP submits cleanly (not wedged in MEM_OP_DONE). */
    uint32_t id5 = 0U;
    TEST_CHECK(e528h_stream_mem_op_submit(&ctrl, true, &req, &id5));
    TEST_CHECK(id5 == 5U && ctrl.state == E528H_MEM_OP_PENDING);
}

static void test_fw_h9_and_fw_m16_dap_clock_and_wait_yield(void)
{
    DAP_Setup();
    fake_clock_reset(1000000ULL);

    /* FW-H9: DAP_SWJ_Clock rejects < 1000 Hz and accepts >= 1000 Hz. */
    const uint32_t bad_clocks[] = { 0U, 1U, 500U, 999U };
    for (size_t i = 0U; i < sizeof(bad_clocks) / sizeof(bad_clocks[0]); i++) {
        uint8_t req[5] = { ID_DAP_SWJ_Clock };
        uint8_t rsp[4] = { 0 };
        e528h_stream_wr_u32_le(req + 1U, bad_clocks[i]);
        uint32_t res = DAP_ProcessCommand(req, rsp);
        TEST_CHECK((res & 0xFFFFU) == 2U);
        TEST_CHECK(rsp[0] == ID_DAP_SWJ_Clock && rsp[1] == DAP_ERROR);
    }

    const uint32_t good_clocks[] = { 1000U, 100000U, 10000000U };
    for (size_t i = 0U; i < sizeof(good_clocks) / sizeof(good_clocks[0]); i++) {
        uint8_t req[5] = { ID_DAP_SWJ_Clock };
        uint8_t rsp[4] = { 0 };
        e528h_stream_wr_u32_le(req + 1U, good_clocks[i]);
        uint32_t res = DAP_ProcessCommand(req, rsp);
        TEST_CHECK((res & 0xFFFFU) == 2U);
        TEST_CHECK(rsp[0] == ID_DAP_SWJ_Clock && rsp[1] == DAP_OK);
    }

    /* FW-M16: Long SWD WAIT triggers 1 ms yield after 2 ms elapsed without breaking normal completion. */
    DAP_Data.debug_port = DAP_PORT_SWD;
    DAP_Data.transfer.retry_count = 20U;
    DAP_TransferAbort = 0U;
    g_fake_wait_polls = 0U;
    g_fake_wait_until = 5U; /* 5 ms of WAIT -> crosses 2 ms yield threshold. */

    uint64_t t_before = fake_clock_now_us();
    uint8_t xfer_req[4] = { ID_DAP_Transfer, 0U, 1U, DP_IDCODE | DAP_TRANSFER_RnW };
    uint8_t xfer_rsp[16] = { 0 };
    uint32_t xfer_res = DAP_ProcessCommand(xfer_req, xfer_rsp);
    uint64_t elapsed = fake_clock_now_us() - t_before;
    TEST_CHECK((xfer_res & 0xFFFFU) == 7U);
    TEST_CHECK(xfer_rsp[1] == 1U && xfer_rsp[2] == DAP_TRANSFER_OK);
    /* 5 WAIT polls * 1000 us + at least one 1000 us yield -> elapsed >= 6000 us. */
    TEST_CHECK(elapsed >= 6000ULL);
}

static void test_sampler_wait_budget(void)
{
    fake_clock_reset(UINT32_MAX - 1000U);
    DAP_Data.transfer.retry_count = 8000U;
    g_fake_wait_polls = 0U;
    g_fake_wait_until = 1000U;
    volatile bool running = false;
    TEST_CHECK(e528h_stream_retry_wait(0U, NULL, &running) == DAP_TRANSFER_WAIT);
    TEST_CHECK(g_fake_wait_polls == 0U);
    TEST_CHECK(e528h_stream_retry_wait(0U, NULL, NULL) == DAP_TRANSFER_WAIT);
    TEST_CHECK(g_fake_wait_polls == 80U);
    running = true;
    DAP_Data.transfer.retry_count = 2U;
    TEST_CHECK(e528h_stream_retry_wait(0U, NULL, &running) == DAP_TRANSFER_WAIT);
    TEST_CHECK(g_fake_wait_polls == 82U);
    g_fake_wait_until = 83U;
    TEST_CHECK(e528h_stream_retry_wait(0U, NULL, &running) == DAP_TRANSFER_OK);
}

int main(void)
{
    test_sampler_wait_budget();
    test_fw_h1_stop_never_wakes_sem_inside_irq_lock();
    test_finish_conditions_and_keep_connected();
    test_fw_m22_keepalive_timeout();
    test_fw_h11_mem_op_cancel_and_late_completion();
    test_fw_h9_and_fw_m16_dap_clock_and_wait_yield();
    (void)printf("test_stream_stop: PASS\n");
    return 0;
}
