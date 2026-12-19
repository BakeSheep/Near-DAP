/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stddef.h>

#include "transport/link_policy.h"

bool e528h_wifi_security_type_allowed(int32_t sec_type, bool open)
{
    /* Only the AP association is checked. TCP DAP and UDP discovery accept all LAN clients. */
    if (open) {
        return sec_type == E528H_WIFI_SEC_OPEN || sec_type == E528H_WIFI_SEC_OWE;
    }
    return sec_type == E528H_WIFI_SEC_WPA2PSK || sec_type == E528H_WIFI_SEC_SAE ||
           sec_type == E528H_WIFI_SEC_WPA3_WPA2_PSK_MIX;
}

bool e528h_sle_should_remove_bond(e528h_sle_fail_stage_t stage, bool is_initiator, bool peer_pinned,
                                  uint32_t status_code)
{
    /* Never delete stored SLE bonds automatically from air-interface failure callbacks.
     * Transient link/MTU/discovery/auth failures disconnect and back off; bonds are
     * cleared only on explicit user UNPAIR (AT+E5PEER=UNPAIR / BIN_CMD_SET_MODE UNPAIR). */
    (void)stage;
    (void)is_initiator;
    (void)peer_pinned;
    (void)status_code;
    return false;
}

static const e528h_sle_rate_profile_t k_sle_rate_tiers[E528H_SLE_RATE_TIER_MAX + 1U] = {
    /* Tier 0: near-field & interactive full speed (4M + MCS10 + 16:1). */
    { E528H_SLE_PHY_4M, E528H_SLE_MCS_10, E528H_SLE_PILOT_16_TO_1 },
    /* Tier 1: moderate attenuation, keep 4M bandwidth with QPSK 3/4 + 4:1 pilot (WS63 SLE drops 8:1). */
    { E528H_SLE_PHY_4M, E528H_SLE_MCS_06, E528H_SLE_PILOT_4_TO_1 },
    /* Tier 2: severe weak through-wall link (< -88 dBm + loss), 2M + QPSK 3/4 + 16:1 pilot. */
    { E528H_SLE_PHY_2M, E528H_SLE_MCS_06, E528H_SLE_PILOT_16_TO_1 },
    /* Tier 3: extreme through-wall link (< -88 dBm + heavy loss), 2M + QPSK 1/2 + 4:1 pilot. */
    { E528H_SLE_PHY_2M, E528H_SLE_MCS_04, E528H_SLE_PILOT_4_TO_1 },
};

static const uint32_t k_down_loss_pct[E528H_SLE_RATE_TIER_MAX] = { 5U, 8U, 10U };
static const int16_t k_up_rssi_thresh[E528H_SLE_RATE_TIER_MAX] = { -80, -84, -86 };

static uint8_t clamp_tier(uint8_t tier)
{
    return (tier > E528H_SLE_RATE_TIER_MAX) ? E528H_SLE_RATE_TIER_MAX : tier;
}

static bool can_attempt_tier(const e528h_sle_rate_ctrl_t *ctrl, uint8_t target_tier, uint64_t now_us)
{
    if (target_tier < ctrl->min_tier) {
        return false;
    }
    if (target_tier < 2U && ctrl->retry_4m_after_us != 0ULL && now_us < ctrl->retry_4m_after_us) {
        return false;
    }
    return true;
}

uint8_t e528h_sle_mcs_for_phy_pilot(uint8_t phy, uint8_t pilot_density)
{
    if (phy == E528H_SLE_PHY_4M) {
        if (pilot_density == E528H_SLE_PILOT_16_TO_1) {
            return E528H_SLE_MCS_10;
        }
        return E528H_SLE_MCS_06;
    }
    if (phy == E528H_SLE_PHY_2M) {
        if (pilot_density == E528H_SLE_PILOT_16_TO_1 || pilot_density == E528H_SLE_PILOT_8_TO_1) {
            return E528H_SLE_MCS_06;
        }
        return E528H_SLE_MCS_04;
    }
    return E528H_SLE_MCS_04;
}

e528h_sle_rate_profile_t e528h_sle_rate_ctrl_profile(uint8_t tier)
{
    return k_sle_rate_tiers[clamp_tier(tier)];
}

bool e528h_sle_rate_tier_from_phy_pilot(uint8_t phy, uint8_t pilot_density, uint8_t *tier_out)
{
    for (uint8_t i = 0U; i <= E528H_SLE_RATE_TIER_MAX; i++) {
        if (k_sle_rate_tiers[i].phy == phy && k_sle_rate_tiers[i].pilot_density == pilot_density) {
            if (tier_out != NULL) {
                *tier_out = i;
            }
            return true;
        }
    }
    return false;
}

