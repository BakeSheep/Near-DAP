/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "fake_osal.h"
#include "stream/read_plan.h"
#include "stream/tx.h"
#include "test_assert.h"

static void test_tx_queue_backlog_coalesce_and_preempt_stats(void)
{
    fake_osal_reset();
    e528h_stream_tx_queue_t q;
    e528h_stream_stats_t st;
    (void)memset(&q, 0, sizeof(q));
    (void)memset(&st, 0, sizeof(st));
    st.last_err_var_idx = 0xFFU;
    e528h_stream_tx_queue_reset(&q, 7U);

    /* Fill all 15 usable slots (1 reserved for active builder). */
    for (uint32_t i = 0U; i < E528H_STREAM_TX_RING_SLOTS - 1U; i++) {
        uint8_t flags = (i == 14U) ? E528H_STREAM_BATCH_FLAG_FINAL : 0U;
        TEST_CHECK(e528h_stream_tx_queue_commit(&q, 1U, i, i * 10U, 1000ULL + i * 100ULL, 10U, 8U, 1U, flags, 104U,
                                                &st));
    }
    TEST_CHECK(e528h_stream_tx_queue_depth(&q) == 15U);
    TEST_CHECK(e528h_stream_tx_queue_should_yield(&q));
    /* P2.2: TX yield helper must NOT yield when sampler already slept on tick_sem recently. */
    TEST_CHECK(!e528h_stream_should_tx_yield(&q, 50000U, 240000U));
    TEST_CHECK(e528h_stream_should_tx_yield(&q, 240000U, 240000U));
    TEST_CHECK(st.batches_built == 15U && st.batches_dropped_ring == 0U);

    /* 16th commit drops on full ring and arms RING_DROP flag for next committed batch. */
    TEST_CHECK(!e528h_stream_tx_queue_commit(&q, 1U, 15U, 150U, 2500ULL, 10U, 8U, 1U, 0U, 104U, &st));
    TEST_CHECK(st.batches_dropped_ring == 1U);
    TEST_CHECK(q.ring_drop_pending);

    /* Wi-Fi coalescing peeks up to 4 slots of matching generation. */
    uint8_t *payloads[E528H_STREAM_WIFI_COALESCE_MAX];
    uint16_t seqs[E528H_STREAM_WIFI_COALESCE_MAX];
    uint16_t lens[E528H_STREAM_WIFI_COALESCE_MAX];
    size_t cnt = e528h_stream_tx_queue_peek_coalesce(&q, 7U, E528H_STREAM_WIFI_COALESCE_MAX, payloads, seqs, lens);
    TEST_CHECK(cnt == 4U);
    TEST_CHECK(seqs[0] == 0U && seqs[3] == 3U && lens[0] == 104U);

    /* Normal send updates batches_sent and advances tail. */
    e528h_stream_tx_queue_finish_send(&q, 7U, q.tail, (uint32_t)cnt, true, false, &st);
    TEST_CHECK(st.batches_sent == 4U && e528h_stream_tx_queue_depth(&q) == 11U);
    TEST_CHECK(!e528h_stream_tx_queue_should_yield(&q)); /* 11 < 12 (75% of 16). */

    /* Next commit succeeds and tags E528H_STREAM_BATCH_FLAG_RING_DROP in wire header. */
    uint32_t new_slot_idx = q.head & E528H_STREAM_TX_RING_MASK;
    TEST_CHECK(e528h_stream_tx_queue_commit(&q, 1U, 16U, 160U, 2600ULL, 5U, 8U, 1U, E528H_STREAM_BATCH_FLAG_FINAL, 64U,
                                            &st));
    const uint8_t *hdr = e528h_stream_slot_payload(&q.slots[new_slot_idx]);
    TEST_CHECK((hdr[1] & E528H_STREAM_BATCH_FLAG_RING_DROP) != 0U);
    TEST_CHECK((hdr[1] & E528H_STREAM_BATCH_FLAG_FINAL) != 0U);
    TEST_CHECK(!q.ring_drop_pending);

    /* Transport TX error increments batches_dropped_tx; preempt abort increments separate batches_dropped_preempt. */
    e528h_stream_tx_queue_finish_send(&q, 7U, q.tail, 2U, false, false, &st);
    e528h_stream_tx_queue_finish_send(&q, 7U, q.tail, 3U, false, true, &st);
    TEST_CHECK(st.batches_dropped_tx == 2U);
    TEST_CHECK(st.batches_dropped_preempt == 3U);

    /* Stale generation finish_send is ignored cleanly. */
    uint32_t tail_snapshot = q.tail;
    e528h_stream_tx_queue_finish_send(&q, 6U, tail_snapshot, 1U, true, false, &st);
    TEST_CHECK(q.tail == tail_snapshot && st.batches_sent == 4U);

    /* Wire 64-byte STREAM_STATS prefix + 32-byte STG2 segmented stage breakdown. */
    st.samples_captured = 100U;
    st.swd_read_cyc_min = 2400U;
    st.swd_read_cyc_max = 7200U;
    st.swd_read_cyc_sum = 480000ULL;
    st.sle_credit_waits = 7U;
    st.sle_credit_wait_us = 2850U;
    st.start_ts_us = 0x1122334455667788ULL;
    st.last_ts_us = 0x1122334455668899ULL;
    st.faulted_var_mask = 0x000000050000000AULL;

    uint8_t rsp[DAP_PACKET_SIZE];
    uint16_t rsp_len = e528h_stream_stats_encode(0x03U, 0U, true, 2U, 0x0042U, 240U, &st, rsp);
    TEST_CHECK(rsp_len == E528H_STREAM_STATS_EXT_RSP_SIZE);
    TEST_CHECK(rsp[0] == 0x03U && rsp[1] == 0U && rsp[2] == 1U && rsp[3] == 2U);
    TEST_CHECK(e528h_stream_rd_u16_le(rsp + 4U) == 0x0042U);
    TEST_CHECK(rsp[6] == 0xFFU);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 8U) == 100U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 20U) == 4U);
    /* Total dropped = ring(1) + tx(2) + preempt(3) = 6. */
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 24U) == 6U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 32U) == 10U); /* 2400 / 240 = 10 us */
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 36U) == 30U); /* 7200 / 240 = 30 us */
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 40U) == 20U); /* 480000 / 100 / 240 = 20 us */
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 44U) == 7U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 48U) == 0x55667788U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 52U) == 0x11223344U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 56U) == 0x55668899U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 60U) == 0x11223344U);
    /* Verify STG2 extension fields including faulted_var_mask. */
    TEST_CHECK(memcmp(rsp + 64U, "STG2", 4U) == 0);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 68U) == 1U);    /* batches_dropped_ring */
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 72U) == 2U);    /* batches_dropped_tx */
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 76U) == 3U);    /* batches_dropped_preempt */
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 80U) == 2850U); /* sle_credit_wait_us */
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 84U) == 4U);    /* sle_tx_submit_ok */
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 88U) == 0x0000000AU);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 92U) == 0x00000005U);
}

