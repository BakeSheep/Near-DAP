/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "e528h_dap_transport.h"
#include "arch_encoding.h"
#include "DAP.h"
#include "gpio.h"
#include "pinctrl.h"
#include "soc_osal.h"
#include "tcxo.h"

#define LED_PIN GPIO_05
#define LED_PIN_MODE PIN_MODE_4
#define LED_PIN_MASK (1U << LED_PIN)
#define LED_GPIO ((gpio_group_regs_t *)(uintptr_t)GPIO_CHANNEL_0_BASE_ADDR)
#define LED_BIT_NS 1260U
#define LED_ZERO_HIGH_NS 350U
#define LED_ONE_HIGH_NS 900U
#define LED_CALIBRATION_US 100U
#define LED_ACTIVITY_US 1500000ULL
#define LED_POLL_MS 16U
#define LED_IDLE_HALF_PERIOD_US 1200000U
#define LED_SLOW_HALF_PERIOD_US 500000U
#define LED_FAST_HALF_PERIOD_US 130000U
#define LED_IDLE_MIN_SCALE 42U
#define LED_FP_SHIFT 4U
#define LED_FP_SCALE (1U << LED_FP_SHIFT)
#define LED_SLEW_SMOOTH 10U
#define LED_SLEW_SLOW 24U
#define LED_SLEW_FAST 48U
#define LED_CURVE_SEGMENTS 32U

typedef enum {
    LED_STEADY,
    LED_SLOW,
    LED_FAST,
} led_pattern_t;

typedef struct {
    uint64_t until_us;
    led_pattern_t pattern;
} led_activity_t;

/* The pixel takes green, red, then blue, most significant bit first. */
static const uint32_t g_colors[] = {
    [E528H_STREAM_SINK_UART] = 0x0C0000U,
    [E528H_STREAM_SINK_SLE] = 0x00000EU,
    [E528H_STREAM_SINK_WIFI] = 0x050E00U,
};
/* Gamma-shaped raised-cosine breathing curve: round(255 * ((1 - cos(pi * i / 32)) / 2)^1.6). */
static const uint8_t g_breath_lut[LED_CURVE_SEGMENTS + 1U] = {
    0U,   0U,   0U,   1U,   1U,   3U,   5U,   8U,   12U,  17U,  23U,  30U,  39U,  49U,  59U,  71U,  84U,
    98U,  112U, 126U, 141U, 156U, 171U, 185U, 198U, 210U, 221U, 231U, 240U, 246U, 251U, 254U, 255U,
};
static led_activity_t g_activity[E528H_STREAM_SINK_WIFI + 1];

static void note_activity(e528h_stream_sink_t sink, led_pattern_t pattern)
{
    uint64_t until_us = uapi_tcxo_get_us() + LED_ACTIVITY_US;
    unsigned int irq = osal_irq_lock();
    g_activity[sink] = (led_activity_t){ .until_us = until_us, .pattern = pattern };
    osal_irq_restore(irq);
}

void e528h_dap_led_note_command(e528h_stream_sink_t sink, uint8_t command, bool native)
{
    switch (command) {
        case ID_DAP_Connect:
        case ID_DAP_Transfer:
        case ID_DAP_TransferBlock:
        case ID_DAP_WriteABORT:
        case ID_DAP_ResetTarget:
        case ID_DAP_SWJ_Pins:
        case ID_DAP_SWJ_Sequence:
        case ID_DAP_SWD_Sequence:
            note_activity(sink, native ? LED_FAST : LED_SLOW);
            break;
        case ID_DAP_Disconnect:
            e528h_dap_led_clear_activity(sink);
            break;
        default:
            break;
    }
}

void e528h_dap_led_note_stream(e528h_stream_sink_t sink)
{
    note_activity(sink, LED_FAST);
}

void e528h_dap_led_clear_activity(e528h_stream_sink_t sink)
{
    unsigned int irq = osal_irq_lock();
    g_activity[sink].until_us = 0U;
    osal_irq_restore(irq);
}

/* Keep the timed GPIO writes in SRAM and mask interrupts only for the 24-bit frame. */
__attribute__((section(".patch.text.on.sram"), noinline))
static void write_pixel(uint32_t color, uint32_t bit_ticks, uint32_t zero_ticks, uint32_t one_ticks)
{
    unsigned int irq = osal_irq_lock();
    uint32_t edge = (uint32_t)rdcycle() - bit_ticks;
    for (uint32_t mask = 1U << 23U; mask != 0U; mask >>= 1U) {
        uint32_t high_ticks = (color & mask) != 0U ? one_ticks : zero_ticks;
        while ((uint32_t)rdcycle() - edge < bit_ticks) {
        }
        edge = (uint32_t)rdcycle();
        LED_GPIO->gpio_data_set = LED_PIN_MASK;
        while ((uint32_t)rdcycle() - edge < high_ticks) {
        }
        LED_GPIO->gpio_data_clr = LED_PIN_MASK;
    }
    osal_irq_restore(irq);
}

