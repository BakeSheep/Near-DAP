/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stddef.h>
#include <string.h>
#include "e528h_dap_transport.h"
#include "transport/link_policy.h"
#include "transport/sle_state.h"
#include "transport/uart0.h"
#include "DAP.h"
#include "efuse.h"
#include "los_task.h"
#include "los_tick.h"
#include "nv.h"
#include "sle_connection_manager.h"
#include "sle_device_discovery.h"
#include "sle_errcode.h"
#include "sle_ssap_client.h"
#include "sle_ssap_server.h"
#include "sle_transmition_manager.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "timer.h"

/* 1500-byte MTU + DLE lets 1024-byte CMSIS-DAP packets travel in a single SLE air frame. */
#define SLE_DAP_MTU 1500U
#define SLE_DAP_MIN_MTU (DAP_PACKET_SIZE + sizeof(uint32_t) + 8U)
#define SLE_DAP_INTERVAL 0x0CU
#define SLE_DAP_STREAM_INTERVAL 0x20U /* 4.00 ms high-throughput autonomous streaming interval */
#define SLE_CREDIT_WAIT_STEP_US 400U
#define SLE_STREAM_LED_REFRESH_US 500000ULL
#define SLE_DAP_QUEUE_DEPTH 8U
#define SLE_DAP_SUPERVISION_TIMEOUT 0x12CU /* 3.0 s (300 * 10 ms) to survive brief through-wall RF fades */
#define SLE_DAP_RSSI_POLL_US 2000000ULL
#define SLE_DAP_STREAM_RSSI_POLL_US 4000000ULL
#define SLE_DAP_RATE_EVAL_US 2000000ULL
#define SLE_CTRL_REPLY_RETRY_BUDGET_US 600000ULL
#define SLE_INTV_BOOST_WAIT_MS 250U
#define SLE_INTV_RESTORE_WAIT_MS 150U
#define SLE_DAP_NO_CONNECTION UINT16_MAX
#define SLE_DAP_REPLY_MS 1000U
#define SLE_DAP_PROMOTE_WAIT_MS 2200U
#define SLE_DAP_LINK_WAIT_MS 250U
#define SLE_DAP_STACK_WAIT_MS 2500U
#define SLE_DAP_TEARDOWN_WAIT_MS 400U
#define SLE_DAP_CONNECT_TIMEOUT_MS 1500U
#define SLE_DAP_HANDSHAKE_TIMEOUT_MS 2000U
#define SLE_DAP_PEER_BACKOFF_SLOTS 4U
#define SLE_DAP_PEER_BACKOFF_MS 3000U
#define SLE_DAP_SELECT_WINDOW_MS 250U
#define SLE_DAP_SCAN_CACHE_TTL_MS 30000U
#define SLE_DAP_IDLE_RECOVERY_POLLS 10U
#define SLE_DAP_INIT_SCAN_INTERVAL 100U
#define SLE_DAP_INIT_SCAN_WINDOW 80U
#define SLE_DAP_ADV_HANDLE 1U
#define SLE_DAP_ADV_DISCOVERY_LEVEL 0x01U
#define SLE_DAP_ADV_COMPLETE_UUIDS 0x06U
#define SLE_DAP_ADV_TX_POWER_LEVEL 0x0CU
#define SLE_DAP_ADV_MANUF_DATA 0xFFU
#define SLE_DAP_ADV_MANUF_MAGIC_0 0xE5U
#define SLE_DAP_ADV_MANUF_MAGIC_1 0x28U
#define SLE_DAP_ADV_PINNED_DATA_LEN (2U + SLE_ADDR_LEN)
#define SLE_DAP_ADV_TX_POWER 20

#define SLE_PAUSE_WIRED_STREAM  E528H_SLE_PAUSE_WIRED_STREAM
#define SLE_PAUSE_WIFI_TARGET   E528H_SLE_PAUSE_WIFI_TARGET
#define SLE_PAUSE_WIRED_DAP     E528H_SLE_PAUSE_WIRED_DAP
#define SLE_PAUSE_WIRED_SESSION E528H_SLE_PAUSE_WIRED_SESSION

#define E528H_NV_KEY_CONFIG 0x5280U
#define E528H_NV_MAGIC 0x4E444150U /* "NDAP" */
#define E528H_NV_VERSION 1U
#define E528H_DIE_ID_LEN 20U

#define SLE_LOG(fmt, ...)                      \
    do {                                       \
        if (!e528h_dap_bin_is_active()) {      \
            osal_printk(fmt, ##__VA_ARGS__);   \
        }                                      \
    } while (0)

typedef struct {
    uint32_t sequence;
    uint8_t packet[DAP_PACKET_SIZE];
} sle_dap_frame_t;

typedef struct {
    uint32_t connection_epoch;
    uint16_t conn_id;
    uint16_t packet_size;
    sle_dap_frame_t frame;
} sle_dap_request_t;

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t boot_mode;
    uint8_t peer_pinned;
    uint8_t reserved;
    uint8_t peer_addr[SLE_ADDR_LEN];
    uint8_t pad[2];
} e528h_nv_config_t;

static const sle_uuid_t g_service_uuid = {
    .len = SLE_UUID_LEN,
    .uuid = {0xD7, 0x25, 0x38, 0xB1, 0x0E, 0xEF, 0x4C, 0xC1, 0xB4, 0x3F, 0xBD, 0x52, 0xE5, 0x28, 0x00, 0x01},
};

static const sle_uuid_t g_property_uuid = {
    .len = SLE_UUID_LEN,
    .uuid = {0xD7, 0x25, 0x38, 0xB1, 0x0E, 0xEF, 0x4C, 0xC1, 0xB4, 0x3F, 0xBD, 0x52, 0xE5, 0x28, 0x00, 0x02},
};

extern uint8_t gle_tx_acb_data_num_get(void);

static osal_mutex g_role_mutex;
static bool g_role_mutex_ready;
static osal_mutex g_exchange_mutex;
static bool g_exchange_mutex_ready;
static osal_mutex g_target_tx_mutex;
static bool g_target_tx_mutex_ready;
static unsigned long g_host_replies;
static unsigned long g_target_requests;

static sle_dap_request_t g_rx_req_scratch;
static sle_dap_request_t g_tgt_req_buf;
static sle_dap_frame_t g_tgt_reply_buf;
static sle_dap_frame_t g_host_tx_frame;
static sle_dap_frame_t g_host_rx_frame;
static sle_dap_frame_t g_async_rx_frame;

_Static_assert(E528H_STREAM_TX_HEADROOM >= sizeof(uint32_t),
               "Stream TX headroom must fit SLE stream tag");
_Static_assert(E528H_SLE_PHY_1M == SLE_PHY_1M && E528H_SLE_PHY_2M == SLE_PHY_2M && E528H_SLE_PHY_4M == SLE_PHY_4M,
               "SLE PHY constants must match WS63 SDK");
_Static_assert(E528H_SLE_PILOT_4_TO_1 == SLE_PHY_PILOT_DENSITY_4_TO_1 &&
                   E528H_SLE_PILOT_8_TO_1 == SLE_PHY_PILOT_DENSITY_8_TO_1 &&
                   E528H_SLE_PILOT_16_TO_1 == SLE_PHY_PILOT_DENSITY_16_TO_1,
               "SLE pilot density constants must match WS63 SDK");
_Static_assert(E528H_SLE_MCS_04 == SLE_MCS_04 && E528H_SLE_MCS_06 == SLE_MCS_06 &&
                   E528H_SLE_MCS_08 == SLE_MCS_08 && E528H_SLE_MCS_10 == SLE_MCS_10,
               "SLE MCS constants must match WS63 SDK");

typedef struct {
    bool valid;
    sle_addr_t addr;
    uint64_t until_us;
} sle_peer_backoff_t;

typedef struct {
    bool valid;
    uint8_t addr[SLE_ADDR_LEN];
    int8_t rssi;
    bool peer_pinned;
    uint8_t pinned_addr[SLE_ADDR_LEN];
    uint64_t seen_us;
} sle_scan_cache_slot_t;

static sle_peer_backoff_t g_peer_backoff[SLE_DAP_PEER_BACKOFF_SLOTS];
static sle_scan_cache_slot_t g_scan_cache[E528H_SCAN_CACHE_MAX];
static uint64_t g_connect_deadline_us;
static e528h_sle_handshake_t g_handshake;
static bool g_select_active;
static uint64_t g_select_deadline_us;
static sle_addr_t g_select_best_addr;
static int8_t g_select_best_rssi = INT8_MIN;
static volatile bool g_discovery_scan_only;
static volatile uint32_t g_role_change_seq;
static volatile uint64_t g_last_sle_rx_us;
static volatile uint32_t g_host_reply_drops;
static volatile uint32_t g_target_req_drops;
static volatile uint32_t g_sle_ctrl_reply_pending;
static e528h_sle_rate_ctrl_t g_rate_ctrl;
static e528h_sle_air_seq_t g_host_air_seq;
static uint32_t g_rate_prev_rx_frames;
static uint32_t g_rate_prev_seq_gaps;
static uint32_t g_rate_prev_uart_drops;
static uint64_t g_rate_last_eval_us;
static volatile uint32_t g_link_rssi_seq;
static volatile uint64_t g_link_rssi_ts_us;

static void reset_rate_state_locked(uint32_t epoch)
{
    e528h_sle_rate_mode_t saved_mode = g_rate_ctrl.mode;
    uint8_t saved_fixed = g_rate_ctrl.fixed_tier;
    e528h_sle_rate_ctrl_reset(&g_rate_ctrl);
    e528h_sle_rate_ctrl_set_mode(&g_rate_ctrl, saved_mode, saved_fixed);
    e528h_sle_air_seq_reset(&g_host_air_seq, epoch, 0U);
    g_rate_prev_rx_frames = 0U;
    g_rate_prev_seq_gaps = 0U;
    g_rate_prev_uart_drops = 0U;
    g_rate_last_eval_us = 0ULL;
    g_link_rssi_seq = 0U;
    g_link_rssi_ts_us = 0ULL;
}

static sle_addr_t g_local_address;
static sle_addr_t g_peer_address;
static sle_addr_t g_pinned_address;
static bool g_peer_pinned;

static e528h_boot_mode_t g_saved_mode = E528H_BOOT_AUTO;
static e528h_boot_mode_t g_runtime_mode = E528H_BOOT_AUTO;
static volatile e528h_active_role_t g_active_role = E528H_ROLE_TARGET;
static volatile bool g_sle_enabled;
static volatile bool g_switching;
static e528h_sle_pause_state_t g_pause_state;
static volatile bool g_advertising;
static volatile bool g_scanning;
static volatile bool g_connecting;
static volatile bool g_host_ready;
static volatile bool g_async_mode;
static volatile uint16_t g_connection = SLE_DAP_NO_CONNECTION;
static volatile uint32_t g_connection_epoch;
static volatile uint8_t g_tx_phy = SLE_PHY_1M;
static volatile uint8_t g_mcs = SLE_MCS_04;
static volatile uint16_t g_conn_interval = SLE_DAP_INTERVAL;
static volatile uint16_t g_mtu_size;
static volatile int8_t g_link_rssi;
static volatile bool g_phy_fallback_tried;
static osal_semaphore g_intv_update_sem;
static bool g_intv_update_sem_ready;
static osal_semaphore g_phy_update_sem;
static bool g_phy_update_sem_ready;
static e528h_sle_param_ctrl_t g_param_ctrl;
static uint64_t g_last_stream_led_us;

static osal_semaphore g_sle_credit_sem;
static bool g_sle_credit_sem_ready;
static timer_handle_t g_sle_credit_timer;
static bool g_sle_credit_timer_ready;
static e528h_sle_credit_state_t g_credit_state;

static void sle_credit_wake_waiters(void)
{
    if (!g_sle_credit_sem_ready) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    uint32_t waiters = e528h_sle_credit_wake_all(&g_credit_state, false);
    osal_irq_restore(irq);
    while (waiters-- > 0U) {
        osal_sem_up(&g_sle_credit_sem);
    }
}

static void sle_credit_timer_cb(uintptr_t data)
{
    (void)data;
    unsigned int irq = osal_irq_lock();
    uint32_t waiters = e528h_sle_credit_wake_all(&g_credit_state, true);
    osal_irq_restore(irq);
    while (waiters-- > 0U) {
        osal_sem_up(&g_sle_credit_sem);
    }
}

static void sle_send_data_cbk(uint16_t conn_id, sle_link_qos_state_t link_state)
{
    if (conn_id == g_connection && link_state == SLE_QOS_IDLE && gle_tx_acb_data_num_get() != 0U) {
        sle_credit_wake_waiters();
    }
}

static void sle_wait_credit_step(uint32_t step_us)
{
    if (!g_sle_credit_sem_ready || !g_sle_credit_timer_ready) {
        osal_msleep(1U);
        return;
    }
    uint64_t start_us = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    bool need_arm = e528h_sle_credit_begin_wait(&g_credit_state);
    osal_irq_restore(irq);

    if (need_arm) {
        if (uapi_timer_start(g_sle_credit_timer, step_us, sle_credit_timer_cb, 0U) != ERRCODE_SUCC) {
            /* Roll back our own waiter count before waking any other waiters (FW-H12). */
            irq = osal_irq_lock();
            uint32_t others = e528h_sle_credit_timer_start_failed(&g_credit_state);
            osal_irq_restore(irq);
            while (others-- > 0U) {
                osal_sem_up(&g_sle_credit_sem);
            }
            osal_msleep(1U);
            return;
        }
    }
    if (osal_sem_down_timeout(&g_sle_credit_sem, 10U) != OSAL_SUCCESS) {
        irq = osal_irq_lock();
        bool stop_timer = e528h_sle_credit_wait_timeout(&g_credit_state);
        osal_irq_restore(irq);
        if (stop_timer) {
            (void)uapi_timer_stop(g_sle_credit_timer);
        }
    }
    /* Guard against premature timer/sem wakeups spinning E528hStrmTx (prio 11) and starving bt_sdk/E528hDapTgt. */
    if (e528h_sle_credit_should_yield(gle_tx_acb_data_num_get(), uapi_tcxo_get_us() - start_us, step_us)) {
        (void)LOS_TaskDelay(1U);
    }
}

static bool wait_sle_tx_credit(uint32_t max_ms)
{
    if (gle_tx_acb_data_num_get() != 0U) {
        return true;
    }
    uint64_t deadline = uapi_tcxo_get_us() + (uint64_t)max_ms * 1000ULL;
    while (gle_tx_acb_data_num_get() == 0U) {
        uint64_t now = uapi_tcxo_get_us();
        if (now >= deadline) {
            return false;
        }
        uint64_t rem = deadline - now;
        uint32_t step = (rem < SLE_CREDIT_WAIT_STEP_US) ? (uint32_t)rem : SLE_CREDIT_WAIT_STEP_US;
        if (step < 100U) {
            step = 100U;
        }
        sle_wait_credit_step(step);
    }
    return true;
}

static uint8_t g_client;
static uint8_t g_server;
static uint16_t g_host_property;
static uint16_t g_server_property;
static uint32_t g_sequence;

static bool same_address(const sle_addr_t *a, const sle_addr_t *b)
{
    return a != NULL && b != NULL && a->type == b->type && memcmp(a->addr, b->addr, sizeof(a->addr)) == 0;
}

static bool is_zero_mac(const uint8_t *mac)
{
    for (size_t i = 0; i < SLE_ADDR_LEN; i++) {
        if (mac[i] != 0) {
            return false;
        }
    }
    return true;
}

static bool is_valid_unicast_mac(const uint8_t *mac)
{
    return mac != NULL && !is_zero_mac(mac) && (mac[0] & 0x01U) == 0U;
}

static bool is_sle_radio_paused_for_role(e528h_active_role_t role)
{
    return e528h_sle_pause_is_paused(&g_pause_state, role == E528H_ROLE_TARGET);
}

static void sanitize_pinned_peer_against_local(void)
{
    unsigned int irq = osal_irq_lock();
    if (g_peer_pinned &&
        (!is_valid_unicast_mac(g_pinned_address.addr) ||
         (!is_zero_mac(g_local_address.addr) &&
          memcmp(g_pinned_address.addr, g_local_address.addr, SLE_ADDR_LEN) == 0))) {
        g_peer_pinned = false;
        (void)memset(&g_pinned_address, 0, sizeof(g_pinned_address));
    }
    osal_irq_restore(irq);
}

