/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "services/led_state.h"
#include "test_assert.h"

static e528h_led_inputs_t make_idle_ready_inputs(uint64_t now_us)
{
    e528h_led_inputs_t in;
    (void)memset(&in, 0, sizeof(in));
    in.now_us = now_us;
    in.boot_until_us = 300000ULL;
    in.port_owner = E528H_DAP_NONE;
    in.stream_sink = E528H_DAP_NONE;
    in.sle_link_ready = true;
    in.sle_enabled = true;
    return in;
}

static void test_idle_ready_and_transitional_states(void)
{
    e528h_led_inputs_t in;
    (void)memset(&in, 0, sizeof(in));
    in.now_us = 500000ULL;
    in.boot_until_us = 300000ULL;
    in.port_owner = E528H_DAP_NONE;
    in.stream_sink = E528H_DAP_NONE;

    /* Before SLE enables and with nothing ready, LED stays off. */
    e528h_led_target_t t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_OFF && t.pattern == E528H_LED_PAT_OFF);

    /* Boot alive pulse during first 300 ms. */
    in.now_us = 100000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_BOOT && t.pattern == E528H_LED_PAT_BOOT);
    in.now_us = 500000ULL;

    /* SLE transitional states before link ready. */
    in.sle_enabled = true;
    in.sle_advertising = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SLE_ADV && t.pattern == E528H_LED_PAT_WAIT_ADV);

    in.sle_scanning = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SLE_SCAN && t.pattern == E528H_LED_PAT_WAIT_SCAN);

    in.sle_connecting = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SLE_CONN && t.pattern == E528H_LED_PAT_DOUBLE);

    /* Wi-Fi joining/DHCP transitional state takes precedence over SLE waiting. */
    in.wifi_connecting = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_WIFI_CONN && t.pattern == E528H_LED_PAT_WAIT_SCAN);

    /* Once ready (SLE ready, Wi-Fi ready, or Wired binary ready), show steady soft green. */
    in.wifi_connecting = false;
    in.sle_link_ready = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_READY && t.pattern == E528H_LED_PAT_SOLID);

    /* Wi-Fi READY must stay steady green even while SLE stays enabled and advertising/scanning. */
    in.sle_link_ready = false;
    in.sle_enabled = true;
    in.sle_connecting = false;
    in.sle_scanning = false;
    in.sle_advertising = true;
    in.wifi_ready = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_READY && t.pattern == E528H_LED_PAT_SOLID);

    in.sle_scanning = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_READY && t.pattern == E528H_LED_PAT_SOLID);

    /* Wired binary session and held SWD owner also preempt SLE waiting animations. */
    in.wifi_ready = false;
    in.bin_wired_active = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_READY && t.pattern == E528H_LED_PAT_SOLID);

    in.bin_wired_active = false;
    in.port_owner = E528H_STREAM_SINK_WIFI;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_READY && t.pattern == E528H_LED_PAT_SOLID);

    /* Plain binary UART on an unpaired SLE Host still shows SLE scanning until linked. */
    in.port_owner = E528H_DAP_NONE;
    in.bin_active = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SLE_SCAN && t.pattern == E528H_LED_PAT_WAIT_SCAN);

    /* Plain binary UART with SLE idle/disabled falls back to steady soft green. */
    in.sle_enabled = false;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_READY && t.pattern == E528H_LED_PAT_SOLID);
}

