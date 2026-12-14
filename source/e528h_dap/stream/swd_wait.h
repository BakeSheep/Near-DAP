/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 */

#ifndef E528H_STREAM_SWD_WAIT_H
#define E528H_STREAM_SWD_WAIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "DAP_config.h"
#include "DAP.h"

/* Enter only after the first WAIT. No timer reads on successful SWD transfers.
 * Setup and cleanup have no running flag but share the same retry budget. */
static inline uint8_t e528h_stream_retry_wait(uint32_t request, uint32_t *data, const volatile bool *running)
{
    uint32_t retries = DAP_Data.transfer.retry_count;
    if (retries == 0U) {
        retries = 64U;
    }
    uint32_t start = TIMESTAMP_GET();
    while (retries-- != 0U && (running == NULL || *running) &&
           (uint32_t)(TIMESTAMP_GET() - start) < 80000U) {
        uint8_t ack = SWD_Transfer(request, data);
        if (ack != DAP_TRANSFER_WAIT) {
            return ack;
        }
    }
    return DAP_TRANSFER_WAIT;
}

#endif