static void backoff_clear_all(void)
{
    unsigned int irq = osal_irq_lock();
    (void)memset(g_peer_backoff, 0, sizeof(g_peer_backoff));
    osal_irq_restore(irq);
}

static void backoff_record_peer(const sle_addr_t *addr, uint32_t duration_ms)
{
    if (addr == NULL || is_zero_mac(addr->addr)) {
        return;
    }
    uint64_t now = uapi_tcxo_get_us();
    uint64_t until = now + (uint64_t)duration_ms * 1000ULL;
    unsigned int irq = osal_irq_lock();
    if (g_peer_pinned) {
        osal_irq_restore(irq);
        return;
    }
    size_t victim = 0U;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < SLE_DAP_PEER_BACKOFF_SLOTS; i++) {
        if (g_peer_backoff[i].valid && same_address(&g_peer_backoff[i].addr, addr)) {
            g_peer_backoff[i].until_us = until;
            osal_irq_restore(irq);
            return;
        }
        if (!g_peer_backoff[i].valid || now >= g_peer_backoff[i].until_us) {
            victim = i;
            oldest = 0ULL;
        } else if (g_peer_backoff[i].until_us < oldest) {
            oldest = g_peer_backoff[i].until_us;
            victim = i;
        }
    }
    g_peer_backoff[victim].valid = true;
    g_peer_backoff[victim].addr = *addr;
    g_peer_backoff[victim].until_us = until;
    osal_irq_restore(irq);
}

static void scan_cache_record(const uint8_t addr[SLE_ADDR_LEN], int8_t rssi,
                              bool peer_pinned, const uint8_t pinned_addr[SLE_ADDR_LEN], uint64_t now)
{
    unsigned int irq = osal_irq_lock();
    size_t victim = 0U;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < E528H_SCAN_CACHE_MAX; i++) {
        if (g_scan_cache[i].valid && memcmp(g_scan_cache[i].addr, addr, SLE_ADDR_LEN) == 0) {
            victim = i;
            break;
        }
        if (!g_scan_cache[i].valid) {
            victim = i;
            oldest = 0ULL;
        } else if (g_scan_cache[i].seen_us < oldest) {
            oldest = g_scan_cache[i].seen_us;
            victim = i;
        }
    }
    bool updated_existing = g_scan_cache[victim].valid &&
                            memcmp(g_scan_cache[victim].addr, addr, SLE_ADDR_LEN) == 0;
    g_scan_cache[victim].valid = true;
    (void)memcpy(g_scan_cache[victim].addr, addr, SLE_ADDR_LEN);
    if (e528h_sle_rssi_is_valid(rssi)) {
        g_scan_cache[victim].rssi = rssi;
    } else if (!updated_existing) {
        g_scan_cache[victim].rssi = 0;
    }
    g_scan_cache[victim].peer_pinned = peer_pinned;
    if (peer_pinned) {
        (void)memcpy(g_scan_cache[victim].pinned_addr, pinned_addr, SLE_ADDR_LEN);
    } else {
        (void)memset(g_scan_cache[victim].pinned_addr, 0, SLE_ADDR_LEN);
    }
    g_scan_cache[victim].seen_us = now;
    osal_irq_restore(irq);
}

static bool backoff_is_active(const sle_addr_t *addr, uint64_t now)
{
    if (addr == NULL) {
        return false;
    }
    unsigned int irq = osal_irq_lock();
    if (g_peer_pinned) {
        osal_irq_restore(irq);
        return false;
    }
    bool active = false;
    for (size_t i = 0; i < SLE_DAP_PEER_BACKOFF_SLOTS; i++) {
        if (!g_peer_backoff[i].valid) {
            continue;
        }
        if (now >= g_peer_backoff[i].until_us) {
            g_peer_backoff[i].valid = false;
            continue;
        }
        if (same_address(&g_peer_backoff[i].addr, addr)) {
            active = true;
        }
    }
    osal_irq_restore(irq);
    return active;
}

static bool check_status(const char *operation, errcode_t status)
{
    if (status != ERRCODE_SUCC) {
        SLE_LOG("E528H SLE DAP: %s failed (0x%x)\r\n", operation, status);
        return false;
    }
    return true;
}

static bool is_valid_boot_mode(uint8_t value)
{
    return value == (uint8_t)E528H_BOOT_AUTO ||
           value == (uint8_t)E528H_BOOT_HOST ||
           value == (uint8_t)E528H_BOOT_TARGET;
}

static void load_nv_config(void)
{
    e528h_nv_config_t cfg = {0};
    uint16_t read_len = 0;
    if (uapi_nv_read(E528H_NV_KEY_CONFIG, sizeof(cfg), &read_len, (uint8_t *)&cfg) == ERRCODE_SUCC &&
        read_len == sizeof(cfg) && cfg.magic == E528H_NV_MAGIC && cfg.version == E528H_NV_VERSION &&
        is_valid_boot_mode(cfg.boot_mode)) {
        g_saved_mode = (e528h_boot_mode_t)cfg.boot_mode;
        g_runtime_mode = g_saved_mode;
        g_peer_pinned = (cfg.peer_pinned != 0U) && is_valid_unicast_mac(cfg.peer_addr);
        if (g_peer_pinned) {
            g_pinned_address.type = SLE_ADDRESS_TYPE_PUBLIC;
            (void)memcpy(g_pinned_address.addr, cfg.peer_addr, SLE_ADDR_LEN);
        } else {
            (void)memset(&g_pinned_address, 0, sizeof(g_pinned_address));
        }
    } else {
        g_saved_mode = E528H_BOOT_AUTO;
        g_runtime_mode = E528H_BOOT_AUTO;
        g_peer_pinned = false;
        (void)memset(&g_pinned_address, 0, sizeof(g_pinned_address));
    }
    g_active_role = (g_runtime_mode == E528H_BOOT_HOST) ? E528H_ROLE_HOST : E528H_ROLE_TARGET;
}

static bool save_nv_config(void)
{
    unsigned int irq = osal_irq_lock();
    e528h_nv_config_t cfg = {
        .magic = E528H_NV_MAGIC,
        .version = E528H_NV_VERSION,
        .boot_mode = (uint8_t)g_saved_mode,
        .peer_pinned = g_peer_pinned ? 1U : 0U,
    };
    if (g_peer_pinned) {
        (void)memcpy(cfg.peer_addr, g_pinned_address.addr, SLE_ADDR_LEN);
    }
    osal_irq_restore(irq);
    return check_status("save NV config", uapi_nv_write(E528H_NV_KEY_CONFIG, (const uint8_t *)&cfg, sizeof(cfg)));
}

static void init_local_address(bool allow_stack_fallback)
{
    uint8_t die_id[E528H_DIE_ID_LEN] = {0};
    bool has_die_id = false;
    if (uapi_efuse_get_die_id(die_id, sizeof(die_id)) == ERRCODE_SUCC) {
        for (size_t i = 0; i < sizeof(die_id); i++) {
            if (die_id[i] != 0) {
                has_die_id = true;
                break;
            }
        }
    }
    if (has_die_id) {
        /* FNV-1a 64-bit hash of wafer Die-ID gives each board a deterministic unique SLE address. */
        uint64_t hash = 0xCBF29CE484222325ULL;
        for (size_t i = 0; i < sizeof(die_id); i++) {
            hash ^= die_id[i];
            hash *= 0x100000001B3ULL;
        }
        g_local_address.type = SLE_ADDRESS_TYPE_PUBLIC;
        g_local_address.addr[0] = 0xE2U; /* Locally administered, unicast */
        g_local_address.addr[1] = (uint8_t)(hash & 0xFFU);
        g_local_address.addr[2] = (uint8_t)((hash >> 8U) & 0xFFU);
        g_local_address.addr[3] = (uint8_t)((hash >> 16U) & 0xFFU);
        g_local_address.addr[4] = (uint8_t)((hash >> 24U) & 0xFFU);
        g_local_address.addr[5] = (uint8_t)((hash >> 32U) & 0xFFU);
        return;
    }

    if (!allow_stack_fallback) {
        /* Defer sle_get_local_addr() until sle_enabled() so the SLE stack is ready. */
        return;
    }

    sle_addr_t existing = {0};
    if (sle_get_local_addr(&existing) == ERRCODE_SUCC && is_valid_unicast_mac(existing.addr)) {
        g_local_address = existing;
        return;
    }

    uint64_t ticks = uapi_tcxo_get_us();
    g_local_address.type = SLE_ADDRESS_TYPE_PUBLIC;
    g_local_address.addr[0] = 0xE2U;
    g_local_address.addr[1] = 0x52U;
    g_local_address.addr[2] = (uint8_t)(ticks & 0xFFU);
    g_local_address.addr[3] = (uint8_t)((ticks >> 8U) & 0xFFU);
    g_local_address.addr[4] = (uint8_t)((ticks >> 16U) & 0xFFU);
    g_local_address.addr[5] = (uint8_t)((ticks >> 24U) & 0xFFU);
}

static bool parse_target_adv_tlv(const uint8_t *data, uint8_t len, bool type_first,
                                 bool *has_pinned_peer, uint8_t pinned_peer_out[SLE_ADDR_LEN])
{
    bool has_uuid = false;
    bool has_pin = false;
    size_t pos = 0;
    while (pos + 2U <= len) {
        uint8_t ad_type;
        uint8_t val_len;
        size_t step;
        if (type_first) {
            ad_type = data[pos];
            val_len = data[pos + 1U];
            step = 2U + val_len;
        } else {
            uint8_t ad_len = data[pos];
            if (ad_len < 1U) {
                break;
            }
            ad_type = data[pos + 1U];
            val_len = (uint8_t)(ad_len - 1U);
            step = 1U + ad_len;
        }
        if (pos + step > len) {
            break;
        }
        const uint8_t *val = data + pos + 2U;
        if (ad_type == SLE_DAP_ADV_COMPLETE_UUIDS && val_len == SLE_UUID_LEN &&
            memcmp(val, g_service_uuid.uuid, SLE_UUID_LEN) == 0) {
            has_uuid = true;
        } else if (ad_type == SLE_DAP_ADV_MANUF_DATA && val_len == SLE_DAP_ADV_PINNED_DATA_LEN &&
                   val[0] == SLE_DAP_ADV_MANUF_MAGIC_0 && val[1] == SLE_DAP_ADV_MANUF_MAGIC_1) {
            has_pin = true;
            if (pinned_peer_out != NULL) {
                (void)memcpy(pinned_peer_out, val + 2U, SLE_ADDR_LEN);
            }
        }
        pos += step;
    }
    if (has_uuid && has_pinned_peer != NULL) {
        *has_pinned_peer = has_pin;
    }
    return has_uuid;
}

static bool parse_target_adv(const uint8_t *data, uint8_t len,
                             bool *has_pinned_peer, uint8_t pinned_peer_out[SLE_ADDR_LEN])
{
    if (has_pinned_peer != NULL) {
        *has_pinned_peer = false;
    }
    if (data == NULL || len == 0) {
        return false;
    }
    /* SLE AD TLV format: [type, value_len, value...] */
    if (parse_target_adv_tlv(data, len, true, has_pinned_peer, pinned_peer_out)) {
        return true;
    }
    /* Fallback: tolerate [len, type, value...] framing if rewritten by lower layer. */
    return parse_target_adv_tlv(data, len, false, has_pinned_peer, pinned_peer_out);
}

static bool configure_advertising(void)
{
    unsigned int irq = osal_irq_lock();
    bool peer_pinned = g_peer_pinned;
    sle_addr_t pinned_addr = g_pinned_address;
    osal_irq_restore(irq);

    sle_announce_param_t announce = {
        .announce_mode = SLE_ANNOUNCE_MODE_CONNECTABLE_SCANABLE,
        .announce_handle = SLE_DAP_ADV_HANDLE,
        .announce_gt_role = SLE_ANNOUNCE_ROLE_T_CAN_NEGO,
        .announce_level = SLE_ANNOUNCE_LEVEL_NORMAL,
        .announce_channel_map = 7,
        .announce_interval_min = 0xC8,
        .announce_interval_max = 0xC8,
        .conn_interval_min = SLE_DAP_INTERVAL,
        .conn_interval_max = SLE_DAP_INTERVAL,
        .conn_max_latency = 0U,
        .conn_supervision_timeout = SLE_DAP_SUPERVISION_TIMEOUT,
        .announce_tx_power = SLE_DAP_ADV_TX_POWER,
        .own_addr = g_local_address,
    };
    uint8_t adv[5U + SLE_UUID_LEN + 2U + SLE_DAP_ADV_PINNED_DATA_LEN] = {
        SLE_DAP_ADV_DISCOVERY_LEVEL, 1, SLE_ANNOUNCE_LEVEL_NORMAL,
        SLE_DAP_ADV_COMPLETE_UUIDS, SLE_UUID_LEN,
    };
    (void)memcpy(adv + 5U, g_service_uuid.uuid, SLE_UUID_LEN);
    uint16_t adv_len = (uint16_t)(5U + SLE_UUID_LEN);
    if (peer_pinned) {
        adv[adv_len++] = SLE_DAP_ADV_MANUF_DATA;
        adv[adv_len++] = SLE_DAP_ADV_PINNED_DATA_LEN;
        adv[adv_len++] = SLE_DAP_ADV_MANUF_MAGIC_0;
        adv[adv_len++] = SLE_DAP_ADV_MANUF_MAGIC_1;
        (void)memcpy(adv + adv_len, pinned_addr.addr, SLE_ADDR_LEN);
        adv_len = (uint16_t)(adv_len + SLE_ADDR_LEN);
    }
    uint8_t scan_response[] = {SLE_DAP_ADV_TX_POWER_LEVEL, 1, SLE_DAP_ADV_TX_POWER};
    sle_announce_data_t advert_data = {
        .announce_data_len = adv_len,
        .announce_data = adv,
        .seek_rsp_data_len = sizeof(scan_response),
        .seek_rsp_data = scan_response,
    };
    return check_status("configure advertising", sle_set_announce_param(SLE_DAP_ADV_HANDLE, &announce)) &&
           check_status("set advertising data", sle_set_announce_data(SLE_DAP_ADV_HANDLE, &advert_data));
}

static void start_advertising(void)
{
    if (is_sle_radio_paused_for_role(E528H_ROLE_TARGET)) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    g_connecting = false;
    g_host_ready = false;
    g_connect_deadline_us = 0ULL;
    e528h_sle_handshake_reset(&g_handshake);
    osal_irq_restore(irq);
    if (configure_advertising()) {
        (void)check_status("start advertising request", sle_start_announce(SLE_DAP_ADV_HANDLE));
    }
}

static void clear_select_candidate_locked(void)
{
    g_select_active = false;
    g_select_deadline_us = 0ULL;
    g_select_best_rssi = INT8_MIN;
    (void)memset(&g_select_best_addr, 0, sizeof(g_select_best_addr));
}

static void start_scan(void)
{
    if (is_sle_radio_paused_for_role(E528H_ROLE_HOST)) {
        return;
    }
    sle_seek_param_t scan = {
        .seek_phys = 1,
        .seek_interval = {100},
        .seek_window = {100},
    };
    unsigned int irq = osal_irq_lock();
    g_connecting = false;
    g_host_ready = false;
    g_connect_deadline_us = 0ULL;
    e528h_sle_handshake_reset(&g_handshake);
    clear_select_candidate_locked();
    osal_irq_restore(irq);
    if (check_status("configure scan", sle_set_seek_param(&scan))) {
        (void)check_status("start scan", sle_start_seek());
    }
}

static void wake_host_waiters_on_disconnect(void)
{
    uint32_t sentinel = 0U;
    (void)osal_msg_queue_write_copy(g_host_replies, &sentinel, sizeof(sentinel), 0);
    if (g_intv_update_sem_ready) {
        osal_sem_up(&g_intv_update_sem);
    }
    if (g_phy_update_sem_ready) {
        osal_sem_up(&g_phy_update_sem);
    }
}

