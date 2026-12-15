/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "services/led_state.h"
#include <stddef.h>

#define LED_WAIT_ADV_HALF_PERIOD_US  1800000U
#define LED_WAIT_SCAN_HALF_PERIOD_US 750000U
#define LED_IDENTIFY_HALF_PERIOD_US  90000U
#define LED_FP_SHIFT                 4U
#define LED_FP_SCALE                 (1U << LED_FP_SHIFT)
#define LED_SLEW_SMOOTH              10U
#define LED_SLEW_SLOW                24U
#define LED_SLEW_FAST                48U
#define LED_CURVE_SEGMENTS           32U

/* CMSIS-DAP command/status constants kept self-contained so host unit tests do not require DAP.h. */
#define LED_DAP_CMD_TRANSFER       0x05U
#define LED_DAP_CMD_TRANSFER_BLOCK 0x06U
#define LED_DAP_ACK_MASK           0x07U
#define LED_DAP_TRANSFER_OK        0x01U
#define LED_DAP_TRANSFER_WAIT      0x02U
#define LED_DAP_TRANSFER_FAULT     0x04U
#define LED_DAP_TRANSFER_ERROR     0x08U

/* Gamma-shaped raised-cosine breathing curve: round(255 * ((1 - cos(pi * i / 32)) / 2)^1.6). */
static const uint8_t g_breath_lut[LED_CURVE_SEGMENTS + 1U] = {
    0U,   0U,   0U,   1U,   1U,   3U,   5U,   8U,   12U,  17U,  23U,  30U,  39U,  49U,  59U,  71U,  84U,
    98U,  112U, 126U, 141U, 156U, 171U, 185U, 198U, 210U, 221U, 231U, 240U, 246U, 251U, 254U, 255U,
};

static const uint32_t g_swd_mode_colors[E528H_STREAM_SINK_WIFI + 1] = {
    [E528H_STREAM_SINK_UART] = E528H_LED_COLOR_SWD_UART,
    [E528H_STREAM_SINK_SLE] = E528H_LED_COLOR_SWD_SLE,
    [E528H_STREAM_SINK_WIFI] = E528H_LED_COLOR_SWD_WIFI,
};

static uint32_t breath_curve(uint64_t elapsed_us, uint32_t half_period_us)
{
    uint32_t period_us = half_period_us * 2U;
    uint32_t pos = (uint32_t)(elapsed_us % period_us);
    uint32_t ramp = pos < half_period_us ? pos : period_us - pos;
    uint32_t scaled = (uint32_t)(((uint64_t)ramp * (LED_CURVE_SEGMENTS << 8U)) / half_period_us);
    uint32_t idx = scaled >> 8U;
    uint32_t frac = scaled & 0xFFU;
    if (idx >= LED_CURVE_SEGMENTS) {
        return g_breath_lut[LED_CURVE_SEGMENTS];
    }
    uint32_t y0 = g_breath_lut[idx];
    uint32_t y1 = g_breath_lut[idx + 1U];
    return y0 + (((y1 - y0) * frac + 128U) >> 8U);
}

static uint32_t slew_channel(uint32_t current, uint32_t target, uint32_t step)
{
    if (current < target) {
        uint32_t next = current + step;
        return next > target ? target : next;
    }
    if (current > target) {
        return current > target + step ? current - step : target;
    }
    return current;
}

static uint32_t double_pulse_scale(uint64_t elapsed_us)
{
    uint32_t pos = (uint32_t)(elapsed_us % 1200000ULL);
    if (pos < 160000U) {
        return breath_curve(pos, 80000U);
    }
    if (pos >= 240000U && pos < 400000U) {
        return breath_curve(pos - 240000U, 80000U);
    }
    return 0U;
}

static e528h_stream_sink_t pick_active_swd_sink(const e528h_led_inputs_t *in)
{
    static const e528h_stream_sink_t k_order[3] = {
        E528H_STREAM_SINK_UART,
        E528H_STREAM_SINK_SLE,
        E528H_STREAM_SINK_WIFI,
    };
    for (uint32_t i = 0U; i < 3U; i++) {
        e528h_stream_sink_t s = k_order[i];
        bool active = (in->stream_sink == s) ||
                      (in->activity_until_us[s] != 0ULL && in->now_us < in->activity_until_us[s]);
        if (active) {
            return s;
        }
    }
    return E528H_DAP_NONE;
}

void e528h_led_renderer_init(e528h_led_renderer_t *renderer)
{
    if (renderer == NULL) {
        return;
    }
    renderer->shown = UINT32_MAX;
    renderer->cur_g = 0U;
    renderer->cur_r = 0U;
    renderer->cur_b = 0U;
    renderer->phase_start_us = 0ULL;
    renderer->last_base = UINT32_MAX;
    renderer->last_pattern = E528H_LED_PAT_OFF;
}

