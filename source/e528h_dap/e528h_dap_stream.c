/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "e528h_dap_transport.h"
#include "soc_osal.h"
#include "stream/read_plan.h"
#include "stream/sampler.h"
#include "stream/stream_types.h"
#include "stream/tx.h"
#include "tcxo.h"
#include "timer_porting.h"

static osal_mutex g_stream_ctrl_mutex;
static bool g_stream_ready;
static uint16_t g_next_session_id;
static uint32_t g_next_generation;
static e528h_stream_cfg_t g_staged_cfg;
static e528h_stream_mem_batch_t g_staged_batch;

static uint16_t build_stats_rsp(uint8_t subcmd, uint8_t status, uint8_t rsp[DAP_PACKET_SIZE])
{
    e528h_stream_stats_t snap;
    bool running;
    uint8_t var_count;
    uint16_t session_id;
    uint32_t cycles_per_us;

    /* Consistent RV32 snapshot for 64-bit timestamps and counters (FW-H3). */
    unsigned int irq = osal_irq_lock();
    snap = g_stream_rt.stats;
    running = g_stream_rt.running;
    var_count = g_stream_rt.cfg.var_count;
    session_id = g_stream_rt.cfg.session_id;
    cycles_per_us = g_stream_rt.cycles_per_us;
    osal_irq_restore(irq);

    return e528h_stream_stats_encode(subcmd, status, running, var_count, session_id, cycles_per_us, &snap, rsp);
}

/* Called under g_stream_ctrl_mutex after both workers have relinquished the session. */
static bool finish_stream_locked(void)
{
    if (!g_stream_rt.session_active) {
        return true;
    }
    e528h_stream_finish_inputs_t in = {
        .session_active = g_stream_rt.session_active,
        .running = g_stream_rt.running,
        .sampler_busy = g_stream_rt.sampler_busy,
        .tx_empty = e528h_stream_tx_queue_is_empty(&g_stream_rt.tx_q),
        .uart_tx_idle = (g_stream_rt.cfg.transport.sink == E528H_STREAM_SINK_UART) ? e528h_dap_bin_stream_tx_idle()
                                                                                   : true,
        .tx_abort = g_stream_rt.tx_q.abort,
        .cfg_flags = g_stream_rt.cfg.flags,
        .sink = g_stream_rt.cfg.transport.sink,
    };
    e528h_stream_finish_plan_t plan = e528h_stream_eval_finish(&in);
    if (!plan.can_finish) {
        return false;
    }

    unsigned int irq = osal_irq_lock();
    g_stream_rt.session_active = false;
    osal_irq_restore(irq);

    if (g_stream_rt.cfg.transport.sink == E528H_STREAM_SINK_WIFI) {
        e528h_dap_wifi_set_stream_active(false);
    }
    if (g_stream_rt.cfg.port_acquired) {
        e528h_dap_release_port_for_stream(g_stream_rt.cfg.transport, plan.keep_connected, plan.aborted);
    }
    return true;
}

