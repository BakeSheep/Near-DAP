/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "app_init.h"
#include "at.h"
#include "e528h_dap_transport.h"
#include "DAP.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "watchdog.h"

#define DAP_MAX_RETRIES 8000U
#define DAP_ATOMIC_MAX_COMMANDS 64U
#define DAP_INFO_MAX_RESPONSE_SIZE 32U
#define DAP_TAG_HEX_SIZE 4U
#define DAP_MAX_HEX_SIZE (DAP_TAG_HEX_SIZE + 2U * DAP_AT_MAX_PACKET_SIZE)
#define DAP_ROLE_ARG_MAX_SIZE 24U
#define DAP_BIN_DEFAULT_BAUD 2000000U
#define DAP_SCAN_DEFAULT_MS 1200U
#define DAP_SCAN_MIN_MS 200U
#define DAP_SCAN_MAX_MS 3000U
#define DAP_IDENTIFY_DEFAULT_MS 3000U
#define DAP_IDENTIFY_MAX_MS 10000U
#define DAP_AT_COMMAND_ID 0x7DEAU
#define DAP_SLE_AT_COMMAND_ID 0x7DEBU
#define DAP_ROLE_AT_COMMAND_ID 0x7DECU
#define DAP_PEER_AT_COMMAND_ID 0x7DEDU
#define DAP_BIN_AT_COMMAND_ID 0x7DEEU
#define DAP_WIFI_AT_COMMAND_ID 0x7DEFU
#define DAP_SCAN_AT_COMMAND_ID 0x7DF0U
#define DAP_ID_AT_COMMAND_ID 0x7DF1U
#define DAP_VER_AT_COMMAND_ID 0x7DF2U

extern uint16_t at_proc_get_current_channel_id(void);
extern void hal_reboot_chip(void);

typedef struct {
    uint32_t args_map;
    const char *hex;
} e528h_dap_args_t;

typedef struct {
    uint32_t args_map;
    const char *first;
    const char *second;
} e528h_role_args_t;

typedef struct {
    uint32_t args_map;
    const char *ssid_hex;
    const char *key_hex;
    const char *peer_ipv4;
    const char *save;
} e528h_wifi_args_t;

typedef struct {
    uint16_t size;
    at_channel_id_t channel;
    bool wireless;
    uint8_t tag[2];
    uint8_t packet[DAP_AT_MAX_PACKET_SIZE];
} at_dap_request_t;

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
static osal_semaphore g_at_transfer_sem;
static bool g_at_transfer_ready;
static volatile bool g_at_transfer_pending;
static at_dap_request_t g_at_transfer;
static uint8_t g_at_response[DAP_PACKET_SIZE];
static char g_at_line[sizeof("+E5DAP:") - 1U + DAP_MAX_HEX_SIZE + sizeof("\r\n")];

static uint16_t get_u16(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8U);
}

static bool validate_transfer_len(const uint8_t *packet, size_t max_size, size_t *req_out, size_t *rsp_out)
{
    size_t index = 3U;
    size_t response_size = 3U;
    if (max_size < index) {
        return false;
    }
    for (uint8_t i = 0; i < packet[2]; i++) {
        if (index >= max_size) {
            return false;
        }
        uint8_t op = packet[index++];
        if ((op & DAP_TRANSFER_RnW) == 0U || (op & DAP_TRANSFER_MATCH_VALUE) != 0U) {
            if (max_size - index < 4U) {
                return false;
            }
            index += 4U;
        } else {
            response_size += 4U;
        }
        if ((op & DAP_TRANSFER_TIMESTAMP) != 0U &&
            (op & (DAP_TRANSFER_MATCH_VALUE | DAP_TRANSFER_MATCH_MASK)) == 0U) {
            response_size += 4U;
        }
    }
    if (response_size > DAP_PACKET_SIZE) {
        return false;
    }
    *req_out = index;
    *rsp_out = response_size;
    return true;
}

static bool validate_swd_sequence_len(const uint8_t *packet, size_t max_size, size_t *req_out, size_t *rsp_out)
{
    size_t index = 2U;
    size_t response_size = 2U;
    if (max_size < index) {
        return false;
    }
    for (uint8_t i = 0; i < packet[1]; i++) {
        if (index >= max_size) {
            return false;
        }
        uint8_t op = packet[index++];
        uint8_t count = op & SWD_SEQUENCE_CLK;
        size_t bytes = count == 0U ? 8U : (count + 7U) / 8U;
        if ((op & SWD_SEQUENCE_DIN) != 0U) {
            response_size += bytes;
        } else {
            if (max_size - index < bytes) {
                return false;
            }
            index += bytes;
        }
    }
    if (response_size > DAP_PACKET_SIZE) {
        return false;
    }
    *req_out = index;
    *rsp_out = response_size;
    return true;
}

