/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O2")
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "chip_core_irq.h"
#include "DAP_config.h"
#include "DAP.h"
#include "e528h_dap_transport.h"
#include "platform_core.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "timer_porting.h"

#if defined(__GNUC__)
#define STREAM_HOT_FUNC __attribute__((section(".patch.text.on.sram")))
#else
#define STREAM_HOT_FUNC
#endif

#define STREAM_PROTO_VERSION 1U

/* Start request flags */
#define STREAM_FLAG_DELTA_TS (1U << 0U)
#define STREAM_FLAG_AUTO_ATTACH (1U << 1U)
#define STREAM_FLAG_KEEP_CONNECTED (1U << 2U)
#define STREAM_FLAG_SYNTHETIC (1U << 3U)
#define STREAM_FLAG_SKIP_SWD_ERR (1U << 4U)

/* Per-variable flags */
#define STREAM_VAR_FLAG_DP_REG (1U << 0U)

/* Batch header flags */
#define STREAM_BATCH_FLAG_DELTA_TS (1U << 0U)
#define STREAM_BATCH_FLAG_FINAL (1U << 1U)
#define STREAM_BATCH_FLAG_OVERRUN (1U << 2U)
#define STREAM_BATCH_FLAG_SWD_ERR (1U << 3U)
#define STREAM_BATCH_FLAG_RING_DROP (1U << 4U)

#define STREAM_START_REQ_HDR_SIZE 24U
#define STREAM_VAR_DESC_SIZE 8U
#define STREAM_START_RSP_SIZE 32U
#define STREAM_STATS_RSP_SIZE 64U
#define STREAM_BATCH_HDR_SIZE 24U
#define STREAM_MEM_OP_REQ_SIZE 12U
#define STREAM_MEM_OP_RSP_SIZE 12U
#define STREAM_MEM_OP_READ 0U
#define STREAM_MEM_OP_WRITE 1U
#define STREAM_MEM_OP_TIMEOUT_MS 250U

#define STREAM_MIN_BATCH_BYTES 64U
#define STREAM_DEFAULT_FLUSH_MS 20U
#define STREAM_MAX_FLUSH_MS 5000U
#define STREAM_MAX_RATE_HZ 50000U
#define STREAM_MIN_SWD_HZ 10000U
#define STREAM_MAX_SWD_HZ 20000000U

#define STREAM_TX_RING_SLOTS 16U
#define STREAM_TX_RING_MASK (STREAM_TX_RING_SLOTS - 1U)
#define STREAM_STOP_TIMEOUT_US 800000ULL
#define STREAM_KEEPALIVE_MIN_MS 500U
#define STREAM_CONSEC_OVERRUN_YIELD 32U
#define STREAM_RECONNECT_ERR_THRESH 3U
#define STREAM_RECONNECT_MIN_INTERVAL_US 100000ULL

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

#define AP_CSW_DEFAULT_BASE 0x23000000U
#define AP_CSW_ADDRINC_OFF 0x00U
#define AP_CSW_ADDRINC_SINGLE 0x10U
#define AP_CSW_SIZE_8 0x00U
#define AP_CSW_SIZE_16 0x01U
#define AP_CSW_SIZE_32 0x02U

typedef struct {
    uint32_t addr;
    uint8_t size;
    uint8_t flags;
} stream_var_t;

typedef struct {
    uint32_t base_addr;
    uint32_t csw;
    uint8_t start_idx;
    uint8_t count;
    uint8_t size;
    bool is_dp_reg;
} stream_read_run_t;

typedef struct {
    uint32_t generation;
    uint16_t len;
    uint16_t seq;
    uint8_t data[E528H_STREAM_MAX_PAYLOAD];
} stream_tx_slot_t;

typedef struct {
    uint32_t generation;
    uint16_t session_id;
    uint8_t flags;
    uint8_t var_count;
    uint8_t record_bytes;
    uint8_t ap_index;
    uint16_t samples_per_batch;
    uint16_t max_batch_bytes;
    uint32_t max_flush_us;
    uint64_t keepalive_us;
    uint32_t sample_rate_hz;
    uint32_t swd_clock_hz;
    uint32_t csw_base;
    uint32_t dpidr;
    uint32_t timer_clock_hz;
    uint32_t timer_load_ticks;
    e528h_dap_session_t transport;
    bool port_acquired;
    bool wired_sle_paused;
    bool single_mem_fast;
    uint32_t single_mem_csw;
    uint32_t single_mem_addr;
    uint8_t single_mem_size;
    uint8_t single_mem_shift;
    uint8_t run_count;
    stream_var_t vars[E528H_STREAM_MAX_VARS];
    stream_read_run_t runs[E528H_STREAM_MAX_VARS];
} stream_cfg_t;

typedef struct {
    uint32_t samples_captured;
    uint32_t samples_dropped_overrun;
    uint32_t batches_built;
    uint32_t batches_sent;
    uint32_t batches_dropped_ring;
    uint32_t batches_dropped_tx;
    uint32_t swd_errors;
    uint32_t swd_read_us_min;
    uint32_t swd_read_us_max;
    uint64_t swd_read_us_sum;
    uint32_t sle_credit_waits;
    uint64_t start_ts_us;
    uint64_t last_ts_us;
    uint8_t last_err_var_idx;
    uint8_t last_err_ack;
} stream_stats_t;

typedef enum {
    MEM_OP_IDLE = 0,
    MEM_OP_PENDING = 1,
    MEM_OP_RUNNING = 2,
    MEM_OP_DONE = 3,
} mem_op_state_t;

typedef struct {
    uint8_t op;
    uint8_t size;
    uint8_t ap_index;
    uint8_t ack;
    uint32_t addr;
    uint32_t value;
    bool ok;
} stream_mem_op_t;

static osal_mutex g_stream_ctrl_mutex;
static bool g_stream_ready;
static osal_semaphore g_stream_tick_sem;
static osal_semaphore g_stream_tx_sem;
static osal_semaphore g_stream_mem_op_done;

static bool g_timer2_irq_registered;
static volatile bool g_stream_running;
static volatile bool g_stream_sampler_busy;
static volatile bool g_stream_session_active;
static volatile bool g_stream_tx_abort;
static volatile uint32_t g_tick_pending;
static volatile bool g_tick_sem_signaled;
static volatile uint64_t g_last_keepalive_us;
static volatile bool g_ring_drop_pending;
static volatile mem_op_state_t g_mem_op_state;
static stream_mem_op_t g_mem_op;

static uint16_t g_next_session_id;
static uint32_t g_next_generation;
static stream_cfg_t g_cfg;
static stream_cfg_t g_staged_cfg;
static stream_stats_t g_stats;

static stream_tx_slot_t g_tx_ring[STREAM_TX_RING_SLOTS];
static volatile uint32_t g_tx_head;
static volatile uint32_t g_tx_tail;
static volatile bool g_tx_sem_signaled;

static uint8_t g_build_buf[E528H_STREAM_MAX_PAYLOAD];
static uint32_t g_sample_vals[E528H_STREAM_MAX_VARS];
static bool g_swd_tar_dirty;
static uint32_t g_swd_last_csw;

static inline uint16_t rd_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8U);
}

static inline uint32_t rd_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8U) | ((uint32_t)p[2] << 16U) | ((uint32_t)p[3] << 24U);
}