static int stream_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (e528h_stream_tx_queue_is_empty(&g_stream_rt.tx_q)) {
            if (g_stream_rt.session_active && !g_stream_rt.running && !g_stream_rt.sampler_busy &&
                osal_mutex_trylock(&g_stream_ctrl_mutex)) {
                (void)finish_stream_locked();
                osal_mutex_unlock(&g_stream_ctrl_mutex);
            }
            unsigned int irq = osal_irq_lock();
            if (e528h_stream_tx_queue_is_empty(&g_stream_rt.tx_q)) {
                g_stream_rt.tx_q.sem_signaled = false;
                osal_irq_restore(irq);
                (void)osal_sem_down_timeout(&g_stream_rt.tx_sem, 50U);
                continue;
            }
            osal_irq_restore(irq);
        }

        while (!e528h_stream_tx_queue_is_empty(&g_stream_rt.tx_q)) {
            uint32_t tail = g_stream_rt.tx_q.tail;
            e528h_stream_tx_slot_t *slot = &g_stream_rt.tx_q.slots[tail & E528H_STREAM_TX_RING_MASK];
            uint32_t generation = slot->generation;
            e528h_dap_session_t transport = g_stream_rt.cfg.transport;

            if (transport.sink == E528H_STREAM_SINK_WIFI) {
                uint8_t *payloads[E528H_STREAM_WIFI_COALESCE_MAX];
                uint16_t seqs[E528H_STREAM_WIFI_COALESCE_MAX];
                uint16_t lens[E528H_STREAM_WIFI_COALESCE_MAX];
                size_t batch_cnt = e528h_stream_tx_queue_peek_coalesce(
                    &g_stream_rt.tx_q, generation, E528H_STREAM_WIFI_COALESCE_MAX, payloads, seqs, lens);
                if (batch_cnt == 0U) {
                    break;
                }
                bool aborted = g_stream_rt.tx_q.abort;
                bool ok = false;
                if (!aborted) {
                    ok = e528h_dap_wifi_send_stream_batch(transport.generation, payloads, seqs, lens, batch_cnt,
                                                          &g_stream_rt.tx_q.abort);
                    aborted = g_stream_rt.tx_q.abort;
                }
                if (generation != g_stream_rt.cfg.generation) {
                    break;
                }
                e528h_stream_tx_queue_finish_send(&g_stream_rt.tx_q, generation, tail, (uint32_t)batch_cnt, ok,
                                                  aborted, &g_stream_rt.stats);
                continue;
            }

            bool aborted = g_stream_rt.tx_q.abort;
            bool ok = false;
            if (!aborted) {
                uint8_t *payload = e528h_stream_slot_payload(slot);
                if (transport.sink == E528H_STREAM_SINK_SLE) {
                    ok = e528h_dap_sle_send_stream(transport.generation, slot->seq, payload, slot->len,
                                                   &g_stream_rt.stats.sle_credit_waits,
                                                   &g_stream_rt.stats.sle_credit_wait_us, &g_stream_rt.tx_q.abort);
                } else {
                    ok = e528h_dap_bin_send_stream(slot->seq, payload, slot->len, &g_stream_rt.tx_q.abort);
                }
                aborted = g_stream_rt.tx_q.abort;
            }
            if (generation != g_stream_rt.cfg.generation) {
                break;
            }
            e528h_stream_tx_queue_finish_send(&g_stream_rt.tx_q, generation, tail, 1U, ok, aborted,
                                              &g_stream_rt.stats);
        }
    }
    return 0;
}

static bool stop_stream_locked(bool abort)
{
    if (!g_stream_rt.session_active) {
        return true;
    }
    e528h_stream_sampler_stop(abort);
    uint64_t deadline = uapi_tcxo_get_us() + E528H_STREAM_STOP_TIMEOUT_US;
    while (!finish_stream_locked()) {
        if (uapi_tcxo_get_us() >= deadline) {
            return false;
        }
        osal_msleep(2U);
    }
    return true;
}

static uint16_t fail_stream_start(const e528h_stream_cfg_t *cfg, uint8_t *rsp, uint8_t status)
{
    if (cfg->port_acquired) {
        /* Preserve pre-existing DAP_Connect ownership when stream start fails (FW-M21). */
        e528h_dap_abort_stream_start(cfg->transport);
    }
    rsp[1] = status;
    return E528H_STREAM_START_RSP_SIZE;
}

