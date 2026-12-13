/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/link_policy.h"

bool e528h_wifi_security_type_allowed(int32_t sec_type)
{
    return sec_type == E528H_WIFI_SEC_WPA2PSK ||
           sec_type == E528H_WIFI_SEC_SAE ||
           sec_type == E528H_WIFI_SEC_WPA3_WPA2_PSK_MIX;
}

bool e528h_sle_should_remove_bond(e528h_sle_fail_stage_t stage, bool is_host, bool peer_pinned, uint32_t status_code)
{
    /* Never delete stored SLE bonds automatically from air-interface failure callbacks.
     * Transient link/MTU/discovery/auth failures disconnect and back off; bonds are
     * cleared only on explicit user UNPAIR (AT+E5ROLE=UNPAIR / BIN_CMD_SET_ROLE). */
    (void)stage;
    (void)is_host;
    (void)peer_pinned;
    (void)status_code;
    return false;
}
