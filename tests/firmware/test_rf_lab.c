/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */
#include <string.h>
#include "protocol/bin_frame.h"
#include "e528h_dap_transport.h"
#include "services/rf_lab.h"
#include "test_assert.h"

static e528h_sle_status_t g_status;
static e528h_stream_sink_t g_owner = E528H_DAP_NONE;
static e528h_stream_sink_t g_sink = E528H_DAP_NONE;
static uint8_t g_current = 3U;
static uint8_t g_limit = 3U;
static bool g_ignore_set;
static unsigned g_set_calls;
static uint8_t g_info[E528H_PWR_REPLY_SIZE];

uint8_t pwr_ctrl_get_dft_tx_power_level(void);
void pwr_ctrl_set_dft_tx_power_level(uint8_t level);
uint8_t pwr_ctrl_get_nv_max_pwr_lvl(void);

uint8_t pwr_ctrl_get_dft_tx_power_level(void)
{
    return g_current;
}

void pwr_ctrl_set_dft_tx_power_level(uint8_t level)
{
    ++g_set_calls;
    if (!g_ignore_set) {
        g_current = level;
    }
}

uint8_t pwr_ctrl_get_nv_max_pwr_lvl(void)
{
    return g_limit;
}

void e528h_dap_sle_get_status(e528h_sle_status_t *status)
{
    *status = g_status;
}

e528h_stream_sink_t e528h_dap_port_owner(void)
{
    return g_owner;
}

e528h_stream_sink_t e528h_dap_stream_running_sink(void)
{
    return g_sink;
}

static bool power(const char *arg)
{
    return e528h_rf_lab_power((const uint8_t *)arg, arg ? strlen(arg) : 0U, g_info);
}

int main(void)
{
    TEST_CHECK(!power(NULL));
    g_status.sle_enabled = true;
    TEST_CHECK(power(NULL));
    TEST_CHECK(g_info[0] == 3U && g_info[1] == 6U && g_info[2] == 3U && g_info[3] == 3U);
    TEST_CHECK(!e528h_rf_lab_power(NULL, 1U, g_info));
    TEST_CHECK(!e528h_rf_lab_power(NULL, 0U, NULL));
    TEST_CHECK(!power("-5") && !power("2x") && !power("DEFAULT!") && !power("10"));
    g_status.connected = true;
    TEST_CHECK(power(NULL) && !power("-6"));
    g_status.connected = false;
    g_status.connecting = true;
    TEST_CHECK(!power("-6"));
    g_status.connecting = false;
    g_status.scanning = true;
    TEST_CHECK(!power("-6"));
    g_status.scanning = false;
    g_owner = E528H_STREAM_SINK_UART;
    TEST_CHECK(!power("-6"));
    g_owner = E528H_DAP_NONE;
    g_sink = E528H_STREAM_SINK_SLE;
    TEST_CHECK(!power("-6"));
    g_sink = E528H_DAP_NONE;
    TEST_CHECK(g_set_calls == 0U);

    TEST_CHECK(power("-6"));
    TEST_CHECK(g_info[0] == 0U && (int8_t)g_info[1] == -6 && g_info[2] == 3U && g_info[3] == 3U);
    g_limit = 7U;
    TEST_CHECK(!power("20")); /* Even with a higher NV ceiling, stay within the boot level. */
    g_limit = 1U;
    TEST_CHECK(!power("DEFAULT") && !power("2"));
    TEST_CHECK(power("-2") && g_current == 1U);
    g_limit = 3U;
    g_ignore_set = true;
    TEST_CHECK(!power("2"));
    g_ignore_set = false;
    TEST_CHECK(power("2") && g_current == 2U);
    TEST_CHECK(power("DEFAULT") && g_current == 3U);
    g_limit = 8U;
    TEST_CHECK(!power(NULL));
    g_limit = 3U;
    g_current = UINT8_MAX;
    TEST_CHECK(!power("DEFAULT"));

    e528h_bin_pipeline_t pipe = {0};
    TEST_CHECK(e528h_bin_cmd_allows_nack(E528H_BIN_CMD_RF_POWER));
    TEST_CHECK(e528h_bin_pipeline_accept_ctrl_seq(&pipe, E528H_BIN_CMD_RF_POWER, 7U, false) == E528H_BIN_SEQ_OK);
    TEST_CHECK(pipe.expected_seq == 8U);
    return 0;
}
