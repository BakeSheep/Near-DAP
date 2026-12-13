/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TRANSPORT_LINK_POLICY_H
#define E528H_TRANSPORT_LINK_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/* Matches WS63 SDK wifi_security_enum values (verified by _Static_assert in e528h_dap_wifi.c). */
#define E528H_WIFI_SEC_INVALID (-1)
#define E528H_WIFI_SEC_OPEN 0
#define E528H_WIFI_SEC_WEP 1
#define E528H_WIFI_SEC_WPA2PSK 2
#define E528H_WIFI_SEC_WPA2_WPA_PSK_MIX 3
#define E528H_WIFI_SEC_WPAPSK 4
#define E528H_WIFI_SEC_WPA 5
#define E528H_WIFI_SEC_WPA2 6
#define E528H_WIFI_SEC_SAE 7
#define E528H_WIFI_SEC_WPA3_WPA2_PSK_MIX 8
#define E528H_WIFI_SEC_WPA3 9
#define E528H_WIFI_SEC_OWE 10
#define E528H_WIFI_SEC_WAPI_PSK 11
#define E528H_WIFI_SEC_WAPI_CERT 12
#define E528H_WIFI_SEC_WPA3_WPA2_MIX 13
#define E528H_WIFI_SEC_WEP_OPEN 14
#define E528H_WIFI_SEC_UNKNOWN 15

typedef enum {
    E528H_SLE_FAIL_AUTH = 0,
    E528H_SLE_FAIL_PAIR = 1,
    E528H_SLE_FAIL_MTU = 2,
    E528H_SLE_FAIL_DISCOVERY = 3,
} e528h_sle_fail_stage_t;

bool e528h_wifi_security_type_allowed(int32_t sec_type);
bool e528h_sle_should_remove_bond(e528h_sle_fail_stage_t stage, bool is_host, bool peer_pinned, uint32_t status_code);

#endif
