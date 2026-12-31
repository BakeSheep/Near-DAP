/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "protocol/dap_at.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <at.h>
#include "e528h_dap_transport.h"
#include "protocol/dap_validate.h"
#include "services/identify.h"
#include "transport/uart_bridge.h"
#include "transport/wifi_session.h"
#ifdef E528H_RF_LAB
#include "services/rf_lab.h"
#endif
#include "DAP.h"
#include "securec.h"
#include "soc_osal.h"

#define DAP_TAG_HEX_SIZE 4U
#define DAP_MAX_HEX_SIZE (DAP_TAG_HEX_SIZE + 2U * DAP_AT_MAX_PACKET_SIZE)
#define DAP_ARG_MAX_SIZE 24U
#define DAP_BIN_DEFAULT_BAUD 2000000U
#define DAP_SCAN_DEFAULT_MS 1200U
#define DAP_SCAN_MIN_MS 200U
#define DAP_SCAN_MAX_MS 3000U
#define DAP_AT_COMMAND_ID 0x7DEAU
#define DAP_SLE_AT_COMMAND_ID 0x7DEBU
#define DAP_PEER_AT_COMMAND_ID 0x7DEDU
#define DAP_BIN_AT_COMMAND_ID 0x7DEEU
#define DAP_WIFI_AT_COMMAND_ID 0x7DEFU
#define DAP_SCAN_AT_COMMAND_ID 0x7DF0U
#define DAP_ID_AT_COMMAND_ID 0x7DF1U
#define DAP_VER_AT_COMMAND_ID 0x7DF2U
#define DAP_MODE_AT_COMMAND_ID 0x7DF4U
#define DAP_STAT_AT_COMMAND_ID 0x7DF5U
#ifdef E528H_RF_LAB
#define DAP_PWR_AT_COMMAND_ID 0x7DF3U
#endif

extern uint16_t at_proc_get_current_channel_id(void);

typedef struct {
    uint32_t args_map;
    const char *hex;
} e528h_dap_args_t;

typedef struct {
    uint32_t args_map;
    const char *first;
    const char *second;
} e528h_pair_args_t;

typedef struct {
    uint32_t args_map;
    const char *ssid_hex;
    const char *key_hex;
    const char *save;
} e528h_wifi_args_t;

typedef struct {
    uint16_t size;
    at_channel_id_t channel;
    bool wireless;
    uint8_t tag[2];
    uint8_t packet[DAP_AT_MAX_PACKET_SIZE];
} at_dap_request_t;

static volatile bool g_at_transfer_pending;
static at_dap_request_t g_at_transfer;
static uint8_t g_at_response[DAP_PACKET_SIZE];
static char g_at_line[sizeof("+E5DAP:") - 1U + DAP_MAX_HEX_SIZE + sizeof("\r\n")];

static const char *const g_mode_names[] = { "IDLE", "WIRED", "SLE", "WIFI" };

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
    for (size_t i = 0U; i < size; i++) {
        uint8_t high = hex_digit(hex[2U * i]);
        uint8_t low = hex_digit(hex[2U * i + 1U]);
        if (high > 15U || low > 15U) {
            return false;
        }
        bytes[i] = (uint8_t)((high << 4U) | low);
    }
    return true;
}

