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
#include "core/arbiter.h"
#include "core/session.h"
#include "transport/sle_state.h"
#include "DAP_config.h"

#define DAP_AT_MAX_PACKET_SIZE 64U
#define E528H_STREAM_MAX_PAYLOAD 1452U
#define E528H_STREAM_DEFAULT_BATCH_BYTES 1200U
#define E528H_STREAM_TX_HEADROOM 8U
#define E528H_STREAM_TX_TAILROOM 2U
#define E528H_STREAM_MAX_VARS 48U

#if defined(__has_include)
#if __has_include("e528h_build_info.h")
#include "e528h_build_info.h"
#endif
#endif

#ifndef E528H_FW_VERSION_MAJOR
#define E528H_FW_VERSION_MAJOR 0U
#endif
#ifndef E528H_FW_VERSION_MINOR
#define E528H_FW_VERSION_MINOR 4U
#endif
#ifndef E528H_FW_VERSION_PATCH
#define E528H_FW_VERSION_PATCH 0U
#endif
#ifndef E528H_FW_VERSION_STR
#define E528H_FW_VERSION_STR "0.4.0"
#endif
#ifndef E528H_FW_GIT_SHA
#define E528H_FW_GIT_SHA "unknown"
#endif

#define E528H_FEAT_NRESET (1U << 0U)
#define E528H_FEAT_TIMESTAMP (1U << 1U)
#define E528H_FEAT_ATOMIC_CMD (1U << 2U)
#define E528H_FEAT_STREAM_MEM_OP (1U << 3U)
#define E528H_FEAT_WIFI_SAVE_DISC (1U << 4U)
#define E528H_FEAT_BIN_SELF_RECOVERY (1U << 5U)
#define E528H_FEAT_WIRED_SESSION_PAUSE (1U << 6U)
#define E528H_FEAT_HIGH_RATE_STOP_SAFE (1U << 7U)
#define E528H_FEAT_STREAM_MEM_BATCH (1U << 8U)
#define E528H_FEAT_SLE_RX_DMA (1U << 9U)
#define E528H_FEAT_SLE_RX_DMA_ACTIVE (1U << 10U) /* runtime status only */
#define E528H_FEAT_SESSION_PROFILE (1U << 11U)
#define E528H_FEAT_STREAM_AUTO_RATE (1U << 12U)
#define E528H_FEAT_WIFI_STATUS_FRAME (1U << 13U)
#define E528H_FEAT_MODE_SELECT (1U << 14U)
#define E528H_FEAT_SYMMETRIC_SLE (1U << 15U)
#define E528H_FW_FEATURES \
    (E528H_FEAT_NRESET | E528H_FEAT_TIMESTAMP | E528H_FEAT_ATOMIC_CMD | \
     E528H_FEAT_STREAM_MEM_OP | E528H_FEAT_WIFI_SAVE_DISC | E528H_FEAT_BIN_SELF_RECOVERY | \
     E528H_FEAT_WIRED_SESSION_PAUSE | E528H_FEAT_HIGH_RATE_STOP_SAFE | E528H_FEAT_STREAM_MEM_BATCH | \
     E528H_FEAT_SLE_RX_DMA | E528H_FEAT_SESSION_PROFILE | E528H_FEAT_STREAM_AUTO_RATE | \
     E528H_FEAT_WIFI_STATUS_FRAME | E528H_FEAT_MODE_SELECT | E528H_FEAT_SYMMETRIC_SLE)

#define E528H_SESSION_PROFILE_DEFAULT 0U
#define E528H_SESSION_PROFILE_FLASH 1U
#define E528H_SESSION_PROFILE_DEBUG_RTT 2U
#define E528H_SESSION_PROFILE_STREAM 3U
#define E528H_SESSION_PROFILE_MAX E528H_SESSION_PROFILE_STREAM

#define STREAM_SUBCMD_START 0x01U
#define STREAM_SUBCMD_STOP 0x02U
#define STREAM_SUBCMD_STATS 0x03U
#define STREAM_SUBCMD_MEM_OP 0x04U
#define STREAM_SUBCMD_MEM_OP_BATCH 0x05U

