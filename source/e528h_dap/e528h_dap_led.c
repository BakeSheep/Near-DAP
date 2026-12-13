/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "e528h_dap_transport.h"
#include "board/resources.h"
#include "arch_encoding.h"
#include "DAP.h"
#include "gpio.h"
#include "pinctrl.h"
#include "soc_osal.h"
#include "tcxo.h"

#define LED_PIN GPIO_05
_Static_assert(LED_PIN == E528H_BOARD_PIN_LED, "LED_PIN must match board/resources.h");
#define LED_PIN_MODE PIN_MODE_4
#define LED_PIN_MASK (1U << LED_PIN)
#define LED_GPIO ((gpio_group_regs_t *)(uintptr_t)GPIO_CHANNEL_0_BASE_ADDR)
#define LED_BIT_NS 1260U
#define LED_ZERO_HIGH_NS 350U
#define LED_ONE_HIGH_NS 900U
#define LED_CALIBRATION_US 1000U
#define LED_ACTIVITY_US 1500000ULL
#define LED_BOOT_PULSE_US 300000ULL
#define LED_IDENTIFY_MAX_MS 10000U
#define LED_POLL_MS 16U
#define LED_IDLE_HALF_PERIOD_US 1200000U
#define LED_WAIT_ADV_HALF_PERIOD_US 1800000U
#define LED_WAIT_SCAN_HALF_PERIOD_US 750000U
#define LED_SLOW_HALF_PERIOD_US 500000U
#define LED_FAST_HALF_PERIOD_US 130000U
#define LED_IDENTIFY_HALF_PERIOD_US 90000U
#define LED_IDLE_MIN_SCALE 42U
#define LED_FP_SHIFT 4U
#define LED_FP_SCALE (1U << LED_FP_SHIFT)
#define LED_SLEW_SMOOTH 10U
#define LED_SLEW_SLOW 24U
#define LED_SLEW_FAST 48U
#define LED_CURVE_SEGMENTS 32U

#define LED_COLOR_WIRED_IDLE 0x060000U
#define LED_COLOR_SLE_ADV 0x000006U
#define LED_COLOR_SLE_SCAN 0x00000AU
#define LED_COLOR_SLE_CONN 0x000010U
#define LED_COLOR_WIFI_CONN 0x040B00U
#define LED_COLOR_ALERT 0x001600U
#define LED_COLOR_BOOT 0x0E0E0EU
#define LED_COLOR_IDENTIFY 0x282828U

