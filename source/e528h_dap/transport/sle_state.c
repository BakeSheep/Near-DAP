/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/sle_state.h"
#include <string.h>

bool e528h_sle_pause_is_paused(const e528h_sle_pause_state_t *st, bool is_target)
{
    if (st == NULL) {
        return false;
    }
    if ((st->pause_mask & E528H_SLE_PAUSE_WIRED_STREAM) != 0U) {
        return true;
    }
    return is_target &&
           (st->pause_mask & (E528H_SLE_PAUSE_WIFI_TARGET | E528H_SLE_PAUSE_WIRED_DAP |
                              E528H_SLE_PAUSE_WIRED_SESSION)) != 0U;
}

bool e528h_sle_pause_requires_disconnect(const e528h_sle_pause_state_t *st, bool is_target)
{
    return st != NULL && is_target && st->disconnect_mask != 0U;
}

e528h_sle_pause_action_t e528h_sle_pause_update(e528h_sle_pause_state_t *st, bool is_target, uint8_t flag,
                                                bool busy, bool disconnect_on_pause)
{
    if (st == NULL || flag == 0U) {
        return E528H_SLE_PAUSE_ACT_NONE;
    }
    bool prev_paused = e528h_sle_pause_is_paused(st, is_target);
    bool prev_disc = e528h_sle_pause_requires_disconnect(st, is_target);

    if (busy) {
        st->pause_mask |= flag;
        if (disconnect_on_pause) {
            st->disconnect_mask |= flag;
        }
    } else {
        st->pause_mask &= (uint8_t)(~flag);
        st->disconnect_mask &= (uint8_t)(~flag);
    }

    bool now_paused = e528h_sle_pause_is_paused(st, is_target);
    bool now_disc = e528h_sle_pause_requires_disconnect(st, is_target);

    /* Trigger TARGET disconnect when a disconnect-requiring pause stacks onto an existing non-disconnecting pause (FW-H16). */
    if (now_disc && !prev_disc) {
        return E528H_SLE_PAUSE_ACT_DISCONNECT_TARGET;
    }
    if (now_paused && !prev_paused) {
        return E528H_SLE_PAUSE_ACT_STOP_IDLE_RADIO;
    }
    if (!now_paused && prev_paused) {
        return E528H_SLE_PAUSE_ACT_RESUME_RADIO;
    }
    return E528H_SLE_PAUSE_ACT_NONE;
}

bool e528h_sle_credit_begin_wait(e528h_sle_credit_state_t *st)
{
    if (st == NULL) {
        return false;
    }
    bool need_arm = !st->timer_armed;
    if (need_arm) {
        st->timer_armed = true;
    }
    st->waiters++;
    return need_arm;
}

uint32_t e528h_sle_credit_timer_start_failed(e528h_sle_credit_state_t *st)
{
    if (st == NULL) {
        return 0U;
    }
    /* Roll back this caller's own waiter count so it does not leak a semaphore token (FW-H12). */
    st->timer_armed = false;
    if (st->waiters > 0U) {
        st->waiters--;
    }
    uint32_t others = st->waiters;
    st->waiters = 0U;
    return others;
}

uint32_t e528h_sle_credit_wake_all(e528h_sle_credit_state_t *st, bool from_timer)
{
    if (st == NULL) {
        return 0U;
    }
    if (from_timer) {
        st->timer_armed = false;
    }
    uint32_t w = st->waiters;
    st->waiters = 0U;
    return w;
}

bool e528h_sle_credit_wait_timeout(e528h_sle_credit_state_t *st)
{
    if (st == NULL) {
        return false;
    }
    if (st->waiters > 0U) {
        st->waiters--;
    }
    if (st->waiters == 0U && st->timer_armed) {
        st->timer_armed = false;
        return true;
    }
    return false;
}

bool e528h_sle_credit_should_yield(uint8_t credits_avail, uint64_t waited_us, uint32_t step_us)
{
    if (credits_avail != 0U) {
        return false;
    }
    uint64_t min_wait_us = (step_us >= 2U) ? (uint64_t)(step_us / 2U) : 1ULL;
    return waited_us < min_wait_us;
}

bool e528h_sle_stream_should_yield_for_ctrl(uint32_t ctrl_reply_pending, uint8_t credits_avail)
{
    /* Reserve the last two SLE TX credits for pending control/DAP replies so high-priority
     * stream TX cannot starve serve_requests_task under weak-signal air retransmissions. */
    return ctrl_reply_pending > 0U && credits_avail <= 2U;
}

bool e528h_sle_ctrl_reply_should_retry(bool connected, bool switching, uint64_t now_us, uint64_t deadline_us)
{
    return connected && !switching && now_us < deadline_us;
}

