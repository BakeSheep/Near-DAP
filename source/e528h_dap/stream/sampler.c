/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O2")
#endif

#include "stream/sampler.h"
#include <string.h>
#include "arch_encoding.h"
#include "board/resources.h"
#include "chip_core_irq.h"
#include "DAP.h"
#include "e528h_dap_transport.h"
#include "platform_core.h"
#include "tcxo.h"
#include "timer.h"
#include "stream/read_plan.h"
#include "stream/swd_wait.h"

_Static_assert(E528H_BOARD_TIMER_SAMPLER_INDEX == 2U, "Stream sampler must own TIMER_2");

#if defined(__GNUC__)
#define STREAM_ITCM_FUNC __attribute__((section(".patch.text.on.itcm"), noinline))
#define STREAM_HOT_FUNC __attribute__((section(".patch.text.on.sram")))
#else
#define STREAM_ITCM_FUNC
#define STREAM_HOT_FUNC
#endif

/* Hardware TIMER_2 registers (V150 timer block, dedicated to autonomous sampler) */
#define TIMER2_REG_LOAD_COUNT0 ((volatile uint32_t *)(uintptr_t)(TIMER_2_BASE_ADDR + 0x00U))
#define TIMER2_REG_CONTROL ((volatile uint32_t *)(uintptr_t)(TIMER_2_BASE_ADDR + 0x10U))
#define TIMER2_REG_EOI ((volatile uint32_t *)(uintptr_t)(TIMER_2_BASE_ADDR + 0x14U))
#define TIMER2_CTRL_STOP 0x00U
#define TIMER2_CTRL_PERIODIC_EN 0x03U /* enable=1, mode=1 (PERIODIC), int_mask=0 */
#define TIMER2_IRQ_PRIO 2U

/* ADIv5 SWD transfer request constants */
#define SWD_REQ_DP_IDCODE_RD (DP_IDCODE | DAP_TRANSFER_RnW)
#define SWD_REQ_DP_ABORT_WR (DP_ABORT)
#define SWD_REQ_DP_CTRL_WR (DP_CTRL_STAT)
#define SWD_REQ_DP_CTRL_RD (DP_CTRL_STAT | DAP_TRANSFER_RnW)
#define SWD_REQ_DP_SELECT_WR (DP_SELECT)
#define SWD_REQ_DP_RDBUFF_RD (DP_RDBUFF | DAP_TRANSFER_RnW)

#define SWD_REQ_AP_CSW_WR (0x00U | DAP_TRANSFER_APnDP)
#define SWD_REQ_AP_TAR_WR (0x04U | DAP_TRANSFER_APnDP)
#define SWD_REQ_AP_DRW_WR (0x0CU | DAP_TRANSFER_APnDP)
#define SWD_REQ_AP_DRW_RD (0x0CU | DAP_TRANSFER_APnDP | DAP_TRANSFER_RnW)

e528h_stream_runtime_t g_stream_rt;

static bool g_timer2_irq_registered;
static osal_semaphore g_sampler_yield_sem;
static bool g_sampler_yield_sem_ready;
static timer_handle_t g_sampler_yield_timer;
static bool g_sampler_yield_timer_ready;
static volatile bool g_sampler_yield_armed;
static uint32_t g_sample_vals[E528H_STREAM_MAX_VARS];
static e528h_stream_mem_batch_t g_sampler_batch;
static bool g_swd_tar_dirty;
static uint32_t g_swd_last_csw;

typedef struct {
    uint8_t *build_buf;
    uint32_t frame_seq;
    uint32_t first_idx;
    uint64_t base_ts_us;
    uint64_t prev_ts_us;
    uint16_t count_in_batch;
    uint16_t write_pos;
    uint8_t base_batch_flags;
    uint8_t batch_flags;
} stream_batch_state_t;

static void sampler_yield_timer_cb(uintptr_t data)
{
    (void)data;
    g_sampler_yield_armed = false;
    if (g_sampler_yield_sem_ready) {
        osal_sem_up(&g_sampler_yield_sem);
    }
}

static void sampler_yield_wake(void)
{
    if (g_sampler_yield_timer_ready && g_sampler_yield_armed) {
        (void)uapi_timer_stop(g_sampler_yield_timer);
        g_sampler_yield_armed = false;
    }
    if (g_sampler_yield_sem_ready) {
        osal_sem_up(&g_sampler_yield_sem);
    }
}

/* Sub-millisecond cooperative yield backed by TIMER_INDEX_1 so E528hSamp (prio 10) gives
 * E528hStrmTx (11) / bt_sdk (12) / control tasks a bounded microsecond slice instead of
 * sleeping 10-20 ms on osal_msleep(1U) under LiteOS 100 Hz tick. */
static void sampler_yield_us(uint32_t delay_us)
{
    if (!g_sampler_yield_sem_ready || !g_sampler_yield_timer_ready) {
        osal_msleep(1U);
        return;
    }
    while (osal_sem_down_timeout(&g_sampler_yield_sem, 0U) == OSAL_SUCCESS) {
    }
    g_sampler_yield_armed = true;
    if (uapi_timer_start(g_sampler_yield_timer, delay_us, sampler_yield_timer_cb, 0U) == ERRCODE_SUCC) {
        (void)osal_sem_down_timeout(&g_sampler_yield_sem, 5U);
        if (g_sampler_yield_armed) {
            (void)uapi_timer_stop(g_sampler_yield_timer);
            g_sampler_yield_armed = false;
        }
    } else {
        g_sampler_yield_armed = false;
        osal_msleep(1U);
    }
}

void e528h_stream_sampler_init_runtime(void)
{
    g_stream_rt.cycles_per_us = E528H_STREAM_DEFAULT_CPU_MHZ;
    g_stream_rt.us_mul = (uint32_t)((1ULL << 32U) / E528H_STREAM_DEFAULT_CPU_MHZ);
    g_stream_rt.cycles_calibrated = false;
    g_stream_rt.stats.last_err_var_idx = 0xFFU;
    e528h_stream_mem_op_init(&g_stream_rt.mem_op);
    if (!g_sampler_yield_sem_ready && osal_sem_init(&g_sampler_yield_sem, 0) == OSAL_SUCCESS) {
        g_sampler_yield_sem_ready = true;
    }
    if (!g_sampler_yield_timer_ready &&
        uapi_timer_create(E528H_BOARD_TIMER_SOFT_INDEX, &g_sampler_yield_timer) == ERRCODE_SUCC) {
        g_sampler_yield_timer_ready = true;
    }
}

void e528h_stream_calibrate_cycles_per_us(void)
{
    if (g_stream_rt.cycles_calibrated) {
        return;
    }
    /* Take (tcxo, rdcycle) in the same order under brief IRQ lock at both ends so TCXO call latency cancels out. */
    unsigned int irq = osal_irq_lock();
    uint64_t t0 = uapi_tcxo_get_us();
    uint32_t c0 = (uint32_t)rdcycle();
    osal_irq_restore(irq);

    uapi_tcxo_delay_us(2000U);

    irq = osal_irq_lock();
    uint64_t t1 = uapi_tcxo_get_us();
    uint32_t c1 = (uint32_t)rdcycle();
    osal_irq_restore(irq);

    uint32_t elapsed_cyc = c1 - c0;
    uint32_t elapsed_us = (uint32_t)(t1 - t0);
    if (elapsed_us >= 1500U) {
        uint32_t mhz = (elapsed_cyc + (elapsed_us / 2U)) / elapsed_us;
        if (mhz >= 40U && mhz <= 480U) {
            g_stream_rt.cycles_per_us = mhz;
            g_stream_rt.us_mul = (uint32_t)(((1ULL << 32U) + (mhz / 2U)) / mhz);
            g_stream_rt.cycles_calibrated = true;
        }
    }
}