void e528h_sle_rate_ctrl_reset(e528h_sle_rate_ctrl_t *ctrl)
{
    if (ctrl == NULL) {
        return;
    }
    ctrl->tier = 0U;
    ctrl->confirmed_tier = 0U;
    ctrl->pending_tier = 0U;
    ctrl->min_tier = 0U;
    ctrl->fixed_tier = 0U;
    ctrl->mode = E528H_SLE_RATE_MODE_AUTO;
    ctrl->down_streak = 0U;
    ctrl->up_streak = 0U;
    ctrl->transient_4m_fails = 0U;
    ctrl->phy_pending = false;
    ctrl->fallback_pending = false;
    ctrl->recovery_pending = false;
    ctrl->flash_frozen = false;
    ctrl->ema_valid = false;
    ctrl->last_confirm_mismatch = false;
    ctrl->rssi_ema = 0;
    ctrl->rssi_ema_q4 = 0;
    ctrl->last_rssi_seq = 0U;
    ctrl->last_rssi_us = 0ULL;
    ctrl->last_switch_us = 0ULL;
    ctrl->phy_req_us = 0ULL;
    ctrl->retry_4m_after_us = 0ULL;
}

void e528h_sle_rate_ctrl_set_mode(e528h_sle_rate_ctrl_t *ctrl, e528h_sle_rate_mode_t mode, uint8_t fixed_tier)
{
    if (ctrl == NULL) {
        return;
    }
    ctrl->mode = (mode == E528H_SLE_RATE_MODE_FIXED) ? E528H_SLE_RATE_MODE_FIXED : E528H_SLE_RATE_MODE_AUTO;
    ctrl->fixed_tier = clamp_tier(fixed_tier);
    ctrl->down_streak = 0U;
    ctrl->up_streak = 0U;
    if (ctrl->mode == E528H_SLE_RATE_MODE_FIXED) {
        ctrl->recovery_pending = false;
    } else if (ctrl->confirmed_tier > ctrl->min_tier) {
        ctrl->recovery_pending = true;
    }
}

void e528h_sle_rate_ctrl_set_flash_freeze(e528h_sle_rate_ctrl_t *ctrl, bool frozen)
{
    if (ctrl == NULL) {
        return;
    }
    ctrl->flash_frozen = frozen;
    ctrl->down_streak = 0U;
    if (frozen && ctrl->mode == E528H_SLE_RATE_MODE_AUTO && ctrl->confirmed_tier > ctrl->min_tier) {
        ctrl->recovery_pending = true;
    }
}

void e528h_sle_rate_ctrl_on_stream_stop(e528h_sle_rate_ctrl_t *ctrl)
{
    if (ctrl == NULL) {
        return;
    }
    ctrl->down_streak = 0U;
    ctrl->up_streak = 0U;
    if (ctrl->mode == E528H_SLE_RATE_MODE_AUTO && ctrl->confirmed_tier > ctrl->min_tier) {
        ctrl->recovery_pending = true;
    }
}

bool e528h_sle_rate_ctrl_begin_request(e528h_sle_rate_ctrl_t *ctrl, uint8_t target_tier, uint64_t now_us,
                                       e528h_sle_rate_profile_t *out_profile)
{
    if (ctrl == NULL || ctrl->phy_pending) {
        return false;
    }
    target_tier = clamp_tier(target_tier);
    if (target_tier < ctrl->min_tier) {
        target_tier = ctrl->min_tier;
    }
    ctrl->pending_tier = target_tier;
    ctrl->phy_pending = true;
    ctrl->phy_req_us = now_us;
    ctrl->fallback_pending = false;
    ctrl->last_confirm_mismatch = false;
    if (out_profile != NULL) {
        *out_profile = e528h_sle_rate_ctrl_profile(target_tier);
    }
    return true;
}

