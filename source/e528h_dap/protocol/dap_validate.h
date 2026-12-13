/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_PROTOCOL_DAP_VALIDATE_H
#define E528H_PROTOCOL_DAP_VALIDATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define E528H_DAP_MAX_RETRIES 8000U
#define E528H_DAP_ATOMIC_MAX_COMMANDS 64U
#define E528H_DAP_INFO_MAX_RESPONSE_SIZE 32U

typedef struct {
    size_t req_len;
    size_t max_rsp_len;
    bool abortable;
    bool is_atomic;
} e528h_dap_validate_info_t;

bool e528h_dap_validate_command(const uint8_t *packet, size_t size, size_t max_rsp_capacity,
                                e528h_dap_validate_info_t *info_out);
bool e528h_dap_validate_and_sanitize(uint8_t *packet, size_t size, size_t max_rsp_capacity,
                                     e528h_dap_validate_info_t *info_out);

#endif
