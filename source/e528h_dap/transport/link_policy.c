/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stddef.h>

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

static const e528h_sle_rate_profile_t k_sle_rate_tiers[E528H_SLE_RATE_TIER_MAX + 1U] = {
    /* Tier 0: near-field full speed (identical to baseline 4M + MCS10 + 16:1). */
    { E528H_SLE_PHY_4M, E528H_SLE_MCS_10, E528H_SLE_PILOT_16_TO_1 },
    /* Tier 1: moderate attenuation, keep 4M bandwidth with QPSK 3/4 + 8:1 pilot. */
    { E528H_SLE_PHY_4M, E528H_SLE_MCS_06, E528H_SLE_PILOT_8_TO_1 },
    /* Tier 2: weak through-wall link, drop to 2M + QPSK 3/4 + 8:1 pilot. */
    { E528H_SLE_PHY_2M, E528H_SLE_MCS_06, E528H_SLE_PILOT_8_TO_1 },
    /* Tier 3: severe through-wall link, maximize link margin with 2M + QPSK 1/2 + 4:1 pilot. */
    { E528H_SLE_PHY_2M, E528H_SLE_MCS_04, E528H_SLE_PILOT_4_TO_1 },
};

static const int16_t k_down_rssi_thresh[E528H_SLE_RATE_TIER_MAX] = { -76, -82, -88 };
static const uint32_t k_down_loss_pct[E528H_SLE_RATE_TIER_MAX] = { 5U, 8U, 10U };
static const int16_t k_up_rssi_thresh[E528H_SLE_RATE_TIER_MAX] = { -70, -76, -82 };

uint8_t e528h_sle_mcs_for_phy_pilot(uint8_t phy, uint8_t pilot_density)
{
    if (phy == E528H_SLE_PHY_4M) {
        if (pilot_density == E528H_SLE_PILOT_16_TO_1) {
            return E528H_SLE_MCS_10;
        }
        if (pilot_density == E528H_SLE_PILOT_8_TO_1) {
            return E528H_SLE_MCS_06;
        }
        return E528H_SLE_MCS_04;
    }
    if (phy == E528H_SLE_PHY_2M) {
        if (pilot_density == E528H_SLE_PILOT_16_TO_1) {
            return E528H_SLE_MCS_08;
        }
        if (pilot_density == E528H_SLE_PILOT_8_TO_1) {
            return E528H_SLE_MCS_06;
        }
        return E528H_SLE_MCS_04;
    }
    return E528H_SLE_MCS_04;
}

e528h_sle_rate_profile_t e528h_sle_rate_ctrl_profile(uint8_t tier)
{
    if (tier > E528H_SLE_RATE_TIER_MAX) {
        tier = E528H_SLE_RATE_TIER_MAX;
    }
    return k_sle_rate_tiers[tier];
}

void e528h_sle_rate_ctrl_reset(e528h_sle_rate_ctrl_t *ctrl)
{
    if (ctrl == NULL) {
        return;
    }
    ctrl->tier = 0U;
    ctrl->min_tier = 0U;
    ctrl->down_streak = 0U;
    ctrl->up_streak = 0U;
    ctrl->ema_valid = false;
    ctrl->rssi_ema = 0;
    ctrl->last_switch_us = 0ULL;
}

void e528h_sle_rate_ctrl_note_phy_failed(e528h_sle_rate_ctrl_t *ctrl, uint8_t attempted_tier)
{
    if (ctrl == NULL) {
        return;
    }
    if (attempted_tier < 2U && ctrl->min_tier < 2U) {
        ctrl->min_tier = 2U;
    }
    if (ctrl->tier < ctrl->min_tier) {
        ctrl->tier = ctrl->min_tier;
    }
    ctrl->down_streak = 0U;
    ctrl->up_streak = 0U;
}

bool e528h_sle_rate_ctrl_eval(e528h_sle_rate_ctrl_t *ctrl, int8_t rssi, uint32_t rx_frames_delta,
                              uint32_t seq_gaps_delta, uint64_t now_us, e528h_sle_rate_profile_t *out_profile)
{
    if (ctrl == NULL) {
        return false;
    }
    if (rssi < 0 && rssi > -127) {
        if (!ctrl->ema_valid) {
            ctrl->rssi_ema = (int16_t)rssi;
            ctrl->ema_valid = true;
        } else {
            ctrl->rssi_ema = (int16_t)((ctrl->rssi_ema * 3 + (int16_t)rssi) / 4);
        }
    }

    uint32_t total_expected = rx_frames_delta + seq_gaps_delta;
    bool has_loss_sample = (total_expected >= E528H_SLE_RATE_LOSS_MIN_FRAMES);
    uint32_t loss_pct = has_loss_sample ? (uint32_t)(((uint64_t)seq_gaps_delta * 100ULL) / total_expected) : 0U;

    if (!ctrl->ema_valid && !has_loss_sample) {
        return false;
    }

    uint8_t cur = ctrl->tier;
    if (cur < ctrl->min_tier) {
        cur = ctrl->min_tier;
    }

    bool want_down = false;
    if (cur < E528H_SLE_RATE_TIER_MAX) {
        bool rssi_weak = ctrl->ema_valid && (ctrl->rssi_ema <= k_down_rssi_thresh[cur]);
        bool loss_high = has_loss_sample && (loss_pct >= k_down_loss_pct[cur]);
        want_down = rssi_weak || loss_high;
    }

    if (want_down) {
        ctrl->up_streak = 0U;
        if (ctrl->down_streak < UINT8_MAX) {
            ctrl->down_streak++;
        }
        bool cooldown_ok = (ctrl->last_switch_us == 0ULL) ||
                           (now_us >= ctrl->last_switch_us &&
                            (now_us - ctrl->last_switch_us) >= E528H_SLE_RATE_DOWN_COOLDOWN_US);
        if (ctrl->down_streak >= E528H_SLE_RATE_DOWN_STREAK && cooldown_ok) {
            ctrl->tier = (uint8_t)(cur + 1U);
            ctrl->down_streak = 0U;
            ctrl->up_streak = 0U;
            ctrl->last_switch_us = now_us;
            if (out_profile != NULL) {
                *out_profile = e528h_sle_rate_ctrl_profile(ctrl->tier);
            }
            return true;
        }
        return false;
    }

    ctrl->down_streak = 0U;

    bool want_up = false;
    if (cur > ctrl->min_tier && ctrl->ema_valid && seq_gaps_delta == 0U) {
        want_up = (ctrl->rssi_ema >= k_up_rssi_thresh[cur - 1U]);
    }
    if (want_up) {
        if (ctrl->up_streak < UINT8_MAX) {
            ctrl->up_streak++;
        }
        bool cooldown_ok = (ctrl->last_switch_us == 0ULL) ||
                           (now_us >= ctrl->last_switch_us &&
                            (now_us - ctrl->last_switch_us) >= E528H_SLE_RATE_UP_COOLDOWN_US);
        if (ctrl->up_streak >= E528H_SLE_RATE_UP_STREAK && cooldown_ok) {
            ctrl->tier = (uint8_t)(cur - 1U);
            ctrl->up_streak = 0U;
            ctrl->last_switch_us = now_us;
            if (out_profile != NULL) {
                *out_profile = e528h_sle_rate_ctrl_profile(ctrl->tier);
            }
            return true;
        }
    } else {
        ctrl->up_streak = 0U;
    }
    return false;
}
