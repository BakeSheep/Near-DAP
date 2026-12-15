/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <string.h>
#include "app_init.h"
#include "core/arbiter.h"
#include "e528h_dap_transport.h"
#include "protocol/dap_at.h"
#include "protocol/dap_validate.h"
#include "DAP.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "watchdog.h"

#define DAP_BG_POLL_MS 16U
#define DAP_BG_SLE_INIT_DELAY_US 1000000ULL
#define DAP_BG_SLE_WATCHDOG_US 50000ULL

extern void hal_reboot_chip(void);

static osal_mutex g_dap_mutex;
static bool g_dap_mutex_ready;
static e528h_arbiter_t g_arbiter;
static e528h_arbiter_snapshot_t g_arbiter_snap = {
    .owner = { .sink = E528H_DAP_NONE, .generation = 0U },
    .stream_owns_port = false,
    .takeover_pending = false,
    .takeover_requester = { .sink = E528H_DAP_NONE, .generation = 0U },
    .active_transfer = { .sink = E528H_DAP_NONE, .generation = 0U },
};

static bool arbiter_session_current_cb(e528h_dap_session_t session, void *ctx)
{
    (void)ctx;
    return e528h_dap_session_is_current(session);
}

static void publish_arbiter_snapshot_locked(void)
{
    e528h_arbiter_snapshot_t snap;
    e528h_arbiter_snapshot(&g_arbiter, &snap);
    unsigned int irq = osal_irq_lock();
    g_arbiter_snap = snap;
    osal_irq_restore(irq);
}

static void apply_arbiter_effects_locked(const e528h_arb_effects_t *fx)
{
    if (fx == NULL) {
        return;
    }
    if (fx->cleared_led_sink != E528H_DAP_NONE) {
        e528h_dap_led_clear_activity(fx->cleared_led_sink);
    }
    if (fx->need_dap_setup) {
        DAP_Setup();
    }
}

void e528h_dap_abort_transfer(e528h_dap_session_t session)
{
    unsigned int irq = osal_irq_lock();
    if (e528h_arbiter_should_abort_transfer(&g_arbiter, session)) {
        DAP_TransferAbort = 1U;
    }
    osal_irq_restore(irq);
}

void e528h_dap_release_session(e528h_dap_session_t session)
{
    if (!g_dap_mutex_ready) {
        return;
    }
    e528h_arb_effects_t fx;
    (void)osal_mutex_lock(&g_dap_mutex);
    (void)e528h_arbiter_release(&g_arbiter, session, &fx);
    apply_arbiter_effects_locked(&fx);
    publish_arbiter_snapshot_locked();
    osal_mutex_unlock(&g_dap_mutex);
    if (fx.wired_owner_changed) {
        e528h_dap_sle_set_wired_dap_busy(fx.wired_owner_active);
    }
}

void e528h_dap_get_arbiter_snapshot(e528h_arbiter_snapshot_t *snap_out)
{
    if (snap_out == NULL) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    *snap_out = g_arbiter_snap;
    osal_irq_restore(irq);
}

e528h_stream_sink_t e528h_dap_port_owner(void)
{
    e528h_arbiter_snapshot_t snap;
    e528h_dap_get_arbiter_snapshot(&snap);
    return snap.owner.sink;
}

bool e528h_dap_session_is_current(e528h_dap_session_t session)
{
    switch (session.sink) {
        case E528H_STREAM_SINK_UART:
            return e528h_dap_bin_wired_session_is_current(session.generation);
        case E528H_STREAM_SINK_SLE:
            return e528h_dap_sle_target_session_is_current(session.generation);
        case E528H_STREAM_SINK_WIFI:
            return e528h_dap_wifi_session_is_current(session.generation);
        default:
            return false;
    }
}

bool e528h_dap_acquire_port_for_stream(e528h_dap_session_t session)
{
    if (!g_dap_mutex_ready) {
        return false;
    }
    e528h_arb_decision_t dec;
    (void)osal_mutex_lock(&g_dap_mutex);
    e528h_arb_status_t st = e528h_arbiter_request(&g_arbiter, session, E528H_ARB_REQ_STREAM, false, &dec);
    if (st == E528H_ARB_NEED_STOP_STREAM) {
        /* Stream callers already stopped lower-priority streams under g_stream_ctrl_mutex; cancel if still active. */
        e528h_arbiter_cancel(&g_arbiter, dec.takeover_token);
        st = E528H_ARB_DENY_BUSY;
    } else if (st == E528H_ARB_GRANTED) {
        apply_arbiter_effects_locked(&dec.effects);
    }
    publish_arbiter_snapshot_locked();
    osal_mutex_unlock(&g_dap_mutex);
    if (st == E528H_ARB_GRANTED && dec.effects.wired_owner_changed) {
        e528h_dap_sle_set_wired_dap_busy(dec.effects.wired_owner_active);
    }
    return st == E528H_ARB_GRANTED;
}

