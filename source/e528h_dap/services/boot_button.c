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
    btn->click_count = 0U;
    btn->raw_since_us = now_us;
    btn->pressed_since_us = initial_pressed ? now_us : 0ULL;
    btn->last_release_us = 0ULL;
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
        if (!btn->debounced_pressed) {
            bool was_armed = btn->armed;
            bool was_long = btn->long_fired;
            uint64_t held_since = btn->pressed_since_us;
            bool short_click = (held_since != 0ULL && now_us >= held_since &&
                                (now_us - held_since) < E528H_BOOT_BTN_CLICK_MAX_PRESS_US);
            btn->armed = true;
            btn->long_fired = false;
            btn->pressed_since_us = 0ULL;
            if (was_armed && !was_long && short_click) {
                btn->click_count++;
                btn->last_release_us = now_us;
                if (btn->click_count >= 3U) {
                    btn->click_count = 0U;
                    return E528H_BOOT_BTN_EVT_TRIPLE_CLICK;
                }
            } else {
                btn->click_count = 0U;
            }
        } else {
            btn->long_fired = false;
            btn->pressed_since_us = now_us;
        }
    }
    if (btn->armed && btn->debounced_pressed && !btn->long_fired && now_us >= btn->pressed_since_us &&
        (now_us - btn->pressed_since_us) >= E528H_BOOT_BTN_LONG_PRESS_US) {
        btn->long_fired = true;
        btn->click_count = 0U;
        return E528H_BOOT_BTN_EVT_LONG_PRESS;
    }
    if (btn->armed && !btn->debounced_pressed && btn->click_count > 0U && now_us >= btn->last_release_us &&
        (now_us - btn->last_release_us) >= E528H_BOOT_BTN_CLICK_GAP_US) {
        uint8_t clicks = btn->click_count;
        btn->click_count = 0U;
        if (clicks == 2U) {
            return E528H_BOOT_BTN_EVT_DOUBLE_CLICK;
        }
    }
    return E528H_BOOT_BTN_EVT_NONE;
}