e528h_led_target_t e528h_led_eval(const e528h_led_inputs_t *in)
{
    e528h_led_target_t out = {
        .base_color = E528H_LED_COLOR_OFF,
        .pattern = E528H_LED_PAT_OFF,
    };
    if (in == NULL) {
        return out;
    }

    bool streaming = e528h_dap_sink_is_valid(in->stream_sink) || in->sle_stream_host_active;

    /* 1. Identify locate: fast white pulse when idle, steady white while streaming to avoid IRQ-off jitter. */
    if (in->identify_until_us != 0ULL && in->now_us < in->identify_until_us) {
        out.base_color = E528H_LED_COLOR_IDENTIFY;
        out.pattern = streaming ? E528H_LED_PAT_SOLID : E528H_LED_PAT_IDENTIFY;
        return out;
    }

    /* 2. Power-up alive pulse (300 ms). */
    if (in->now_us < in->boot_until_us) {
        out.base_color = E528H_LED_COLOR_BOOT;
        out.pattern = E528H_LED_PAT_BOOT;
        return out;
    }

    /* 3. Error / alert: steady red (overrides ready/idle and active SWD; zero IRQ-off writes once lit). */
    if (in->wifi_alert || (in->error_until_us != 0ULL && in->now_us < in->error_until_us)) {
        out.base_color = E528H_LED_COLOR_ERROR;
        out.pattern = E528H_LED_PAT_SOLID;
        return out;
    }

    /* 4. Active SWD access or autonomous streaming: steady bright mode color (cyan / blue / amber). */
    e528h_stream_sink_t active_sink = pick_active_swd_sink(in);
    if (e528h_dap_sink_is_valid(active_sink)) {
        out.base_color = g_swd_mode_colors[active_sink];
        out.pattern = E528H_LED_PAT_SOLID;
        return out;
    }

    /* 5. Idle and ready: any ready transport or held SWD owner shows steady soft green (zero IRQ-off writes). */
    if (in->sle_link_ready || in->wifi_ready || in->bin_wired_active || e528h_dap_sink_is_valid(in->port_owner)) {
        out.base_color = E528H_LED_COLOR_READY;
        out.pattern = E528H_LED_PAT_SOLID;
        return out;
    }

    /* 6. Wireless connecting / pairing transitional states (only when no transport is ready yet). */
    if (in->wifi_connecting) {
        out.base_color = E528H_LED_COLOR_WIFI_CONN;
        out.pattern = E528H_LED_PAT_WAIT_SCAN;
        return out;
    }
    if (in->sle_enabled && !in->sle_link_ready) {
        if (in->sle_connecting || in->sle_connected) {
            out.base_color = E528H_LED_COLOR_SLE_CONN;
            out.pattern = E528H_LED_PAT_DOUBLE;
            return out;
        }
        if (in->sle_scanning) {
            out.base_color = E528H_LED_COLOR_SLE_SCAN;
            out.pattern = E528H_LED_PAT_WAIT_SCAN;
            return out;
        }
        if (in->sle_advertising) {
            out.base_color = E528H_LED_COLOR_SLE_ADV;
            out.pattern = E528H_LED_PAT_WAIT_ADV;
            return out;
        }
    }

    /* 7. Binary UART fallback ready when wireless radios are idle/disabled. */
    if (in->bin_active) {
        out.base_color = E528H_LED_COLOR_READY;
        out.pattern = E528H_LED_PAT_SOLID;
        return out;
    }

    return out;
}

