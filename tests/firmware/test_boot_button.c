/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include "services/boot_button.h"
#include "test_assert.h"

static void test_boot_button_long_press_and_boot_strapping_guard(void)
{
    e528h_boot_btn_t btn;

    /* 1. Normal boot (button released): armed immediately. */
    e528h_boot_btn_init(&btn, false, 0ULL);
    TEST_CHECK(btn.armed && !btn.debounced_pressed);

    /* Glitch < 30 ms is ignored. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 10000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 35000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(!btn.debounced_pressed);

    /* Single short click (200 ms) is ignored even after the multi-click gap elapses. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 100000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 130000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(btn.debounced_pressed);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 300000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 330000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(!btn.debounced_pressed && btn.click_count == 1U);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 750000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(btn.click_count == 0U);

    /* Short click followed by an aborted long press (1.0 s < 1.5 s) does NOT emit DOUBLE_CLICK. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 800000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 830000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 900000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 930000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(btn.click_count == 1U);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 1000000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 1030000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 2030000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 2060000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(btn.click_count == 0U);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 2500000ULL) == E528H_BOOT_BTN_EVT_NONE);

    /* Double click within 400 ms window emits DOUBLE_CLICK after gap expires. */
    uint64_t t = 3000000ULL;
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 30000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 100000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 130000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 220000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 250000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 320000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 350000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 749999ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 750000ULL) == E528H_BOOT_BTN_EVT_DOUBLE_CLICK);
    TEST_CHECK(btn.click_count == 0U);

    /* Triple click emits TRIPLE_CLICK immediately on 3rd debounced release. */
    t = 4000000ULL;
    for (int i = 0; i < 3; i++) {
        uint64_t base = t + (uint64_t)i * 200000ULL;
        TEST_CHECK(e528h_boot_btn_poll(&btn, true, base) == E528H_BOOT_BTN_EVT_NONE);
        TEST_CHECK(e528h_boot_btn_poll(&btn, true, base + 30000ULL) == E528H_BOOT_BTN_EVT_NONE);
        TEST_CHECK(e528h_boot_btn_poll(&btn, false, base + 100000ULL) == E528H_BOOT_BTN_EVT_NONE);
        e528h_boot_btn_event_t ev = e528h_boot_btn_poll(&btn, false, base + 130000ULL);
        TEST_CHECK(ev == (i == 2 ? E528H_BOOT_BTN_EVT_TRIPLE_CLICK : E528H_BOOT_BTN_EVT_NONE));
    }
    TEST_CHECK(btn.click_count == 0U);

    /* Long press >= 1500 ms fires exactly ONCE and cancels any prior click count. */
    t = 6000000ULL;
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 30000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 100000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 130000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(btn.click_count == 1U);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 200000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 230000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 230000ULL + 1499999ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 230000ULL + 1500000ULL) == E528H_BOOT_BTN_EVT_LONG_PRESS);
    TEST_CHECK(btn.click_count == 0U);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 230000ULL + 3000000ULL) == E528H_BOOT_BTN_EVT_NONE);
    /* Releasing after long press does not count as a click. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 3300000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 3330000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(btn.click_count == 0U);

    /* 2. Held during ROM boot strapping: must NOT fire until released and pressed anew. */
    e528h_boot_btn_init(&btn, true, 0ULL);
    TEST_CHECK(!btn.armed && btn.debounced_pressed);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 2000000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 5000000ULL) == E528H_BOOT_BTN_EVT_NONE);
    /* Release arms it without counting a click. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 5100000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 5130000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(btn.armed && !btn.debounced_pressed && btn.click_count == 0U);
    /* Subsequent hold for 1.5 s fires cleanly. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 5200000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 5230000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 6730000ULL) == E528H_BOOT_BTN_EVT_LONG_PRESS);
}

int main(void)
{
    test_boot_button_long_press_and_boot_strapping_guard();
    (void)printf("test_boot_button: PASS\n");
    return 0;
}
