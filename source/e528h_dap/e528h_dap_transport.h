/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_DAP_TRANSPORT_H
#define E528H_DAP_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "DAP_config.h"

#define DAP_AT_MAX_PACKET_SIZE 64U
#define E528H_WIFI_SSID_MAX 32U
#define E528H_WIFI_KEY_MAX 64U
#define E528H_WIFI_IPV4_MAX 15U

typedef enum {
    E528H_BOOT_AUTO = 0,
    E528H_BOOT_HOST = 1,
    E528H_BOOT_TARGET = 2,
} e528h_boot_mode_t;

typedef enum {
    E528H_ROLE_TARGET = 0,
    E528H_ROLE_HOST = 1,
} e528h_active_role_t;

typedef struct {
    e528h_boot_mode_t saved_mode;
    e528h_boot_mode_t runtime_mode;
    e528h_active_role_t active_role;
    bool sle_enabled;
    bool advertising;
    bool scanning;
    bool connected;
    bool host_ready;
    bool peer_pinned;
    uint8_t tx_phy;
    uint8_t mcs;
    uint16_t conn_interval;
    uint16_t mtu_size;
    uint8_t local_addr[6];
    uint8_t peer_addr[6];
    uint8_t pinned_addr[6];
} e528h_sle_status_t;

uint16_t e528h_dap_execute(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE]);
void e528h_dap_reset_local_port(void);
uint16_t e528h_dap_execute_wifi(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE]);
void e528h_dap_release_wifi_port(void);
void e528h_dap_wifi_start(void);
bool e528h_dap_wifi_configure(const char *ssid, const char *key, const char *peer_ipv4);
void e528h_dap_wifi_stop(void);
void e528h_dap_wifi_report(void);

void e528h_dap_sle_start(void);
void e528h_dap_sle_set_wifi_busy(bool busy);
uint16_t e528h_dap_sle_exchange(const uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE]);
void e528h_dap_sle_set_async_mode(bool enable);
bool e528h_dap_sle_send_async(uint32_t seq, const uint8_t *packet, size_t size);
bool e528h_dap_sle_recv_async(uint32_t *seq, uint8_t response[DAP_PACKET_SIZE], uint16_t *rsp_len, uint32_t timeout_ms);
bool e528h_dap_sle_set_conn_interval(uint16_t interval_slots);
bool e528h_dap_sle_set_mode(e528h_boot_mode_t mode, bool persist);
bool e528h_dap_sle_set_peer(const uint8_t *addr, bool persist);
bool e528h_dap_sle_unpair_all(void);
void e528h_dap_sle_get_status(e528h_sle_status_t *status);

void e528h_dap_bin_start(void);
bool e528h_dap_bin_schedule_enter(uint32_t baudrate);
bool e528h_dap_bin_is_active(void);
uint32_t e528h_dap_bin_get_baudrate(void);

#endif
