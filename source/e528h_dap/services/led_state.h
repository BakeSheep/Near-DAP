/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_SERVICES_LED_STATE_H
#define E528H_SERVICES_LED_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include "core/session.h"

/* WS2812 pixel encoding is 24-bit GRB (bits 23..16 = G, 15..8 = R, 7..0 = B). */
#define E528H_LED_COLOR_OFF        0x000000U
#define E528H_LED_COLOR_READY      0x060000U /* Soft green: idle and ready. */
#define E528H_LED_COLOR_ERROR      0x001600U /* Red: Wi-Fi, SWD, or UART error. */
#define E528H_LED_COLOR_SWD_UART   0x0A000CU /* Bright cyan: wired SWD active / streaming. */
#define E528H_LED_COLOR_SWD_SLE    0x000010U /* Bright blue: SLE SWD active / streaming. */
#define E528H_LED_COLOR_SWD_WIFI   0x050E00U /* Warm amber: Wi-Fi SWD active / streaming. */
#define E528H_LED_COLOR_SLE_ADV    0x000006U /* Dim blue: SLE target advertising. */
#define E528H_LED_COLOR_SLE_SCAN   0x00000AU /* Medium blue: SLE host scanning. */
#define E528H_LED_COLOR_SLE_CONN   0x000010U /* Blue: SLE connecting / handshake. */
#define E528H_LED_COLOR_WIFI_CONN  0x040B00U /* Amber: Wi-Fi joining / DHCP. */
#define E528H_LED_COLOR_BOOT       0x0E0E0EU /* Soft white: 300 ms boot alive pulse. */
#define E528H_LED_COLOR_IDENTIFY   0x282828U /* Bright white: board identify locate. */

typedef enum {
    E528H_LED_PAT_OFF = 0,
    E528H_LED_PAT_SOLID = 1,
    E528H_LED_PAT_BOOT = 2,
    E528H_LED_PAT_WAIT_ADV = 3,
    E528H_LED_PAT_WAIT_SCAN = 4,
    E528H_LED_PAT_DOUBLE = 5,
    E528H_LED_PAT_IDENTIFY = 6,
} e528h_led_pattern_t;

typedef enum {
    E528H_LED_DAP_IGNORE = 0,
    E528H_LED_DAP_OK = 1,
    E528H_LED_DAP_ERROR = 2,
} e528h_led_dap_result_t;

typedef struct {
    uint64_t now_us;
    uint64_t boot_until_us;
    uint64_t identify_until_us;
    uint64_t error_until_us;
    e528h_stream_sink_t port_owner;
    e528h_stream_sink_t stream_sink;
    uint64_t activity_until_us[E528H_STREAM_SINK_WIFI + 1];
    bool sle_stream_host_active;
    bool sle_link_ready;
    bool sle_enabled;
    bool sle_advertising;
    bool sle_scanning;
    bool sle_connecting;
    bool sle_connected;
    bool wifi_ready;
    bool wifi_connecting;
    bool wifi_alert;
    bool bin_active;
    bool bin_wired_active;
} e528h_led_inputs_t;

typedef struct {
    uint32_t base_color;
    e528h_led_pattern_t pattern;
} e528h_led_target_t;

typedef struct {
    uint32_t shown;
    uint32_t cur_g;
    uint32_t cur_r;
    uint32_t cur_b;
    uint64_t phase_start_us;
    uint32_t last_base;
    e528h_led_pattern_t last_pattern;
} e528h_led_renderer_t;

void e528h_led_renderer_init(e528h_led_renderer_t *renderer);
e528h_led_target_t e528h_led_eval(const e528h_led_inputs_t *in);
bool e528h_led_render_step(e528h_led_renderer_t *renderer, uint64_t now_us, e528h_led_target_t target,
                           uint32_t *color_out);
void e528h_led_renderer_commit(e528h_led_renderer_t *renderer, uint32_t color);
e528h_led_dap_result_t e528h_led_classify_dap_response(uint8_t command, const uint8_t *response,
                                                       uint16_t response_size);

#endif