#define STREAM_STATUS_OK 0U
#define STREAM_STATUS_PARAM_ERR 1U
#define STREAM_STATUS_SWD_FAIL 2U
#define STREAM_STATUS_BUSY 3U
#define STREAM_STATUS_TIMER_FAIL 4U
#define STREAM_STATUS_STOP_TIMEOUT 5U
#define STREAM_STATUS_UNAVAILABLE 6U
#define STREAM_STATUS_VALUE_MISMATCH 7U

/* Symmetric SLE air-frame tags: top nibble defines direction & message class. */
#define SLE_TAG_KIND_MASK       0xF0000000U
#define SLE_TAG_DAP_REQ         0x10000000U
#define SLE_TAG_DAP_RSP         0x20000000U
#define SLE_TAG_STREAM_CTRL_REQ 0x30000000U
#define SLE_TAG_STREAM_CTRL_RSP 0x40000000U
#define SLE_TAG_STREAM_DATA     0x50000000U
#define SLE_TAG_LINK_CTRL       0x60000000U
#define SLE_TAG_UART_DATA       0x70000000U
#define SLE_TAG_UART_CTRL       0x80000000U

#define SLE_TAG_FLAG_NATIVE_DAP 0x08000000U
#define SLE_TAG_SEQ_MASK        0x00FFFFFFU
#define SLE_LINK_CTRL_READY     0x00000001U

#define SLE_UART_DIR_MASK       0x0F000000U
#define SLE_UART_DIR_FROM_UART0 0x01000000U /* PC UART0 RX -> peer target UART2 TX */
#define SLE_UART_DIR_FROM_UART2 0x02000000U /* Target UART2 RX -> peer PC UART0 TX */
#define SLE_UART_CTRL_PAUSE     0x00000001U
#define SLE_UART_CTRL_RESUME    0x00000002U

#define E528H_WIFI_SSID_MAX 32U
#define E528H_WIFI_KEY_MAX 64U
#define E528H_WIFI_IPV4_MAX 15U
#define E528H_SCAN_CACHE_MAX 12U

typedef enum {
    E528H_WIFI_STATE_OFF = 0,
    E528H_WIFI_STATE_JOINING = 1,
    E528H_WIFI_STATE_DHCP = 2,
    E528H_WIFI_STATE_READY = 3,
    E528H_WIFI_STATE_RETRY = 4,
    E528H_WIFI_STATE_UNAVAILABLE = 5,
} e528h_wifi_state_code_t;

typedef enum {
    E528H_WIFI_LED_OFF = 0,
    E528H_WIFI_LED_CONNECTING = 1,
    E528H_WIFI_LED_READY = 2,
    E528H_WIFI_LED_ALERT = 3,
} e528h_wifi_led_state_t;

typedef struct {
    uint8_t addr[6];
    int8_t rssi;
    bool peer_pinned;
    uint8_t pinned_addr[6];
    uint32_t age_ms;
} e528h_scan_entry_t;

typedef struct {
    e528h_sle_link_side_t link_side;
    bool sle_enabled;
    bool advertising;
    bool scanning;
    bool connecting;
    bool connected;
    bool link_ready;
    bool peer_pinned;
    uint8_t tx_phy;
    uint8_t mcs;
    uint16_t conn_interval;
    uint16_t mtu_size;
    int8_t link_rssi;
    uint8_t local_addr[6];
    uint8_t peer_addr[6];
    uint8_t pinned_addr[6];
} e528h_sle_status_t;

uint16_t e528h_dap_execute(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE],
                          e528h_dap_session_t session, bool native);
uint16_t e528h_dap_execute_capped(uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE],
                                 size_t max_rsp_capacity, e528h_dap_session_t session, bool native);
