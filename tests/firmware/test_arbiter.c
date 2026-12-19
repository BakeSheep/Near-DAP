/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "core/arbiter.h"
#include "test_assert.h"

typedef struct {
    uint32_t current_gen[E528H_STREAM_SINK_WIFI + 1];
    bool valid[E528H_STREAM_SINK_WIFI + 1];
} fake_sessions_t;

static bool fake_is_current(e528h_dap_session_t session, void *ctx)
{
    const fake_sessions_t *fs = (const fake_sessions_t *)ctx;
    if (!e528h_dap_sink_is_valid(session.sink)) {
        return false;
    }
    return fs->valid[session.sink] && fs->current_gen[session.sink] == session.generation;
}

static void init_fake_sessions(fake_sessions_t *fs)
{
    (void)memset(fs, 0, sizeof(*fs));
    fs->valid[E528H_STREAM_SINK_UART] = true;
    fs->current_gen[E528H_STREAM_SINK_UART] = 1U;
    fs->valid[E528H_STREAM_SINK_SLE] = true;
    fs->current_gen[E528H_STREAM_SINK_SLE] = 1U;
    fs->valid[E528H_STREAM_SINK_WIFI] = true;
    fs->current_gen[E528H_STREAM_SINK_WIFI] = 1U;
}

static void test_priority_preemption_and_stale_release(void)
{
    fake_sessions_t fs;
    init_fake_sessions(&fs);
    e528h_arbiter_t arb;
    e528h_arbiter_init(&arb, fake_is_current, &fs);

    const e528h_dap_session_t wifi1 = { E528H_STREAM_SINK_WIFI, 1U };
    const e528h_dap_session_t sle1 = { E528H_STREAM_SINK_SLE, 1U };
    const e528h_dap_session_t uart1 = { E528H_STREAM_SINK_UART, 1U };

    e528h_arb_decision_t dec;
    TEST_CHECK(e528h_arbiter_request(&arb, wifi1, E528H_ARB_REQ_DAP, true, &dec) == E528H_ARB_GRANTED);
    TEST_CHECK(!dec.effects.need_dap_setup);
    TEST_CHECK(!dec.effects.wired_owner_changed);
    TEST_CHECK(e528h_arbiter_is_owner(&arb, wifi1));

    /* SLE preempts Wi-Fi; Wi-Fi is marked preempted and DAP_Setup requested. */
    TEST_CHECK(e528h_arbiter_request(&arb, sle1, E528H_ARB_REQ_DAP, true, &dec) == E528H_ARB_GRANTED);
    TEST_CHECK(dec.effects.need_dap_setup);
    TEST_CHECK(dec.effects.cleared_led_sink == E528H_STREAM_SINK_WIFI);
    TEST_CHECK(e528h_arbiter_is_owner(&arb, sle1));

    /* Preempted Wi-Fi rejected for normal transfer even after SLE releases. */
    e528h_arb_effects_t fx;
    TEST_CHECK(e528h_arbiter_release(&arb, sle1, &fx));
    TEST_CHECK(fx.need_dap_setup && fx.cleared_led_sink == E528H_STREAM_SINK_SLE);
    TEST_CHECK(e528h_arbiter_request(&arb, wifi1, E528H_ARB_REQ_DAP, false, &dec) == E528H_ARB_DENY_PREEMPTED);

    /* Wi-Fi can reconnect via ID_DAP_Connect and clear preempted state. */
    TEST_CHECK(e528h_arbiter_request(&arb, wifi1, E528H_ARB_REQ_DAP, true, &dec) == E528H_ARB_GRANTED);
    e528h_arbiter_clear_preempted(&arb, wifi1);
    TEST_CHECK(e528h_arbiter_request(&arb, wifi1, E528H_ARB_REQ_DAP, false, &dec) == E528H_ARB_GRANTED);

    /* UART preempts Wi-Fi and reports wired_owner_changed -> true. */
    TEST_CHECK(e528h_arbiter_request(&arb, uart1, E528H_ARB_REQ_DAP, true, &dec) == E528H_ARB_GRANTED);
    TEST_CHECK(dec.effects.wired_owner_changed && dec.effects.wired_owner_active);

    /* Stale release from Wi-Fi/1 or UART/99 does not drop UART/1 ownership. */
    const e528h_dap_session_t uart99 = { E528H_STREAM_SINK_UART, 99U };
    TEST_CHECK(!e528h_arbiter_release(&arb, wifi1, &fx));
    TEST_CHECK(!e528h_arbiter_release(&arb, uart99, &fx));
    TEST_CHECK(e528h_arbiter_is_owner(&arb, uart1));

    /* Genuine UART/1 release reports wired_owner_changed -> false. */
    TEST_CHECK(e528h_arbiter_release(&arb, uart1, &fx));
    TEST_CHECK(fx.wired_owner_changed && !fx.wired_owner_active);
    TEST_CHECK(!e528h_arbiter_is_owner(&arb, uart1));
}