static bool validate_single_command(const uint8_t *packet, size_t max_size, bool in_atomic,
                                    size_t *req_out, size_t *rsp_out, bool *abortable_out)
{
    if (max_size == 0U) {
        return false;
    }
    switch (packet[0]) {
        case ID_DAP_Info:
            if (max_size < 2U) {
                return false;
            }
            *req_out = 2U;
            *rsp_out = DAP_INFO_MAX_RESPONSE_SIZE;
            return true;
        case ID_DAP_Connect:
            if (in_atomic || max_size < 2U) {
                return false;
            }
            *req_out = 2U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_SWD_Configure:
            if (max_size < 2U) {
                return false;
            }
            *req_out = 2U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_Disconnect:
            if (in_atomic) {
                return false;
            }
            *req_out = 1U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_ResetTarget:
            *req_out = 1U;
            *rsp_out = 3U;
            return true;
        case ID_DAP_HostStatus:
        case ID_DAP_Delay:
            if (max_size < 3U) {
                return false;
            }
            *req_out = 3U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_SWJ_Pins:
            if (max_size < 7U) {
                return false;
            }
            *req_out = 7U;
            *rsp_out = 2U;
            *abortable_out = true;
            return true;
        case ID_DAP_SWJ_Clock:
            if (max_size < 5U) {
                return false;
            }
            *req_out = 5U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_WriteABORT:
        case ID_DAP_TransferConfigure:
            if (max_size < 6U) {
                return false;
            }
            *req_out = 6U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_SWJ_Sequence: {
            if (max_size < 2U) {
                return false;
            }
            size_t req_len = 2U + (packet[1] == 0U ? 32U : (packet[1] + 7U) / 8U);
            if (max_size < req_len) {
                return false;
            }
            *req_out = req_len;
            *rsp_out = 2U;
            return true;
        }
        case ID_DAP_Transfer:
            *abortable_out = true;
            return validate_transfer_len(packet, max_size, req_out, rsp_out);
        case ID_DAP_TransferBlock: {
            if (max_size < 5U) {
                return false;
            }
            size_t data_size = 4U * (size_t)get_u16(packet + 2);
            *abortable_out = true;
            if ((packet[4] & DAP_TRANSFER_RnW) != 0U) {
                if (data_size + 4U > DAP_PACKET_SIZE) {
                    return false;
                }
                *req_out = 5U;
                *rsp_out = data_size + 4U;
                return true;
            }
            if (max_size < 5U + data_size) {
                return false;
            }
            *req_out = 5U + data_size;
            *rsp_out = 4U;
            return true;
        }
        case ID_DAP_SWD_Sequence:
            return validate_swd_sequence_len(packet, max_size, req_out, rsp_out);
        default:
            return false;
    }
}

static void cap_retry_count(uint8_t *value)
{
    if (get_u16(value) > DAP_MAX_RETRIES) {
        value[0] = (uint8_t)(DAP_MAX_RETRIES & 0xFFU);
        value[1] = (uint8_t)((DAP_MAX_RETRIES >> 8U) & 0xFFU);
    }
}

/* The Arm dispatcher expects complete USB packets. Validate command lengths and
 * response capacity before handing a command (or ExecuteCommands batch) to it. */