static uint32_t mock_target_read(uint32_t addr, uint8_t size, bool is_dp)
{
    if (is_dp) {
        return 0xD0000000U | addr;
    }
    /* Deterministic byte pattern where byte at address A equals ((A ^ (A >> 8)) & 0xFF). */
    uint32_t word = 0U;
    uint32_t base = addr & ~3U;
    for (uint32_t b = 0U; b < 4U; b++) {
        uint32_t a = base + b;
        uint32_t byte_val = (a ^ (a >> 8U) ^ 0x5AU) & 0xFFU;
        word |= (byte_val << (b * 8U));
    }
    /* ADIv5 MEM-AP lanes place sub-word reads in their corresponding byte lane of DRW. */
    uint32_t shift = (addr & 3U) * 8U;
    if (size == 1U) {
        return word & (0xFFU << shift);
    }
    if (size == 2U) {
        return word & (0xFFFFU << shift);
    }
    return word;
}

static uint32_t mask_for_size(uint8_t size)
{
    if (size == 1U) {
        return 0xFFU;
    }
    if (size == 2U) {
        return 0xFFFFU;
    }
    return 0xFFFFFFFFU;
}

static void test_fw_m20_read_plan_equivalence(void)
{
    /* Multi-variable mix: unsorted SRAM fields sharing words, 1 KiB TAR page boundary,
     * peripheral u8/u16/u32 fixed-order reads, Flash u16, and DP register. */
    e528h_stream_cfg_t cfg;
    (void)memset(&cfg, 0, sizeof(cfg));
    cfg.csw_base = E528H_AP_CSW_DEFAULT_BASE;
    const e528h_stream_var_t vars[] = {
        { 0x20000400U, 4U, 0U },                             /* SRAM page 1 start */
        { 0x20000002U, 2U, 0U },                             /* SRAM word 0 high u16 */
        { 0x20000000U, 1U, 0U },                             /* SRAM word 0 byte 0 (same word!) */
        { 0x20000001U, 1U, 0U },                             /* SRAM word 0 byte 1 (same word!) */
        { 0x20000004U, 4U, 0U },                             /* SRAM word 1 (contiguous burst with word 0) */
        { 0x200003FCU, 4U, 0U },                             /* SRAM page 0 end (must NOT merge with 0x20000400) */
        { 0x40010000U, 2U, 0U },                             /* Peripheral u16 (must preserve SIZE_16 & order) */
        { 0x40010002U, 2U, 0U },                             /* Peripheral u16 contiguous */
        { 0x40010005U, 1U, 0U },                             /* Peripheral u8 (must preserve SIZE_8) */
        { 0x08000000U, 4U, 0U },                             /* Flash u32 (non-SRAM fixed order) */
        { 0x00000004U, 4U, E528H_STREAM_VAR_FLAG_DP_REG },   /* DP CTRL/STAT */
    };
    cfg.var_count = (uint8_t)(sizeof(vars) / sizeof(vars[0]));
    (void)memcpy(cfg.vars, vars, sizeof(vars));

    e528h_stream_compile_read_plan(&cfg);
    TEST_CHECK(!cfg.single_mem_fast);

    /* Verify SRAM word merging: 3 sub-fields in 0x20000000 + 0x20000004 -> 1 run of 2 words. */
    TEST_CHECK(cfg.runs[0].base_addr == 0x20000000U && cfg.runs[0].count == 2U && cfg.runs[0].size == 4U);
    /* Verify 1 KiB TAR boundary split between 0x200003FC and 0x20000400! */
    TEST_CHECK(cfg.runs[1].base_addr == 0x200003FCU && cfg.runs[1].count == 1U);
    TEST_CHECK(cfg.runs[2].base_addr == 0x20000400U && cfg.runs[2].count == 1U);
    /* Verify peripheral runs preserve exact width (u16 burst of 2, then u8 of 1). */
    TEST_CHECK(cfg.runs[3].base_addr == 0x40010000U && cfg.runs[3].count == 2U && cfg.runs[3].size == 2U);
    TEST_CHECK((cfg.runs[3].csw & 0x07U) == E528H_AP_CSW_SIZE_16);
    TEST_CHECK(cfg.runs[4].base_addr == 0x40010005U && cfg.runs[4].count == 1U && cfg.runs[4].size == 1U);
    TEST_CHECK((cfg.runs[4].csw & 0x07U) == E528H_AP_CSW_SIZE_8);
    /* Verify DP register run. */
    TEST_CHECK(cfg.runs[cfg.run_count - 1U].is_dp_reg && cfg.runs[cfg.run_count - 1U].csw == 0U);

    /* Execute compiled plan against mock target and verify byte-for-byte equality with direct per-item reads! */
    uint32_t bus_vals[E528H_STREAM_MAX_VARS] = { 0 };
    for (uint8_t r = 0U; r < cfg.run_count; r++) {
        const e528h_stream_read_run_t *run = &cfg.runs[r];
        for (uint8_t j = 0U; j < run->count; j++) {
            uint32_t addr = run->base_addr + (uint32_t)j * (uint32_t)run->size;
            bus_vals[run->bus_offset + j] = mock_target_read(addr, run->size, run->is_dp_reg);
        }
    }
    for (uint8_t i = 0U; i < cfg.var_count; i++) {
        uint32_t plan_val = (bus_vals[cfg.var_bus_slot[i]] >> cfg.var_bit_shift[i]) & mask_for_size(cfg.vars[i].size);
        bool is_dp = (cfg.vars[i].flags & E528H_STREAM_VAR_FLAG_DP_REG) != 0U;
        uint32_t direct_shift = is_dp ? 0U : (uint32_t)((cfg.vars[i].addr & 3U) * 8U);
        uint32_t direct_val =
            (mock_target_read(cfg.vars[i].addr, cfg.vars[i].size, is_dp) >> direct_shift) &
            mask_for_size(cfg.vars[i].size);
        TEST_CHECK(plan_val == direct_val);
    }

    /* Single-variable path preserves exact width and shift. */
    e528h_stream_cfg_t single;
    (void)memset(&single, 0, sizeof(single));
    single.csw_base = E528H_AP_CSW_DEFAULT_BASE;
    single.var_count = 1U;
    single.vars[0] = (e528h_stream_var_t){ 0x20000102U, 2U, 0U };
    e528h_stream_compile_read_plan(&single);
    TEST_CHECK(single.single_mem_fast);
    TEST_CHECK(single.single_mem_addr == 0x20000102U);
    TEST_CHECK(single.single_mem_size == 2U && single.single_mem_shift == 16U);
    TEST_CHECK((single.single_mem_csw & 0x3FU) == (E528H_AP_CSW_ADDRINC_OFF | E528H_AP_CSW_SIZE_16));
}