static void test_fw_h8_takeover_supersede_while_stream_active(void)
{
    fake_sessions_t fs;
    init_fake_sessions(&fs);
    e528h_arbiter_t arb;
    e528h_arbiter_init(&arb, fake_is_current, &fs);

    const e528h_dap_session_t wifi1 = { E528H_STREAM_SINK_WIFI, 1U };
    const e528h_dap_session_t sle1 = { E528H_STREAM_SINK_SLE, 1U };
    const e528h_dap_session_t uart1 = { E528H_STREAM_SINK_UART, 1U };

    e528h_arb_decision_t dec;
    TEST_CHECK(e528h_arbiter_request(&arb, wifi1, E528H_ARB_REQ_STREAM, false, &dec) == E528H_ARB_GRANTED);

    /* SLE begins takeover of Wi-Fi stream. */
    e528h_arb_decision_t sle_dec;
    TEST_CHECK(e528h_arbiter_request(&arb, sle1, E528H_ARB_REQ_DAP, true, &sle_dec) == E528H_ARB_NEED_STOP_STREAM);
    TEST_CHECK(sle_dec.takeover_token != 0U);
    TEST_CHECK(e528h_dap_same_session(sle_dec.stop_victim, wifi1));

    /* Another Wi-Fi request during SLE takeover is denied as busy. */
    TEST_CHECK(e528h_arbiter_request(&arb, wifi1, E528H_ARB_REQ_DAP, true, &dec) == E528H_ARB_DENY_BUSY);

    /* UART (higher priority than SLE) supersedes SLE's pending takeover (FW-H8). */
    e528h_arb_decision_t uart_dec;
    TEST_CHECK(e528h_arbiter_request(&arb, uart1, E528H_ARB_REQ_DAP, true, &uart_dec) == E528H_ARB_NEED_STOP_STREAM);
    TEST_CHECK(uart_dec.takeover_token > sle_dec.takeover_token);
    TEST_CHECK(e528h_dap_same_session(uart_dec.stop_victim, wifi1));

    e528h_arbiter_snapshot_t snap;
    e528h_arbiter_snapshot(&arb, &snap);
    TEST_CHECK(snap.takeover_pending && e528h_dap_same_session(snap.takeover_requester, uart1));

    /* Victim Wi-Fi stream stops and releases port. */
    e528h_arb_effects_t rel_fx;
    TEST_CHECK(e528h_arbiter_release_stream(&arb, wifi1, false, true, false, &rel_fx));

    /* Superseded SLE commit is rejected and does NOT disturb UART's pending token. */
    TEST_CHECK(e528h_arbiter_commit(&arb, sle1, sle_dec.takeover_token, E528H_ARB_REQ_DAP, &dec) ==
               E528H_ARB_DENY_SUPERSEDED);

    /* UART commit succeeds and takes ownership. */
    TEST_CHECK(e528h_arbiter_commit(&arb, uart1, uart_dec.takeover_token, E528H_ARB_REQ_DAP, &dec) ==
               E528H_ARB_GRANTED);
    TEST_CHECK(e528h_arbiter_is_owner(&arb, uart1));
    TEST_CHECK(dec.effects.wired_owner_changed && dec.effects.wired_owner_active);
}

