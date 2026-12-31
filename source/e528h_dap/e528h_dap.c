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
#include "services/boot_button.h"
#include "transport/uart_bridge.h"
#include "DAP.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "watchdog.h"

#define DAP_BG_POLL_MS 16U
#define DAP_BG_SLE_INIT_DELAY_US 1000000ULL
#define DAP_BG_SLE_WATCHDOG_US 50000ULL
#define DAP_BOOT_BTN_CONFIRM_LED_MS 500U

extern void hal_reboot_chip(void);

static osal_mutex g_dap_mutex;
static bool g_dap_mutex_ready;
static osal_mutex g_mode_mutex;
static bool g_mode_mutex_ready;
static volatile bool g_mode_changing;
static volatile e528h_mode_t g_board_mode = E528H_MODE_DEFAULT;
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
    e528h_uart_bridge_wake();
}

void e528h_dap_release_all(void)
{
    if (!g_dap_mutex_ready) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    DAP_TransferAbort = 1U;
    osal_irq_restore(irq);
    (void)osal_mutex_lock(&g_dap_mutex);
    e528h_arbiter_init(&g_arbiter, arbiter_session_current_cb, NULL);
    DAP_Setup();
    publish_arbiter_snapshot_locked();
    osal_mutex_unlock(&g_dap_mutex);
    e528h_dap_led_clear_activity(E528H_STREAM_SINK_UART);
    e528h_dap_led_clear_activity(E528H_STREAM_SINK_SLE);
    e528h_dap_led_clear_activity(E528H_STREAM_SINK_WIFI);
    e528h_dap_led_clear_error();
    e528h_uart_bridge_wake();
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
            return e528h_dap_sle_peer_session_is_current(session.generation);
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
    if (g_mode_changing) {
        osal_mutex_unlock(&g_dap_mutex);
        return false;
    }
    e528h_arb_status_t st = e528h_arbiter_request(&g_arbiter, session, E528H_ARB_REQ_STREAM, false, &dec);
    if (st == E528H_ARB_NEED_STOP_STREAM) {
        e528h_arbiter_cancel(&g_arbiter, dec.takeover_token);
        st = E528H_ARB_DENY_BUSY;
    } else if (st == E528H_ARB_GRANTED) {
        apply_arbiter_effects_locked(&dec.effects);
    }
    publish_arbiter_snapshot_locked();
    osal_mutex_unlock(&g_dap_mutex);
    if (st == E528H_ARB_GRANTED) {
        e528h_uart_bridge_wake();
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
    e528h_uart_bridge_wake();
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
    if (g_mode_changing || !e528h_dap_session_is_current(session)) {
        osal_mutex_unlock(&g_dap_mutex);
        return 1U;
    }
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

    e528h_arb_decision_t dec;
    e528h_arb_status_t st =
        e528h_arbiter_request(&g_arbiter, session, E528H_ARB_REQ_DAP, command == ID_DAP_Connect, &dec);
    if (st == E528H_ARB_NEED_STOP_STREAM) {
        publish_arbiter_snapshot_locked();
        osal_mutex_unlock(&g_dap_mutex);
        (void)e528h_dap_stream_force_stop(dec.stop_victim);
        (void)osal_mutex_lock(&g_dap_mutex);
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
            osal_mutex_unlock(&g_dap_mutex);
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
        response[0] = ID_DAP_Connect;
        response[1] = DAP_PORT_DISABLED;
        response_size = 2U;
    }

    publish_arbiter_snapshot_locked();
    osal_mutex_unlock(&g_dap_mutex);
    if (command == ID_DAP_Connect || command == ID_DAP_Disconnect) {
        e528h_uart_bridge_wake();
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

e528h_mode_t e528h_dap_mode(void)
{
    return g_board_mode;
}

bool e528h_dap_mode_changing(void)
{
    return g_mode_changing;
}

void e528h_dap_end_mode_change(void)
{
    (void)osal_mutex_lock(&g_dap_mutex);
    g_mode_changing = false;
    osal_mutex_unlock(&g_dap_mutex);
    osal_mutex_unlock(&g_mode_mutex);
    e528h_uart_bridge_wake();
}

bool e528h_dap_begin_mode_change(void)
{
    if (!g_mode_mutex_ready || !g_dap_mutex_ready || !osal_mutex_trylock(&g_mode_mutex)) {
        return false;
    }
    if (!osal_mutex_trylock(&g_dap_mutex)) {
        osal_mutex_unlock(&g_mode_mutex);
        return false;
    }
    bool busy = g_mode_changing || e528h_arbiter_mode_busy(&g_arbiter);
    if (!busy) {
        g_mode_changing = true;
    }
    osal_mutex_unlock(&g_dap_mutex);
    if (busy) {
        osal_mutex_unlock(&g_mode_mutex);
        return false;
    }
    /* START takes stream_ctrl before dap. Never wait for stream_ctrl while holding dap. */
    if (e528h_dap_stream_busy() || e528h_dap_bin_mode_busy()) {
        e528h_dap_end_mode_change();
        return false;
    }
    return true;
}

bool e528h_dap_apply_reserved_mode(e528h_mode_t mode, bool persist)
{
    if (!g_mode_changing || !e528h_mode_is_valid((uint8_t)mode)) {
        return false;
    }
    mode = e528h_mode_normalize((uint8_t)mode);
    if (mode == E528H_MODE_WIFI && persist) {
        bool wifi_saved = false;
        e528h_dap_wifi_get_snapshot(NULL, NULL, &wifi_saved, NULL, NULL, 0U);
        if (!wifi_saved) {
            return false;
        }
    }
    if (persist && !e528h_dap_sle_save_nv_mode(mode)) {
        return false;
    }
    g_board_mode = mode;

    /* Shut down inactive wireless stacks BEFORE enabling the target mode's stack. */
    if (mode != E528H_MODE_SLE) {
        (void)e528h_dap_sle_set_enabled(false);
    }
    if (mode != E528H_MODE_WIFI) {
        e528h_dap_wifi_set_enabled(false);
    }
    if (mode == E528H_MODE_SLE) {
        (void)e528h_dap_sle_set_enabled(true);
    } else if (mode == E528H_MODE_WIFI) {
        e528h_dap_wifi_set_enabled(true);
    }

    return true;
}

bool e528h_dap_apply_mode(e528h_mode_t mode, bool persist)
{
    if (!e528h_dap_begin_mode_change()) {
        return false;
    }
    bool ok = e528h_dap_apply_reserved_mode(mode, persist);
    e528h_dap_end_mode_change();
    return ok;
}

void e528h_dap_enter_mode_from_button(e528h_mode_t target_mode)
{
    if (!g_mode_mutex_ready || !g_dap_mutex_ready) {
        return;
    }
    target_mode = e528h_mode_normalize((uint8_t)target_mode);
    if (target_mode == E528H_MODE_WIFI) {
        bool wifi_saved = false;
        e528h_dap_wifi_get_snapshot(NULL, NULL, &wifi_saved, NULL, NULL, 0U);
        if (!wifi_saved) {
            e528h_dap_led_note_error();
            return;
        }
    }
    /* Physical BOOT button gestures force-stop active sessions before switching modes. */
    (void)osal_mutex_lock(&g_mode_mutex);
    (void)osal_mutex_lock(&g_dap_mutex);
    g_mode_changing = true;
    osal_mutex_unlock(&g_dap_mutex);
    e528h_dap_bin_force_exit();
    e528h_dap_stream_force_stop_all();
    e528h_dap_release_all();
    bool ok = e528h_dap_apply_reserved_mode(target_mode, true);
    e528h_dap_end_mode_change();
    if (ok) {
        e528h_dap_led_identify(DAP_BOOT_BTN_CONFIRM_LED_MS);
    } else {
        e528h_dap_led_note_error();
    }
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
    e528h_dap_gpio_init_boot_button();
    uint64_t start_us = uapi_tcxo_get_us();
    e528h_boot_btn_t boot_btn;
    e528h_boot_btn_init(&boot_btn, e528h_dap_gpio_read_boot_button(), start_us);

    bool sle_init_done = false;
    bool sle_stack_ok = false;
    uint64_t last_sle_poll_us = 0ULL;
    for (;;) {
        /* Each sleep also leaves WS2812 DIN low for its reset interval. */
        osal_msleep(DAP_BG_POLL_MS);
        uint64_t now = uapi_tcxo_get_us();

        e528h_boot_btn_event_t btn_evt =
            e528h_boot_btn_poll(&boot_btn, e528h_dap_gpio_read_boot_button(), now);
        if (btn_evt == E528H_BOOT_BTN_EVT_LONG_PRESS) {
            e528h_dap_enter_mode_from_button(E528H_MODE_WIRED);
        } else if (btn_evt == E528H_BOOT_BTN_EVT_DOUBLE_CLICK) {
            e528h_dap_enter_mode_from_button(E528H_MODE_SLE);
        } else if (btn_evt == E528H_BOOT_BTN_EVT_TRIPLE_CLICK) {
            e528h_dap_enter_mode_from_button(E528H_MODE_WIFI);
        }
        if (led_ready) {
            e528h_dap_led_poll();
        }
        if (!sle_init_done) {
            /* The SDK initializes BTC and Wi-Fi/lwIP after application entry callbacks. */
            if (now >= start_us && (now - start_us) >= DAP_BG_SLE_INIT_DELAY_US) {
                sle_init_done = true;
                sle_stack_ok = e528h_dap_sle_enable_step();
                last_sle_poll_us = uapi_tcxo_get_us();
            }
        } else if (sle_stack_ok && now >= last_sle_poll_us && (now - last_sle_poll_us) >= DAP_BG_SLE_WATCHDOG_US) {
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
    if (osal_mutex_init(&g_mode_mutex) == OSAL_SUCCESS) {
        g_mode_mutex_ready = true;
    }
    DAP_Setup();
    e528h_dap_sle_start();
    e528h_nv_config_t nv_cfg;
    if (e528h_dap_sle_load_nv_config(&nv_cfg) && e528h_mode_is_valid(nv_cfg.mode)) {
        g_board_mode = e528h_mode_normalize(nv_cfg.mode);
    } else {
        g_board_mode = E528H_MODE_DEFAULT;
    }
    if (g_dap_mutex_ready) {
        e528h_dap_wifi_start();
    }
    if (g_board_mode == E528H_MODE_WIFI) {
        bool wifi_saved = false;
        e528h_dap_wifi_get_snapshot(NULL, NULL, &wifi_saved, NULL, NULL, 0U);
        if (!wifi_saved) {
            g_board_mode = E528H_MODE_DEFAULT;
            (void)e528h_dap_sle_save_nv_mode(E528H_MODE_DEFAULT);
        }
    }
    (void)e528h_dap_sle_set_enabled(g_board_mode == E528H_MODE_SLE);
    e528h_dap_wifi_set_enabled(g_board_mode == E528H_MODE_WIFI);

    e528h_dap_stream_start_tasks();
    e528h_uart_bridge_init();
    e528h_dap_bin_start();
    e528h_dap_at_start();
    start_bg_task();
}

app_run(e528h_dap_entry);