static void test_row300_samples_captured_32bit_wraparound(void)
{
    /* Audit row 300: crossing 2^32 samples must preserve accurate avg/min/max us
     * without dividing by zero or overflowing while wire offset 8 emits low 32 bits. */
    e528h_stream_stats_t st;
    (void)memset(&st, 0, sizeof(st));
    st.last_err_var_idx = 0xFFU;
    st.swd_read_cyc_min = 2400U;  /* 10 us @ 240 MHz */
    st.swd_read_cyc_max = 7200U;  /* 30 us @ 240 MHz */

    uint8_t rsp[DAP_PACKET_SIZE];

    /* Exact 2^32 boundary: low 32 bits == 0, internal 64-bit count == 0x100000000ULL. */
    st.samples_captured = 0x100000000ULL;
    st.swd_read_cyc_sum = st.samples_captured * 4800ULL; /* 20 us avg */
    uint16_t rsp_len = e528h_stream_stats_encode(0x03U, 0U, true, 1U, 0x0010U, 240U, &st, rsp);
    TEST_CHECK(rsp_len == E528H_STREAM_STATS_EXT_RSP_SIZE);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 8U) == 0U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 32U) == 10U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 36U) == 30U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 40U) == 20U);

    /* One sample past 2^32: low 32 bits == 1, avg must stay 20 us instead of overflowing. */
    st.samples_captured = 0x100000001ULL;
    st.swd_read_cyc_sum = st.samples_captured * 4800ULL;
    rsp_len = e528h_stream_stats_encode(0x03U, 0U, true, 1U, 0x0010U, 240U, &st, rsp);
    TEST_CHECK(rsp_len == E528H_STREAM_STATS_EXT_RSP_SIZE);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 8U) == 1U);
    TEST_CHECK(e528h_stream_rd_u32_le(rsp + 40U) == 20U);
}

