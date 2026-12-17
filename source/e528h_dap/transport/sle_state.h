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

#define E528H_SLE_PAUSE_WIRED_STREAM  (1U << 0U)
#define E528H_SLE_PAUSE_WIFI_TARGET   (1U << 1U)
#define E528H_SLE_PAUSE_WIRED_DAP     (1U << 2U)
#define E528H_SLE_PAUSE_WIRED_SESSION (1U << 3U)

#define E528H_SLE_RSSI_UNKNOWN 0x7F
#define E528H_SLE_ADDR_LEN 6U
#define E528H_SLE_STREAM_MTU_OVERHEAD 12U /* 4 B stream tag + 8 B SSAP/L2CAP header headroom */
#define E528H_SLE_HANDSHAKE_RETRY_US 500000ULL
#define E528H_SLE_HANDSHAKE_ESCALATE_RETRIES 2U

typedef enum {
    E528H_SLE_PAUSE_ACT_NONE = 0,
    E528H_SLE_PAUSE_ACT_STOP_IDLE_RADIO = 1,
    E528H_SLE_PAUSE_ACT_DISCONNECT_TARGET = 2,
    E528H_SLE_PAUSE_ACT_RESUME_RADIO = 3,
} e528h_sle_pause_action_t;

typedef struct {
    uint8_t pause_mask;
    uint8_t disconnect_mask;
} e528h_sle_pause_state_t;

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
    bool is_host;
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

bool e528h_sle_pause_is_paused(const e528h_sle_pause_state_t *st, bool is_target);
bool e528h_sle_pause_requires_disconnect(const e528h_sle_pause_state_t *st, bool is_target);
e528h_sle_pause_action_t e528h_sle_pause_update(e528h_sle_pause_state_t *st, bool is_target, uint8_t flag,
                                                bool busy, bool disconnect_on_pause);

bool e528h_sle_credit_begin_wait(e528h_sle_credit_state_t *st);
uint32_t e528h_sle_credit_timer_start_failed(e528h_sle_credit_state_t *st);
uint32_t e528h_sle_credit_wake_all(e528h_sle_credit_state_t *st, bool from_timer);
bool e528h_sle_credit_wait_timeout(e528h_sle_credit_state_t *st);
bool e528h_sle_credit_should_yield(uint8_t credits_avail, uint64_t waited_us, uint32_t step_us);
bool e528h_sle_stream_should_yield_for_ctrl(uint32_t ctrl_reply_pending, uint8_t credits_avail);
e528h_sle_stream_tx_gate_t e528h_sle_stream_tx_gate(uint32_t ctrl_reply_pending, uint8_t credits_avail);
bool e528h_sle_ctrl_reply_should_retry(bool connected, bool switching, uint64_t now_us, uint64_t deadline_us);

void e528h_sle_handshake_reset(e528h_sle_handshake_t *hs);
void e528h_sle_handshake_arm(e528h_sle_handshake_t *hs, bool is_host, uint64_t now_us, uint64_t timeout_us);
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

bool e528h_sle_intv_boost_begin(e528h_sle_intv_boost_t *st, bool is_host, bool connected, bool switching,
                                uint16_t current_intv, uint16_t boost_intv, uint16_t default_intv,
                                uint16_t *target_intv_out);
bool e528h_sle_intv_boost_end(e528h_sle_intv_boost_t *st, bool is_host, bool connected, bool switching,
                              uint16_t current_intv, uint16_t default_intv, uint16_t *target_intv_out);
bool e528h_sle_intv_boost_on_updated(e528h_sle_intv_boost_t *st, bool is_host, bool connected, bool switching,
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

#endif
