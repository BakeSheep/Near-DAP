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

/* Matches WS63 SDK sle_phy_tx_rx_t / sle_phy_tx_rx_pilot_density_t / sle_mcs_t
 * (verified by _Static_assert in e528h_dap_sle.c). */
#define E528H_SLE_PHY_1M 0U
#define E528H_SLE_PHY_2M 1U
#define E528H_SLE_PHY_4M 2U

#define E528H_SLE_PILOT_4_TO_1 0U
#define E528H_SLE_PILOT_8_TO_1 1U
#define E528H_SLE_PILOT_16_TO_1 2U

#define E528H_SLE_MCS_04 4U
#define E528H_SLE_MCS_06 6U
#define E528H_SLE_MCS_08 8U
#define E528H_SLE_MCS_10 10U

#define E528H_SLE_RATE_TIER_MAX 3U
#define E528H_SLE_WEAK_RSSI_DBM (-75)

#define E528H_SLE_RATE_DOWN_COOLDOWN_US 3000000ULL
#define E528H_SLE_RATE_UP_COOLDOWN_US 12000000ULL
#define E528H_SLE_RATE_DOWN_STREAK 2U
#define E528H_SLE_RATE_UP_STREAK 4U
#define E528H_SLE_RATE_LOSS_MIN_FRAMES 8U

typedef struct {
    uint8_t phy;
    uint8_t mcs;
    uint8_t pilot_density;
} e528h_sle_rate_profile_t;

typedef struct {
    uint8_t tier;
    uint8_t min_tier;
    uint8_t down_streak;
    uint8_t up_streak;
    bool ema_valid;
    int16_t rssi_ema;
    uint64_t last_switch_us;
} e528h_sle_rate_ctrl_t;

bool e528h_wifi_security_type_allowed(int32_t sec_type);
bool e528h_sle_should_remove_bond(e528h_sle_fail_stage_t stage, bool is_host, bool peer_pinned, uint32_t status_code);

uint8_t e528h_sle_mcs_for_phy_pilot(uint8_t phy, uint8_t pilot_density);
e528h_sle_rate_profile_t e528h_sle_rate_ctrl_profile(uint8_t tier);
void e528h_sle_rate_ctrl_reset(e528h_sle_rate_ctrl_t *ctrl);
void e528h_sle_rate_ctrl_note_phy_failed(e528h_sle_rate_ctrl_t *ctrl, uint8_t attempted_tier);
bool e528h_sle_rate_ctrl_eval(e528h_sle_rate_ctrl_t *ctrl, int8_t rssi, uint32_t rx_frames_delta,
                              uint32_t seq_gaps_delta, uint64_t now_us, e528h_sle_rate_profile_t *out_profile);

#endif
