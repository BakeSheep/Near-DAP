/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TRANSPORT_SLE_STATE_H
#define E528H_TRANSPORT_SLE_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define E528H_SLE_RSSI_UNKNOWN 0x7F
#define E528H_SLE_ADDR_LEN 6U
#define E528H_NV_MAGIC 0x4E444150U /* "NDAP" */
#define E528H_NV_VERSION_V1 1U
#define E528H_NV_VERSION 2U

/* Active 3-mode board model (WIRED/SLE/WIFI); IDLE (0) is retired and normalized to WIRED. */
typedef enum {
    E528H_MODE_IDLE = 0, /* Legacy wire/NV value; normalized to E528H_MODE_WIRED. */
    E528H_MODE_WIRED = 1,
    E528H_MODE_SLE = 2,
    E528H_MODE_WIFI = 3,
} e528h_mode_t;

#define E528H_MODE_DEFAULT E528H_MODE_WIRED

static inline bool e528h_mode_is_valid(uint8_t mode)
{
    return mode <= (uint8_t)E528H_MODE_WIFI;
}

static inline e528h_mode_t e528h_mode_normalize(uint8_t mode)
{
    if (mode == (uint8_t)E528H_MODE_SLE) {
        return E528H_MODE_SLE;
    }
    if (mode == (uint8_t)E528H_MODE_WIFI) {
        return E528H_MODE_WIFI;
    }
    return E528H_MODE_WIRED;
}

static inline bool e528h_mode_uses_sle(e528h_mode_t mode)
{
    return mode == E528H_MODE_SLE;
}

static inline bool e528h_mode_uses_wifi(e528h_mode_t mode)
{
    return mode == E528H_MODE_WIFI;
}

static inline bool e528h_mode_uses_wired(e528h_mode_t mode)
{
    return mode == E528H_MODE_WIRED;
}

/* 16-byte NV 0x5280 v2 record (peer_pinned/peer_addr preserved across mode switches). */
typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t mode;
    uint8_t peer_pinned;
    uint8_t reserved;
    uint8_t peer_addr[E528H_SLE_ADDR_LEN];
    uint8_t pad[2];
} e528h_nv_config_t;

bool e528h_nv_config_valid(const e528h_nv_config_t *cfg);
bool e528h_nv_config_load(const uint8_t raw[16], e528h_nv_config_t *out, bool *migrated_out);
void e528h_nv_config_update(e528h_nv_config_t *cfg, e528h_mode_t mode, const uint8_t *peer, bool update_peer);

/* Link-layer side is strictly internal to SLE radio/SSAP transport; application is symmetric. */
typedef enum {
    E528H_SLE_SIDE_NONE = 0,
    E528H_SLE_SIDE_INITIATOR = 1, /* SSAP Client (ssapc_write_cmd) */
    E528H_SLE_SIDE_RESPONDER = 2, /* SSAP Server (ssaps_notify_indicate) */
} e528h_sle_link_side_t;

typedef enum {
    E528H_SLE_PHASE_STOPPED = 0,
    E528H_SLE_PHASE_ADV = 1,
    E528H_SLE_PHASE_SCAN = 2,
} e528h_sle_rendezvous_phase_t;

#define E528H_SLE_YIELD_ADV_MS 1500U

typedef struct {
    e528h_sle_rendezvous_phase_t phase;
    uint64_t phase_until_us;
    uint32_t adv_window_ms;
    uint32_t scan_window_ms;
    bool start_with_scan;
    bool yield_adv_active;
} e528h_sle_rendezvous_t;

int e528h_sle_mac_compare(const uint8_t a[E528H_SLE_ADDR_LEN], const uint8_t b[E528H_SLE_ADDR_LEN]);
bool e528h_sle_should_initiate(const uint8_t local_addr[E528H_SLE_ADDR_LEN],
                               const uint8_t remote_addr[E528H_SLE_ADDR_LEN]);
bool e528h_sle_peer_compatible(const uint8_t local_addr[E528H_SLE_ADDR_LEN], bool local_pinned,
                               const uint8_t local_pinned_addr[E528H_SLE_ADDR_LEN],
                               const uint8_t remote_addr[E528H_SLE_ADDR_LEN], bool remote_pinned,
                               const uint8_t remote_pinned_addr[E528H_SLE_ADDR_LEN]);
