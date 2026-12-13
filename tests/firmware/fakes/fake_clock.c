/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "fake_clock.h"

static uint64_t g_fake_now_us;

void fake_clock_reset(uint64_t initial_us)
{
    g_fake_now_us = initial_us;
}

void fake_clock_set_us(uint64_t now_us)
{
    g_fake_now_us = now_us;
}

void fake_clock_advance_us(uint64_t delta_us)
{
    g_fake_now_us += delta_us;
}

uint64_t fake_clock_now_us(void)
{
    return g_fake_now_us;
}

uint64_t uapi_tcxo_get_us(void)
{
    return g_fake_now_us;
}

void uapi_tcxo_delay_us(uint32_t delay_us)
{
    g_fake_now_us += (uint64_t)delay_us;
}