static inline uint32_t cycles_to_us_fast(uint32_t cycles)
{
    return (uint32_t)(((uint64_t)cycles * (uint64_t)g_stream_rt.us_mul) >> 32U);
}

STREAM_ITCM_FUNC static int stream_timer2_isr(int irq_num, void *arg)
{
    (void)irq_num;
    (void)arg;
    *TIMER2_REG_EOI = 1U;
    osal_irq_clear(TIMER_2_IRQN);
    if (!g_stream_rt.running) {
        return 0;
    }
    g_stream_rt.tick_pending = g_stream_rt.tick_pending + 1U;
    if (!g_stream_rt.tick_poll_active && !g_stream_rt.tick_sem_signaled) {
        g_stream_rt.tick_sem_signaled = true;
        osal_sem_up(&g_stream_rt.tick_sem);
    }
    return 0;
}

void e528h_stream_hw_timer2_stop(void)
{
    *TIMER2_REG_CONTROL = TIMER2_CTRL_STOP;
    *TIMER2_REG_EOI = 1U;
    osal_irq_disable(TIMER_2_IRQN);
    osal_irq_clear(TIMER_2_IRQN);
}

bool e528h_stream_hw_timer2_start(uint32_t load_ticks)
{
    if (load_ticks < 24U) {
        return false;
    }
    if (!g_timer2_irq_registered) {
        osal_irq_disable(TIMER_2_IRQN);
        if (osal_irq_request(TIMER_2_IRQN, (osal_irq_handler)stream_timer2_isr, NULL, NULL, NULL) != OSAL_SUCCESS) {
            return false;
        }
        (void)osal_irq_set_priority(TIMER_2_IRQN, TIMER2_IRQ_PRIO);
        g_timer2_irq_registered = true;
    }
    *TIMER2_REG_CONTROL = TIMER2_CTRL_STOP;
    *TIMER2_REG_EOI = 1U;
    osal_irq_clear(TIMER_2_IRQN);
    *TIMER2_REG_LOAD_COUNT0 = load_ticks;
    osal_irq_enable(TIMER_2_IRQN);
    *TIMER2_REG_CONTROL = TIMER2_CTRL_PERIODIC_EN;
    return true;
}

static void stop_hw_cb(void *ctx)
{
    (void)ctx;
    e528h_stream_hw_timer2_stop();
}

static void notify_transport_stop_cb(e528h_stream_sink_t sink, bool abort, void *ctx)
{
    (void)ctx;
    if (sink == E528H_STREAM_SINK_WIFI) {
        e528h_dap_wifi_set_stream_active(false);
    }
    if (abort && sink == E528H_STREAM_SINK_UART) {
        e528h_dap_bin_abort_stream_tx();
    }
}

void e528h_stream_sampler_stop(bool abort)
{
    e528h_stream_stop_and_notify(&g_stream_rt.running, &g_stream_rt.tick_poll_active, &g_stream_rt.tick_pending,
                                 &g_stream_rt.tx_q, g_stream_rt.cfg.transport.sink, abort, stop_hw_cb,
                                 notify_transport_stop_cb, NULL, &g_stream_rt.tick_sem, &g_stream_rt.tx_sem);
    sampler_yield_wake();
}

void e528h_stream_sampler_request_stop_for_session(e528h_dap_session_t session, bool abort, bool require_running)
{
    bool should_notify = false;
    e528h_stream_sink_t sink = E528H_DAP_NONE;

    unsigned int irq = osal_irq_lock();
    if (g_stream_rt.session_active && (!require_running || g_stream_rt.running) &&
        e528h_dap_same_session(g_stream_rt.cfg.transport, session)) {
        e528h_stream_hw_timer2_stop();
        g_stream_rt.running = false;
        g_stream_rt.tick_poll_active = false;
        g_stream_rt.tick_pending = 0U;
        if (abort) {
            g_stream_rt.tx_q.abort = true;
        }
        sink = g_stream_rt.cfg.transport.sink;
        should_notify = true;
    }
    osal_irq_restore(irq);

    /* Never invoke transport aborts or osal_sem_up while IRQ lock is held (FW-H1). */
    if (should_notify) {
        notify_transport_stop_cb(sink, abort, NULL);
        osal_sem_up(&g_stream_rt.tick_sem);
        e528h_stream_tx_signal(&g_stream_rt.tx_q, &g_stream_rt.tx_sem);
        sampler_yield_wake();
    }
}

STREAM_HOT_FUNC static uint8_t swd_xfer_retry(uint32_t request, uint32_t *data, bool check_running)
{
    uint8_t ack = SWD_Transfer(request, data);
    if (ack != DAP_TRANSFER_WAIT) {
        return ack;
    }
    return e528h_stream_retry_wait(request, data, check_running ? &g_stream_rt.running : NULL);
}

static bool swd_apply_clock(uint32_t swd_clock_hz)
{
    if (swd_clock_hz == 0U) {
        return true;
    }
    uint8_t req[5];
    uint8_t rsp[4];
    req[0] = ID_DAP_SWJ_Clock;
    e528h_stream_wr_u32_le(req + 1U, swd_clock_hz);
    uint32_t res = DAP_ProcessCommand(req, rsp);
    return (res & 0xFFFFU) >= 2U && rsp[0] == ID_DAP_SWJ_Clock && rsp[1] == DAP_OK;
}

bool e528h_stream_swd_prepare_target(const e528h_stream_cfg_t *cfg, uint32_t *dpidr_out)
{
    static const uint8_t k_line_reset[7] = { 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU };
    static const uint8_t k_jtag_to_swd[2] = { 0x9EU, 0xE7U };
    static const uint8_t k_idle_zero[1] = { 0x00U };

    *dpidr_out = 0U;
    if ((cfg->flags & E528H_STREAM_FLAG_SYNTHETIC) != 0U) {
        return true;
    }

    if ((cfg->flags & E528H_STREAM_FLAG_AUTO_ATTACH) != 0U || DAP_Data.debug_port != DAP_PORT_SWD) {
        DAP_Data.debug_port = DAP_PORT_SWD;
        DAP_Data.swd_conf.turnaround = 1U;
        DAP_Data.swd_conf.data_phase = 0U;
        if (DAP_Data.transfer.idle_cycles < 2U) {
            DAP_Data.transfer.idle_cycles = 2U;
        }
        if (DAP_Data.transfer.retry_count < 100U) {
            DAP_Data.transfer.retry_count = 100U;
        }
        PORT_SWD_SETUP();
    } else if (DAP_Data.transfer.idle_cycles < 2U) {
        DAP_Data.transfer.idle_cycles = 2U;
    }

    if (!swd_apply_clock(cfg->swd_clock_hz)) {
        return false;
    }

    bool during_stream = g_stream_rt.running;
    if ((cfg->flags & E528H_STREAM_FLAG_AUTO_ATTACH) != 0U) {
        SWJ_Sequence(56U, k_line_reset);
        SWJ_Sequence(16U, k_jtag_to_swd);
        SWJ_Sequence(56U, k_line_reset);
        SWJ_Sequence(8U, k_idle_zero);

        uint32_t dpidr = 0U;
        if (swd_xfer_retry(SWD_REQ_DP_IDCODE_RD, &dpidr, during_stream) != DAP_TRANSFER_OK ||
            dpidr == 0U || dpidr == 0xFFFFFFFFU) {
            return false;
        }
        *dpidr_out = dpidr;

        uint32_t abort_val = 0x1EU;
        if (swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val, during_stream) != DAP_TRANSFER_OK) {
            return false;
        }

        uint32_t ctrl_req = 0x50000000U; /* CSYSPWRUPREQ | CDBGPWRUPREQ */
        if (swd_xfer_retry(SWD_REQ_DP_CTRL_WR, &ctrl_req, during_stream) != DAP_TRANSFER_OK) {
            return false;
        }
        uint64_t deadline = uapi_tcxo_get_us() + 20000ULL;
        bool powered = false;
        while (uapi_tcxo_get_us() < deadline) {
            /* Abort target power-up poll immediately if stopped or session disconnected (FW-H10). */
            if ((during_stream && !g_stream_rt.running) || !e528h_dap_session_is_current(cfg->transport)) {
                return false;
            }
            uint32_t stat = 0U;
            if (swd_xfer_retry(SWD_REQ_DP_CTRL_RD, &stat, during_stream) == DAP_TRANSFER_OK &&
                (stat & 0xA0000000U) == 0xA0000000U) {
                powered = true;
                break;
            }
            uapi_tcxo_delay_us(100U);
        }
        if (!powered) {
            return false;
        }
    } else {
        uint32_t dpidr = 0U;
        if (swd_xfer_retry(SWD_REQ_DP_IDCODE_RD, &dpidr, during_stream) == DAP_TRANSFER_OK) {
            *dpidr_out = dpidr;
        }
        uint32_t abort_val = 0x1EU;
        (void)swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val, during_stream);
    }

    uint32_t select_val = ((uint32_t)cfg->ap_index << 24U);
    if (swd_xfer_retry(SWD_REQ_DP_SELECT_WR, &select_val, during_stream) != DAP_TRANSFER_OK) {
        return false;
    }

    g_swd_last_csw = UINT32_MAX;
    g_swd_tar_dirty = true;

    if (cfg->single_mem_fast) {
        uint32_t csw = cfg->single_mem_csw;
        uint32_t addr = cfg->single_mem_addr;
        if (swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw, during_stream) != DAP_TRANSFER_OK ||
            swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr, during_stream) != DAP_TRANSFER_OK) {
            return false;
        }
        g_swd_last_csw = csw;
        g_swd_tar_dirty = false;
    } else if (cfg->run_count > 0U && !cfg->runs[0].is_dp_reg) {
        uint32_t csw = cfg->runs[0].csw;
        if (swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw, during_stream) != DAP_TRANSFER_OK) {
            return false;
        }
        g_swd_last_csw = csw;
    }

    return true;
}

