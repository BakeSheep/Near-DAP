/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "core/arbiter.h"
#include <stddef.h>
#include <string.h>

static bool session_is_current(const e528h_arbiter_t *arb, e528h_dap_session_t session)
{
    if (!e528h_dap_sink_is_valid(session.sink)) {
        return false;
    }
    if (arb->is_current == NULL) {
        return true;
    }
    return arb->is_current(session, arb->user_ctx);
}

static uint32_t alloc_token(e528h_arbiter_t *arb)
{
    if (++arb->next_token == 0U) {
        ++arb->next_token;
    }
    return arb->next_token;
}

static void init_effects(e528h_arb_effects_t *fx)
{
    fx->need_dap_setup = false;
    fx->cleared_led_sink = E528H_DAP_NONE;
    fx->wired_owner_changed = false;
    fx->wired_owner_active = false;
}

static void finalize_wired_effect(bool wired_before, e528h_stream_sink_t owner_after, e528h_arb_effects_t *fx)
{
    bool wired_after = (owner_after == E528H_STREAM_SINK_UART);
    fx->wired_owner_changed = (wired_before != wired_after);
    fx->wired_owner_active = wired_after;
}

static void claim_port_internal(e528h_arbiter_t *arb, e528h_dap_session_t session, e528h_arb_req_kind_t kind,
                                e528h_arb_effects_t *fx)
{
    bool wired_before = (arb->owner.sink == E528H_STREAM_SINK_UART);
    bool already_owned = e528h_dap_same_session(session, arb->owner);

    if (arb->owner.sink != E528H_DAP_NONE && !already_owned) {
        if (e528h_dap_sink_is_valid(arb->owner.sink)) {
            arb->preempted[arb->owner.sink] = arb->owner;
            fx->cleared_led_sink = arb->owner.sink;
        }
        fx->need_dap_setup = true;
    }
    arb->owner = session;
    if (kind == E528H_ARB_REQ_STREAM) {
        arb->stream_owns_port = true;
        arb->stream_preserved_owner = already_owned;
    }
    finalize_wired_effect(wired_before, arb->owner.sink, fx);
}

static void expire_dead_takeover(e528h_arbiter_t *arb)
{
    if (arb->takeover.active && !session_is_current(arb, arb->takeover.requester)) {
        arb->takeover.active = false;
        arb->takeover.token = 0U;
        arb->takeover.requester.sink = E528H_DAP_NONE;
        arb->takeover.victim.sink = E528H_DAP_NONE;
    }
}

void e528h_arbiter_init(e528h_arbiter_t *arb, e528h_arb_session_current_fn_t is_current, void *user_ctx)
{
    if (arb == NULL) {
        return;
    }
    (void)memset(arb, 0, sizeof(*arb));
    arb->owner.sink = E528H_DAP_NONE;
    arb->active_transfer.sink = E528H_DAP_NONE;
    arb->takeover.requester.sink = E528H_DAP_NONE;
    arb->takeover.victim.sink = E528H_DAP_NONE;
    for (size_t i = 0U; i < (sizeof(arb->preempted) / sizeof(arb->preempted[0])); i++) {
        arb->preempted[i].sink = E528H_DAP_NONE;
    }
    arb->is_current = is_current;
    arb->user_ctx = user_ctx;
}