bool e528h_led_render_step(e528h_led_renderer_t *renderer, uint64_t now_us, e528h_led_target_t target,
                           uint32_t *color_out)
{
    if (renderer == NULL || color_out == NULL) {
        return false;
    }

    if (target.base_color != renderer->last_base || target.pattern != renderer->last_pattern) {
        renderer->phase_start_us = now_us;
        renderer->last_base = target.base_color;
        renderer->last_pattern = target.pattern;
    }

    if (target.pattern == E528H_LED_PAT_OFF || target.base_color == E528H_LED_COLOR_OFF) {
        renderer->cur_g = 0U;
        renderer->cur_r = 0U;
        renderer->cur_b = 0U;
        *color_out = E528H_LED_COLOR_OFF;
        return *color_out != renderer->shown;
    }

    /* Snap immediately for steady states so SWD/stream/ready/error perform at most 1 pixel write. */
    if (target.pattern == E528H_LED_PAT_SOLID) {
        renderer->cur_g = ((target.base_color >> 16U) & 0xFFU) << LED_FP_SHIFT;
        renderer->cur_r = ((target.base_color >> 8U) & 0xFFU) << LED_FP_SHIFT;
        renderer->cur_b = (target.base_color & 0xFFU) << LED_FP_SHIFT;
        *color_out = target.base_color;
        return *color_out != renderer->shown;
    }

    uint64_t elapsed = (now_us >= renderer->phase_start_us) ? (now_us - renderer->phase_start_us) : 0ULL;
    uint32_t scale = 255U;
    uint32_t slew = LED_SLEW_SMOOTH;
    if (target.pattern == E528H_LED_PAT_IDENTIFY) {
        scale = breath_curve(elapsed, LED_IDENTIFY_HALF_PERIOD_US);
        slew = LED_SLEW_FAST;
    } else if (target.pattern == E528H_LED_PAT_BOOT) {
        scale = 255U;
        slew = LED_SLEW_SLOW;
    } else if (target.pattern == E528H_LED_PAT_DOUBLE) {
        scale = double_pulse_scale(elapsed);
        slew = LED_SLEW_FAST;
    } else if (target.pattern == E528H_LED_PAT_WAIT_SCAN) {
        scale = breath_curve(elapsed, LED_WAIT_SCAN_HALF_PERIOD_US);
        slew = LED_SLEW_SLOW;
    } else {
        scale = breath_curve(elapsed, LED_WAIT_ADV_HALF_PERIOD_US);
        slew = LED_SLEW_SMOOTH;
    }

    uint32_t tgt_g = ((((target.base_color >> 16U) & 0xFFU) << LED_FP_SHIFT) * scale + 127U) / 255U;
    uint32_t tgt_r = ((((target.base_color >> 8U) & 0xFFU) << LED_FP_SHIFT) * scale + 127U) / 255U;
    uint32_t tgt_b = (((target.base_color & 0xFFU) << LED_FP_SHIFT) * scale + 127U) / 255U;

    renderer->cur_g = slew_channel(renderer->cur_g, tgt_g, slew);
    renderer->cur_r = slew_channel(renderer->cur_r, tgt_r, slew);
    renderer->cur_b = slew_channel(renderer->cur_b, tgt_b, slew);

    uint32_t out_g = (renderer->cur_g + (LED_FP_SCALE >> 1U)) >> LED_FP_SHIFT;
    uint32_t out_r = (renderer->cur_r + (LED_FP_SCALE >> 1U)) >> LED_FP_SHIFT;
    uint32_t out_b = (renderer->cur_b + (LED_FP_SCALE >> 1U)) >> LED_FP_SHIFT;
    *color_out = (out_g << 16U) | (out_r << 8U) | out_b;
    return *color_out != renderer->shown;
}

void e528h_led_renderer_commit(e528h_led_renderer_t *renderer, uint32_t color)
{
    if (renderer != NULL) {
        renderer->shown = color;
    }
}

e528h_led_dap_result_t e528h_led_classify_dap_response(uint8_t command, const uint8_t *response,
                                                       uint16_t response_size)
{
    if (response == NULL) {
        return E528H_LED_DAP_IGNORE;
    }
    uint8_t status = 0U;
    if (command == LED_DAP_CMD_TRANSFER) {
        if (response_size < 3U || response[0] != LED_DAP_CMD_TRANSFER) {
            return E528H_LED_DAP_IGNORE;
        }
        status = response[2];
    } else if (command == LED_DAP_CMD_TRANSFER_BLOCK) {
        if (response_size < 4U || response[0] != LED_DAP_CMD_TRANSFER_BLOCK) {
            return E528H_LED_DAP_IGNORE;
        }
        status = response[3];
    } else {
        return E528H_LED_DAP_IGNORE;
    }

    if (status == 0U) {
        return E528H_LED_DAP_IGNORE;
    }
    if ((status & LED_DAP_TRANSFER_ERROR) != 0U) {
        return E528H_LED_DAP_ERROR;
    }
    uint8_t ack = status & LED_DAP_ACK_MASK;
    if (ack == LED_DAP_TRANSFER_OK) {
        return E528H_LED_DAP_OK;
    }
    if (ack == LED_DAP_TRANSFER_FAULT) {
        /* Single sticky FAULT can occur during normal debugger probing; avoid false red alerts. */
        return E528H_LED_DAP_IGNORE;
    }
    /* WAIT timeout (0x02) or invalid/NO_ACK (e.g. 0x07) indicates an actual SWD link/target error. */
    if (ack == LED_DAP_TRANSFER_WAIT || ack != 0U) {
        return E528H_LED_DAP_ERROR;
    }
    return E528H_LED_DAP_IGNORE;
}
