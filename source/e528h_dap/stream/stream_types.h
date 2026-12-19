/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_STREAM_TYPES_H
#define E528H_STREAM_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "core/session.h"
#include "DAP_config.h"

#define E528H_STREAM_PROTO_VERSION 1U

/* Start request flags */
#define E528H_STREAM_FLAG_DELTA_TS (1U << 0U)
#define E528H_STREAM_FLAG_AUTO_ATTACH (1U << 1U)
#define E528H_STREAM_FLAG_KEEP_CONNECTED (1U << 2U)
#define E528H_STREAM_FLAG_SYNTHETIC (1U << 3U)
#define E528H_STREAM_FLAG_SKIP_SWD_ERR (1U << 4U)
#define E528H_STREAM_FLAG_AUTO_MAX_RATE (1U << 5U)
#define E528H_STREAM_FLAG_ISOLATE_FAULT (1U << 6U)

/* Per-variable flags */
#define E528H_STREAM_VAR_FLAG_DP_REG (1U << 0U)

/* Batch header flags */
#define E528H_STREAM_BATCH_FLAG_DELTA_TS (1U << 0U)
#define E528H_STREAM_BATCH_FLAG_FINAL (1U << 1U)
#define E528H_STREAM_BATCH_FLAG_OVERRUN (1U << 2U)
#define E528H_STREAM_BATCH_FLAG_SWD_ERR (1U << 3U)
#define E528H_STREAM_BATCH_FLAG_RING_DROP (1U << 4U)
#define E528H_STREAM_BATCH_FLAG_FAULT_ISOLATED (1U << 5U)
#define E528H_STREAM_BATCH_FLAG_FAULT_MASK (1U << 6U)
#define E528H_STREAM_FAULT_TRAILER_SIZE 10U

#define E528H_STREAM_START_REQ_HDR_SIZE 24U
#define E528H_STREAM_VAR_DESC_SIZE 8U
#define E528H_STREAM_START_RSP_SIZE 32U
#define E528H_STREAM_STATS_RSP_SIZE 64U
#define E528H_STREAM_STATS_STG1_SIZE 24U
#define E528H_STREAM_STATS_STG2_SIZE 32U
#define E528H_STREAM_STATS_EXT_RSP_SIZE (E528H_STREAM_STATS_RSP_SIZE + E528H_STREAM_STATS_STG2_SIZE)
#define E528H_STREAM_BATCH_HDR_SIZE 24U
#define E528H_STREAM_MEM_OP_REQ_SIZE 12U
#define E528H_STREAM_MEM_OP_RSP_SIZE 12U
#define E528H_STREAM_MEM_OP_READ 0U
#define E528H_STREAM_MEM_OP_WRITE 1U
#define E528H_STREAM_MEM_OP_EXPECT 2U
#define E528H_STREAM_MEM_OP_TIMEOUT_MS 250U
#define E528H_STREAM_MEM_BATCH_MAX_OPS 64U
#define E528H_STREAM_MEM_BATCH_REQ_HDR_SIZE 4U
#define E528H_STREAM_MEM_BATCH_ENTRY_SIZE 10U
#define E528H_STREAM_MEM_BATCH_RSP_HDR_SIZE 4U
#define E528H_STREAM_MEM_BATCH_TIMEOUT_MS 350U

#define E528H_STREAM_MIN_BATCH_BYTES 64U
#define E528H_STREAM_DEFAULT_FLUSH_MS 20U
#define E528H_STREAM_MAX_FLUSH_MS 5000U
#define E528H_STREAM_MAX_RATE_HZ 100000U
#define E528H_STREAM_MIN_SWD_HZ 10000U
#define E528H_STREAM_MAX_SWD_HZ 20000000U
#define E528H_STREAM_DEFAULT_CPU_MHZ (CPU_CLOCK / 1000000U)
#define E528H_STREAM_HIGH_RATE_POLL_HZ 30000U
#define E528H_STREAM_POLL_SLICE_US 400U
#define E528H_STREAM_POLL_COOLDOWN_US 600U
#define E528H_STREAM_MAX_UNYIELDED_US 4000U
#define E528H_STREAM_TX_YIELD_MIN_US 1000U
#define E528H_STREAM_TX_YIELD_SLEEP_US 500U
#define E528H_STREAM_GUARD_YIELD_SLEEP_US 800U
#define E528H_STREAM_RX_YIELD_SLEEP_US 500U
#define E528H_STREAM_RX_YIELD_MIN_US 2000U
#define E528H_STREAM_SINGLE_PIPE_MIN_HZ 500U
#define E528H_STREAM_ANCHOR_MAX_US 8000000U
#define E528H_STREAM_WIFI_COALESCE_MAX 4U
#define E528H_STREAM_SRAM_REGION_START 0x20000000U
#define E528H_STREAM_SRAM_REGION_END 0x40000000U

#define E528H_STREAM_TX_RING_SLOTS 16U
#define E528H_STREAM_TX_RING_MASK (E528H_STREAM_TX_RING_SLOTS - 1U)
#define E528H_STREAM_STOP_TIMEOUT_US 800000ULL
#define E528H_STREAM_KEEPALIVE_MIN_MS 500U
#define E528H_STREAM_KEEPALIVE_CHECK_INTERVAL_US 100000ULL
#define E528H_STREAM_CONSEC_OVERRUN_YIELD 64U
#define E528H_STREAM_RECONNECT_ERR_THRESH 3U
#define E528H_STREAM_RECONNECT_MIN_INTERVAL_US 100000ULL