static inline void wr_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8U) & 0xFFU);
}

static inline void wr_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8U) & 0xFFU);
    p[2] = (uint8_t)((v >> 16U) & 0xFFU);
    p[3] = (uint8_t)((v >> 24U) & 0xFFU);
}

static inline void wr_u64_le(uint8_t *p, uint64_t v)
{
    wr_u32_le(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr_u32_le(p + 4U, (uint32_t)(v >> 32U));
}

static uint32_t csw_size_code(uint8_t size)
{
    if (size == 1U) {
        return AP_CSW_SIZE_8;
    }
    if (size == 2U) {
        return AP_CSW_SIZE_16;
    }
    return AP_CSW_SIZE_32;
}

STREAM_HOT_FUNC static int stream_timer2_isr(int irq_num, void *arg)
{
    (void)irq_num;
    (void)arg;
    *TIMER2_REG_EOI = 1U;
    osal_irq_clear(TIMER_2_IRQN);
    if (!g_stream_running) {
        return 0;
    }
    g_tick_pending = g_tick_pending + 1U;
    if (!g_tick_sem_signaled) {
        g_tick_sem_signaled = true;
        osal_sem_up(&g_stream_tick_sem);
    }
    return 0;
}

static void hw_timer2_stop(void)
{
    *TIMER2_REG_CONTROL = TIMER2_CTRL_STOP;
    *TIMER2_REG_EOI = 1U;
    osal_irq_disable(TIMER_2_IRQN);
    osal_irq_clear(TIMER_2_IRQN);
}

static bool hw_timer2_start(uint32_t load_ticks)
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

STREAM_HOT_FUNC static uint8_t swd_xfer_retry(uint32_t request, uint32_t *data)
{
    uint32_t retry = DAP_Data.transfer.retry_count;
    if (retry == 0U) {
        retry = 64U;
    }
    uint8_t ack;
    do {
        ack = SWD_Transfer(request, data);
    } while (ack == DAP_TRANSFER_WAIT && retry-- > 0U);
    return ack;
}

static bool swd_apply_clock(uint32_t swd_clock_hz)
{
    if (swd_clock_hz == 0U) {
        return true;
    }
    uint8_t req[5];
    uint8_t rsp[4];
    req[0] = ID_DAP_SWJ_Clock;
    wr_u32_le(req + 1U, swd_clock_hz);
    uint32_t res = DAP_ProcessCommand(req, rsp);
    return (res & 0xFFFFU) >= 2U && rsp[0] == ID_DAP_SWJ_Clock && rsp[1] == DAP_OK;
}

static bool swd_prepare_target(const stream_cfg_t *cfg, uint32_t *dpidr_out)
{
    static const uint8_t k_line_reset[7] = {0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU};
    static const uint8_t k_jtag_to_swd[2] = {0x9EU, 0xE7U};
    static const uint8_t k_idle_zero[1] = {0x00U};

    *dpidr_out = 0U;
    if ((cfg->flags & STREAM_FLAG_SYNTHETIC) != 0U) {
        return true;
    }

    if ((cfg->flags & STREAM_FLAG_AUTO_ATTACH) != 0U || DAP_Data.debug_port != DAP_PORT_SWD) {
        DAP_Data.debug_port = DAP_PORT_SWD;
        DAP_Data.swd_conf.turnaround = 1U;
        DAP_Data.swd_conf.data_phase = 0U;
        DAP_Data.transfer.idle_cycles = 0U;
        DAP_Data.transfer.retry_count = 100U;
        PORT_SWD_SETUP();
    }

    if (!swd_apply_clock(cfg->swd_clock_hz)) {
        return false;
    }

    if ((cfg->flags & STREAM_FLAG_AUTO_ATTACH) != 0U) {
        SWJ_Sequence(56U, k_line_reset);
        SWJ_Sequence(16U, k_jtag_to_swd);
        SWJ_Sequence(56U, k_line_reset);
        SWJ_Sequence(8U, k_idle_zero);

        uint32_t dpidr = 0U;
        if (swd_xfer_retry(SWD_REQ_DP_IDCODE_RD, &dpidr) != DAP_TRANSFER_OK ||
            dpidr == 0U || dpidr == 0xFFFFFFFFU) {
            return false;
        }
        *dpidr_out = dpidr;

        uint32_t abort_val = 0x1EU;
        if (swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val) != DAP_TRANSFER_OK) {
            return false;
        }

        uint32_t ctrl_req = 0x50000000U; /* CSYSPWRUPREQ | CDBGPWRUPREQ */
        if (swd_xfer_retry(SWD_REQ_DP_CTRL_WR, &ctrl_req) != DAP_TRANSFER_OK) {
            return false;
        }
        uint64_t deadline = uapi_tcxo_get_us() + 20000ULL;
        bool powered = false;
        while (uapi_tcxo_get_us() < deadline) {
            uint32_t stat = 0U;
            if (swd_xfer_retry(SWD_REQ_DP_CTRL_RD, &stat) == DAP_TRANSFER_OK &&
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
        if (swd_xfer_retry(SWD_REQ_DP_IDCODE_RD, &dpidr) == DAP_TRANSFER_OK) {
            *dpidr_out = dpidr;
        }
        uint32_t abort_val = 0x1EU;
        (void)swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val);
    }

    uint32_t select_val = ((uint32_t)cfg->ap_index << 24U);
    if (swd_xfer_retry(SWD_REQ_DP_SELECT_WR, &select_val) != DAP_TRANSFER_OK) {
        return false;
    }

    g_swd_last_csw = UINT32_MAX;
    g_swd_tar_dirty = true;

    if (cfg->single_mem_fast) {
        uint32_t csw = cfg->single_mem_csw;
        uint32_t addr = cfg->single_mem_addr;
        if (swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw) != DAP_TRANSFER_OK ||
            swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr) != DAP_TRANSFER_OK) {
            return false;
        }
        g_swd_last_csw = csw;
        g_swd_tar_dirty = false;
    } else if (cfg->run_count > 0U && !cfg->runs[0].is_dp_reg) {
        uint32_t csw = cfg->runs[0].csw;
        if (swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw) != DAP_TRANSFER_OK) {
            return false;
        }
        g_swd_last_csw = csw;
    }

    return true;
}

static void compile_read_plan(stream_cfg_t *cfg)
{
    cfg->single_mem_fast = false;
    cfg->run_count = 0U;

    if (cfg->var_count == 1U && (cfg->vars[0].flags & STREAM_VAR_FLAG_DP_REG) == 0U) {
        cfg->single_mem_fast = true;
        cfg->single_mem_addr = cfg->vars[0].addr;
        cfg->single_mem_size = cfg->vars[0].size;
        cfg->single_mem_shift = (uint8_t)((cfg->vars[0].addr & 3U) * 8U);
        cfg->single_mem_csw = (cfg->csw_base & ~0x3FU) | AP_CSW_ADDRINC_OFF | csw_size_code(cfg->vars[0].size);
        return;
    }

    uint8_t i = 0U;
    while (i < cfg->var_count) {
        stream_read_run_t *run = &cfg->runs[cfg->run_count++];
        run->base_addr = cfg->vars[i].addr;
        run->start_idx = i;
        run->size = cfg->vars[i].size;
        run->is_dp_reg = (cfg->vars[i].flags & STREAM_VAR_FLAG_DP_REG) != 0U;
        run->count = 1U;

        if (!run->is_dp_reg) {
            uint32_t page = run->base_addr & ~0x3FFU;
            while ((uint8_t)(i + run->count) < cfg->var_count) {
                const stream_var_t *nxt = &cfg->vars[i + run->count];
                if ((nxt->flags & STREAM_VAR_FLAG_DP_REG) != 0U || nxt->size != run->size) {
                    break;
                }
                uint32_t expected_addr = run->base_addr + (uint32_t)run->count * (uint32_t)run->size;
                if (nxt->addr != expected_addr || (nxt->addr & ~0x3FFU) != page) {
                    break;
                }
                run->count++;
            }
            uint32_t inc = (run->count > 1U) ? AP_CSW_ADDRINC_SINGLE : AP_CSW_ADDRINC_OFF;
            run->csw = (cfg->csw_base & ~0x3FU) | inc | csw_size_code(run->size);
        } else {
            run->csw = 0U;
        }
        i = (uint8_t)(i + run->count);
    }
}

