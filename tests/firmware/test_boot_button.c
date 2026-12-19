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

    /* Glitch < 50 ms is ignored. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 10000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 55000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(!btn.debounced_pressed);

    /* Short press (800 ms) does not trigger long-press. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 100000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 150000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(btn.debounced_pressed);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 900000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 950000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 1000000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(!btn.debounced_pressed);

    /* Long press >= 1500 ms fires exactly ONCE even if held much longer. */
    uint64_t t = 2000000ULL;
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 50000ULL) == E528H_BOOT_BTN_EVT_NONE); /* debounced at t+50ms */
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 50000ULL + 1499999ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 50000ULL + 1500000ULL) == E528H_BOOT_BTN_EVT_LONG_PRESS);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 50000ULL + 3000000ULL) == E528H_BOOT_BTN_EVT_NONE);

    /* Release + second long press fires again. */
    t = 6000000ULL;
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, t + 50000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 100000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 150000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, t + 1650000ULL) == E528H_BOOT_BTN_EVT_LONG_PRESS);

    /* 2. Held during ROM boot strapping: must NOT fire until released and pressed anew. */
    e528h_boot_btn_init(&btn, true, 0ULL);
    TEST_CHECK(!btn.armed && btn.debounced_pressed);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 2000000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 5000000ULL) == E528H_BOOT_BTN_EVT_NONE);
    /* Release arms it. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 5100000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, false, 5150000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(btn.armed && !btn.debounced_pressed);
    /* Subsequent hold for 1.5 s fires cleanly. */
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 5200000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 5250000ULL) == E528H_BOOT_BTN_EVT_NONE);
    TEST_CHECK(e528h_boot_btn_poll(&btn, true, 6750000ULL) == E528H_BOOT_BTN_EVT_LONG_PRESS);
}

int main(void)
{
    test_boot_button_long_press_and_boot_strapping_guard();
    (void)printf("test_boot_button: PASS\n");
    return 0;
}