bool e528h_sle_rate_ctrl_on_phy_confirmed(e528h_sle_rate_ctrl_t *ctrl, uint8_t actual_phy, uint8_t actual_pilot,
                                          bool mcs_ok, uint64_t now_us)
{
    if (ctrl == NULL) {
        return false;
    }
    uint8_t matched_tier = 0U;
    bool known_tier = e528h_sle_rate_tier_from_phy_pilot(actual_phy, actual_pilot, &matched_tier);
    bool was_pending = ctrl->phy_pending;
    uint8_t expected_tier = ctrl->pending_tier;
    ctrl->phy_pending = false;
    ctrl->phy_req_us = 0ULL;

    if (!mcs_ok || !known_tier) {
        ctrl->last_confirm_mismatch = true;
        return false;
    }
    if (was_pending && matched_tier != expected_tier) {
        /* Radio confirmed a different profile than requested: keep confirmed state accurate and flag mismatch. */
        ctrl->confirmed_tier = matched_tier;
        ctrl->tier = matched_tier;
        ctrl->last_confirm_mismatch = true;
        return false;
    }

    ctrl->confirmed_tier = matched_tier;
    ctrl->tier = matched_tier;
    ctrl->last_switch_us = now_us;
    ctrl->last_confirm_mismatch = false;
    ctrl->down_streak = 0U;
    ctrl->up_streak = 0U;
    if (matched_tier < 2U) {
        ctrl->transient_4m_fails = 0U;
        ctrl->retry_4m_after_us = 0ULL;
    }
    if (ctrl->confirmed_tier <= ctrl->min_tier) {
        ctrl->recovery_pending = false;
    }
    return true;
}

void e528h_sle_rate_ctrl_note_phy_failed(e528h_sle_rate_ctrl_t *ctrl, uint8_t attempted_tier,
                                         bool capability_unsupported, uint64_t now_us)
{
    if (ctrl == NULL) {
        return;
    }
    ctrl->phy_pending = false;
    ctrl->phy_req_us = 0ULL;
    ctrl->down_streak = 0U;
    ctrl->up_streak = 0U;

    if (attempted_tier < 2U) {
        if (capability_unsupported) {
            if (ctrl->min_tier < 2U) {
                ctrl->min_tier = 2U;
            }
            if (ctrl->confirmed_tier < ctrl->min_tier) {
                ctrl->fallback_pending = true;
            }
            ctrl->recovery_pending = false;
        } else {
            /* Transient busy/timeout error: bounded backoff without permanently locking out 4M. */
            if (ctrl->transient_4m_fails < 4U) {
                ctrl->transient_4m_fails++;
            }
            uint64_t shift = (ctrl->transient_4m_fails > 0U) ? (uint64_t)(ctrl->transient_4m_fails - 1U) : 0ULL;
            if (shift > 2U) {
                shift = 2U;
            }
            uint64_t backoff = E528H_SLE_4M_RETRY_BASE_US << shift;
            if (backoff > E528H_SLE_4M_RETRY_MAX_US) {
                backoff = E528H_SLE_4M_RETRY_MAX_US;
            }
            ctrl->retry_4m_after_us = now_us + backoff;
            if (ctrl->confirmed_tier < 2U && ctrl->last_switch_us == 0ULL) {
                /* Initial connect 4M attempt failed transiently: try 2M now so link isn't stuck on 1M. */
                ctrl->fallback_pending = true;
            }
        }
    }
}

bool e528h_sle_rate_ctrl_poll_timeout(e528h_sle_rate_ctrl_t *ctrl, uint64_t now_us)
{
    if (ctrl == NULL || !ctrl->phy_pending) {
        return false;
    }
    if (now_us >= ctrl->phy_req_us && (now_us - ctrl->phy_req_us) >= E528H_SLE_PHY_CONFIRM_TIMEOUT_US) {
        uint8_t timed_out_tier = ctrl->pending_tier;
        e528h_sle_rate_ctrl_note_phy_failed(ctrl, timed_out_tier, false, now_us);
        return true;
    }
    return false;
}

bool e528h_sle_rate_ctrl_take_pending_request(e528h_sle_rate_ctrl_t *ctrl, uint64_t now_us,
                                              e528h_sle_rate_profile_t *out_profile)
{
    if (ctrl == NULL) {
        return false;
    }
    (void)e528h_sle_rate_ctrl_poll_timeout(ctrl, now_us);
    if (ctrl->phy_pending) {
        return false;
    }
    if (ctrl->fallback_pending) {
        uint8_t fb_tier = (ctrl->min_tier >= 2U) ? ctrl->min_tier : 2U;
        return e528h_sle_rate_ctrl_begin_request(ctrl, fb_tier, now_us, out_profile);
    }
    if (ctrl->mode == E528H_SLE_RATE_MODE_FIXED) {
        uint8_t target = (ctrl->fixed_tier < ctrl->min_tier) ? ctrl->min_tier : ctrl->fixed_tier;
        if (ctrl->confirmed_tier != target && can_attempt_tier(ctrl, target, now_us)) {
            return e528h_sle_rate_ctrl_begin_request(ctrl, target, now_us, out_profile);
        }
        return false;
    }
    if (ctrl->recovery_pending) {
        uint8_t target = ctrl->min_tier;
        if (ctrl->confirmed_tier > target && can_attempt_tier(ctrl, target, now_us)) {
            return e528h_sle_rate_ctrl_begin_request(ctrl, target, now_us, out_profile);
        }
        if (ctrl->confirmed_tier <= target) {
            ctrl->recovery_pending = false;
        }
    }
    return false;
}