typedef enum {
    LED_STEADY,
    LED_SOLID,
    LED_SLOW,
    LED_FAST,
    LED_WAIT_ADV,
    LED_WAIT_SCAN,
    LED_DOUBLE,
    LED_BOOT,
    LED_IDENTIFY,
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
static volatile uint64_t g_identify_until_us;
static uint32_t g_bit_ticks;
static uint32_t g_zero_ticks;
static uint32_t g_one_ticks;

static void note_activity(e528h_stream_sink_t sink, led_pattern_t pattern)
{
    if (!e528h_dap_sink_is_valid(sink)) {
        return;
    }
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
        case ID_DAP_ExecuteCommands:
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
    /* Hold steady bright during autonomous streaming to eliminate 30 us IRQ-off jitter on Host and Target. */
    note_activity(sink, LED_SOLID);
}

void e528h_dap_led_clear_activity(e528h_stream_sink_t sink)
{
    if (!e528h_dap_sink_is_valid(sink)) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    g_activity[sink].until_us = 0U;
    osal_irq_restore(irq);
}

void e528h_dap_led_identify(uint32_t duration_ms)
{
    if (duration_ms > LED_IDENTIFY_MAX_MS) {
        duration_ms = LED_IDENTIFY_MAX_MS;
    }
    uint64_t until = (duration_ms == 0U) ? 0ULL : (uapi_tcxo_get_us() + (uint64_t)duration_ms * 1000ULL);
    unsigned int irq = osal_irq_lock();
    g_identify_until_us = until;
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

static void calibrate_pixel_timing(void)
{
    uint32_t samples[3] = {0};
    uint32_t valid = 0U;
    for (uint32_t i = 0U; i < 3U; i++) {
        unsigned int irq = osal_irq_lock();
        uint64_t start_us = uapi_tcxo_get_us();
        uint32_t start_cycles = (uint32_t)rdcycle();
        osal_irq_restore(irq);
        uapi_tcxo_delay_us(LED_CALIBRATION_US);
        irq = osal_irq_lock();
        uint64_t end_us = uapi_tcxo_get_us();
        uint32_t end_cycles = (uint32_t)rdcycle();
        osal_irq_restore(irq);
        uint32_t elapsed_cycles = end_cycles - start_cycles;
        uint32_t elapsed_us = (uint32_t)(end_us - start_us);
        if (elapsed_us > 0U && elapsed_cycles >= elapsed_us) {
            samples[valid++] = (elapsed_cycles + elapsed_us / 2U) / elapsed_us;
        }
    }
    uint32_t cycles_per_us = CPU_CLOCK / 1000000U;
    if (valid == 3U) {
        if (samples[0] > samples[1]) {
            uint32_t t = samples[0];
            samples[0] = samples[1];
            samples[1] = t;
        }
        if (samples[1] > samples[2]) {
            uint32_t t = samples[1];
            samples[1] = samples[2];
            samples[2] = t;
        }
        if (samples[0] > samples[1]) {
            uint32_t t = samples[0];
            samples[0] = samples[1];
            samples[1] = t;
        }
        cycles_per_us = samples[1];
    } else if (valid > 0U) {
        cycles_per_us = samples[0];
    }
    if (cycles_per_us < 40U || cycles_per_us > 480U) {
        cycles_per_us = CPU_CLOCK / 1000000U;
    }
    g_bit_ticks = cycles_per_us * LED_BIT_NS / 1000U;
    g_zero_ticks = cycles_per_us * LED_ZERO_HIGH_NS / 1000U;
    g_one_ticks = cycles_per_us * LED_ONE_HIGH_NS / 1000U;
}

static bool set_pixel(uint32_t color)
{
    if (g_bit_ticks == 0U) {
        calibrate_pixel_timing();
    }
    write_pixel(color, g_bit_ticks, g_zero_ticks, g_one_ticks);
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

static int led_task(void *arg)
{
    (void)arg;
    if (uapi_pin_set_mode(LED_PIN, LED_PIN_MODE) != ERRCODE_SUCC ||
        uapi_gpio_set_dir(LED_PIN, GPIO_DIRECTION_OUTPUT) != ERRCODE_SUCC ||
        uapi_gpio_set_val(LED_PIN, GPIO_LEVEL_LOW) != ERRCODE_SUCC) {
        return -1;
    }
    calibrate_pixel_timing();

    uint64_t boot_until = uapi_tcxo_get_us() + LED_BOOT_PULSE_US;
    uint32_t shown = UINT32_MAX;
    uint32_t cur_g = 0U;
    uint32_t cur_r = 0U;
    uint32_t cur_b = 0U;
    uint64_t phase_start = 0U;
    uint32_t last_base = UINT32_MAX;
    led_pattern_t last_pattern = LED_STEADY;
    for (;;) {
        /* Each sleep also leaves DIN low for the pixel's reset interval. */
        osal_msleep(LED_POLL_MS);
        uint64_t now = uapi_tcxo_get_us();

        unsigned int irq = osal_irq_lock();
        uint64_t identify_until = g_identify_until_us;
        osal_irq_restore(irq);

        uint32_t base = 0U;
        led_pattern_t pattern = LED_STEADY;

        if (identify_until != 0ULL && now < identify_until) {
            base = LED_COLOR_IDENTIFY;
            pattern = LED_IDENTIFY;
        } else if (now < boot_until) {
            base = LED_COLOR_BOOT;
            pattern = LED_BOOT;
        } else {
            e528h_arbiter_snapshot_t arb_snap;
            e528h_dap_get_arbiter_snapshot(&arb_snap);
            e528h_stream_sink_t sink = arb_snap.owner.sink;
            e528h_stream_sink_t stream = e528h_dap_stream_running_sink();
            if (e528h_dap_higher_priority(stream, sink)) {
                sink = stream;
            }
            if (sink == E528H_DAP_NONE) {
                if (e528h_dap_sle_link_ready()) {
                    sink = E528H_STREAM_SINK_SLE;
                } else if (e528h_dap_wifi_ready() && e528h_dap_wifi_led_state() != E528H_WIFI_LED_ALERT) {
                    sink = E528H_STREAM_SINK_WIFI;
                }
            }
            if (e528h_dap_sink_is_valid(sink)) {
                irq = osal_irq_lock();
                led_activity_t activity = g_activity[sink];
                osal_irq_restore(irq);
                base = g_colors[sink];
                if (sink == stream) {
                    /* Hold steady bright across all streaming rates so 30 us IRQ-off LED writes never inject jitter. */
                    pattern = LED_SOLID;
                } else if (now < activity.until_us) {
                    pattern = activity.pattern;
                }
            } else {
                e528h_wifi_led_state_t wifi_led = e528h_dap_wifi_led_state();
                e528h_sle_status_t sle;
                e528h_dap_sle_get_status(&sle);
                if (wifi_led == E528H_WIFI_LED_ALERT) {
                    base = LED_COLOR_ALERT;
                    pattern = LED_DOUBLE;
                } else if (e528h_dap_bin_wired_active()) {
                    base = LED_COLOR_WIRED_IDLE;
                    pattern = LED_STEADY;
                } else if (wifi_led == E528H_WIFI_LED_CONNECTING) {
                    base = LED_COLOR_WIFI_CONN;
                    pattern = LED_WAIT_SCAN;
                } else if (sle.sle_enabled && (sle.connecting || sle.connected)) {
                    base = LED_COLOR_SLE_CONN;
                    pattern = LED_DOUBLE;
                } else if (sle.sle_enabled && sle.scanning) {
                    base = LED_COLOR_SLE_SCAN;
                    pattern = LED_WAIT_SCAN;
                } else if (sle.sle_enabled && sle.advertising) {
                    base = LED_COLOR_SLE_ADV;
                    pattern = LED_WAIT_ADV;
                } else if (e528h_dap_bin_is_active()) {
                    base = LED_COLOR_WIRED_IDLE;
                    pattern = LED_STEADY;
                }
            }
        }

        if (base != last_base || pattern != last_pattern) {
            phase_start = now;
            last_base = base;
            last_pattern = pattern;
        }

        uint32_t tgt_g = 0U;
        uint32_t tgt_r = 0U;
        uint32_t tgt_b = 0U;
        uint32_t slew = LED_SLEW_SMOOTH;
        if (base != 0U) {
            uint32_t scale;
            if (pattern == LED_IDENTIFY) {
                scale = breath_curve(now - phase_start, LED_IDENTIFY_HALF_PERIOD_US);
                slew = LED_SLEW_FAST;
            } else if (pattern == LED_BOOT || pattern == LED_SOLID) {
                scale = 255U;
                slew = LED_SLEW_SLOW;
            } else if (pattern == LED_FAST) {
                scale = breath_curve(now - phase_start, LED_FAST_HALF_PERIOD_US);
                slew = LED_SLEW_FAST;
            } else if (pattern == LED_SLOW) {
                scale = breath_curve(now - phase_start, LED_SLOW_HALF_PERIOD_US);
                slew = LED_SLEW_SLOW;
            } else if (pattern == LED_DOUBLE) {
                scale = double_pulse_scale(now - phase_start);
                slew = LED_SLEW_FAST;
            } else if (pattern == LED_WAIT_SCAN) {
                scale = breath_curve(now - phase_start, LED_WAIT_SCAN_HALF_PERIOD_US);
                slew = LED_SLEW_SLOW;
            } else if (pattern == LED_WAIT_ADV) {
                scale = breath_curve(now - phase_start, LED_WAIT_ADV_HALF_PERIOD_US);
                slew = LED_SLEW_SMOOTH;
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
