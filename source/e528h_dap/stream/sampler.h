/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_STREAM_SAMPLER_H
#define E528H_STREAM_SAMPLER_H

#include <stdbool.h>
#include <stdint.h>
#include "soc_osal.h"
#include "stream/stream_types.h"
#include "stream/tx.h"

typedef struct {
    /* ISR-hot fields grouped at the front of the struct for minimal ITCM offset addressing. */
    volatile bool running;
    volatile bool tick_poll_active;
    volatile bool tick_sem_signaled;
    volatile uint32_t tick_pending;
    osal_semaphore tick_sem;

    volatile bool sampler_busy;
    volatile bool session_active;
    volatile uint64_t last_keepalive_us;
    osal_semaphore tx_sem;
    osal_semaphore mem_op_done;

    e528h_stream_cfg_t cfg;
    e528h_stream_stats_t stats;
    e528h_stream_tx_queue_t tx_q;
    e528h_stream_mem_op_ctrl_t mem_op;

    uint32_t cycles_per_us;
    uint32_t us_mul;
    bool cycles_calibrated;
} e528h_stream_runtime_t;

extern e528h_stream_runtime_t g_stream_rt;

void e528h_stream_sampler_init_runtime(void);
void e528h_stream_calibrate_cycles_per_us(void);
bool e528h_stream_hw_timer2_start(uint32_t load_ticks);
void e528h_stream_hw_timer2_stop(void);
bool e528h_stream_swd_prepare_target(const e528h_stream_cfg_t *cfg, uint32_t *dpidr_out);

void e528h_stream_sampler_stop(bool abort);
void e528h_stream_sampler_request_stop_for_session(e528h_dap_session_t session, bool abort, bool require_running);

int e528h_stream_sampler_task(void *arg);

#endif
