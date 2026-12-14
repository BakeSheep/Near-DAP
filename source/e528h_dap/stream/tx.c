/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#if defined(__GNUC__) && !defined(__clang__) && !defined(NEAR_DAP_HOST_TEST)
#pragma GCC optimize("O2")
#endif

#include "stream/tx.h"
#include <string.h>

#if defined(_MSC_VER)
#include <intrin.h>
#define STREAM_COMPILER_BARRIER() _ReadWriteBarrier()
#else
#define STREAM_COMPILER_BARRIER() __asm__ volatile("" ::: "memory")
#endif

#if defined(__GNUC__) && !defined(NEAR_DAP_HOST_TEST)
#define STREAM_TX_HOT_FUNC __attribute__((section(".patch.text.on.sram")))
#else
#define STREAM_TX_HOT_FUNC
#endif

uint16_t e528h_stream_batch_limit(uint16_t requested, uint16_t transport_limit)
{
    uint16_t limit = requested == 0U ? E528H_STREAM_DEFAULT_BATCH_BYTES : requested;
    if (limit > E528H_STREAM_MAX_PAYLOAD || transport_limit < E528H_STREAM_MIN_BATCH_BYTES ||
        limit < E528H_STREAM_MIN_BATCH_BYTES) {
        return 0U;
    }
    return limit < transport_limit ? limit : transport_limit;
}

void e528h_stream_tx_queue_reset(e528h_stream_tx_queue_t *q, uint32_t generation)
{
    if (q == NULL) {
        return;
    }
    q->head = 0U;
    q->tail = 0U;
    q->ring_drop_pending = false;
    q->abort = false;
    q->generation = generation;
}

uint8_t *e528h_stream_tx_queue_build_buf(e528h_stream_tx_queue_t *q)
{
    return e528h_stream_slot_payload(&q->slots[q->head & E528H_STREAM_TX_RING_MASK]);
}

uint32_t e528h_stream_tx_queue_depth(const e528h_stream_tx_queue_t *q)
{
    return (q != NULL) ? (q->head - q->tail) : 0U;
}

bool e528h_stream_tx_queue_is_empty(const e528h_stream_tx_queue_t *q)
{
    return (q == NULL) || (q->tail == q->head);
}

bool e528h_stream_tx_queue_should_yield(const e528h_stream_tx_queue_t *q)
{
    return (q != NULL) && ((q->head - q->tail) >= ((E528H_STREAM_TX_RING_SLOTS * 3U) / 4U));
}

STREAM_TX_HOT_FUNC bool e528h_stream_tx_queue_commit(e528h_stream_tx_queue_t *q, uint16_t session_id,
                                                     uint32_t frame_seq, uint32_t first_idx, uint64_t base_ts_us,
                                                     uint16_t sample_count, uint8_t record_bytes, uint8_t var_count,
                                                     uint8_t batch_flags, uint16_t payload_len,
                                                     e528h_stream_stats_t *stats)
{
    if (q == NULL) {
        return false;
    }
    uint32_t head = q->head;
    uint32_t tail = q->tail;
    /* Reserve 1 slot for the active in-place builder so head & MASK is never read concurrently. */
    if ((head - tail) >= (E528H_STREAM_TX_RING_SLOTS - 1U)) {
        if (stats != NULL) {
            stats->batches_dropped_ring++;
        }
        q->ring_drop_pending = true;
        return false;
    }
    if (q->ring_drop_pending) {
        batch_flags |= E528H_STREAM_BATCH_FLAG_RING_DROP;
        q->ring_drop_pending = false;
    }
    e528h_stream_tx_slot_t *slot = &q->slots[head & E528H_STREAM_TX_RING_MASK];
    uint8_t *hdr = e528h_stream_slot_payload(slot);
    hdr[0] = E528H_STREAM_PROTO_VERSION;
    hdr[1] = batch_flags;
    e528h_stream_wr_u16_le(hdr + 2U, session_id);
    e528h_stream_wr_u32_le(hdr + 4U, frame_seq);
    e528h_stream_wr_u32_le(hdr + 8U, first_idx);
    e528h_stream_wr_u64_le(hdr + 12U, base_ts_us);
    e528h_stream_wr_u16_le(hdr + 20U, sample_count);
    hdr[22] = record_bytes;
    hdr[23] = var_count;

    if (stats != NULL) {
        stats->batches_built++;
    }

    slot->generation = q->generation;
    slot->len = payload_len;
    slot->seq = (uint16_t)(frame_seq & 0xFFFFU);
    STREAM_COMPILER_BARRIER();
    q->head = head + 1U;
    return true;
}