STREAM_HOT_FUNC static bool sample_once_swd(const stream_cfg_t *cfg, uint32_t out_vals[E528H_STREAM_MAX_VARS],
                                            uint8_t *err_var_idx_out, uint8_t *err_ack_out)
{
    uint8_t ack = DAP_TRANSFER_OK;
    uint8_t err_idx = 0U;

    if (cfg->single_mem_fast) {
        if (g_swd_tar_dirty) {
            uint32_t csw = cfg->single_mem_csw;
            uint32_t addr = cfg->single_mem_addr;
            ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            g_swd_last_csw = csw;
            g_swd_tar_dirty = false;
        }
        uint32_t raw = 0U;
        ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &raw);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        out_vals[0] = raw >> cfg->single_mem_shift;
        return true;
    }

    for (uint8_t r = 0U; r < cfg->run_count; r++) {
        const stream_read_run_t *run = &cfg->runs[r];
        err_idx = run->start_idx;
        if (run->is_dp_reg) {
            uint32_t req = (run->base_addr & 0x0CU) | DAP_TRANSFER_RnW;
            uint32_t raw = 0U;
            ack = swd_xfer_retry(req, &raw);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            out_vals[run->start_idx] = raw;
            continue;
        }

        if (run->csw != g_swd_last_csw) {
            uint32_t csw = run->csw;
            ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            g_swd_last_csw = csw;
        }
        uint32_t addr = run->base_addr;
        ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        for (uint8_t j = 1U; j < run->count; j++) {
            err_idx = (uint8_t)(run->start_idx + j - 1U);
            uint32_t raw = 0U;
            ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, &raw);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            uint32_t elem_addr = run->base_addr + (uint32_t)(j - 1U) * (uint32_t)run->size;
            out_vals[run->start_idx + j - 1U] = raw >> ((elem_addr & 3U) * 8U);
        }
        err_idx = (uint8_t)(run->start_idx + run->count - 1U);
        uint32_t last_raw = 0U;
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &last_raw);
        if (ack != DAP_TRANSFER_OK) {
            goto swd_err;
        }
        uint32_t last_addr = run->base_addr + (uint32_t)(run->count - 1U) * (uint32_t)run->size;
        out_vals[run->start_idx + run->count - 1U] = last_raw >> ((last_addr & 3U) * 8U);
    }
    return true;

swd_err:
    if (err_var_idx_out != NULL) {
        *err_var_idx_out = err_idx;
    }
    if (err_ack_out != NULL) {
        *err_ack_out = ack;
    }
    {
        uint32_t abort_val = 0x1EU;
        (void)swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val);
        g_swd_last_csw = UINT32_MAX;
        g_swd_tar_dirty = true;
    }
    return false;
}

static void service_inline_mem_op(void)
{
    unsigned int irq = osal_irq_lock();
    if (g_mem_op_state != MEM_OP_PENDING) {
        osal_irq_restore(irq);
        return;
    }
    g_mem_op_state = MEM_OP_RUNNING;
    stream_mem_op_t op = g_mem_op;
    osal_irq_restore(irq);

    uint8_t ack = DAP_TRANSFER_OK;
    bool ok = false;
    bool switched_ap = (op.ap_index != g_cfg.ap_index);
    uint32_t shift = (op.addr & 3U) * 8U;
    uint32_t csw = (g_cfg.csw_base & ~0x3FU) | AP_CSW_ADDRINC_OFF | csw_size_code(op.size);

    if (switched_ap) {
        uint32_t sel = ((uint32_t)op.ap_index << 24U);
        ack = swd_xfer_retry(SWD_REQ_DP_SELECT_WR, &sel);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        g_swd_last_csw = UINT32_MAX;
    }
    if (csw != g_swd_last_csw) {
        uint32_t csw_wr = csw;
        ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw_wr);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        g_swd_last_csw = csw;
    }
    {
        uint32_t addr = op.addr;
        ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
    }
    if (op.op == STREAM_MEM_OP_WRITE) {
        uint32_t wval = op.value << shift;
        ack = swd_xfer_retry(SWD_REQ_AP_DRW_WR, &wval);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        uint32_t dummy = 0U;
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &dummy);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        ok = true;
    } else {
        ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        uint32_t raw = 0U;
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &raw);
        if (ack != DAP_TRANSFER_OK) {
            goto done;
        }
        uint32_t val = raw >> shift;
        if (op.size == 1U) {
            val &= 0xFFU;
        } else if (op.size == 2U) {
            val &= 0xFFFFU;
        }
        op.value = val;
        ok = true;
    }

done:
    if (!ok) {
        uint32_t abort_val = 0x1EU;
        (void)swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val);
        g_swd_last_csw = UINT32_MAX;
    }
    if (switched_ap) {
        uint32_t restore_sel = ((uint32_t)g_cfg.ap_index << 24U);
        (void)swd_xfer_retry(SWD_REQ_DP_SELECT_WR, &restore_sel);
        g_swd_last_csw = UINT32_MAX;
    }
    g_swd_tar_dirty = true;
    op.ack = ack;
    op.ok = ok;

    irq = osal_irq_lock();
    g_mem_op = op;
    g_mem_op_state = MEM_OP_DONE;
    osal_irq_restore(irq);
    osal_sem_up(&g_stream_mem_op_done);
}

static void signal_tx_task(void)
{
    unsigned int irq = osal_irq_lock();
    bool need_up = !g_tx_sem_signaled;
    if (need_up) {
        g_tx_sem_signaled = true;
    }
    osal_irq_restore(irq);
    if (need_up) {
        osal_sem_up(&g_stream_tx_sem);
    }
}