static void test_fw_h8_supersede_after_stream_released_before_commit(void)
{
    fake_sessions_t fs;
    init_fake_sessions(&fs);
    e528h_arbiter_t arb;
    e528h_arbiter_init(&arb, fake_is_current, &fs);

    const e528h_dap_session_t wifi1 = { E528H_STREAM_SINK_WIFI, 1U };
    const e528h_dap_session_t sle1 = { E528H_STREAM_SINK_SLE, 1U };
    const e528h_dap_session_t uart1 = { E528H_STREAM_SINK_UART, 1U };

    e528h_arb_decision_t dec;
    TEST_CHECK(e528h_arbiter_request(&arb, wifi1, E528H_ARB_REQ_STREAM, false, &dec) == E528H_ARB_GRANTED);

    e528h_arb_decision_t sle_dec;
    TEST_CHECK(e528h_arbiter_request(&arb, sle1, E528H_ARB_REQ_DAP, true, &sle_dec) == E528H_ARB_NEED_STOP_STREAM);

    /* Stream finishes releasing port before SLE calls commit. */
    TEST_CHECK(e528h_arbiter_release_stream(&arb, wifi1, false, true, false, NULL));

    /* UART arrives in the window before SLE commits and wins immediately. */
    TEST_CHECK(e528h_arbiter_request(&arb, uart1, E528H_ARB_REQ_DAP, true, &dec) == E528H_ARB_GRANTED);
    TEST_CHECK(e528h_arbiter_is_owner(&arb, uart1));

    /* Late SLE commit is cleanly rejected. */
    TEST_CHECK(e528h_arbiter_commit(&arb, sle1, sle_dec.takeover_token, E528H_ARB_REQ_DAP, &dec) ==
               E528H_ARB_DENY_SUPERSEDED);
    TEST_CHECK(e528h_arbiter_is_owner(&arb, uart1));
}

static void test_monotonic_token_and_disconnect_mid_takeover(void)
{
    fake_sessions_t fs;
    init_fake_sessions(&fs);
    e528h_arbiter_t arb;
    e528h_arbiter_init(&arb, fake_is_current, &fs);

    const e528h_dap_session_t wifi1 = { E528H_STREAM_SINK_WIFI, 1U };
    const e528h_dap_session_t sle1 = { E528H_STREAM_SINK_SLE, 1U };

    e528h_arb_decision_t dec1;
    TEST_CHECK(e528h_arbiter_request(&arb, wifi1, E528H_ARB_REQ_STREAM, false, &dec1) == E528H_ARB_GRANTED);
    TEST_CHECK(e528h_arbiter_request(&arb, sle1, E528H_ARB_REQ_DAP, true, &dec1) == E528H_ARB_NEED_STOP_STREAM);

    /* Same session cancels token 1 and retries -> gets strictly greater token 2. */
    e528h_arbiter_cancel(&arb, dec1.takeover_token);
    e528h_arb_decision_t dec2;
    TEST_CHECK(e528h_arbiter_request(&arb, sle1, E528H_ARB_REQ_DAP, true, &dec2) == E528H_ARB_NEED_STOP_STREAM);
    TEST_CHECK(dec2.takeover_token > dec1.takeover_token);

    /* Stale commit with token 1 cannot hijack token 2. */
    TEST_CHECK(e528h_arbiter_commit(&arb, sle1, dec1.takeover_token, E528H_ARB_REQ_DAP, NULL) ==
               E528H_ARB_DENY_SUPERSEDED);

    /* SLE/1 disconnects mid-takeover: commit sees DENY_STALE and clears takeover cleanly. */
    TEST_CHECK(e528h_arbiter_release_stream(&arb, wifi1, false, true, false, NULL));
    fs.current_gen[E528H_STREAM_SINK_SLE] = 2U;
    TEST_CHECK(e528h_arbiter_commit(&arb, sle1, dec2.takeover_token, E528H_ARB_REQ_DAP, NULL) == E528H_ARB_DENY_STALE);

    e528h_arbiter_snapshot_t snap;
    e528h_arbiter_snapshot(&arb, &snap);
    TEST_CHECK(!snap.takeover_pending && snap.owner.sink == E528H_DAP_NONE);

    /* Dead takeover also auto-expires if requester disconnects before commit is ever called. */
    const e528h_dap_session_t wifi2 = { E528H_STREAM_SINK_WIFI, 2U };
    const e528h_dap_session_t sle2 = { E528H_STREAM_SINK_SLE, 2U };
    fs.current_gen[E528H_STREAM_SINK_WIFI] = 2U;
    TEST_CHECK(e528h_arbiter_request(&arb, wifi2, E528H_ARB_REQ_STREAM, false, NULL) == E528H_ARB_GRANTED);
    TEST_CHECK(e528h_arbiter_request(&arb, sle2, E528H_ARB_REQ_DAP, true, &dec2) == E528H_ARB_NEED_STOP_STREAM);
    TEST_CHECK(e528h_arbiter_release_stream(&arb, wifi2, false, true, false, NULL));
    fs.valid[E528H_STREAM_SINK_SLE] = false; /* SLE/2 vanished without calling commit/cancel. */
    TEST_CHECK(e528h_arbiter_request(&arb, wifi2, E528H_ARB_REQ_DAP, true, NULL) == E528H_ARB_GRANTED);
    TEST_CHECK(e528h_arbiter_is_owner(&arb, wifi2));
}

