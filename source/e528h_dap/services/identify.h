/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_SERVICES_IDENTIFY_H
#define E528H_SERVICES_IDENTIFY_H

#include <stdbool.h>
#include <stdint.h>

#define E528H_IDENTIFY_DEFAULT_MS 3000U
#define E528H_IDENTIFY_MAX_MS 10000U

typedef void (*e528h_identify_led_fn_t)(uint32_t duration_ms);

void e528h_identify_bind_led(e528h_identify_led_fn_t fn);
bool e528h_identify_trigger(uint32_t duration_ms, bool use_default);

#endif