void e528h_dap_abort_transfer(e528h_dap_session_t session);
void e528h_dap_release_session(e528h_dap_session_t session);
void e528h_dap_release_all(void);
bool e528h_dap_session_is_current(e528h_dap_session_t session);
e528h_stream_sink_t e528h_dap_port_owner(void);
void e528h_dap_get_arbiter_snapshot(e528h_arbiter_snapshot_t *snap_out);
bool e528h_dap_acquire_port_for_stream(e528h_dap_session_t session);
void e528h_dap_release_port_for_stream(e528h_dap_session_t session, bool keep_connected, bool aborted);
void e528h_dap_abort_stream_start(e528h_dap_session_t session);

void e528h_dap_gpio_init_boot_button(void);
bool e528h_dap_gpio_read_boot_button(void);
void e528h_dap_gpio_config_uart2(bool enable);

bool e528h_dap_led_init(void);
void e528h_dap_led_poll(void);
void e528h_dap_led_note_command(e528h_stream_sink_t sink, uint8_t command);
void e528h_dap_led_note_dap_result(uint8_t command, const uint8_t *response, uint16_t response_size);
void e528h_dap_led_note_stream(e528h_stream_sink_t sink);
void e528h_dap_led_note_error(void);
void e528h_dap_led_clear_error(void);
void e528h_dap_led_clear_activity(e528h_stream_sink_t sink);
void e528h_dap_led_identify(uint32_t duration_ms);

void e528h_dap_reboot_now(void);

e528h_mode_t e528h_dap_mode(void);
bool e528h_dap_apply_mode(e528h_mode_t mode, bool persist);
/* Hold a reservation across configuration writes and radio changes. */
bool e528h_dap_begin_mode_change(void);
void e528h_dap_end_mode_change(void);
bool e528h_dap_apply_reserved_mode(e528h_mode_t mode, bool persist);
bool e528h_dap_mode_changing(void);
bool e528h_dap_stream_busy(void);
bool e528h_dap_bin_mode_busy(void);
void e528h_dap_enter_mode_from_button(e528h_mode_t target_mode);

void e528h_dap_wifi_start(void);
void e528h_dap_wifi_set_enabled(bool enable);
bool e528h_dap_wifi_configure(const char *ssid, const char *key, bool persist);
bool e528h_dap_wifi_clear_saved(void);
void e528h_dap_wifi_report(void);
void e528h_dap_wifi_get_snapshot(uint8_t *state_out, int8_t *rssi_out, bool *saved_out, uint8_t ip_out[4],
                                 char *ssid_out, size_t ssid_cap);
bool e528h_dap_wifi_ready(void);
e528h_wifi_led_state_t e528h_dap_wifi_led_state(void);
uint64_t e528h_dap_wifi_last_rx_us(void);
bool e528h_dap_wifi_session_is_current(uint32_t generation);
void e528h_dap_wifi_set_stream_active(bool active);
bool e528h_dap_wifi_send_stream_batch(uint32_t generation, uint8_t *const *payloads, const uint16_t *seqs,
                                      const uint16_t *sizes, size_t count, const volatile bool *abort_flag);

void e528h_dap_sle_start(void);
bool e528h_dap_sle_enable_step(void);
void e528h_dap_sle_watchdog_poll(void);
bool e528h_dap_sle_set_enabled(bool enable);
bool e528h_dap_sle_load_nv_config(e528h_nv_config_t *cfg_out);
bool e528h_dap_sle_save_nv_mode(e528h_mode_t mode);
bool e528h_dap_sle_link_ready(void);
bool e528h_dap_sle_peer_session_is_current(uint32_t generation);
uint64_t e528h_dap_sle_last_rx_us(void);
uint16_t e528h_dap_sle_exchange(const uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE]);
void e528h_dap_sle_set_async_mode(bool enable);
void e528h_dap_sle_restart_link(void);
uint32_t e528h_dap_sle_link_generation(void);
uint16_t e528h_dap_sle_stream_limit(uint32_t generation);
bool e528h_dap_sle_send_async(uint32_t seq, const uint8_t *packet, size_t size);
bool e528h_dap_sle_recv_async(uint32_t *seq, uint8_t response[DAP_PACKET_SIZE], uint16_t *rsp_len, uint32_t timeout_ms);
bool e528h_dap_sle_send_stream(uint32_t generation, uint16_t seq, uint8_t *payload, uint16_t size,
                               uint32_t *credit_waits_out, uint32_t *credit_wait_us_out,
                               const volatile bool *abort_flag);