bool e528h_sle_rate_ctrl_eval(e528h_sle_rate_ctrl_t *ctrl, const e528h_sle_rate_eval_input_t *in, uint64_t now_us,
                              e528h_sle_rate_profile_t *out_profile)
{
    if (ctrl == NULL || in == NULL) {
        return false;
    }
    (void)e528h_sle_rate_ctrl_poll_timeout(ctrl, now_us);

    bool rssi_valid = (in->rssi < 0 && in->rssi > -127);
    bool rssi_ts_ok = (in->rssi_ts_us == 0ULL) ||
                      (now_us >= in->rssi_ts_us && (now_us - in->rssi_ts_us) <= E528H_SLE_RSSI_STALE_US);
    bool rssi_fresh = rssi_valid && in->rssi_seq != 0U && in->rssi_seq != ctrl->last_rssi_seq && rssi_ts_ok;
    if (rssi_fresh) {
        ctrl->last_rssi_seq = in->rssi_seq;
        ctrl->last_rssi_us = (in->rssi_ts_us != 0ULL) ? in->rssi_ts_us : now_us;
        int16_t target_q4 = (int16_t)((int16_t)in->rssi * 4);
        if (!ctrl->ema_valid) {
            ctrl->rssi_ema_q4 = target_q4;
            ctrl->rssi_ema = (int16_t)in->rssi;
            ctrl->ema_valid = true;
        } else {
            int16_t diff = (int16_t)(target_q4 - ctrl->rssi_ema_q4);
            int16_t step = (diff > 0) ? (int16_t)((diff + 3) / 4) : (int16_t)((diff - 3) / 4);
            ctrl->rssi_ema_q4 = (int16_t)(ctrl->rssi_ema_q4 + step);
            ctrl->rssi_ema = (ctrl->rssi_ema_q4 >= 0) ? (int16_t)((ctrl->rssi_ema_q4 + 2) / 4)
                                                      : (int16_t)((ctrl->rssi_ema_q4 - 2) / 4);
        }
    }

    if (ctrl->phy_pending) {
        return false;
    }
    if (e528h_sle_rate_ctrl_take_pending_request(ctrl, now_us, out_profile)) {
        return true;
    }
    if (ctrl->mode == E528H_SLE_RATE_MODE_FIXED) {
        return false;
    }

    uint8_t cur = ctrl->confirmed_tier;
    if (cur < ctrl->min_tier) {
        cur = ctrl->min_tier;
    }

    /* Idle/interactive and Flash-frozen phases never downshift; idle recovers toward Tier 0 when supported. */
    if (!in->streaming || ctrl->flash_frozen) {
        ctrl->down_streak = 0U;
        if (!ctrl->flash_frozen && cur > ctrl->min_tier && can_attempt_tier(ctrl, ctrl->min_tier, now_us)) {
            /* Recover back to preferred 4M/MCS10 when idle/interactive with no recent loss. */
            if (rssi_fresh && ctrl->rssi_ema >= E528H_SLE_RATE_4M_MIN_RSSI_DBM) {
                if (ctrl->up_streak < UINT8_MAX) {
                    ctrl->up_streak++;
                }
                bool cooldown_ok = (ctrl->last_switch_us == 0ULL) ||
                                   (now_us >= ctrl->last_switch_us &&
                                    (now_us - ctrl->last_switch_us) >= E528H_SLE_RATE_UP_COOLDOWN_US);
                if (ctrl->up_streak >= E528H_SLE_RATE_UP_STREAK && cooldown_ok) {
                    ctrl->up_streak = 0U;
                    return e528h_sle_rate_ctrl_begin_request(ctrl, ctrl->min_tier, now_us, out_profile);
                }
            }
        }
        return false;
    }

    uint32_t total_expected = in->rx_frames_delta + in->seq_gaps_delta;
    bool has_loss_sample = (total_expected >= E528H_SLE_RATE_LOSS_MIN_FRAMES);
    uint32_t loss_pct = has_loss_sample ? (uint32_t)(((uint64_t)in->seq_gaps_delta * 100ULL) / total_expected) : 0U;
    bool degraded_loss = has_loss_sample && !in->tx_overloaded &&
                         (cur < E528H_SLE_RATE_TIER_MAX) && (loss_pct >= k_down_loss_pct[cur]);

    bool want_down = false;
    if (cur == 0U) {
        /* >= -88 dBm stays on 4M; only independent streaming degradation trials 4M/MCS6/4:1 (Tier 1). */
        want_down = degraded_loss;
    } else if (cur == 1U || cur == 2U) {
        /* Dropping from 4M->2M (or 2M/MCS6/16:1->2M/MCS4/4:1) requires BOTH fresh RSSI < -88 dBm AND sustained loss. */
        want_down = degraded_loss && rssi_fresh && ctrl->ema_valid &&
                    (ctrl->rssi_ema < E528H_SLE_RATE_4M_MIN_RSSI_DBM);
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
            ctrl->down_streak = 0U;
            return e528h_sle_rate_ctrl_begin_request(ctrl, (uint8_t)(cur + 1U), now_us, out_profile);
        }
        return false;
    }

    if (has_loss_sample || rssi_fresh) {
        ctrl->down_streak = 0U;
    }

    bool want_up = false;
    uint8_t next_up = (cur > 0U) ? (uint8_t)(cur - 1U) : 0U;
    if (cur > ctrl->min_tier && rssi_fresh && ctrl->ema_valid && in->seq_gaps_delta == 0U &&
        can_attempt_tier(ctrl, next_up, now_us)) {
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
            ctrl->up_streak = 0U;
            return e528h_sle_rate_ctrl_begin_request(ctrl, next_up, now_us, out_profile);
        }
    } else if (in->seq_gaps_delta > 0U || (rssi_fresh && ctrl->ema_valid)) {
        ctrl->up_streak = 0U;
    }
    return false;
}