static uint16_t handle_start_locked(const uint8_t *req, uint16_t req_len,
                                    uint8_t rsp[DAP_PACKET_SIZE], e528h_dap_session_t session)
{
    (void)memset(rsp, 0, E528H_STREAM_START_RSP_SIZE);
    rsp[0] = STREAM_SUBCMD_START;
    if (e528h_dap_mode_changing()) {
        rsp[1] = STREAM_STATUS_BUSY;
        return E528H_STREAM_START_RSP_SIZE;
    }

    if (req_len < E528H_STREAM_START_REQ_HDR_SIZE) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return E528H_STREAM_START_RSP_SIZE;
    }

    uint8_t version = req[1];
    uint8_t flags = req[2];
    uint8_t var_count = req[3];
    uint32_t sample_rate_hz = e528h_stream_rd_u32_le(req + 4U);
    uint32_t swd_clock_hz = e528h_stream_rd_u32_le(req + 8U);
    uint16_t max_batch_bytes = e528h_stream_rd_u16_le(req + 12U);
    uint16_t max_flush_ms = e528h_stream_rd_u16_le(req + 14U);
    uint8_t ap_index = req[16];
    uint16_t keepalive_ms = e528h_stream_rd_u16_le(req + 18U);
    uint32_t csw_base = e528h_stream_rd_u32_le(req + 20U);

    bool auto_max_rate = (flags & E528H_STREAM_FLAG_AUTO_MAX_RATE) != 0U;
    if (version != E528H_STREAM_PROTO_VERSION || var_count == 0U || var_count > E528H_STREAM_MAX_VARS ||
        (!auto_max_rate && sample_rate_hz == 0U) || sample_rate_hz > E528H_STREAM_MAX_RATE_HZ ||
        (swd_clock_hz != 0U && (swd_clock_hz < E528H_STREAM_MIN_SWD_HZ || swd_clock_hz > E528H_STREAM_MAX_SWD_HZ))) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return E528H_STREAM_START_RSP_SIZE;
    }
    uint16_t expected_len = (uint16_t)(E528H_STREAM_START_REQ_HDR_SIZE + (uint16_t)var_count * E528H_STREAM_VAR_DESC_SIZE);
    if (req_len < expected_len) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return E528H_STREAM_START_RSP_SIZE;
    }

    uint16_t transport_limit = session.sink == E528H_STREAM_SINK_SLE ?
                               e528h_dap_sle_stream_limit(session.generation) : E528H_STREAM_MAX_PAYLOAD;
    if (transport_limit == 0U) {
        rsp[1] = STREAM_STATUS_BUSY;
        return E528H_STREAM_START_RSP_SIZE;
    }
    max_batch_bytes = e528h_stream_batch_limit(max_batch_bytes, transport_limit);
    if (max_batch_bytes == 0U) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return E528H_STREAM_START_RSP_SIZE;
    }
    if (max_flush_ms == 0U) {
        max_flush_ms = E528H_STREAM_DEFAULT_FLUSH_MS;
    }
    if (max_flush_ms > E528H_STREAM_MAX_FLUSH_MS) {
        max_flush_ms = E528H_STREAM_MAX_FLUSH_MS;
    }

    /* Staged under g_stream_ctrl_mutex to avoid allocating ~1 KB on caller task stacks (e.g. Wi-Fi cmd). */
    e528h_stream_cfg_t *cfg = &g_staged_cfg;
    (void)memset(cfg, 0, sizeof(*cfg));
    cfg->flags = flags;
    cfg->var_count = var_count;
    cfg->sample_rate_hz = sample_rate_hz;
    cfg->swd_clock_hz = swd_clock_hz;
    cfg->ap_index = ap_index;
    cfg->csw_base = ((csw_base & 0x3F000000U) == 0U) ? E528H_AP_CSW_DEFAULT_BASE : csw_base;
    cfg->max_batch_bytes = max_batch_bytes;
    cfg->max_flush_us = (uint32_t)max_flush_ms * 1000U;
    if (keepalive_ms != 0U && keepalive_ms < E528H_STREAM_KEEPALIVE_MIN_MS) {
        keepalive_ms = E528H_STREAM_KEEPALIVE_MIN_MS;
    }
    cfg->keepalive_us = (uint64_t)keepalive_ms * 1000ULL;
    cfg->transport = session;

    uint16_t data_bytes = 0U;
    for (uint8_t i = 0U; i < var_count; i++) {
        const uint8_t *vp = req + E528H_STREAM_START_REQ_HDR_SIZE + (size_t)i * E528H_STREAM_VAR_DESC_SIZE;
        uint32_t addr = e528h_stream_rd_u32_le(vp);
        uint8_t sz = vp[4];
        uint8_t vflags = vp[5];
        if (sz != 1U && sz != 2U && sz != 4U) {
            rsp[1] = STREAM_STATUS_PARAM_ERR;
            return E528H_STREAM_START_RSP_SIZE;
        }
        if ((vflags & E528H_STREAM_VAR_FLAG_DP_REG) != 0U) {
            if (sz != 4U || (addr & 3U) != 0U || addr > 0x0CU) {
                rsp[1] = STREAM_STATUS_PARAM_ERR;
                return E528H_STREAM_START_RSP_SIZE;
            }
        } else if ((sz == 2U && (addr & 1U) != 0U) || (sz == 4U && (addr & 3U) != 0U)) {
            rsp[1] = STREAM_STATUS_PARAM_ERR;
            return E528H_STREAM_START_RSP_SIZE;
        }
        cfg->vars[i].addr = addr;
        cfg->vars[i].size = sz;
        cfg->vars[i].flags = vflags;
        data_bytes = (uint16_t)(data_bytes + sz);
    }

    uint16_t ts_bytes = ((flags & E528H_STREAM_FLAG_DELTA_TS) != 0U) ? 2U : 4U;
    if ((uint32_t)ts_bytes + (uint32_t)data_bytes > 255U) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return E528H_STREAM_START_RSP_SIZE;
    }
    cfg->record_bytes = (uint8_t)(ts_bytes + data_bytes);
    uint16_t avail = (uint16_t)(max_batch_bytes - E528H_STREAM_BATCH_HDR_SIZE);
    if ((flags & E528H_STREAM_FLAG_ISOLATE_FAULT) != 0U && var_count > 1U) {
        avail -= E528H_STREAM_FAULT_TRAILER_SIZE;
    }
    cfg->samples_per_batch = (uint16_t)(avail / cfg->record_bytes);
    if (cfg->samples_per_batch == 0U) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return E528H_STREAM_START_RSP_SIZE;
    }

    cfg->port_acquired = (flags & E528H_STREAM_FLAG_SYNTHETIC) == 0U;
    if (!e528h_dap_session_is_current(session) ||
        (session.sink == E528H_STREAM_SINK_UART && !e528h_dap_bin_stream_available())) {
        rsp[1] = STREAM_STATUS_BUSY;
        return E528H_STREAM_START_RSP_SIZE;
    }
    if (!finish_stream_locked() &&
        (!cfg->port_acquired || !e528h_dap_higher_priority(session.sink, g_stream_rt.cfg.transport.sink) ||
         !e528h_dap_higher_priority(session.sink, e528h_dap_port_owner()) || !stop_stream_locked(true))) {
        rsp[1] = STREAM_STATUS_BUSY;
        return E528H_STREAM_START_RSP_SIZE;
    }
    if (cfg->port_acquired && !e528h_dap_acquire_port_for_stream(session)) {
        rsp[1] = STREAM_STATUS_BUSY;
        return E528H_STREAM_START_RSP_SIZE;
    }

    e528h_stream_calibrate_cycles_per_us();
    e528h_stream_compile_read_plan(cfg);

    if (auto_max_rate) {
        sample_rate_hz = e528h_stream_compute_auto_rate_hz(
            session.sink, e528h_dap_bin_get_baudrate(), cfg->record_bytes, cfg->bus_val_count, cfg->single_mem_fast,
            sample_rate_hz);
        cfg->sample_rate_hz = sample_rate_hz;
    }

    uint32_t dpidr = 0U;
    if (!e528h_stream_swd_prepare_target(cfg, &dpidr)) {
        e528h_dap_led_note_error();
        return fail_stream_start(cfg, rsp, STREAM_STATUS_SWD_FAIL);
    }
    cfg->dpidr = dpidr;

    uint32_t timer_clk = timer_porting_clock_value_get();
    if (timer_clk == 0U) {
        timer_clk = 24000000U;
    }
    uint32_t load_ticks = (uint32_t)(((uint64_t)timer_clk + (uint64_t)(sample_rate_hz / 2U)) / (uint64_t)sample_rate_hz);
    if (load_ticks < 24U) {
        load_ticks = 24U;
    }
    cfg->timer_clock_hz = timer_clk;
    cfg->timer_load_ticks = load_ticks;

    if (!e528h_stream_hw_timer2_start(load_ticks)) {
        e528h_dap_led_note_error();
        return fail_stream_start(cfg, rsp, STREAM_STATUS_TIMER_FAIL);
    }
    e528h_dap_led_clear_error();

    g_next_session_id++;
    if (g_next_session_id == 0U) {
        g_next_session_id = 1U;
    }
    cfg->session_id = g_next_session_id;
    cfg->generation = ++g_next_generation;

    if (session.sink == E528H_STREAM_SINK_UART) {
        e528h_dap_bin_reset_stream_tx();
    }

    (void)memset(&g_stream_rt.stats, 0, sizeof(g_stream_rt.stats));
    g_stream_rt.stats.last_err_var_idx = 0xFFU;
    g_stream_rt.cfg = *cfg;

    unsigned int irq = osal_irq_lock();
    if (!e528h_dap_session_is_current(session)) {
        e528h_stream_hw_timer2_stop();
        osal_irq_restore(irq);
        return fail_stream_start(cfg, rsp, STREAM_STATUS_BUSY);
    }
    e528h_stream_tx_queue_reset(&g_stream_rt.tx_q, cfg->generation);
    g_stream_rt.tick_pending = 0U;
    g_stream_rt.tick_sem_signaled = false;
    g_stream_rt.tick_poll_active = false;
    g_stream_rt.last_keepalive_us = uapi_tcxo_get_us();
    e528h_stream_mem_op_init(&g_stream_rt.mem_op);
    g_stream_rt.session_active = true;
    g_stream_rt.running = true;
    osal_irq_restore(irq);

    if (session.sink == E528H_STREAM_SINK_WIFI) {
        e528h_dap_wifi_set_stream_active(true);
    }
    osal_sem_up(&g_stream_rt.tick_sem);

    uint16_t batch_payload_bytes = (uint16_t)(E528H_STREAM_BATCH_HDR_SIZE +
                                              (uint16_t)(cfg->samples_per_batch * cfg->record_bytes));
    uint32_t actual_rate_mhz = (uint32_t)(((uint64_t)timer_clk * 1000ULL + (uint64_t)(load_ticks / 2U)) /
                                          (uint64_t)load_ticks);

    rsp[0] = STREAM_SUBCMD_START;
    rsp[1] = STREAM_STATUS_OK;
    rsp[2] = cfg->record_bytes;
    rsp[3] = 0U;
    e528h_stream_wr_u16_le(rsp + 4U, cfg->samples_per_batch);
    e528h_stream_wr_u16_le(rsp + 6U, batch_payload_bytes);
    e528h_stream_wr_u16_le(rsp + 8U, cfg->session_id);
    e528h_stream_wr_u16_le(rsp + 10U, 0U);
    e528h_stream_wr_u32_le(rsp + 12U, dpidr);
    e528h_stream_wr_u32_le(rsp + 16U, timer_clk);
    e528h_stream_wr_u32_le(rsp + 20U, load_ticks);
    e528h_stream_wr_u32_le(rsp + 24U, actual_rate_mhz);
    e528h_stream_wr_u32_le(rsp + 28U, cfg->single_mem_fast ? cfg->single_mem_csw : cfg->csw_base);
    return E528H_STREAM_START_RSP_SIZE;
}

