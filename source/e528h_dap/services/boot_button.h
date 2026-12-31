/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_SERVICES_BOOT_BUTTON_H
#define E528H_SERVICES_BOOT_BUTTON_H

#include <stdbool.h>
#include <stdint.h>

/* Onboard S2 (BOOT) on GPIO_03 (active HIGH, external 100k pulldown).
 * - Long press (1.5 s): force switch to persistent WIRED mode.
 * - Double click: switch to persistent SLE mode.
 * - Triple click: switch to persistent WIFI mode (requires saved credentials).
 * - Single click: ignored to prevent accidental touches. */
#define E528H_BOOT_BTN_DEBOUNCE_US 30000ULL
#define E528H_BOOT_BTN_CLICK_MAX_PRESS_US 500000ULL
#define E528H_BOOT_BTN_LONG_PRESS_US 1500000ULL
#define E528H_BOOT_BTN_CLICK_GAP_US 400000ULL

typedef enum {
    E528H_BOOT_BTN_EVT_NONE = 0,
    E528H_BOOT_BTN_EVT_LONG_PRESS = 1,
    E528H_BOOT_BTN_EVT_DOUBLE_CLICK = 2,
    E528H_BOOT_BTN_EVT_TRIPLE_CLICK = 3,
} e528h_boot_btn_event_t;

typedef struct {
    bool armed;
    bool debounced_pressed;
    bool raw_last;
    bool long_fired;
    uint8_t click_count;
    uint64_t raw_since_us;
    uint64_t pressed_since_us;
    uint64_t last_release_us;
} e528h_boot_btn_t;

void e528h_boot_btn_init(e528h_boot_btn_t *btn, bool initial_pressed, uint64_t now_us);
e528h_boot_btn_event_t e528h_boot_btn_poll(e528h_boot_btn_t *btn, bool raw_pressed, uint64_t now_us);

#endif