size_t e528h_stream_tx_queue_peek_coalesce(e528h_stream_tx_queue_t *q, uint32_t expected_gen, size_t max_count,
                                           uint8_t **payloads_out, uint16_t *seqs_out, uint16_t *lens_out)
{
    if (q == NULL || max_count == 0U || payloads_out == NULL || seqs_out == NULL || lens_out == NULL) {
        return 0U;
    }
    uint32_t tail = q->tail;
    uint32_t head = q->head;
    uint32_t avail = head - tail;
    if (avail > (uint32_t)max_count) {
        avail = (uint32_t)max_count;
    }
    size_t cnt = 0U;
    for (uint32_t k = 0U; k < avail; k++) {
        e528h_stream_tx_slot_t *s = &q->slots[(tail + k) & E528H_STREAM_TX_RING_MASK];
        if (s->generation != expected_gen) {
            break;
        }
        payloads_out[cnt] = e528h_stream_slot_payload(s);
        seqs_out[cnt] = s->seq;
        lens_out[cnt] = s->len;
        cnt++;
    }
    return cnt;
}

void e528h_stream_tx_queue_finish_send(e528h_stream_tx_queue_t *q, uint32_t expected_gen, uint32_t tail_before,
                                       uint32_t batch_cnt, bool sent_ok, bool was_aborted,
                                       e528h_stream_stats_t *stats)
{
    if (q == NULL || batch_cnt == 0U || expected_gen != q->generation) {
        return;
    }
    if (stats != NULL) {
        unsigned int irq = osal_irq_lock();
        if (sent_ok) {
            stats->batches_sent += batch_cnt;
        } else if (was_aborted) {
            stats->batches_dropped_preempt += batch_cnt;
        } else {
            stats->batches_dropped_tx += batch_cnt;
        }
        osal_irq_restore(irq);
    }
    STREAM_COMPILER_BARRIER();
    q->tail = tail_before + batch_cnt;
}

void e528h_stream_tx_signal(e528h_stream_tx_queue_t *q, osal_semaphore *tx_sem)
{
    if (q == NULL || tx_sem == NULL) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    bool need_up = !q->sem_signaled;
    if (need_up) {
        q->sem_signaled = true;
    }
    osal_irq_restore(irq);
    if (need_up) {
        osal_sem_up(tx_sem);
    }
}

void e528h_stream_mem_op_init(e528h_stream_mem_op_ctrl_t *ctrl)
{
    if (ctrl == NULL) {
        return;
    }
    (void)memset(ctrl, 0, sizeof(*ctrl));
    ctrl->state = E528H_MEM_OP_IDLE;
}

bool e528h_stream_mem_op_submit(e528h_stream_mem_op_ctrl_t *ctrl, bool stream_running,
                                const e528h_stream_mem_op_t *req, uint32_t *op_id_out)
{
    if (ctrl == NULL || req == NULL || !stream_running || ctrl->state != E528H_MEM_OP_IDLE) {
        return false;
    }
    if (++ctrl->next_op_id == 0U) {
        ++ctrl->next_op_id;
    }
    uint32_t id = ctrl->next_op_id;
    ctrl->op = *req;
    ctrl->op.op_id = id;
    ctrl->op.ack = 0U;
    ctrl->op.ok = false;
    ctrl->active_op_id = id;
    ctrl->timed_out_op_id = 0U;
    ctrl->state = E528H_MEM_OP_PENDING;
    if (op_id_out != NULL) {
        *op_id_out = id;
    }
    return true;
}