static void notify_target_release(void)
{
    static sle_dap_request_t release = {0};
    (void)osal_msg_queue_write_copy(g_target_requests, &release, (uint32_t)offsetof(sle_dap_request_t, frame), 0);
}

static void advertising_started(uint32_t announce_id, errcode_t status)
{
    if (announce_id == SLE_DAP_ADV_HANDLE) {
        if (check_status("advertising started", status)) {
            g_advertising = true;
            SLE_LOG("E528H SLE DAP target advertising: SWDIO RX1, SWCLK IO12\r\n");
        } else {
            g_advertising = false;
        }
    }
}

static void advertising_stopped(uint32_t announce_id, errcode_t status)
{
    (void)status;
    if (announce_id == SLE_DAP_ADV_HANDLE) {
        g_advertising = false;
    }
}

static void advertising_terminated(uint32_t announce_id)
{
    if (announce_id == SLE_DAP_ADV_HANDLE) {
        g_advertising = false;
    }
}

static void scan_started(errcode_t status)
{
    g_scanning = check_status("scan started", status);
}

static void initiate_host_connect(const sle_addr_t *target, uint64_t now)
{
    unsigned int irq = osal_irq_lock();
    if (g_switching || g_discovery_scan_only || g_active_role != E528H_ROLE_HOST ||
        g_connecting || g_connection != SLE_DAP_NO_CONNECTION) {
        osal_irq_restore(irq);
        return;
    }
    g_peer_address = *target;
    g_connecting = true;
    g_connect_deadline_us = now + (uint64_t)SLE_DAP_CONNECT_TIMEOUT_MS * 1000ULL;
    clear_select_candidate_locked();
    osal_irq_restore(irq);
    if (!check_status("stop scan", sle_stop_seek())) {
        irq = osal_irq_lock();
        g_connecting = false;
        g_connect_deadline_us = 0ULL;
        (void)memset(&g_peer_address, 0, sizeof(g_peer_address));
        osal_irq_restore(irq);
    }
}

static void scan_result(sle_seek_result_info_t *result)
{
    if (result == NULL || g_switching || is_sle_radio_paused_for_role(E528H_ROLE_HOST) ||
        g_active_role != E528H_ROLE_HOST || g_connecting || g_connection != SLE_DAP_NO_CONNECTION) {
        return;
    }
    if (same_address(&result->addr, &g_local_address)) {
        return;
    }
    bool target_has_pin = false;
    uint8_t target_pinned_mac[SLE_ADDR_LEN] = {0};
    if (!parse_target_adv(result->data, result->data_length, &target_has_pin, target_pinned_mac)) {
        return;
    }
    uint64_t now = uapi_tcxo_get_us();
    scan_cache_record(result->addr.addr, (int8_t)result->rssi, target_has_pin, target_pinned_mac, now);
    if (g_discovery_scan_only) {
        /* Explicit active discovery scan: collect all nearby targets without auto-connecting. */
        return;
    }
    bool target_pinned_to_us = target_has_pin && memcmp(target_pinned_mac, g_local_address.addr, SLE_ADDR_LEN) == 0;
    if (target_has_pin && !target_pinned_to_us) {
        /* Target explicitly advertised that it is pinned to another Host. */
        return;
    }
    unsigned int irq = osal_irq_lock();
    bool peer_pinned = g_peer_pinned;
    sle_addr_t pinned_addr = g_pinned_address;
    osal_irq_restore(irq);
    if (peer_pinned) {
        if (same_address(&result->addr, &pinned_addr)) {
            initiate_host_connect(&result->addr, now);
        }
        return;
    }
    if (backoff_is_active(&result->addr, now)) {
        return;
    }
    if (target_pinned_to_us) {
        /* Always prefer a target explicitly pinned to this host over arbitrary unpinned boards. */
        initiate_host_connect(&result->addr, now);
        return;
    }

    int8_t rssi = (int8_t)result->rssi;
    sle_addr_t chosen = {0};
    bool ready_to_connect = false;
    irq = osal_irq_lock();
    if (!g_select_active) {
        g_select_active = true;
        g_select_deadline_us = now + (uint64_t)SLE_DAP_SELECT_WINDOW_MS * 1000ULL;
        g_select_best_addr = result->addr;
        g_select_best_rssi = e528h_sle_rssi_is_valid(rssi) ? rssi : 0;
    } else if (e528h_sle_rssi_rank_value(rssi) > e528h_sle_rssi_rank_value(g_select_best_rssi)) {
        g_select_best_addr = result->addr;
        g_select_best_rssi = e528h_sle_rssi_is_valid(rssi) ? rssi : 0;
    }
    if (g_select_active && now >= g_select_deadline_us) {
        chosen = g_select_best_addr;
        ready_to_connect = true;
    }
    osal_irq_restore(irq);
    if (ready_to_connect) {
        initiate_host_connect(&chosen, now);
    }
}

static void scan_stopped(errcode_t status)
{
    g_scanning = false;
    if (g_switching || is_sle_radio_paused_for_role(E528H_ROLE_HOST) ||
        g_active_role != E528H_ROLE_HOST || !g_connecting) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    sle_addr_t target = g_peer_address;
    g_connect_deadline_us = uapi_tcxo_get_us() + (uint64_t)SLE_DAP_CONNECT_TIMEOUT_MS * 1000ULL;
    osal_irq_restore(irq);
    if (!check_status("scan stopped", status) ||
        !check_status("connect", sle_connect_remote_device(&target))) {
        backoff_record_peer(&target, SLE_DAP_PEER_BACKOFF_MS);
        irq = osal_irq_lock();
        (void)memset(&g_peer_address, 0, sizeof(g_peer_address));
        osal_irq_restore(irq);
        start_scan();
    }
}

static bool is_phy_capability_unsupported(errcode_t status)
{
    return status == ERRCODE_SLE_UNSUPPORTED || status == ERRCODE_SLE_PARAM_ERR || status == ERRCODE_NOT_SUPPORT;
}

static bool submit_rate_profile_locked(uint16_t conn_id, const e528h_sle_rate_profile_t *profile, uint64_t now_us)
{
    if (profile == NULL || conn_id == SLE_DAP_NO_CONNECTION) {
        return false;
    }
    if (g_phy_update_sem_ready) {
        while (osal_sem_down_timeout(&g_phy_update_sem, 0U) == OSAL_SUCCESS) {
        }
    }
    sle_set_phy_t phy_param = {
        .tx_format = SLE_RADIO_FRAME_2,
        .rx_format = SLE_RADIO_FRAME_2,
        .tx_phy = profile->phy,
        .rx_phy = profile->phy,
        .tx_pilot_density = profile->pilot_density,
        .rx_pilot_density = profile->pilot_density,
    };
    errcode_t ret = sle_set_phy_param(conn_id, &phy_param);
    if (ret != ERRCODE_SUCC) {
        unsigned int irq = osal_irq_lock();
        uint8_t attempted = g_rate_ctrl.pending_tier;
        e528h_sle_rate_ctrl_note_phy_failed(&g_rate_ctrl, attempted, is_phy_capability_unsupported(ret), now_us);
        osal_irq_restore(irq);
        SLE_LOG("E528H SLE DAP: set PHY %u pilot %u failed (0x%x)\r\n",
                (unsigned)profile->phy, (unsigned)profile->pilot_density, ret);
        return false;
    }
    return true;
}

static void request_initial_phy(uint16_t conn_id)
{
    uint64_t now = uapi_tcxo_get_us();
    e528h_sle_rate_profile_t profile;
    unsigned int irq = osal_irq_lock();
    uint8_t init_tier = (g_rate_ctrl.mode == E528H_SLE_RATE_MODE_FIXED) ? g_rate_ctrl.fixed_tier : 0U;
    bool began = e528h_sle_rate_ctrl_begin_request(&g_rate_ctrl, init_tier, now, &profile);
    osal_irq_restore(irq);
    if (began) {
        (void)submit_rate_profile_locked(conn_id, &profile, now);
    }
}

static void phy_updated(uint16_t conn_id, errcode_t status, const sle_set_phy_t *param)
{
    if (conn_id != g_connection || param == NULL) {
        return;
    }
    uint64_t now = uapi_tcxo_get_us();
    if (status != ERRCODE_SUCC) {
        /* Callback only records failure state & wakes task waiters; fallback executes in task context. */
        unsigned int irq = osal_irq_lock();
        if (conn_id == g_connection) {
            e528h_sle_rate_ctrl_note_phy_failed(&g_rate_ctrl, g_rate_ctrl.pending_tier,
                                                is_phy_capability_unsupported(status), now);
        }
        osal_irq_restore(irq);
        if (g_phy_update_sem_ready) {
            osal_sem_up(&g_phy_update_sem);
        }
        return;
    }
    uint8_t target_mcs = e528h_sle_mcs_for_phy_pilot(param->tx_phy, param->tx_pilot_density);
    bool mcs_ok = (sle_set_mcs(conn_id, target_mcs) == ERRCODE_SUCC);
    unsigned int irq = osal_irq_lock();
    if (conn_id == g_connection) {
        g_tx_phy = param->tx_phy;
        if (mcs_ok) {
            g_mcs = target_mcs;
        }
        if (g_active_role == E528H_ROLE_HOST) {
            (void)e528h_sle_rate_ctrl_on_phy_confirmed(&g_rate_ctrl, param->tx_phy, param->tx_pilot_density,
                                                       mcs_ok, now);
        }
    }
    osal_irq_restore(irq);
    SLE_LOG("E528H SLE DAP: PHY updated tx=%u rx=%u pilot=%u mcs=%u ok=%u\r\n",
            (unsigned)param->tx_phy, (unsigned)param->rx_phy, (unsigned)param->tx_pilot_density,
            (unsigned)g_mcs, (unsigned)mcs_ok);
    if (g_phy_update_sem_ready) {
        osal_sem_up(&g_phy_update_sem);
    }
}

static void conn_param_updated(uint16_t conn_id, errcode_t status, const sle_connection_param_update_evt_t *param)
{
    bool param_valid = (param != NULL && param->interval >= 2U);
    uint16_t actual_intv = param_valid ? param->interval : 0U;
    unsigned int irq = osal_irq_lock();
    bool matched = (conn_id == g_connection);
    if (matched) {
        (void)e528h_sle_param_on_event(&g_param_ctrl, g_connection_epoch, conn_id, status == ERRCODE_SUCC,
                                       (uint32_t)status, param_valid, actual_intv);
        if (g_param_ctrl.current_confirmed) {
            g_conn_interval = g_param_ctrl.current_intv;
        }
    }
    osal_irq_restore(irq);

    if (matched) {
        if (status == ERRCODE_SUCC && param_valid) {
            SLE_LOG("E528H SLE DAP: conn interval=0x%x latency=%u\r\n",
                    (unsigned)param->interval, (unsigned)param->latency);
        }
        /* Callback only publishes state and wakes task-context waiters; never invokes SDK updates here. */
        if (g_intv_update_sem_ready) {
            osal_sem_up(&g_intv_update_sem);
        }
    }
}

static void rssi_read(uint16_t conn_id, int8_t rssi, errcode_t status)
{
    if (status == ERRCODE_SUCC && conn_id == g_connection && e528h_sle_rssi_is_valid(rssi)) {
        unsigned int irq = osal_irq_lock();
        if (conn_id == g_connection) {
            g_link_rssi = rssi;
            g_link_rssi_seq++;
            g_link_rssi_ts_us = uapi_tcxo_get_us();
        }
        osal_irq_restore(irq);
    }
}

static void exchange_mtu(uint16_t conn_id)
{
    ssap_exchange_info_t info = {.mtu_size = SLE_DAP_MTU, .version = 1};
    if (!check_status("exchange MTU", ssapc_exchange_info_req(g_client, conn_id, &info))) {
        (void)sle_disconnect_remote_device(&g_peer_address);
    }
}

static void connection_changed(uint16_t conn_id, const sle_addr_t *addr, sle_acb_state_t state,
                               sle_pair_state_t pair_state, sle_disc_reason_t reason)
{
    (void)reason;
    if (state == SLE_ACB_STATE_CONNECTED) {
        if (g_switching) {
            if (addr != NULL) {
                (void)sle_disconnect_remote_device(addr);
            }
            return;
        }
        if (g_active_role == E528H_ROLE_HOST) {
            unsigned int irq = osal_irq_lock();
            uint16_t cur_conn = g_connection;
            sle_addr_t expected_peer = g_peer_address;
            bool peer_pinned = g_peer_pinned;
            sle_addr_t pinned_addr = g_pinned_address;
            osal_irq_restore(irq);
            if ((cur_conn != SLE_DAP_NO_CONNECTION && cur_conn != conn_id) ||
                !same_address(addr, &expected_peer) ||
                (peer_pinned && !same_address(addr, &pinned_addr))) {
                if (addr != NULL) {
                    (void)sle_disconnect_remote_device(addr);
                }
                return;
            }
            irq = osal_irq_lock();
            g_tx_phy = SLE_PHY_1M;
            g_mcs = SLE_MCS_04;
            g_conn_interval = SLE_DAP_INTERVAL;
            e528h_sle_param_ctrl_reset(&g_param_ctrl, g_connection_epoch, conn_id, SLE_DAP_INTERVAL);
            reset_rate_state_locked(g_connection_epoch);
            g_last_stream_led_us = 0ULL;
            g_mtu_size = 0U;
            g_link_rssi = 0;
            g_phy_fallback_tried = false;
            g_connection = conn_id;
            g_connecting = false;
            g_scanning = false;
            g_connect_deadline_us = 0ULL;
            clear_select_candidate_locked();
            e528h_sle_handshake_arm(&g_handshake, true, uapi_tcxo_get_us(),
                                    (uint64_t)SLE_DAP_HANDSHAKE_TIMEOUT_MS * 1000ULL);
            osal_irq_restore(irq);
            if (pair_state == SLE_PAIR_NONE || pair_state == SLE_PAIR_PAIRED) {
                /* Even when SLE_PAIR_PAIRED is restored from NV on boot, the link starts unencrypted
                 * until sle_pair_remote_device() enables SM encryption (or performs fresh DH pairing
                 * after UNPAIR). Wait for pair_complete() before exchanging MTU. */
                if (!check_status("pair", sle_pair_remote_device(&expected_peer))) {
                    backoff_record_peer(&expected_peer, SLE_DAP_PEER_BACKOFF_MS);
                    (void)sle_disconnect_remote_device(&expected_peer);
                }
            }
        } else {
            unsigned int irq = osal_irq_lock();
            uint16_t cur_conn = g_connection;
            bool peer_pinned = g_peer_pinned;
            sle_addr_t pinned_addr = g_pinned_address;
            bool paused = is_sle_radio_paused_for_role(E528H_ROLE_TARGET);
            osal_irq_restore(irq);
            if (cur_conn != SLE_DAP_NO_CONNECTION && cur_conn != conn_id) {
                if (addr != NULL) {
                    (void)sle_disconnect_remote_device(addr);
                }
                return;
            }
            if (paused || addr == NULL || is_zero_mac(addr->addr) ||
                (peer_pinned && !same_address(addr, &pinned_addr))) {
                g_advertising = false;
                SLE_LOG("E528H SLE DAP target rejected %s peer\r\n", paused ? "paused" : "invalid/unpinned");
                if (addr != NULL) {
                    (void)sle_disconnect_remote_device(addr);
                }
                return;
            }
            irq = osal_irq_lock();
            g_tx_phy = SLE_PHY_1M;
            g_mcs = SLE_MCS_04;
            g_conn_interval = SLE_DAP_INTERVAL;
            g_mtu_size = 0U;
            g_link_rssi = 0;
            g_phy_fallback_tried = false;
            g_peer_address = *addr;
            g_connection = conn_id;
            g_advertising = false;
            /* Arm TARGET handshake timeout so stalled unnegotiated peers cannot hold the link (FW-H13). */
            e528h_sle_handshake_arm(&g_handshake, false, uapi_tcxo_get_us(),
                                    (uint64_t)SLE_DAP_HANDSHAKE_TIMEOUT_MS * 1000ULL);
            osal_irq_restore(irq);
            sle_connection_param_update_t param = {
                .conn_id = conn_id,
                .interval_min = SLE_DAP_INTERVAL,
                .interval_max = SLE_DAP_INTERVAL,
                .max_latency = 0U,
                .supervision_timeout = SLE_DAP_SUPERVISION_TIMEOUT,
            };
            (void)sle_update_connect_param(&param);
            SLE_LOG("E528H SLE DAP target connected\r\n");
        }
    } else if (state == SLE_ACB_STATE_DISCONNECTED) {
        unsigned int irq = osal_irq_lock();
        bool was_active = (conn_id == g_connection);
        const e528h_dap_session_t session = { E528H_STREAM_SINK_SLE, g_connection_epoch };
        e528h_active_role_t role = g_active_role;
        bool switching = g_switching;
        if (was_active) {
            g_connection = SLE_DAP_NO_CONNECTION;
            g_host_ready = false;
            g_host_property = 0;
            g_connecting = false;
            g_connect_deadline_us = 0ULL;
            e528h_sle_handshake_reset(&g_handshake);
            clear_select_candidate_locked();
            g_tx_phy = SLE_PHY_1M;
            g_mcs = SLE_MCS_04;
            g_conn_interval = SLE_DAP_INTERVAL;
            g_connection_epoch++;
            reset_rate_state_locked(g_connection_epoch);
            g_last_stream_led_us = 0ULL;
            g_mtu_size = 0U;
            g_link_rssi = 0;
            g_phy_fallback_tried = false;
            e528h_sle_param_ctrl_reset(&g_param_ctrl, g_connection_epoch, SLE_DAP_NO_CONNECTION, SLE_DAP_INTERVAL);
            (void)memset(&g_peer_address, 0, sizeof(g_peer_address));
        }
        osal_irq_restore(irq);

        if (was_active) {
            sle_credit_wake_waiters();
            e528h_dap_led_clear_activity(E528H_STREAM_SINK_SLE);
            if (role == E528H_ROLE_TARGET) {
                e528h_dap_abort_transfer(session);
                e528h_dap_stream_request_stop(session);
                notify_target_release();
                SLE_LOG("E528H SLE DAP target disconnected\r\n");
            } else {
                wake_host_waiters_on_disconnect();
                e528h_dap_bin_sle_disconnected();
                SLE_LOG("E528H SLE DAP host disconnected\r\n");
            }
        }
        if (!switching && !is_sle_radio_paused_for_role(role) && g_connection == SLE_DAP_NO_CONNECTION) {
            if (role == E528H_ROLE_HOST) {
                if (!g_scanning && !g_connecting) {
                    start_scan();
                }
            } else if (!g_advertising) {
                start_advertising();
            }
        }
    }
}

