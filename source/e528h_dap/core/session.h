/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_CORE_SESSION_H
#define E528H_CORE_SESSION_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    E528H_DAP_NONE = -1,
    E528H_STREAM_SINK_UART = 0,
    E528H_STREAM_SINK_SLE = 1,
    E528H_STREAM_SINK_WIFI = 2,
} e528h_stream_sink_t;

typedef struct {
    e528h_stream_sink_t sink;
    uint32_t generation;
} e528h_dap_session_t;

static inline bool e528h_dap_sink_is_valid(e528h_stream_sink_t sink)
{
    return sink == E528H_STREAM_SINK_UART ||
           sink == E528H_STREAM_SINK_SLE ||
           sink == E528H_STREAM_SINK_WIFI;
}

static inline bool e528h_dap_same_session(e528h_dap_session_t a, e528h_dap_session_t b)
{
    return a.sink == b.sink && a.generation == b.generation;
}

/* Explicit SWD priority table (wired UART > SLE > Wi-Fi > NONE/other) so future
 * non-SWD transports or enum values never accidentally inherit SWD priority. */
static inline uint8_t e528h_dap_sink_swd_priority(e528h_stream_sink_t sink)
{
    switch (sink) {
        case E528H_STREAM_SINK_UART:
            return 3U;
        case E528H_STREAM_SINK_SLE:
            return 2U;
        case E528H_STREAM_SINK_WIFI:
            return 1U;
        default:
            return 0U;
    }
}

static inline bool e528h_dap_higher_priority(e528h_stream_sink_t candidate, e528h_stream_sink_t current)
{
    uint8_t cand_prio = e528h_dap_sink_swd_priority(candidate);
    return cand_prio > 0U && cand_prio > e528h_dap_sink_swd_priority(current);
}

#endif
