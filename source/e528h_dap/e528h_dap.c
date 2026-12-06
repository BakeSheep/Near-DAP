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

#define DAP_MAX_RETRIES 100U
#define DAP_TAG_HEX_SIZE 4U
#define DAP_MAX_HEX_SIZE (DAP_TAG_HEX_SIZE + 2U * DAP_AT_MAX_PACKET_SIZE)
#define DAP_ROLE_ARG_MAX_SIZE 24U
#define DAP_BIN_DEFAULT_BAUD 2000000U
#define DAP_AT_COMMAND_ID 0x7DEAU
#define DAP_SLE_AT_COMMAND_ID 0x7DEBU
#define DAP_ROLE_AT_COMMAND_ID 0x7DECU
#define DAP_PEER_AT_COMMAND_ID 0x7DEDU
#define DAP_BIN_AT_COMMAND_ID 0x7DEEU
#define DAP_WIFI_AT_COMMAND_ID 0x7DEFU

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
} e528h_wifi_args_t;

static osal_mutex g_dap_mutex;
static bool g_dap_mutex_ready;
static bool g_wifi_owns_port;
static uint8_t g_at_packet[DAP_PACKET_SIZE];
static uint8_t g_at_response[DAP_PACKET_SIZE];
static char g_at_line[sizeof("+E5DAP:") - 1U + DAP_MAX_HEX_SIZE + sizeof("\r\n")];

static uint16_t get_u16(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8U);
}

static bool validate_transfer(const uint8_t *packet, size_t size)
{
    size_t index = 3;
    size_t response_size = 3;
    if (size < index) {
        return false;
    }
    for (uint8_t i = 0; i < packet[2]; i++) {
        if (index >= size) {
            return false;
        }
        uint8_t op = packet[index++];
        if ((op & DAP_TRANSFER_RnW) == 0U || (op & DAP_TRANSFER_MATCH_VALUE) != 0U) {
            index += 4;
        } else {
            response_size += 4;
        }
    }
    return index == size && response_size <= DAP_PACKET_SIZE;
}

static bool validate_swd_sequence(const uint8_t *packet, size_t size)
{
    size_t index = 2;
    size_t response_size = 2;
    if (size < index) {
        return false;
    }
    for (uint8_t i = 0; i < packet[1]; i++) {
        if (index >= size) {
            return false;
        }
        uint8_t op = packet[index++];
        uint8_t count = op & SWD_SEQUENCE_CLK;
        size_t bytes = count == 0 ? 8U : (count + 7U) / 8U;
        if ((op & SWD_SEQUENCE_DIN) != 0U) {
            response_size += bytes;
        } else {
            index += bytes;
        }
    }
    return index == size && response_size <= DAP_PACKET_SIZE;
}

/* The Arm dispatcher expects complete USB packets. Validate command lengths and
 * response capacity before handing a command to it. */
static bool validate_command(const uint8_t *packet, size_t size)
{
    switch (packet[0]) {
        case ID_DAP_Info:
        case ID_DAP_Connect:
        case ID_DAP_SWD_Configure:
            return size == 2;
        case ID_DAP_Disconnect:
        case ID_DAP_ResetTarget:
            return size == 1;
        case ID_DAP_HostStatus:
        case ID_DAP_Delay:
            return size == 3;
        case ID_DAP_SWJ_Pins:
            return size == 7;
        case ID_DAP_SWJ_Clock:
            return size == 5;
        case ID_DAP_WriteABORT:
            return size == 6;
        case ID_DAP_TransferConfigure:
            return size == 6;
        case ID_DAP_SWJ_Sequence:
            return size >= 2 && size == 2U + (packet[1] == 0U ? 32U : (packet[1] + 7U) / 8U);
        case ID_DAP_Transfer:
            return validate_transfer(packet, size);
        case ID_DAP_TransferBlock: {
            if (size < 5) {
                return false;
            }
            size_t data_size = 4U * get_u16(packet + 2);
            if ((packet[4] & DAP_TRANSFER_RnW) != 0U) {
                return size == 5 && data_size + 4U <= DAP_PACKET_SIZE;
            }
            return size == 5U + data_size;
        }
        case ID_DAP_SWD_Sequence:
            return validate_swd_sequence(packet, size);
        default:
            return false;
    }
}

static void cap_retry_count(uint8_t *value)
{
    if (get_u16(value) > DAP_MAX_RETRIES) {
        value[0] = DAP_MAX_RETRIES;
        value[1] = 0;
    }
}

void e528h_dap_reset_local_port(void)
{
    if (g_dap_mutex_ready) {
        (void)osal_mutex_lock(&g_dap_mutex);
    }
    if (!g_wifi_owns_port) {
        DAP_Setup();
    }
    if (g_dap_mutex_ready) {
        osal_mutex_unlock(&g_dap_mutex);
    }
}

void e528h_dap_release_wifi_port(void)
{
    (void)osal_mutex_lock(&g_dap_mutex);
    if (g_wifi_owns_port) {
        DAP_Setup();
        g_wifi_owns_port = false;
    }
    osal_mutex_unlock(&g_dap_mutex);
}