static bool validate_and_sanitize_command(uint8_t *packet, size_t size, bool *abortable_out)
{
    *abortable_out = false;
    if (size == 0U || size > DAP_PACKET_SIZE) {
        return false;
    }
    if (packet[0] == ID_DAP_ExecuteCommands) {
        if (size < 2U) {
            return false;
        }
        uint8_t count = packet[1];
        if (count == 0U || count > DAP_ATOMIC_MAX_COMMANDS) {
            return false;
        }
        size_t offset = 2U;
        size_t total_rsp = 2U;
        for (uint8_t i = 0U; i < count; i++) {
            size_t sub_req = 0U;
            size_t sub_rsp = 0U;
            if (!validate_single_command(packet + offset, size - offset, true, &sub_req, &sub_rsp, abortable_out)) {
                return false;
            }
            offset += sub_req;
            total_rsp += sub_rsp;
            if (total_rsp > DAP_PACKET_SIZE) {
                return false;
            }
        }
        if (offset != size) {
            return false;
        }
        offset = 2U;
        for (uint8_t i = 0U; i < count; i++) {
            size_t sub_req = 0U;
            size_t sub_rsp = 0U;
            bool dummy = false;
            (void)validate_single_command(packet + offset, size - offset, true, &sub_req, &sub_rsp, &dummy);
            if (packet[offset] == ID_DAP_TransferConfigure) {
                cap_retry_count(packet + offset + 2U);
                cap_retry_count(packet + offset + 4U);
            }
            offset += sub_req;
        }
        return true;
    }
    size_t req_len = 0U;
    size_t rsp_len = 0U;
    if (!validate_single_command(packet, size, false, &req_len, &rsp_len, abortable_out) || req_len != size) {
        return false;
    }
    if (packet[0] == ID_DAP_TransferConfigure) {
        cap_retry_count(packet + 2U);
        cap_retry_count(packet + 4U);
    }
    return true;
}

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

uint16_t e528h_dap_execute(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE],
                          e528h_dap_session_t session, bool native)
{
    response[0] = ID_DAP_Invalid;
    if (size == 1U && packet[0] == ID_DAP_TransferAbort) {
        e528h_dap_abort_transfer(session);
        return 0U;
    }
    bool abortable = false;
    if (!g_dap_mutex_ready || !validate_and_sanitize_command(packet, size, &abortable) ||
        !e528h_dap_session_is_current(session)) {
        return 1U;
    }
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

static uint8_t hex_digit(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return (uint8_t)(ch - '0');
    }
    if (ch >= 'A' && ch <= 'F') {
        return (uint8_t)(ch - 'A' + 10);
    }
    if (ch >= 'a' && ch <= 'f') {
        return (uint8_t)(ch - 'a' + 10);
    }
    return UINT8_MAX;
}

static bool read_hex(const char *hex, uint8_t *bytes, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        uint8_t high = hex_digit(hex[2U * i]);
        uint8_t low = hex_digit(hex[2U * i + 1U]);
        if (high > 15U || low > 15U) {
            return false;
        }
        bytes[i] = (uint8_t)((high << 4U) | low);
    }
    return true;
}

static bool decode_wifi_arg(const char *hex, char *decoded, size_t capacity)
{
    size_t length = hex == NULL ? 0U : strlen(hex);
    size_t bytes = length / 2U;
    if (length == 0U || (length & 1U) != 0U || bytes >= capacity || !read_hex(hex, (uint8_t *)decoded, bytes)) {
        return false;
    }
    decoded[bytes] = '\0';
    return strlen(decoded) == bytes;
}

static char ascii_upper(char ch)
{
    if (ch >= 'a' && ch <= 'z') {
        return (char)(ch - 'a' + 'A');
    }
    return ch;
}

