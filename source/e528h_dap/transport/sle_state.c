/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/sle_state.h"
#include <string.h>

_Static_assert(sizeof(e528h_nv_config_t) == 16U, "e528h_nv_config_t must remain 16 bytes");

bool e528h_nv_config_valid(const e528h_nv_config_t *cfg)
{
    return cfg != NULL && cfg->magic == E528H_NV_MAGIC && cfg->version == E528H_NV_VERSION &&
           e528h_mode_is_valid(cfg->mode) && cfg->peer_pinned <= 1U;
}

static e528h_mode_t migrate_v1_mode(uint8_t v1_boot_mode, uint8_t v1_mode)
{
    /* v1: boot_mode {0=AUTO,1=HOST,2=TARGET}; mode {0=DEFAULT,1=WIRED,2=HOST,3=TARGET,4=WIFI}. */
    if (v1_mode == 1U) {
        return E528H_MODE_WIRED;
    }
    if (v1_mode == 2U || v1_mode == 3U) {
        return E528H_MODE_SLE;
    }
    if (v1_mode == 4U) {
        return E528H_MODE_WIFI;
    }
    if (v1_mode == 0U && (v1_boot_mode == 1U || v1_boot_mode == 2U)) {
        return E528H_MODE_SLE;
    }
    return E528H_MODE_DEFAULT;
}

bool e528h_nv_config_load(const uint8_t raw[16], e528h_nv_config_t *out, bool *migrated_out)
{
    if (migrated_out != NULL) {
        *migrated_out = false;
    }
    if (out == NULL) {
        return false;
    }
    (void)memset(out, 0, sizeof(*out));
    out->magic = E528H_NV_MAGIC;
    out->version = E528H_NV_VERSION;
    out->mode = (uint8_t)E528H_MODE_DEFAULT;

    if (raw == NULL) {
        return false;
    }
    uint32_t magic = 0U;
    (void)memcpy(&magic, raw, sizeof(magic));
    if (magic != E528H_NV_MAGIC) {
        return false;
    }
    uint8_t version = raw[4];
    if (version == E528H_NV_VERSION) {
        e528h_nv_config_t parsed;
        (void)memcpy(&parsed, raw, sizeof(parsed));
        if (!e528h_nv_config_valid(&parsed)) {
            return false;
        }
        if (parsed.mode == (uint8_t)E528H_MODE_IDLE) {
            parsed.mode = (uint8_t)E528H_MODE_DEFAULT;
            if (migrated_out != NULL) {
                *migrated_out = true;
            }
        }
        *out = parsed;
        return true;
    }
    if (version == E528H_NV_VERSION_V1) {
        uint8_t v1_boot = raw[5];
        uint8_t v1_pinned = raw[6];
        uint8_t v1_mode = raw[7];
        if (v1_boot > 2U || v1_pinned > 1U || v1_mode > 4U) {
            return false;
        }
        out->mode = (uint8_t)migrate_v1_mode(v1_boot, v1_mode);
        out->peer_pinned = v1_pinned;
        if (v1_pinned != 0U) {
            (void)memcpy(out->peer_addr, raw + 8U, E528H_SLE_ADDR_LEN);
        }
        if (migrated_out != NULL) {
            *migrated_out = true;
        }
        return true;
    }
    return false;
}

void e528h_nv_config_update(e528h_nv_config_t *cfg, e528h_mode_t mode, const uint8_t *peer, bool update_peer)
{
    if (cfg == NULL) {
        return;
    }
    cfg->magic = E528H_NV_MAGIC;
    cfg->version = E528H_NV_VERSION;
    cfg->mode = (uint8_t)e528h_mode_normalize((uint8_t)mode);
    cfg->reserved = 0U;
    cfg->pad[0] = 0U;
    cfg->pad[1] = 0U;
    if (update_peer) {
        cfg->peer_pinned = (peer != NULL) ? 1U : 0U;
        if (peer != NULL) {
            (void)memcpy(cfg->peer_addr, peer, sizeof(cfg->peer_addr));
        } else {
            (void)memset(cfg->peer_addr, 0, sizeof(cfg->peer_addr));
        }
    }
}

int e528h_sle_mac_compare(const uint8_t a[E528H_SLE_ADDR_LEN], const uint8_t b[E528H_SLE_ADDR_LEN])
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    return memcmp(a, b, E528H_SLE_ADDR_LEN);
}