static void test_active_swd_mode_colors_and_priority(void)
{
    e528h_led_inputs_t in = make_idle_ready_inputs(1000000ULL);

    /* Wi-Fi SWD active -> solid amber. */
    in.activity_until_us[E528H_STREAM_SINK_WIFI] = 2000000ULL;
    e528h_led_target_t t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_WIFI && t.pattern == E528H_LED_PAT_SOLID);

    /* SLE SWD active preempts Wi-Fi -> solid blue. */
    in.activity_until_us[E528H_STREAM_SINK_SLE] = 2000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_SLE && t.pattern == E528H_LED_PAT_SOLID);

    /* Wired SWD active preempts SLE -> solid cyan (distinct from ready green). */
    in.activity_until_us[E528H_STREAM_SINK_UART] = 2000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_UART && t.pattern == E528H_LED_PAT_SOLID);
    TEST_CHECK(E528H_LED_COLOR_SWD_UART != E528H_LED_COLOR_READY);
    TEST_CHECK(E528H_LED_COLOR_SWD_UART != E528H_LED_COLOR_SWD_SLE);

    /* Autonomous streaming on Wi-Fi without command activity -> solid amber. */
    in = make_idle_ready_inputs(1000000ULL);
    in.stream_sink = E528H_STREAM_SINK_WIFI;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_WIFI && t.pattern == E528H_LED_PAT_SOLID);

    /* Expired activity returns to idle ready green. */
    in = make_idle_ready_inputs(2500000ULL);
    in.activity_until_us[E528H_STREAM_SINK_SLE] = 2000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_READY && t.pattern == E528H_LED_PAT_SOLID);
}

static void test_error_and_identify_priorities(void)
{
    e528h_led_inputs_t in = make_idle_ready_inputs(1000000ULL);

    /* Wi-Fi alert is NOT masked by SLE ready or active SWD. */
    in.wifi_alert = true;
    in.activity_until_us[E528H_STREAM_SINK_SLE] = 2000000ULL;
    e528h_led_target_t t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_ERROR && t.pattern == E528H_LED_PAT_SOLID);

    /* Transient SWD/UART error triggers solid red until expiry. */
    in.wifi_alert = false;
    in.error_until_us = 2500000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_ERROR && t.pattern == E528H_LED_PAT_SOLID);

    in.now_us = 2500000ULL;
    in.activity_until_us[E528H_STREAM_SINK_SLE] = 3000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_SWD_SLE && t.pattern == E528H_LED_PAT_SOLID);

    /* Identify overrides error when idle -> fast white pulse. */
    in.now_us = 1000000ULL;
    in.error_until_us = 2500000ULL;
    in.identify_until_us = 4000000ULL;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_IDENTIFY && t.pattern == E528H_LED_PAT_IDENTIFY);

    /* Identify during active local or SLE-Host streaming downgrades to steady white (zero IRQ-off jitter). */
    in.stream_sink = E528H_STREAM_SINK_UART;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_IDENTIFY && t.pattern == E528H_LED_PAT_SOLID);

    in.stream_sink = E528H_DAP_NONE;
    in.sle_stream_host_active = true;
    t = e528h_led_eval(&in);
    TEST_CHECK(t.base_color == E528H_LED_COLOR_IDENTIFY && t.pattern == E528H_LED_PAT_SOLID);
}

static void test_instant_solid_snap_zero_steady_writes(void)
{
    e528h_led_renderer_t r;
    e528h_led_renderer_init(&r);

    uint32_t color = 0U;
    uint32_t writes = 0U;

    /* Idle ready green: exactly 1 write, then 0 writes across 100 polls. */
    e528h_led_target_t ready = { E528H_LED_COLOR_READY, E528H_LED_PAT_SOLID };
    for (uint32_t i = 0U; i < 100U; i++) {
        uint64_t now = 1000000ULL + (uint64_t)i * 16000ULL;
        if (e528h_led_render_step(&r, now, ready, &color)) {
            writes++;
            e528h_led_renderer_commit(&r, color);
        }
    }
    TEST_CHECK(writes == 1U && color == E528H_LED_COLOR_READY);

    /* Entering wired SWD / streaming: snaps in 1 write (no multi-frame ramp), then 0 writes across 200 polls. */
    writes = 0U;
    e528h_led_target_t wired = { E528H_LED_COLOR_SWD_UART, E528H_LED_PAT_SOLID };
    for (uint32_t i = 0U; i < 200U; i++) {
        uint64_t now = 3000000ULL + (uint64_t)i * 16000ULL;
        if (e528h_led_render_step(&r, now, wired, &color)) {
            writes++;
            e528h_led_renderer_commit(&r, color);
        }
    }
    TEST_CHECK(writes == 1U && color == E528H_LED_COLOR_SWD_UART);

    /* Switching to error red: snaps in 1 write, then 0 writes. */
    writes = 0U;
    e528h_led_target_t err = { E528H_LED_COLOR_ERROR, E528H_LED_PAT_SOLID };
    for (uint32_t i = 0U; i < 50U; i++) {
        uint64_t now = 7000000ULL + (uint64_t)i * 16000ULL;
        if (e528h_led_render_step(&r, now, err, &color)) {
            writes++;
            e528h_led_renderer_commit(&r, color);
        }
    }
    TEST_CHECK(writes == 1U && color == E528H_LED_COLOR_ERROR);

    /* Waiting state animates across multiple frames as expected when idle. */
    writes = 0U;
    e528h_led_target_t scan = { E528H_LED_COLOR_SLE_SCAN, E528H_LED_PAT_WAIT_SCAN };
    for (uint32_t i = 0U; i < 60U; i++) {
        uint64_t now = 9000000ULL + (uint64_t)i * 20000ULL;
        if (e528h_led_render_step(&r, now, scan, &color)) {
            writes++;
            e528h_led_renderer_commit(&r, color);
        }
    }
    TEST_CHECK(writes > 5U);
}