static void auth_complete(uint16_t conn_id, const sle_addr_t *addr, errcode_t status,
                          const sle_auth_info_evt_t *evt)
{
    (void)evt;
    if (status == ERRCODE_SUCC || conn_id != g_connection || !same_address(addr, &g_peer_address)) {
        return;
    }
    bool is_host = (g_active_role == E528H_ROLE_HOST);
    bool remove_bond = e528h_sle_should_remove_bond(E528H_SLE_FAIL_AUTH, is_host, g_peer_pinned, (uint32_t)status);
    SLE_LOG("E528H SLE DAP: auth failed (0x%x), disconnecting\r\n", status);
    if (is_host) {
        backoff_record_peer(&g_peer_address, SLE_DAP_PEER_BACKOFF_MS);
        if (remove_bond) {
            (void)check_status("remove bond", sle_remove_paired_remote_device(&g_peer_address));
        }
        (void)sle_disconnect_remote_device(&g_peer_address);
    } else if (addr != NULL) {
        if (remove_bond) {
            (void)check_status("remove bond", sle_remove_paired_remote_device(addr));
        }
        (void)sle_disconnect_remote_device(addr);
    }
}

static void pair_complete(uint16_t conn_id, const sle_addr_t *addr, errcode_t status)
{
    if (conn_id != g_connection || !same_address(addr, &g_peer_address)) {
        return;
    }
    bool is_host = (g_active_role == E528H_ROLE_HOST);
    if (is_host) {
        if (check_status("pair complete", status)) {
            exchange_mtu(conn_id);
        } else {
            backoff_record_peer(&g_peer_address, SLE_DAP_PEER_BACKOFF_MS);
            if (e528h_sle_should_remove_bond(E528H_SLE_FAIL_PAIR, true, g_peer_pinned, (uint32_t)status)) {
                (void)check_status("remove bond", sle_remove_paired_remote_device(&g_peer_address));
            }
            (void)sle_disconnect_remote_device(&g_peer_address);
        }
    } else if (!check_status("pair complete", status)) {
        if (e528h_sle_should_remove_bond(E528H_SLE_FAIL_PAIR, false, g_peer_pinned, (uint32_t)status)) {
            (void)check_status("remove bond", sle_remove_paired_remote_device(addr));
        }
        (void)sle_disconnect_remote_device(addr);
    }
}

static void server_mtu_changed(uint8_t server_id, uint16_t conn_id, ssap_exchange_info_t *info, errcode_t status)
{
    (void)server_id;
    if (g_active_role != E528H_ROLE_TARGET || conn_id != g_connection) {
        return;
    }
    uint16_t eff_mtu = 0U;
    if (status != ERRCODE_SUCC || info == NULL ||
        !e528h_sle_validate_mtu(info->mtu_size, SLE_DAP_MIN_MTU, SLE_DAP_MTU, &eff_mtu)) {
        SLE_LOG("E528H SLE DAP target rejected invalid MTU (status=0x%x)\r\n", status);
        (void)sle_disconnect_remote_device(&g_peer_address);
        return;
    }
    unsigned int irq = osal_irq_lock();
    g_mtu_size = eff_mtu;
    e528h_sle_handshake_complete(&g_handshake);
    osal_irq_restore(irq);
    (void)check_status("target set data len", sle_set_data_len(conn_id, eff_mtu));
}

static void mtu_changed(uint8_t client_id, uint16_t conn_id, ssap_exchange_info_t *info, errcode_t status)
{
    (void)client_id;
    if (g_active_role != E528H_ROLE_HOST || conn_id != g_connection) {
        return;
    }
    ssapc_find_structure_param_t find = {
        .type = SSAP_FIND_TYPE_PROPERTY,
        .start_hdl = 1,
        .end_hdl = UINT16_MAX,
    };
    uint16_t eff_mtu = 0U;
    if (!check_status("MTU result", status) || info == NULL ||
        !e528h_sle_validate_mtu(info->mtu_size, SLE_DAP_MIN_MTU, SLE_DAP_MTU, &eff_mtu)) {
        backoff_record_peer(&g_peer_address, SLE_DAP_PEER_BACKOFF_MS);
        if (e528h_sle_should_remove_bond(E528H_SLE_FAIL_MTU, true, g_peer_pinned, (uint32_t)status)) {
            (void)check_status("remove bond", sle_remove_paired_remote_device(&g_peer_address));
        }
        (void)sle_disconnect_remote_device(&g_peer_address);
        return;
    }
    g_mtu_size = eff_mtu;
    (void)check_status("host set data len", sle_set_data_len(conn_id, eff_mtu));
    if (!check_status("discover DAP property", ssapc_find_structure(g_client, conn_id, &find))) {
        backoff_record_peer(&g_peer_address, SLE_DAP_PEER_BACKOFF_MS);
        if (e528h_sle_should_remove_bond(E528H_SLE_FAIL_DISCOVERY, true, g_peer_pinned, (uint32_t)ERRCODE_FAIL)) {
            (void)check_status("remove bond", sle_remove_paired_remote_device(&g_peer_address));
        }
        (void)sle_disconnect_remote_device(&g_peer_address);
    }
}

static void property_found(uint8_t client_id, uint16_t conn_id, ssapc_find_property_result_t *result, errcode_t status)
{
    (void)client_id;
    if (g_active_role == E528H_ROLE_HOST && status == ERRCODE_SUCC && conn_id == g_connection && result != NULL &&
        result->uuid.len == g_property_uuid.len &&
        memcmp(result->uuid.uuid, g_property_uuid.uuid, g_property_uuid.len) == 0) {
        g_host_property = result->handle;
    }
}

static void discovery_complete(uint8_t client_id, uint16_t conn_id, ssapc_find_structure_result_t *result,
                               errcode_t status)
{
    (void)client_id;
    (void)result;
    if (g_active_role != E528H_ROLE_HOST || conn_id != g_connection) {
        return;
    }
    if (check_status("discovery complete", status) && g_host_property != 0) {
        unsigned int irq = osal_irq_lock();
        g_host_ready = true;
        e528h_sle_handshake_complete(&g_handshake);
        osal_irq_restore(irq);
        SLE_LOG("E528H SLE DAP host link ready, handle=0x%x mtu=%u\r\n", g_host_property, (unsigned)g_mtu_size);
        request_initial_phy(conn_id);
    } else {
        backoff_record_peer(&g_peer_address, SLE_DAP_PEER_BACKOFF_MS);
        if (e528h_sle_should_remove_bond(E528H_SLE_FAIL_DISCOVERY, true, g_peer_pinned, (uint32_t)status)) {
            (void)check_status("remove bond", sle_remove_paired_remote_device(&g_peer_address));
        }
        (void)sle_disconnect_remote_device(&g_peer_address);
    }
}

static void received_reply(uint8_t client_id, uint16_t conn_id, ssapc_handle_value_t *data, errcode_t status)
{
    (void)client_id;
    if (g_active_role != E528H_ROLE_HOST || status != ERRCODE_SUCC || !g_host_ready || conn_id != g_connection ||
        data == NULL || data->handle != g_host_property || data->data == NULL ||
        data->data_len <= sizeof(uint32_t)) {
        return;
    }
    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    g_last_sle_rx_us = now;
    osal_irq_restore(irq);
    uint32_t tag = 0U;
    (void)memcpy(&tag, data->data, sizeof(tag));
    if ((tag & SLE_TAG_MASK) == SLE_TAG_STREAM_DATA) {
        uint16_t payload_len = (uint16_t)(data->data_len - sizeof(uint32_t));
        if (payload_len <= E528H_STREAM_MAX_PAYLOAD) {
            const uint8_t *payload = data->data + sizeof(uint32_t);
            uint16_t frame_seq = (uint16_t)(tag & 0xFFFFU);
            if (payload_len >= 4U) {
                uint16_t sid = (uint16_t)payload[2] | (uint16_t)((uint16_t)payload[3] << 8U);
                irq = osal_irq_lock();
                (void)e528h_sle_air_seq_observe(&g_host_air_seq, g_connection_epoch, sid, frame_seq);
                osal_irq_restore(irq);
            }
            if (e528h_dap_bin_push_stream_data(frame_seq, payload, payload_len)) {
                if (g_last_stream_led_us == 0ULL || (now - g_last_stream_led_us) >= SLE_STREAM_LED_REFRESH_US) {
                    g_last_stream_led_us = now;
                    e528h_dap_led_note_stream(E528H_STREAM_SINK_SLE);
                }
            }
        }
        return;
    }
    if (data->data_len <= sizeof(sle_dap_frame_t)) {
        if ((tag & SLE_TAG_MASK) != SLE_TAG_STREAM_CTRL) {
            const uint8_t *rsp = data->data + sizeof(uint32_t);
            uint16_t rsp_len = (uint16_t)(data->data_len - sizeof(uint32_t));
            e528h_dap_led_note_command(E528H_STREAM_SINK_SLE, rsp[0]);
            e528h_dap_led_note_dap_result(rsp[0], rsp, rsp_len);
        }
        if (osal_msg_queue_write_copy(g_host_replies, data->data, data->data_len, 0) != OSAL_SUCCESS) {
            g_host_reply_drops++;
            SLE_LOG("E528H SLE DAP: host reply queue full (drops=%u)\r\n", (unsigned)g_host_reply_drops);
        }
    }
}

static void received_request(uint8_t server_id, uint16_t conn_id, ssaps_req_write_cb_t *data, errcode_t status)
{
    /* The encrypted property gates writes even on a connection restored from a bond. */
    if (g_active_role != E528H_ROLE_TARGET || status != ERRCODE_SUCC || server_id != g_server ||
        conn_id != g_connection || data == NULL || data->handle != g_server_property || data->value == NULL ||
        data->need_rsp || data->length <= sizeof(uint32_t) || data->length > sizeof(sle_dap_frame_t)) {
        return;
    }
    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    g_last_sle_rx_us = now;
    osal_irq_restore(irq);
    g_rx_req_scratch.connection_epoch = g_connection_epoch;
    g_rx_req_scratch.conn_id = conn_id;
    g_rx_req_scratch.packet_size = (uint16_t)(data->length - sizeof(uint32_t));
    (void)memcpy(&g_rx_req_scratch.frame, data->value, data->length);
    if (g_rx_req_scratch.packet_size == 1U && g_rx_req_scratch.frame.packet[0] == ID_DAP_TransferAbort &&
        (g_rx_req_scratch.frame.sequence & SLE_TAG_MASK) != SLE_TAG_STREAM_CTRL) {
        const e528h_dap_session_t session = { E528H_STREAM_SINK_SLE, g_rx_req_scratch.connection_epoch };
        e528h_dap_abort_transfer(session);
        return;
    }
    if (g_rx_req_scratch.packet_size >= 1U &&
        (g_rx_req_scratch.frame.sequence & SLE_TAG_MASK) == SLE_TAG_STREAM_CTRL &&
        g_rx_req_scratch.frame.packet[0] == STREAM_SUBCMD_STOP) {
        const e528h_dap_session_t session = { E528H_STREAM_SINK_SLE, g_rx_req_scratch.connection_epoch };
        e528h_dap_stream_request_graceful_stop(session);
    }
    uint32_t copy_len = (uint32_t)(offsetof(sle_dap_request_t, frame) + data->length);
    if (osal_msg_queue_write_copy(g_target_requests, &g_rx_req_scratch, copy_len, 0) != OSAL_SUCCESS) {
        g_target_req_drops++;
        SLE_LOG("E528H SLE DAP: target request queue full (drops=%u)\r\n", (unsigned)g_target_req_drops);
    }
}