bool e528h_sle_should_initiate(const uint8_t local_addr[E528H_SLE_ADDR_LEN],
                               const uint8_t remote_addr[E528H_SLE_ADDR_LEN])
{
    return e528h_sle_mac_compare(local_addr, remote_addr) > 0;
}

bool e528h_sle_peer_compatible(const uint8_t local_addr[E528H_SLE_ADDR_LEN], bool local_pinned,
                               const uint8_t local_pinned_addr[E528H_SLE_ADDR_LEN],
                               const uint8_t remote_addr[E528H_SLE_ADDR_LEN], bool remote_pinned,
                               const uint8_t remote_pinned_addr[E528H_SLE_ADDR_LEN])
{
    if (local_addr == NULL || remote_addr == NULL) {
        return false;
    }
    if (memcmp(local_addr, remote_addr, E528H_SLE_ADDR_LEN) == 0) {
        return false;
    }
    if (local_pinned) {
        if (local_pinned_addr == NULL || memcmp(remote_addr, local_pinned_addr, E528H_SLE_ADDR_LEN) != 0) {
            return false;
        }
    }
    if (remote_pinned) {
        if (remote_pinned_addr == NULL || memcmp(local_addr, remote_pinned_addr, E528H_SLE_ADDR_LEN) != 0) {
            return false;
        }
    }
    return true;
}

static uint32_t mac_hash32(const uint8_t addr[E528H_SLE_ADDR_LEN])
{
    uint32_t h = 2166136261U;
    if (addr == NULL) {
        return h;
    }
    for (size_t i = 0U; i < E528H_SLE_ADDR_LEN; i++) {
        h ^= addr[i];
        h *= 16777619U;
    }
    return h;
}

void e528h_sle_rendezvous_init(e528h_sle_rendezvous_t *rv, const uint8_t local_addr[E528H_SLE_ADDR_LEN])
{
    if (rv == NULL) {
        return;
    }
    uint32_t h = mac_hash32(local_addr);
    rv->phase = E528H_SLE_PHASE_STOPPED;
    rv->phase_until_us = 0ULL;
    rv->adv_window_ms = 450U + (h % 350U);
    rv->scan_window_ms = 280U + ((h >> 8U) % 160U);
    rv->start_with_scan = ((h >> 16U) & 1U) != 0U;
    rv->yield_adv_active = false;
}

void e528h_sle_rendezvous_reset(e528h_sle_rendezvous_t *rv)
{
    if (rv == NULL) {
        return;
    }
    rv->phase = E528H_SLE_PHASE_STOPPED;
    rv->phase_until_us = 0ULL;
    rv->yield_adv_active = false;
}

e528h_sle_rendezvous_phase_t e528h_sle_rendezvous_poll(e528h_sle_rendezvous_t *rv,
                                                       const uint8_t local_addr[E528H_SLE_ADDR_LEN],
                                                       bool peer_pinned,
                                                       const uint8_t pinned_addr[E528H_SLE_ADDR_LEN],
                                                       uint64_t now_us)
{
    if (rv == NULL) {
        return E528H_SLE_PHASE_STOPPED;
    }
    if (peer_pinned && local_addr != NULL && pinned_addr != NULL) {
        rv->yield_adv_active = false;
        rv->phase_until_us = 0ULL;
        rv->phase = e528h_sle_should_initiate(local_addr, pinned_addr) ? E528H_SLE_PHASE_SCAN : E528H_SLE_PHASE_ADV;
        return rv->phase;
    }
    if (rv->phase == E528H_SLE_PHASE_STOPPED) {
        rv->yield_adv_active = false;
        rv->phase = rv->start_with_scan ? E528H_SLE_PHASE_SCAN : E528H_SLE_PHASE_ADV;
        uint32_t win_ms = (rv->phase == E528H_SLE_PHASE_SCAN) ? rv->scan_window_ms : rv->adv_window_ms;
        rv->phase_until_us = now_us + (uint64_t)win_ms * 1000ULL;
        return rv->phase;
    }
    if (rv->phase_until_us != 0ULL && now_us >= rv->phase_until_us) {
        rv->yield_adv_active = false;
        rv->phase = (rv->phase == E528H_SLE_PHASE_ADV) ? E528H_SLE_PHASE_SCAN : E528H_SLE_PHASE_ADV;
        uint32_t win_ms = (rv->phase == E528H_SLE_PHASE_SCAN) ? rv->scan_window_ms : rv->adv_window_ms;
        rv->phase_until_us = now_us + (uint64_t)win_ms * 1000ULL;
    }
    return rv->phase;
}