STREAM_HOT_FUNC static void commit_batch(uint16_t session_id, uint32_t frame_seq, uint32_t first_idx,
                                         uint64_t base_ts_us, uint16_t sample_count, uint8_t record_bytes,
                                         uint8_t var_count, uint8_t batch_flags, uint16_t payload_len)
{
    uint32_t head = g_tx_head;
    uint32_t tail = g_tx_tail;
    if ((head - tail) >= STREAM_TX_RING_SLOTS) {
        g_stats.batches_dropped_ring++;
        g_ring_drop_pending = true;
        return;
    }
    if (g_ring_drop_pending) {
        batch_flags |= STREAM_BATCH_FLAG_RING_DROP;
        g_ring_drop_pending = false;
    }
    g_build_buf[0] = STREAM_PROTO_VERSION;
    g_build_buf[1] = batch_flags;
    wr_u16_le(g_build_buf + 2U, session_id);
    wr_u32_le(g_build_buf + 4U, frame_seq);
    wr_u32_le(g_build_buf + 8U, first_idx);
    wr_u64_le(g_build_buf + 12U, base_ts_us);
    wr_u16_le(g_build_buf + 20U, sample_count);
    g_build_buf[22] = record_bytes;
    g_build_buf[23] = var_count;

    g_stats.batches_built++;

    stream_tx_slot_t *slot = &g_tx_ring[head & STREAM_TX_RING_MASK];
    slot->generation = g_cfg.generation;
    slot->len = payload_len;
    slot->seq = (uint16_t)(frame_seq & 0xFFFFU);
    (void)memcpy(slot->data, g_build_buf, payload_len);
    __asm__ volatile("" ::: "memory");
    g_tx_head = head + 1U;
    signal_tx_task();
}

/* Called under the control mutex after both workers have relinquished the session. */
static bool finish_stream_locked(void)
{
    if (!g_stream_session_active) {
        return true;
    }
    if (g_stream_running || g_stream_sampler_busy || g_tx_tail != g_tx_head ||
        (g_cfg.transport.sink == E528H_STREAM_SINK_UART && !e528h_dap_bin_stream_tx_idle())) {
        return false;
    }

    unsigned int irq = osal_irq_lock();
    bool aborted = g_stream_tx_abort;
    bool keep_connected = !aborted && (g_cfg.flags & STREAM_FLAG_KEEP_CONNECTED) != 0U;
    g_stream_session_active = false;
    osal_irq_restore(irq);
    if (g_cfg.port_acquired) {
        e528h_dap_release_port_for_stream(g_cfg.transport, keep_connected, aborted);
    }
    if (g_cfg.wired_sle_paused) {
        e528h_dap_sle_set_wired_busy(false);
    }
    return true;
}

static int stream_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (g_tx_tail == g_tx_head) {
            if (g_stream_session_active && !g_stream_running && !g_stream_sampler_busy &&
                osal_mutex_trylock(&g_stream_ctrl_mutex)) {
                (void)finish_stream_locked();
                osal_mutex_unlock(&g_stream_ctrl_mutex);
            }
            unsigned int irq = osal_irq_lock();
            if (g_tx_tail == g_tx_head) {
                g_tx_sem_signaled = false;
                osal_irq_restore(irq);
                (void)osal_sem_down_timeout(&g_stream_tx_sem, 50U);
                continue;
            }
            osal_irq_restore(irq);
        }

        while (g_tx_tail != g_tx_head) {
            uint32_t tail = g_tx_tail;
            stream_tx_slot_t *slot = &g_tx_ring[tail & STREAM_TX_RING_MASK];
            uint32_t generation = slot->generation;
            e528h_dap_session_t transport = g_cfg.transport;
            bool ok = false;
            if (!g_stream_tx_abort) {
                if (transport.sink == E528H_STREAM_SINK_SLE) {
                    ok = e528h_dap_sle_send_stream(transport.generation, slot->seq, slot->data, slot->len,
                                                  &g_stats.sle_credit_waits, &g_stream_tx_abort);
                } else if (transport.sink == E528H_STREAM_SINK_WIFI) {
                    ok = e528h_dap_wifi_send_stream(transport.generation, slot->seq, slot->data, slot->len,
                                                   &g_stream_tx_abort);
                } else {
                    ok = e528h_dap_bin_send_stream(slot->seq, slot->data, slot->len, &g_stream_tx_abort);
                }
            }
            if (generation != g_cfg.generation) {
                break;
            }
            if (ok) {
                g_stats.batches_sent++;
            } else {
                g_stats.batches_dropped_tx++;
            }
            __asm__ volatile("" ::: "memory");
            g_tx_tail = tail + 1U;
        }
    }
    return 0;
}

STREAM_HOT_FUNC static void append_sample_to_batch(uint8_t *dst, const stream_cfg_t *cfg,
                                                   uint64_t ts_us, uint64_t prev_ts_us,
                                                   uint16_t count_in_batch,
                                                   const uint32_t vals[E528H_STREAM_MAX_VARS])
{
    uint8_t *p = dst;
    if ((cfg->flags & STREAM_FLAG_DELTA_TS) != 0U) {
        uint16_t dt = (count_in_batch == 0U) ? 0U : (uint16_t)(ts_us - prev_ts_us);
        wr_u16_le(p, dt);
        p += 2U;
    } else {
        wr_u32_le(p, (uint32_t)(ts_us & 0xFFFFFFFFULL));
        p += 4U;
    }
    for (uint8_t i = 0U; i < cfg->var_count; i++) {
        uint32_t v = vals[i];
        uint8_t sz = cfg->vars[i].size;
        if (sz == 4U) {
            wr_u32_le(p, v);
            p += 4U;
        } else if (sz == 2U) {
            wr_u16_le(p, (uint16_t)(v & 0xFFFFU));
            p += 2U;
        } else {
            *p++ = (uint8_t)(v & 0xFFU);
        }
    }
}

static void stop_sampling(bool abort);

static bool stream_keepalive_expired(uint64_t now)
{
    uint64_t ka_us = g_cfg.keepalive_us;
    if (ka_us == 0ULL) {
        return false;
    }
    unsigned int irq = osal_irq_lock();
    uint64_t latest = g_last_keepalive_us;
    osal_irq_restore(irq);
    uint64_t transport_rx = 0ULL;
    if (g_cfg.transport.sink == E528H_STREAM_SINK_UART) {
        transport_rx = e528h_dap_bin_last_rx_us();
    } else if (g_cfg.transport.sink == E528H_STREAM_SINK_WIFI) {
        transport_rx = e528h_dap_wifi_last_rx_us();
    } else if (g_cfg.transport.sink == E528H_STREAM_SINK_SLE) {
        transport_rx = e528h_dap_sle_last_rx_us();
    }
    if (transport_rx > latest) {
        latest = transport_rx;
    }
    return now >= latest && (now - latest) >= ka_us;
}