static int serve_requests_task(void *arg)
{
    (void)arg;
    uint32_t previous_epoch = 0;
    bool first_reply = true;
    for (;;) {
        uint32_t length = sizeof(g_tgt_req_buf);
        if (osal_msg_queue_read_copy(g_target_requests, &g_tgt_req_buf, &length, OSAL_WAIT_FOREVER) != OSAL_SUCCESS ||
            length < offsetof(sle_dap_request_t, frame)) {
            continue;
        }
        unsigned int irq = osal_irq_lock();
        uint32_t epoch = g_connection_epoch;
        uint16_t conn_id = g_connection;
        e528h_active_role_t role = g_active_role;
        osal_irq_restore(irq);
        if (previous_epoch != epoch) {
            const e528h_dap_session_t old_session = { E528H_STREAM_SINK_SLE, previous_epoch };
            (void)e528h_dap_stream_force_stop(old_session);
            e528h_dap_release_session(old_session);
            previous_epoch = epoch;
            first_reply = true;
        }
        if (role != E528H_ROLE_TARGET || g_tgt_req_buf.packet_size == 0 || g_tgt_req_buf.connection_epoch != epoch ||
            g_tgt_req_buf.conn_id != conn_id ||
            length < (offsetof(sle_dap_request_t, frame) + sizeof(g_tgt_req_buf.frame.sequence) +
                      g_tgt_req_buf.packet_size)) {
            continue;
        }

        g_tgt_reply_buf.sequence = g_tgt_req_buf.frame.sequence;
        const e528h_dap_session_t session = { E528H_STREAM_SINK_SLE, epoch };
        uint16_t size;
        if ((g_tgt_req_buf.frame.sequence & SLE_TAG_MASK) == SLE_TAG_STREAM_CTRL) {
            size = e528h_dap_stream_handle_ctrl(g_tgt_req_buf.frame.packet,
                                                g_tgt_req_buf.packet_size,
                                                g_tgt_reply_buf.packet,
                                                session);
        } else {
            bool native = (g_tgt_req_buf.frame.sequence & SLE_TAG_NATIVE_DAP) == SLE_TAG_NATIVE_DAP;
            size = e528h_dap_execute(g_tgt_req_buf.frame.packet, g_tgt_req_buf.packet_size,
                                     g_tgt_reply_buf.packet, session, native);
        }
        if (size == 0 || size > sizeof(g_tgt_reply_buf.packet)) {
            continue;
        }
        irq = osal_irq_lock();
        bool still_connected = (g_active_role == E528H_ROLE_TARGET) &&
                               (g_tgt_req_buf.connection_epoch == g_connection_epoch) &&
                               (g_tgt_req_buf.conn_id == g_connection);
        osal_irq_restore(irq);
        if (still_connected) {
            ssaps_ntf_ind_t notification = {
                .handle = g_server_property,
                .type = SSAP_PROPERTY_TYPE_VALUE,
                .value_len = (uint16_t)(sizeof(g_tgt_reply_buf.sequence) + size),
                .value = (uint8_t *)&g_tgt_reply_buf,
            };
            irq = osal_irq_lock();
            g_sle_ctrl_reply_pending++;
            osal_irq_restore(irq);

            uint64_t reply_deadline = uapi_tcxo_get_us() + SLE_CTRL_REPLY_RETRY_BUDGET_US;
            errcode_t ntf_ret = ERRCODE_FAIL;
            for (;;) {
                (void)wait_sle_tx_credit(50U);
                if (g_target_tx_mutex_ready) {
                    (void)osal_mutex_lock(&g_target_tx_mutex);
                }
                still_connected = (g_active_role == E528H_ROLE_TARGET) &&
                                  (g_connection_epoch == epoch) &&
                                  (g_connection == conn_id) && !g_switching;
                ntf_ret = still_connected ? ssaps_notify_indicate(g_server, conn_id, &notification) : ERRCODE_FAIL;
                if (g_target_tx_mutex_ready) {
                    osal_mutex_unlock(&g_target_tx_mutex);
                }
                if (ntf_ret == ERRCODE_SUCC ||
                    !e528h_sle_ctrl_reply_should_retry(still_connected, g_switching, uapi_tcxo_get_us(),
                                                       reply_deadline)) {
                    break;
                }
                sle_wait_credit_step(1000U);
            }

            irq = osal_irq_lock();
            if (g_sle_ctrl_reply_pending > 0U) {
                g_sle_ctrl_reply_pending--;
            }
            osal_irq_restore(irq);

            if (still_connected && check_status("send reply", ntf_ret) && first_reply) {
                SLE_LOG("E528H SLE DAP target sent its first reply\r\n");
                first_reply = false;
            }
        }
    }
    return 0;
}

static void teardown_active_radio_locked(void)
{
    g_switching = true;
    g_connecting = false;
    g_host_ready = false;
    const e528h_dap_session_t session = { E528H_STREAM_SINK_SLE, g_connection_epoch };
    e528h_dap_abort_transfer(session);
    e528h_dap_stream_request_stop(session);

    if (g_scanning) {
        (void)sle_stop_seek();
    }
    if (g_advertising) {
        (void)sle_stop_announce(SLE_DAP_ADV_HANDLE);
    }
    (void)sle_create_connection_cancel();
    if (g_connection != SLE_DAP_NO_CONNECTION) {
        (void)sle_disconnect_all_remote_device();
    }

    uint64_t deadline = uapi_tcxo_get_us() + SLE_DAP_TEARDOWN_WAIT_MS * 1000U;
    while (uapi_tcxo_get_us() < deadline) {
        if (!g_advertising && !g_scanning && g_connection == SLE_DAP_NO_CONNECTION) {
            break;
        }
        osal_msleep(20);
    }

    unsigned int irq = osal_irq_lock();
    g_connection = SLE_DAP_NO_CONNECTION;
    g_host_property = 0;
    g_host_ready = false;
    g_connecting = false;
    g_connect_deadline_us = 0ULL;
    e528h_sle_handshake_reset(&g_handshake);
    g_connection_epoch++;
    reset_rate_state_locked(g_connection_epoch);
    clear_select_candidate_locked();
    g_advertising = false;
    g_scanning = false;
    g_mtu_size = 0U;
    g_link_rssi = 0;
    e528h_sle_param_ctrl_reset(&g_param_ctrl, g_connection_epoch, SLE_DAP_NO_CONNECTION, SLE_DAP_INTERVAL);
    (void)memset(&g_peer_address, 0, sizeof(g_peer_address));
    osal_irq_restore(irq);
    sle_credit_wake_waiters();
    e528h_dap_led_clear_activity(E528H_STREAM_SINK_SLE);
    if (g_active_role == E528H_ROLE_HOST) {
        wake_host_waiters_on_disconnect();
        e528h_dap_bin_sle_disconnected();
    }
    notify_target_release();
}

static void apply_active_role_locked(e528h_active_role_t new_role, bool force_restart)
{
    if (!g_sle_enabled) {
        g_active_role = new_role;
        return;
    }
    if (!force_restart && g_active_role == new_role &&
        ((new_role == E528H_ROLE_HOST && (g_host_ready || g_scanning || g_connecting || g_connection != SLE_DAP_NO_CONNECTION)) ||
         (new_role == E528H_ROLE_TARGET && (g_advertising || g_connection != SLE_DAP_NO_CONNECTION)))) {
        return;
    }
    teardown_active_radio_locked();
    backoff_clear_all();
    g_active_role = new_role;
    g_switching = false;
    if (new_role == E528H_ROLE_HOST) {
        SLE_LOG("E528H SLE DAP switched to HOST (scanning)\r\n");
        start_scan();
    } else {
        SLE_LOG("E528H SLE DAP switched to TARGET (advertising)\r\n");
        start_advertising();
    }
}

static bool wait_for_sle_enabled(uint32_t timeout_ms)
{
    uint64_t deadline = uapi_tcxo_get_us() + (uint64_t)timeout_ms * 1000U;
    while (!g_sle_enabled && uapi_tcxo_get_us() < deadline) {
        osal_msleep(20);
    }
    return g_sle_enabled;
}

static void update_sle_pause_flag(uint8_t flag, bool busy, bool disconnect_target_on_pause)
{
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    unsigned int irq = osal_irq_lock();
    e528h_sle_pause_action_t action = e528h_sle_pause_update(
        &g_pause_state, g_active_role == E528H_ROLE_TARGET, flag, busy, disconnect_target_on_pause);
    osal_irq_restore(irq);

    bool wait_idle_stop = false;
    if (action != E528H_SLE_PAUSE_ACT_NONE && g_sle_enabled && !g_switching) {
        if (action == E528H_SLE_PAUSE_ACT_DISCONNECT_TARGET) {
            if (g_active_role == E528H_ROLE_TARGET && g_connection != SLE_DAP_NO_CONNECTION) {
                teardown_active_radio_locked();
                g_switching = false;
            } else if (g_connection == SLE_DAP_NO_CONNECTION) {
                if (g_advertising) {
                    (void)sle_stop_announce(SLE_DAP_ADV_HANDLE);
                }
                if (g_scanning) {
                    (void)sle_stop_seek();
                }
                wait_idle_stop = g_advertising || g_scanning;
            }
        } else if (action == E528H_SLE_PAUSE_ACT_STOP_IDLE_RADIO) {
            if (g_connection == SLE_DAP_NO_CONNECTION) {
                if (g_advertising) {
                    (void)sle_stop_announce(SLE_DAP_ADV_HANDLE);
                }
                if (g_scanning) {
                    (void)sle_stop_seek();
                }
                if (g_connecting) {
                    (void)sle_create_connection_cancel();
                    irq = osal_irq_lock();
                    g_connecting = false;
                    g_connect_deadline_us = 0ULL;
                    (void)memset(&g_peer_address, 0, sizeof(g_peer_address));
                    osal_irq_restore(irq);
                }
                wait_idle_stop = g_advertising || g_scanning;
            }
        } else if (action == E528H_SLE_PAUSE_ACT_RESUME_RADIO && g_connection == SLE_DAP_NO_CONNECTION) {
            if (g_active_role == E528H_ROLE_HOST) {
                if (!g_scanning && !g_connecting) {
                    start_scan();
                }
            } else if (!g_advertising) {
                start_advertising();
            }
        }
    }
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
    /* Wait for idle radio stop outside g_role_mutex so other callers are not blocked (FW-H15). */
    if (wait_idle_stop) {
        uint64_t deadline = uapi_tcxo_get_us() + 150000ULL;
        while ((g_advertising || g_scanning) && uapi_tcxo_get_us() < deadline) {
            osal_msleep(10);
        }
    }
}

void e528h_dap_sle_set_wired_busy(bool busy)
{
    update_sle_pause_flag(SLE_PAUSE_WIRED_STREAM, busy, false);
}

void e528h_dap_sle_set_wired_dap_busy(bool busy)
{
    update_sle_pause_flag(SLE_PAUSE_WIRED_DAP, busy, false);
}

void e528h_dap_sle_set_wired_session_busy(bool busy)
{
    update_sle_pause_flag(SLE_PAUSE_WIRED_SESSION, busy, true);
}

void e528h_dap_sle_set_wifi_busy(bool busy)
{
    update_sle_pause_flag(SLE_PAUSE_WIFI_TARGET, busy, true);
}

/* An old scanner must never stop or clear the next role's scan. */
static void invalidate_discovery_locked(void)
{
    g_role_change_seq++;
    if (g_discovery_scan_only) {
        g_switching = true;
        g_discovery_scan_only = false;
    }
}

bool e528h_dap_sle_set_mode(e528h_boot_mode_t mode, bool persist)
{
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    g_runtime_mode = mode;
    bool was_discovering = g_discovery_scan_only;
    invalidate_discovery_locked();
    bool ok = true;
    if (persist) {
        g_saved_mode = mode;
        ok = save_nv_config();
    }
    e528h_active_role_t desired = (mode == E528H_BOOT_HOST) ? E528H_ROLE_HOST : E528H_ROLE_TARGET;
    apply_active_role_locked(desired, was_discovering);
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
    return ok;
}

bool e528h_dap_sle_set_peer(const uint8_t *addr, bool persist)
{
    if (addr != NULL) {
        if (!is_valid_unicast_mac(addr)) {
            return false;
        }
        if (!is_zero_mac(g_local_address.addr) && memcmp(addr, g_local_address.addr, SLE_ADDR_LEN) == 0) {
            return false;
        }
    }
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    unsigned int irq = osal_irq_lock();
    bool changed = false;
    if (addr == NULL) {
        changed = g_peer_pinned;
        g_peer_pinned = false;
        (void)memset(&g_pinned_address, 0, sizeof(g_pinned_address));
    } else {
        changed = !g_peer_pinned || memcmp(g_pinned_address.addr, addr, SLE_ADDR_LEN) != 0;
        g_peer_pinned = true;
        g_pinned_address.type = SLE_ADDRESS_TYPE_PUBLIC;
        (void)memcpy(g_pinned_address.addr, addr, SLE_ADDR_LEN);
    }
    bool host_connected = (g_active_role == E528H_ROLE_HOST) && (g_connection != SLE_DAP_NO_CONNECTION);
    bool host_matches_peer =
        host_connected && (addr == NULL || memcmp(g_peer_address.addr, addr, SLE_ADDR_LEN) == 0);
    bool need_restart = false;
    if (g_sle_enabled) {
        if (g_active_role == E528H_ROLE_HOST) {
            need_restart = host_connected ? !host_matches_peer : changed;
        } else {
            need_restart = changed;
        }
    }
    osal_irq_restore(irq);
    backoff_clear_all();
    bool ok = true;
    if (persist) {
        ok = save_nv_config();
    }
    if (need_restart) {
        invalidate_discovery_locked();
        apply_active_role_locked(g_active_role, true);
    }
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
    return ok;
}

bool e528h_dap_sle_unpair_all(void)
{
    if (!wait_for_sle_enabled(SLE_DAP_STACK_WAIT_MS)) {
        return false;
    }
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    e528h_active_role_t role = g_active_role;
    bool ok = false;
    if (g_sle_enabled) {
        invalidate_discovery_locked();
        backoff_clear_all();
        teardown_active_radio_locked();
        ok = check_status("remove all pairs", sle_remove_all_pairs());
        if (ok) {
            /* Give the async SM worker time to free in-RAM security links before restarting radio.
             * Do not gate on sle_get_paired_devices_num(), because WS63 retains disconnected
             * boot-recovered conn_nodes until reboot even after NV keys and SM links are wiped. */
            osal_msleep(30);
        }
        g_switching = false;
        if (role == E528H_ROLE_HOST) {
            start_scan();
        } else {
            start_advertising();
        }
    }
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
    return ok;
}

void e528h_dap_sle_restart_host_link(void)
{
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    if (g_active_role == E528H_ROLE_HOST && (g_connection != SLE_DAP_NO_CONNECTION || g_connecting)) {
        invalidate_discovery_locked();
        apply_active_role_locked(E528H_ROLE_HOST, true);
    }
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
}

uint32_t e528h_dap_sle_link_generation(void)
{
    return g_connection_epoch;
}

uint16_t e528h_dap_sle_stream_limit(uint32_t generation)
{
    unsigned int irq = osal_irq_lock();
    uint16_t mtu = e528h_dap_sle_target_session_is_current(generation) ? g_mtu_size : 0U;
    osal_irq_restore(irq);
    return e528h_sle_max_stream_payload(mtu, E528H_STREAM_MAX_PAYLOAD);
}

bool e528h_dap_sle_link_ready(void)
{
    unsigned int irq = osal_irq_lock();
    bool ready = !g_switching && (g_active_role == E528H_ROLE_HOST ? g_host_ready :
                                 g_connection != SLE_DAP_NO_CONNECTION && g_mtu_size != 0U);
    osal_irq_restore(irq);
    return ready;
}

bool e528h_dap_sle_target_session_is_current(uint32_t generation)
{
    return !g_switching && g_active_role == E528H_ROLE_TARGET && g_connection != SLE_DAP_NO_CONNECTION &&
           generation == g_connection_epoch;
}

uint64_t e528h_dap_sle_last_rx_us(void)
{
    unsigned int irq = osal_irq_lock();
    uint64_t ts = g_last_sle_rx_us;
    osal_irq_restore(irq);
    return ts;
}

void e528h_dap_sle_get_status(e528h_sle_status_t *status)
{
    if (status == NULL) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    status->saved_mode = g_saved_mode;
    status->runtime_mode = g_runtime_mode;
    status->active_role = g_active_role;
    status->sle_enabled = g_sle_enabled;
    status->advertising = g_advertising;
    status->scanning = g_scanning;
    status->connecting = g_connecting;
    status->connected = (g_connection != SLE_DAP_NO_CONNECTION);
    status->host_ready = g_host_ready;
    status->peer_pinned = g_peer_pinned;
    status->tx_phy = g_tx_phy;
    status->mcs = g_mcs;
    status->conn_interval = g_conn_interval;
    status->mtu_size = g_mtu_size;
    status->link_rssi = g_link_rssi;
    (void)memcpy(status->local_addr, g_local_address.addr, SLE_ADDR_LEN);
    (void)memcpy(status->peer_addr, g_peer_address.addr, SLE_ADDR_LEN);
    (void)memcpy(status->pinned_addr, g_pinned_address.addr, SLE_ADDR_LEN);
    osal_irq_restore(irq);
}

static bool scan_entry_better(const e528h_scan_entry_t *a, const e528h_scan_entry_t *b,
                              const uint8_t local_addr[SLE_ADDR_LEN])
{
    return e528h_sle_scan_candidate_better(a->peer_pinned, a->pinned_addr, a->rssi, a->age_ms,
                                           b->peer_pinned, b->pinned_addr, b->rssi, b->age_ms, local_addr);
}