void e528h_sle_rendezvous_init(e528h_sle_rendezvous_t *rv, const uint8_t local_addr[E528H_SLE_ADDR_LEN]);
void e528h_sle_rendezvous_reset(e528h_sle_rendezvous_t *rv);
e528h_sle_rendezvous_phase_t e528h_sle_rendezvous_poll(e528h_sle_rendezvous_t *rv,
                                                       const uint8_t local_addr[E528H_SLE_ADDR_LEN],
                                                       bool peer_pinned,
                                                       const uint8_t pinned_addr[E528H_SLE_ADDR_LEN],
                                                       uint64_t now_us);
void e528h_sle_rendezvous_yield_to_initiator(e528h_sle_rendezvous_t *rv, uint64_t now_us, uint32_t adv_ms);

#define E528H_SLE_STREAM_MTU_OVERHEAD 12U /* 4 B stream tag + 8 B SSAP/L2CAP header headroom */
#define E528H_SLE_HANDSHAKE_RETRY_US 500000ULL
#define E528H_SLE_HANDSHAKE_ESCALATE_RETRIES 2U

typedef struct {
    bool timer_armed;
    uint32_t waiters;
} e528h_sle_credit_state_t;

typedef enum {
    E528H_SLE_HS_NONE = 0,
    E528H_SLE_HS_DISCONNECT_PEER = 1,
    E528H_SLE_HS_FORCE_TEARDOWN = 2,
} e528h_sle_hs_action_t;

typedef struct {
    bool active;
    bool is_initiator;
    uint64_t deadline_us;
    uint8_t retry_count;
} e528h_sle_handshake_t;

typedef enum {
    E528H_SLE_STREAM_TX_OK = 0,
    E528H_SLE_STREAM_TX_WAIT_CREDIT = 1,
    E528H_SLE_STREAM_TX_YIELD_CTRL = 2,
} e528h_sle_stream_tx_gate_t;

typedef enum {
    E528H_SLE_PARAM_REASON_NONE = 0,
    E528H_SLE_PARAM_REASON_USER = 1,
    E528H_SLE_PARAM_REASON_STREAM_BOOST = 2,
    E528H_SLE_PARAM_REASON_STREAM_RESTORE = 3,
    E528H_SLE_PARAM_REASON_REAPPLY = 4,
} e528h_sle_param_reason_t;

#define E528H_SLE_PARAM_RESTORE_DEFER_US 150000ULL

typedef struct {
    uint32_t conn_epoch;
    uint16_t conn_id;
    uint16_t default_intv;
    uint16_t current_intv;
    bool current_confirmed;
    uint16_t user_intv;
    uint16_t pre_stream_intv;
    bool boost_active;
    uint16_t boost_target_intv;
    bool inflight;
    uint16_t inflight_target;
    uint8_t inflight_reason;
    uint32_t inflight_stream_token;
    uint64_t inflight_deadline_us;
    bool pending_restore;
    uint16_t pending_restore_target;
    uint32_t pending_restore_token;
    uint64_t pending_restore_ready_us;
    bool pending_reapply;
    uint16_t pending_reapply_target;
    uint8_t reapply_count;
    uint32_t event_seq;
    uint32_t last_status;
    bool last_failed;
} e528h_sle_param_ctrl_t;

#define E528H_SLE_INTV_BOOST_MAX_REAPPLY 2U

typedef struct {
    bool boosted;
    bool restore_pending;
    uint8_t reapply_count;
    uint16_t pre_stream_interval;
    uint16_t target_interval;
} e528h_sle_intv_boost_t;

bool e528h_sle_credit_begin_wait(e528h_sle_credit_state_t *st);
uint32_t e528h_sle_credit_timer_start_failed(e528h_sle_credit_state_t *st);
uint32_t e528h_sle_credit_wake_all(e528h_sle_credit_state_t *st, bool from_timer);
bool e528h_sle_credit_wait_timeout(e528h_sle_credit_state_t *st);
bool e528h_sle_credit_should_yield(uint8_t credits_avail, uint64_t waited_us, uint32_t step_us);
bool e528h_sle_stream_should_yield_for_ctrl(uint32_t ctrl_reply_pending, uint8_t credits_avail);
e528h_sle_stream_tx_gate_t e528h_sle_stream_tx_gate(uint32_t ctrl_reply_pending, uint8_t credits_avail);
bool e528h_sle_ctrl_reply_should_retry(bool connected, bool switching, uint64_t now_us, uint64_t deadline_us);

