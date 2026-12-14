/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "DAP_config.h"
#include "DAP.h"
#include "protocol/dap_validate.h"
#include "fake_clock.h"
#include "test_assert.h"

/* Stub SWD backend for executing real cmsis_dap/DAP.c on host. */
static uint8_t g_fake_swd_ack = DAP_TRANSFER_OK;
static uint32_t g_fake_swd_read_val = 0x12345678U;
static uint32_t g_fake_swd_calls;
static bool g_abort_capture;

void SWJ_Sequence(uint32_t count, const uint8_t *data)
{
    (void)count;
    (void)data;
}

void SWD_Sequence(uint32_t info, const uint8_t *swdo, uint8_t *swdi)
{
    uint32_t n = info & SWD_SEQUENCE_CLK;
    if (n == 0U) {
        n = 64U;
    }
    (void)swdo;
    if ((info & SWD_SEQUENCE_DIN) != 0U && swdi != NULL) {
        if (g_abort_capture) {
            swdi[0] = 0xA5U;
            DAP_TransferAbort = 1U;
            return;
        }
        (void)memset(swdi, 0xA5, (n + 7U) / 8U);
    }
}

uint8_t SWD_Transfer(uint32_t request, uint32_t *data)
{
    g_fake_swd_calls++;
    if ((request & DAP_TRANSFER_TIMESTAMP) != 0U) {
        DAP_Data.timestamp = (uint32_t)uapi_tcxo_get_us();
    }
    if ((request & DAP_TRANSFER_RnW) != 0U && data != NULL && g_fake_swd_ack == DAP_TRANSFER_OK) {
        *data = g_fake_swd_read_val;
    }
    return g_fake_swd_ack;
}

static void setup_connected_swd(void)
{
    fake_clock_reset(10000ULL);
    DAP_Setup();
    DAP_Data.debug_port = DAP_PORT_SWD;
    DAP_Data.transfer.retry_count = 2U;
    DAP_Data.transfer.match_retry = 0U;
    DAP_Data.transfer.match_mask = 0xFFFFFFFFU;
    DAP_TransferAbort = 0U;
    g_fake_swd_ack = DAP_TRANSFER_OK;
    g_fake_swd_read_val = 0x6BA02477U;
    g_fake_swd_calls = 0U;
}

static void test_crit01_read_match_mask_timestamp_overflow_rejected(void)
{
    /* CRIT-01 PoC: 255 reads with RnW | MATCH_MASK | TIMESTAMP.
     * DAP.c emits 4B timestamp + 4B data = 8B/op -> 3 + 255*8 = 2043B (> 1024B). */
    uint8_t pkt[3U + 255U];
    pkt[0] = ID_DAP_Transfer;
    pkt[1] = 0U;
    pkt[2] = 255U;
    (void)memset(pkt + 3U, DAP_TRANSFER_RnW | DAP_TRANSFER_MATCH_MASK | DAP_TRANSFER_TIMESTAMP, 255U);

    e528h_dap_validate_info_t info;
    TEST_CHECK(!e528h_dap_validate_command(pkt, sizeof(pkt), DAP_PACKET_SIZE, &info));

    /* Exactly 127 such ops -> 3 + 127*8 = 1019 <= 1024 must succeed and match DAP.c output. */
    pkt[2] = 127U;
    TEST_CHECK(e528h_dap_validate_command(pkt, 3U + 127U, DAP_PACKET_SIZE, &info));
    TEST_CHECK(info.max_rsp_len == 3U + 127U * 8U);

    /* 128 such ops -> 3 + 128*8 = 1027 > 1024 must be rejected. */
    pkt[2] = 128U;
    TEST_CHECK(!e528h_dap_validate_command(pkt, 3U + 128U, DAP_PACKET_SIZE, &info));

    /* Verify actual DAP_ExecuteCommand output length never exceeds validated bound. */
    setup_connected_swd();
    pkt[2] = 127U;
    uint8_t rsp[DAP_PACKET_SIZE + 64U];
    (void)memset(rsp, 0xCC, sizeof(rsp));
    uint32_t res = DAP_ExecuteCommand(pkt, rsp);
    uint16_t actual_rsp = (uint16_t)(res & 0xFFFFU);
    TEST_CHECK(actual_rsp == 3U + 127U * 8U);
    TEST_CHECK(actual_rsp <= info.max_rsp_len);
    TEST_CHECK(rsp[DAP_PACKET_SIZE] == 0xCC);
}