static void test_fault_mask_survives_dropped_notification(void)
{
    e528h_stream_tx_queue_t q = {0};
    e528h_stream_stats_t st = { .faulted_var_mask = 2ULL, .last_err_var_idx = 1U, .last_err_ack = 4U };
    e528h_stream_tx_queue_reset(&q, 1U);
    TEST_CHECK(!e528h_stream_tx_queue_commit(&q, 1U, 0U, 0U, 0ULL, 1U, 8U, 3U, 0U,
                                              E528H_STREAM_MAX_PAYLOAD, &st));
    for (uint32_t i = 0U; i < 3U; ++i) {
        if (i == 2U) {
            st.faulted_var_mask |= 4ULL;
        }
        TEST_CHECK(e528h_stream_tx_queue_commit(&q, 1U, i, i, 0ULL, 1U, 8U, 3U, 0U, 32U, &st));
        uint8_t *p = e528h_stream_slot_payload(&q.slots[i]);
        TEST_CHECK(q.slots[i].len == 42U && p[32] == st.faulted_var_mask);
        TEST_CHECK((p[1] & E528H_STREAM_BATCH_FLAG_FAULT_ISOLATED) == 0U);
        TEST_CHECK((p[1] & E528H_STREAM_BATCH_FLAG_FAULT_MASK) != 0U);
        TEST_CHECK(p[40] == 1U && p[41] == 4U);
    }
}

