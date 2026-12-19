/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_STREAM_READ_PLAN_H
#define E528H_STREAM_READ_PLAN_H

#include "stream/stream_types.h"

void e528h_stream_compile_read_plan(e528h_stream_cfg_t *cfg);
uint32_t e528h_stream_compute_auto_rate_hz(e528h_stream_sink_t sink, uint32_t uart_baudrate, uint8_t record_bytes,
                                           uint8_t bus_val_count, bool single_mem_fast, uint32_t requested_cap_hz);

#endif