void e528h_sle_handshake_reset(e528h_sle_handshake_t *hs)
{
    if (hs == NULL) {
        return;
    }
    hs->active = false;
    hs->is_host = false;
    hs->deadline_us = 0ULL;
    hs->retry_count = 0U;
}

void e528h_sle_handshake_arm(e528h_sle_handshake_t *hs, bool is_host, uint64_t now_us, uint64_t timeout_us)
{
    if (hs == NULL) {
        return;
    }
    hs->active = true;
    hs->is_host = is_host;
    hs->deadline_us = now_us + timeout_us;
    hs->retry_count = 0U;
}

void e528h_sle_handshake_complete(e528h_sle_handshake_t *hs)
{
    e528h_sle_handshake_reset(hs);
}

e528h_sle_hs_action_t e528h_sle_handshake_poll(e528h_sle_handshake_t *hs, bool connected, bool ready,
                                               uint64_t now_us)
{
    if (hs == NULL || !hs->active) {
        return E528H_SLE_HS_NONE;
    }
    if (!connected || ready) {
        e528h_sle_handshake_reset(hs);
        return E528H_SLE_HS_NONE;
    }
    if (hs->deadline_us == 0ULL || now_us < hs->deadline_us) {
        return E528H_SLE_HS_NONE;
    }
    /* Keep deadline re-armed and escalate after repeated failed disconnects (FW-H13, FW-H14). */
    hs->deadline_us = now_us + E528H_SLE_HANDSHAKE_RETRY_US;
    if (hs->retry_count < UINT8_MAX) {
        hs->retry_count++;
    }
    if (hs->retry_count > E528H_SLE_HANDSHAKE_ESCALATE_RETRIES) {
        return E528H_SLE_HS_FORCE_TEARDOWN;
    }
    return E528H_SLE_HS_DISCONNECT_PEER;
}

bool e528h_sle_validate_mtu(uint32_t raw_mtu, uint16_t min_mtu, uint16_t max_mtu, uint16_t *effective_mtu_out)
{
    if (effective_mtu_out != NULL) {
        *effective_mtu_out = 0U;
    }
    if (raw_mtu < min_mtu || max_mtu < min_mtu) {
        return false;
    }
    uint16_t eff = (raw_mtu > (uint32_t)max_mtu) ? max_mtu : (uint16_t)raw_mtu;
    if (effective_mtu_out != NULL) {
        *effective_mtu_out = eff;
    }
    return true;
}

uint16_t e528h_sle_max_stream_payload(uint16_t effective_mtu, uint16_t max_payload)
{
    if (effective_mtu <= E528H_SLE_STREAM_MTU_OVERHEAD) {
        return 0U;
    }
    uint16_t cap = (uint16_t)(effective_mtu - E528H_SLE_STREAM_MTU_OVERHEAD);
    return (cap < max_payload) ? cap : max_payload;
}

bool e528h_sle_rssi_is_valid(int8_t rssi)
{
    /* WS63 SLE SDK defines 0x7F (+127) as unknown RSSI (FW-M18). */
    return rssi != (int8_t)E528H_SLE_RSSI_UNKNOWN && rssi <= 20;
}

int16_t e528h_sle_rssi_rank_value(int8_t rssi)
{
    /* Treat unknown (0x7F) or unset (0) RSSI as strictly worse than any measured negative dBm value. */
    if (!e528h_sle_rssi_is_valid(rssi) || rssi == 0) {
        return -129;
    }
    return (int16_t)rssi;
}

static int scan_pin_rank(bool pinned, const uint8_t pinned_addr[E528H_SLE_ADDR_LEN],
                         const uint8_t local_addr[E528H_SLE_ADDR_LEN])
{
    if (!pinned) {
        return 1;
    }
    if (pinned_addr != NULL && local_addr != NULL && memcmp(pinned_addr, local_addr, E528H_SLE_ADDR_LEN) == 0) {
        return 2;
    }
    return 0;
}

bool e528h_sle_scan_candidate_better(bool a_pinned, const uint8_t a_pinned_addr[E528H_SLE_ADDR_LEN], int8_t a_rssi,
                                     uint32_t a_age_ms, bool b_pinned,
                                     const uint8_t b_pinned_addr[E528H_SLE_ADDR_LEN], int8_t b_rssi,
                                     uint32_t b_age_ms, const uint8_t local_addr[E528H_SLE_ADDR_LEN])
{
    int rank_a = scan_pin_rank(a_pinned, a_pinned_addr, local_addr);
    int rank_b = scan_pin_rank(b_pinned, b_pinned_addr, local_addr);
    if (rank_a != rank_b) {
        return rank_a > rank_b;
    }
    int16_t rssi_a = e528h_sle_rssi_rank_value(a_rssi);
    int16_t rssi_b = e528h_sle_rssi_rank_value(b_rssi);
    if (rssi_a != rssi_b) {
        return rssi_a > rssi_b;
    }
    return a_age_ms < b_age_ms;
}

