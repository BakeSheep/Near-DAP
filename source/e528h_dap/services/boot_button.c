/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "services/boot_button.h"

#include <stddef.h>

void e528h_boot_btn_init(e528h_boot_btn_t *btn, bool initial_pressed, uint64_t now_us)
{
    if (btn == NULL) {
        return;
    }
    btn->armed = !initial_pressed;
    btn->debounced_pressed = initial_pressed;
    btn->raw_last = initial_pressed;
    btn->long_fired = false;
    btn->raw_since_us = now_us;
    btn->pressed_since_us = initial_pressed ? now_us : 0ULL;
}

e528h_boot_btn_event_t e528h_boot_btn_poll(e528h_boot_btn_t *btn, bool raw_pressed, uint64_t now_us)
{
    if (btn == NULL) {
        return E528H_BOOT_BTN_EVT_NONE;
    }
    if (raw_pressed != btn->raw_last) {
        btn->raw_last = raw_pressed;
        btn->raw_since_us = now_us;
    }
    if (btn->raw_last != btn->debounced_pressed && now_us >= btn->raw_since_us &&
        (now_us - btn->raw_since_us) >= E528H_BOOT_BTN_DEBOUNCE_US) {
        btn->debounced_pressed = btn->raw_last;
        btn->long_fired = false;
        if (!btn->debounced_pressed) {
            btn->armed = true;
            btn->pressed_since_us = 0ULL;
        } else {
            btn->pressed_since_us = now_us;
        }
    }
    if (btn->armed && btn->debounced_pressed && !btn->long_fired && now_us >= btn->pressed_since_us &&
        (now_us - btn->pressed_since_us) >= E528H_BOOT_BTN_LONG_PRESS_US) {
        btn->long_fired = true;
        return E528H_BOOT_BTN_EVT_LONG_PRESS;
    }
    return E528H_BOOT_BTN_EVT_NONE;
}