void e528h_sle_handshake_reset(e528h_sle_handshake_t *hs);
void e528h_sle_handshake_arm(e528h_sle_handshake_t *hs, bool is_initiator, uint64_t now_us, uint64_t timeout_us);
void e528h_sle_handshake_complete(e528h_sle_handshake_t *hs);
e528h_sle_hs_action_t e528h_sle_handshake_poll(e528h_sle_handshake_t *hs, bool connected, bool ready,
                                               uint64_t now_us);

bool e528h_sle_validate_mtu(uint32_t raw_mtu, uint16_t min_mtu, uint16_t max_mtu, uint16_t *effective_mtu_out);
uint16_t e528h_sle_max_stream_payload(uint16_t effective_mtu, uint16_t max_payload);

bool e528h_sle_rssi_is_valid(int8_t rssi);
int16_t e528h_sle_rssi_rank_value(int8_t rssi);
bool e528h_sle_scan_candidate_better(bool a_pinned, const uint8_t a_pinned_addr[E528H_SLE_ADDR_LEN], int8_t a_rssi,
                                     uint32_t a_age_ms, bool b_pinned,
                                     const uint8_t b_pinned_addr[E528H_SLE_ADDR_LEN], int8_t b_rssi,
                                     uint32_t b_age_ms, const uint8_t local_addr[E528H_SLE_ADDR_LEN]);

bool e528h_sle_intv_boost_begin(e528h_sle_intv_boost_t *st, bool link_ready, bool connected, bool switching,
                                uint16_t current_intv, uint16_t boost_intv, uint16_t default_intv,
                                uint16_t *target_intv_out);
bool e528h_sle_intv_boost_end(e528h_sle_intv_boost_t *st, bool link_ready, bool connected, bool switching,
                              uint16_t current_intv, uint16_t default_intv, uint16_t *target_intv_out);
bool e528h_sle_intv_boost_on_updated(e528h_sle_intv_boost_t *st, bool link_ready, bool connected, bool switching,
                                     uint16_t actual_intv, uint16_t default_intv, uint16_t *reapply_intv_out);
bool e528h_sle_intv_should_restore(int8_t link_rssi, uint16_t target_restore_intv, uint16_t boost_intv);
void e528h_sle_intv_boost_clear(e528h_sle_intv_boost_t *st, uint16_t default_intv);

void e528h_sle_param_ctrl_reset(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id,
                                uint16_t default_intv);
bool e528h_sle_param_begin_request(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id,
                                   uint16_t target_slots, e528h_sle_param_reason_t reason, uint32_t stream_token,
                                   uint64_t now_us, uint64_t timeout_us, bool *already_stable_out);
void e528h_sle_param_submit_failed(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id, uint32_t status);
bool e528h_sle_param_on_event(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id, bool status_ok,
                              uint32_t status, bool param_valid, uint16_t actual_intv);
bool e528h_sle_param_poll_timeout(e528h_sle_param_ctrl_t *ctrl, uint64_t now_us);
bool e528h_sle_param_schedule_restore(e528h_sle_param_ctrl_t *ctrl, uint32_t epoch, uint16_t conn_id,
                                      uint32_t stream_token, int8_t link_rssi, uint16_t boost_intv, uint64_t now_us,
                                      uint64_t defer_us);
bool e528h_sle_param_take_pending(e528h_sle_param_ctrl_t *ctrl, uint64_t now_us, bool force_restore_now,
                                  uint16_t *target_out, e528h_sle_param_reason_t *reason_out, uint32_t *token_out);

#define E528H_SLE_PROFILE_FLASH_DMA_INTV 0x0CU
#define E528H_SLE_PROFILE_DEBUG_DMA_INTV 0x14U
#define E528H_SLE_PROFILE_SAFE_INTV 0x20U
#define E528H_SLE_PROFILE_STRONG_RSSI_DBM (-75)

uint16_t e528h_sle_profile_target_interval(uint8_t profile, bool rx_dma_active, int8_t link_rssi);
bool e528h_sle_profile_wants_flash_freeze(uint8_t profile);

#endif