static uint16_t handle_mem_op_locked(const uint8_t *req, uint16_t req_len,
                                     uint8_t rsp[DAP_PACKET_SIZE], e528h_dap_session_t session)
{
    (void)memset(rsp, 0, E528H_STREAM_MEM_OP_RSP_SIZE);
    rsp[0] = STREAM_SUBCMD_MEM_OP;
    if (req_len < E528H_STREAM_MEM_OP_REQ_SIZE) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return E528H_STREAM_MEM_OP_RSP_SIZE;
    }
    uint8_t op = req[1];
    uint8_t size = req[2];
    uint8_t ap_index = req[3];
    uint32_t addr = e528h_stream_rd_u32_le(req + 4U);
    uint32_t value = e528h_stream_rd_u32_le(req + 8U);
    rsp[2] = size;
    e528h_stream_wr_u32_le(rsp + 4U, addr);
    if ((op != E528H_STREAM_MEM_OP_READ && op != E528H_STREAM_MEM_OP_WRITE) ||
        (size != 1U && size != 2U && size != 4U) ||
        (size == 2U && (addr & 1U) != 0U) ||
        (size == 4U && (addr & 3U) != 0U)) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return E528H_STREAM_MEM_OP_RSP_SIZE;
    }
    if (!g_stream_rt.running || !g_stream_rt.session_active ||
        !e528h_dap_same_session(g_stream_rt.cfg.transport, session)) {
        rsp[1] = STREAM_STATUS_BUSY;
        return E528H_STREAM_MEM_OP_RSP_SIZE;
    }
    if ((g_stream_rt.cfg.flags & E528H_STREAM_FLAG_SYNTHETIC) != 0U) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return E528H_STREAM_MEM_OP_RSP_SIZE;
    }

    while (osal_sem_down_timeout(&g_stream_rt.mem_op_done, 0U) == OSAL_SUCCESS) {
    }
    e528h_stream_mem_op_t req_op = {
        .op_id = 0U,
        .op = op,
        .size = size,
        .ap_index = ap_index,
        .ack = 0U,
        .addr = addr,
        .value = value,
        .ok = false,
    };
    uint32_t op_id = 0U;
    unsigned int irq = osal_irq_lock();
    bool submitted = e528h_stream_mem_op_submit(&g_stream_rt.mem_op, g_stream_rt.running, &req_op, &op_id);
    if (submitted) {
        g_stream_rt.last_keepalive_us = uapi_tcxo_get_us();
    }
    osal_irq_restore(irq);
    if (!submitted) {
        rsp[1] = STREAM_STATUS_BUSY;
        return E528H_STREAM_MEM_OP_RSP_SIZE;
    }

    osal_sem_up(&g_stream_rt.tick_sem);
    (void)osal_sem_down_timeout(&g_stream_rt.mem_op_done, E528H_STREAM_MEM_OP_TIMEOUT_MS);

    if (g_stream_rt.mem_op.state == E528H_MEM_OP_RUNNING) {
        uint64_t wait_deadline = uapi_tcxo_get_us() + 50000ULL;
        while (g_stream_rt.mem_op.state == E528H_MEM_OP_RUNNING && uapi_tcxo_get_us() < wait_deadline) {
            osal_msleep(1U);
        }
    }

    e528h_stream_mem_op_t res;
    (void)memset(&res, 0, sizeof(res));
    irq = osal_irq_lock();
    bool finished = e528h_stream_mem_op_collect(&g_stream_rt.mem_op, op_id, &res);
    osal_irq_restore(irq);

    if (!finished) {
        rsp[1] = STREAM_STATUS_STOP_TIMEOUT;
        return E528H_STREAM_MEM_OP_RSP_SIZE;
    }
    rsp[1] = res.ok ? STREAM_STATUS_OK : STREAM_STATUS_SWD_FAIL;
    rsp[3] = res.ack;
    e528h_stream_wr_u32_le(rsp + 8U, res.value);
    return E528H_STREAM_MEM_OP_RSP_SIZE;
}

