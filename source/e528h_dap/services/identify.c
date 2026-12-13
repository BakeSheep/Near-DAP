/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "services/identify.h"
#include "services/service.h"
#include <stddef.h>

#if !defined(NEAR_DAP_HOST_TEST)
extern void e528h_dap_led_identify(uint32_t duration_ms);
static e528h_identify_led_fn_t g_identify_led_fn = e528h_dap_led_identify;
#else
static e528h_identify_led_fn_t g_identify_led_fn = NULL;
#endif

void e528h_identify_bind_led(e528h_identify_led_fn_t fn)
{
    g_identify_led_fn = fn;
}

bool e528h_identify_trigger(uint32_t duration_ms, bool use_default)
{
    uint32_t resolved = use_default ? E528H_IDENTIFY_DEFAULT_MS : duration_ms;
    if (resolved > E528H_IDENTIFY_MAX_MS) {
        return false;
    }
    if (g_identify_led_fn != NULL) {
        g_identify_led_fn(resolved);
    }
    return true;
}