STREAM_HOT_FUNC static int stream_sampler_task(void *arg)
{
    (void)arg;
    for (;;) {
        unsigned int irq = osal_irq_lock();
        bool running = g_stream_running;
        g_stream_sampler_busy = running;
        osal_irq_restore(irq);
        if (!running) {
            (void)osal_sem_down_timeout(&g_stream_tick_sem, 100U);
            continue;
        }

        uint32_t frame_seq = 0U;
        uint32_t first_idx = 0U;
        uint64_t base_ts_us = 0ULL;
        uint64_t prev_ts_us = 0ULL;
        uint16_t count_in_batch = 0U;
        uint16_t write_pos = STREAM_BATCH_HDR_SIZE;
        uint8_t base_batch_flags = ((g_cfg.flags & STREAM_FLAG_DELTA_TS) != 0U) ? STREAM_BATCH_FLAG_DELTA_TS : 0U;
        uint8_t batch_flags = base_batch_flags;
        uint32_t consec_overrun = 0U;
        uint32_t consec_swd_err = 0U;
        uint64_t last_reconnect_us = 0ULL;
        uint32_t synth_seq = 0U;

        while (g_stream_running) {
            if (g_mem_op_state == MEM_OP_PENDING) {
                service_inline_mem_op();
            }
            unsigned int irq = osal_irq_lock();
            uint32_t pending = g_tick_pending;
            if (pending > 0U) {
                g_tick_pending = 0U;
                osal_irq_restore(irq);
            } else {
                g_tick_sem_signaled = false;
                osal_irq_restore(irq);
                consec_overrun = 0U;
                uint64_t idle_now = uapi_tcxo_get_us();
                if (stream_keepalive_expired(idle_now)) {
                    irq = osal_irq_lock();
                    stop_sampling(true);
                    osal_irq_restore(irq);
                    break;
                }
                if (count_in_batch > 0U && (idle_now - base_ts_us) >= g_cfg.max_flush_us) {
                    commit_batch(g_cfg.session_id, frame_seq++, first_idx, base_ts_us, count_in_batch,
                                 g_cfg.record_bytes, g_cfg.var_count, batch_flags, write_pos);
                    count_in_batch = 0U;
                    write_pos = STREAM_BATCH_HDR_SIZE;
                    batch_flags = base_batch_flags;
                }
                (void)osal_sem_down_timeout(&g_stream_tick_sem, 10U);
                continue;
            }

            if (pending > 1U) {
                g_stats.samples_dropped_overrun += (pending - 1U);
                batch_flags |= STREAM_BATCH_FLAG_OVERRUN;
                consec_overrun++;
            } else {
                consec_overrun = 0U;
            }

            uint64_t t0 = uapi_tcxo_get_us();
            bool ok = true;
            uint8_t err_var_idx = 0xFFU;
            uint8_t err_ack = 0U;
            if ((g_cfg.flags & STREAM_FLAG_SYNTHETIC) != 0U) {
                for (uint8_t i = 0U; i < g_cfg.var_count; i++) {
                    g_sample_vals[i] = synth_seq + ((uint32_t)i << 24U);
                }
                synth_seq++;
            } else {
                ok = sample_once_swd(&g_cfg, g_sample_vals, &err_var_idx, &err_ack);
            }
            uint64_t t1 = uapi_tcxo_get_us();
            uint32_t dur = (uint32_t)(t1 - t0);

            if (!ok) {
                g_stats.swd_errors++;
                g_stats.last_err_var_idx = err_var_idx;
                g_stats.last_err_ack = err_ack;
                batch_flags |= STREAM_BATCH_FLAG_SWD_ERR;
                if (consec_swd_err < UINT32_MAX) {
                    consec_swd_err++;
                }
                if ((g_cfg.flags & STREAM_FLAG_AUTO_ATTACH) != 0U &&
                    consec_swd_err >= STREAM_RECONNECT_ERR_THRESH &&
                    (t0 - last_reconnect_us) >= STREAM_RECONNECT_MIN_INTERVAL_US) {
                    last_reconnect_us = t0;
                    uint32_t new_dpidr = 0U;
                    if (swd_prepare_target(&g_cfg, &new_dpidr)) {
                        g_cfg.dpidr = new_dpidr;
                        consec_swd_err = 0U;
                    }
                }
                if ((g_cfg.flags & STREAM_FLAG_SKIP_SWD_ERR) != 0U) {
                    if (count_in_batch > 0U && (t0 - base_ts_us) >= g_cfg.max_flush_us) {
                        commit_batch(g_cfg.session_id, frame_seq++, first_idx, base_ts_us, count_in_batch,
                                     g_cfg.record_bytes, g_cfg.var_count, batch_flags, write_pos);
                        count_in_batch = 0U;
                        write_pos = STREAM_BATCH_HDR_SIZE;
                        batch_flags = base_batch_flags;
                    }
                    if (stream_keepalive_expired(t0)) {
                        irq = osal_irq_lock();
                        stop_sampling(true);
                        osal_irq_restore(irq);
                        break;
                    }
                    if (consec_overrun >= STREAM_CONSEC_OVERRUN_YIELD) {
                        consec_overrun = 0U;
                        osal_msleep(1U);
                    }
                    continue;
                }
                for (uint8_t i = 0U; i < g_cfg.var_count; i++) {
                    g_sample_vals[i] = 0U;
                }
            } else {
                consec_swd_err = 0U;
            }

            if (g_stats.samples_captured == 0U) {
                g_stats.start_ts_us = t0;
                g_stats.swd_read_us_min = dur;
                g_stats.swd_read_us_max = dur;
            } else {
                if (dur < g_stats.swd_read_us_min) {
                    g_stats.swd_read_us_min = dur;
                }
                if (dur > g_stats.swd_read_us_max) {
                    g_stats.swd_read_us_max = dur;
                }
            }
            g_stats.swd_read_us_sum += dur;
            g_stats.last_ts_us = t0;
            uint32_t sample_idx = g_stats.samples_captured++;

            /* If delta-us mode would overflow 16-bit delta, flush current batch first. */
            if (count_in_batch > 0U && (g_cfg.flags & STREAM_FLAG_DELTA_TS) != 0U &&
                (t0 - prev_ts_us) > 65535ULL) {
                commit_batch(g_cfg.session_id, frame_seq++, first_idx, base_ts_us, count_in_batch,
                             g_cfg.record_bytes, g_cfg.var_count, batch_flags, write_pos);
                count_in_batch = 0U;
                write_pos = STREAM_BATCH_HDR_SIZE;
                batch_flags = base_batch_flags;
            }

            if (count_in_batch == 0U) {
                first_idx = sample_idx;
                base_ts_us = t0;
            }

            append_sample_to_batch(g_build_buf + write_pos, &g_cfg, t0, prev_ts_us, count_in_batch, g_sample_vals);
            write_pos = (uint16_t)(write_pos + g_cfg.record_bytes);
            count_in_batch++;
            prev_ts_us = t0;

            bool full = (count_in_batch >= g_cfg.samples_per_batch);
            bool flush_due = (count_in_batch > 0U) && ((t0 - base_ts_us) >= g_cfg.max_flush_us);
            if (full || flush_due) {
                commit_batch(g_cfg.session_id, frame_seq++, first_idx, base_ts_us, count_in_batch,
                             g_cfg.record_bytes, g_cfg.var_count, batch_flags, write_pos);
                count_in_batch = 0U;
                write_pos = STREAM_BATCH_HDR_SIZE;
                batch_flags = base_batch_flags;
                if (stream_keepalive_expired(t0)) {
                    irq = osal_irq_lock();
                    stop_sampling(true);
                    osal_irq_restore(irq);
                    break;
                }
                /* Yield briefly when TX ring is >=50% full so sender/SLE/Wi-Fi tasks do not starve. */
                if ((g_tx_head - g_tx_tail) >= (STREAM_TX_RING_SLOTS / 2U)) {
                    osal_msleep(1U);
                }
            }

            /* Guardrail: if requested rate saturates 100% CPU, briefly yield to keep SLE & WDT healthy. */
            if (consec_overrun >= STREAM_CONSEC_OVERRUN_YIELD) {
                consec_overrun = 0U;
                osal_msleep(1U);
            }
        }

        if (g_mem_op_state == MEM_OP_PENDING) {
            irq = osal_irq_lock();
            if (g_mem_op_state == MEM_OP_PENDING) {
                g_mem_op.ok = false;
                g_mem_op.ack = 0U;
                g_mem_op_state = MEM_OP_DONE;
                osal_irq_restore(irq);
                osal_sem_up(&g_stream_mem_op_done);
            } else {
                osal_irq_restore(irq);
            }
        }

        /* Session ended: flush any remaining partial batch with FINAL flag. */
        if (count_in_batch > 0U) {
            commit_batch(g_cfg.session_id, frame_seq++, first_idx, base_ts_us, count_in_batch,
                         g_cfg.record_bytes, g_cfg.var_count,
                         (uint8_t)(batch_flags | STREAM_BATCH_FLAG_FINAL), write_pos);
        }

        g_stream_sampler_busy = false;
        signal_tx_task();
    }
    return 0;
}