bool e528h_dap_sle_send_uart_data(uint32_t dir_flag, const uint8_t *data, uint16_t len);
bool e528h_dap_sle_send_uart_ctrl(uint32_t ctrl_op);
bool e528h_dap_sle_set_conn_interval(uint16_t interval_slots);
void e528h_dap_sle_set_stream_interval_boost(bool active);
void e528h_dap_sle_set_stream_interval_boost_for(bool active, uint32_t link_gen, uint32_t stream_token);
void e528h_dap_sle_ensure_param_settled(bool force_restore_now);
bool e528h_dap_sle_set_rate_policy(uint8_t mode, uint8_t fixed_tier);
bool e528h_dap_sle_set_flash_freeze(bool frozen);
void e528h_dap_sle_set_session_profile(uint8_t profile, bool rx_dma_active);
void e528h_dap_sle_set_active_stream_sid(uint16_t sid, uint32_t link_gen);
void e528h_dap_sle_on_stream_stop_confirmed(uint32_t link_gen);
void e528h_dap_sle_ensure_rate_recovered(void);
bool e528h_dap_sle_set_peer(const uint8_t *addr, bool persist);
bool e528h_dap_sle_unpair_all(void);
void e528h_dap_sle_get_status(e528h_sle_status_t *status);
size_t e528h_dap_sle_get_scan_cache(e528h_scan_entry_t *out, size_t max_entries);
bool e528h_dap_sle_active_scan(uint32_t duration_ms);

typedef void (*e528h_at_job_fn_t)(void);

void e528h_dap_bin_start(void);
bool e528h_dap_bin_submit_at_job(e528h_at_job_fn_t fn);
bool e528h_dap_bin_schedule_enter(uint32_t baudrate);
void e528h_dap_bin_force_exit(void);
bool e528h_dap_bin_is_active(void);
bool e528h_dap_bin_enter_pending(void);
bool e528h_dap_bin_wired_active(void);
bool e528h_dap_bin_wired_session_is_current(uint32_t generation);
uint64_t e528h_dap_bin_last_rx_us(void);
uint32_t e528h_dap_bin_get_baudrate(void);
bool e528h_dap_bin_push_stream_data(uint16_t seq, const uint8_t *payload, uint16_t len);
bool e528h_dap_bin_send_stream(uint16_t seq, const uint8_t *payload, uint16_t len, const volatile bool *abort_flag);
void e528h_dap_bin_reset_stream_tx(void);
void e528h_dap_bin_abort_stream_tx(void);
bool e528h_dap_bin_stream_tx_idle(void);
bool e528h_dap_bin_stream_available(void);
bool e528h_dap_bin_rx_pending(void);
void e528h_dap_bin_sle_disconnected(void);
uint16_t e528h_dap_build_live_status(uint8_t *out);

void e528h_dap_stream_start_tasks(void);
uint16_t e528h_dap_stream_handle_ctrl(const uint8_t *req, uint16_t req_len,
                                      uint8_t rsp[DAP_PACKET_SIZE], e528h_dap_session_t session);
void e528h_dap_stream_request_stop(e528h_dap_session_t session);
void e528h_dap_stream_request_graceful_stop(e528h_dap_session_t session);
bool e528h_dap_stream_force_stop(e528h_dap_session_t session);
void e528h_dap_stream_force_stop_all(void);
bool e528h_dap_stream_is_ready(void);
bool e528h_dap_stream_session_active(e528h_dap_session_t session);
e528h_stream_sink_t e528h_dap_stream_running_sink(void);

#endif