static void swd_recover_protocol_error(bool check_running)
{
    static const uint8_t k_line_reset[7] = { 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU };
    static const uint8_t k_idle_zero[1] = { 0x00U };

    SWJ_Sequence(56U, k_line_reset);
    SWJ_Sequence(8U, k_idle_zero);

    uint32_t dpidr = 0U;
    (void)swd_xfer_retry(SWD_REQ_DP_IDCODE_RD, &dpidr, check_running);
    uint32_t abort_val = 0x1EU;
    (void)swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val, check_running);
    uint32_t sel = ((uint32_t)g_stream_rt.cfg.ap_index << 24U);
    (void)swd_xfer_retry(SWD_REQ_DP_SELECT_WR, &sel, check_running);
}

STREAM_HOT_FUNC static void swd_handle_error_cleanup(void)
{
    uint32_t abort_val = 0x1EU;
    if (swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val, true) != DAP_TRANSFER_OK) {
        swd_recover_protocol_error(true);
    }
    g_swd_last_csw = UINT32_MAX;
    g_swd_tar_dirty = true;
}

STREAM_HOT_FUNC static bool single_swd_ensure_tar(const e528h_stream_cfg_t *cfg, uint8_t *err_ack_out)
{
    if (!g_swd_tar_dirty) {
        return true;
    }
    uint32_t csw = cfg->single_mem_csw;
    uint32_t addr = cfg->single_mem_addr;
    uint8_t ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw, true);
    if (ack != DAP_TRANSFER_OK) {
        if (err_ack_out != NULL) {
            *err_ack_out = ack;
        }
        swd_handle_error_cleanup();
        return false;
    }
    ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr, true);
    if (ack != DAP_TRANSFER_OK) {
        if (err_ack_out != NULL) {
            *err_ack_out = ack;
        }
        swd_handle_error_cleanup();
        return false;
    }
    g_swd_last_csw = csw;
    g_swd_tar_dirty = false;
    return true;
}

STREAM_HOT_FUNC static bool single_swd_prime(const e528h_stream_cfg_t *cfg, uint8_t *err_ack_out)
{
    if (!single_swd_ensure_tar(cfg, err_ack_out)) {
        return false;
    }
    uint8_t ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL, true);
    if (ack != DAP_TRANSFER_OK) {
        if (err_ack_out != NULL) {
            *err_ack_out = ack;
        }
        swd_handle_error_cleanup();
        return false;
    }
    return true;
}

STREAM_HOT_FUNC static bool single_swd_step(const e528h_stream_cfg_t *cfg, uint32_t *val_out, uint8_t *err_ack_out)
{
    uint32_t raw = 0U;
    uint8_t ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, &raw, true);
    if (ack != DAP_TRANSFER_OK) {
        if (err_ack_out != NULL) {
            *err_ack_out = ack;
        }
        swd_handle_error_cleanup();
        return false;
    }
    *val_out = raw >> cfg->single_mem_shift;
    return true;
}

STREAM_HOT_FUNC static bool single_swd_flush(const e528h_stream_cfg_t *cfg, uint32_t *val_out, uint8_t *err_ack_out)
{
    uint32_t raw = 0U;
    uint8_t ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &raw, false);
    if (ack != DAP_TRANSFER_OK) {
        if (err_ack_out != NULL) {
            *err_ack_out = ack;
        }
        swd_handle_error_cleanup();
        return false;
    }
    *val_out = raw >> cfg->single_mem_shift;
    return true;
}

STREAM_HOT_FUNC static bool sample_once_swd(const e528h_stream_cfg_t *cfg, uint32_t out_vals[E528H_STREAM_MAX_VARS],
                                            uint8_t *err_var_idx_out, uint8_t *err_ack_out)
{
    uint8_t ack = DAP_TRANSFER_OK;
    uint8_t err_idx = 0U;

    if (cfg->single_mem_fast) {
        if (!single_swd_ensure_tar(cfg, err_ack_out)) {
            if (err_var_idx_out != NULL) {
                *err_var_idx_out = 0U;
            }
            return false;
        }
        uint32_t raw = 0U;
        ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL, true);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &raw, true);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        out_vals[0] = raw >> cfg->single_mem_shift;
        return true;
    }

    for (uint8_t r = 0U; r < cfg->run_count; r++) {
        const e528h_stream_read_run_t *run = &cfg->runs[r];
        uint8_t base_slot = run->bus_offset;
        err_idx = cfg->bus_first_var[base_slot];
        if (run->is_dp_reg) {
            uint32_t req = (run->base_addr & 0x0CU) | DAP_TRANSFER_RnW;
            uint32_t raw = 0U;
            ack = swd_xfer_retry(req, &raw, true);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            out_vals[base_slot] = raw;
            continue;
        }

        if (run->csw != g_swd_last_csw) {
            uint32_t csw = run->csw;
            ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw, true);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            g_swd_last_csw = csw;
        }
        uint32_t addr = run->base_addr;
        ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr, true);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL, true);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        for (uint8_t j = 1U; j < run->count; j++) {
            uint8_t slot = (uint8_t)(base_slot + j - 1U);
            err_idx = cfg->bus_first_var[slot];
            uint32_t raw = 0U;
            ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, &raw, true);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            out_vals[slot] = raw;
        }
        uint8_t last_slot = (uint8_t)(base_slot + run->count - 1U);
        err_idx = cfg->bus_first_var[last_slot];
        uint32_t last_raw = 0U;
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &last_raw, true);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        out_vals[last_slot] = last_raw;
    }
    return true;

swd_err:
    if (err_var_idx_out != NULL) {
        *err_var_idx_out = err_idx;
    }
    if (err_ack_out != NULL) {
        *err_ack_out = ack;
    }
    swd_handle_error_cleanup();
    return false;
}