static bool ascii_eq_nocase(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (ascii_upper(*a) != ascii_upper(*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void format_hex_upper(const uint8_t *bytes, size_t size, char *out)
{
    static const char alphabet[] = "0123456789ABCDEF";
    for (size_t i = 0; i < size; i++) {
        out[2U * i] = alphabet[bytes[i] >> 4U];
        out[2U * i + 1U] = alphabet[bytes[i] & 15U];
    }
    out[2U * size] = '\0';
}

static const char *boot_mode_name(e528h_boot_mode_t mode)
{
    switch (mode) {
        case E528H_BOOT_HOST:
            return "HOST";
        case E528H_BOOT_TARGET:
            return "TARGET";
        default:
            return "AUTO";
    }
}

static const char *active_role_name(e528h_active_role_t role)
{
    return role == E528H_ROLE_HOST ? "HOST" : "TARGET";
}

static const char *link_state_name(const e528h_sle_status_t *status)
{
    if (!status->sle_enabled) {
        return "INIT";
    }
    if (status->active_role == E528H_ROLE_HOST) {
        if (status->host_ready) {
            return "READY";
        }
        if (status->connected) {
            return "CONN";
        }
        if (status->connecting) {
            return "CONNECTING";
        }
        if (status->scanning) {
            return "SCAN";
        }
        return "IDLE";
    }
    if (status->connected) {
        return "CONN";
    }
    if (status->advertising) {
        return "ADV";
    }
    return "IDLE";
}

static void report_role_status(void)
{
    e528h_sle_status_t status;
    e528h_dap_sle_get_status(&status);
    char local_hex[13];
    char peer_hex[13];
    format_hex_upper(status.local_addr, sizeof(status.local_addr), local_hex);
    format_hex_upper(status.peer_addr, sizeof(status.peer_addr), peer_hex);

    char line[96];
    (void)snprintf(line, sizeof(line), "+E5ROLE:%s,%s,%s,%s,%s\r\n",
                   boot_mode_name(status.saved_mode),
                   active_role_name(status.active_role),
                   link_state_name(&status),
                   local_hex,
                   peer_hex);
    uapi_at_report(line);
}

static void report_peer_status(void)
{
    e528h_sle_status_t status;
    e528h_dap_sle_get_status(&status);
    if (!status.peer_pinned) {
        uapi_at_report("+E5PEER:ANY\r\n");
        return;
    }
    char pinned_hex[13];
    format_hex_upper(status.pinned_addr, sizeof(status.pinned_addr), pinned_hex);
    char line[32];
    (void)snprintf(line, sizeof(line), "+E5PEER:%s\r\n", pinned_hex);
    uapi_at_report(line);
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
    format_hex_upper(status.local_addr, sizeof(status.local_addr), str + (sizeof(prefix) - 1U));
    return (uint8_t)(sizeof(prefix) - 1U + 2U * sizeof(status.local_addr) + 1U);
}

static bool parse_u32_decimal(const char *str, uint32_t *out);

void e528h_dap_reboot_now(void)
{
    (void)uapi_watchdog_disable();
    osal_msleep(10U);
    hal_reboot_chip();
}

static at_ret_t scan_read_command(void)
{
    e528h_scan_entry_t entries[E528H_SCAN_CACHE_MAX];
    size_t count = e528h_dap_sle_get_scan_cache(entries, E528H_SCAN_CACHE_MAX);
    if (count == 0U) {
        uapi_at_report("+E5SCAN:NONE\r\n");
        return AT_RET_OK;
    }
    for (size_t i = 0; i < count; i++) {
        char addr_hex[13];
        char pin_hex[13];
        format_hex_upper(entries[i].addr, sizeof(entries[i].addr), addr_hex);
        const char *pin_str = "ANY";
        if (entries[i].peer_pinned) {
            format_hex_upper(entries[i].pinned_addr, sizeof(entries[i].pinned_addr), pin_hex);
            pin_str = pin_hex;
        }
        char line[64];
        (void)snprintf(line, sizeof(line), "+E5SCAN:%s,%d,%s,%u\r\n",
                       addr_hex, (int)entries[i].rssi, pin_str, (unsigned)entries[i].age_ms);
        uapi_at_report(line);
    }
    return AT_RET_OK;
}

static at_ret_t scan_active_with_duration(uint32_t duration_ms)
{
    if (!e528h_dap_sle_active_scan(duration_ms)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    return scan_read_command();
}

static at_ret_t scan_cmd_command(void)
{
    return scan_active_with_duration(DAP_SCAN_DEFAULT_MS);
}

static at_ret_t scan_set_command(const void *arg)
{
    const e528h_role_args_t *args = arg;
    if (args == NULL || args->first == NULL || (args->args_map & 2U) != 0U) {
        return AT_RET_CMD_PARA_ERROR;
    }
    uint32_t duration_ms = 0U;
    if (!parse_u32_decimal(args->first, &duration_ms)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    if (duration_ms == 1U) {
        duration_ms = DAP_SCAN_DEFAULT_MS;
    } else if (duration_ms < DAP_SCAN_MIN_MS || duration_ms > DAP_SCAN_MAX_MS) {
        return AT_RET_CMD_PARA_ERROR;
    }
    return scan_active_with_duration(duration_ms);
}

static at_ret_t id_cmd_command(void)
{
    e528h_dap_led_identify(DAP_IDENTIFY_DEFAULT_MS);
    return AT_RET_OK;
}

static at_ret_t id_set_command(const void *arg)
{
    const e528h_role_args_t *args = arg;
    if (args == NULL || args->first == NULL || (args->args_map & 2U) != 0U) {
        return AT_RET_CMD_PARA_ERROR;
    }
    uint32_t duration_ms = 0U;
    if (!parse_u32_decimal(args->first, &duration_ms) || duration_ms > DAP_IDENTIFY_MAX_MS) {
        return AT_RET_CMD_PARA_ERROR;
    }
    e528h_dap_led_identify(duration_ms);
    return AT_RET_OK;
}

static const char *swd_owner_name(e528h_stream_sink_t owner)
{
    switch (owner) {
        case E528H_STREAM_SINK_UART:
            return "UART";
        case E528H_STREAM_SINK_SLE:
            return "SLE";
        case E528H_STREAM_SINK_WIFI:
            return "WIFI";
        default:
            return "NONE";
    }
}

static const char *wifi_state_name(uint8_t state)
{
    switch (state) {
        case E528H_WIFI_STATE_OFF:
            return "OFF";
        case E528H_WIFI_STATE_JOINING:
            return "JOINING";
        case E528H_WIFI_STATE_DHCP:
            return "DHCP";
        case E528H_WIFI_STATE_READY:
            return "READY";
        case E528H_WIFI_STATE_RETRY:
            return "RETRY";
        default:
            return "UNAVAILABLE";
    }
}

static at_ret_t ver_read_command(void)
{
    e528h_sle_status_t st;
    e528h_dap_sle_get_status(&st);
    e528h_stream_sink_t owner = e528h_dap_port_owner();
    uint8_t wifi_state = (uint8_t)E528H_WIFI_STATE_UNAVAILABLE;
    int8_t wifi_rssi = 0;
    e528h_dap_wifi_get_summary(&wifi_state, &wifi_rssi);
    char line[128];
    (void)snprintf(line, sizeof(line), "+E5VER:%s,2,%u,%u,%s,%d,%04X,%s,%d,%s\r\n",
                   E528H_FW_VERSION_STR,
                   (unsigned)DAP_PACKET_SIZE,
                   (unsigned)E528H_STREAM_MAX_VARS,
                   swd_owner_name(owner),
                   (int)st.link_rssi,
                   (unsigned)E528H_FW_FEATURES,
                   wifi_state_name(wifi_state),
                   (int)wifi_rssi,
                   E528H_FW_GIT_SHA);
    uapi_at_report(line);
    return AT_RET_OK;
}

static at_ret_t execute_at_dap(at_dap_request_t *request)
{
    uint16_t size = request->size;
    uint8_t *packet = request->packet;
    const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, 0U };
    uint16_t response_size = request->wireless
                            ? e528h_dap_sle_exchange(packet, size, g_at_response)
                            : e528h_dap_execute(packet, size, g_at_response, session, false);
    char tag_hex[DAP_TAG_HEX_SIZE + 1U];
    format_hex_upper(request->tag, sizeof(request->tag), tag_hex);
    if (response_size == 0U) {
        char error[sizeof("+E5DAPERR:0000,SLE_LINK\r\n")];
        (void)snprintf(error, sizeof(error), "+E5DAPERR:%s,SLE_LINK\r\n", tag_hex);
        uapi_at_report_to_single_channel(request->channel, error);
        return AT_RET_OK;
    }
    /* Cap DAP_Info(PacketSize/PacketCount) over legacy ASCII AT so AT clients stay within AT limits. */
    if (packet[0] == ID_DAP_Info && size == 2U && g_at_response[0] == ID_DAP_Info) {
        if (packet[1] == DAP_ID_PACKET_SIZE && response_size == 4U && g_at_response[1] == 2U) {
            g_at_response[2] = (uint8_t)(DAP_AT_MAX_PACKET_SIZE & 0xFFU);
            g_at_response[3] = (uint8_t)((DAP_AT_MAX_PACKET_SIZE >> 8U) & 0xFFU);
        } else if (packet[1] == DAP_ID_PACKET_COUNT && response_size == 3U && g_at_response[1] == 1U) {
            g_at_response[2] = 1U;
        }
    }
    if (response_size > DAP_AT_MAX_PACKET_SIZE) {
        return AT_RET_CMD_PARA_ERROR;
    }
    size_t prefix_len = sizeof("+E5DAP:") - 1U;
    (void)memcpy(g_at_line, "+E5DAP:", prefix_len);
    (void)memcpy(g_at_line + prefix_len, tag_hex, DAP_TAG_HEX_SIZE);
    size_t offset = prefix_len + DAP_TAG_HEX_SIZE;
    format_hex_upper(g_at_response, response_size, g_at_line + offset);
    (void)memcpy(g_at_line + offset + 2U * response_size, "\r\n", sizeof("\r\n"));
    uapi_at_report_to_single_channel(request->channel, g_at_line);
    return AT_RET_OK;
}

static int at_dap_transfer_task(void *arg)
{
    (void)arg;
    for (;;) {
        (void)osal_sem_down(&g_at_transfer_sem);
        if (execute_at_dap(&g_at_transfer) != AT_RET_OK) {
            uapi_at_report_to_single_channel(g_at_transfer.channel, "ERROR\r\n");
        }
        g_at_transfer_pending = false;
    }
    return 0;
}

static at_ret_t e528h_dap_command(const void *arg, bool wireless)
{
    const e528h_dap_args_t *args = arg;
    if (args == NULL || args->hex == NULL) {
        return AT_RET_CMD_PARA_ERROR;
    }
    size_t hex_size = strlen(args->hex);
    if (hex_size <= DAP_TAG_HEX_SIZE || hex_size > DAP_MAX_HEX_SIZE || (hex_size & 1U) != 0U) {
        return AT_RET_CMD_PARA_ERROR;
    }
    at_dap_request_t req = {
        .size = (uint16_t)((hex_size - DAP_TAG_HEX_SIZE) / 2U),
        .wireless = wireless,
        .channel = at_proc_get_current_channel_id(),
    };
    if (!read_hex(args->hex, req.tag, sizeof(req.tag)) ||
        !read_hex(args->hex + DAP_TAG_HEX_SIZE, req.packet, req.size)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    if (req.size == 1U && req.packet[0] == ID_DAP_TransferAbort) {
        if (wireless) {
            (void)e528h_dap_sle_send_async(0U, req.packet, req.size);
        } else {
            const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, 0U };
            e528h_dap_abort_transfer(session);
        }
        return AT_RET_OK;
    }
    if (g_at_transfer_pending) {
        return AT_RET_CMD_PARA_ERROR;
    }
    if (g_at_transfer_ready && (req.packet[0] == ID_DAP_Transfer || req.packet[0] == ID_DAP_TransferBlock)) {
        g_at_transfer = req;
        g_at_transfer_pending = true;
        osal_sem_up(&g_at_transfer_sem);
        return AT_RET_OK;
    }
    return execute_at_dap(&req);
}

static at_ret_t wired_command(const void *arg)
{
    return e528h_dap_command(arg, false);
}

static at_ret_t wireless_command(const void *arg)
{
    return e528h_dap_command(arg, true);
}

static at_ret_t role_read_command(void)
{
    report_role_status();
    return AT_RET_OK;
}

static at_ret_t role_set_command(const void *arg)
{
    const e528h_role_args_t *args = arg;
    if (args == NULL || args->first == NULL) {
        return AT_RET_CMD_PARA_ERROR;
    }

    bool persist = false;
    if ((args->args_map & 2U) != 0U && args->second != NULL) {
        if (ascii_eq_nocase(args->second, "SAVE")) {
            persist = true;
        } else {
            return AT_RET_CMD_PARA_ERROR;
        }
    }

    if (ascii_eq_nocase(args->first, "UNPAIR")) {
        if (persist) {
            return AT_RET_CMD_PARA_ERROR;
        }
        if (!e528h_dap_sle_unpair_all()) {
            return AT_RET_CMD_PARA_ERROR;
        }
        report_role_status();
        return AT_RET_OK;
    }

    e528h_boot_mode_t mode;
    if (ascii_eq_nocase(args->first, "AUTO")) {
        mode = E528H_BOOT_AUTO;
    } else if (ascii_eq_nocase(args->first, "HOST")) {
        mode = E528H_BOOT_HOST;
    } else if (ascii_eq_nocase(args->first, "TARGET")) {
        mode = E528H_BOOT_TARGET;
    } else if (ascii_eq_nocase(args->first, "AUTO_SAVE")) {
        mode = E528H_BOOT_AUTO;
        persist = true;
    } else if (ascii_eq_nocase(args->first, "HOST_SAVE")) {
        mode = E528H_BOOT_HOST;
        persist = true;
    } else if (ascii_eq_nocase(args->first, "TARGET_SAVE")) {
        mode = E528H_BOOT_TARGET;
        persist = true;
    } else {
        return AT_RET_CMD_PARA_ERROR;
    }

    if (!e528h_dap_sle_set_mode(mode, persist)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    report_role_status();
    return AT_RET_OK;
}

static at_ret_t peer_read_command(void)
{
    report_peer_status();
    return AT_RET_OK;
}

static at_ret_t peer_set_command(const void *arg)
{
    const e528h_role_args_t *args = arg;
    if (args == NULL || args->first == NULL) {
        return AT_RET_CMD_PARA_ERROR;
    }

    bool persist = false;
    if ((args->args_map & 2U) != 0U && args->second != NULL) {
        if (ascii_eq_nocase(args->second, "SAVE")) {
            persist = true;
        } else {
            return AT_RET_CMD_PARA_ERROR;
        }
    }

    if (ascii_eq_nocase(args->first, "ANY")) {
        if (!e528h_dap_sle_set_peer(NULL, persist)) {
            return AT_RET_CMD_PARA_ERROR;
        }
        report_peer_status();
        return AT_RET_OK;
    }

    if (strlen(args->first) != 12U) {
        return AT_RET_CMD_PARA_ERROR;
    }
    uint8_t mac[6];
    if (!read_hex(args->first, mac, sizeof(mac))) {
        return AT_RET_CMD_PARA_ERROR;
    }
    if (!e528h_dap_sle_set_peer(mac, persist)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    report_peer_status();
    return AT_RET_OK;
}

static bool parse_u32_decimal(const char *str, uint32_t *out)
{
    if (str == NULL || *str == '\0' || out == NULL) {
        return false;
    }
    uint32_t value = 0U;
    while (*str != '\0') {
        if (*str < '0' || *str > '9') {
            return false;
        }
        uint32_t digit = (uint32_t)(*str - '0');
        if (value > (UINT32_MAX - digit) / 10U) {
            return false;
        }
        value = value * 10U + digit;
        str++;
    }
    *out = value;
    return true;
}

static at_ret_t bin_read_command(void)
{
    char line[48];
    (void)snprintf(line, sizeof(line), "+E5BIN:%s,%u,%u\r\n",
                   e528h_dap_bin_is_active() ? "BIN" : "AT",
                   (unsigned)e528h_dap_bin_get_baudrate(),
                   (unsigned)DAP_PACKET_SIZE);
    uapi_at_report(line);
    return AT_RET_OK;
}

static at_ret_t bin_enter_with_baud(uint32_t baudrate)
{
    if (g_at_transfer_pending || !e528h_dap_bin_schedule_enter(baudrate)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    char line[48];
    (void)snprintf(line, sizeof(line), "+E5BIN:OK,%u,%u\r\n", (unsigned)baudrate, (unsigned)DAP_PACKET_SIZE);
    uapi_at_report(line);
    return AT_RET_OK;
}

static at_ret_t bin_cmd_command(void)
{
    return bin_enter_with_baud(DAP_BIN_DEFAULT_BAUD);
}

static at_ret_t bin_set_command(const void *arg)
{
    const e528h_role_args_t *args = arg;
    if (args == NULL || args->first == NULL) {
        return AT_RET_CMD_PARA_ERROR;
    }
    uint32_t baudrate = 0U;
    if (!parse_u32_decimal(args->first, &baudrate)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    return bin_enter_with_baud(baudrate);
}

static at_ret_t wifi_set_command(const void *arg)
{
    const e528h_wifi_args_t *args = arg;
    bool persist = false;
    if (args != NULL && (args->args_map & 8U) != 0U && args->save != NULL) {
        if (ascii_eq_nocase(args->save, "SAVE")) {
            persist = true;
        } else {
            return AT_RET_CMD_PARA_ERROR;
        }
    }
    char ssid[E528H_WIFI_SSID_MAX + 1U];
    char key[E528H_WIFI_KEY_MAX + 1U];
    bool configured = args != NULL && decode_wifi_arg(args->ssid_hex, ssid, sizeof(ssid)) &&
                      decode_wifi_arg(args->key_hex, key, sizeof(key)) &&
                      e528h_dap_wifi_configure(ssid, key, args->peer_ipv4, persist);
    (void)memset_s(key, sizeof(key), 0, sizeof(key));
    return configured ? AT_RET_OK : AT_RET_CMD_PARA_ERROR;
}

static at_ret_t wifi_read_command(void)
{
    e528h_dap_wifi_report();
    return AT_RET_OK;
}

static at_ret_t wifi_stop_command(void)
{
    e528h_dap_wifi_stop();
    return AT_RET_OK;
}

static const at_para_parse_syntax_t g_dap_syntax[] = {
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 1,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH,
        .offset = offsetof(e528h_dap_args_t, hex),
        .entry.string.max_length = DAP_MAX_HEX_SIZE,
    },
};

static const at_para_parse_syntax_t g_role_syntax[] = {
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 0,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH,
        .offset = offsetof(e528h_role_args_t, first),
        .entry.string.max_length = DAP_ROLE_ARG_MAX_SIZE,
    },
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 1,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH | AT_SYNTAX_ATTR_OPTIONAL,
        .offset = offsetof(e528h_role_args_t, second),
        .entry.string.max_length = DAP_ROLE_ARG_MAX_SIZE,
    },
};

static const at_para_parse_syntax_t g_wifi_syntax[] = {
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH,
        .offset = offsetof(e528h_wifi_args_t, ssid_hex),
        .entry.string.max_length = 2U * E528H_WIFI_SSID_MAX,
    },
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH,
        .offset = offsetof(e528h_wifi_args_t, key_hex),
        .entry.string.max_length = 2U * E528H_WIFI_KEY_MAX,
    },
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 0,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH,
        .offset = offsetof(e528h_wifi_args_t, peer_ipv4),
        .entry.string.max_length = E528H_WIFI_IPV4_MAX,
    },
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 1,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH | AT_SYNTAX_ATTR_OPTIONAL,
        .offset = offsetof(e528h_wifi_args_t, save),
        .entry.string.max_length = DAP_ROLE_ARG_MAX_SIZE,
    },
};

static const at_cmd_entry_t g_dap_commands[] = {
    {
        .name = "E5DAP",
        .cmd_id = DAP_AT_COMMAND_ID,
        .syntax = g_dap_syntax,
        .set = wired_command,
    },
    {
        .name = "E5SLE",
        .cmd_id = DAP_SLE_AT_COMMAND_ID,
        .syntax = g_dap_syntax,
        .set = wireless_command,
    },
    {
        .name = "E5ROLE",
        .cmd_id = DAP_ROLE_AT_COMMAND_ID,
        .syntax = g_role_syntax,
        .set = role_set_command,
        .read = role_read_command,
    },
    {
        .name = "E5PEER",
        .cmd_id = DAP_PEER_AT_COMMAND_ID,
        .syntax = g_role_syntax,
        .set = peer_set_command,
        .read = peer_read_command,
    },
    {
        .name = "E5BIN",
        .cmd_id = DAP_BIN_AT_COMMAND_ID,
        .syntax = g_role_syntax,
        .cmd = bin_cmd_command,
        .set = bin_set_command,
        .read = bin_read_command,
    },
    {
        .name = "E5WIFI",
        .cmd_id = DAP_WIFI_AT_COMMAND_ID,
        .syntax = g_wifi_syntax,
        .cmd = wifi_stop_command,
        .set = wifi_set_command,
        .read = wifi_read_command,
    },
    {
        .name = "E5SCAN",
        .cmd_id = DAP_SCAN_AT_COMMAND_ID,
        .syntax = g_role_syntax,
        .cmd = scan_cmd_command,
        .set = scan_set_command,
        .read = scan_read_command,
    },
    {
        .name = "E5ID",
        .cmd_id = DAP_ID_AT_COMMAND_ID,
        .syntax = g_role_syntax,
        .cmd = id_cmd_command,
        .set = id_set_command,
    },
    {
        .name = "E5VER",
        .cmd_id = DAP_VER_AT_COMMAND_ID,
        .read = ver_read_command,
    },
};

static void e528h_dap_entry(void)
{
    if (osal_mutex_init(&g_dap_mutex) == OSAL_SUCCESS) {
        g_dap_mutex_ready = true;
    }
    DAP_Setup();
    if (osal_sem_init(&g_at_transfer_sem, 0) == OSAL_SUCCESS) {
        osal_kthread_lock();
        osal_task *task = osal_kthread_create(at_dap_transfer_task, NULL, "E528hDapAt", 0x1000);
        if (task != NULL) {
            osal_kthread_set_priority(task, 19);
            osal_kfree(task);
            g_at_transfer_ready = true;
        } else {
            osal_sem_destroy(&g_at_transfer_sem);
        }
        osal_kthread_unlock();
    }
    if (g_dap_mutex_ready) {
        e528h_dap_wifi_start();
    }
    if (uapi_at_cmd_table_register(g_dap_commands, sizeof(g_dap_commands) / sizeof(g_dap_commands[0]),
                                  sizeof(e528h_wifi_args_t)) == 0) {
        osal_printk("E528H Near-DAP unified ready: SWDIO RX1, SWCLK IO12, pkt=%u\r\n", (unsigned)DAP_PACKET_SIZE);
    }
    e528h_dap_stream_start_tasks();
    e528h_dap_bin_start();
    e528h_dap_sle_start();
    e528h_dap_led_start();
}

app_run(e528h_dap_entry);