e528h_arb_status_t e528h_arbiter_request(e528h_arbiter_t *arb, e528h_dap_session_t session,
                                         e528h_arb_req_kind_t kind, bool is_connect,
                                         e528h_arb_decision_t *decision_out)
{
    e528h_arb_decision_t local;
    (void)memset(&local, 0, sizeof(local));
    local.stop_victim.sink = E528H_DAP_NONE;
    init_effects(&local.effects);

    if (arb == NULL || !session_is_current(arb, session)) {
        local.status = E528H_ARB_DENY_STALE;
        if (decision_out != NULL) {
            *decision_out = local;
        }
        return local.status;
    }

    if (kind == E528H_ARB_REQ_DAP && !is_connect && e528h_dap_same_session(session, arb->preempted[session.sink])) {
        local.status = E528H_ARB_DENY_PREEMPTED;
        if (decision_out != NULL) {
            *decision_out = local;
        }
        return local.status;
    }

    expire_dead_takeover(arb);

    /* Higher-priority requester can supersede a lower-priority pending takeover (FW-H8). */
    if (arb->takeover.active) {
        if (!e528h_dap_higher_priority(session.sink, arb->takeover.requester.sink)) {
            local.status = E528H_ARB_DENY_BUSY;
            if (decision_out != NULL) {
                *decision_out = local;
            }
            return local.status;
        }
        if (arb->stream_owns_port && e528h_dap_higher_priority(session.sink, arb->owner.sink)) {
            uint32_t token = alloc_token(arb);
            arb->takeover.active = true;
            arb->takeover.token = token;
            arb->takeover.requester = session;
            arb->takeover.victim = arb->owner;
            arb->takeover.kind = kind;
            local.status = E528H_ARB_NEED_STOP_STREAM;
            local.takeover_token = token;
            local.stop_victim = arb->owner;
            if (decision_out != NULL) {
                *decision_out = local;
            }
            return local.status;
        }
        if (!arb->stream_owns_port &&
            (e528h_dap_same_session(session, arb->owner) || e528h_dap_higher_priority(session.sink, arb->owner.sink))) {
            arb->takeover.active = false;
            arb->takeover.token = 0U;
            arb->takeover.requester.sink = E528H_DAP_NONE;
            arb->takeover.victim.sink = E528H_DAP_NONE;
            claim_port_internal(arb, session, kind, &local.effects);
            local.status = E528H_ARB_GRANTED;
            if (decision_out != NULL) {
                *decision_out = local;
            }
            return local.status;
        }
        local.status = E528H_ARB_DENY_BUSY;
        if (decision_out != NULL) {
            *decision_out = local;
        }
        return local.status;
    }

    if (arb->stream_owns_port) {
        if (e528h_dap_higher_priority(session.sink, arb->owner.sink)) {
            uint32_t token = alloc_token(arb);
            arb->takeover.active = true;
            arb->takeover.token = token;
            arb->takeover.requester = session;
            arb->takeover.victim = arb->owner;
            arb->takeover.kind = kind;
            local.status = E528H_ARB_NEED_STOP_STREAM;
            local.takeover_token = token;
            local.stop_victim = arb->owner;
        } else {
            local.status = E528H_ARB_DENY_BUSY;
        }
        if (decision_out != NULL) {
            *decision_out = local;
        }
        return local.status;
    }

    if (e528h_dap_same_session(session, arb->owner) || e528h_dap_higher_priority(session.sink, arb->owner.sink)) {
        claim_port_internal(arb, session, kind, &local.effects);
        local.status = E528H_ARB_GRANTED;
    } else {
        local.status = E528H_ARB_DENY_BUSY;
    }

    if (decision_out != NULL) {
        *decision_out = local;
    }
    return local.status;
}

e528h_arb_status_t e528h_arbiter_commit(e528h_arbiter_t *arb, e528h_dap_session_t session, uint32_t token,
                                        e528h_arb_req_kind_t kind, e528h_arb_decision_t *decision_out)
{
    e528h_arb_decision_t local;
    (void)memset(&local, 0, sizeof(local));
    local.stop_victim.sink = E528H_DAP_NONE;
    init_effects(&local.effects);

    if (arb == NULL || token == 0U) {
        local.status = E528H_ARB_DENY_SUPERSEDED;
        if (decision_out != NULL) {
            *decision_out = local;
        }
        return local.status;
    }

    if (!arb->takeover.active || arb->takeover.token != token || arb->takeover.kind != kind ||
        !e528h_dap_same_session(arb->takeover.requester, session)) {
        local.status = E528H_ARB_DENY_SUPERSEDED;
        if (decision_out != NULL) {
            *decision_out = local;
        }
        return local.status;
    }

    arb->takeover.active = false;
    arb->takeover.token = 0U;
    arb->takeover.requester.sink = E528H_DAP_NONE;
    arb->takeover.victim.sink = E528H_DAP_NONE;

    if (!session_is_current(arb, session)) {
        local.status = E528H_ARB_DENY_STALE;
        if (decision_out != NULL) {
            *decision_out = local;
        }
        return local.status;
    }

    if (arb->stream_owns_port ||
        (!e528h_dap_same_session(session, arb->owner) && !e528h_dap_higher_priority(session.sink, arb->owner.sink))) {
        local.status = E528H_ARB_DENY_BUSY;
        if (decision_out != NULL) {
            *decision_out = local;
        }
        return local.status;
    }

    claim_port_internal(arb, session, kind, &local.effects);
    local.status = E528H_ARB_GRANTED;
    if (decision_out != NULL) {
        *decision_out = local;
    }
    return local.status;
}

void e528h_arbiter_cancel(e528h_arbiter_t *arb, uint32_t token)
{
    if (arb == NULL || token == 0U) {
        return;
    }
    if (arb->takeover.active && arb->takeover.token == token) {
        arb->takeover.active = false;
        arb->takeover.token = 0U;
        arb->takeover.requester.sink = E528H_DAP_NONE;
        arb->takeover.victim.sink = E528H_DAP_NONE;
    }
}