static void test_crit01_write_match_value_timestamp_accounted(void)
{
    /* Write with MATCH_VALUE | TIMESTAMP: DAP.c only ignores timestamp on writes with MATCH_MASK.
     * Each write op consumes 5B request and emits 4B timestamp. */
    uint8_t pkt[3U + 17U * 5U];
    pkt[0] = ID_DAP_Transfer;
    pkt[1] = 0U;
    pkt[2] = 17U;
    for (size_t i = 0U; i < 17U; i++) {
        pkt[3U + i * 5U] = DAP_TRANSFER_MATCH_VALUE | DAP_TRANSFER_TIMESTAMP;
        (void)memset(pkt + 3U + i * 5U + 1U, 0x11, 4U);
    }

    e528h_dap_validate_info_t info;
    /* 3 + 17*4 = 71 > 64 (AT limit) -> rejected for AT, accepted for 1024B native. */
    TEST_CHECK(!e528h_dap_validate_command(pkt, sizeof(pkt), 64U, &info));
    TEST_CHECK(e528h_dap_validate_command(pkt, sizeof(pkt), DAP_PACKET_SIZE, &info));
    TEST_CHECK(info.max_rsp_len == 3U + 17U * 4U);

    setup_connected_swd();
    uint8_t rsp[DAP_PACKET_SIZE];
    uint32_t res = DAP_ExecuteCommand(pkt, rsp);
    uint16_t actual_rsp = (uint16_t)(res & 0xFFFFU);
    TEST_CHECK(actual_rsp == 3U + 17U * 4U);
    TEST_CHECK(actual_rsp <= info.max_rsp_len);
}