static inline uint32_t mask_mem_value(uint32_t value, uint8_t size)
{
    if (size == 1U) {
        return value & 0xFFU;
    }
    if (size == 2U) {
        return value & 0xFFFFU;
    }
    return value;
}

static bool swd_check_stickyerr(uint8_t *ack_out)
{
    uint32_t ctrl_stat = 0U;
    uint8_t ack = swd_xfer_retry(SWD_REQ_DP_CTRL_RD, &ctrl_stat, true);
    if (ack != DAP_TRANSFER_OK) {
        *ack_out = ack;
        return false;
    }
    if ((ctrl_stat & 0x20U) != 0U) {
        *ack_out = DAP_TRANSFER_FAULT;
        return false;
    }
    *ack_out = DAP_TRANSFER_OK;
    return true;
}

static void service_inline_mem_op(void)
{
    e528h_stream_mem_op_t op;
    unsigned int irq = osal_irq_lock();
    bool taken = e528h_stream_mem_op_take(&g_stream_rt.mem_op, &op);
    osal_irq_restore(irq);
    if (!taken) {
        return;
    }

    uint8_t ack = DAP_TRANSFER_OK;
    bool ok = false;
    bool switched_ap = (op.ap_index != g_stream_rt.cfg.ap_index);
    uint32_t shift = (op.addr & 3U) * 8U;
    uint32_t csw = (g_stream_rt.cfg.csw_base & ~0x3FU) | E528H_AP_CSW_ADDRINC_OFF | e528h_stream_csw_size_code(op.size);

    if (switched_ap) {
        uint32_t sel = ((uint32_t)op.ap_index << 24U);
        ack = swd_xfer_retry(SWD_REQ_DP_SELECT_WR, &sel, true);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        g_swd_last_csw = UINT32_MAX;
    }
    if (csw != g_swd_last_csw) {
        uint32_t csw_wr = csw;
        ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw_wr, true);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        g_swd_last_csw = csw;
    }
    {
        uint32_t addr = op.addr;
        ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr, true);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
    }
    if (op.op == E528H_STREAM_MEM_OP_WRITE) {
        uint32_t masked = mask_mem_value(op.value, op.size);
        uint32_t wval = masked << shift;
        ack = swd_xfer_retry(SWD_REQ_AP_DRW_WR, &wval, true);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        uint32_t dummy = 0U;
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &dummy, true);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        if (!swd_check_stickyerr(&ack)) {
            goto done;
        }
        op.value = masked;
        ok = true;
    } else {
        ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL, true);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        uint32_t raw = 0U;
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &raw, true);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        if (!swd_check_stickyerr(&ack)) {
            goto done;
        }
        op.value = mask_mem_value(raw >> shift, op.size);
        ok = true;
    }

done:
    if (!ok) {
        uint32_t abort_val = 0x1EU;
        bool protocol_err = (ack != DAP_TRANSFER_OK && ack != DAP_TRANSFER_FAULT && ack != DAP_TRANSFER_WAIT);
        if (protocol_err || swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val, false) != DAP_TRANSFER_OK) {
            swd_recover_protocol_error(false);
            switched_ap = false;
        }
        g_swd_last_csw = UINT32_MAX;
    }
    if (switched_ap) {
        uint32_t restore_sel = ((uint32_t)g_stream_rt.cfg.ap_index << 24U);
        (void)swd_xfer_retry(SWD_REQ_DP_SELECT_WR, &restore_sel, false);
        g_swd_last_csw = UINT32_MAX;
    }
    g_swd_tar_dirty = true;
    op.ack = ack;
    op.ok = ok;

    irq = osal_irq_lock();
    bool notify = e528h_stream_mem_op_complete(&g_stream_rt.mem_op, &op);
    osal_irq_restore(irq);
    if (notify) {
        osal_sem_up(&g_stream_rt.mem_op_done);
    }
}

static void service_inline_mem_batch(void)
{
    e528h_stream_mem_batch_t *batch = &g_sampler_batch;
    unsigned int irq = osal_irq_lock();
    bool taken = e528h_stream_mem_batch_take(&g_stream_rt.mem_op, batch);
    osal_irq_restore(irq);
    if (!taken) {
        return;
    }

    uint8_t ack = DAP_TRANSFER_OK;
    bool switched_ap = (batch->ap_index != g_stream_rt.cfg.ap_index);
    uint8_t i = 0U;
    batch->status = STREAM_STATUS_SWD_FAIL;
    batch->completed_count = 0U;
    batch->last_ack = 0U;

    if (switched_ap) {
        uint32_t sel = ((uint32_t)batch->ap_index << 24U);
        ack = swd_xfer_retry(SWD_REQ_DP_SELECT_WR, &sel, true);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        g_swd_last_csw = UINT32_MAX;
    }

    while (i < batch->count) {
        if (!g_stream_rt.running) {
            batch->status = STREAM_STATUS_BUSY;
            ack = 0U;
            goto done;
        }
        const e528h_stream_mem_batch_entry_t *entry = &batch->ops[i];
        if (entry->op == E528H_STREAM_MEM_OP_READ) {
            uint8_t run_len = 1U;
            uint32_t page = entry->addr & ~0x3FFU;
            while ((uint8_t)(i + run_len) < batch->count) {
                const e528h_stream_mem_batch_entry_t *next = &batch->ops[i + run_len];
                uint32_t expected_addr = entry->addr + (uint32_t)run_len * (uint32_t)entry->size;
                if (next->op != E528H_STREAM_MEM_OP_READ || next->size != entry->size ||
                    next->addr != expected_addr || (next->addr & ~0x3FFU) != page) {
                    break;
                }
                run_len++;
            }
            uint32_t csw = (g_stream_rt.cfg.csw_base & ~0x3FU) |
                           ((run_len > 1U) ? E528H_AP_CSW_ADDRINC_SINGLE : E528H_AP_CSW_ADDRINC_OFF) |
                           e528h_stream_csw_size_code(entry->size);
            if (csw != g_swd_last_csw) {
                uint32_t csw_wr = csw;
                ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw_wr, true);
                if (ack != DAP_TRANSFER_OK) {
                    goto done;
                }
                g_swd_last_csw = csw;
            }
            uint32_t addr = entry->addr;
            ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr, true);
            if (ack != DAP_TRANSFER_OK) {
                goto done;
            }
            ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL, true);
            if (ack != DAP_TRANSFER_OK) {
                goto done;
            }
            for (uint8_t j = 1U; j < run_len; j++) {
                uint32_t raw = 0U;
                ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, &raw, true);
                if (ack != DAP_TRANSFER_OK) {
                    goto done;
                }
                uint8_t idx = (uint8_t)(i + j - 1U);
                uint32_t shift = (batch->ops[idx].addr & 3U) * 8U;
                batch->values[idx] = mask_mem_value(raw >> shift, entry->size);
                batch->completed_count = (uint8_t)(idx + 1U);
            }
            uint8_t last_idx = (uint8_t)(i + run_len - 1U);
            uint32_t raw = 0U;
            ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &raw, true);
            if (ack != DAP_TRANSFER_OK) {
                goto done;
            }
            if (!swd_check_stickyerr(&ack)) {
                goto done;
            }
            uint32_t shift = (batch->ops[last_idx].addr & 3U) * 8U;
            batch->values[last_idx] = mask_mem_value(raw >> shift, entry->size);
            batch->completed_count = (uint8_t)(last_idx + 1U);
            i = (uint8_t)(i + run_len);
            continue;
        }

        uint32_t csw =
            (g_stream_rt.cfg.csw_base & ~0x3FU) | E528H_AP_CSW_ADDRINC_OFF | e528h_stream_csw_size_code(entry->size);
        if (csw != g_swd_last_csw) {
            uint32_t csw_wr = csw;
            ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw_wr, true);
            if (ack != DAP_TRANSFER_OK) {
                goto done;
            }
            g_swd_last_csw = csw;
        }
        uint32_t addr = entry->addr;
        ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr, true);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        uint32_t shift = (entry->addr & 3U) * 8U;
        if (entry->op == E528H_STREAM_MEM_OP_EXPECT) {
            ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL, true);
            if (ack != DAP_TRANSFER_OK) {
                goto done;
            }
            uint32_t raw = 0U;
            ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &raw, true);
            if (ack != DAP_TRANSFER_OK) {
                goto done;
            }
            if (!swd_check_stickyerr(&ack)) {
                goto done;
            }
            uint32_t val = mask_mem_value(raw >> shift, entry->size);
            batch->values[i] = val;
            batch->completed_count = (uint8_t)(i + 1U);
            if (val != mask_mem_value(entry->value, entry->size)) {
                batch->status = STREAM_STATUS_VALUE_MISMATCH;
                ack = DAP_TRANSFER_OK;
                goto done;
            }
        } else {
            uint32_t masked = mask_mem_value(entry->value, entry->size);
            uint32_t wval = masked << shift;
            ack = swd_xfer_retry(SWD_REQ_AP_DRW_WR, &wval, true);
            if (ack != DAP_TRANSFER_OK) {
                goto done;
            }
            uint32_t dummy = 0U;
            ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &dummy, true);
            if (ack != DAP_TRANSFER_OK) {
                goto done;
            }
            if (!swd_check_stickyerr(&ack)) {
                goto done;
            }
            batch->values[i] = masked;
            batch->completed_count = (uint8_t)(i + 1U);
        }
        i++;
    }

    batch->status = STREAM_STATUS_OK;
    ack = DAP_TRANSFER_OK;