static uint16_t build_stats_rsp(uint8_t subcmd, uint8_t status, uint8_t rsp[DAP_PACKET_SIZE])
{
    (void)memset(rsp, 0, STREAM_STATS_RSP_SIZE);
    uint32_t captured = g_stats.samples_captured;
    uint32_t avg_us = (captured > 0U) ? (uint32_t)(g_stats.swd_read_us_sum / captured) : 0U;

    rsp[0] = subcmd;
    rsp[1] = status;
    rsp[2] = g_stream_running ? 1U : 0U;
    rsp[3] = g_cfg.var_count;
    wr_u16_le(rsp + 4U, g_cfg.session_id);
    rsp[6] = g_stats.last_err_var_idx;
    rsp[7] = g_stats.last_err_ack;
    wr_u32_le(rsp + 8U, captured);
    wr_u32_le(rsp + 12U, g_stats.samples_dropped_overrun);
    wr_u32_le(rsp + 16U, g_stats.batches_built);
    wr_u32_le(rsp + 20U, g_stats.batches_sent);
    wr_u32_le(rsp + 24U, g_stats.batches_dropped_tx + g_stats.batches_dropped_ring);
    wr_u32_le(rsp + 28U, g_stats.swd_errors);
    wr_u32_le(rsp + 32U, captured > 0U ? g_stats.swd_read_us_min : 0U);
    wr_u32_le(rsp + 36U, captured > 0U ? g_stats.swd_read_us_max : 0U);
    wr_u32_le(rsp + 40U, avg_us);
    wr_u32_le(rsp + 44U, g_stats.sle_credit_waits);
    wr_u64_le(rsp + 48U, g_stats.start_ts_us);
    wr_u64_le(rsp + 56U, g_stats.last_ts_us);
    return STREAM_STATS_RSP_SIZE;
}

static void stop_sampling(bool abort)
{
    hw_timer2_stop();
    g_stream_running = false;
    g_tick_pending = 0U;
    if (abort) {
        g_stream_tx_abort = true;
        if (g_cfg.transport.sink == E528H_STREAM_SINK_UART) {
            e528h_dap_bin_abort_stream_tx();
        }
    }
    osal_sem_up(&g_stream_tick_sem);
    signal_tx_task();
}

static bool stop_stream_locked(bool abort)
{
    if (!g_stream_session_active) {
        return true;
    }
    unsigned int irq = osal_irq_lock();
    stop_sampling(abort);
    osal_irq_restore(irq);
    uint64_t deadline = uapi_tcxo_get_us() + STREAM_STOP_TIMEOUT_US;
    while (!finish_stream_locked()) {
        if (uapi_tcxo_get_us() >= deadline) {
            return false;
        }
        osal_msleep(2U);
    }
    return true;
}

static uint16_t fail_stream_start(const stream_cfg_t *cfg, uint8_t *rsp, uint8_t status)
{
    if (cfg->port_acquired) {
        e528h_dap_release_port_for_stream(cfg->transport, false, false);
    }
    if (cfg->wired_sle_paused) {
        e528h_dap_sle_set_wired_busy(false);
    }
    rsp[1] = status;
    return STREAM_START_RSP_SIZE;
}