static uint16_t execute_packet(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE], bool wifi)
{
    response[0] = ID_DAP_Invalid;
    if (size == 0 || size > DAP_PACKET_SIZE || !validate_command(packet, size)) {
        return 1U;
    }
    if (packet[0] == ID_DAP_TransferConfigure) {
        cap_retry_count(packet + 2);
        cap_retry_count(packet + 4);
    }
    if (g_dap_mutex_ready) {
        (void)osal_mutex_lock(&g_dap_mutex);
    }
    uint16_t response_size = 1U;
    bool port_in_use = wifi ? (!g_wifi_owns_port && DAP_Data.debug_port != DAP_PORT_DISABLED) : g_wifi_owns_port;
    if (packet[0] == ID_DAP_Info || !port_in_use) {
        if (wifi && packet[0] != ID_DAP_Info) {
            g_wifi_owns_port = true;
        }
        response_size = (uint16_t)DAP_ProcessCommand(packet, response);
    }
    if (g_dap_mutex_ready) {
        osal_mutex_unlock(&g_dap_mutex);
    }
    return response_size;
}

uint16_t e528h_dap_execute(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE])
{
    return execute_packet(packet, size, response, false);
}

uint16_t e528h_dap_execute_wifi(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE])
{
    return execute_packet(packet, size, response, true);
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
    uint8_t tag[2];
    size_t size = (hex_size - DAP_TAG_HEX_SIZE) / 2U;
    if (!read_hex(args->hex, tag, sizeof(tag)) || !read_hex(args->hex + DAP_TAG_HEX_SIZE, g_at_packet, size)) {
        return AT_RET_CMD_PARA_ERROR;
    }

    uint16_t response_size;
    if (wireless) {
        response_size = e528h_dap_sle_exchange(g_at_packet, size, g_at_response);
    } else {
        response_size = e528h_dap_execute(g_at_packet, size, g_at_response);
    }
    if (response_size == 0) {
        char error[] = "+E5DAPERR:0000,SLE_LINK\r\n";
        for (size_t i = 0; i < DAP_TAG_HEX_SIZE; i++) {
            error[sizeof("+E5DAPERR:") - 1U + i] = ascii_upper(args->hex[i]);
        }
        uapi_at_report(error);
        return AT_RET_OK;
    }
    /* Cap DAP_Info(PacketSize/PacketCount) over legacy ASCII AT so AT clients stay within AT limits. */
    if (g_at_packet[0] == ID_DAP_Info && size == 2U && g_at_response[0] == ID_DAP_Info) {
        if (g_at_packet[1] == DAP_ID_PACKET_SIZE && response_size == 4U && g_at_response[1] == 2U) {
            g_at_response[2] = (uint8_t)(DAP_AT_MAX_PACKET_SIZE & 0xFFU);
            g_at_response[3] = (uint8_t)((DAP_AT_MAX_PACKET_SIZE >> 8U) & 0xFFU);
        } else if (g_at_packet[1] == DAP_ID_PACKET_COUNT && response_size == 3U && g_at_response[1] == 1U) {
            g_at_response[2] = 1U;
        }
    }
    if (response_size > DAP_AT_MAX_PACKET_SIZE) {
        return AT_RET_CMD_PARA_ERROR;
    }

    static const char alphabet[] = "0123456789ABCDEF";
    size_t offset = sizeof("+E5DAP:") - 1U;
    (void)memcpy(g_at_line, "+E5DAP:", offset);
    for (size_t i = 0; i < DAP_TAG_HEX_SIZE; i++) {
        g_at_line[offset++] = ascii_upper(args->hex[i]);
    }
    for (uint16_t i = 0; i < response_size; i++) {
        g_at_line[offset++] = alphabet[g_at_response[i] >> 4U];
        g_at_line[offset++] = alphabet[g_at_response[i] & 15U];
    }
    (void)memcpy(g_at_line + offset, "\r\n", sizeof("\r\n"));
    uapi_at_report(g_at_line);
    return AT_RET_OK;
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
    if (!e528h_dap_bin_schedule_enter(baudrate)) {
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
    char ssid[E528H_WIFI_SSID_MAX + 1U];
    char key[E528H_WIFI_KEY_MAX + 1U];
    bool configured = args != NULL && decode_wifi_arg(args->ssid_hex, ssid, sizeof(ssid)) &&
                      decode_wifi_arg(args->key_hex, key, sizeof(key)) &&
                      e528h_dap_wifi_configure(ssid, key, args->peer_ipv4);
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
        .last = 1,
        .attribute = AT_SYNTAX_ATTR_MAX_LENGTH,
        .offset = offsetof(e528h_wifi_args_t, peer_ipv4),
        .entry.string.max_length = E528H_WIFI_IPV4_MAX,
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
};

static void e528h_dap_entry(void)
{
    if (osal_mutex_init(&g_dap_mutex) == OSAL_SUCCESS) {
        g_dap_mutex_ready = true;
    }
    e528h_dap_reset_local_port();
    if (g_dap_mutex_ready) {
        e528h_dap_wifi_start();
    }
    if (uapi_at_cmd_table_register(g_dap_commands, sizeof(g_dap_commands) / sizeof(g_dap_commands[0]),
                                  sizeof(e528h_wifi_args_t)) == 0) {
        osal_printk("E528H Near-DAP unified ready: SWDIO RX1, SWCLK IO12, pkt=%u\r\n", (unsigned)DAP_PACKET_SIZE);
    }
    e528h_dap_bin_start();
    e528h_dap_sle_start();
}

app_run(e528h_dap_entry);
