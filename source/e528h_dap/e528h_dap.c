/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <string.h>
#include "app_init.h"
#include "e528h_dap_transport.h"
#include "protocol/dap_at.h"
#include "protocol/dap_validate.h"
#include "DAP.h"
#include "soc_osal.h"
#include "watchdog.h"

extern void hal_reboot_chip(void);

static osal_mutex g_dap_mutex;
static bool g_dap_mutex_ready;
static e528h_dap_session_t g_dap_owner = { .sink = E528H_DAP_NONE };
static e528h_dap_session_t g_preempted[] = {
    [E528H_STREAM_SINK_UART] = { .sink = E528H_DAP_NONE },
    [E528H_STREAM_SINK_SLE] = { .sink = E528H_DAP_NONE },
    [E528H_STREAM_SINK_WIFI] = { .sink = E528H_DAP_NONE },
};
static bool g_stream_owns_port;
static bool g_dap_takeover_pending;
static e528h_dap_session_t g_active_transfer = { .sink = E528H_DAP_NONE };

void e528h_dap_abort_transfer(e528h_dap_session_t session)
{
    unsigned int irq = osal_irq_lock();
    if (e528h_dap_same_session(session, g_active_transfer)) {
        DAP_TransferAbort = 1U;
    }
    osal_irq_restore(irq);
}

void e528h_dap_release_session(e528h_dap_session_t session)
{
    if (!g_dap_mutex_ready) {
        return;
    }
    bool released_wired = false;
    (void)osal_mutex_lock(&g_dap_mutex);
    if (!g_stream_owns_port && e528h_dap_same_session(session, g_dap_owner)) {
        released_wired = (g_dap_owner.sink == E528H_STREAM_SINK_UART);
        DAP_Setup();
        e528h_dap_led_clear_activity(session.sink);
        g_dap_owner.sink = E528H_DAP_NONE;
    }
    osal_mutex_unlock(&g_dap_mutex);
    if (released_wired) {
        e528h_dap_sle_set_wired_dap_busy(false);
    }
}

e528h_stream_sink_t e528h_dap_port_owner(void)
{
    unsigned int irq = osal_irq_lock();
    e528h_stream_sink_t owner = g_dap_owner.sink;
    osal_irq_restore(irq);
    return owner;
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

static void claim_port_locked(e528h_dap_session_t session)
{
    if (g_dap_owner.sink != E528H_DAP_NONE && !e528h_dap_same_session(session, g_dap_owner)) {
        g_preempted[g_dap_owner.sink] = g_dap_owner;
        e528h_dap_led_clear_activity(g_dap_owner.sink);
        DAP_Setup();
    }
    g_dap_owner = session;
}

bool e528h_dap_acquire_port_for_stream(e528h_dap_session_t session)
{
    if (!g_dap_mutex_ready) {
        return false;
    }
    (void)osal_mutex_lock(&g_dap_mutex);
    /* A client can start streaming on the SWD port it already opened with DAP_Connect. */
    bool available = e528h_dap_session_is_current(session) && !g_dap_takeover_pending && !g_stream_owns_port &&
                     (e528h_dap_same_session(session, g_dap_owner) ||
                      e528h_dap_higher_priority(session.sink, g_dap_owner.sink));
    if (available) {
        claim_port_locked(session);
        g_stream_owns_port = true;
    }
    osal_mutex_unlock(&g_dap_mutex);
    return available;
}

void e528h_dap_release_port_for_stream(e528h_dap_session_t session, bool keep_connected, bool aborted)
{
    bool released_wired = false;
    (void)osal_mutex_lock(&g_dap_mutex);
    if (g_stream_owns_port && e528h_dap_same_session(session, g_dap_owner)) {
        g_stream_owns_port = false;
        if (aborted) {
            g_preempted[session.sink] = session;
        }
        if (keep_connected) {
            g_preempted[session.sink].sink = E528H_DAP_NONE;
        } else {
            released_wired = (g_dap_owner.sink == E528H_STREAM_SINK_UART);
            DAP_Setup();
            g_dap_owner.sink = E528H_DAP_NONE;
        }
    }
    osal_mutex_unlock(&g_dap_mutex);
    if (released_wired) {
        e528h_dap_sle_set_wired_dap_busy(false);
    }
}

static uint16_t e528h_dap_execute_internal(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE],
                                           size_t max_rsp_capacity, e528h_dap_session_t session, bool native)
{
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
    if (command == ID_DAP_Disconnect && !e528h_dap_same_session(session, g_dap_owner)) {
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
    if (command != ID_DAP_Connect && e528h_dap_same_session(session, g_preempted[session.sink])) {
        osal_mutex_unlock(&g_dap_mutex);
        return response_size;
    }
    if (e528h_dap_session_is_current(session) && !g_dap_takeover_pending && g_stream_owns_port &&
        e528h_dap_higher_priority(session.sink, g_dap_owner.sink)) {
        e528h_dap_session_t previous = g_dap_owner;
        g_dap_takeover_pending = true;
        /* Stopping a stream takes the stream control mutex and releases the port itself. */
        osal_mutex_unlock(&g_dap_mutex);
        (void)e528h_dap_stream_force_stop(previous);
        (void)osal_mutex_lock(&g_dap_mutex);
        g_dap_takeover_pending = false;
    }
    bool wired_owner_before = (g_dap_owner.sink == E528H_STREAM_SINK_UART);
    if (!g_dap_takeover_pending && !g_stream_owns_port &&
        (e528h_dap_same_session(session, g_dap_owner) || e528h_dap_higher_priority(session.sink, g_dap_owner.sink))) {
        unsigned int irq = osal_irq_lock();
        if (!e528h_dap_session_is_current(session)) {
            osal_irq_restore(irq);
            osal_mutex_unlock(&g_dap_mutex);
            return response_size;
        }
        DAP_TransferAbort = 0U;
        if (abortable) {
            g_active_transfer = session;
        }
        osal_irq_restore(irq);
        claim_port_locked(session);
        if (command != ID_DAP_Disconnect) {
            e528h_dap_led_note_command(session.sink, command, native);
        }
        response_size = (uint16_t)DAP_ExecuteCommand(packet, response);
        irq = osal_irq_lock();
        g_active_transfer.sink = E528H_DAP_NONE;
        osal_irq_restore(irq);
        if (command == ID_DAP_Disconnect) {
            DAP_Setup();
            e528h_dap_led_clear_activity(session.sink);
            g_dap_owner.sink = E528H_DAP_NONE;
        } else if (command == ID_DAP_Connect && response[1] == DAP_PORT_SWD) {
            g_preempted[session.sink].sink = E528H_DAP_NONE;
        }
    } else if (command == ID_DAP_Connect) {
        /* Report busy port as DAP_PORT_DISABLED per CMSIS-DAP spec instead of ID_DAP_Invalid. */
        response[0] = ID_DAP_Connect;
        response[1] = DAP_PORT_DISABLED;
        response_size = 2U;
    }
    bool wired_owner_after = (g_dap_owner.sink == E528H_STREAM_SINK_UART);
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

static void e528h_dap_entry(void)
{
    if (osal_mutex_init(&g_dap_mutex) == OSAL_SUCCESS) {
        g_dap_mutex_ready = true;
    }
    DAP_Setup();
    if (g_dap_mutex_ready) {
        e528h_dap_wifi_start();
    }
    e528h_dap_at_start();
    e528h_dap_stream_start_tasks();
    e528h_dap_bin_start();
    e528h_dap_sle_start();
    e528h_dap_led_start();
}

app_run(e528h_dap_entry);