static void release_port_for_stream_internal(e528h_dap_session_t session, bool keep_connected, bool aborted,
                                             bool start_failed)
{
    if (!g_dap_mutex_ready) {
        return;
    }
    e528h_arb_effects_t fx;
    (void)osal_mutex_lock(&g_dap_mutex);
    (void)e528h_arbiter_release_stream(&g_arbiter, session, keep_connected, aborted, start_failed, &fx);
    apply_arbiter_effects_locked(&fx);
    publish_arbiter_snapshot_locked();
    osal_mutex_unlock(&g_dap_mutex);
    if (fx.wired_owner_changed) {
        e528h_dap_sle_set_wired_dap_busy(fx.wired_owner_active);
    }
}

void e528h_dap_release_port_for_stream(e528h_dap_session_t session, bool keep_connected, bool aborted)
{
    release_port_for_stream_internal(session, keep_connected, aborted, false);
}

void e528h_dap_abort_stream_start(e528h_dap_session_t session)
{
    release_port_for_stream_internal(session, false, false, true);
}

static uint16_t e528h_dap_execute_internal(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE],
                                           size_t max_rsp_capacity, e528h_dap_session_t session, bool native)
{
    (void)native;
    response[0] = ID_DAP_Invalid;
    if (size == 1U && packet[0] == ID_DAP_TransferAbort) {
        e528h_dap_abort_transfer(session);
        return 0U;
    }
    e528h_dap_validate_info_t info;
    if (!g_dap_mutex_ready || !e528h_dap_validate_and_sanitize(packet, size, max_rsp_capacity, &info) ||
        !e528h_dap_session_is_current(session)) {
        return 1U;
    }
    bool abortable = info.abortable;
    (void)osal_mutex_lock(&g_dap_mutex);
    uint16_t response_size = 1U;
    uint8_t command = packet[0];
    if (command == ID_DAP_Info || command == ID_DAP_HostStatus) {
        response_size = (uint16_t)DAP_ProcessCommand(packet, response);
        osal_mutex_unlock(&g_dap_mutex);
        return response_size;
    }
    if (command == ID_DAP_Disconnect && !e528h_arbiter_is_owner(&g_arbiter, session)) {
        response[0] = command;
        response[1] = DAP_OK;
        osal_mutex_unlock(&g_dap_mutex);
        return 2U;
    }
    if (command == ID_DAP_Connect && packet[1] != DAP_PORT_AUTODETECT && packet[1] != DAP_PORT_SWD) {
        response[0] = command;
        response[1] = DAP_PORT_DISABLED;
        osal_mutex_unlock(&g_dap_mutex);
        return 2U;
    }

    bool wired_owner_before = (g_arbiter.owner.sink == E528H_STREAM_SINK_UART);
    e528h_arb_decision_t dec;
    e528h_arb_status_t st =
        e528h_arbiter_request(&g_arbiter, session, E528H_ARB_REQ_DAP, command == ID_DAP_Connect, &dec);
    if (st == E528H_ARB_NEED_STOP_STREAM) {
        publish_arbiter_snapshot_locked();
        /* Stopping a stream takes g_stream_ctrl_mutex and releases the port; drop arbiter lock first. */
        osal_mutex_unlock(&g_dap_mutex);
        (void)e528h_dap_stream_force_stop(dec.stop_victim);
        (void)osal_mutex_lock(&g_dap_mutex);
        wired_owner_before = (g_arbiter.owner.sink == E528H_STREAM_SINK_UART);
        st = e528h_arbiter_commit(&g_arbiter, session, dec.takeover_token, E528H_ARB_REQ_DAP, &dec);
    }

    if (st == E528H_ARB_GRANTED) {
        apply_arbiter_effects_locked(&dec.effects);
        unsigned int irq = osal_irq_lock();
        if (!e528h_dap_session_is_current(session)) {
            osal_irq_restore(irq);
            e528h_arb_effects_t rel_fx;
            (void)e528h_arbiter_release(&g_arbiter, session, &rel_fx);
            apply_arbiter_effects_locked(&rel_fx);
            publish_arbiter_snapshot_locked();
            bool wired_owner_after = (g_arbiter.owner.sink == E528H_STREAM_SINK_UART);
            osal_mutex_unlock(&g_dap_mutex);
            if (wired_owner_before != wired_owner_after) {
                e528h_dap_sle_set_wired_dap_busy(wired_owner_after);
            }
            return response_size;
        }
        DAP_TransferAbort = 0U;
        if (abortable) {
            e528h_arbiter_begin_transfer(&g_arbiter, session);
        }
        osal_irq_restore(irq);
        publish_arbiter_snapshot_locked();

        if (command != ID_DAP_Disconnect) {
            e528h_dap_led_note_command(session.sink, command);
        }
        response_size = (uint16_t)DAP_ExecuteCommand(packet, response);
        bool aborted = (DAP_TransferAbort != 0U);
        if (!aborted) {
            e528h_dap_led_note_dap_result(command, response, response_size);
        }

        irq = osal_irq_lock();
        e528h_arbiter_end_transfer(&g_arbiter);
        osal_irq_restore(irq);

        if (command == ID_DAP_Disconnect) {
            e528h_arb_effects_t rel_fx;
            (void)e528h_arbiter_release(&g_arbiter, session, &rel_fx);
            apply_arbiter_effects_locked(&rel_fx);
        } else if (command == ID_DAP_Connect && response[1] == DAP_PORT_SWD) {
            e528h_arbiter_clear_preempted(&g_arbiter, session);
        }
    } else if (command == ID_DAP_Connect && st != E528H_ARB_DENY_STALE) {
        /* Report busy port as DAP_PORT_DISABLED per CMSIS-DAP spec instead of ID_DAP_Invalid. */
        response[0] = ID_DAP_Connect;
        response[1] = DAP_PORT_DISABLED;
        response_size = 2U;
    }

    publish_arbiter_snapshot_locked();
    bool wired_owner_after = (g_arbiter.owner.sink == E528H_STREAM_SINK_UART);
    osal_mutex_unlock(&g_dap_mutex);
    if (wired_owner_before != wired_owner_after) {
        e528h_dap_sle_set_wired_dap_busy(wired_owner_after);
    }
    return response_size;
}

