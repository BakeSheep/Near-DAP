/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef NEAR_DAP_FAKE_CLOCK_H
#define NEAR_DAP_FAKE_CLOCK_H

#include <stdint.h>

void fake_clock_reset(uint64_t initial_us);
void fake_clock_set_us(uint64_t now_us);
void fake_clock_advance_us(uint64_t delta_us);
uint64_t fake_clock_now_us(void);

uint64_t uapi_tcxo_get_us(void);
void uapi_tcxo_delay_us(uint32_t delay_us);

#endif
