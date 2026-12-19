/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_CORE_ARBITER_H
#define E528H_CORE_ARBITER_H

#include <stdbool.h>
#include <stdint.h>
#include "core/session.h"

typedef bool (*e528h_arb_session_current_fn_t)(e528h_dap_session_t session, void *ctx);

typedef enum {
    E528H_ARB_REQ_DAP = 0,
    E528H_ARB_REQ_STREAM = 1,
} e528h_arb_req_kind_t;

typedef enum {
    E528H_ARB_GRANTED = 0,
    E528H_ARB_NEED_STOP_STREAM = 1,
    E528H_ARB_DENY_BUSY = 2,
    E528H_ARB_DENY_PREEMPTED = 3,
    E528H_ARB_DENY_STALE = 4,
    E528H_ARB_DENY_SUPERSEDED = 5,
} e528h_arb_status_t;

typedef struct {
    bool need_dap_setup;
    e528h_stream_sink_t cleared_led_sink;
    bool wired_owner_changed;
    bool wired_owner_active;
} e528h_arb_effects_t;

typedef struct {
    e528h_arb_status_t status;
    uint32_t takeover_token;
    e528h_dap_session_t stop_victim;
    e528h_arb_effects_t effects;
} e528h_arb_decision_t;

typedef struct {
    e528h_dap_session_t owner;
    bool stream_owns_port;
    bool takeover_pending;
    e528h_dap_session_t takeover_requester;
    e528h_dap_session_t active_transfer;
} e528h_arbiter_snapshot_t;

typedef struct {
    bool active;
    uint32_t token;
    e528h_dap_session_t requester;
    e528h_dap_session_t victim;
    e528h_arb_req_kind_t kind;
} e528h_arb_takeover_t;

typedef struct {
    e528h_dap_session_t owner;
    e528h_dap_session_t preempted[E528H_STREAM_SINK_WIFI + 1];
    bool stream_owns_port;
    bool stream_preserved_owner;
    e528h_arb_takeover_t takeover;
    uint32_t next_token;
    e528h_dap_session_t active_transfer;
    e528h_arb_session_current_fn_t is_current;
    void *user_ctx;
} e528h_arbiter_t;

static inline bool e528h_arbiter_mode_busy(const e528h_arbiter_t *arb)
{
    return arb->owner.sink != E528H_DAP_NONE || arb->active_transfer.sink != E528H_DAP_NONE ||
           arb->stream_owns_port || arb->takeover.active;
}

void e528h_arbiter_init(e528h_arbiter_t *arb, e528h_arb_session_current_fn_t is_current, void *user_ctx);

e528h_arb_status_t e528h_arbiter_request(e528h_arbiter_t *arb, e528h_dap_session_t session,
                                         e528h_arb_req_kind_t kind, bool is_connect,
                                         e528h_arb_decision_t *decision_out);

e528h_arb_status_t e528h_arbiter_commit(e528h_arbiter_t *arb, e528h_dap_session_t session, uint32_t token,
                                        e528h_arb_req_kind_t kind, e528h_arb_decision_t *decision_out);

void e528h_arbiter_cancel(e528h_arbiter_t *arb, uint32_t token);

bool e528h_arbiter_release(e528h_arbiter_t *arb, e528h_dap_session_t session, e528h_arb_effects_t *effects_out);

bool e528h_arbiter_release_stream(e528h_arbiter_t *arb, e528h_dap_session_t session, bool keep_connected,
                                  bool aborted, bool start_failed, e528h_arb_effects_t *effects_out);

void e528h_arbiter_clear_preempted(e528h_arbiter_t *arb, e528h_dap_session_t session);

bool e528h_arbiter_is_owner(const e528h_arbiter_t *arb, e528h_dap_session_t session);

void e528h_arbiter_begin_transfer(e528h_arbiter_t *arb, e528h_dap_session_t session);
void e528h_arbiter_end_transfer(e528h_arbiter_t *arb);
bool e528h_arbiter_should_abort_transfer(const e528h_arbiter_t *arb, e528h_dap_session_t session);

void e528h_arbiter_snapshot(const e528h_arbiter_t *arb, e528h_arbiter_snapshot_t *snap_out);

#endif