static void test_transfer_block_and_atomic_limits(void)
{
    /* TransferBlock read: 255 words -> 4 + 1020 = 1024 OK; 256 words -> 1028 rejected. */
    uint8_t blk_ok[5] = { ID_DAP_TransferBlock, 0U, 255U, 0U, DAP_TRANSFER_RnW };
    uint8_t blk_over[5] = { ID_DAP_TransferBlock, 0U, 0U, 1U, DAP_TRANSFER_RnW };
    e528h_dap_validate_info_t info;

    TEST_CHECK(e528h_dap_validate_command(blk_ok, sizeof(blk_ok), DAP_PACKET_SIZE, &info));
    TEST_CHECK(info.max_rsp_len == 1024U);
    TEST_CHECK(!e528h_dap_validate_command(blk_ok, sizeof(blk_ok), 64U, &info));
    TEST_CHECK(!e528h_dap_validate_command(blk_over, sizeof(blk_over), DAP_PACKET_SIZE, &info));

    /* ExecuteCommands: cumulative response check (2 + 2*(4 + 128*4) = 1034 > 1024 rejected). */
    uint8_t atomic_over[2U + 5U + 5U] = {
        ID_DAP_ExecuteCommands, 2U,
        ID_DAP_TransferBlock, 0U, 128U, 0U, DAP_TRANSFER_RnW,
        ID_DAP_TransferBlock, 0U, 128U, 0U, DAP_TRANSFER_RnW,
    };
    TEST_CHECK(!e528h_dap_validate_command(atomic_over, sizeof(atomic_over), DAP_PACKET_SIZE, &info));

    /* ExecuteCommands: 2 * 126 words -> 2 + 2*(4 + 504) = 1018 <= 1024 accepted. */
    uint8_t atomic_ok[2U + 5U + 5U] = {
        ID_DAP_ExecuteCommands, 2U,
        ID_DAP_TransferBlock, 0U, 126U, 0U, DAP_TRANSFER_RnW,
        ID_DAP_TransferBlock, 0U, 126U, 0U, DAP_TRANSFER_RnW,
    };
    TEST_CHECK(e528h_dap_validate_command(atomic_ok, sizeof(atomic_ok), DAP_PACKET_SIZE, &info));
    TEST_CHECK(info.is_atomic);
    TEST_CHECK(info.max_rsp_len == 2U + 2U * (4U + 126U * 4U));

    setup_connected_swd();
    uint8_t rsp[DAP_PACKET_SIZE];
    uint32_t res = DAP_ExecuteCommand(atomic_ok, rsp);
    uint16_t actual_rsp = (uint16_t)(res & 0xFFFFU);
    TEST_CHECK(actual_rsp == info.max_rsp_len);
    TEST_CHECK(rsp[0] == ID_DAP_ExecuteCommands && rsp[1] == 2U);

    /* Sanitize TransferConfigure retry counts inside ExecuteCommands. */
    uint8_t atomic_cfg[2U + 6U] = {
        ID_DAP_ExecuteCommands, 1U,
        ID_DAP_TransferConfigure, 0U, 0xFFU, 0xFFU, 0xFFU, 0xFFU,
    };
    TEST_CHECK(e528h_dap_validate_and_sanitize(atomic_cfg, sizeof(atomic_cfg), DAP_PACKET_SIZE, &info));
    uint16_t wait_retry = (uint16_t)atomic_cfg[4] | (uint16_t)((uint16_t)atomic_cfg[5] << 8U);
    uint16_t match_retry = (uint16_t)atomic_cfg[6] | (uint16_t)((uint16_t)atomic_cfg[7] << 8U);
    TEST_CHECK(wait_retry == E528H_DAP_MAX_RETRIES);
    TEST_CHECK(match_retry == E528H_DAP_MAX_RETRIES);

    /* Connect/Disconnect/ExecuteCommands forbidden inside ExecuteCommands. */
    uint8_t bad_nested[4] = { ID_DAP_ExecuteCommands, 1U, ID_DAP_Connect, 1U };
    TEST_CHECK(!e528h_dap_validate_command(bad_nested, sizeof(bad_nested), DAP_PACKET_SIZE, &info));
}

static void test_fw_m2_match_value_failure_no_mismatch_flag(void)
{
    /* FW-M2: When SWD_TransferWait fails on first MATCH_VALUE read, DAP.c must NOT
     * inspect uninitialized `data` or OR DAP_TRANSFER_MISMATCH onto the FAULT/WAIT ACK. */
    setup_connected_swd();
    g_fake_swd_ack = DAP_TRANSFER_FAULT;

    uint8_t pkt[3U + 5U] = {
        ID_DAP_Transfer, 0U, 1U,
        DAP_TRANSFER_RnW | DAP_TRANSFER_MATCH_VALUE,
        0x77U, 0x24U, 0xA0U, 0x6BU,
    };
    e528h_dap_validate_info_t info;
    TEST_CHECK(e528h_dap_validate_command(pkt, sizeof(pkt), DAP_PACKET_SIZE, &info));

    uint8_t rsp[DAP_PACKET_SIZE];
    uint32_t res = DAP_ExecuteCommand(pkt, rsp);
    TEST_CHECK((res & 0xFFFFU) == 3U);
    TEST_CHECK(rsp[0] == ID_DAP_Transfer);
    TEST_CHECK(rsp[1] == 0U); /* 0 completed transfers */
    TEST_CHECK(rsp[2] == DAP_TRANSFER_FAULT);
    TEST_CHECK((rsp[2] & DAP_TRANSFER_MISMATCH) == 0U);

    /* When SWD succeeds with wrong data, MISMATCH IS reported cleanly. */
    setup_connected_swd();
    g_fake_swd_ack = DAP_TRANSFER_OK;
    g_fake_swd_read_val = 0xDEADBEEFU;
    res = DAP_ExecuteCommand(pkt, rsp);
    TEST_CHECK((res & 0xFFFFU) == 3U);
    TEST_CHECK(rsp[1] == 0U);
    TEST_CHECK(rsp[2] == (DAP_TRANSFER_OK | DAP_TRANSFER_MISMATCH));
}

