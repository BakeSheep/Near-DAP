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
#include "arch_encoding.h"
#include "chip_core_irq.h"
#include "DAP_config.h"
#include "DAP.h"
#include "e528h_dap_transport.h"
#include "platform_core.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "timer_porting.h"

#if defined(__GNUC__)
#define STREAM_ITCM_FUNC __attribute__((section(".patch.text.on.itcm"), noinline))
#define STREAM_HOT_FUNC __attribute__((section(".patch.text.on.sram")))
#else
#define STREAM_ITCM_FUNC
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
#define STREAM_MAX_RATE_HZ 100000U
#define STREAM_MIN_SWD_HZ 10000U
#define STREAM_MAX_SWD_HZ 20000000U
#define STREAM_DEFAULT_CPU_MHZ (CPU_CLOCK / 1000000U)
#define STREAM_HIGH_RATE_POLL_HZ 30000U
#define STREAM_POLL_SLICE_US 400U
#define STREAM_POLL_COOLDOWN_US 600U
#define STREAM_MAX_UNYIELDED_US 4000U
#define STREAM_RX_YIELD_MIN_US 2000U
#define STREAM_SINGLE_PIPE_MIN_HZ 500U
#define STREAM_ANCHOR_MAX_US 8000000U
#define STREAM_WIFI_COALESCE_MAX 4U
#define STREAM_SRAM_REGION_START 0x20000000U
#define STREAM_SRAM_REGION_END 0x40000000U

#define STREAM_TX_RING_SLOTS 16U
#define STREAM_TX_RING_MASK (STREAM_TX_RING_SLOTS - 1U)
#define STREAM_STOP_TIMEOUT_US 800000ULL
#define STREAM_KEEPALIVE_MIN_MS 500U
#define STREAM_CONSEC_OVERRUN_YIELD 64U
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
    uint8_t bus_offset;
    uint8_t count;
    uint8_t size;
    bool is_dp_reg;
} stream_read_run_t;

typedef struct {
    uint32_t generation;
    uint16_t len;
    uint16_t seq;
    /* Leading headroom lets Wi-Fi/SLE/UART frame in place with zero memcpy. */
    uint8_t raw[E528H_STREAM_TX_HEADROOM + E528H_STREAM_MAX_PAYLOAD + E528H_STREAM_TX_TAILROOM];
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
    uint8_t bus_val_count;
    uint8_t run_count;
    uint8_t var_bus_slot[E528H_STREAM_MAX_VARS];
    uint8_t var_bit_shift[E528H_STREAM_MAX_VARS];
    uint8_t bus_first_var[E528H_STREAM_MAX_VARS];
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
    uint32_t swd_read_cyc_min;
    uint32_t swd_read_cyc_max;
    uint64_t swd_read_cyc_sum;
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
static volatile bool g_tick_poll_active;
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

static uint32_t g_sample_vals[E528H_STREAM_MAX_VARS];
static bool g_swd_tar_dirty;
static uint32_t g_swd_last_csw;
static uint32_t g_cycles_per_us = STREAM_DEFAULT_CPU_MHZ;
static uint32_t g_us_mul = (uint32_t)((1ULL << 32U) / STREAM_DEFAULT_CPU_MHZ);
static bool g_cycles_calibrated;

static void calibrate_cycles_per_us(void)
{
    if (g_cycles_calibrated) {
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
            g_cycles_per_us = mhz;
            g_us_mul = (uint32_t)(((1ULL << 32U) + (mhz / 2U)) / mhz);
            g_cycles_calibrated = true;
        }
    }
}

static inline uint32_t cycles_to_us_fast(uint32_t cycles)
{
    return (uint32_t)(((uint64_t)cycles * (uint64_t)g_us_mul) >> 32U);
}

static inline uint8_t *tx_slot_payload(stream_tx_slot_t *slot)
{
    return slot->raw + E528H_STREAM_TX_HEADROOM;
}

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