static bool decode_wifi_hex(const char *hex, char *decoded, size_t capacity)
{
    size_t length = (hex == NULL) ? 0U : strlen(hex);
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

void e528h_format_hex_upper(const uint8_t *bytes, size_t size, char *out)
{
    static const char alphabet[] = "0123456789ABCDEF";
    for (size_t i = 0U; i < size; i++) {
        out[2U * i] = alphabet[bytes[i] >> 4U];
        out[2U * i + 1U] = alphabet[bytes[i] & 15U];
    }
    out[2U * size] = '\0';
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

static const char *sle_link_state_name(const e528h_sle_status_t *status)
{
    if (!status->sle_enabled) {
        return "OFF";
    }
    if (status->link_ready) {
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
    if (status->advertising) {
        return "ADV";
    }
    return "IDLE";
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

/* Single atomic board snapshot replacing multi-command AT polling. */
static at_ret_t stat_read_command(void)
{
    e528h_sle_status_t sle;
    e528h_dap_sle_get_status(&sle);
    e528h_mode_t mode = e528h_dap_mode();
    uint8_t wifi_state = (uint8_t)E528H_WIFI_STATE_UNAVAILABLE;
    int8_t wifi_rssi = 0;
    bool wifi_saved = false;
    uint8_t wifi_ip[4] = {0};
    char ssid[E528H_WIFI_SSID_MAX + 1U] = {0};
    e528h_dap_wifi_get_snapshot(&wifi_state, &wifi_rssi, &wifi_saved, wifi_ip, ssid, sizeof(ssid));

    char mac_hex[13];
    char peer_hex[13];
    char pin_hex[13];
    e528h_format_hex_upper(sle.local_addr, 6U, mac_hex);
    const char *peer_str = "NONE";
    if (sle.connected) {
        e528h_format_hex_upper(sle.peer_addr, 6U, peer_hex);
        peer_str = peer_hex;
    }
    const char *pin_str = "ANY";
    if (sle.peer_pinned) {
        e528h_format_hex_upper(sle.pinned_addr, 6U, pin_hex);
        pin_str = pin_hex;
    }

    char ssid_hex[2U * E528H_WIFI_SSID_MAX + 1U];
    const char *ssid_str = "NONE";
    size_t ssid_len = strlen(ssid);
    if (wifi_saved && ssid_len > 0U && ssid_len <= E528H_WIFI_SSID_MAX) {
        e528h_format_hex_upper((const uint8_t *)ssid, ssid_len, ssid_hex);
        ssid_str = ssid_hex;
    }

    char ip_str[16];
    (void)snprintf(ip_str, sizeof(ip_str), "%u.%u.%u.%u",
                   (unsigned)wifi_ip[0], (unsigned)wifi_ip[1], (unsigned)wifi_ip[2], (unsigned)wifi_ip[3]);

    char line[256];
    (void)snprintf(line, sizeof(line),
                   "+E5STAT:%s,%s,%s,%s,%s,%s,%s,%d,%s,%s,%u,%d,%s,%04X,%s\r\n",
                   g_mode_names[e528h_mode_normalize((uint8_t)mode)],
                   mac_hex,
                   E528H_FW_VERSION_STR,
                   E528H_FW_GIT_SHA,
                   sle_link_state_name(&sle),
                   peer_str,
                   pin_str,
                   (int)sle.link_rssi,
                   wifi_state_name(wifi_state),
                   ip_str,
                   wifi_saved ? 1U : 0U,
                   (int)wifi_rssi,
                   swd_owner_name(e528h_dap_port_owner()),
                   (unsigned)E528H_FW_FEATURES,
                   ssid_str);
    uapi_at_report(line);
    return AT_RET_OK;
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
    e528h_format_hex_upper(status.pinned_addr, sizeof(status.pinned_addr), pinned_hex);
    char line[32];
    (void)snprintf(line, sizeof(line), "+E5PEER:%s\r\n", pinned_hex);
    uapi_at_report(line);
}

static at_ret_t scan_read_command(void)
{
    e528h_scan_entry_t entries[E528H_SCAN_CACHE_MAX];
    size_t count = e528h_dap_sle_get_scan_cache(entries, E528H_SCAN_CACHE_MAX);
    if (count == 0U) {
        uapi_at_report("+E5SCAN:NONE\r\n");
        return AT_RET_OK;
    }
    for (size_t i = 0U; i < count; i++) {
        char addr_hex[13];
        char pin_hex[13];
        e528h_format_hex_upper(entries[i].addr, sizeof(entries[i].addr), addr_hex);
        const char *pin_str = "ANY";
        if (entries[i].peer_pinned) {
            e528h_format_hex_upper(entries[i].pinned_addr, sizeof(entries[i].pinned_addr), pin_hex);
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
    const e528h_pair_args_t *args = arg;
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
    return e528h_identify_trigger(0U, true) ? AT_RET_OK : AT_RET_CMD_PARA_ERROR;
}

static at_ret_t id_set_command(const void *arg)
{
    const e528h_pair_args_t *args = arg;
    if (args == NULL || args->first == NULL || (args->args_map & 2U) != 0U) {
        return AT_RET_CMD_PARA_ERROR;
    }
    uint32_t duration_ms = 0U;
    if (!parse_u32_decimal(args->first, &duration_ms) || !e528h_identify_trigger(duration_ms, false)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    return AT_RET_OK;
}

#ifdef E528H_RF_LAB
static at_ret_t power_read_command(void)
{
    uint8_t info[E528H_PWR_REPLY_SIZE];
    if (!e528h_rf_lab_power(NULL, 0U, info)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    char line[64];
    (void)snprintf(line, sizeof(line), "+E5PWR:%u,%d,%u,%u\r\n",
                   (unsigned)info[0], (int)(int8_t)info[1], (unsigned)info[2], (unsigned)info[3]);
    uapi_at_report(line);
    return AT_RET_OK;
}

static at_ret_t power_set_command(const void *arg)
{
    const e528h_pair_args_t *args = (const e528h_pair_args_t *)arg;
    if (args == NULL || args->first == NULL || (args->args_map & 2U) != 0U) {
        return AT_RET_CMD_PARA_ERROR;
    }
    uint8_t info[E528H_PWR_REPLY_SIZE];
    const uint8_t *req = (const uint8_t *)args->first;
    size_t len = strlen(args->first);
    return (len != 0U && e528h_rf_lab_power(req, len, info)) ? power_read_command() : AT_RET_CMD_PARA_ERROR;
}
#endif

static at_ret_t ver_read_command(void)
{
    e528h_sle_status_t st;
    e528h_dap_sle_get_status(&st);
    e528h_stream_sink_t owner = e528h_dap_port_owner();
    uint8_t wifi_state = (uint8_t)E528H_WIFI_STATE_UNAVAILABLE;
    int8_t wifi_rssi = 0;
    e528h_dap_wifi_get_snapshot(&wifi_state, &wifi_rssi, NULL, NULL, NULL, 0U);
    char line[128];
    (void)snprintf(line, sizeof(line), "+E5VER:%s,4,%u,%u,%s,%d,%04X,%s,%d,%s\r\n",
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
    e528h_dap_validate_info_t info;
    if (e528h_dap_validate_command(packet, size, DAP_PACKET_SIZE, &info) &&
        info.max_rsp_len > DAP_AT_MAX_PACKET_SIZE) {
        return AT_RET_CMD_PARA_ERROR;
    }
    const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, 0U };
    uint16_t response_size = request->wireless
                            ? e528h_dap_sle_exchange(packet, size, g_at_response)
                            : e528h_dap_execute_capped(packet, size, g_at_response, DAP_AT_MAX_PACKET_SIZE,
                                                       session, false);
    char tag_hex[DAP_TAG_HEX_SIZE + 1U];
    e528h_format_hex_upper(request->tag, sizeof(request->tag), tag_hex);
    if (response_size == 0U) {
        char error[sizeof("+E5DAPERR:0000,SLE_LINK\r\n")];
        (void)snprintf(error, sizeof(error), "+E5DAPERR:%s,SLE_LINK\r\n", tag_hex);
        uapi_at_report_to_single_channel(request->channel, error);
        return AT_RET_OK;
    }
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
    e528h_format_hex_upper(g_at_response, response_size, g_at_line + offset);
    (void)memcpy(g_at_line + offset + 2U * response_size, "\r\n", sizeof("\r\n"));
    uapi_at_report_to_single_channel(request->channel, g_at_line);
    return AT_RET_OK;
}

static void at_dap_transfer_job(void)
{
    if (execute_at_dap(&g_at_transfer) != AT_RET_OK) {
        uapi_at_report_to_single_channel(g_at_transfer.channel, "ERROR\r\n");
    }
    g_at_transfer_pending = false;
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
            (void)e528h_dap_sle_send_async(SLE_TAG_DAP_REQ, req.packet, req.size);
        } else {
            const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, 0U };
            e528h_dap_abort_transfer(session);
        }
        return AT_RET_OK;
    }
    if (g_at_transfer_pending) {
        return AT_RET_CMD_PARA_ERROR;
    }
    if (req.packet[0] == ID_DAP_Transfer || req.packet[0] == ID_DAP_TransferBlock ||
        req.packet[0] == ID_DAP_Delay || req.packet[0] == ID_DAP_SWJ_Pins ||
        req.packet[0] == ID_DAP_SWJ_Sequence || req.packet[0] == ID_DAP_SWD_Sequence ||
        req.packet[0] == ID_DAP_ExecuteCommands) {
        g_at_transfer = req;
        g_at_transfer_pending = true;
        if (e528h_dap_bin_submit_at_job(at_dap_transfer_job)) {
            return AT_RET_OK;
        }
        g_at_transfer_pending = false;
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

static at_ret_t mode_read_command(void)
{
    e528h_mode_t m = e528h_mode_normalize((uint8_t)e528h_dap_mode());
    char line[32];
    (void)snprintf(line, sizeof(line), "+E5MODE:%s\r\n", g_mode_names[m]);
    uapi_at_report(line);
    return AT_RET_OK;
}

static at_ret_t mode_set_command(const void *arg)
{
    const e528h_pair_args_t *args = arg;
    if (args == NULL || args->first == NULL) {
        return AT_RET_CMD_PARA_ERROR;
    }
    if ((args->args_map & 2U) != 0U && (args->second == NULL || !ascii_eq_nocase(args->second, "SAVE"))) {
        return AT_RET_CMD_PARA_ERROR;
    }
    /* Every mode switch persists to NV automatically so power cycles remember the last mode. */
    for (unsigned int i = E528H_MODE_IDLE; i <= E528H_MODE_WIFI; i++) {
        if (ascii_eq_nocase(args->first, g_mode_names[i])) {
            return e528h_dap_apply_mode((e528h_mode_t)i, true) ? mode_read_command() : AT_RET_CMD_PARA_ERROR;
        }
    }
    return AT_RET_CMD_PARA_ERROR;
}

static at_ret_t peer_read_command(void)
{
    report_peer_status();
    return AT_RET_OK;
}

static at_ret_t peer_set_command(const void *arg)
{
    const e528h_pair_args_t *args = arg;
    if (args == NULL || args->first == NULL) {
        return AT_RET_CMD_PARA_ERROR;
    }
    if ((args->args_map & 2U) != 0U && (args->second == NULL || !ascii_eq_nocase(args->second, "SAVE"))) {
        return AT_RET_CMD_PARA_ERROR;
    }

    if (ascii_eq_nocase(args->first, "UNPAIR")) {
        if (!e528h_dap_sle_unpair_all()) {
            return AT_RET_CMD_PARA_ERROR;
        }
        report_peer_status();
        return AT_RET_OK;
    }
    if (ascii_eq_nocase(args->first, "ANY")) {
        if (!e528h_dap_sle_set_peer(NULL, true)) {
            return AT_RET_CMD_PARA_ERROR;
        }
        report_peer_status();
        return AT_RET_OK;
    }
    if (strlen(args->first) != 12U) {
        return AT_RET_CMD_PARA_ERROR;
    }
    uint8_t mac[6];
    if (!read_hex(args->first, mac, sizeof(mac)) || !e528h_dap_sle_set_peer(mac, true)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    report_peer_status();
    return AT_RET_OK;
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
    const e528h_pair_args_t *args = arg;
    if (args == NULL || args->first == NULL || (args->args_map & 2U) != 0U) {
        return AT_RET_CMD_PARA_ERROR;
    }
    uint32_t baudrate = 0U;
    if (!parse_u32_decimal(args->first, &baudrate)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    return bin_enter_with_baud(baudrate);
}

/* AT+E5WIFI=<ssid_hex>[,<key_hex|OPEN>[,SAVE]] — RAM only unless SAVE is explicit. */
static at_ret_t wifi_set_command(const void *arg)
{
    const e528h_wifi_args_t *args = arg;
    if (args == NULL || args->ssid_hex == NULL) {
        return AT_RET_CMD_PARA_ERROR;
    }
    bool persist = false;
    bool has_option = (args->args_map & 4U) != 0U;
    if ((has_option && args->save == NULL) ||
        !e528h_wifi_parse_save((args->args_map & 2U) != 0U ? args->key_hex : NULL,
                               has_option ? args->save : NULL, &persist)) {
        return AT_RET_CMD_PARA_ERROR;
    }
    char ssid[E528H_WIFI_SSID_MAX + 1U];
    char key[E528H_WIFI_KEY_MAX + 1U];
    key[0] = '\0';
    if (!decode_wifi_hex(args->ssid_hex, ssid, sizeof(ssid))) {
        return AT_RET_CMD_PARA_ERROR;
    }
    if ((args->args_map & 2U) != 0U && args->key_hex != NULL && args->key_hex[0] != '\0' &&
        !ascii_eq_nocase(args->key_hex, "OPEN") && !ascii_eq_nocase(args->key_hex, "SAVE")) {
        if (!decode_wifi_hex(args->key_hex, key, sizeof(key))) {
            (void)memset_s(key, sizeof(key), 0, sizeof(key));
            return AT_RET_CMD_PARA_ERROR;
        }
    }
    bool configured = e528h_dap_wifi_configure(ssid, key, persist);
    (void)memset_s(key, sizeof(key), 0, sizeof(key));
    return configured ? AT_RET_OK : AT_RET_CMD_PARA_ERROR;
}

static at_ret_t wifi_read_command(void)
{
    e528h_dap_wifi_report();
    return AT_RET_OK;
}

static at_ret_t wifi_clear_command(void)
{
    return e528h_dap_wifi_clear_saved() ? AT_RET_OK : AT_RET_CMD_PARA_ERROR;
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

static const at_para_parse_syntax_t g_pair_syntax[] = {
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 0,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH,
        .offset = offsetof(e528h_pair_args_t, first),
        .entry.string.max_length = DAP_ARG_MAX_SIZE,
    },
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 1,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH | AT_SYNTAX_ATTR_OPTIONAL,
        .offset = offsetof(e528h_pair_args_t, second),
        .entry.string.max_length = DAP_ARG_MAX_SIZE,
    },
};

static const at_para_parse_syntax_t g_wifi_syntax[] = {
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 0,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH,
        .offset = offsetof(e528h_wifi_args_t, ssid_hex),
        .entry.string.max_length = 2U * E528H_WIFI_SSID_MAX,
    },
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 0,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH | AT_SYNTAX_ATTR_OPTIONAL,
        .offset = offsetof(e528h_wifi_args_t, key_hex),
        .entry.string.max_length = 2U * E528H_WIFI_KEY_MAX,
    },
    {
        .type = AT_SYNTAX_TYPE_STRING,
        .last = 1,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH | AT_SYNTAX_ATTR_OPTIONAL,
        .offset = offsetof(e528h_wifi_args_t, save),
        .entry.string.max_length = DAP_ARG_MAX_SIZE,
    },
};

static const at_cmd_entry_t g_dap_commands[] = {
#ifdef E528H_RF_LAB
    {
        .name = "E5PWR",
        .cmd_id = DAP_PWR_AT_COMMAND_ID,
        .syntax = g_pair_syntax,
        .set = power_set_command,
        .read = power_read_command,
    },
#endif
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
        .name = "E5STAT",
        .cmd_id = DAP_STAT_AT_COMMAND_ID,
        .read = stat_read_command,
    },
    {
        .name = "E5MODE",
        .cmd_id = DAP_MODE_AT_COMMAND_ID,
        .syntax = g_pair_syntax,
        .set = mode_set_command,
        .read = mode_read_command,
    },
    {
        .name = "E5PEER",
        .cmd_id = DAP_PEER_AT_COMMAND_ID,
        .syntax = g_pair_syntax,
        .set = peer_set_command,
        .read = peer_read_command,
    },
    {
        .name = "E5BIN",
        .cmd_id = DAP_BIN_AT_COMMAND_ID,
        .syntax = g_pair_syntax,
        .cmd = bin_cmd_command,
        .set = bin_set_command,
        .read = bin_read_command,
    },
    {
        .name = "E5WIFI",
        .cmd_id = DAP_WIFI_AT_COMMAND_ID,
        .syntax = g_wifi_syntax,
        .cmd = wifi_clear_command,
        .set = wifi_set_command,
        .read = wifi_read_command,
    },
    {
        .name = "E5SCAN",
        .cmd_id = DAP_SCAN_AT_COMMAND_ID,
        .syntax = g_pair_syntax,
        .cmd = scan_cmd_command,
        .set = scan_set_command,
        .read = scan_read_command,
    },
    {
        .name = "E5ID",
        .cmd_id = DAP_ID_AT_COMMAND_ID,
        .syntax = g_pair_syntax,
        .cmd = id_cmd_command,
        .set = id_set_command,
    },
    {
        .name = "E5VER",
        .cmd_id = DAP_VER_AT_COMMAND_ID,
        .read = ver_read_command,
    },
};

void e528h_dap_at_start(void)
{
    if (uapi_at_cmd_table_register(g_dap_commands, sizeof(g_dap_commands) / sizeof(g_dap_commands[0]),
                                  sizeof(e528h_wifi_args_t)) == 0 && !e528h_uart_bridge_suppress_logs()) {
        osal_printk("E528H Near-DAP ready: 3-mode symmetric SLE, BOOT=IO03, pkt=%u\r\n", (unsigned)DAP_PACKET_SIZE);
    }
}