static void test_row298_unsigned_shift_high_bit_bytes(void)
{
    uint8_t rsp[DAP_PACKET_SIZE];
    setup_connected_swd();

    /* High-bit MSB (0x80..0xFF) in DAP_SWJ_Clock, DAP_SWJ_Pins, and DAP_WriteABORT
     * must decode cleanly via unsigned shifts without signed-int left-shift UB. */
    uint8_t clock_pkt[5] = { ID_DAP_SWJ_Clock, 0x00U, 0x00U, 0x00U, 0x80U };
    uint32_t res = DAP_ExecuteCommand(clock_pkt, rsp);
    TEST_CHECK((res & 0xFFFFU) == 2U && rsp[0] == ID_DAP_SWJ_Clock && rsp[1] == DAP_OK);

    uint8_t pins_pkt[7] = { ID_DAP_SWJ_Pins, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xFFU };
    res = DAP_ExecuteCommand(pins_pkt, rsp);
    TEST_CHECK((res & 0xFFFFU) == 2U && rsp[0] == ID_DAP_SWJ_Pins);

    uint8_t abort_pkt[6] = { ID_DAP_WriteABORT, 0x00U, 0x1EU, 0x00U, 0x00U, 0x80U };
    g_fake_swd_ack = DAP_TRANSFER_OK;
    res = DAP_ExecuteCommand(abort_pkt, rsp);
    TEST_CHECK((res & 0xFFFFU) == 2U && rsp[0] == ID_DAP_WriteABORT && rsp[1] == DAP_OK);
}

static void test_default_swd_idle_cycles(void)
{
    DAP_Setup();
    TEST_CHECK(DAP_Data.transfer.idle_cycles >= 2U);
}

static void test_sequence_abort_clears_capture(void)
{
    uint8_t pkt[] = {ID_DAP_SWD_Sequence, 2U, SWD_SEQUENCE_DIN, SWD_SEQUENCE_DIN | 8U};
    uint8_t rsp[12];
    setup_connected_swd();
    (void)memset(rsp, 0xCC, sizeof(rsp));
    g_abort_capture = true;
    uint32_t res = DAP_ExecuteCommand(pkt, rsp);
    g_abort_capture = false;
    TEST_CHECK((res & 0xFFFFU) == 11U && rsp[1] == DAP_ERROR);
    for (size_t i = 2U; i < 11U; i++) {
        TEST_CHECK(rsp[i] == 0U);
    }
    TEST_CHECK(rsp[11] == 0xCCU);
    DAP_TransferAbort = 0U;
    TEST_CHECK((DAP_ExecuteCommand(pkt, rsp) & 0xFFFFU) == 11U);
    TEST_CHECK(rsp[1] == DAP_OK && rsp[10] == 0xA5U);
}

int main(void)
{
    test_sequence_abort_clears_capture();
    test_crit01_read_match_mask_timestamp_overflow_rejected();
    test_crit01_write_match_value_timestamp_accounted();
    test_transfer_block_and_atomic_limits();
    test_fw_m2_match_value_failure_no_mismatch_flag();
    test_row298_unsigned_shift_high_bit_bytes();
    test_default_swd_idle_cycles();
    (void)printf("test_dap_validate: PASS\n");
    return 0;
}
