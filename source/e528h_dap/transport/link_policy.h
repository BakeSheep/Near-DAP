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
#define E528H_SLE_RATE_4M_MIN_RSSI_DBM (-88)

#define E528H_SLE_RATE_DOWN_COOLDOWN_US 3000000ULL
#define E528H_SLE_RATE_UP_COOLDOWN_US 12000000ULL
#define E528H_SLE_RATE_DOWN_STREAK 2U
#define E528H_SLE_RATE_UP_STREAK 4U
#define E528H_SLE_RATE_LOSS_MIN_FRAMES 8U
#define E528H_SLE_RSSI_STALE_US 6000000ULL
#define E528H_SLE_PHY_CONFIRM_TIMEOUT_US 1500000ULL
#define E528H_SLE_4M_RETRY_BASE_US 2000000ULL
#define E528H_SLE_4M_RETRY_MAX_US 8000000ULL

typedef enum {
    E528H_SLE_RATE_MODE_AUTO = 0,
    E528H_SLE_RATE_MODE_FIXED = 1,
} e528h_sle_rate_mode_t;

typedef struct {
    uint8_t phy;
    uint8_t mcs;
    uint8_t pilot_density;
} e528h_sle_rate_profile_t;

typedef struct {
    int8_t rssi;
    uint32_t rssi_seq;
    uint64_t rssi_ts_us;
    uint32_t rx_frames_delta;
    uint32_t seq_gaps_delta;
    bool streaming;
    bool tx_overloaded;
} e528h_sle_rate_eval_input_t;

typedef struct {
    uint8_t tier;
    uint8_t confirmed_tier;
    uint8_t pending_tier;
    uint8_t min_tier;
    uint8_t fixed_tier;
    e528h_sle_rate_mode_t mode;
    uint8_t down_streak;
    uint8_t up_streak;
    uint8_t transient_4m_fails;
    bool phy_pending;
    bool fallback_pending;
    bool recovery_pending;
    bool flash_frozen;
    bool ema_valid;
    bool last_confirm_mismatch;
    int16_t rssi_ema;
    int16_t rssi_ema_q4;
    uint32_t last_rssi_seq;
    uint64_t last_rssi_us;
    uint64_t last_switch_us;
    uint64_t phy_req_us;
    uint64_t retry_4m_after_us;
} e528h_sle_rate_ctrl_t;

typedef struct {
    uint32_t conn_epoch;
    uint16_t active_sid;
    uint16_t observed_sid;
    uint16_t expected_seq;
    bool armed;
    uint32_t rx_frames;
    uint32_t seq_gaps;
    uint32_t dup_frames;
    uint32_t reorder_frames;
    uint32_t huge_jumps;
    uint32_t sid_rejected;
} e528h_sle_air_seq_t;

bool e528h_wifi_security_type_allowed(int32_t sec_type, bool open);
bool e528h_sle_should_remove_bond(e528h_sle_fail_stage_t stage, bool is_host, bool peer_pinned, uint32_t status_code);

uint8_t e528h_sle_mcs_for_phy_pilot(uint8_t phy, uint8_t pilot_density);
e528h_sle_rate_profile_t e528h_sle_rate_ctrl_profile(uint8_t tier);
bool e528h_sle_rate_tier_from_phy_pilot(uint8_t phy, uint8_t pilot_density, uint8_t *tier_out);
void e528h_sle_rate_ctrl_reset(e528h_sle_rate_ctrl_t *ctrl);
void e528h_sle_rate_ctrl_set_mode(e528h_sle_rate_ctrl_t *ctrl, e528h_sle_rate_mode_t mode, uint8_t fixed_tier);
void e528h_sle_rate_ctrl_set_flash_freeze(e528h_sle_rate_ctrl_t *ctrl, bool frozen);
void e528h_sle_rate_ctrl_on_stream_stop(e528h_sle_rate_ctrl_t *ctrl);
bool e528h_sle_rate_ctrl_begin_request(e528h_sle_rate_ctrl_t *ctrl, uint8_t target_tier, uint64_t now_us,
                                       e528h_sle_rate_profile_t *out_profile);
bool e528h_sle_rate_ctrl_on_phy_confirmed(e528h_sle_rate_ctrl_t *ctrl, uint8_t actual_phy, uint8_t actual_pilot,
                                          bool mcs_ok, uint64_t now_us);
void e528h_sle_rate_ctrl_note_phy_failed(e528h_sle_rate_ctrl_t *ctrl, uint8_t attempted_tier,
                                         bool capability_unsupported, uint64_t now_us);
bool e528h_sle_rate_ctrl_poll_timeout(e528h_sle_rate_ctrl_t *ctrl, uint64_t now_us);
bool e528h_sle_rate_ctrl_take_pending_request(e528h_sle_rate_ctrl_t *ctrl, uint64_t now_us,
                                              e528h_sle_rate_profile_t *out_profile);
bool e528h_sle_rate_ctrl_eval(e528h_sle_rate_ctrl_t *ctrl, const e528h_sle_rate_eval_input_t *in, uint64_t now_us,
                              e528h_sle_rate_profile_t *out_profile);

void e528h_sle_air_seq_reset(e528h_sle_air_seq_t *seq, uint32_t conn_epoch, uint16_t active_sid);
void e528h_sle_air_seq_set_active_sid(e528h_sle_air_seq_t *seq, uint32_t conn_epoch, uint16_t active_sid);
bool e528h_sle_air_seq_observe(e528h_sle_air_seq_t *seq, uint32_t conn_epoch, uint16_t sid, uint16_t frame_seq);

#endif