int main(void)
{
    test_fault_mask_survives_dropped_notification();
    TEST_CHECK(e528h_stream_batch_limit(0U, 1024U) == 1024U);
    TEST_CHECK(e528h_stream_batch_limit(1452U, 1199U) == 1199U);
    TEST_CHECK(e528h_stream_batch_limit(512U, 1024U) == 512U);
    TEST_CHECK(e528h_stream_batch_limit(0U, 1452U) == 1200U);
    TEST_CHECK(e528h_stream_batch_limit(1453U, 1452U) == 0U);
    TEST_CHECK(e528h_stream_batch_limit(63U, 1452U) == 0U);
    TEST_CHECK(e528h_stream_batch_limit(0U, 0U) == 0U);
    test_tx_queue_backlog_coalesce_and_preempt_stats();
    test_fw_m20_read_plan_equivalence();
    test_row300_samples_captured_32bit_wraparound();

    /* V3: faulted_var_mask skips bad variables cleanly and auto-max-rate respects transport budgets. */
    e528h_stream_cfg_t fcfg;
    (void)memset(&fcfg, 0, sizeof(fcfg));
    fcfg.var_count = 2U;
    fcfg.csw_base = E528H_AP_CSW_DEFAULT_BASE;
    fcfg.vars[0] = (e528h_stream_var_t){ .addr = 0x20000000U, .size = 4U, .flags = 0U };
    fcfg.vars[1] = (e528h_stream_var_t){ .addr = 0x20000004U, .size = 4U, .flags = 0U };
    fcfg.faulted_var_mask = (1ULL << 1U);
    e528h_stream_compile_read_plan(&fcfg);
    TEST_CHECK(fcfg.bus_val_count == 1U);
    TEST_CHECK(fcfg.var_bus_slot[0] == 0U && fcfg.var_bus_slot[1] == 0xFFU);

    uint32_t single_2m = e528h_stream_compute_auto_rate_hz(E528H_STREAM_SINK_SLE, 2000000U, 6U, 1U, true, 0U);
    uint32_t sle_idle_uart = e528h_stream_compute_auto_rate_hz(E528H_STREAM_SINK_SLE, 115200U, 6U, 1U, true, 0U);
    uint32_t capped = e528h_stream_compute_auto_rate_hz(E528H_STREAM_SINK_SLE, 2000000U, 6U, 1U, true, 10000U);
    uint32_t slow_baud = e528h_stream_compute_auto_rate_hz(E528H_STREAM_SINK_UART, 115200U, 6U, 1U, true, 0U);
    uint32_t wifi_rate = e528h_stream_compute_auto_rate_hz(E528H_STREAM_SINK_WIFI, 0U, 6U, 1U, true, 0U);
    TEST_CHECK(single_2m == 28000U);
    TEST_CHECK(sle_idle_uart == single_2m);
    TEST_CHECK(capped == 10000U);
    TEST_CHECK(slow_baud < single_2m && slow_baud >= 1000U);
    TEST_CHECK(wifi_rate >= single_2m);

    (void)printf("test_stream_queue: PASS\n");
    return 0;
}