bool e528h_sle_intv_boost_begin(e528h_sle_intv_boost_t *st, bool is_host, bool connected, bool switching,
                                uint16_t current_intv, uint16_t boost_intv, uint16_t default_intv,
                                uint16_t *target_intv_out)
{
    if (target_intv_out != NULL) {
        *target_intv_out = 0U;
    }
    if (st == NULL || !is_host || !connected || switching || st->boosted) {
        return false;
    }
    if (st->restore_pending) {
        /* A prior stream-stop restore is still in flight; reclaim boosted state and keep pre_stream_interval. */
        if (st->pre_stream_interval < 2U) {
            st->pre_stream_interval = default_intv;
        }
        st->boosted = true;
        st->restore_pending = false;
        st->reapply_count = 0U;
        st->target_interval = boost_intv;
        if (target_intv_out != NULL) {
            *target_intv_out = boost_intv;
        }
        return true;
    }
    if (current_intv >= boost_intv) {
        return false;
    }
    st->pre_stream_interval = (current_intv >= 2U) ? current_intv : default_intv;
    st->boosted = true;
    st->restore_pending = false;
    st->reapply_count = 0U;
    st->target_interval = boost_intv;
    if (target_intv_out != NULL) {
        *target_intv_out = boost_intv;
    }
    return true;
}

bool e528h_sle_intv_boost_end(e528h_sle_intv_boost_t *st, bool is_host, bool connected, bool switching,
                              uint16_t current_intv, uint16_t default_intv, uint16_t *target_intv_out)
{
    if (target_intv_out != NULL) {
        *target_intv_out = 0U;
    }
    if (st == NULL || !st->boosted) {
        return false;
    }
    uint16_t restore = (st->pre_stream_interval >= 2U) ? st->pre_stream_interval : default_intv;
    st->boosted = false;
    st->reapply_count = 0U;
    if (is_host && connected && !switching && (current_intv != restore || st->target_interval != restore)) {
        st->restore_pending = true;
        st->target_interval = restore;
        if (target_intv_out != NULL) {
            *target_intv_out = restore;
        }
        return true;
    }
    st->restore_pending = false;
    st->pre_stream_interval = default_intv;
    st->target_interval = 0U;
    return false;
}

bool e528h_sle_intv_boost_on_updated(e528h_sle_intv_boost_t *st, bool is_host, bool connected, bool switching,
                                     uint16_t actual_intv, uint16_t default_intv, uint16_t *reapply_intv_out)
{
    if (reapply_intv_out != NULL) {
        *reapply_intv_out = 0U;
    }
    if (st == NULL || !is_host || !connected || switching) {
        return false;
    }
    if (st->boosted) {
        if (st->target_interval >= 2U && actual_intv < st->target_interval) {
            if (st->reapply_count < E528H_SLE_INTV_BOOST_MAX_REAPPLY) {
                st->reapply_count++;
                if (reapply_intv_out != NULL) {
                    *reapply_intv_out = st->target_interval;
                }
                return true;
            }
        } else {
            st->reapply_count = 0U;
        }
        return false;
    }
    if (st->restore_pending) {
        if (st->target_interval < 2U || actual_intv == st->target_interval) {
            st->restore_pending = false;
            st->reapply_count = 0U;
            st->pre_stream_interval = default_intv;
            st->target_interval = 0U;
            return false;
        }
        if (st->reapply_count < E528H_SLE_INTV_BOOST_MAX_REAPPLY) {
            st->reapply_count++;
            if (reapply_intv_out != NULL) {
                *reapply_intv_out = st->target_interval;
            }
            return true;
        }
        st->restore_pending = false;
        st->reapply_count = 0U;
        st->pre_stream_interval = default_intv;
        st->target_interval = 0U;
    }
    return false;
}

bool e528h_sle_intv_should_restore(int8_t link_rssi, uint16_t target_restore_intv, uint16_t boost_intv)
{
    if (target_restore_intv < 2U || target_restore_intv >= boost_intv) {
        return false;
    }
    /* Under weak through-wall signal (< -75 dBm), keep the safer 4.00 ms interval rather than
     * dropping back to 1.50 ms where LL param updates stall and retransmission margin shrinks. */
    if (e528h_sle_rssi_is_valid(link_rssi) && link_rssi < 0 && link_rssi < -75) {
        return false;
    }
    return true;
}

void e528h_sle_intv_boost_clear(e528h_sle_intv_boost_t *st, uint16_t default_intv)
{
    if (st != NULL) {
        st->boosted = false;
        st->restore_pending = false;
        st->reapply_count = 0U;
        st->pre_stream_interval = default_intv;
        st->target_interval = 0U;
    }
}