void e528h_sle_air_seq_reset(e528h_sle_air_seq_t *seq, uint32_t conn_epoch, uint16_t active_sid)
{
    if (seq == NULL) {
        return;
    }
    seq->conn_epoch = conn_epoch;
    seq->active_sid = active_sid;
    seq->observed_sid = 0U;
    seq->expected_seq = 0U;
    seq->armed = false;
    seq->rx_frames = 0U;
    seq->seq_gaps = 0U;
    seq->dup_frames = 0U;
    seq->reorder_frames = 0U;
    seq->huge_jumps = 0U;
    seq->sid_rejected = 0U;
}

void e528h_sle_air_seq_set_active_sid(e528h_sle_air_seq_t *seq, uint32_t conn_epoch, uint16_t active_sid)
{
    if (seq == NULL) {
        return;
    }
    if (seq->conn_epoch != conn_epoch || seq->active_sid != active_sid) {
        seq->conn_epoch = conn_epoch;
        seq->active_sid = active_sid;
        seq->observed_sid = 0U;
        seq->expected_seq = 0U;
        seq->armed = false;
    }
}

bool e528h_sle_air_seq_observe(e528h_sle_air_seq_t *seq, uint32_t conn_epoch, uint16_t sid, uint16_t frame_seq)
{
    if (seq == NULL || conn_epoch != seq->conn_epoch || sid == 0U) {
        if (seq != NULL) {
            seq->sid_rejected++;
        }
        return false;
    }
    if (seq->active_sid != 0U && sid != seq->active_sid) {
        seq->sid_rejected++;
        return false;
    }
    if (!seq->armed || (seq->active_sid == 0U && sid != seq->observed_sid)) {
        seq->observed_sid = sid;
        seq->expected_seq = (uint16_t)(frame_seq + 1U);
        seq->armed = true;
        seq->rx_frames++;
        return true;
    }
    uint16_t forward = (uint16_t)(frame_seq - seq->expected_seq);
    if (forward == 0U) {
        seq->expected_seq = (uint16_t)(frame_seq + 1U);
    } else if (forward < 256U) {
        seq->seq_gaps += forward;
        seq->expected_seq = (uint16_t)(frame_seq + 1U);
    } else if (forward == 0xFFFFU) {
        /* Exact duplicate of the immediately preceding frame; do not wind expected_seq backward. */
        seq->dup_frames++;
    } else if (forward >= (uint16_t)(65536U - 256U)) {
        /* Late / out-of-order frame behind expected_seq; preserve forward frontier. */
        seq->reorder_frames++;
    } else {
        /* Huge sequence jump / desync: classify separately and re-anchor frontier. */
        seq->huge_jumps++;
        seq->expected_seq = (uint16_t)(frame_seq + 1U);
    }
    seq->rx_frames++;
    return true;
}