STREAM_ITCM_FUNC static int stream_timer2_isr(int irq_num, void *arg)
{
    (void)irq_num;
    (void)arg;
    *TIMER2_REG_EOI = 1U;
    osal_irq_clear(TIMER_2_IRQN);
    if (!g_stream_running) {
        return 0;
    }
    g_tick_pending = g_tick_pending + 1U;
    if (!g_tick_poll_active && !g_tick_sem_signaled) {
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

static bool is_sram_reorderable(const stream_var_t *v)
{
    return (v->flags & STREAM_VAR_FLAG_DP_REG) == 0U &&
           v->addr >= STREAM_SRAM_REGION_START && v->addr < STREAM_SRAM_REGION_END;
}

typedef struct {
    uint32_t addr;
    uint8_t size;
    uint8_t orig_idx;
    bool is_dp_reg;
} plan_item_t;

static void compile_read_plan(stream_cfg_t *cfg)
{
    cfg->single_mem_fast = false;
    cfg->run_count = 0U;
    cfg->bus_val_count = cfg->var_count;
    for (uint8_t i = 0U; i < cfg->var_count; i++) {
        cfg->var_bus_slot[i] = i;
        cfg->var_bit_shift[i] = 0U;
        cfg->bus_first_var[i] = i;
    }

    if ((cfg->flags & STREAM_FLAG_SYNTHETIC) != 0U) {
        return;
    }

    if (cfg->var_count == 1U && (cfg->vars[0].flags & STREAM_VAR_FLAG_DP_REG) == 0U) {
        cfg->single_mem_fast = true;
        cfg->single_mem_addr = cfg->vars[0].addr;
        cfg->single_mem_size = cfg->vars[0].size;
        cfg->single_mem_shift = (uint8_t)((cfg->vars[0].addr & 3U) * 8U);
        cfg->single_mem_csw = (cfg->csw_base & ~0x3FU) | AP_CSW_ADDRINC_OFF | csw_size_code(cfg->vars[0].size);
        cfg->bus_val_count = 1U;
        return;
    }

    /* Partition into reorderable architectural SRAM reads (0x20000000..0x3FFFFFFF,
     * promoted to 32-bit aligned words and sorted to maximize AddrInc=Single bursts
     * and merge same-word u8/u16 fields) and fixed-order non-SRAM / peripheral / DP reads. */
    plan_item_t sram_items[E528H_STREAM_MAX_VARS];
    plan_item_t fixed_items[E528H_STREAM_MAX_VARS];
    uint8_t sram_cnt = 0U;
    uint8_t fixed_cnt = 0U;

    for (uint8_t i = 0U; i < cfg->var_count; i++) {
        const stream_var_t *v = &cfg->vars[i];
        bool is_dp = (v->flags & STREAM_VAR_FLAG_DP_REG) != 0U;
        if (is_sram_reorderable(v)) {
            plan_item_t it = {
                .addr = v->addr & ~3U,
                .size = 4U,
                .orig_idx = i,
                .is_dp_reg = false,
            };
            cfg->var_bit_shift[i] = (uint8_t)((v->addr & 3U) * 8U);
            /* Insertion-sort ascending by 32-bit aligned word address. */
            uint8_t pos = sram_cnt++;
            while (pos > 0U && sram_items[pos - 1U].addr > it.addr) {
                sram_items[pos] = sram_items[pos - 1U];
                pos--;
            }
            sram_items[pos] = it;
        } else {
            fixed_items[fixed_cnt++] = (plan_item_t){
                .addr = v->addr,
                .size = v->size,
                .orig_idx = i,
                .is_dp_reg = is_dp,
            };
            cfg->var_bit_shift[i] = is_dp ? 0U : (uint8_t)((v->addr & 3U) * 8U);
        }
    }

    uint8_t bus_slot = 0U;

    /* Emit deduplicated 32-bit SRAM runs (all share ADDRINC_SINGLE + SIZE_32 CSW). */
    uint8_t idx = 0U;
    while (idx < sram_cnt) {
        stream_read_run_t *run = &cfg->runs[cfg->run_count++];
        run->base_addr = sram_items[idx].addr;
        run->csw = (cfg->csw_base & ~0x3FU) | AP_CSW_ADDRINC_SINGLE | AP_CSW_SIZE_32;
        run->bus_offset = bus_slot;
        run->size = 4U;
        run->is_dp_reg = false;
        run->count = 0U;

        uint32_t page = run->base_addr & ~0x3FFU;
        uint32_t expected_addr = run->base_addr;
        while (idx < sram_cnt) {
            uint32_t cur_addr = sram_items[idx].addr;
            if (cur_addr != expected_addr || (cur_addr & ~0x3FFU) != page) {
                break;
            }
            uint8_t slot = bus_slot++;
            cfg->bus_first_var[slot] = sram_items[idx].orig_idx;
            while (idx < sram_cnt && sram_items[idx].addr == cur_addr) {
                cfg->var_bus_slot[sram_items[idx].orig_idx] = slot;
                idx++;
            }
            run->count++;
            expected_addr += 4U;
        }
    }

    /* Emit fixed-order non-SRAM / peripheral / DP runs.
     * Uniform AP_CSW_ADDRINC_SINGLE on all memory runs avoids redundant AP_CSW_WR
     * between single-item and multi-item runs of the same width since TAR is rewritten per run. */
    idx = 0U;
    while (idx < fixed_cnt) {
        stream_read_run_t *run = &cfg->runs[cfg->run_count++];
        run->base_addr = fixed_items[idx].addr;
        run->bus_offset = bus_slot;
        run->size = fixed_items[idx].size;
        run->is_dp_reg = fixed_items[idx].is_dp_reg;
        run->count = 1U;

        cfg->bus_first_var[bus_slot] = fixed_items[idx].orig_idx;
        cfg->var_bus_slot[fixed_items[idx].orig_idx] = bus_slot;
        bus_slot++;

        if (!run->is_dp_reg) {
            uint32_t page = run->base_addr & ~0x3FFU;
            while ((uint8_t)(idx + run->count) < fixed_cnt) {
                const plan_item_t *nxt = &fixed_items[idx + run->count];
                if (nxt->is_dp_reg || nxt->size != run->size) {
                    break;
                }
                uint32_t expected_addr = run->base_addr + (uint32_t)run->count * (uint32_t)run->size;
                if (nxt->addr != expected_addr || (nxt->addr & ~0x3FFU) != page) {
                    break;
                }
                cfg->bus_first_var[bus_slot] = nxt->orig_idx;
                cfg->var_bus_slot[nxt->orig_idx] = bus_slot;
                bus_slot++;
                run->count++;
            }
            run->csw = (cfg->csw_base & ~0x3FU) | AP_CSW_ADDRINC_SINGLE | csw_size_code(run->size);
        } else {
            run->csw = 0U;
        }
        idx = (uint8_t)(idx + run->count);
    }

    cfg->bus_val_count = bus_slot;
}

STREAM_HOT_FUNC static void swd_handle_error_cleanup(void)
{
    uint32_t abort_val = 0x1EU;
    (void)swd_xfer_retry(SWD_REQ_DP_ABORT_WR, &abort_val);
    g_swd_last_csw = UINT32_MAX;
    g_swd_tar_dirty = true;
}

STREAM_HOT_FUNC static bool single_swd_ensure_tar(const stream_cfg_t *cfg, uint8_t *err_ack_out)
{
    if (!g_swd_tar_dirty) {
        return true;
    }
    uint32_t csw = cfg->single_mem_csw;
    uint32_t addr = cfg->single_mem_addr;
    uint8_t ack = swd_xfer_retry(SWD_REQ_AP_CSW_WR, &csw);
    if (ack != DAP_TRANSFER_OK) {
        if (err_ack_out != NULL) {
            *err_ack_out = ack;
        }
        swd_handle_error_cleanup();
        return false;
    }
    ack = swd_xfer_retry(SWD_REQ_AP_TAR_WR, &addr);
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

STREAM_HOT_FUNC static bool single_swd_prime(const stream_cfg_t *cfg, uint8_t *err_ack_out)
{
    if (!single_swd_ensure_tar(cfg, err_ack_out)) {
        return false;
    }
    uint8_t ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, NULL);
    if (ack != DAP_TRANSFER_OK) {
        if (err_ack_out != NULL) {
            *err_ack_out = ack;
        }
        swd_handle_error_cleanup();
        return false;
    }
    return true;
}

STREAM_HOT_FUNC static bool single_swd_step(const stream_cfg_t *cfg, uint32_t *val_out, uint8_t *err_ack_out)
{
    uint32_t raw = 0U;
    uint8_t ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, &raw);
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

STREAM_HOT_FUNC static bool single_swd_flush(const stream_cfg_t *cfg, uint32_t *val_out, uint8_t *err_ack_out)
{
    uint32_t raw = 0U;
    uint8_t ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &raw);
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

STREAM_HOT_FUNC static bool sample_once_swd(const stream_cfg_t *cfg, uint32_t out_vals[E528H_STREAM_MAX_VARS],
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
        uint8_t base_slot = run->bus_offset;
        err_idx = cfg->bus_first_var[base_slot];
        if (run->is_dp_reg) {
            uint32_t req = (run->base_addr & 0x0CU) | DAP_TRANSFER_RnW;
            uint32_t raw = 0U;
            ack = swd_xfer_retry(req, &raw);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            out_vals[base_slot] = raw;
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
            uint8_t slot = (uint8_t)(base_slot + j - 1U);
            err_idx = cfg->bus_first_var[slot];
            uint32_t raw = 0U;
            ack = swd_xfer_retry(SWD_REQ_AP_DRW_RD, &raw);
            if (ack != DAP_TRANSFER_OK) {
                goto swd_err;
            }
            out_vals[slot] = raw;
        }
        uint8_t last_slot = (uint8_t)(base_slot + run->count - 1U);
        err_idx = cfg->bus_first_var[last_slot];
        uint32_t last_raw = 0U;
        ack = swd_xfer_retry(SWD_REQ_DP_RDBUFF_RD, &last_raw);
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
    /* Reserve 1 slot for the active in-place builder so head & MASK is never read concurrently. */
    if ((head - tail) >= (STREAM_TX_RING_SLOTS - 1U)) {
        g_stats.batches_dropped_ring++;
        g_ring_drop_pending = true;
        return;
    }
    if (g_ring_drop_pending) {
        batch_flags |= STREAM_BATCH_FLAG_RING_DROP;
        g_ring_drop_pending = false;
    }
    stream_tx_slot_t *slot = &g_tx_ring[head & STREAM_TX_RING_MASK];
    uint8_t *hdr = tx_slot_payload(slot);
    hdr[0] = STREAM_PROTO_VERSION;
    hdr[1] = batch_flags;
    wr_u16_le(hdr + 2U, session_id);
    wr_u32_le(hdr + 4U, frame_seq);
    wr_u32_le(hdr + 8U, first_idx);
    wr_u64_le(hdr + 12U, base_ts_us);
    wr_u16_le(hdr + 20U, sample_count);
    hdr[22] = record_bytes;
    hdr[23] = var_count;

    g_stats.batches_built++;

    slot->generation = g_cfg.generation;
    slot->len = payload_len;
    slot->seq = (uint16_t)(frame_seq & 0xFFFFU);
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
    if (g_cfg.transport.sink == E528H_STREAM_SINK_WIFI) {
        e528h_dap_wifi_set_stream_active(false);
    }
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
            uint32_t head = g_tx_head;
            stream_tx_slot_t *slot = &g_tx_ring[tail & STREAM_TX_RING_MASK];
            uint32_t generation = slot->generation;
            e528h_dap_session_t transport = g_cfg.transport;

            if (transport.sink == E528H_STREAM_SINK_WIFI) {
                uint8_t *payloads[STREAM_WIFI_COALESCE_MAX];
                uint16_t seqs[STREAM_WIFI_COALESCE_MAX];
                uint16_t lens[STREAM_WIFI_COALESCE_MAX];
                size_t batch_cnt = 0U;
                uint32_t avail = head - tail;
                if (avail > STREAM_WIFI_COALESCE_MAX) {
                    avail = STREAM_WIFI_COALESCE_MAX;
                }
                for (uint32_t k = 0U; k < avail; k++) {
                    stream_tx_slot_t *s = &g_tx_ring[(tail + k) & STREAM_TX_RING_MASK];
                    if (s->generation != generation) {
                        break;
                    }
                    payloads[batch_cnt] = tx_slot_payload(s);
                    seqs[batch_cnt] = s->seq;
                    lens[batch_cnt] = s->len;
                    batch_cnt++;
                }
                bool ok = false;
                if (!g_stream_tx_abort && batch_cnt > 0U) {
                    ok = e528h_dap_wifi_send_stream_batch(transport.generation, payloads, seqs, lens, batch_cnt,
                                                          &g_stream_tx_abort);
                }
                if (generation != g_cfg.generation) {
                    break;
                }
                if (ok) {
                    g_stats.batches_sent += (uint32_t)batch_cnt;
                } else {
                    g_stats.batches_dropped_tx += (uint32_t)batch_cnt;
                }
                __asm__ volatile("" ::: "memory");
                g_tx_tail = tail + (uint32_t)batch_cnt;
                continue;
            }

            bool ok = false;
            if (!g_stream_tx_abort) {
                uint8_t *payload = tx_slot_payload(slot);
                if (transport.sink == E528H_STREAM_SINK_SLE) {
                    ok = e528h_dap_sle_send_stream(transport.generation, slot->seq, payload, slot->len,
                                                   &g_stats.sle_credit_waits, &g_stream_tx_abort);
                } else {
                    ok = e528h_dap_bin_send_stream(slot->seq, payload, slot->len, &g_stream_tx_abort);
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
        uint32_t v = vals[cfg->var_bus_slot[i]] >> cfg->var_bit_shift[i];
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

STREAM_HOT_FUNC static bool flush_batch_if_nonempty(stream_batch_state_t *bs, const stream_cfg_t *cfg,
                                                    uint8_t extra_flags)
{
    if (bs->count_in_batch == 0U) {
        return false;
    }
    commit_batch(cfg->session_id, bs->frame_seq++, bs->first_idx, bs->base_ts_us, bs->count_in_batch,
                 cfg->record_bytes, cfg->var_count, (uint8_t)(bs->batch_flags | extra_flags), bs->write_pos);
    bs->build_buf = tx_slot_payload(&g_tx_ring[g_tx_head & STREAM_TX_RING_MASK]);
    bs->count_in_batch = 0U;
    bs->write_pos = STREAM_BATCH_HDR_SIZE;
    bs->batch_flags = bs->base_batch_flags;
    return true;
}

STREAM_HOT_FUNC static bool record_sample(stream_batch_state_t *bs, const stream_cfg_t *cfg,
                                          uint64_t ts_us, uint32_t dur_cyc,
                                          const uint32_t vals[E528H_STREAM_MAX_VARS])
{
    if (g_stats.samples_captured == 0U) {
        g_stats.start_ts_us = ts_us;
        g_stats.swd_read_cyc_min = dur_cyc;
        g_stats.swd_read_cyc_max = dur_cyc;
    } else {
        if (dur_cyc < g_stats.swd_read_cyc_min) {
            g_stats.swd_read_cyc_min = dur_cyc;
        }
        if (dur_cyc > g_stats.swd_read_cyc_max) {
            g_stats.swd_read_cyc_max = dur_cyc;
        }
    }
    g_stats.swd_read_cyc_sum += dur_cyc;
    g_stats.last_ts_us = ts_us;
    uint32_t sample_idx = g_stats.samples_captured++;

    /* If delta-us mode would overflow 16-bit delta, flush current batch first. */
    if (bs->count_in_batch > 0U && (cfg->flags & STREAM_FLAG_DELTA_TS) != 0U &&
        (ts_us - bs->prev_ts_us) > 65535ULL) {
        (void)flush_batch_if_nonempty(bs, cfg, 0U);
    }

    if (bs->count_in_batch == 0U) {
        bs->first_idx = sample_idx;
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

        uint8_t base_flags = ((g_cfg.flags & STREAM_FLAG_DELTA_TS) != 0U) ? STREAM_BATCH_FLAG_DELTA_TS : 0U;
        stream_batch_state_t bs = {
            .build_buf = tx_slot_payload(&g_tx_ring[g_tx_head & STREAM_TX_RING_MASK]),
            .frame_seq = 0U,
            .first_idx = 0U,
            .base_ts_us = 0ULL,
            .prev_ts_us = 0ULL,
            .count_in_batch = 0U,
            .write_pos = STREAM_BATCH_HDR_SIZE,
            .base_batch_flags = base_flags,
            .batch_flags = base_flags,
        };
        uint32_t consec_overrun = 0U;
        uint32_t consec_swd_err = 0U;
        uint64_t last_reconnect_us = 0ULL;
        uint64_t last_ka_check_us = 0ULL;
        uint32_t synth_seq = 0U;

        /* Per-batch TCXO anchor + intra-batch 1-cycle rdcycle() timestamps. */
        bool anchor_valid = false;
        uint64_t anchor_ts_us = 0ULL;
        uint32_t anchor_cyc = 0U;
        uint64_t last_t0_us = 0ULL;

        /* Single-variable ADIv5 cross-sample read pipelining (1 SWD txn/sample). */
        const bool single_pipe_en = g_cfg.single_mem_fast && (g_cfg.flags & STREAM_FLAG_SYNTHETIC) == 0U &&
                                    g_cfg.sample_rate_hz >= STREAM_SINGLE_PIPE_MIN_HZ;
        bool pipe_primed = false;
        uint64_t pipe_ts_us = 0ULL;

        const bool fast_sem_wait = (g_cfg.sample_rate_hz >= 200U);
        const bool high_rate_poll = (g_cfg.sample_rate_hz >= STREAM_HIGH_RATE_POLL_HZ);
        const bool is_wired_uart = (g_cfg.transport.sink == E528H_STREAM_SINK_UART);
        const uint32_t poll_slice_cycles = STREAM_POLL_SLICE_US * g_cycles_per_us;
        const uint32_t poll_cooldown_cycles = STREAM_POLL_COOLDOWN_US * g_cycles_per_us;
        const uint32_t max_unyielded_cycles = STREAM_MAX_UNYIELDED_US * g_cycles_per_us;
        const uint32_t rx_yield_min_cycles = STREAM_RX_YIELD_MIN_US * g_cycles_per_us;
        const uint32_t anchor_max_cycles = STREAM_ANCHOR_MAX_US * g_cycles_per_us;
        uint32_t init_cyc = (uint32_t)rdcycle();
        uint32_t poll_window_start_cyc = init_cyc;
        uint32_t poll_cooldown_start_cyc = init_cyc;
        uint32_t last_yield_cyc = init_cyc;
        uint32_t last_rx_yield_cyc = init_cyc - rx_yield_min_cycles;
        bool in_poll_cooldown = false;

        while (g_stream_running) {
            if (g_mem_op_state == MEM_OP_PENDING) {
                g_tick_poll_active = false;
                if (pipe_primed) {
                    uint8_t flush_ack = 0U;
                    uint32_t c_start = (uint32_t)rdcycle();
                    bool ok_flush = single_swd_flush(&g_cfg, &g_sample_vals[0], &flush_ack);
                    uint32_t dur_cyc = (uint32_t)rdcycle() - c_start;
                    pipe_primed = false;
                    if (ok_flush) {
                        (void)record_sample(&bs, &g_cfg, pipe_ts_us, dur_cyc, g_sample_vals);
                    }
                }
                service_inline_mem_op();
                poll_window_start_cyc = (uint32_t)rdcycle();
                in_poll_cooldown = false;
            }

            if (is_wired_uart && e528h_dap_bin_rx_pending()) {
                uint32_t rx_now = (uint32_t)rdcycle();
                if ((rx_now - last_rx_yield_cyc) >= rx_yield_min_cycles) {
                    g_tick_poll_active = false;
                    osal_msleep(1U);
                    uint32_t after_cyc = (uint32_t)rdcycle();
                    last_rx_yield_cyc = after_cyc;
                    last_yield_cyc = after_cyc;
                    poll_window_start_cyc = after_cyc;
                    in_poll_cooldown = false;
                    continue;
                }
            }

            uint32_t pending = g_tick_pending;
            if (pending == 0U) {
                uint32_t poll_now = (uint32_t)rdcycle();
                if (in_poll_cooldown && (poll_now - poll_cooldown_start_cyc) >= poll_cooldown_cycles) {
                    in_poll_cooldown = false;
                    poll_window_start_cyc = poll_now;
                }
                if (high_rate_poll && !in_poll_cooldown && g_tx_tail == g_tx_head &&
                    g_mem_op_state != MEM_OP_PENDING && !(is_wired_uart && e528h_dap_bin_rx_pending()) &&
                    (poll_now - poll_window_start_cyc) < poll_slice_cycles) {
                    g_tick_poll_active = true;
                    while (g_tick_pending == 0U && g_stream_running && g_mem_op_state != MEM_OP_PENDING) {
                        if (g_tx_tail != g_tx_head || (is_wired_uart && e528h_dap_bin_rx_pending())) {
                            break;
                        }
                        if (((uint32_t)rdcycle() - poll_window_start_cyc) >= poll_slice_cycles) {
                            in_poll_cooldown = true;
                            poll_cooldown_start_cyc = (uint32_t)rdcycle();
                            break;
                        }
                    }
                    if (g_tick_pending != 0U) {
                        irq = osal_irq_lock();
                        pending = g_tick_pending;
                        g_tick_pending = 0U;
                        osal_irq_restore(irq);
                        goto have_tick;
                    }
                } else if (high_rate_poll && !in_poll_cooldown &&
                           (poll_now - poll_window_start_cyc) >= poll_slice_cycles) {
                    in_poll_cooldown = true;
                    poll_cooldown_start_cyc = poll_now;
                }

                irq = osal_irq_lock();
                g_tick_poll_active = false;
                pending = g_tick_pending;
                if (pending > 0U) {
                    g_tick_pending = 0U;
                    osal_irq_restore(irq);
                } else {
                    g_tick_sem_signaled = false;
                    osal_irq_restore(irq);
                    consec_overrun = 0U;
                    if (fast_sem_wait) {
                        (void)osal_sem_down(&g_stream_tick_sem);
                    } else {
                        int sem_ret = osal_sem_down_timeout(&g_stream_tick_sem, 10U);
                        if (sem_ret != OSAL_SUCCESS && g_stream_running) {
                            uint64_t idle_now = uapi_tcxo_get_us();
                            if (stream_keepalive_expired(idle_now)) {
                                irq = osal_irq_lock();
                                stop_sampling(true);
                                osal_irq_restore(irq);
                                break;
                            }
                            if (bs.count_in_batch > 0U && (idle_now - bs.base_ts_us) >= g_cfg.max_flush_us) {
                                (void)flush_batch_if_nonempty(&bs, &g_cfg, 0U);
                                anchor_valid = false;
                            }
                        }
                    }
                    last_yield_cyc = (uint32_t)rdcycle();
                    continue;
                }
            } else {
                irq = osal_irq_lock();
                pending = g_tick_pending;
                g_tick_pending = 0U;
                osal_irq_restore(irq);
            }

        have_tick:
            if (pending > 1U) {
                g_stats.samples_dropped_overrun += (pending - 1U);
                bs.batch_flags |= STREAM_BATCH_FLAG_OVERRUN;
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

            bool ok = true;
            uint8_t err_var_idx = 0xFFU;
            uint8_t err_ack = 0U;
            uint64_t sample_ts = t0;

            if ((g_cfg.flags & STREAM_FLAG_SYNTHETIC) != 0U) {
                for (uint8_t i = 0U; i < g_cfg.var_count; i++) {
                    g_sample_vals[i] = synth_seq + ((uint32_t)i << 24U);
                }
                synth_seq++;
            } else if (single_pipe_en) {
                if (!pipe_primed) {
                    ok = single_swd_prime(&g_cfg, &err_ack);
                    if (ok) {
                        pipe_primed = true;
                        pipe_ts_us = t0;
                        consec_swd_err = 0U;
                        continue;
                    }
                    err_var_idx = 0U;
                } else {
                    sample_ts = pipe_ts_us;
                    ok = single_swd_step(&g_cfg, &g_sample_vals[0], &err_ack);
                    if (ok) {
                        pipe_ts_us = t0;
                    } else {
                        pipe_primed = false;
                        err_var_idx = 0U;
                    }
                }
            } else {
                ok = sample_once_swd(&g_cfg, g_sample_vals, &err_var_idx, &err_ack);
            }
            uint32_t dur_cyc = (uint32_t)rdcycle() - c0;

            if (!ok) {
                g_stats.swd_errors++;
                g_stats.last_err_var_idx = err_var_idx;
                g_stats.last_err_ack = err_ack;
                bs.batch_flags |= STREAM_BATCH_FLAG_SWD_ERR;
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
                    if (bs.count_in_batch > 0U && (t0 - bs.base_ts_us) >= g_cfg.max_flush_us) {
                        (void)flush_batch_if_nonempty(&bs, &g_cfg, 0U);
                        anchor_valid = false;
                    }
                    if ((t0 - last_ka_check_us) >= 100000ULL) {
                        last_ka_check_us = t0;
                        if (stream_keepalive_expired(t0)) {
                            irq = osal_irq_lock();
                            stop_sampling(true);
                            osal_irq_restore(irq);
                            break;
                        }
                    }
                    if (consec_overrun >= STREAM_CONSEC_OVERRUN_YIELD ||
                        ((uint32_t)rdcycle() - last_yield_cyc) >= max_unyielded_cycles) {
                        consec_overrun = 0U;
                        g_tick_poll_active = false;
                        osal_msleep(1U);
                        uint32_t after_cyc = (uint32_t)rdcycle();
                        last_yield_cyc = after_cyc;
                        poll_window_start_cyc = after_cyc;
                        in_poll_cooldown = false;
                    }
                    continue;
                }
                for (uint8_t i = 0U; i < g_cfg.bus_val_count; i++) {
                    g_sample_vals[i] = 0U;
                }
            } else {
                consec_swd_err = 0U;
            }

            if (record_sample(&bs, &g_cfg, sample_ts, dur_cyc, g_sample_vals)) {
                anchor_valid = false;
                if (stream_keepalive_expired(sample_ts)) {
                    irq = osal_irq_lock();
                    stop_sampling(true);
                    osal_irq_restore(irq);
                    break;
                }
                /* Yield briefly when TX ring is >=75% full so sender/SLE/Wi-Fi tasks do not starve. */
                if ((g_tx_head - g_tx_tail) >= ((STREAM_TX_RING_SLOTS * 3U) / 4U)) {
                    g_tick_poll_active = false;
                    osal_msleep(1U);
                    uint32_t after_cyc = (uint32_t)rdcycle();
                    last_yield_cyc = after_cyc;
                    poll_window_start_cyc = after_cyc;
                    in_poll_cooldown = false;
                }
            }

            /* Guardrail: if requested rate saturates 100% CPU (including pending==1 back-to-back ticks),
             * briefly yield at least every STREAM_MAX_UNYIELDED_US so SLE/Wi-Fi/UART control tasks & WDT never starve. */
            if (consec_overrun >= STREAM_CONSEC_OVERRUN_YIELD ||
                ((uint32_t)rdcycle() - last_yield_cyc) >= max_unyielded_cycles) {
                consec_overrun = 0U;
                g_tick_poll_active = false;
                osal_msleep(1U);
                uint32_t after_cyc = (uint32_t)rdcycle();
                last_yield_cyc = after_cyc;
                poll_window_start_cyc = after_cyc;
                in_poll_cooldown = false;
            }
        }

        g_tick_poll_active = false;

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

        /* Drain the final primed single-variable posted read before flushing FINAL batch. */
        if (pipe_primed && !g_stream_tx_abort) {
            uint8_t flush_ack = 0U;
            uint32_t c_start = (uint32_t)rdcycle();
            if (single_swd_flush(&g_cfg, &g_sample_vals[0], &flush_ack)) {
                uint32_t dur_cyc = (uint32_t)rdcycle() - c_start;
                (void)record_sample(&bs, &g_cfg, pipe_ts_us, dur_cyc, g_sample_vals);
            }
        }

        /* Session ended: flush any remaining partial batch with FINAL flag. */
        (void)flush_batch_if_nonempty(&bs, &g_cfg, STREAM_BATCH_FLAG_FINAL);

        g_stream_sampler_busy = false;
        signal_tx_task();
    }
    return 0;
}

static uint16_t build_stats_rsp(uint8_t subcmd, uint8_t status, uint8_t rsp[DAP_PACKET_SIZE])
{
    (void)memset(rsp, 0, STREAM_STATS_RSP_SIZE);
    uint32_t captured = g_stats.samples_captured;
    uint32_t cpu_mhz = g_cycles_per_us > 0U ? g_cycles_per_us : STREAM_DEFAULT_CPU_MHZ;
    uint32_t min_us = (captured > 0U) ? ((g_stats.swd_read_cyc_min + (cpu_mhz / 2U)) / cpu_mhz) : 0U;
    uint32_t max_us = (captured > 0U) ? ((g_stats.swd_read_cyc_max + (cpu_mhz / 2U)) / cpu_mhz) : 0U;
    uint32_t avg_us =
        (captured > 0U) ? (uint32_t)(((g_stats.swd_read_cyc_sum / captured) + (cpu_mhz / 2U)) / cpu_mhz) : 0U;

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
    wr_u32_le(rsp + 32U, min_us);
    wr_u32_le(rsp + 36U, max_us);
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
    g_tick_poll_active = false;
    g_tick_pending = 0U;
    if (g_cfg.transport.sink == E528H_STREAM_SINK_WIFI) {
        e528h_dap_wifi_set_stream_active(false);
    }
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
        /* Preserve pre-existing DAP_Connect ownership when stream start fails (FW-M21). */
        e528h_dap_abort_stream_start(cfg->transport);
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

    calibrate_cycles_per_us();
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
    g_tick_poll_active = false;
    g_last_keepalive_us = uapi_tcxo_get_us();
    g_ring_drop_pending = false;
    g_mem_op_state = MEM_OP_IDLE;
    g_stream_tx_abort = false;
    g_stream_session_active = true;
    g_stream_running = true;
    if (session.sink == E528H_STREAM_SINK_WIFI) {
        e528h_dap_wifi_set_stream_active(true);
    }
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

void e528h_dap_stream_request_graceful_stop(e528h_dap_session_t session)
{
    unsigned int irq = osal_irq_lock();
    if (g_stream_session_active && g_stream_running && e528h_dap_same_session(g_cfg.transport, session)) {
        stop_sampling(false);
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
        /* Drain TX batches right below E528hSamp and above bt_sdk(12)/bth_sdk(13)/interactive DAP(14). */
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
        osal_sem_destroy(&g_stream_mem_op_done);
        osal_sem_destroy(&g_stream_tx_sem);
        osal_sem_destroy(&g_stream_tick_sem);
        osal_mutex_destroy(&g_stream_ctrl_mutex);
        osal_printk("E528H STREAM: could not start sampler and sender\r\n");
    }
    osal_kthread_unlock();
}