bool e528h_stream_mem_op_take(e528h_stream_mem_op_ctrl_t *ctrl, e528h_stream_mem_op_t *op_out)
{
    if (ctrl == NULL || ctrl->state != E528H_MEM_OP_PENDING) {
        return false;
    }
    ctrl->state = E528H_MEM_OP_RUNNING;
    if (op_out != NULL) {
        *op_out = ctrl->op;
    }
    return true;
}

bool e528h_stream_mem_op_complete(e528h_stream_mem_op_ctrl_t *ctrl, const e528h_stream_mem_op_t *completed)
{
    if (ctrl == NULL || completed == NULL || ctrl->state != E528H_MEM_OP_RUNNING ||
        completed->op_id == 0U || completed->op_id != ctrl->active_op_id) {
        return false;
    }
    /* Discard late completion for an already timed-out caller and restore IDLE (FW-H11). */
    if (ctrl->timed_out_op_id == completed->op_id) {
        ctrl->active_op_id = 0U;
        ctrl->timed_out_op_id = 0U;
        ctrl->state = E528H_MEM_OP_IDLE;
        return false;
    }
    ctrl->op = *completed;
    ctrl->state = E528H_MEM_OP_DONE;
    return true;
}

bool e528h_stream_mem_op_cancel_pending(e528h_stream_mem_op_ctrl_t *ctrl)
{
    if (ctrl == NULL || ctrl->state != E528H_MEM_OP_PENDING) {
        return false;
    }
    ctrl->op.ok = false;
    ctrl->op.ack = 0U;
    ctrl->state = E528H_MEM_OP_DONE;
    return true;
}

bool e528h_stream_mem_op_collect(e528h_stream_mem_op_ctrl_t *ctrl, uint32_t op_id, e528h_stream_mem_op_t *res_out)
{
    if (ctrl == NULL || op_id == 0U || ctrl->active_op_id != op_id) {
        return false;
    }
    if (ctrl->state == E528H_MEM_OP_PENDING) {
        ctrl->active_op_id = 0U;
        ctrl->timed_out_op_id = 0U;
        ctrl->state = E528H_MEM_OP_IDLE;
        return false;
    }
    if (ctrl->state == E528H_MEM_OP_DONE) {
        if (res_out != NULL) {
            *res_out = ctrl->op;
        }
        ctrl->active_op_id = 0U;
        ctrl->timed_out_op_id = 0U;
        ctrl->state = E528H_MEM_OP_IDLE;
        return true;
    }
    if (ctrl->state == E528H_MEM_OP_RUNNING) {
        /* Mark timed out so late sampler completion auto-clears back to IDLE instead of wedging DONE (FW-H11). */
        ctrl->timed_out_op_id = op_id;
    }
    return false;
}

bool e528h_stream_keepalive_is_expired(uint64_t now_us, uint64_t keepalive_us, uint64_t last_ctrl_us,
                                       uint64_t transport_rx_us)
{
    if (keepalive_us == 0ULL) {
        return false;
    }
    uint64_t latest = (transport_rx_us > last_ctrl_us) ? transport_rx_us : last_ctrl_us;
    return now_us >= latest && (now_us - latest) >= keepalive_us;
}

e528h_stream_finish_plan_t e528h_stream_eval_finish(const e528h_stream_finish_inputs_t *in)
{
    e528h_stream_finish_plan_t plan = { .can_finish = false, .aborted = false, .keep_connected = false };
    if (in == NULL || !in->session_active) {
        return plan;
    }
    if (in->running || in->sampler_busy || !in->tx_empty ||
        (in->sink == E528H_STREAM_SINK_UART && !in->uart_tx_idle)) {
        return plan;
    }
    plan.can_finish = true;
    plan.aborted = in->tx_abort;
    plan.keep_connected = !in->tx_abort && ((in->cfg_flags & E528H_STREAM_FLAG_KEEP_CONNECTED) != 0U);
    return plan;
}