#ifndef E528H_STREAM_MAX_PAYLOAD
#define E528H_STREAM_MAX_PAYLOAD 1452U
#endif
#ifndef E528H_STREAM_DEFAULT_BATCH_BYTES
#define E528H_STREAM_DEFAULT_BATCH_BYTES 1200U
#endif
#ifndef E528H_STREAM_TX_HEADROOM
#define E528H_STREAM_TX_HEADROOM 8U
#endif
#ifndef E528H_STREAM_TX_TAILROOM
#define E528H_STREAM_TX_TAILROOM 2U
#endif
#ifndef E528H_STREAM_MAX_VARS
#define E528H_STREAM_MAX_VARS 48U
#endif

#define E528H_AP_CSW_DEFAULT_BASE 0x23000000U
#define E528H_AP_CSW_ADDRINC_OFF 0x00U
#define E528H_AP_CSW_ADDRINC_SINGLE 0x10U
#define E528H_AP_CSW_SIZE_8 0x00U
#define E528H_AP_CSW_SIZE_16 0x01U
#define E528H_AP_CSW_SIZE_32 0x02U

typedef struct {
    uint32_t addr;
    uint8_t size;
    uint8_t flags;
} e528h_stream_var_t;

typedef struct {
    uint32_t base_addr;
    uint32_t csw;
    uint8_t bus_offset;
    uint8_t count;
    uint8_t size;
    bool is_dp_reg;
} e528h_stream_read_run_t;

typedef struct {
    uint32_t generation;
    uint16_t len;
    uint16_t seq;
    /* Leading headroom lets Wi-Fi/SLE/UART frame in place with zero memcpy. */
    uint8_t raw[E528H_STREAM_TX_HEADROOM + E528H_STREAM_MAX_PAYLOAD + E528H_STREAM_TX_TAILROOM];
} e528h_stream_tx_slot_t;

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
    uint64_t faulted_var_mask;
    uint8_t var_bus_slot[E528H_STREAM_MAX_VARS];
    uint8_t var_bit_shift[E528H_STREAM_MAX_VARS];
    uint8_t bus_first_var[E528H_STREAM_MAX_VARS];
    e528h_stream_var_t vars[E528H_STREAM_MAX_VARS];
    e528h_stream_read_run_t runs[E528H_STREAM_MAX_VARS];
} e528h_stream_cfg_t;

typedef struct {
    uint64_t samples_captured;
    uint32_t samples_dropped_overrun;
    uint32_t batches_built;
    uint32_t batches_sent;
    uint32_t batches_dropped_ring;
    uint32_t batches_dropped_tx;
    uint32_t batches_dropped_preempt;
    uint32_t swd_errors;
    uint32_t swd_read_cyc_min;
    uint32_t swd_read_cyc_max;
    uint64_t swd_read_cyc_sum;
    uint32_t sle_credit_waits;
    uint32_t sle_credit_wait_us;
    uint64_t start_ts_us;
    uint64_t last_ts_us;
    uint8_t last_err_var_idx;
    uint8_t last_err_ack;
    uint64_t faulted_var_mask;
} e528h_stream_stats_t;

typedef enum {
    E528H_MEM_OP_IDLE = 0,
    E528H_MEM_OP_PENDING = 1,
    E528H_MEM_OP_RUNNING = 2,
    E528H_MEM_OP_DONE = 3,
} e528h_stream_mem_op_state_t;

typedef struct {
    uint32_t op_id;
    uint8_t op;
    uint8_t size;
    uint8_t ap_index;
    uint8_t ack;
    uint32_t addr;
    uint32_t value;
    bool ok;
} e528h_stream_mem_op_t;

typedef struct {
    uint32_t addr;
    uint32_t value;
    uint8_t op;
    uint8_t size;
} e528h_stream_mem_batch_entry_t;

typedef struct {
    uint32_t op_id;
    uint8_t count;
    uint8_t ap_index;
    uint8_t flags;
    uint8_t status;
    uint8_t completed_count;
    uint8_t last_ack;
    e528h_stream_mem_batch_entry_t ops[E528H_STREAM_MEM_BATCH_MAX_OPS];
    uint32_t values[E528H_STREAM_MEM_BATCH_MAX_OPS];
} e528h_stream_mem_batch_t;

static inline uint8_t *e528h_stream_slot_payload(e528h_stream_tx_slot_t *slot)
{
    return slot->raw + E528H_STREAM_TX_HEADROOM;
}

static inline uint16_t e528h_stream_rd_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8U);
}

static inline uint32_t e528h_stream_rd_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8U) | ((uint32_t)p[2] << 16U) | ((uint32_t)p[3] << 24U);
}

static inline void e528h_stream_wr_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8U) & 0xFFU);
}

static inline void e528h_stream_wr_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8U) & 0xFFU);
    p[2] = (uint8_t)((v >> 16U) & 0xFFU);
    p[3] = (uint8_t)((v >> 24U) & 0xFFU);
}

static inline void e528h_stream_wr_u64_le(uint8_t *p, uint64_t v)
{
    e528h_stream_wr_u32_le(p, (uint32_t)(v & 0xFFFFFFFFULL));
    e528h_stream_wr_u32_le(p + 4U, (uint32_t)(v >> 32U));
}

static inline uint32_t e528h_stream_csw_size_code(uint8_t size)
{
    if (size == 1U) {
        return E528H_AP_CSW_SIZE_8;
    }
    if (size == 2U) {
        return E528H_AP_CSW_SIZE_16;
    }
    return E528H_AP_CSW_SIZE_32;
}

#endif