void e528h_sle_rendezvous_yield_to_initiator(e528h_sle_rendezvous_t *rv, uint64_t now_us, uint32_t adv_ms)
{
    if (rv == NULL) {
        return;
    }
    uint32_t win = (adv_ms >= 200U) ? adv_ms : E528H_SLE_YIELD_ADV_MS;
    rv->phase = E528H_SLE_PHASE_ADV;
    rv->yield_adv_active = true;
    rv->phase_until_us = now_us + (uint64_t)win * 1000ULL;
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
    return ctrl_reply_pending > 0U && credits_avail <= 2U;
}

e528h_sle_stream_tx_gate_t e528h_sle_stream_tx_gate(uint32_t ctrl_reply_pending, uint8_t credits_avail)
{
    if (e528h_sle_stream_should_yield_for_ctrl(ctrl_reply_pending, credits_avail)) {
        return E528H_SLE_STREAM_TX_YIELD_CTRL;
    }
    if (credits_avail == 0U) {
        return E528H_SLE_STREAM_TX_WAIT_CREDIT;
    }
    return E528H_SLE_STREAM_TX_OK;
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
    hs->is_initiator = false;
    hs->deadline_us = 0ULL;
    hs->retry_count = 0U;
}

void e528h_sle_handshake_arm(e528h_sle_handshake_t *hs, bool is_initiator, uint64_t now_us, uint64_t timeout_us)
{
    if (hs == NULL) {
        return;
    }
    hs->active = true;
    hs->is_initiator = is_initiator;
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
    return rssi != (int8_t)E528H_SLE_RSSI_UNKNOWN && rssi <= 20;
}