static uint16_t build_mem_batch_err_rsp(uint8_t status, uint8_t rsp[DAP_PACKET_SIZE])
{
    rsp[0] = STREAM_SUBCMD_MEM_OP_BATCH;
    rsp[1] = status;
    rsp[2] = 0U;
    rsp[3] = 0U;
    return E528H_STREAM_MEM_BATCH_RSP_HDR_SIZE;
}

static uint16_t handle_mem_batch_locked(const uint8_t *req, uint16_t req_len,
                                        uint8_t rsp[DAP_PACKET_SIZE], e528h_dap_session_t session)
{
    e528h_stream_mem_batch_t *batch = &g_staged_batch;
    if (!e528h_stream_mem_batch_parse_req(req, req_len, batch)) {
        return build_mem_batch_err_rsp(STREAM_STATUS_PARAM_ERR, rsp);
    }
    if (!g_stream_rt.running || !g_stream_rt.session_active ||
        !e528h_dap_same_session(g_stream_rt.cfg.transport, session)) {
        return build_mem_batch_err_rsp(STREAM_STATUS_BUSY, rsp);
    }
    if ((g_stream_rt.cfg.flags & E528H_STREAM_FLAG_SYNTHETIC) != 0U) {
        return build_mem_batch_err_rsp(STREAM_STATUS_PARAM_ERR, rsp);
    }

    while (osal_sem_down_timeout(&g_stream_rt.mem_op_done, 0U) == OSAL_SUCCESS) {
    }
    uint32_t op_id = 0U;
    unsigned int irq = osal_irq_lock();
    bool submitted = e528h_stream_mem_batch_submit(&g_stream_rt.mem_op, g_stream_rt.running, batch, &op_id);
    if (submitted) {
        g_stream_rt.last_keepalive_us = uapi_tcxo_get_us();
    }
    osal_irq_restore(irq);
    if (!submitted) {
        return build_mem_batch_err_rsp(STREAM_STATUS_BUSY, rsp);
    }

    osal_sem_up(&g_stream_rt.tick_sem);
    (void)osal_sem_down_timeout(&g_stream_rt.mem_op_done, E528H_STREAM_MEM_BATCH_TIMEOUT_MS);

    if (g_stream_rt.mem_op.state == E528H_MEM_OP_RUNNING) {
        uint64_t wait_deadline = uapi_tcxo_get_us() + 50000ULL;
        while (g_stream_rt.mem_op.state == E528H_MEM_OP_RUNNING && uapi_tcxo_get_us() < wait_deadline) {
            osal_msleep(1U);
        }
    }

    irq = osal_irq_lock();
    bool finished = e528h_stream_mem_batch_collect(&g_stream_rt.mem_op, op_id, batch);
    osal_irq_restore(irq);

    if (!finished) {
        return build_mem_batch_err_rsp(STREAM_STATUS_STOP_TIMEOUT, rsp);
    }
    return e528h_stream_mem_batch_encode_rsp(batch, rsp);
}