static void test_fw_m21_stream_start_fail_and_keep_connected(void)
{
    fake_sessions_t fs;
    init_fake_sessions(&fs);
    e528h_arbiter_t arb;
    e528h_arbiter_init(&arb, fake_is_current, &fs);

    const e528h_dap_session_t uart1 = { E528H_STREAM_SINK_UART, 1U };
    const e528h_dap_session_t sle1 = { E528H_STREAM_SINK_SLE, 1U };

    /* 1) UART/1 owns port via DAP_Connect, then STREAM_START fails -> preserves DAP_Connect ownership (FW-M21). */
    TEST_CHECK(e528h_arbiter_request(&arb, uart1, E528H_ARB_REQ_DAP, true, NULL) == E528H_ARB_GRANTED);
    TEST_CHECK(e528h_arbiter_request(&arb, uart1, E528H_ARB_REQ_STREAM, false, NULL) == E528H_ARB_GRANTED);
    e528h_arb_effects_t fx;
    TEST_CHECK(e528h_arbiter_release_stream(&arb, uart1, false, false, true, &fx));
    TEST_CHECK(!fx.need_dap_setup);
    TEST_CHECK(!fx.wired_owner_changed);
    TEST_CHECK(e528h_arbiter_is_owner(&arb, uart1));

    /* Normal stream stop WITH keep_connected retains ownership while session is current. */
    TEST_CHECK(e528h_arbiter_request(&arb, uart1, E528H_ARB_REQ_STREAM, false, NULL) == E528H_ARB_GRANTED);
    TEST_CHECK(e528h_arbiter_release_stream(&arb, uart1, true, false, false, &fx));
    TEST_CHECK(!fx.need_dap_setup);
    TEST_CHECK(e528h_arbiter_is_owner(&arb, uart1));

    /* KEEP_CONNECTED ignored if session is no longer current at stop time. */
    TEST_CHECK(e528h_arbiter_request(&arb, uart1, E528H_ARB_REQ_STREAM, false, NULL) == E528H_ARB_GRANTED);
    fs.current_gen[E528H_STREAM_SINK_UART] = 2U;
    TEST_CHECK(e528h_arbiter_release_stream(&arb, uart1, true, false, false, &fx));
    TEST_CHECK(fx.need_dap_setup);
    TEST_CHECK(fx.wired_owner_changed && !fx.wired_owner_active);
    TEST_CHECK(!e528h_arbiter_is_owner(&arb, uart1));

    /* 2) SLE/1 did NOT own port before STREAM_START -> failed start releases port cleanly. */
    TEST_CHECK(e528h_arbiter_request(&arb, sle1, E528H_ARB_REQ_STREAM, false, NULL) == E528H_ARB_GRANTED);
    TEST_CHECK(e528h_arbiter_release_stream(&arb, sle1, false, false, true, &fx));
    TEST_CHECK(fx.need_dap_setup);
    TEST_CHECK(!e528h_arbiter_is_owner(&arb, sle1));

    /* 3) Aborted stream ignores KEEP_CONNECTED and marks session preempted. */
    TEST_CHECK(e528h_arbiter_request(&arb, sle1, E528H_ARB_REQ_STREAM, false, NULL) == E528H_ARB_GRANTED);
    TEST_CHECK(e528h_arbiter_release_stream(&arb, sle1, true, true, false, &fx));
    TEST_CHECK(fx.need_dap_setup);
    TEST_CHECK(e528h_arbiter_request(&arb, sle1, E528H_ARB_REQ_DAP, false, NULL) == E528H_ARB_DENY_PREEMPTED);
}