bool e528h_arbiter_release(e528h_arbiter_t *arb, e528h_dap_session_t session, e528h_arb_effects_t *effects_out)
{
    e528h_arb_effects_t fx;
    init_effects(&fx);
    if (arb == NULL) {
        if (effects_out != NULL) {
            *effects_out = fx;
        }
        return false;
    }

    if (arb->takeover.active && e528h_dap_same_session(arb->takeover.requester, session)) {
        arb->takeover.active = false;
        arb->takeover.token = 0U;
        arb->takeover.requester.sink = E528H_DAP_NONE;
        arb->takeover.victim.sink = E528H_DAP_NONE;
    }

    bool released = false;
    if (!arb->stream_owns_port && e528h_dap_same_session(session, arb->owner)) {
        bool wired_before = (arb->owner.sink == E528H_STREAM_SINK_UART);
        fx.need_dap_setup = true;
        fx.cleared_led_sink = session.sink;
        arb->owner.sink = E528H_DAP_NONE;
        finalize_wired_effect(wired_before, arb->owner.sink, &fx);
        released = true;
    }

    if (effects_out != NULL) {
        *effects_out = fx;
    }
    return released;
}

bool e528h_arbiter_release_stream(e528h_arbiter_t *arb, e528h_dap_session_t session, bool keep_connected,
                                  bool aborted, bool start_failed, e528h_arb_effects_t *effects_out)
{
    e528h_arb_effects_t fx;
    init_effects(&fx);
    if (arb == NULL || !arb->stream_owns_port || !e528h_dap_same_session(session, arb->owner)) {
        if (effects_out != NULL) {
            *effects_out = fx;
        }
        return false;
    }

    bool wired_before = (arb->owner.sink == E528H_STREAM_SINK_UART);
    bool preserved = arb->stream_preserved_owner;
    arb->stream_owns_port = false;
    arb->stream_preserved_owner = false;

    bool current = session_is_current(arb, session);
    if (aborted && e528h_dap_sink_is_valid(session.sink)) {
        arb->preempted[session.sink] = session;
    }

    /* Preserve pre-existing DAP_Connect ownership on failed stream start (FW-M21) or valid KEEP_CONNECTED. */
    bool retain_owner = start_failed ? (preserved && current) : (!aborted && keep_connected && current);
    if (retain_owner) {
        if (e528h_dap_sink_is_valid(session.sink)) {
            arb->preempted[session.sink].sink = E528H_DAP_NONE;
        }
    } else {
        fx.need_dap_setup = true;
        fx.cleared_led_sink = session.sink;
        arb->owner.sink = E528H_DAP_NONE;
        finalize_wired_effect(wired_before, arb->owner.sink, &fx);
    }

    if (effects_out != NULL) {
        *effects_out = fx;
    }
    return true;
}

void e528h_arbiter_clear_preempted(e528h_arbiter_t *arb, e528h_dap_session_t session)
{
    if (arb != NULL && e528h_dap_sink_is_valid(session.sink)) {
        arb->preempted[session.sink].sink = E528H_DAP_NONE;
    }
}

bool e528h_arbiter_is_owner(const e528h_arbiter_t *arb, e528h_dap_session_t session)
{
    return arb != NULL && e528h_dap_same_session(session, arb->owner);
}

void e528h_arbiter_begin_transfer(e528h_arbiter_t *arb, e528h_dap_session_t session)
{
    if (arb != NULL) {
        arb->active_transfer = session;
    }
}

void e528h_arbiter_end_transfer(e528h_arbiter_t *arb)
{
    if (arb != NULL) {
        arb->active_transfer.sink = E528H_DAP_NONE;
    }
}

bool e528h_arbiter_should_abort_transfer(const e528h_arbiter_t *arb, e528h_dap_session_t session)
{
    return arb != NULL && e528h_dap_same_session(session, arb->active_transfer);
}

void e528h_arbiter_snapshot(const e528h_arbiter_t *arb, e528h_arbiter_snapshot_t *snap_out)
{
    if (arb == NULL || snap_out == NULL) {
        return;
    }
    snap_out->owner = arb->owner;
    snap_out->stream_owns_port = arb->stream_owns_port;
    snap_out->takeover_pending = arb->takeover.active;
    snap_out->takeover_requester = arb->takeover.requester;
    snap_out->active_transfer = arb->active_transfer;
}