size_t e528h_dap_sle_get_scan_cache(e528h_scan_entry_t *out, size_t max_entries)
{
    if (out == NULL || max_entries == 0U) {
        return 0U;
    }
    uint64_t now = uapi_tcxo_get_us();
    uint64_t ttl_us = (uint64_t)SLE_DAP_SCAN_CACHE_TTL_MS * 1000ULL;
    uint8_t local_addr[SLE_ADDR_LEN];
    size_t count = 0U;
    unsigned int irq = osal_irq_lock();
    (void)memcpy(local_addr, g_local_address.addr, SLE_ADDR_LEN);
    for (size_t i = 0; i < E528H_SCAN_CACHE_MAX && count < max_entries; i++) {
        if (!g_scan_cache[i].valid) {
            continue;
        }
        uint64_t age_us = (now >= g_scan_cache[i].seen_us) ? (now - g_scan_cache[i].seen_us) : 0ULL;
        if (age_us > ttl_us) {
            g_scan_cache[i].valid = false;
            continue;
        }
        (void)memcpy(out[count].addr, g_scan_cache[i].addr, SLE_ADDR_LEN);
        out[count].rssi = g_scan_cache[i].rssi;
        out[count].peer_pinned = g_scan_cache[i].peer_pinned;
        (void)memcpy(out[count].pinned_addr, g_scan_cache[i].pinned_addr, SLE_ADDR_LEN);
        out[count].age_ms = (uint32_t)(age_us / 1000ULL);
        count++;
    }
    osal_irq_restore(irq);
    for (size_t i = 1U; i < count; i++) {
        e528h_scan_entry_t key = out[i];
        size_t j = i;
        while (j > 0U && scan_entry_better(&key, &out[j - 1U], local_addr)) {
            out[j] = out[j - 1U];
            j--;
        }
        out[j] = key;
    }
    return count;
}

bool e528h_dap_sle_active_scan(uint32_t duration_ms)
{
    if (duration_ms == 0U) {
        duration_ms = 1200U;
    }
    if (duration_ms < 200U) {
        duration_ms = 200U;
    } else if (duration_ms > 3000U) {
        duration_ms = 3000U;
    }
    if (!wait_for_sle_enabled(SLE_DAP_STACK_WAIT_MS)) {
        return false;
    }
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    if (!g_sle_enabled || g_discovery_scan_only || is_sle_radio_paused_for_role(E528H_ROLE_HOST) ||
        e528h_dap_stream_running_sink() == E528H_STREAM_SINK_SLE ||
        e528h_dap_port_owner() == E528H_STREAM_SINK_SLE) {
        if (g_role_mutex_ready) {
            osal_mutex_unlock(&g_role_mutex);
        }
        return false;
    }

    e528h_active_role_t saved_role = g_active_role;
    uint32_t scan_seq = g_role_change_seq;
    unsigned int irq = osal_irq_lock();
    (void)memset(g_scan_cache, 0, sizeof(g_scan_cache));
    clear_select_candidate_locked();
    g_discovery_scan_only = true;
    osal_irq_restore(irq);

    teardown_active_radio_locked();
    g_active_role = E528H_ROLE_HOST;
    g_switching = false;
    start_scan();

    /* Release g_role_mutex across the 200..3000 ms scan sleep so pause/role updates do not block (FW-H15). */
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }

    uint64_t deadline = uapi_tcxo_get_us() + (uint64_t)duration_ms * 1000ULL;
    while (uapi_tcxo_get_us() < deadline && !is_sle_radio_paused_for_role(E528H_ROLE_HOST) &&
           g_role_change_seq == scan_seq) {
        osal_msleep(40U);
    }

    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    if (g_role_change_seq == scan_seq) {
        /* Forced restore already stops and drains the old seek under the role lock. */
        g_switching = true;
        g_discovery_scan_only = false;
        apply_active_role_locked(saved_role, true);
    }

    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
    return true;
}

static void drain_host_replies_locked(void)
{
    uint32_t length = sizeof(g_host_rx_frame);
    while (osal_msg_queue_read_copy(g_host_replies, &g_host_rx_frame, &length, 0) == OSAL_SUCCESS) {
        length = sizeof(g_host_rx_frame);
    }
}

static bool ensure_host_ready(uint16_t *conn_id_out, uint16_t *handle_out, uint32_t *epoch_out)
{
    if (!wait_for_sle_enabled(SLE_DAP_STACK_WAIT_MS)) {
        return false;
    }

    bool promoted = false;
    if (g_active_role != E528H_ROLE_HOST) {
        if (g_runtime_mode == E528H_BOOT_TARGET) {
            return false;
        }
        if (g_role_mutex_ready) {
            (void)osal_mutex_lock(&g_role_mutex);
        }
        if (g_active_role != E528H_ROLE_HOST && g_runtime_mode != E528H_BOOT_TARGET) {
            apply_active_role_locked(E528H_ROLE_HOST, false);
            promoted = true;
        }
        if (g_role_mutex_ready) {
            osal_mutex_unlock(&g_role_mutex);
        }
    }

    if (!g_host_ready) {
        uint32_t wait_ms = promoted ? SLE_DAP_PROMOTE_WAIT_MS : SLE_DAP_LINK_WAIT_MS;
        uint64_t connect_deadline = uapi_tcxo_get_us() + (uint64_t)wait_ms * 1000U;
        while (!g_host_ready && g_active_role == E528H_ROLE_HOST && uapi_tcxo_get_us() < connect_deadline) {
            osal_msleep(20);
        }
    }

    unsigned int irq = osal_irq_lock();
    bool ready = g_host_ready && (g_active_role == E528H_ROLE_HOST) && !g_switching;
    *conn_id_out = g_connection;
    *handle_out = g_host_property;
    if (epoch_out != NULL) {
        *epoch_out = g_connection_epoch;
    }
    osal_irq_restore(irq);
    return ready;
}

void e528h_dap_sle_set_async_mode(bool enable)
{
    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }
    g_async_mode = enable;
    drain_host_replies_locked();
    if (g_exchange_mutex_ready) {
        osal_mutex_unlock(&g_exchange_mutex);
    }
}

bool e528h_dap_sle_send_async(uint32_t seq, const uint8_t *packet, size_t size)
{
    if (packet == NULL || size == 0U || size > DAP_PACKET_SIZE) {
        return false;
    }
    if (size == 1U && packet[0] == ID_DAP_TransferAbort && (seq & SLE_TAG_MASK) != SLE_TAG_STREAM_CTRL) {
        /* Abort must bypass the mutex held by a synchronous AT exchange awaiting its reply. */
        unsigned int irq = osal_irq_lock();
        bool ready = g_host_ready && g_active_role == E528H_ROLE_HOST;
        uint16_t conn = g_connection;
        uint16_t property = g_host_property;
        uint32_t epoch = g_connection_epoch;
        osal_irq_restore(irq);
        if (!ready || !wait_sle_tx_credit(50U) || g_connection_epoch != epoch) {
            return false;
        }
        uint8_t frame[sizeof(seq) + 1U];
        (void)memcpy(frame, &seq, sizeof(seq));
        frame[sizeof(seq)] = ID_DAP_TransferAbort;
        ssapc_write_param_t write = {
            .handle = property,
            .type = SSAP_PROPERTY_TYPE_VALUE,
            .data = frame,
            .data_len = sizeof(frame),
        };
        return check_status("send transfer abort", ssapc_write_cmd(g_client, conn, &write));
    }
    uint16_t conn_id = SLE_DAP_NO_CONNECTION;
    uint16_t handle = 0U;
    uint32_t epoch = 0U;
    if (!ensure_host_ready(&conn_id, &handle, &epoch)) {
        return false;
    }
    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }
    bool ok = false;
    /* Re-verify connection epoch after mutex acquisition and TX credit wait (FW-M17). */
    if (g_host_ready && g_active_role == E528H_ROLE_HOST && !g_switching &&
        g_connection == conn_id && g_connection_epoch == epoch && wait_sle_tx_credit(50U) &&
        g_host_ready && g_active_role == E528H_ROLE_HOST && !g_switching &&
        g_connection == conn_id && g_connection_epoch == epoch) {
        g_host_tx_frame.sequence = seq;
        (void)memcpy(g_host_tx_frame.packet, packet, size);
        ssapc_write_param_t write = {
            .handle = handle,
            .type = SSAP_PROPERTY_TYPE_VALUE,
            .data = (uint8_t *)&g_host_tx_frame,
            .data_len = (uint16_t)(sizeof(g_host_tx_frame.sequence) + size),
        };
        ok = check_status("send async request", ssapc_write_cmd(g_client, conn_id, &write));
    }
    if (g_exchange_mutex_ready) {
        osal_mutex_unlock(&g_exchange_mutex);
    }
    return ok;
}

bool e528h_dap_sle_recv_async(uint32_t *seq, uint8_t response[DAP_PACKET_SIZE], uint16_t *rsp_len, uint32_t timeout_ms)
{
    if (!g_async_mode || seq == NULL || response == NULL || rsp_len == NULL) {
        return false;
    }
    uint32_t length = sizeof(g_async_rx_frame);
    unsigned int ticks = (timeout_ms == OSAL_WAIT_FOREVER) ? OSAL_WAIT_FOREVER : (LOS_MS2Tick(timeout_ms) + 1U);
    if (osal_msg_queue_read_copy(g_host_replies, &g_async_rx_frame, &length, ticks) != OSAL_SUCCESS) {
        return false;
    }
    if (length <= sizeof(g_async_rx_frame.sequence) || length > sizeof(g_async_rx_frame)) {
        return false;
    }
    uint16_t payload_len = (uint16_t)(length - sizeof(g_async_rx_frame.sequence));
    *seq = g_async_rx_frame.sequence;
    *rsp_len = payload_len;
    (void)memcpy(response, g_async_rx_frame.packet, payload_len);
    return true;
}

bool e528h_dap_sle_send_stream(uint32_t generation, uint16_t seq, uint8_t *payload, uint16_t size,
                               uint32_t *credit_waits_out, uint32_t *credit_wait_us_out,
                               const volatile bool *abort_flag)
{
    if (payload == NULL || size == 0U || size > E528H_STREAM_MAX_PAYLOAD) {
        return false;
    }
    unsigned int irq = osal_irq_lock();
    bool ready = (g_active_role == E528H_ROLE_TARGET) && (g_connection != SLE_DAP_NO_CONNECTION) && !g_switching;
    uint16_t conn_id = g_connection;
    uint16_t handle = g_server_property;
    uint32_t epoch = g_connection_epoch;
    uint16_t mtu = g_mtu_size;
    osal_irq_restore(irq);
    /* Enforce effective negotiated MTU bound on stream payload (FW-H17). */
    if (!ready || handle == 0U || epoch != generation ||
        size > e528h_sle_max_stream_payload(mtu, E528H_STREAM_MAX_PAYLOAD)) {
        return false;
    }

    /* Write the 4-byte SLE stream tag into the caller-provided leading headroom (zero copy). */
    uint32_t tag = SLE_TAG_STREAM_DATA | (uint32_t)seq;
    uint8_t *frame = payload - sizeof(tag);
    (void)memcpy(frame, &tag, sizeof(tag));

    ssaps_ntf_ind_t notification = {
        .handle = handle,
        .type = SSAP_PROPERTY_TYPE_VALUE,
        .value_len = (uint16_t)(sizeof(tag) + size),
        .value = frame,
    };

    uint64_t deadline = uapi_tcxo_get_us() + 80000ULL;
    for (uint8_t attempt = 0U; attempt < 16U; attempt++) {
        /* Unified single-point credit & control-reply arbitration loop (re-checked after every wakeup). */
        for (;;) {
            if ((abort_flag != NULL && *abort_flag) || g_connection_epoch != epoch ||
                g_connection != conn_id || g_active_role != E528H_ROLE_TARGET) {
                return false;
            }
            uint8_t credits = gle_tx_acb_data_num_get();
            e528h_sle_stream_tx_gate_t gate = e528h_sle_stream_tx_gate(g_sle_ctrl_reply_pending, credits);
            if (gate == E528H_SLE_STREAM_TX_OK) {
                break;
            }
            uint64_t now = uapi_tcxo_get_us();
            if (now >= deadline) {
                return false;
            }
            uint64_t rem = deadline - now;
            if (gate == E528H_SLE_STREAM_TX_YIELD_CTRL) {
                uint32_t step = (rem < 1000ULL) ? (uint32_t)rem : 1000U;
                if (step < 100U) {
                    step = 100U;
                }
                sle_wait_credit_step(step);
            } else {
                if (credit_waits_out != NULL) {
                    (*credit_waits_out)++;
                }
                uint32_t step = (rem < SLE_CREDIT_WAIT_STEP_US) ? (uint32_t)rem : SLE_CREDIT_WAIT_STEP_US;
                if (step < 100U) {
                    step = 100U;
                }
                uint64_t wait_t0 = uapi_tcxo_get_us();
                sle_wait_credit_step(step);
                if (credit_wait_us_out != NULL) {
                    uint64_t wait_t1 = uapi_tcxo_get_us();
                    if (wait_t1 > wait_t0) {
                        *credit_wait_us_out += (uint32_t)(wait_t1 - wait_t0);
                    }
                }
            }
        }

        if ((abort_flag != NULL && *abort_flag) || g_connection_epoch != epoch ||
            g_connection != conn_id || g_active_role != E528H_ROLE_TARGET) {
            return false;
        }
        if (g_target_tx_mutex_ready) {
            (void)osal_mutex_lock(&g_target_tx_mutex);
        }
        /* Re-verify control reply priority at the exact submit point so credits recovering 0->1/2 stay reserved. */
        e528h_sle_stream_tx_gate_t submit_gate =
            e528h_sle_stream_tx_gate(g_sle_ctrl_reply_pending, gle_tx_acb_data_num_get());
        ready = g_connection_epoch == generation && g_connection == conn_id && !g_switching;
        errcode_t ret = (ready && submit_gate == E528H_SLE_STREAM_TX_OK)
                            ? ssaps_notify_indicate(g_server, conn_id, &notification)
                            : ERRCODE_FAIL;
        if (g_target_tx_mutex_ready) {
            osal_mutex_unlock(&g_target_tx_mutex);
        }
        if (ret == ERRCODE_SUCC) {
            return true;
        }
        if (uapi_tcxo_get_us() >= deadline) {
            return false;
        }
        uint64_t rem = deadline - uapi_tcxo_get_us();
        uint32_t step = (submit_gate == E528H_SLE_STREAM_TX_YIELD_CTRL) ? 1000U : SLE_CREDIT_WAIT_STEP_US;
        if (rem < step) {
            step = (uint32_t)rem;
        }
        if (step < 100U) {
            step = 100U;
        }
        sle_wait_credit_step(step);
    }
    return false;
}

static void wait_param_inflight_locked(uint32_t epoch, uint16_t conn_id, uint32_t max_wait_ms)
{
    uint64_t deadline = uapi_tcxo_get_us() + (uint64_t)max_wait_ms * 1000ULL;
    for (;;) {
        uint64_t now = uapi_tcxo_get_us();
        unsigned int irq = osal_irq_lock();
        (void)e528h_sle_param_poll_timeout(&g_param_ctrl, now);
        bool waiting = g_param_ctrl.inflight && g_connection_epoch == epoch && g_connection == conn_id && !g_switching;
        osal_irq_restore(irq);
        if (!waiting || now >= deadline) {
            break;
        }
        uint64_t rem_ms = (deadline - now + 999ULL) / 1000ULL;
        uint32_t step_ms = (rem_ms > 25ULL) ? 25U : (uint32_t)rem_ms;
        if (g_intv_update_sem_ready) {
            (void)osal_sem_down_timeout(&g_intv_update_sem, step_ms);
        } else {
            osal_msleep(step_ms);
        }
    }
    unsigned int irq = osal_irq_lock();
    (void)e528h_sle_param_poll_timeout(&g_param_ctrl, uapi_tcxo_get_us());
    osal_irq_restore(irq);
}