void e528h_stream_stop_and_notify(volatile bool *stream_running, volatile bool *tick_poll_active,
                                  volatile uint32_t *tick_pending, e528h_stream_tx_queue_t *tx_q,
                                  e528h_stream_sink_t sink, bool abort, e528h_stream_stop_hw_fn_t stop_hw,
                                  e528h_stream_abort_transport_fn_t notify_transport, void *ctx,
                                  osal_semaphore *tick_sem, osal_semaphore *tx_sem)
{
    unsigned int irq = osal_irq_lock();
    if (stop_hw != NULL) {
        stop_hw(ctx);
    }
    if (stream_running != NULL) {
        *stream_running = false;
    }
    if (tick_poll_active != NULL) {
        *tick_poll_active = false;
    }
    if (tick_pending != NULL) {
        *tick_pending = 0U;
    }
    if (abort && tx_q != NULL) {
        tx_q->abort = true;
    }
    osal_irq_restore(irq);

    /* Run transport notifications and semaphore wakeups strictly outside irq_lock (FW-H1). */
    if (notify_transport != NULL) {
        notify_transport(sink, abort, ctx);
    }
    if (tick_sem != NULL) {
        osal_sem_up(tick_sem);
    }
    if (tx_q != NULL && tx_sem != NULL) {
        e528h_stream_tx_signal(tx_q, tx_sem);
    }
}

uint16_t e528h_stream_stats_encode(uint8_t subcmd, uint8_t status, bool running, uint8_t var_count,
                                   uint16_t session_id, uint32_t cycles_per_us, const e528h_stream_stats_t *stats,
                                   uint8_t rsp[DAP_PACKET_SIZE])
{
    (void)memset(rsp, 0, E528H_STREAM_STATS_RSP_SIZE);
    if (stats == NULL) {
        rsp[0] = subcmd;
        rsp[1] = status;
        rsp[6] = 0xFFU;
        return E528H_STREAM_STATS_RSP_SIZE;
    }
    uint64_t captured = stats->samples_captured;
    uint32_t cpu_mhz = (cycles_per_us > 0U) ? cycles_per_us : E528H_STREAM_DEFAULT_CPU_MHZ;
    uint32_t min_us = (captured > 0ULL) ? ((stats->swd_read_cyc_min + (cpu_mhz / 2U)) / cpu_mhz) : 0U;
    uint32_t max_us = (captured > 0ULL) ? ((stats->swd_read_cyc_max + (cpu_mhz / 2U)) / cpu_mhz) : 0U;
    uint32_t avg_us =
        (captured > 0ULL) ? (uint32_t)(((stats->swd_read_cyc_sum / captured) + (cpu_mhz / 2U)) / cpu_mhz) : 0U;

    rsp[0] = subcmd;
    rsp[1] = status;
    rsp[2] = running ? 1U : 0U;
    rsp[3] = var_count;
    e528h_stream_wr_u16_le(rsp + 4U, session_id);
    rsp[6] = stats->last_err_var_idx;
    rsp[7] = stats->last_err_ack;
    e528h_stream_wr_u32_le(rsp + 8U, (uint32_t)captured);
    e528h_stream_wr_u32_le(rsp + 12U, stats->samples_dropped_overrun);
    e528h_stream_wr_u32_le(rsp + 16U, stats->batches_built);
    e528h_stream_wr_u32_le(rsp + 20U, stats->batches_sent);
    e528h_stream_wr_u32_le(rsp + 24U,
                           stats->batches_dropped_tx + stats->batches_dropped_ring + stats->batches_dropped_preempt);
    e528h_stream_wr_u32_le(rsp + 28U, stats->swd_errors);
    e528h_stream_wr_u32_le(rsp + 32U, min_us);
    e528h_stream_wr_u32_le(rsp + 36U, max_us);
    e528h_stream_wr_u32_le(rsp + 40U, avg_us);
    e528h_stream_wr_u32_le(rsp + 44U, stats->sle_credit_waits);
    e528h_stream_wr_u64_le(rsp + 48U, stats->start_ts_us);
    e528h_stream_wr_u64_le(rsp + 56U, stats->last_ts_us);
    return E528H_STREAM_STATS_RSP_SIZE;
}