uint16_t e528h_dap_execute_capped(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE],
                                 size_t max_rsp_capacity, e528h_dap_session_t session, bool native)
{
    return e528h_dap_execute_internal(packet, size, response, max_rsp_capacity, session, native);
}

uint16_t e528h_dap_execute(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE],
                          e528h_dap_session_t session, bool native)
{
    return e528h_dap_execute_internal(packet, size, response, DAP_PACKET_SIZE, session, native);
}

uint8_t e528h_dap_get_serial_string(char *str)
{
    if (str == NULL) {
        return 0U;
    }
    e528h_sle_status_t status;
    e528h_dap_sle_get_status(&status);
    bool nonzero = false;
    for (size_t i = 0; i < sizeof(status.local_addr); i++) {
        if (status.local_addr[i] != 0U) {
            nonzero = true;
            break;
        }
    }
    if (!nonzero) {
        return 0U;
    }
    static const char prefix[] = "NEARDAP-";
    (void)memcpy(str, prefix, sizeof(prefix) - 1U);
    e528h_format_hex_upper(status.local_addr, sizeof(status.local_addr), str + (sizeof(prefix) - 1U));
    return (uint8_t)(sizeof(prefix) - 1U + 2U * sizeof(status.local_addr) + 1U);
}

void e528h_dap_reboot_now(void)
{
    (void)uapi_watchdog_disable();
    osal_msleep(10U);
    hal_reboot_chip();
}

static int dap_bg_task(void *arg)
{
    (void)arg;
    bool led_ready = e528h_dap_led_init();
    uint64_t start_us = uapi_tcxo_get_us();
    bool sle_init_done = false;
    bool sle_enabled = false;
    uint64_t last_sle_poll_us = 0ULL;
    for (;;) {
        /* Each sleep also leaves WS2812 DIN low for its reset interval. */
        osal_msleep(DAP_BG_POLL_MS);
        if (led_ready) {
            e528h_dap_led_poll();
        }
        uint64_t now = uapi_tcxo_get_us();
        if (!sle_init_done) {
            /* The SDK initializes BTC and Wi-Fi/lwIP after application entry callbacks. */
            if (now >= start_us && (now - start_us) >= DAP_BG_SLE_INIT_DELAY_US) {
                sle_init_done = true;
                sle_enabled = e528h_dap_sle_enable_step();
                last_sle_poll_us = uapi_tcxo_get_us();
            }
        } else if (sle_enabled && now >= last_sle_poll_us && (now - last_sle_poll_us) >= DAP_BG_SLE_WATCHDOG_US) {
            last_sle_poll_us = now;
            e528h_dap_sle_watchdog_poll();
        }
    }
    return 0;
}

static void start_bg_task(void)
{
    osal_kthread_lock();
    osal_task *task = osal_kthread_create(dap_bg_task, NULL, "E528hDapBg", 0x2000U);
    if (task != NULL) {
        osal_kthread_set_priority(task, 24U);
        osal_kfree(task);
    }
    osal_kthread_unlock();
}

static void e528h_dap_entry(void)
{
    e528h_arbiter_init(&g_arbiter, arbiter_session_current_cb, NULL);
    publish_arbiter_snapshot_locked();
    if (osal_mutex_init(&g_dap_mutex) == OSAL_SUCCESS) {
        g_dap_mutex_ready = true;
    }
    DAP_Setup();
    if (g_dap_mutex_ready) {
        e528h_dap_wifi_start();
    }
    e528h_dap_stream_start_tasks();
    e528h_dap_bin_start();
    e528h_dap_at_start();
    e528h_dap_sle_start();
    start_bg_task();
}

app_run(e528h_dap_entry);