static bool execute_param_update_locked(uint32_t epoch, uint16_t conn_id, uint16_t target_slots,
                                        e528h_sle_param_reason_t reason, uint32_t stream_token, uint32_t wait_ms)
{
    if (conn_id == SLE_DAP_NO_CONNECTION || target_slots < 2U) {
        return false;
    }
    /* Serialize all LL parameter updates: never overlap two sle_update_connect_param requests. */
    wait_param_inflight_locked(epoch, conn_id, wait_ms);

    uint64_t now = uapi_tcxo_get_us();
    bool already_stable = false;
    unsigned int irq = osal_irq_lock();
    bool valid_conn = (g_connection_epoch == epoch && g_connection == conn_id && !g_switching);
    bool began = valid_conn &&
                 e528h_sle_param_begin_request(&g_param_ctrl, epoch, conn_id, target_slots, reason, stream_token, now,
                                               (uint64_t)wait_ms * 1000ULL, &already_stable);
    osal_irq_restore(irq);
    if (!began) {
        return false;
    }
    if (already_stable) {
        return true;
    }

    if (g_intv_update_sem_ready) {
        while (osal_sem_down_timeout(&g_intv_update_sem, 0U) == OSAL_SUCCESS) {
        }
    }
    sle_connection_param_update_t param = {
        .conn_id = conn_id,
        .interval_min = target_slots,
        .interval_max = target_slots,
        .max_latency = 0U,
        .supervision_timeout = SLE_DAP_SUPERVISION_TIMEOUT,
    };
    errcode_t ret = sle_update_connect_param(&param);
    if (ret != ERRCODE_SUCC) {
        irq = osal_irq_lock();
        e528h_sle_param_submit_failed(&g_param_ctrl, epoch, conn_id, (uint32_t)ret);
        osal_irq_restore(irq);
        return false;
    }

    wait_param_inflight_locked(epoch, conn_id, wait_ms);

    irq = osal_irq_lock();
    bool ok = (g_connection_epoch == epoch && g_connection == conn_id && !g_switching && !g_param_ctrl.inflight &&
               !g_param_ctrl.last_failed && g_param_ctrl.current_confirmed &&
               g_param_ctrl.current_intv == target_slots);
    osal_irq_restore(irq);
    if (ok) {
        /* Let the WS63 SLE LL instant settle before the next ssapc_write_cmd or param update. */
        (void)LOS_TaskDelay(1U);
    }
    return ok;
}

static void service_pending_param_locked(bool force_restore_now)
{
    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    (void)e528h_sle_param_poll_timeout(&g_param_ctrl, now);
    bool is_host = (g_active_role == E528H_ROLE_HOST);
    uint16_t conn_id = g_connection;
    uint32_t epoch = g_connection_epoch;
    bool inflight = g_param_ctrl.inflight;
    osal_irq_restore(irq);

    if (!is_host || conn_id == SLE_DAP_NO_CONNECTION || g_switching) {
        return;
    }
    if (inflight && force_restore_now) {
        wait_param_inflight_locked(epoch, conn_id, SLE_INTV_RESTORE_WAIT_MS);
    }

    uint16_t target = 0U;
    e528h_sle_param_reason_t reason = E528H_SLE_PARAM_REASON_NONE;
    uint32_t tok = 0U;
    irq = osal_irq_lock();
    bool take = (g_connection_epoch == epoch && g_connection == conn_id && !g_switching) &&
                e528h_sle_param_take_pending(&g_param_ctrl, uapi_tcxo_get_us(), force_restore_now, &target, &reason,
                                             &tok);
    osal_irq_restore(irq);
    if (take && target >= 2U) {
        uint32_t wait_ms = (reason == E528H_SLE_PARAM_REASON_STREAM_RESTORE) ? SLE_INTV_RESTORE_WAIT_MS
                                                                             : SLE_INTV_BOOST_WAIT_MS;
        (void)execute_param_update_locked(epoch, conn_id, target, reason, tok, wait_ms);
    }
}

static void wait_phy_inflight_locked(uint32_t epoch, uint16_t conn_id, uint32_t max_wait_ms)
{
    uint64_t deadline = uapi_tcxo_get_us() + (uint64_t)max_wait_ms * 1000ULL;
    for (;;) {
        uint64_t now = uapi_tcxo_get_us();
        unsigned int irq = osal_irq_lock();
        (void)e528h_sle_rate_ctrl_poll_timeout(&g_rate_ctrl, now);
        bool waiting = g_rate_ctrl.phy_pending && g_connection_epoch == epoch && g_connection == conn_id && !g_switching;
        osal_irq_restore(irq);
        if (!waiting || now >= deadline) {
            break;
        }
        uint64_t rem_ms = (deadline - now + 999ULL) / 1000ULL;
        uint32_t step_ms = (rem_ms > 25ULL) ? 25U : (uint32_t)rem_ms;
        if (g_phy_update_sem_ready) {
            (void)osal_sem_down_timeout(&g_phy_update_sem, step_ms);
        } else {
            osal_msleep(step_ms);
        }
    }
    unsigned int irq = osal_irq_lock();
    (void)e528h_sle_rate_ctrl_poll_timeout(&g_rate_ctrl, uapi_tcxo_get_us());
    osal_irq_restore(irq);
}

static void service_pending_rate_locked(bool wait_confirm)
{
    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    bool is_host = (g_active_role == E528H_ROLE_HOST && g_host_ready);
    uint16_t conn_id = g_connection;
    uint32_t epoch = g_connection_epoch;
    bool switching = g_switching;
    bool pending = g_rate_ctrl.phy_pending;
    osal_irq_restore(irq);
    if (!is_host || conn_id == SLE_DAP_NO_CONNECTION || switching) {
        return;
    }
    if (pending && wait_confirm) {
        wait_phy_inflight_locked(epoch, conn_id, 400U);
    }

    e528h_sle_rate_profile_t prof;
    now = uapi_tcxo_get_us();
    irq = osal_irq_lock();
    bool take = (g_connection_epoch == epoch && g_connection == conn_id && !g_switching && g_host_ready) &&
                e528h_sle_rate_ctrl_take_pending_request(&g_rate_ctrl, now, &prof);
    osal_irq_restore(irq);
    if (take && submit_rate_profile_locked(conn_id, &prof, now) && wait_confirm) {
        wait_phy_inflight_locked(epoch, conn_id, 400U);
    }
}

void e528h_dap_sle_ensure_rate_recovered(void)
{
    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }
    unsigned int irq = osal_irq_lock();
    bool need = g_rate_ctrl.recovery_pending || g_rate_ctrl.fallback_pending || g_rate_ctrl.phy_pending;
    osal_irq_restore(irq);
    if (need) {
        service_pending_rate_locked(true);
    }
    if (g_exchange_mutex_ready) {
        osal_mutex_unlock(&g_exchange_mutex);
    }
}

bool e528h_dap_sle_set_rate_policy(uint8_t mode, uint8_t fixed_tier)
{
    if (mode > (uint8_t)E528H_SLE_RATE_MODE_FIXED || fixed_tier > E528H_SLE_RATE_TIER_MAX) {
        return false;
    }
    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }
    unsigned int irq = osal_irq_lock();
    e528h_sle_rate_ctrl_set_mode(&g_rate_ctrl, (e528h_sle_rate_mode_t)mode, fixed_tier);
    osal_irq_restore(irq);
    service_pending_rate_locked(true);
    if (g_exchange_mutex_ready) {
        osal_mutex_unlock(&g_exchange_mutex);
    }
    return true;
}

bool e528h_dap_sle_set_flash_freeze(bool frozen)
{
    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }
    unsigned int irq = osal_irq_lock();
    e528h_sle_rate_ctrl_set_flash_freeze(&g_rate_ctrl, frozen);
    osal_irq_restore(irq);
    if (frozen) {
        service_pending_rate_locked(true);
    }
    if (g_exchange_mutex_ready) {
        osal_mutex_unlock(&g_exchange_mutex);
    }
    return true;
}

void e528h_dap_sle_set_active_stream_sid(uint16_t sid, uint32_t link_gen)
{
    unsigned int irq = osal_irq_lock();
    if (link_gen == 0U || link_gen == g_connection_epoch) {
        e528h_sle_air_seq_set_active_sid(&g_host_air_seq, g_connection_epoch, sid);
        g_rate_prev_rx_frames = g_host_air_seq.rx_frames;
        g_rate_prev_seq_gaps = g_host_air_seq.seq_gaps;
        g_rate_prev_uart_drops = e528h_uart0_host_stream_uart_tx_drops();
    }
    osal_irq_restore(irq);
}

void e528h_dap_sle_on_stream_stop_confirmed(uint32_t link_gen)
{
    unsigned int irq = osal_irq_lock();
    if (link_gen == 0U || link_gen == g_connection_epoch) {
        e528h_sle_air_seq_set_active_sid(&g_host_air_seq, g_connection_epoch, 0U);
        g_rate_prev_rx_frames = g_host_air_seq.rx_frames;
        g_rate_prev_seq_gaps = g_host_air_seq.seq_gaps;
        e528h_sle_rate_ctrl_on_stream_stop(&g_rate_ctrl);
    }
    osal_irq_restore(irq);
}

void e528h_dap_sle_ensure_param_settled(bool force_restore_now)
{
    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }
    service_pending_param_locked(force_restore_now);
    if (g_exchange_mutex_ready) {
        osal_mutex_unlock(&g_exchange_mutex);
    }
}

void e528h_dap_sle_set_stream_interval_boost_for(bool active, uint32_t link_gen, uint32_t stream_token)
{
    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }
    unsigned int irq = osal_irq_lock();
    bool is_host = (g_active_role == E528H_ROLE_HOST);
    uint16_t conn_id = g_connection;
    uint32_t epoch = g_connection_epoch;
    int8_t cur_rssi = g_link_rssi;
    bool epoch_match = (link_gen == 0U || link_gen == epoch);
    if (!active && is_host && conn_id != SLE_DAP_NO_CONNECTION && !g_switching && epoch_match) {
        /* Schedule deferred restore in task context so STOP replies never stall and back-to-back START cancels it. */
        (void)e528h_sle_param_schedule_restore(&g_param_ctrl, epoch, conn_id, stream_token, cur_rssi,
                                               SLE_DAP_STREAM_INTERVAL, uapi_tcxo_get_us(),
                                               E528H_SLE_PARAM_RESTORE_DEFER_US);
    }
    osal_irq_restore(irq);

    if (active && is_host && conn_id != SLE_DAP_NO_CONNECTION && !g_switching && epoch_match) {
        (void)execute_param_update_locked(epoch, conn_id, SLE_DAP_STREAM_INTERVAL, E528H_SLE_PARAM_REASON_STREAM_BOOST,
                                          stream_token, SLE_INTV_BOOST_WAIT_MS);
    }
    if (g_exchange_mutex_ready) {
        osal_mutex_unlock(&g_exchange_mutex);
    }
}

void e528h_dap_sle_set_stream_interval_boost(bool active)
{
    e528h_dap_sle_set_stream_interval_boost_for(active, 0U, 0U);
}

bool e528h_dap_sle_set_conn_interval(uint16_t interval_slots)
{
    if (interval_slots < 2U || interval_slots > 0x0C80U) {
        return false;
    }
    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }
    unsigned int irq = osal_irq_lock();
    uint16_t conn_id = g_connection;
    uint32_t epoch = g_connection_epoch;
    bool valid = (conn_id != SLE_DAP_NO_CONNECTION && !g_switching);
    osal_irq_restore(irq);
    bool ok = valid && execute_param_update_locked(epoch, conn_id, interval_slots, E528H_SLE_PARAM_REASON_USER, 0U,
                                                   600U);
    if (g_exchange_mutex_ready) {
        osal_mutex_unlock(&g_exchange_mutex);
    }
    return ok;
}

uint16_t e528h_dap_sle_exchange(const uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE])
{
    if (packet == NULL || size == 0U || size > DAP_PACKET_SIZE || response == NULL) {
        return 0;
    }
    uint16_t conn_id = SLE_DAP_NO_CONNECTION;
    uint16_t handle = 0U;
    uint32_t epoch = 0U;
    if (!ensure_host_ready(&conn_id, &handle, &epoch)) {
        return 0;
    }

    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }

    drain_host_replies_locked();

    /* Re-verify connection epoch after mutex and TX credit wait (FW-M17). */
    if (!g_host_ready || g_active_role != E528H_ROLE_HOST || g_switching ||
        g_connection != conn_id || g_connection_epoch != epoch || !wait_sle_tx_credit(50U) ||
        !g_host_ready || g_active_role != E528H_ROLE_HOST || g_switching ||
        g_connection != conn_id || g_connection_epoch != epoch) {
        if (g_exchange_mutex_ready) {
            osal_mutex_unlock(&g_exchange_mutex);
        }
        return 0;
    }

    uint32_t seq = ++g_sequence & SLE_TAG_DAP_SEQUENCE_MASK;
    g_host_tx_frame.sequence = seq;
    (void)memcpy(g_host_tx_frame.packet, packet, size);
    ssapc_write_param_t write = {
        .handle = handle,
        .type = SSAP_PROPERTY_TYPE_VALUE,
        .data = (uint8_t *)&g_host_tx_frame,
        .data_len = (uint16_t)(sizeof(g_host_tx_frame.sequence) + size),
    };
    if (!check_status("send request", ssapc_write_cmd(g_client, conn_id, &write))) {
        if (g_exchange_mutex_ready) {
            osal_mutex_unlock(&g_exchange_mutex);
        }
        return 0;
    }

    /* Do not retry a command whose reply was lost. Exit promptly on disconnect (FW-M17). */
    uint16_t out_size = 0;
    uint64_t deadline = uapi_tcxo_get_us() + SLE_DAP_REPLY_MS * 1000U;
    uint64_t now = uapi_tcxo_get_us();
    while (now < deadline && g_host_ready && g_connection_epoch == epoch && g_connection == conn_id) {
        uint32_t length = sizeof(g_host_rx_frame);
        uint32_t remaining_ms = (uint32_t)((deadline - now + 999U) / 1000U);
        if (osal_msg_queue_read_copy(g_host_replies, &g_host_rx_frame, &length, LOS_MS2Tick(remaining_ms) + 1U) !=
            OSAL_SUCCESS) {
            break;
        }
        if (g_connection_epoch != epoch || !g_host_ready) {
            break;
        }
        if (length > sizeof(g_host_rx_frame.sequence) && g_host_rx_frame.sequence == seq) {
            uint32_t response_size = length - sizeof(g_host_rx_frame.sequence);
            (void)memcpy(response, g_host_rx_frame.packet, response_size);
            out_size = (uint16_t)response_size;
            break;
        }
        now = uapi_tcxo_get_us();
    }
    if (out_size == 0U) {
        SLE_LOG("E528H SLE DAP reply timed out for command 0x%x\r\n", packet[0]);
    }
    if (g_exchange_mutex_ready) {
        osal_mutex_unlock(&g_exchange_mutex);
    }
    return out_size;
}

static bool setup_ssap_server(void)
{
    sle_uuid_t service_uuid = g_service_uuid;
    uint16_t service = 0;
    uint8_t value = 0;
    ssaps_property_info_t property = {
        .uuid = g_property_uuid,
        .permissions = SSAP_PERMISSION_WRITE | SSAP_PERMISSION_ENCRYPTION_NEED,
        .operate_indication = SSAP_OPERATE_INDICATION_BIT_WRITE_NO_RSP | SSAP_OPERATE_INDICATION_BIT_NOTIFY,
        .value_len = sizeof(value),
        .value = &value,
    };
    uint8_t notify_enabled[] = {1, 0};
    ssaps_desc_info_t descriptor = {
        .permissions = SSAP_PERMISSION_READ | SSAP_PERMISSION_ENCRYPTION_NEED,
        .type = SSAP_DESCRIPTOR_CLIENT_CONFIGURATION,
        .operate_indication = SSAP_OPERATE_INDICATION_BIT_READ,
        .value_len = sizeof(notify_enabled),
        .value = notify_enabled,
    };
    ssap_exchange_info_t info = {.mtu_size = SLE_DAP_MTU, .version = 1};

    return check_status("register server", ssaps_register_server(&service_uuid, &g_server)) &&
           check_status("add service", ssaps_add_service_sync(g_server, &service_uuid, true, &service)) &&
           check_status("add property", ssaps_add_property_sync(g_server, service, &property, &g_server_property)) &&
           check_status("enable notifications",
                        ssaps_add_descriptor_sync(g_server, service, g_server_property, &descriptor)) &&
           check_status("set server MTU", ssaps_set_info(g_server, &info)) &&
           check_status("start service", ssaps_start_service(g_server, service));
}

static bool setup_ssap_client(void)
{
    sle_uuid_t client_uuid = g_property_uuid;
    sle_default_connect_param_t connection = {
        .gt_negotiate = SLE_ANNOUNCE_ROLE_G_CAN_NEGO,
        .initiate_phys = 1,
        .min_interval = SLE_DAP_INTERVAL,
        .max_interval = SLE_DAP_INTERVAL,
        .scan_interval = SLE_DAP_INIT_SCAN_INTERVAL,
        .scan_window = SLE_DAP_INIT_SCAN_WINDOW,
        .timeout = SLE_DAP_SUPERVISION_TIMEOUT,
    };
    return check_status("register client", ssapc_register_client(&client_uuid, &g_client)) &&
           check_status("configure connection", sle_default_connection_param_set(&connection));
}

