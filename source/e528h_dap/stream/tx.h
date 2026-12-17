/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_STREAM_TX_H
#define E528H_STREAM_TX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "soc_osal.h"
#include "stream/stream_types.h"

typedef struct {
    e528h_stream_tx_slot_t slots[E528H_STREAM_TX_RING_SLOTS];
    volatile uint32_t head;
    volatile uint32_t tail;
    volatile bool ring_drop_pending;
    volatile bool abort;
    volatile uint32_t generation;
    volatile bool sem_signaled;
} e528h_stream_tx_queue_t;

typedef struct {
    volatile e528h_stream_mem_op_state_t state;
    bool is_batch;
    uint32_t next_op_id;
    uint32_t active_op_id;
    uint32_t timed_out_op_id;
    e528h_stream_mem_op_t op;
    e528h_stream_mem_batch_t batch;
} e528h_stream_mem_op_ctrl_t;

typedef struct {
    bool session_active;
    bool running;
    bool sampler_busy;
    bool tx_empty;
    bool uart_tx_idle;
    bool tx_abort;
    uint8_t cfg_flags;
    e528h_stream_sink_t sink;
} e528h_stream_finish_inputs_t;

typedef struct {
    bool can_finish;
    bool aborted;
    bool keep_connected;
} e528h_stream_finish_plan_t;

typedef void (*e528h_stream_stop_hw_fn_t)(void *ctx);
typedef void (*e528h_stream_abort_transport_fn_t)(e528h_stream_sink_t sink, bool abort, void *ctx);

uint16_t e528h_stream_batch_limit(uint16_t requested, uint16_t transport_limit);
void e528h_stream_tx_queue_reset(e528h_stream_tx_queue_t *q, uint32_t generation);
uint8_t *e528h_stream_tx_queue_build_buf(e528h_stream_tx_queue_t *q);
uint32_t e528h_stream_tx_queue_depth(const e528h_stream_tx_queue_t *q);
bool e528h_stream_tx_queue_is_empty(const e528h_stream_tx_queue_t *q);
bool e528h_stream_tx_queue_should_yield(const e528h_stream_tx_queue_t *q);
bool e528h_stream_should_tx_yield(const e528h_stream_tx_queue_t *q, uint32_t unyielded_cycles,
                                  uint32_t min_unyielded_cycles);

bool e528h_stream_tx_queue_commit(e528h_stream_tx_queue_t *q, uint16_t session_id, uint32_t frame_seq,
                                  uint32_t first_idx, uint64_t base_ts_us, uint16_t sample_count,
                                  uint8_t record_bytes, uint8_t var_count, uint8_t batch_flags,
                                  uint16_t payload_len, e528h_stream_stats_t *stats);

size_t e528h_stream_tx_queue_peek_coalesce(e528h_stream_tx_queue_t *q, uint32_t expected_gen, size_t max_count,
                                           uint8_t **payloads_out, uint16_t *seqs_out, uint16_t *lens_out);

void e528h_stream_tx_queue_finish_send(e528h_stream_tx_queue_t *q, uint32_t expected_gen, uint32_t tail_before,
                                       uint32_t batch_cnt, bool sent_ok, bool was_aborted,
                                       e528h_stream_stats_t *stats);

void e528h_stream_tx_signal(e528h_stream_tx_queue_t *q, osal_semaphore *tx_sem);

void e528h_stream_mem_op_init(e528h_stream_mem_op_ctrl_t *ctrl);
bool e528h_stream_mem_op_submit(e528h_stream_mem_op_ctrl_t *ctrl, bool stream_running,
                                const e528h_stream_mem_op_t *req, uint32_t *op_id_out);
bool e528h_stream_mem_op_take(e528h_stream_mem_op_ctrl_t *ctrl, e528h_stream_mem_op_t *op_out);
bool e528h_stream_mem_op_complete(e528h_stream_mem_op_ctrl_t *ctrl, const e528h_stream_mem_op_t *completed);
bool e528h_stream_mem_op_cancel_pending(e528h_stream_mem_op_ctrl_t *ctrl);
bool e528h_stream_mem_op_collect(e528h_stream_mem_op_ctrl_t *ctrl, uint32_t op_id, e528h_stream_mem_op_t *res_out);

bool e528h_stream_mem_batch_parse_req(const uint8_t *req, uint16_t req_len, e528h_stream_mem_batch_t *out);
uint16_t e528h_stream_mem_batch_encode_rsp(const e528h_stream_mem_batch_t *res, uint8_t rsp[DAP_PACKET_SIZE]);
bool e528h_stream_mem_batch_submit(e528h_stream_mem_op_ctrl_t *ctrl, bool stream_running,
                                   const e528h_stream_mem_batch_t *req, uint32_t *op_id_out);
bool e528h_stream_mem_batch_take(e528h_stream_mem_op_ctrl_t *ctrl, e528h_stream_mem_batch_t *batch_out);
bool e528h_stream_mem_batch_complete(e528h_stream_mem_op_ctrl_t *ctrl, const e528h_stream_mem_batch_t *completed);
bool e528h_stream_mem_batch_collect(e528h_stream_mem_op_ctrl_t *ctrl, uint32_t op_id,
                                    e528h_stream_mem_batch_t *res_out);

bool e528h_stream_keepalive_is_expired(uint64_t now_us, uint64_t keepalive_us, uint64_t last_ctrl_us,
                                       uint64_t transport_rx_us);

e528h_stream_finish_plan_t e528h_stream_eval_finish(const e528h_stream_finish_inputs_t *in);

/* Stop sampling atomically under irq_lock, then run transport/semaphore wakeups strictly OUTSIDE irq_lock (FW-H1). */
void e528h_stream_stop_and_notify(volatile bool *stream_running, volatile bool *tick_poll_active,
                                  volatile uint32_t *tick_pending, e528h_stream_tx_queue_t *tx_q,
                                  e528h_stream_sink_t sink, bool abort, e528h_stream_stop_hw_fn_t stop_hw,
                                  e528h_stream_abort_transport_fn_t notify_transport, void *ctx,
                                  osal_semaphore *tick_sem, osal_semaphore *tx_sem);

uint16_t e528h_stream_stats_encode(uint8_t subcmd, uint8_t status, bool running, uint8_t var_count,
                                   uint16_t session_id, uint32_t cycles_per_us, const e528h_stream_stats_t *stats,
                                   uint8_t rsp[DAP_PACKET_SIZE]);

#endif