int16_t e528h_sle_rssi_rank_value(int8_t rssi)
{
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

bool e528h_sle_intv_boost_begin(e528h_sle_intv_boost_t *st, bool link_ready, bool connected, bool switching,
                                uint16_t current_intv, uint16_t boost_intv, uint16_t default_intv,
                                uint16_t *target_intv_out)
{
    if (target_intv_out != NULL) {
        *target_intv_out = 0U;
    }
    if (st == NULL || !link_ready || !connected || switching || st->boosted) {
        return false;
    }
    if (st->restore_pending) {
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

bool e528h_sle_intv_boost_end(e528h_sle_intv_boost_t *st, bool link_ready, bool connected, bool switching,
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
    if (link_ready && connected && !switching && (current_intv != restore || st->target_interval != restore)) {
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

bool e528h_sle_intv_boost_on_updated(e528h_sle_intv_boost_t *st, bool link_ready, bool connected, bool switching,
                                     uint16_t actual_intv, uint16_t default_intv, uint16_t *reapply_intv_out)
{
    if (reapply_intv_out != NULL) {
        *reapply_intv_out = 0U;
    }
    if (st == NULL || !link_ready || !connected || switching) {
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

void e528h_sle_param_ctrl_reset(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id,
                                uint16_t default_intv)
{
    if (ctrl == NULL) {
        return;
    }
    (void)memset(ctrl, 0, sizeof(*ctrl));
    ctrl->conn_epoch = epoch;
    ctrl->conn_id = conn_id;
    ctrl->default_intv = default_intv;
    ctrl->current_intv = default_intv;
    ctrl->user_intv = default_intv;
    ctrl->pre_stream_intv = default_intv;
}

bool e528h_sle_param_begin_request(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id,
                                   uint16_t target_slots, e528h_sle_param_reason_t reason, uint32_t stream_token,
                                   uint64_t now_us, uint64_t timeout_us, bool *already_stable_out)
{
    if (already_stable_out != NULL) {
        *already_stable_out = false;
    }
    if (ctrl == NULL || ctrl->conn_epoch != epoch || ctrl->conn_id != conn_id || target_slots < 2U) {
        return false;
    }
    if (reason == E528H_SLE_PARAM_REASON_USER) {
        ctrl->pending_restore = false;
        ctrl->pending_reapply = false;
        ctrl->user_intv = target_slots;
        ctrl->pre_stream_intv = target_slots;
    } else if (reason == E528H_SLE_PARAM_REASON_STREAM_BOOST) {
        ctrl->pending_restore = false;
        ctrl->pending_reapply = false;
        ctrl->pre_stream_intv = (ctrl->user_intv >= 2U) ? ctrl->user_intv : ctrl->default_intv;
        ctrl->boost_target_intv = target_slots;
    }
    if (ctrl->inflight) {
        return false;
    }
    if (ctrl->current_confirmed && ctrl->current_intv == target_slots) {
        ctrl->reapply_count = 0U;
        ctrl->last_failed = false;
        ctrl->last_status = 0U;
        if (reason == E528H_SLE_PARAM_REASON_STREAM_BOOST) {
            ctrl->boost_active = true;
            ctrl->boost_target_intv = target_slots;
        } else if (reason == E528H_SLE_PARAM_REASON_USER || reason == E528H_SLE_PARAM_REASON_STREAM_RESTORE) {
            ctrl->boost_active = false;
            ctrl->boost_target_intv = 0U;
        }
        if (already_stable_out != NULL) {
            *already_stable_out = true;
        }
        return true;
    }
    ctrl->inflight = true;
    ctrl->inflight_target = target_slots;
    ctrl->inflight_reason = (uint8_t)reason;
    ctrl->inflight_stream_token = stream_token;
    ctrl->inflight_deadline_us = now_us + timeout_us;
    ctrl->last_failed = false;
    ctrl->last_status = 0U;
    return true;
}

void e528h_sle_param_submit_failed(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id, uint32_t status)
{
    if (ctrl == NULL || ctrl->conn_epoch != epoch || ctrl->conn_id != conn_id || !ctrl->inflight) {
        return;
    }
    ctrl->inflight = false;
    ctrl->inflight_target = 0U;
    ctrl->inflight_reason = (uint8_t)E528H_SLE_PARAM_REASON_NONE;
    ctrl->inflight_deadline_us = 0ULL;
    ctrl->last_failed = true;
    ctrl->last_status = status;
}

bool e528h_sle_param_on_event(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id, bool status_ok,
                              uint32_t status, bool param_valid, uint16_t actual_intv)
{
    if (ctrl == NULL || ctrl->conn_epoch != epoch || ctrl->conn_id != conn_id) {
        return false;
    }
    ctrl->event_seq++;
    if (!status_ok) {
        if (ctrl->inflight) {
            ctrl->inflight = false;
            ctrl->inflight_target = 0U;
            ctrl->inflight_reason = (uint8_t)E528H_SLE_PARAM_REASON_NONE;
            ctrl->inflight_deadline_us = 0ULL;
            ctrl->last_failed = true;
            ctrl->last_status = status;
        }
        return true;
    }
    if (!param_valid || actual_intv < 2U) {
        return true;
    }
    ctrl->current_intv = actual_intv;
    ctrl->current_confirmed = true;

    if (ctrl->inflight) {
        if (actual_intv == ctrl->inflight_target) {
            uint8_t reason = ctrl->inflight_reason;
            ctrl->inflight = false;
            ctrl->inflight_target = 0U;
            ctrl->inflight_reason = (uint8_t)E528H_SLE_PARAM_REASON_NONE;
            ctrl->inflight_deadline_us = 0ULL;
            ctrl->reapply_count = 0U;
            ctrl->last_failed = false;
            ctrl->last_status = 0U;
            if (reason == (uint8_t)E528H_SLE_PARAM_REASON_STREAM_BOOST ||
                reason == (uint8_t)E528H_SLE_PARAM_REASON_REAPPLY) {
                ctrl->boost_active = true;
            } else if (reason == (uint8_t)E528H_SLE_PARAM_REASON_USER ||
                       reason == (uint8_t)E528H_SLE_PARAM_REASON_STREAM_RESTORE) {
                ctrl->boost_active = false;
                ctrl->boost_target_intv = 0U;
            }
        }
        return true;
    }

    if (ctrl->boost_active && ctrl->boost_target_intv >= 2U && actual_intv < ctrl->boost_target_intv &&
        ctrl->reapply_count < E528H_SLE_INTV_BOOST_MAX_REAPPLY) {
        ctrl->reapply_count++;
        ctrl->pending_reapply = true;
        ctrl->pending_reapply_target = ctrl->boost_target_intv;
    } else if (ctrl->boost_active && actual_intv >= ctrl->boost_target_intv) {
        ctrl->reapply_count = 0U;
        ctrl->pending_reapply = false;
    }
    return true;
}

bool e528h_sle_param_poll_timeout(e528h_sle_param_ctrl_t *ctrl, uint64_t now_us)
{
    if (ctrl == NULL || !ctrl->inflight || ctrl->inflight_deadline_us == 0ULL ||
        now_us < ctrl->inflight_deadline_us) {
        return false;
    }
    ctrl->inflight = false;
    ctrl->inflight_target = 0U;
    ctrl->inflight_reason = (uint8_t)E528H_SLE_PARAM_REASON_NONE;
    ctrl->inflight_deadline_us = 0ULL;
    ctrl->last_failed = true;
    ctrl->last_status = 0xFFFFFFFFU;
    return true;
}

bool e528h_sle_param_schedule_restore(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id,
                                      uint32_t stream_token, int8_t link_rssi, uint16_t boost_intv, uint64_t now_us,
                                      uint64_t defer_us)
{
    if (ctrl == NULL || ctrl->conn_epoch != epoch || ctrl->conn_id != conn_id) {
        return false;
    }
    bool matches_inflight_boost = ctrl->inflight &&
                                  ctrl->inflight_reason == (uint8_t)E528H_SLE_PARAM_REASON_STREAM_BOOST &&
                                  (stream_token == 0U || ctrl->inflight_stream_token == stream_token);
    if (!ctrl->boost_active && !matches_inflight_boost) {
        return false;
    }
    uint16_t target = (ctrl->pre_stream_intv >= 2U) ? ctrl->pre_stream_intv
                                                    : ((ctrl->user_intv >= 2U) ? ctrl->user_intv : ctrl->default_intv);
    ctrl->boost_active = false;
    ctrl->boost_target_intv = 0U;
    ctrl->pending_reapply = false;
    if (!e528h_sle_intv_should_restore(link_rssi, target, boost_intv)) {
        ctrl->pending_restore = false;
        return false;
    }
    if (ctrl->current_confirmed && ctrl->current_intv == target && !ctrl->inflight) {
        ctrl->pending_restore = false;
        return false;
    }
    ctrl->pending_restore = true;
    ctrl->pending_restore_target = target;
    ctrl->pending_restore_token = stream_token;
    ctrl->pending_restore_ready_us = now_us + defer_us;
    return true;
}

bool e528h_sle_param_take_pending(e528h_sle_param_ctrl_t *ctrl, uint64_t now_us, bool force_restore_now,
                                  uint16_t *target_out, e528h_sle_param_reason_t *reason_out, uint32_t *token_out)
{
    if (target_out != NULL) {
        *target_out = 0U;
    }
    if (reason_out != NULL) {
        *reason_out = E528H_SLE_PARAM_REASON_NONE;
    }
    if (token_out != NULL) {
        *token_out = 0U;
    }
    if (ctrl == NULL || ctrl->inflight) {
        return false;
    }
    if (ctrl->pending_reapply && ctrl->pending_reapply_target >= 2U) {
        uint16_t t = ctrl->pending_reapply_target;
        ctrl->pending_reapply = false;
        if (target_out != NULL) {
            *target_out = t;
        }
        if (reason_out != NULL) {
            *reason_out = E528H_SLE_PARAM_REASON_REAPPLY;
        }
        return true;
    }
    if (ctrl->pending_restore && ctrl->pending_restore_target >= 2U &&
        (force_restore_now || now_us >= ctrl->pending_restore_ready_us)) {
        uint16_t t = ctrl->pending_restore_target;
        uint32_t tok = ctrl->pending_restore_token;
        ctrl->pending_restore = false;
        ctrl->pending_restore_target = 0U;
        if (target_out != NULL) {
            *target_out = t;
        }
        if (reason_out != NULL) {
            *reason_out = E528H_SLE_PARAM_REASON_STREAM_RESTORE;
        }
        if (token_out != NULL) {
            *token_out = tok;
        }
        return true;
    }
    return false;
}

uint16_t e528h_sle_profile_target_interval(uint8_t profile, bool rx_dma_active, int8_t link_rssi)
{
    bool strong_rssi = (link_rssi == 0) || (link_rssi >= E528H_SLE_PROFILE_STRONG_RSSI_DBM);
    if (profile == 1U /* E528H_SESSION_PROFILE_FLASH */) {
        return (rx_dma_active && strong_rssi) ? E528H_SLE_PROFILE_FLASH_DMA_INTV : E528H_SLE_PROFILE_SAFE_INTV;
    }
    if (profile == 2U /* E528H_SESSION_PROFILE_DEBUG_RTT */) {
        return (rx_dma_active && strong_rssi) ? E528H_SLE_PROFILE_DEBUG_DMA_INTV : E528H_SLE_PROFILE_SAFE_INTV;
    }
    return 0U;
}

bool e528h_sle_profile_wants_flash_freeze(uint8_t profile)
{
    return profile == 1U /* E528H_SESSION_PROFILE_FLASH */;
}