uint16_t e528h_dap_stream_handle_ctrl(const uint8_t *req, uint16_t req_len,
                                      uint8_t rsp[DAP_PACKET_SIZE], e528h_dap_session_t session)
{
    if (req == NULL || req_len == 0U || rsp == NULL) {
        return 0U;
    }
    if (!g_stream_ready) {
        if (req[0] == STREAM_SUBCMD_START) {
            (void)memset(rsp, 0, E528H_STREAM_START_RSP_SIZE);
            rsp[0] = req[0];
            rsp[1] = STREAM_STATUS_UNAVAILABLE;
            return E528H_STREAM_START_RSP_SIZE;
        }
        if (req[0] == STREAM_SUBCMD_MEM_OP) {
            (void)memset(rsp, 0, E528H_STREAM_MEM_OP_RSP_SIZE);
            rsp[0] = req[0];
            rsp[1] = STREAM_STATUS_UNAVAILABLE;
            return E528H_STREAM_MEM_OP_RSP_SIZE;
        }
        if (req[0] == STREAM_SUBCMD_MEM_OP_BATCH) {
            return build_mem_batch_err_rsp(STREAM_STATUS_UNAVAILABLE, rsp);
        }
        return build_stats_rsp(req[0], STREAM_STATUS_UNAVAILABLE, rsp);
    }
    (void)osal_mutex_lock(&g_stream_ctrl_mutex);
    uint16_t rsp_len;
    switch (req[0]) {
        case STREAM_SUBCMD_START:
            rsp_len = handle_start_locked(req, req_len, rsp, session);
            break;
        case STREAM_SUBCMD_STOP: {
            uint8_t status = STREAM_STATUS_BUSY;
            if (!g_stream_rt.session_active || e528h_dap_same_session(g_stream_rt.cfg.transport, session)) {
                status = stop_stream_locked(false) ? STREAM_STATUS_OK : STREAM_STATUS_STOP_TIMEOUT;
            }
            rsp_len = build_stats_rsp(STREAM_SUBCMD_STOP, status, rsp);
            break;
        }
        case STREAM_SUBCMD_STATS:
            if (g_stream_rt.session_active && e528h_dap_same_session(g_stream_rt.cfg.transport, session)) {
                unsigned int irq = osal_irq_lock();
                g_stream_rt.last_keepalive_us = uapi_tcxo_get_us();
                osal_irq_restore(irq);
            }
            rsp_len = build_stats_rsp(STREAM_SUBCMD_STATS, STREAM_STATUS_OK, rsp);
            break;
        case STREAM_SUBCMD_MEM_OP:
            rsp_len = handle_mem_op_locked(req, req_len, rsp, session);
            break;
        case STREAM_SUBCMD_MEM_OP_BATCH:
            rsp_len = handle_mem_batch_locked(req, req_len, rsp, session);
            break;
        default:
            rsp[0] = req[0];
            rsp[1] = STREAM_STATUS_PARAM_ERR;
            rsp_len = 2U;
            break;
    }
    osal_mutex_unlock(&g_stream_ctrl_mutex);
    return rsp_len;
}