static uint16_t handle_start_locked(const uint8_t *req, uint16_t req_len,
                                    uint8_t rsp[DAP_PACKET_SIZE], e528h_dap_session_t session)
{
    (void)memset(rsp, 0, STREAM_START_RSP_SIZE);
    rsp[0] = STREAM_SUBCMD_START;

    if (req_len < STREAM_START_REQ_HDR_SIZE) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return STREAM_START_RSP_SIZE;
    }

    uint8_t version = req[1];
    uint8_t flags = req[2];
    uint8_t var_count = req[3];
    uint32_t sample_rate_hz = rd_u32_le(req + 4U);
    uint32_t swd_clock_hz = rd_u32_le(req + 8U);
    uint16_t max_batch_bytes = rd_u16_le(req + 12U);
    uint16_t max_flush_ms = rd_u16_le(req + 14U);
    uint8_t ap_index = req[16];
    uint16_t keepalive_ms = rd_u16_le(req + 18U);
    uint32_t csw_base = rd_u32_le(req + 20U);

    if (version != STREAM_PROTO_VERSION || var_count == 0U || var_count > E528H_STREAM_MAX_VARS ||
        sample_rate_hz == 0U || sample_rate_hz > STREAM_MAX_RATE_HZ ||
        (swd_clock_hz != 0U && (swd_clock_hz < STREAM_MIN_SWD_HZ || swd_clock_hz > STREAM_MAX_SWD_HZ))) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return STREAM_START_RSP_SIZE;
    }
    uint16_t expected_len = (uint16_t)(STREAM_START_REQ_HDR_SIZE + (uint16_t)var_count * STREAM_VAR_DESC_SIZE);
    if (req_len < expected_len) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return STREAM_START_RSP_SIZE;
    }

    if (max_batch_bytes == 0U) {
        max_batch_bytes = E528H_STREAM_DEFAULT_BATCH_BYTES;
    }
    if (max_batch_bytes < STREAM_MIN_BATCH_BYTES || max_batch_bytes > E528H_STREAM_MAX_PAYLOAD) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return STREAM_START_RSP_SIZE;
    }
    if (max_flush_ms == 0U) {
        max_flush_ms = STREAM_DEFAULT_FLUSH_MS;
    }
    if (max_flush_ms > STREAM_MAX_FLUSH_MS) {
        max_flush_ms = STREAM_MAX_FLUSH_MS;
    }

    /* Staged under g_stream_ctrl_mutex to avoid allocating ~1 KB on caller task stacks (e.g. Wi-Fi cmd). */
    stream_cfg_t *cfg = &g_staged_cfg;
    (void)memset(cfg, 0, sizeof(*cfg));
    cfg->flags = flags;
    cfg->var_count = var_count;
    cfg->sample_rate_hz = sample_rate_hz;
    cfg->swd_clock_hz = swd_clock_hz;
    cfg->ap_index = ap_index;
    cfg->csw_base = (csw_base == 0U) ? AP_CSW_DEFAULT_BASE : csw_base;
    cfg->max_batch_bytes = max_batch_bytes;
    cfg->max_flush_us = (uint32_t)max_flush_ms * 1000U;
    if (keepalive_ms != 0U && keepalive_ms < STREAM_KEEPALIVE_MIN_MS) {
        keepalive_ms = STREAM_KEEPALIVE_MIN_MS;
    }
    cfg->keepalive_us = (uint64_t)keepalive_ms * 1000ULL;
    cfg->transport = session;

    uint16_t data_bytes = 0U;
    for (uint8_t i = 0U; i < var_count; i++) {
        const uint8_t *vp = req + STREAM_START_REQ_HDR_SIZE + (size_t)i * STREAM_VAR_DESC_SIZE;
        uint32_t addr = rd_u32_le(vp);
        uint8_t sz = vp[4];
        uint8_t vflags = vp[5];
        if (sz != 1U && sz != 2U && sz != 4U) {
            rsp[1] = STREAM_STATUS_PARAM_ERR;
            return STREAM_START_RSP_SIZE;
        }
        if ((vflags & STREAM_VAR_FLAG_DP_REG) != 0U) {
            if (sz != 4U || (addr & 3U) != 0U || addr > 0x0CU) {
                rsp[1] = STREAM_STATUS_PARAM_ERR;
                return STREAM_START_RSP_SIZE;
            }
        } else if ((sz == 2U && (addr & 1U) != 0U) || (sz == 4U && (addr & 3U) != 0U)) {
            rsp[1] = STREAM_STATUS_PARAM_ERR;
            return STREAM_START_RSP_SIZE;
        }
        cfg->vars[i].addr = addr;
        cfg->vars[i].size = sz;
        cfg->vars[i].flags = vflags;
        data_bytes = (uint16_t)(data_bytes + sz);
    }

    uint16_t ts_bytes = ((flags & STREAM_FLAG_DELTA_TS) != 0U) ? 2U : 4U;
    if ((uint32_t)ts_bytes + (uint32_t)data_bytes > 255U) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return STREAM_START_RSP_SIZE;
    }
    cfg->record_bytes = (uint8_t)(ts_bytes + data_bytes);
    uint16_t avail = (uint16_t)(max_batch_bytes - STREAM_BATCH_HDR_SIZE);
    cfg->samples_per_batch = (uint16_t)(avail / cfg->record_bytes);
    if (cfg->samples_per_batch == 0U) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return STREAM_START_RSP_SIZE;
    }

    cfg->port_acquired = (flags & STREAM_FLAG_SYNTHETIC) == 0U;
    if (!e528h_dap_session_is_current(session) ||
        (session.sink == E528H_STREAM_SINK_UART && !e528h_dap_bin_stream_available())) {
        rsp[1] = STREAM_STATUS_BUSY;
        return STREAM_START_RSP_SIZE;
    }
    if (!finish_stream_locked() &&
        (!cfg->port_acquired || !e528h_dap_higher_priority(session.sink, g_cfg.transport.sink) ||
         !e528h_dap_higher_priority(session.sink, e528h_dap_port_owner()) || !stop_stream_locked(true))) {
        rsp[1] = STREAM_STATUS_BUSY;
        return STREAM_START_RSP_SIZE;
    }
    if (cfg->port_acquired && !e528h_dap_acquire_port_for_stream(session)) {
        rsp[1] = STREAM_STATUS_BUSY;
        return STREAM_START_RSP_SIZE;
    }

    compile_read_plan(cfg);

    uint32_t dpidr = 0U;
    if (!swd_prepare_target(cfg, &dpidr)) {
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

    if (session.sink == E528H_STREAM_SINK_UART && cfg->port_acquired) {
        e528h_dap_sle_set_wired_busy(true);
        cfg->wired_sle_paused = true;
    }
    if (!hw_timer2_start(load_ticks)) {
        return fail_stream_start(cfg, rsp, STREAM_STATUS_TIMER_FAIL);
    }

    g_next_session_id++;
    if (g_next_session_id == 0U) {
        g_next_session_id = 1U;
    }
    cfg->session_id = g_next_session_id;
    cfg->generation = ++g_next_generation;

    if (session.sink == E528H_STREAM_SINK_UART) {
        e528h_dap_bin_reset_stream_tx();
    }

    (void)memset(&g_stats, 0, sizeof(g_stats));
    g_stats.last_err_var_idx = 0xFFU;
    g_cfg = *cfg;
    unsigned int irq = osal_irq_lock();
    if (!e528h_dap_session_is_current(session)) {
        hw_timer2_stop();
        osal_irq_restore(irq);
        return fail_stream_start(cfg, rsp, STREAM_STATUS_BUSY);
    }
    g_tx_head = 0U;
    g_tx_tail = 0U;
    g_tick_pending = 0U;
    g_tick_sem_signaled = false;
    g_last_keepalive_us = uapi_tcxo_get_us();
    g_ring_drop_pending = false;
    g_mem_op_state = MEM_OP_IDLE;
    g_stream_tx_abort = false;
    g_stream_session_active = true;
    g_stream_running = true;
    osal_irq_restore(irq);
    osal_sem_up(&g_stream_tick_sem);

    uint16_t batch_payload_bytes = (uint16_t)(STREAM_BATCH_HDR_SIZE +
                                              (uint16_t)(cfg->samples_per_batch * cfg->record_bytes));
    uint32_t actual_rate_mhz = (uint32_t)(((uint64_t)timer_clk * 1000ULL + (uint64_t)(load_ticks / 2U)) /
                                          (uint64_t)load_ticks);

    rsp[0] = STREAM_SUBCMD_START;
    rsp[1] = STREAM_STATUS_OK;
    rsp[2] = cfg->record_bytes;
    rsp[3] = 0U;
    wr_u16_le(rsp + 4U, cfg->samples_per_batch);
    wr_u16_le(rsp + 6U, batch_payload_bytes);
    wr_u16_le(rsp + 8U, cfg->session_id);
    wr_u16_le(rsp + 10U, 0U);
    wr_u32_le(rsp + 12U, dpidr);
    wr_u32_le(rsp + 16U, timer_clk);
    wr_u32_le(rsp + 20U, load_ticks);
    wr_u32_le(rsp + 24U, actual_rate_mhz);
    wr_u32_le(rsp + 28U, cfg->single_mem_fast ? cfg->single_mem_csw : cfg->csw_base);
    return STREAM_START_RSP_SIZE;
}