static void test_dap_response_classification(void)
{
    /* DAP_Transfer OK and OK|MISMATCH -> OK (clears transient error). */
    const uint8_t xfer_ok[] = { 0x05U, 0x01U, 0x01U, 0x11U, 0x22U, 0x33U, 0x44U };
    const uint8_t xfer_mismatch[] = { 0x05U, 0x00U, 0x11U };
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_ok, sizeof(xfer_ok)) == E528H_LED_DAP_OK);
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_mismatch, sizeof(xfer_mismatch)) == E528H_LED_DAP_OK);

    /* Single sticky FAULT or zero-count dummy transfer -> IGNORE (no false red alarm). */
    const uint8_t xfer_fault[] = { 0x05U, 0x00U, 0x04U };
    const uint8_t xfer_dummy[] = { 0x05U, 0x00U, 0x00U };
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_fault, sizeof(xfer_fault)) == E528H_LED_DAP_IGNORE);
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_dummy, sizeof(xfer_dummy)) == E528H_LED_DAP_IGNORE);

    /* NO_ACK (0x07), WAIT timeout (0x02), and parity ERROR (0x08) -> ERROR. */
    const uint8_t xfer_noack[] = { 0x05U, 0x00U, 0x07U };
    const uint8_t xfer_wait[] = { 0x05U, 0x00U, 0x02U };
    const uint8_t xfer_err[] = { 0x05U, 0x00U, 0x08U };
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_noack, sizeof(xfer_noack)) == E528H_LED_DAP_ERROR);
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_wait, sizeof(xfer_wait)) == E528H_LED_DAP_ERROR);
    TEST_CHECK(e528h_led_classify_dap_response(0x05U, xfer_err, sizeof(xfer_err)) == E528H_LED_DAP_ERROR);

    /* DAP_TransferBlock checks response[3]. */
    const uint8_t blk_ok[] = { 0x06U, 0x04U, 0x00U, 0x01U };
    const uint8_t blk_noack[] = { 0x06U, 0x00U, 0x00U, 0x07U };
    const uint8_t blk_short[] = { 0x06U, 0x00U, 0x00U };
    TEST_CHECK(e528h_led_classify_dap_response(0x06U, blk_ok, sizeof(blk_ok)) == E528H_LED_DAP_OK);
    TEST_CHECK(e528h_led_classify_dap_response(0x06U, blk_noack, sizeof(blk_noack)) == E528H_LED_DAP_ERROR);
    TEST_CHECK(e528h_led_classify_dap_response(0x06U, blk_short, sizeof(blk_short)) == E528H_LED_DAP_IGNORE);

    /* Non-transfer commands are ignored. */
    const uint8_t info_rsp[] = { 0x00U, 0x01U, 0x07U };
    TEST_CHECK(e528h_led_classify_dap_response(0x00U, info_rsp, sizeof(info_rsp)) == E528H_LED_DAP_IGNORE);
}

int main(void)
{
    test_idle_ready_and_transitional_states();
    test_active_swd_mode_colors_and_priority();
    test_error_and_identify_priorities();
    test_instant_solid_snap_zero_steady_writes();
    test_dap_response_classification();
    (void)printf("test_led_state: PASS\n");
    return 0;
}
