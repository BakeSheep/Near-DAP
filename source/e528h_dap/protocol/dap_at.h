/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_PROTOCOL_DAP_AT_H
#define E528H_PROTOCOL_DAP_AT_H

#include <stddef.h>
#include <stdint.h>

void e528h_dap_at_start(void);
void e528h_format_hex_upper(const uint8_t *bytes, size_t size, char *out);

#endif
