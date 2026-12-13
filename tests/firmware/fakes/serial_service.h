/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TEST_FAKE_SERIAL_SERVICE_H
#define E528H_TEST_FAKE_SERIAL_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board/resources.h"
#include "services/service.h"

#ifdef E528H_ENABLE_TEST_SERVICES

#define E528H_MOCK_SERIAL_QUEUE_DEPTH 4U
#define E528H_MOCK_SERIAL_FRAME_MAX 64U

typedef struct {
    uint32_t res_mask;
    uint8_t dma_channels;
    uint16_t initial_credits;
} e528h_mock_serial_cfg_t;

typedef struct {
    bool open;
    e528h_dap_session_t owner;
    uint32_t tx_queued;
    uint32_t rx_queued;
    uint32_t tx_completed;
    uint32_t busy_rejects;
    uint32_t stale_callbacks_ignored;
    uint16_t tx_credits;
} e528h_mock_serial_stats_t;

void e528h_mock_serial_bind_resources(e528h_res_manager_t *mgr);
void e528h_mock_serial_reset(void);
const e528h_service_ops_t *e528h_mock_serial_service_ops(void);

void e528h_mock_serial_grant_credits(uint16_t credits);
bool e528h_mock_serial_drain_tx(uint8_t *out, size_t max_len, size_t *len_out);
bool e528h_mock_serial_inject_rx(uint32_t session_gen, const uint8_t *data, size_t len);
bool e528h_mock_serial_pop_rx(e528h_dap_session_t session, uint8_t *out, size_t max_len, size_t *len_out);
bool e528h_mock_serial_on_hw_complete(uint32_t callback_gen);
void e528h_mock_serial_get_stats(e528h_mock_serial_stats_t *out);

#endif /* E528H_ENABLE_TEST_SERVICES */
#endif