done:
    if (batch->status == STREAM_STATUS_SWD_FAIL) {
        uint32_t abort_val = 0x1EU;
        bool protocol_err = (ack != DAP_TRANSFER_OK && ack != DAP_TRANSFER_FAULT && ack != DAP_TRANSFER_WAIT);
        if (protocol_err || swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val, false) != DAP_TRANSFER_OK) {
            swd_recover_protocol_error(false);
            switched_ap = false;
        }
        g_swd_last_csw = UINT32_MAX;
    }
    if (switched_ap) {
        uint32_t restore_sel = ((uint32_t)g_stream_rt.cfg.ap_index << 24U);
        (void)swd_xfer_retry(SWD_REQ_DP_SELECT_WR, &restore_sel, false);
        g_swd_last_csw = UINT32_MAX;
    }
    g_swd_tar_dirty = true;
    batch->last_ack = ack;

    irq = osal_irq_lock();
    bool notify = e528h_stream_mem_batch_complete(&g_stream_rt.mem_op, batch);
    osal_irq_restore(irq);
    if (notify) {
        osal_sem_up(&g_stream_rt.mem_op_done);
    }
}

static void service_inline_mem_request(void)
{
    if (g_stream_rt.mem_op.is_batch) {
        service_inline_mem_batch();
    } else {
        service_inline_mem_op();
    }
}

STREAM_HOT_FUNC static void append_sample_to_batch(uint8_t *dst, const e528h_stream_cfg_t *cfg, uint64_t ts_us,
                                                   uint64_t prev_ts_us, uint16_t count_in_batch,
                                                   const uint32_t vals[E528H_STREAM_MAX_VARS])
{
    uint8_t *p = dst;
    if ((cfg->flags & E528H_STREAM_FLAG_DELTA_TS) != 0U) {
        uint16_t dt = (count_in_batch == 0U) ? 0U : (uint16_t)(ts_us - prev_ts_us);
        e528h_stream_wr_u16_le(p, dt);
        p += 2U;
    } else {
        e528h_stream_wr_u32_le(p, (uint32_t)(ts_us & 0xFFFFFFFFULL));
        p += 4U;
    }
    for (uint8_t i = 0U; i < cfg->var_count; i++) {
        uint8_t slot = cfg->var_bus_slot[i];
        uint32_t v = (slot == 0xFFU) ? 0U : (vals[slot] >> cfg->var_bit_shift[i]);
        uint8_t sz = cfg->vars[i].size;
        if (sz == 4U) {
            e528h_stream_wr_u32_le(p, v);
            p += 4U;
        } else if (sz == 2U) {
            e528h_stream_wr_u16_le(p, (uint16_t)(v & 0xFFFFU));
            p += 2U;
        } else {
            *p++ = (uint8_t)(v & 0xFFU);
        }
    }
}

STREAM_HOT_FUNC static bool flush_batch_if_nonempty(stream_batch_state_t *bs, const e528h_stream_cfg_t *cfg,
                                                    uint8_t extra_flags)
{
    if (bs->count_in_batch == 0U) {
        return false;
    }
    if (e528h_stream_tx_queue_commit(&g_stream_rt.tx_q, cfg->session_id, bs->frame_seq++, bs->first_idx,
                                     bs->base_ts_us, bs->count_in_batch, cfg->record_bytes, cfg->var_count,
                                     (uint8_t)(bs->batch_flags | extra_flags), bs->write_pos, &g_stream_rt.stats)) {
        e528h_stream_tx_signal(&g_stream_rt.tx_q, &g_stream_rt.tx_sem);
    }
    bs->build_buf = e528h_stream_tx_queue_build_buf(&g_stream_rt.tx_q);
    bs->count_in_batch = 0U;
    bs->write_pos = E528H_STREAM_BATCH_HDR_SIZE;
    bs->batch_flags = bs->base_batch_flags;
    return true;
}

STREAM_HOT_FUNC static bool record_sample(stream_batch_state_t *bs, const e528h_stream_cfg_t *cfg, uint64_t ts_us,
                                          uint32_t dur_cyc, const uint32_t vals[E528H_STREAM_MAX_VARS])
{
    /* Protect 64-bit stats updates against RV32 torn reads in build_stats_rsp (FW-H3). */
    unsigned int irq = osal_irq_lock();
    uint64_t sample_idx = g_stream_rt.stats.samples_captured;
    if (sample_idx == 0ULL) {
        g_stream_rt.stats.start_ts_us = ts_us;
        g_stream_rt.stats.swd_read_cyc_min = dur_cyc;
        g_stream_rt.stats.swd_read_cyc_max = dur_cyc;
    } else {
        if (dur_cyc < g_stream_rt.stats.swd_read_cyc_min) {
            g_stream_rt.stats.swd_read_cyc_min = dur_cyc;
        }
        if (dur_cyc > g_stream_rt.stats.swd_read_cyc_max) {
            g_stream_rt.stats.swd_read_cyc_max = dur_cyc;
        }
    }
    g_stream_rt.stats.swd_read_cyc_sum += dur_cyc;
    g_stream_rt.stats.last_ts_us = ts_us;
    g_stream_rt.stats.samples_captured = sample_idx + 1ULL;
    osal_irq_restore(irq);

    /* If delta-us mode would overflow 16-bit delta, flush current batch first. */
    if (bs->count_in_batch > 0U && (cfg->flags & E528H_STREAM_FLAG_DELTA_TS) != 0U &&
        (ts_us - bs->prev_ts_us) > 65535ULL) {
        (void)flush_batch_if_nonempty(bs, cfg, 0U);
    }

    if (bs->count_in_batch == 0U) {
        bs->first_idx = (uint32_t)sample_idx;
        bs->base_ts_us = ts_us;
    }

    append_sample_to_batch(bs->build_buf + bs->write_pos, cfg, ts_us, bs->prev_ts_us, bs->count_in_batch, vals);
    bs->write_pos = (uint16_t)(bs->write_pos + cfg->record_bytes);
    bs->count_in_batch++;
    bs->prev_ts_us = ts_us;

    bool full = (bs->count_in_batch >= cfg->samples_per_batch);
    bool flush_due = (bs->count_in_batch > 0U) && ((ts_us - bs->base_ts_us) >= cfg->max_flush_us);
    if (full || flush_due) {
        (void)flush_batch_if_nonempty(bs, cfg, 0U);
        return true;
    }
    return false;
}