static uint16_t handle_mem_op_locked(const uint8_t *req, uint16_t req_len,
                                      uint8_t rsp[DAP_PACKET_SIZE], e528h_dap_session_t session)
{
    (void)memset(rsp, 0, STREAM_MEM_OP_RSP_SIZE);
    rsp[0] = STREAM_SUBCMD_MEM_OP;
    if (req_len < STREAM_MEM_OP_REQ_SIZE) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return STREAM_MEM_OP_RSP_SIZE;
    }
    uint8_t op = req[1];
    uint8_t size = req[2];
    uint8_t ap_index = req[3];
    uint32_t addr = rd_u32_le(req + 4U);
    uint32_t value = rd_u32_le(req + 8U);
    rsp[2] = size;
    wr_u32_le(rsp + 4U, addr);
    if ((op != STREAM_MEM_OP_READ && op != STREAM_MEM_OP_WRITE) ||
        (size != 1U && size != 2U && size != 4U) ||
        (size == 2U && (addr & 1U) != 0U) ||
        (size == 4U && (addr & 3U) != 0U)) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return STREAM_MEM_OP_RSP_SIZE;
    }
    if (!g_stream_running || !g_stream_session_active || !e528h_dap_same_session(g_cfg.transport, session)) {
        rsp[1] = STREAM_STATUS_BUSY;
        return STREAM_MEM_OP_RSP_SIZE;
    }
    if ((g_cfg.flags & STREAM_FLAG_SYNTHETIC) != 0U) {
        rsp[1] = STREAM_STATUS_PARAM_ERR;
        return STREAM_MEM_OP_RSP_SIZE;
    }

    while (osal_sem_down_timeout(&g_stream_mem_op_done, 0U) == OSAL_SUCCESS) {
    }
    unsigned int irq = osal_irq_lock();
    if (!g_stream_running || g_mem_op_state != MEM_OP_IDLE) {
        osal_irq_restore(irq);
        rsp[1] = STREAM_STATUS_BUSY;
        return STREAM_MEM_OP_RSP_SIZE;
    }
    g_last_keepalive_us = uapi_tcxo_get_us();
    g_mem_op = (stream_mem_op_t){
        .op = op, .size = size, .ap_index = ap_index, .ack = 0U, .addr = addr, .value = value, .ok = false,
    };
    g_mem_op_state = MEM_OP_PENDING;
    osal_irq_restore(irq);

    osal_sem_up(&g_stream_tick_sem);
    (void)osal_sem_down_timeout(&g_stream_mem_op_done, STREAM_MEM_OP_TIMEOUT_MS);

    irq = osal_irq_lock();
    if (g_mem_op_state == MEM_OP_PENDING) {
        g_mem_op_state = MEM_OP_IDLE;
        osal_irq_restore(irq);
        rsp[1] = STREAM_STATUS_STOP_TIMEOUT;
        return STREAM_MEM_OP_RSP_SIZE;
    }
    osal_irq_restore(irq);

    uint64_t wait_deadline = uapi_tcxo_get_us() + 50000ULL;
    while (g_mem_op_state == MEM_OP_RUNNING && uapi_tcxo_get_us() < wait_deadline) {
        osal_msleep(1U);
    }
    irq = osal_irq_lock();
    stream_mem_op_t res = g_mem_op;
    bool finished = (g_mem_op_state == MEM_OP_DONE);
    if (finished) {
        g_mem_op_state = MEM_OP_IDLE;
    }
    osal_irq_restore(irq);

    if (!finished) {
        rsp[1] = STREAM_STATUS_STOP_TIMEOUT;
        return STREAM_MEM_OP_RSP_SIZE;
    }
    rsp[1] = res.ok ? STREAM_STATUS_OK : STREAM_STATUS_SWD_FAIL;
    rsp[3] = res.ack;
    wr_u32_le(rsp + 8U, res.value);
    return STREAM_MEM_OP_RSP_SIZE;
}

uint16_t e528h_dap_stream_handle_ctrl(const uint8_t *req, uint16_t req_len,
                                      uint8_t rsp[DAP_PACKET_SIZE], e528h_dap_session_t session)
{
    if (req == NULL || req_len == 0U || rsp == NULL) {
        return 0U;
    }
    if (!g_stream_ready) {
        if (req[0] == STREAM_SUBCMD_START) {
            (void)memset(rsp, 0, STREAM_START_RSP_SIZE);
            rsp[0] = req[0];
            rsp[1] = STREAM_STATUS_UNAVAILABLE;
            return STREAM_START_RSP_SIZE;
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
            if (!g_stream_session_active || e528h_dap_same_session(g_cfg.transport, session)) {
                status = stop_stream_locked(false) ? STREAM_STATUS_OK : STREAM_STATUS_STOP_TIMEOUT;
            }
            rsp_len = build_stats_rsp(STREAM_SUBCMD_STOP, status, rsp);
            break;
        }
        case STREAM_SUBCMD_STATS:
            if (g_stream_session_active && e528h_dap_same_session(g_cfg.transport, session)) {
                unsigned int irq = osal_irq_lock();
                g_last_keepalive_us = uapi_tcxo_get_us();
                osal_irq_restore(irq);
            }
            rsp_len = build_stats_rsp(STREAM_SUBCMD_STATS, STREAM_STATUS_OK, rsp);
            break;
        case STREAM_SUBCMD_MEM_OP:
            rsp_len = handle_mem_op_locked(req, req_len, rsp, session);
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
    unsigned int irq = osal_irq_lock();
    if (g_stream_session_active && e528h_dap_same_session(g_cfg.transport, session)) {
        stop_sampling(true);
    }
    osal_irq_restore(irq);
}

bool e528h_dap_stream_force_stop(e528h_dap_session_t session)
{
    if (!g_stream_ready) {
        return true;
    }
    (void)osal_mutex_lock(&g_stream_ctrl_mutex);
    bool stopped = !g_stream_session_active || !e528h_dap_same_session(g_cfg.transport, session) ||
                   stop_stream_locked(true);
    osal_mutex_unlock(&g_stream_ctrl_mutex);
    return stopped;
}

bool e528h_dap_stream_is_ready(void)
{
    return g_stream_ready;
}

bool e528h_dap_stream_session_active(e528h_dap_session_t session)
{
    unsigned int irq = osal_irq_lock();
    bool active = g_stream_session_active && e528h_dap_same_session(g_cfg.transport, session);
    osal_irq_restore(irq);
    return active;
}

e528h_stream_sink_t e528h_dap_stream_running_sink(void)
{
    unsigned int irq = osal_irq_lock();
    e528h_stream_sink_t sink = g_stream_running ? g_cfg.transport.sink : E528H_DAP_NONE;
    osal_irq_restore(irq);
    return sink;
}

uint32_t e528h_dap_stream_rate_hz(void)
{
    unsigned int irq = osal_irq_lock();
    uint32_t rate = g_stream_running ? g_cfg.sample_rate_hz : 0U;
    osal_irq_restore(irq);
    return rate;
}

void e528h_dap_stream_start_tasks(void)
{
    if (osal_mutex_init(&g_stream_ctrl_mutex) != OSAL_SUCCESS) {
        return;
    }
    if (osal_sem_init(&g_stream_tick_sem, 0) != OSAL_SUCCESS) {
        osal_mutex_destroy(&g_stream_ctrl_mutex);
        return;
    }
    if (osal_sem_init(&g_stream_tx_sem, 0) != OSAL_SUCCESS) {
        osal_sem_destroy(&g_stream_tick_sem);
        osal_mutex_destroy(&g_stream_ctrl_mutex);
        return;
    }
    if (osal_sem_init(&g_stream_mem_op_done, 0) != OSAL_SUCCESS) {
        osal_sem_destroy(&g_stream_tx_sem);
        osal_sem_destroy(&g_stream_tick_sem);
        osal_mutex_destroy(&g_stream_ctrl_mutex);
        return;
    }

    osal_kthread_lock();
    osal_task *samp_task = osal_kthread_create(stream_sampler_task, NULL, "E528hSamp", 0x1000);
    osal_task *tx_task = osal_kthread_create(stream_tx_task, NULL, "E528hStrmTx", 0x1400);
    if (samp_task != NULL && tx_task != NULL) {
        osal_kthread_set_priority(samp_task, 10);
        osal_kthread_set_priority(tx_task, 16);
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
        osal_sem_destroy(&g_stream_mem_op_done);
        osal_sem_destroy(&g_stream_tx_sem);
        osal_sem_destroy(&g_stream_tick_sem);
        osal_mutex_destroy(&g_stream_ctrl_mutex);
        osal_printk("E528H STREAM: could not start sampler and sender\r\n");
    }
    osal_kthread_unlock();
}