static void sle_enabled(errcode_t status)
{
    if (!check_status("enable", status)) {
        return;
    }
    if (is_zero_mac(g_local_address.addr)) {
        init_local_address(true);
    }
    sanitize_pinned_peer_against_local();
    if (!check_status("set local address", sle_set_local_addr(&g_local_address)) ||
        !setup_ssap_server() || !setup_ssap_client()) {
        return;
    }

    g_sle_enabled = true;
    SLE_LOG("E528H SLE DAP addr=%02X%02X%02X%02X%02X%02X role=%s\r\n",
            g_local_address.addr[0], g_local_address.addr[1], g_local_address.addr[2],
            g_local_address.addr[3], g_local_address.addr[4], g_local_address.addr[5],
            g_active_role == E528H_ROLE_HOST ? "HOST" : "TARGET");
    if (g_active_role == E528H_ROLE_HOST) {
        start_scan();
    } else {
        start_advertising();
    }
}

static bool register_ssap_callbacks(void)
{
    ssapc_callbacks_t client_callbacks = {
        .exchange_info_cb = mtu_changed,
        .ssapc_find_property_cbk = property_found,
        .find_structure_cmp_cb = discovery_complete,
        .notification_cb = received_reply,
    };
    ssaps_callbacks_t server_callbacks = {
        .mtu_changed_cb = server_mtu_changed,
        .write_request_cb = received_request,
    };
    sle_transmission_callbacks_t trans_callbacks = {
        .send_data_cb = sle_send_data_cbk,
    };
    (void)sle_transmission_register_callbacks(&trans_callbacks);
    return check_status("register client callbacks", ssapc_register_callbacks(&client_callbacks)) &&
           check_status("register server callbacks", ssaps_register_callbacks(&server_callbacks));
}

static void sle_watchdog_tick(uint8_t *idle_polls, uint64_t *last_rssi_poll_us)
{
    if (!g_sle_enabled || g_switching || g_discovery_scan_only || is_sle_radio_paused_for_role(g_active_role)) {
        *idle_polls = 0U;
        return;
    }
    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    e528h_active_role_t role = g_active_role;
    bool connecting = g_connecting;
    uint16_t conn_id = g_connection;
    bool connected = (conn_id != SLE_DAP_NO_CONNECTION);
    bool host_ready = g_host_ready;
    uint16_t mtu_size = g_mtu_size;
    bool scanning = g_scanning;
    bool advertising = g_advertising;
    bool select_active = g_select_active;
    uint64_t select_deadline = g_select_deadline_us;
    uint64_t connect_deadline = g_connect_deadline_us;
    bool hs_active = g_handshake.active;
    uint64_t handshake_deadline = g_handshake.deadline_us;
    osal_irq_restore(irq);

    if (!connected) {
        *last_rssi_poll_us = 0ULL;
    } else if (role == E528H_ROLE_TARGET || host_ready) {
        if (role == E528H_ROLE_HOST && host_ready && g_exchange_mutex_ready &&
            osal_mutex_trylock(&g_exchange_mutex)) {
            service_pending_param_locked(false);
            service_pending_rate_locked(false);
            if (g_rate_last_eval_us == 0ULL ||
                (now >= g_rate_last_eval_us && (now - g_rate_last_eval_us) >= SLE_DAP_RATE_EVAL_US)) {
                g_rate_last_eval_us = now;
                uint32_t uart_drops_now = e528h_uart0_host_stream_uart_tx_drops();
                irq = osal_irq_lock();
                int8_t cur_rssi = g_link_rssi;
                uint32_t cur_rssi_seq = g_link_rssi_seq;
                uint64_t cur_rssi_ts = g_link_rssi_ts_us;
                uint32_t rx_now = g_host_air_seq.rx_frames;
                uint32_t gaps_now = g_host_air_seq.seq_gaps;
                bool host_streaming = (g_host_air_seq.active_sid != 0U);
                osal_irq_restore(irq);
                uint32_t rx_delta = rx_now - g_rate_prev_rx_frames;
                uint32_t gaps_delta = gaps_now - g_rate_prev_seq_gaps;
                uint32_t uart_drops_delta = uart_drops_now - g_rate_prev_uart_drops;
                g_rate_prev_rx_frames = rx_now;
                g_rate_prev_seq_gaps = gaps_now;
                g_rate_prev_uart_drops = uart_drops_now;
                e528h_sle_rate_eval_input_t eval_in = {
                    .rssi = cur_rssi,
                    .rssi_seq = cur_rssi_seq,
                    .rssi_ts_us = cur_rssi_ts,
                    .rx_frames_delta = rx_delta,
                    .seq_gaps_delta = gaps_delta,
                    .streaming = host_streaming,
                    .tx_overloaded = (uart_drops_delta > 0U),
                };
                e528h_sle_rate_profile_t next_profile;
                irq = osal_irq_lock();
                bool switch_now = (g_connection == conn_id && g_host_ready && !g_switching) &&
                                  e528h_sle_rate_ctrl_eval(&g_rate_ctrl, &eval_in, now, &next_profile);
                osal_irq_restore(irq);
                if (switch_now) {
                    (void)submit_rate_profile_locked(conn_id, &next_profile, now);
                }
            }
            osal_mutex_unlock(&g_exchange_mutex);
        }
        bool streaming = (e528h_dap_stream_running_sink() == E528H_STREAM_SINK_SLE) ||
                         !e528h_dap_bin_stream_available();
        uint64_t rssi_period = streaming ? SLE_DAP_STREAM_RSSI_POLL_US : SLE_DAP_RSSI_POLL_US;
        if (*last_rssi_poll_us == 0ULL ||
            (now >= *last_rssi_poll_us && (now - *last_rssi_poll_us) >= rssi_period)) {
            *last_rssi_poll_us = now;
            (void)sle_read_remote_device_rssi(conn_id);
        }
    }

    bool hs_ready = (role == E528H_ROLE_HOST) ? host_ready : (mtu_size >= SLE_DAP_MIN_MTU);
    bool select_ready = (role == E528H_ROLE_HOST) && scanning && !connecting && !connected &&
                        select_active && select_deadline != 0ULL && now >= select_deadline;
    bool connect_timed_out = (role == E528H_ROLE_HOST) && connecting && !connected &&
                             connect_deadline != 0ULL && now >= connect_deadline;
    bool handshake_timed_out = connected && !hs_ready && hs_active &&
                               handshake_deadline != 0ULL && now >= handshake_deadline;
    bool unexpectedly_idle = !connected &&
                             ((role == E528H_ROLE_HOST && !scanning && !connecting) ||
                              (role == E528H_ROLE_TARGET && !advertising));
    if (unexpectedly_idle) {
        if (*idle_polls < UINT8_MAX) {
            (*idle_polls)++;
        }
    } else {
        *idle_polls = 0U;
    }
    bool need_idle_recovery = (*idle_polls >= SLE_DAP_IDLE_RECOVERY_POLLS);
    if (!select_ready && !connect_timed_out && !handshake_timed_out && !need_idle_recovery) {
        return;
    }

    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    if (!g_sle_enabled || g_switching || g_discovery_scan_only || is_sle_radio_paused_for_role(g_active_role)) {
        *idle_polls = 0U;
        if (g_role_mutex_ready) {
            osal_mutex_unlock(&g_role_mutex);
        }
        return;
    }

    now = uapi_tcxo_get_us();
    irq = osal_irq_lock();
    role = g_active_role;
    connecting = g_connecting;
    connected = (g_connection != SLE_DAP_NO_CONNECTION);
    host_ready = g_host_ready;
    mtu_size = g_mtu_size;
    scanning = g_scanning;
    advertising = g_advertising;
    select_active = g_select_active;
    select_deadline = g_select_deadline_us;
    sle_addr_t chosen = g_select_best_addr;
    connect_deadline = g_connect_deadline_us;
    sle_addr_t peer = g_peer_address;
    hs_ready = (role == E528H_ROLE_HOST) ? host_ready : (mtu_size >= SLE_DAP_MIN_MTU);
    e528h_sle_hs_action_t hs_action = e528h_sle_handshake_poll(&g_handshake, connected, hs_ready, now);

    if (role == E528H_ROLE_HOST && scanning && !connecting && !connected &&
        select_active && select_deadline != 0ULL && now >= select_deadline) {
        osal_irq_restore(irq);
        *idle_polls = 0U;
        initiate_host_connect(&chosen, now);
    } else if (role == E528H_ROLE_HOST && connecting && !connected &&
        connect_deadline != 0ULL && now >= connect_deadline) {
        g_connecting = false;
        g_connect_deadline_us = 0ULL;
        (void)memset(&g_peer_address, 0, sizeof(g_peer_address));
        osal_irq_restore(irq);
        *idle_polls = 0U;
        SLE_LOG("E528H SLE DAP: connect attempt timed out, resuming scan\r\n");
        backoff_record_peer(&peer, SLE_DAP_PEER_BACKOFF_MS);
        (void)sle_create_connection_cancel();
        osal_msleep(20);
        if (!g_switching && !is_sle_radio_paused_for_role(E528H_ROLE_HOST) &&
            g_active_role == E528H_ROLE_HOST && g_connection == SLE_DAP_NO_CONNECTION &&
            !g_scanning && !g_connecting) {
            start_scan();
        }
    } else if (hs_action != E528H_SLE_HS_NONE) {
        osal_irq_restore(irq);
        *idle_polls = 0U;
        if (role == E528H_ROLE_HOST) {
            backoff_record_peer(&peer, SLE_DAP_PEER_BACKOFF_MS);
        }
        /* Retry disconnect on timeout and escalate to full radio teardown if peer stays wedged (FW-H13, FW-H14). */
        if (hs_action == E528H_SLE_HS_FORCE_TEARDOWN) {
            SLE_LOG("E528H SLE DAP: %s handshake wedged, resetting radio\r\n",
                    role == E528H_ROLE_HOST ? "host" : "target");
            apply_active_role_locked(role, true);
        } else {
            SLE_LOG("E528H SLE DAP: %s handshake timed out, disconnecting\r\n",
                    role == E528H_ROLE_HOST ? "host" : "target");
            if (sle_disconnect_remote_device(&peer) != ERRCODE_SUCC) {
                (void)sle_disconnect_all_remote_device();
            }
        }
    } else if (!connected && *idle_polls >= SLE_DAP_IDLE_RECOVERY_POLLS) {
        osal_irq_restore(irq);
        *idle_polls = 0U;
        if (role == E528H_ROLE_HOST && !scanning && !connecting) {
            SLE_LOG("E528H SLE DAP: host idle watchdog reviving scan\r\n");
            start_scan();
        } else if (role == E528H_ROLE_TARGET && !advertising) {
            SLE_LOG("E528H SLE DAP: target idle watchdog reviving advertising\r\n");
            start_advertising();
        }
    } else {
        osal_irq_restore(irq);
    }
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
}

static bool g_sle_task_ready;
static uint8_t g_watchdog_idle_polls;
static uint64_t g_watchdog_last_rssi_poll_us;

bool e528h_dap_sle_enable_step(void)
{
    if (!g_sle_task_ready) {
        return false;
    }
    sle_announce_seek_callbacks_t discovery = {
        .sle_enable_cb = sle_enabled,
        .announce_enable_cb = advertising_started,
        .announce_disable_cb = advertising_stopped,
        .announce_terminal_cb = advertising_terminated,
        .seek_enable_cb = scan_started,
        .seek_disable_cb = scan_stopped,
        .seek_result_cb = scan_result,
    };
    sle_connection_callbacks_t connection = {
        .connect_state_changed_cb = connection_changed,
        .connect_param_update_cb = conn_param_updated,
        .auth_complete_cb = auth_complete,
        .pair_complete_cb = pair_complete,
        .read_rssi_cb = rssi_read,
        .set_phy_cb = phy_updated,
    };
    return check_status("register discovery callbacks", sle_announce_seek_register_callbacks(&discovery)) &&
           check_status("register connection callbacks", sle_connection_register_callbacks(&connection)) &&
           register_ssap_callbacks() && check_status("start SLE", enable_sle());
}

void e528h_dap_sle_watchdog_poll(void)
{
    if (!g_sle_task_ready) {
        return;
    }
    sle_watchdog_tick(&g_watchdog_idle_polls, &g_watchdog_last_rssi_poll_us);
}

static void cleanup_sle_sync_objects(void)
{
    if (g_sle_credit_timer_ready) {
        (void)uapi_timer_delete(g_sle_credit_timer);
        g_sle_credit_timer_ready = false;
    }
    if (g_intv_update_sem_ready) {
        osal_sem_destroy(&g_intv_update_sem);
        g_intv_update_sem_ready = false;
    }
    if (g_phy_update_sem_ready) {
        osal_sem_destroy(&g_phy_update_sem);
        g_phy_update_sem_ready = false;
    }
    if (g_sle_credit_sem_ready) {
        osal_sem_destroy(&g_sle_credit_sem);
        g_sle_credit_sem_ready = false;
    }
    if (g_target_tx_mutex_ready) {
        osal_mutex_destroy(&g_target_tx_mutex);
        g_target_tx_mutex_ready = false;
    }
    if (g_exchange_mutex_ready) {
        osal_mutex_destroy(&g_exchange_mutex);
        g_exchange_mutex_ready = false;
    }
    if (g_role_mutex_ready) {
        osal_mutex_destroy(&g_role_mutex);
        g_role_mutex_ready = false;
    }
}

void e528h_dap_sle_start(void)
{
    if (osal_mutex_init(&g_role_mutex) != OSAL_SUCCESS) {
        return;
    }
    g_role_mutex_ready = true;
    if (osal_mutex_init(&g_exchange_mutex) != OSAL_SUCCESS) {
        cleanup_sle_sync_objects();
        return;
    }
    g_exchange_mutex_ready = true;
    if (osal_mutex_init(&g_target_tx_mutex) != OSAL_SUCCESS) {
        cleanup_sle_sync_objects();
        return;
    }
    g_target_tx_mutex_ready = true;
    if (osal_sem_init(&g_sle_credit_sem, 0) == OSAL_SUCCESS) {
        g_sle_credit_sem_ready = true;
    }
    if (osal_sem_init(&g_intv_update_sem, 0) == OSAL_SUCCESS) {
        g_intv_update_sem_ready = true;
    }
    if (osal_sem_init(&g_phy_update_sem, 0) == OSAL_SUCCESS) {
        g_phy_update_sem_ready = true;
    }
    if (uapi_timer_create(TIMER_INDEX_1, &g_sle_credit_timer) == ERRCODE_SUCC) {
        g_sle_credit_timer_ready = true;
    }
    load_nv_config();
    init_local_address(false);
    sanitize_pinned_peer_against_local();
    if (osal_msg_queue_create("E528hHostQ", SLE_DAP_QUEUE_DEPTH, &g_host_replies, 0, sizeof(sle_dap_frame_t)) !=
        OSAL_SUCCESS) {
        cleanup_sle_sync_objects();
        osal_printk("E528H SLE DAP: could not create host reply queue\r\n");
        return;
    }
    if (osal_msg_queue_create("E528hTgtQ", SLE_DAP_QUEUE_DEPTH, &g_target_requests, 0, sizeof(sle_dap_request_t)) !=
        OSAL_SUCCESS) {
        osal_msg_queue_delete(g_host_replies);
        cleanup_sle_sync_objects();
        osal_printk("E528H SLE DAP: could not create target request queue\r\n");
        return;
    }

    osal_kthread_lock();
    osal_task *target_task = osal_kthread_create(serve_requests_task, NULL, "E528hDapTgt", 0x2800);
    if (target_task != NULL) {
        osal_kthread_set_priority(target_task, 14);
        osal_kfree(target_task);
        g_sle_task_ready = true;
        osal_kthread_unlock();
        return;
    }
    osal_kthread_unlock();
    osal_msg_queue_delete(g_target_requests);
    osal_msg_queue_delete(g_host_replies);
    cleanup_sle_sync_objects();
    osal_printk("E528H SLE DAP: could not start target worker\r\n");
}