/* Synthetic stress streams do not perform an SWD transaction, so a short
 * SLE-stack scheduling stall can be caught up without losing the requested
 * sample cadence. Real SWD streams keep the overrun counter as an honest
 * signal that the target read itself could not keep up. */
STREAM_HOT_FUNC static uint32_t catch_up_synthetic_ticks(stream_batch_state_t *bs, const e528h_stream_cfg_t *cfg,
                                                        uint32_t pending, uint32_t *synth_seq,
                                                        uint64_t *last_sample_ts)
{
    if (bs == NULL || cfg == NULL || synth_seq == NULL || last_sample_ts == NULL ||
        (cfg->flags & E528H_STREAM_FLAG_SYNTHETIC) == 0U || cfg->transport.sink != E528H_STREAM_SINK_SLE ||
        pending <= 1U) {
        return 0U;
    }
    uint32_t missed = pending - 1U;
    if (missed > 8U) {
        missed = 8U;
    }
    uint64_t period_us = cfg->sample_rate_hz > 0U ? (1000000ULL / cfg->sample_rate_hz) : 0ULL;
    if (period_us == 0ULL) {
        return 0U;
    }
    uint64_t ts = *last_sample_ts;
    if (ts == 0ULL) {
        ts = uapi_tcxo_get_us() - (uint64_t)missed * period_us;
    }
    for (uint32_t n = 0U; n < missed; n++) {
        ts += period_us;
        for (uint8_t i = 0U; i < cfg->var_count; i++) {
            g_sample_vals[i] = *synth_seq + ((uint32_t)i << 24U);
        }
        (void)record_sample(bs, cfg, ts, 1U, g_sample_vals);
        (*synth_seq)++;
    }
    *last_sample_ts = ts;
    return missed;
}

static bool stream_keepalive_expired(uint64_t now)
{
    uint64_t ka_us = g_stream_rt.cfg.keepalive_us;
    if (ka_us == 0ULL) {
        return false;
    }
    unsigned int irq = osal_irq_lock();
    uint64_t latest = g_stream_rt.last_keepalive_us;
    osal_irq_restore(irq);

    uint64_t transport_rx = 0ULL;
    if (g_stream_rt.cfg.transport.sink == E528H_STREAM_SINK_UART) {
        transport_rx = e528h_dap_bin_last_rx_us();
    } else if (g_stream_rt.cfg.transport.sink == E528H_STREAM_SINK_WIFI) {
        transport_rx = e528h_dap_wifi_last_rx_us();
    } else if (g_stream_rt.cfg.transport.sink == E528H_STREAM_SINK_SLE) {
        transport_rx = e528h_dap_sle_last_rx_us();
    }
    return e528h_stream_keepalive_is_expired(now, ka_us, latest, transport_rx);
}

static bool probe_stream_var_swd(const e528h_stream_cfg_t *cfg, const e528h_stream_var_t *v, uint8_t *ack_out)
{
    uint8_t ack = DAP_TRANSFER_OK;
    if ((v->flags & E528H_STREAM_VAR_FLAG_DP_REG) != 0U) {
        uint32_t raw = 0U;
        ack = swd_xfer_retry((v->addr & 0x0CU) | DAP_TRANSFER_RnW, &raw, true);
        if (ack_out != NULL) {
            *ack_out = ack;
        }
        return ack == DAP_TRANSFER_OK;
    }
    uint32_t csw = (cfg->csw_base & ~0x3FU) | E528H_AP_CSW_ADDRINC_OFF | e528h_stream_csw_size_code(v->size);
    uint32_t addr = v->addr;
    uint32_t raw = 0U;
    ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw, true);
    if (ack == DAP_TRANSFER_OK) {
        g_swd_last_csw = csw;
        ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr, true);
    }
    if (ack == DAP_TRANSFER_OK) {
        ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL, true);
    }
    if (ack == DAP_TRANSFER_OK) {
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &raw, true);
    }
    if (ack == DAP_TRANSFER_OK && !swd_check_stickyerr(&ack)) {
        swd_handle_error_cleanup();
        if (ack_out != NULL) {
            *ack_out = ack;
        }
        return false;
    }
    if (ack != DAP_TRANSFER_OK) {
        swd_handle_error_cleanup();
        if (ack_out != NULL) {
            *ack_out = ack;
        }
        return false;
    }
    if (ack_out != NULL) {
        *ack_out = DAP_TRANSFER_OK;
    }
    return true;
}

static bool isolate_faulted_stream_vars(e528h_stream_cfg_t *cfg)
{
    if (cfg == NULL || cfg->single_mem_fast || cfg->var_count <= 1U) {
        return false;
    }
    uint64_t new_mask = cfg->faulted_var_mask;
    uint8_t healthy = 0U;
    for (uint8_t i = 0U; i < cfg->var_count; i++) {
        if ((new_mask & (1ULL << i)) != 0ULL) {
            continue;
        }
        uint8_t ack = DAP_TRANSFER_OK;
        if (!probe_stream_var_swd(cfg, &cfg->vars[i], &ack)) {
            if (ack == DAP_TRANSFER_FAULT) {
                new_mask |= (1ULL << i);
            } else {
                return false;
            }
        } else {
            healthy++;
        }
    }
    if (new_mask == cfg->faulted_var_mask || healthy == 0U) {
        return false;
    }
    cfg->faulted_var_mask = new_mask;
    e528h_stream_compile_read_plan(cfg);
    unsigned int irq = osal_irq_lock();
    g_stream_rt.stats.faulted_var_mask = new_mask;
    osal_irq_restore(irq);
    return true;
}

static void note_swd_flush_error(uint8_t ack)
{
    unsigned int irq = osal_irq_lock();
    g_stream_rt.stats.swd_errors++;
    g_stream_rt.stats.last_err_var_idx = 0U;
    g_stream_rt.stats.last_err_ack = ack;
    osal_irq_restore(irq);
}