void e528h_dap_stream_request_stop(e528h_dap_session_t session)
{
    e528h_stream_sampler_request_stop_for_session(session, true, false);
}

void e528h_dap_stream_request_graceful_stop(e528h_dap_session_t session)
{
    e528h_stream_sampler_request_stop_for_session(session, false, true);
}

bool e528h_dap_stream_force_stop(e528h_dap_session_t session)
{
    if (!g_stream_ready) {
        return true;
    }
    (void)osal_mutex_lock(&g_stream_ctrl_mutex);
    bool stopped = !g_stream_rt.session_active || !e528h_dap_same_session(g_stream_rt.cfg.transport, session) ||
                   stop_stream_locked(true);
    osal_mutex_unlock(&g_stream_ctrl_mutex);
    return stopped;
}

bool e528h_dap_stream_busy(void)
{
    if (!g_stream_ready) {
        return false;
    }
    if (!osal_mutex_trylock(&g_stream_ctrl_mutex)) {
        return true;
    }
    bool busy = g_stream_rt.session_active;
    osal_mutex_unlock(&g_stream_ctrl_mutex);
    return busy;
}

void e528h_dap_stream_force_stop_all(void)
{
    if (!g_stream_ready) {
        return;
    }
    (void)osal_mutex_lock(&g_stream_ctrl_mutex);
    if (g_stream_rt.session_active) {
        (void)stop_stream_locked(true);
    }
    osal_mutex_unlock(&g_stream_ctrl_mutex);
}