static bool set_pixel(uint32_t color)
{
    uint64_t start_us = uapi_tcxo_get_us();
    uint32_t start_cycles = (uint32_t)rdcycle();
    uapi_tcxo_delay_us(LED_CALIBRATION_US);
    uint32_t elapsed_cycles = (uint32_t)rdcycle() - start_cycles;
    uint32_t elapsed_us = (uint32_t)(uapi_tcxo_get_us() - start_us);
    if (elapsed_us == 0U || elapsed_cycles < elapsed_us) {
        return false;
    }
    uint32_t cycles_per_us = (elapsed_cycles + elapsed_us / 2U) / elapsed_us;
    write_pixel(color, cycles_per_us * LED_BIT_NS / 1000U, cycles_per_us * LED_ZERO_HIGH_NS / 1000U,
                cycles_per_us * LED_ONE_HIGH_NS / 1000U);
    return true;
}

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

static int led_task(void *arg)
{
    (void)arg;
    if (uapi_pin_set_mode(LED_PIN, LED_PIN_MODE) != ERRCODE_SUCC ||
        uapi_gpio_set_dir(LED_PIN, GPIO_DIRECTION_OUTPUT) != ERRCODE_SUCC ||
        uapi_gpio_set_val(LED_PIN, GPIO_LEVEL_LOW) != ERRCODE_SUCC) {
        return -1;
    }

    uint32_t shown = UINT32_MAX;
    uint32_t cur_g = 0U;
    uint32_t cur_r = 0U;
    uint32_t cur_b = 0U;
    uint64_t phase_start = 0U;
    e528h_stream_sink_t last_sink = E528H_DAP_NONE;
    led_pattern_t last_pattern = LED_STEADY;
    for (;;) {
        /* Each sleep also leaves DIN low for the pixel's reset interval. */
        osal_msleep(LED_POLL_MS);
        e528h_stream_sink_t sink = e528h_dap_port_owner();
        e528h_stream_sink_t stream = e528h_dap_stream_running_sink();
        if (e528h_dap_higher_priority(stream, sink)) {
            sink = stream;
        }
        if (sink == E528H_DAP_NONE) {
            if (e528h_dap_sle_link_ready()) {
                sink = E528H_STREAM_SINK_SLE;
            } else if (e528h_dap_wifi_ready()) {
                sink = E528H_STREAM_SINK_WIFI;
            }
        }

        uint64_t now = uapi_tcxo_get_us();
        led_pattern_t pattern = LED_STEADY;
        if (sink != E528H_DAP_NONE) {
            unsigned int irq = osal_irq_lock();
            led_activity_t activity = g_activity[sink];
            osal_irq_restore(irq);
            if (sink == stream) {
                pattern = LED_FAST;
            } else if (now < activity.until_us) {
                pattern = activity.pattern;
            }
        }

        if (sink != last_sink || pattern != last_pattern) {
            phase_start = now;
            last_sink = sink;
            last_pattern = pattern;
        }

        uint32_t tgt_g = 0U;
        uint32_t tgt_r = 0U;
        uint32_t tgt_b = 0U;
        uint32_t slew = LED_SLEW_SMOOTH;
        if (sink != E528H_DAP_NONE) {
            uint32_t base = g_colors[sink];
            uint32_t scale;
            if (pattern == LED_FAST) {
                scale = breath_curve(now - phase_start, LED_FAST_HALF_PERIOD_US);
                slew = LED_SLEW_FAST;
            } else if (pattern == LED_SLOW) {
                scale = breath_curve(now - phase_start, LED_SLOW_HALF_PERIOD_US);
                slew = LED_SLEW_SLOW;
            } else {
                uint32_t wave = breath_curve(now - phase_start, LED_IDLE_HALF_PERIOD_US);
                scale = LED_IDLE_MIN_SCALE + ((255U - LED_IDLE_MIN_SCALE) * wave + 127U) / 255U;
            }
            tgt_g = ((((base >> 16U) & 0xFFU) << LED_FP_SHIFT) * scale + 127U) / 255U;
            tgt_r = ((((base >> 8U) & 0xFFU) << LED_FP_SHIFT) * scale + 127U) / 255U;
            tgt_b = (((base & 0xFFU) << LED_FP_SHIFT) * scale + 127U) / 255U;
        }

        cur_g = slew_channel(cur_g, tgt_g, slew);
        cur_r = slew_channel(cur_r, tgt_r, slew);
        cur_b = slew_channel(cur_b, tgt_b, slew);

        uint32_t out_g = (cur_g + (LED_FP_SCALE >> 1U)) >> LED_FP_SHIFT;
        uint32_t out_r = (cur_r + (LED_FP_SCALE >> 1U)) >> LED_FP_SHIFT;
        uint32_t out_b = (cur_b + (LED_FP_SCALE >> 1U)) >> LED_FP_SHIFT;
        uint32_t color = (out_g << 16U) | (out_r << 8U) | out_b;
        if (color != shown && set_pixel(color)) {
            shown = color;
        }
    }
    return 0;
}

void e528h_dap_led_start(void)
{
    osal_kthread_lock();
    osal_task *task = osal_kthread_create(led_task, NULL, "E528hDapLed", 0x800U);
    if (task != NULL) {
        osal_kthread_set_priority(task, 24U);
        osal_kfree(task);
    }
    osal_kthread_unlock();
}