STREAM_HOT_FUNC int e528h_stream_sampler_task(void *arg)
{
    (void)arg;
    for (;;) {
        unsigned int irq = osal_irq_lock();
        bool running = g_stream_rt.running;
        g_stream_rt.sampler_busy = running;
        osal_irq_restore(irq);
        if (!running) {
            (void)osal_sem_down_timeout(&g_stream_rt.tick_sem, 100U);
            continue;
        }

        const e528h_stream_cfg_t *cfg = &g_stream_rt.cfg;
        uint8_t base_flags =
            ((cfg->flags & E528H_STREAM_FLAG_DELTA_TS) != 0U) ? E528H_STREAM_BATCH_FLAG_DELTA_TS : 0U;
        stream_batch_state_t bs = {
            .build_buf = e528h_stream_tx_queue_build_buf(&g_stream_rt.tx_q),
            .frame_seq = 0U,
            .first_idx = 0U,
            .base_ts_us = 0ULL,
            .prev_ts_us = 0ULL,
            .count_in_batch = 0U,
            .write_pos = E528H_STREAM_BATCH_HDR_SIZE,
            .base_batch_flags = base_flags,
            .batch_flags = base_flags,
        };
        uint32_t consec_overrun = 0U;
        uint32_t consec_swd_err = 0U;
        uint64_t last_reconnect_us = 0ULL;
        uint64_t last_led_err_us = 0ULL;
        uint64_t last_ka_check_us = 0ULL;
        uint32_t synth_seq = 0U;

        /* Per-batch TCXO anchor + intra-batch 1-cycle rdcycle() timestamps. */
        bool anchor_valid = false;
        uint64_t anchor_ts_us = 0ULL;
        uint32_t anchor_cyc = 0U;
        uint64_t last_t0_us = 0ULL;

        /* Single-variable ADIv5 cross-sample read pipelining (1 SWD txn/sample). */
        const bool single_pipe_en = cfg->single_mem_fast && (cfg->flags & E528H_STREAM_FLAG_SYNTHETIC) == 0U &&
                                    cfg->sample_rate_hz >= E528H_STREAM_SINGLE_PIPE_MIN_HZ;
        bool pipe_primed = false;
        uint64_t pipe_ts_us = 0ULL;

        const bool fast_sem_wait = (cfg->sample_rate_hz >= 200U);
        const bool high_rate_poll = (cfg->sample_rate_hz >= E528H_STREAM_HIGH_RATE_POLL_HZ);
        const bool is_wired_uart = (cfg->transport.sink == E528H_STREAM_SINK_UART);
        const uint32_t poll_slice_cycles = E528H_STREAM_POLL_SLICE_US * g_stream_rt.cycles_per_us;
        const uint32_t poll_cooldown_cycles = E528H_STREAM_POLL_COOLDOWN_US * g_stream_rt.cycles_per_us;
        const uint32_t max_unyielded_cycles = E528H_STREAM_MAX_UNYIELDED_US * g_stream_rt.cycles_per_us;
        const uint32_t tx_yield_min_cycles = E528H_STREAM_TX_YIELD_MIN_US * g_stream_rt.cycles_per_us;
        const uint32_t rx_yield_min_cycles = E528H_STREAM_RX_YIELD_MIN_US * g_stream_rt.cycles_per_us;
        const uint32_t anchor_max_cycles = E528H_STREAM_ANCHOR_MAX_US * g_stream_rt.cycles_per_us;
        uint32_t init_cyc = (uint32_t)rdcycle();
        uint32_t poll_window_start_cyc = init_cyc;
        uint32_t poll_cooldown_start_cyc = init_cyc;
        uint32_t last_yield_cyc = init_cyc;
        uint32_t last_rx_yield_cyc = init_cyc - rx_yield_min_cycles;
        bool in_poll_cooldown = false;

        while (g_stream_rt.running) {
            if (g_stream_rt.mem_op.state == E528H_MEM_OP_PENDING) {
                g_stream_rt.tick_poll_active = false;
                if (pipe_primed) {
                    uint8_t flush_ack = 0U;
                    uint32_t c_start = (uint32_t)rdcycle();
                    bool ok_flush = single_swd_flush(cfg, &g_sample_vals[0], &flush_ack);
                    uint32_t dur_cyc = (uint32_t)rdcycle() - c_start;
                    pipe_primed = false;
                    if (ok_flush) {
                        (void)record_sample(&bs, cfg, pipe_ts_us, dur_cyc, g_sample_vals);
                    } else {
                        note_swd_flush_error(flush_ack);
                    }
                }
                service_inline_mem_request();
                poll_window_start_cyc = (uint32_t)rdcycle();
                in_poll_cooldown = false;
            }

            if (is_wired_uart && e528h_dap_bin_rx_pending()) {
                uint32_t rx_now = (uint32_t)rdcycle();
                if ((rx_now - last_rx_yield_cyc) >= rx_yield_min_cycles) {
                    g_stream_rt.tick_poll_active = false;
                    sampler_yield_us(E528H_STREAM_RX_YIELD_SLEEP_US);
                    uint32_t after_cyc = (uint32_t)rdcycle();
                    last_rx_yield_cyc = after_cyc;
                    last_yield_cyc = after_cyc;
                    poll_window_start_cyc = after_cyc;
                    in_poll_cooldown = false;
                    continue;
                }
            }

            uint32_t pending = g_stream_rt.tick_pending;
            if (pending == 0U) {
                uint32_t poll_now = (uint32_t)rdcycle();
                if (in_poll_cooldown && (poll_now - poll_cooldown_start_cyc) >= poll_cooldown_cycles) {
                    in_poll_cooldown = false;
                    poll_window_start_cyc = poll_now;
                }
                if (high_rate_poll && !in_poll_cooldown && e528h_stream_tx_queue_is_empty(&g_stream_rt.tx_q) &&
                    g_stream_rt.mem_op.state != E528H_MEM_OP_PENDING &&
                    !(is_wired_uart && e528h_dap_bin_rx_pending()) &&
                    (poll_now - poll_window_start_cyc) < poll_slice_cycles) {
                    g_stream_rt.tick_poll_active = true;
                    while (g_stream_rt.tick_pending == 0U && g_stream_rt.running &&
                           g_stream_rt.mem_op.state != E528H_MEM_OP_PENDING) {
                        if (!e528h_stream_tx_queue_is_empty(&g_stream_rt.tx_q) ||
                            (is_wired_uart && e528h_dap_bin_rx_pending())) {
                            break;
                        }
                        if (((uint32_t)rdcycle() - poll_window_start_cyc) >= poll_slice_cycles) {
                            in_poll_cooldown = true;
                            poll_cooldown_start_cyc = (uint32_t)rdcycle();
                            break;
                        }
                    }
                    if (g_stream_rt.tick_pending != 0U) {
                        irq = osal_irq_lock();
                        pending = g_stream_rt.tick_pending;
                        g_stream_rt.tick_pending = 0U;
                        osal_irq_restore(irq);
                        goto have_tick;
                    }
                } else if (high_rate_poll && !in_poll_cooldown &&
                           (poll_now - poll_window_start_cyc) >= poll_slice_cycles) {
                    in_poll_cooldown = true;
                    poll_cooldown_start_cyc = poll_now;
                }

                irq = osal_irq_lock();
                g_stream_rt.tick_poll_active = false;
                pending = g_stream_rt.tick_pending;
                if (pending > 0U) {
                    g_stream_rt.tick_pending = 0U;
                    osal_irq_restore(irq);
                } else {
                    g_stream_rt.tick_sem_signaled = false;
                    osal_irq_restore(irq);
                    consec_overrun = 0U;
                    if (fast_sem_wait) {
                        (void)osal_sem_down(&g_stream_rt.tick_sem);
                    } else {
                        int sem_ret = osal_sem_down_timeout(&g_stream_rt.tick_sem, 10U);
                        if (sem_ret != OSAL_SUCCESS && g_stream_rt.running) {
                            uint64_t idle_now = uapi_tcxo_get_us();
                            if (stream_keepalive_expired(idle_now)) {
                                e528h_stream_sampler_stop(true);
                                break;
                            }
                            if (bs.count_in_batch > 0U && (idle_now - bs.base_ts_us) >= cfg->max_flush_us) {
                                (void)flush_batch_if_nonempty(&bs, cfg, 0U);
                                anchor_valid = false;
                            }
                        }
                    }
                    last_yield_cyc = (uint32_t)rdcycle();
                    continue;
                }
            } else {
                irq = osal_irq_lock();
                pending = g_stream_rt.tick_pending;
                g_stream_rt.tick_pending = 0U;
                osal_irq_restore(irq);
            }

        have_tick:
            ;
            uint32_t caught_up = catch_up_synthetic_ticks(&bs, cfg, pending, &synth_seq, &last_t0_us);
            pending -= caught_up;
            if (pending > 1U) {
                g_stream_rt.stats.samples_dropped_overrun += (pending - 1U);
                bs.batch_flags |= E528H_STREAM_BATCH_FLAG_OVERRUN;
                consec_overrun++;
            } else {
                consec_overrun = 0U;
            }

            uint32_t c0 = (uint32_t)rdcycle();
            uint64_t t0;
            if (!anchor_valid || bs.count_in_batch == 0U || (c0 - anchor_cyc) >= anchor_max_cycles) {
                anchor_ts_us = uapi_tcxo_get_us();
                c0 = (uint32_t)rdcycle();
                anchor_cyc = c0;
                anchor_valid = true;
                t0 = anchor_ts_us;
            } else {
                t0 = anchor_ts_us + (uint64_t)cycles_to_us_fast(c0 - anchor_cyc);
            }
            if (t0 < last_t0_us) {
                t0 = last_t0_us;
            }
            last_t0_us = t0;

            /* Periodic keepalive check independent of batch flush interval (FW-M22). */
            if (cfg->keepalive_us != 0ULL && (t0 - last_ka_check_us) >= E528H_STREAM_KEEPALIVE_CHECK_INTERVAL_US) {
                last_ka_check_us = t0;
                if (stream_keepalive_expired(t0)) {
                    e528h_stream_sampler_stop(true);
                    break;
                }
            }

            bool ok = true;
            uint8_t err_var_idx = 0xFFU;
            uint8_t err_ack = 0U;
            uint64_t sample_ts = t0;

            if ((cfg->flags & E528H_STREAM_FLAG_SYNTHETIC) != 0U) {
                for (uint8_t i = 0U; i < cfg->var_count; i++) {
                    g_sample_vals[i] = synth_seq + ((uint32_t)i << 24U);
                }
                synth_seq++;
            } else if (single_pipe_en) {
                if (!pipe_primed) {
                    ok = single_swd_prime(cfg, &err_ack);
                    if (ok) {
                        pipe_primed = true;
                        pipe_ts_us = t0;
                        consec_swd_err = 0U;
                        continue;
                    }
                    err_var_idx = 0U;
                } else {
                    sample_ts = pipe_ts_us;
                    ok = single_swd_step(cfg, &g_sample_vals[0], &err_ack);
                    if (ok) {
                        pipe_ts_us = t0;
                    } else {
                        pipe_primed = false;
                        err_var_idx = 0U;
                    }
                }
            } else {
                ok = sample_once_swd(cfg, g_sample_vals, &err_var_idx, &err_ack);
            }
            uint32_t dur_cyc = (uint32_t)rdcycle() - c0;

            if (!ok) {
                g_stream_rt.stats.swd_errors++;
                g_stream_rt.stats.last_err_var_idx = err_var_idx;
                g_stream_rt.stats.last_err_ack = err_ack;
                bs.batch_flags |= E528H_STREAM_BATCH_FLAG_SWD_ERR;
                if ((cfg->flags & E528H_STREAM_FLAG_ISOLATE_FAULT) != 0U && err_ack == DAP_TRANSFER_FAULT &&
                    !cfg->single_mem_fast && isolate_faulted_stream_vars(&g_stream_rt.cfg)) {
                    bs.batch_flags |= E528H_STREAM_BATCH_FLAG_FAULT_ISOLATED;
                    consec_swd_err = 0U;
                    continue;
                }
                if (consec_swd_err < UINT32_MAX) {
                    consec_swd_err++;
                }
                if (consec_swd_err >= E528H_STREAM_RECONNECT_ERR_THRESH &&
                    (last_led_err_us == 0ULL || (t0 - last_led_err_us) >= 500000ULL)) {
                    last_led_err_us = t0;
                    e528h_dap_led_note_error();
                }
                if ((cfg->flags & E528H_STREAM_FLAG_AUTO_ATTACH) != 0U &&
                    consec_swd_err >= E528H_STREAM_RECONNECT_ERR_THRESH &&
                    (t0 - last_reconnect_us) >= E528H_STREAM_RECONNECT_MIN_INTERVAL_US) {
                    last_reconnect_us = t0;
                    uint32_t new_dpidr = 0U;
                    if (e528h_stream_swd_prepare_target(cfg, &new_dpidr)) {
                        g_stream_rt.cfg.dpidr = new_dpidr;
                        consec_swd_err = 0U;
                    }
                }
                if ((cfg->flags & E528H_STREAM_FLAG_SKIP_SWD_ERR) != 0U) {
                    if (bs.count_in_batch > 0U && (t0 - bs.base_ts_us) >= cfg->max_flush_us) {
                        (void)flush_batch_if_nonempty(&bs, cfg, 0U);
                        anchor_valid = false;
                    }
                    if (consec_overrun >= E528H_STREAM_CONSEC_OVERRUN_YIELD ||
                        ((uint32_t)rdcycle() - last_yield_cyc) >= max_unyielded_cycles) {
                        consec_overrun = 0U;
                        g_stream_rt.tick_poll_active = false;
                        sampler_yield_us(E528H_STREAM_GUARD_YIELD_SLEEP_US);
                        uint32_t after_cyc = (uint32_t)rdcycle();
                        last_yield_cyc = after_cyc;
                        poll_window_start_cyc = after_cyc;
                        in_poll_cooldown = false;
                    }
                    continue;
                }
                for (uint8_t i = 0U; i < cfg->bus_val_count; i++) {
                    g_sample_vals[i] = 0U;
                }
            } else {
                if (last_led_err_us != 0ULL) {
                    e528h_dap_led_clear_error();
                    last_led_err_us = 0ULL;
                }
                consec_swd_err = 0U;
            }

            if (record_sample(&bs, cfg, sample_ts, dur_cyc, g_sample_vals)) {
                anchor_valid = false;
                if (stream_keepalive_expired(sample_ts)) {
                    e528h_stream_sampler_stop(true);
                    break;
                }
                /* Yield briefly ONLY if TX ring is >=75% full AND sampler has been running unyielded,
                 * using sub-ms TIMER_INDEX_1 wait instead of 10-20 ms osal_msleep(1U). */
                if (e528h_stream_should_tx_yield(&g_stream_rt.tx_q, (uint32_t)rdcycle() - last_yield_cyc,
                                                 tx_yield_min_cycles)) {
                    g_stream_rt.tick_poll_active = false;
                    sampler_yield_us(E528H_STREAM_TX_YIELD_SLEEP_US);
                    uint32_t after_cyc = (uint32_t)rdcycle();
                    last_yield_cyc = after_cyc;
                    poll_window_start_cyc = after_cyc;
                    in_poll_cooldown = false;
                }
            }

            /* Guardrail: yield at least every STREAM_MAX_UNYIELDED_US so control tasks & WDT never starve. */
            if (consec_overrun >= E528H_STREAM_CONSEC_OVERRUN_YIELD ||
                ((uint32_t)rdcycle() - last_yield_cyc) >= max_unyielded_cycles) {
                consec_overrun = 0U;
                g_stream_rt.tick_poll_active = false;
                sampler_yield_us(E528H_STREAM_GUARD_YIELD_SLEEP_US);
                uint32_t after_cyc = (uint32_t)rdcycle();
                last_yield_cyc = after_cyc;
                poll_window_start_cyc = after_cyc;
                in_poll_cooldown = false;
            }
        }

        g_stream_rt.tick_poll_active = false;

        if (g_stream_rt.mem_op.state == E528H_MEM_OP_PENDING) {
            irq = osal_irq_lock();
            bool canceled = e528h_stream_mem_op_cancel_pending(&g_stream_rt.mem_op);
            osal_irq_restore(irq);
            if (canceled) {
                osal_sem_up(&g_stream_rt.mem_op_done);
            }
        }

        /* Drain the final primed single-variable posted read before flushing FINAL batch. */
        if (pipe_primed && !g_stream_rt.tx_q.abort) {
            uint8_t flush_ack = 0U;
            uint32_t c_start = (uint32_t)rdcycle();
            if (single_swd_flush(cfg, &g_sample_vals[0], &flush_ack)) {
                uint32_t dur_cyc = (uint32_t)rdcycle() - c_start;
                (void)record_sample(&bs, cfg, pipe_ts_us, dur_cyc, g_sample_vals);
            } else {
                note_swd_flush_error(flush_ack);
            }
        }

        /* Session ended: flush any remaining non-empty partial batch with FINAL flag. */
        (void)flush_batch_if_nonempty(&bs, cfg, E528H_STREAM_BATCH_FLAG_FINAL);

        g_stream_rt.sampler_busy = false;
        e528h_stream_tx_signal(&g_stream_rt.tx_q, &g_stream_rt.tx_sem);
    }
    return 0;
}