static void test_transfer_abort_scoping(void)
{
    e528h_arbiter_t arb;
    e528h_arbiter_init(&arb, NULL, NULL);

    const e528h_dap_session_t uart1 = { E528H_STREAM_SINK_UART, 1U };
    const e528h_dap_session_t uart2 = { E528H_STREAM_SINK_UART, 2U };
    const e528h_dap_session_t sle1 = { E528H_STREAM_SINK_SLE, 1U };

    e528h_arbiter_begin_transfer(&arb, uart1);
    TEST_CHECK(e528h_arbiter_should_abort_transfer(&arb, uart1));
    TEST_CHECK(!e528h_arbiter_should_abort_transfer(&arb, uart2));
    TEST_CHECK(!e528h_arbiter_should_abort_transfer(&arb, sle1));
    e528h_arbiter_end_transfer(&arb);
    TEST_CHECK(!e528h_arbiter_should_abort_transfer(&arb, uart1));
}

static void test_direct_uart_stream_retains_pause(void)
{
    e528h_arbiter_t arb;
    e528h_arb_decision_t dec;
    e528h_arb_effects_t fx;
    const e528h_dap_session_t uart = { E528H_STREAM_SINK_UART, 9U };
    e528h_arbiter_init(&arb, NULL, NULL);
    TEST_CHECK(e528h_arbiter_request(&arb, uart, E528H_ARB_REQ_STREAM, false, &dec) == E528H_ARB_GRANTED);
    TEST_CHECK(dec.effects.wired_owner_changed && dec.effects.wired_owner_active);
    TEST_CHECK(e528h_arbiter_release_stream(&arb, uart, true, false, false, &fx));
    TEST_CHECK(!fx.wired_owner_changed && arb.owner.sink == E528H_STREAM_SINK_UART);
    TEST_CHECK(e528h_arbiter_release(&arb, uart, &fx));
    TEST_CHECK(fx.wired_owner_changed && !fx.wired_owner_active);
}

static void test_mode_change_exclusion(void)
{
    e528h_arbiter_t arb;
    e528h_arbiter_init(&arb, NULL, NULL);
    TEST_CHECK(!e528h_arbiter_mode_busy(&arb));
    arb.owner.sink = E528H_STREAM_SINK_WIFI;
    TEST_CHECK(e528h_arbiter_mode_busy(&arb));
    arb.owner.sink = E528H_DAP_NONE;
    arb.active_transfer.sink = E528H_STREAM_SINK_UART;
    TEST_CHECK(e528h_arbiter_mode_busy(&arb));
    arb.active_transfer.sink = E528H_DAP_NONE;
    arb.takeover.active = true;
    TEST_CHECK(e528h_arbiter_mode_busy(&arb));
    arb.takeover.active = false;
    arb.stream_owns_port = true;
    TEST_CHECK(e528h_arbiter_mode_busy(&arb));
}

int main(void)
{
    test_mode_change_exclusion();
    test_direct_uart_stream_retains_pause();
    test_priority_preemption_and_stale_release();
    test_fw_h8_takeover_supersede_while_stream_active();
    test_fw_h8_supersede_after_stream_released_before_commit();
    test_monotonic_token_and_disconnect_mid_takeover();
    test_fw_m21_stream_start_fail_and_keep_connected();
    test_transfer_abort_scoping();
    (void)printf("test_arbiter: PASS\n");
    return 0;
}