bool e528h_dap_stream_is_ready(void)
{
    return g_stream_ready;
}

bool e528h_dap_stream_session_active(e528h_dap_session_t session)
{
    unsigned int irq = osal_irq_lock();
    bool active = g_stream_rt.session_active && e528h_dap_same_session(g_stream_rt.cfg.transport, session);
    osal_irq_restore(irq);
    return active;
}

e528h_stream_sink_t e528h_dap_stream_running_sink(void)
{
    unsigned int irq = osal_irq_lock();
    e528h_stream_sink_t sink = g_stream_rt.running ? g_stream_rt.cfg.transport.sink : E528H_DAP_NONE;
    osal_irq_restore(irq);
    return sink;
}

void e528h_dap_stream_start_tasks(void)
{
    e528h_stream_sampler_init_runtime();
    if (osal_mutex_init(&g_stream_ctrl_mutex) != OSAL_SUCCESS) {
        return;
    }
    if (osal_sem_init(&g_stream_rt.tick_sem, 0) != OSAL_SUCCESS) {
        osal_mutex_destroy(&g_stream_ctrl_mutex);
        return;
    }
    if (osal_sem_init(&g_stream_rt.tx_sem, 0) != OSAL_SUCCESS) {
        osal_sem_destroy(&g_stream_rt.tick_sem);
        osal_mutex_destroy(&g_stream_ctrl_mutex);
        return;
    }
    if (osal_sem_init(&g_stream_rt.mem_op_done, 0) != OSAL_SUCCESS) {
        osal_sem_destroy(&g_stream_rt.tx_sem);
        osal_sem_destroy(&g_stream_rt.tick_sem);
        osal_mutex_destroy(&g_stream_ctrl_mutex);
        return;
    }

    osal_kthread_lock();
    osal_task *samp_task = osal_kthread_create(e528h_stream_sampler_task, NULL, "E528hSamp", 0x1000);
    osal_task *tx_task = osal_kthread_create(stream_tx_task, NULL, "E528hStrmTx", 0x1400);
    if (samp_task != NULL && tx_task != NULL) {
        osal_kthread_set_priority(samp_task, 10);
        /* UART streaming shares this sender with SLE and requires the existing
         * priority to keep its high-speed frame cadence. SLE backpressure is
         * handled by its credit wait and stream interval policy. */
        osal_kthread_set_priority(tx_task, 11);
        g_stream_ready = true;
        osal_kfree(samp_task);
        osal_kfree(tx_task);
    } else {
        if (samp_task != NULL) {
            osal_kthread_destroy(samp_task, 0U);
        }
        if (tx_task != NULL) {
            osal_kthread_destroy(tx_task, 0U);
        }
        osal_sem_destroy(&g_stream_rt.mem_op_done);
        osal_sem_destroy(&g_stream_rt.tx_sem);
        osal_sem_destroy(&g_stream_rt.tick_sem);
        osal_mutex_destroy(&g_stream_ctrl_mutex);
        osal_printk("E528H STREAM: could not start sampler and sender\r\n");
    }
    osal_kthread_unlock();
}
