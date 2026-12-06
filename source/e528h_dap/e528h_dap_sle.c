/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <string.h>
#include "e528h_dap_transport.h"
#include "DAP.h"
#include "efuse.h"
#include "los_tick.h"
#include "nv.h"
#include "sle_connection_manager.h"
#include "sle_device_discovery.h"
#include "sle_ssap_client.h"
#include "sle_ssap_server.h"
#include "soc_osal.h"
#include "tcxo.h"

/* 1500-byte MTU + DLE lets 512-byte CMSIS-DAP packets travel in a single SLE air frame. */
#define SLE_DAP_MTU 1500U
#define SLE_DAP_MIN_MTU (DAP_PACKET_SIZE + sizeof(uint32_t) + 8U)
#define SLE_DAP_INTERVAL 0x0CU
#define SLE_DAP_QUEUE_DEPTH 8U
#define SLE_DAP_SUPERVISION_TIMEOUT 0x1F4U
#define SLE_DAP_NO_CONNECTION UINT16_MAX
#define SLE_DAP_REPLY_MS 1000U
#define SLE_DAP_PROMOTE_WAIT_MS 2200U
#define SLE_DAP_LINK_WAIT_MS 250U
#define SLE_DAP_STACK_WAIT_MS 2500U
#define SLE_DAP_TEARDOWN_WAIT_MS 400U
#define SLE_DAP_ADV_HANDLE 1U
#define SLE_DAP_ADV_DISCOVERY_LEVEL 0x01U
#define SLE_DAP_ADV_COMPLETE_UUIDS 0x06U
#define SLE_DAP_ADV_TX_POWER_LEVEL 0x0CU
#define SLE_DAP_ADV_TX_POWER 20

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
static unsigned long g_host_replies;
static unsigned long g_target_requests;

static sle_dap_request_t g_rx_req_scratch;
static sle_dap_request_t g_tgt_req_buf;
static sle_dap_frame_t g_tgt_reply_buf;
static sle_dap_frame_t g_host_tx_frame;
static sle_dap_frame_t g_host_rx_frame;
static sle_dap_frame_t g_async_rx_frame;

static sle_addr_t g_local_address;
static sle_addr_t g_peer_address;
static sle_addr_t g_pinned_address;
static bool g_peer_pinned;

static e528h_boot_mode_t g_saved_mode = E528H_BOOT_AUTO;
static e528h_boot_mode_t g_runtime_mode = E528H_BOOT_AUTO;
static volatile e528h_active_role_t g_active_role = E528H_ROLE_TARGET;
static volatile bool g_sle_enabled;
static volatile bool g_switching;
static volatile bool g_wifi_radio_paused;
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
static volatile bool g_phy_fallback_tried;
static volatile uint32_t g_intv_update_seq;
static volatile errcode_t g_intv_update_status = ERRCODE_SUCC;

static bool wait_sle_tx_credit(uint32_t max_ms)
{
    uint64_t deadline = uapi_tcxo_get_us() + (uint64_t)max_ms * 1000ULL;
    while (gle_tx_acb_data_num_get() == 0U) {
        if (uapi_tcxo_get_us() >= deadline) {
            return false;
        }
        uapi_tcxo_delay_us(150U);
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
        g_peer_pinned = (cfg.peer_pinned != 0U) && !is_zero_mac(cfg.peer_addr);
        if (g_peer_pinned) {
            g_pinned_address.type = SLE_ADDRESS_TYPE_PUBLIC;
            (void)memcpy(g_pinned_address.addr, cfg.peer_addr, SLE_ADDR_LEN);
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
    e528h_nv_config_t cfg = {
        .magic = E528H_NV_MAGIC,
        .version = E528H_NV_VERSION,
        .boot_mode = (uint8_t)g_saved_mode,
        .peer_pinned = g_peer_pinned ? 1U : 0U,
    };
    if (g_peer_pinned) {
        (void)memcpy(cfg.peer_addr, g_pinned_address.addr, SLE_ADDR_LEN);
    }
    return check_status("save NV config", uapi_nv_write(E528H_NV_KEY_CONFIG, (const uint8_t *)&cfg, sizeof(cfg)));
}

static void init_local_address(void)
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

    sle_addr_t existing = {0};
    if (sle_get_local_addr(&existing) == ERRCODE_SUCC && !is_zero_mac(existing.addr)) {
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

static bool adv_has_service_uuid(const uint8_t *data, uint8_t len)
{
    if (data == NULL || len == 0) {
        return false;
    }
    /* SLE AD TLV format: [type, value_len, value...] */
    size_t pos = 0;
    while (pos + 2U <= len) {
        uint8_t ad_type = data[pos];
        uint8_t ad_len = data[pos + 1U];
        if (pos + 2U + ad_len > len) {
            break;
        }
        if (ad_type == SLE_DAP_ADV_COMPLETE_UUIDS && ad_len == SLE_UUID_LEN &&
            memcmp(data + pos + 2U, g_service_uuid.uuid, SLE_UUID_LEN) == 0) {
            return true;
        }
        pos += 2U + ad_len;
    }
    /* Fallback: tolerate [len, type, value...] framing if rewritten by lower layer. */
    pos = 0;
    while (pos + 2U <= len) {
        uint8_t ad_len = data[pos];
        if (ad_len < 1U || pos + 1U + ad_len > len) {
            break;
        }
        uint8_t ad_type = data[pos + 1U];
        if (ad_type == SLE_DAP_ADV_COMPLETE_UUIDS && (uint8_t)(ad_len - 1U) == SLE_UUID_LEN &&
            memcmp(data + pos + 2U, g_service_uuid.uuid, SLE_UUID_LEN) == 0) {
            return true;
        }
        pos += 1U + ad_len;
    }
    return false;
}

static bool configure_advertising(void)
{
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
    uint8_t adv[5U + SLE_UUID_LEN] = {
        SLE_DAP_ADV_DISCOVERY_LEVEL, 1, SLE_ANNOUNCE_LEVEL_NORMAL,
        SLE_DAP_ADV_COMPLETE_UUIDS, SLE_UUID_LEN,
    };
    (void)memcpy(adv + 5U, g_service_uuid.uuid, SLE_UUID_LEN);
    uint8_t scan_response[] = {SLE_DAP_ADV_TX_POWER_LEVEL, 1, SLE_DAP_ADV_TX_POWER};
    sle_announce_data_t advert_data = {
        .announce_data_len = sizeof(adv),
        .announce_data = adv,
        .seek_rsp_data_len = sizeof(scan_response),
        .seek_rsp_data = scan_response,
    };
    return check_status("configure advertising", sle_set_announce_param(SLE_DAP_ADV_HANDLE, &announce)) &&
           check_status("set advertising data", sle_set_announce_data(SLE_DAP_ADV_HANDLE, &advert_data));
}

static void start_advertising(void)
{
    if (g_wifi_radio_paused) {
        return;
    }
    g_connecting = false;
    g_host_ready = false;
    if (configure_advertising()) {
        (void)check_status("start advertising request", sle_start_announce(SLE_DAP_ADV_HANDLE));
    }
}

static void start_scan(void)
{
    if (g_wifi_radio_paused) {
        return;
    }
    sle_seek_param_t scan = {
        .seek_phys = 1,
        .seek_interval = {100},
        .seek_window = {100},
    };
    g_connecting = false;
    g_host_ready = false;
    if (check_status("configure scan", sle_set_seek_param(&scan))) {
        (void)check_status("start scan", sle_start_seek());
    }
}

static void notify_target_release(void)
{
    static sle_dap_request_t release = {0};
    (void)osal_msg_queue_write_copy(g_target_requests, &release, sizeof(release), 0);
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

static void scan_result(sle_seek_result_info_t *result)
{
    if (result == NULL || g_switching || g_active_role != E528H_ROLE_HOST || g_connecting ||
        g_connection != SLE_DAP_NO_CONNECTION) {
        return;
    }
    if (same_address(&result->addr, &g_local_address)) {
        return;
    }
    if (!adv_has_service_uuid(result->data, result->data_length)) {
        return;
    }
    if (g_peer_pinned && !same_address(&result->addr, &g_pinned_address)) {
        return;
    }
    g_peer_address = result->addr;
    g_connecting = true;
    if (!check_status("stop scan", sle_stop_seek())) {
        g_connecting = false;
    }
}

static void scan_stopped(errcode_t status)
{
    g_scanning = false;
    if (g_switching || g_active_role != E528H_ROLE_HOST || !g_connecting) {
        return;
    }
    if (!check_status("scan stopped", status) ||
        !check_status("connect", sle_connect_remote_device(&g_peer_address))) {
        start_scan();
    }
}

static void request_fast_phy(uint16_t conn_id, sle_phy_tx_rx_t phy)
{
    sle_set_phy_t phy_param = {
        .tx_format = SLE_RADIO_FRAME_2,
        .rx_format = SLE_RADIO_FRAME_2,
        .tx_phy = (uint8_t)phy,
        .rx_phy = (uint8_t)phy,
        .tx_pilot_density = SLE_PHY_PILOT_DENSITY_16_TO_1,
        .rx_pilot_density = SLE_PHY_PILOT_DENSITY_16_TO_1,
    };
    errcode_t ret = sle_set_phy_param(conn_id, &phy_param);
    if (ret != ERRCODE_SUCC && phy == SLE_PHY_4M && !g_phy_fallback_tried) {
        g_phy_fallback_tried = true;
        phy_param.tx_phy = SLE_PHY_2M;
        phy_param.rx_phy = SLE_PHY_2M;
        (void)check_status("set 2M PHY", sle_set_phy_param(conn_id, &phy_param));
    } else if (ret != ERRCODE_SUCC) {
        SLE_LOG("E528H SLE DAP: set PHY %u failed (0x%x)\r\n", (unsigned)phy, ret);
    }
}

static void phy_updated(uint16_t conn_id, errcode_t status, const sle_set_phy_t *param)
{
    if (conn_id != g_connection || param == NULL) {
        return;
    }
    if (status != ERRCODE_SUCC) {
        if (g_active_role == E528H_ROLE_HOST && !g_phy_fallback_tried) {
            g_phy_fallback_tried = true;
            request_fast_phy(conn_id, SLE_PHY_2M);
        }
        return;
    }
    g_tx_phy = param->tx_phy;
    uint8_t target_mcs = SLE_MCS_04;
    if (param->tx_phy == SLE_PHY_4M) {
        target_mcs = SLE_MCS_10;
    } else if (param->tx_phy == SLE_PHY_2M) {
        target_mcs = SLE_MCS_08;
    }
    if (sle_set_mcs(conn_id, target_mcs) == ERRCODE_SUCC) {
        g_mcs = target_mcs;
    }
    SLE_LOG("E528H SLE DAP: PHY updated tx=%u rx=%u mcs=%u\r\n",
            (unsigned)param->tx_phy, (unsigned)param->rx_phy, (unsigned)g_mcs);
}

static void conn_param_updated(uint16_t conn_id, errcode_t status, const sle_connection_param_update_evt_t *param)
{
    if (conn_id == g_connection) {
        g_intv_update_status = status;
        if (status == ERRCODE_SUCC && param != NULL) {
            g_conn_interval = param->interval;
            SLE_LOG("E528H SLE DAP: conn interval=0x%x latency=%u\r\n",
                    (unsigned)param->interval, (unsigned)param->latency);
        }
        g_intv_update_seq++;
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
        g_tx_phy = SLE_PHY_1M;
        g_mcs = SLE_MCS_04;
        g_conn_interval = SLE_DAP_INTERVAL;
        g_mtu_size = 0U;
        g_phy_fallback_tried = false;
        if (g_active_role == E528H_ROLE_HOST) {
            if (!same_address(addr, &g_peer_address)) {
                if (addr != NULL) {
                    (void)sle_disconnect_remote_device(addr);
                }
                return;
            }
            g_connection = conn_id;
            g_connecting = false;
            g_scanning = false;
            if (pair_state == SLE_PAIR_PAIRED) {
                exchange_mtu(conn_id);
            } else if (pair_state == SLE_PAIR_NONE &&
                       !check_status("pair", sle_pair_remote_device(&g_peer_address))) {
                (void)sle_disconnect_remote_device(&g_peer_address);
            }
        } else {
            if (g_connection != SLE_DAP_NO_CONNECTION && g_connection != conn_id) {
                if (addr != NULL) {
                    (void)sle_disconnect_remote_device(addr);
                }
                return;
            }
            if (addr != NULL) {
                g_peer_address = *addr;
            }
            g_connection = conn_id;
            g_advertising = false;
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
        e528h_active_role_t role = g_active_role;
        bool switching = g_switching;
        if (was_active) {
            g_connection = SLE_DAP_NO_CONNECTION;
            g_host_ready = false;
            g_host_property = 0;
            g_connecting = false;
            g_tx_phy = SLE_PHY_1M;
            g_mcs = SLE_MCS_04;
            g_conn_interval = SLE_DAP_INTERVAL;
            g_mtu_size = 0U;
            g_phy_fallback_tried = false;
            g_connection_epoch++;
            (void)memset(&g_peer_address, 0, sizeof(g_peer_address));
        }
        osal_irq_restore(irq);

        if (was_active) {
            if (role == E528H_ROLE_TARGET) {
                notify_target_release();
                SLE_LOG("E528H SLE DAP target disconnected\r\n");
            } else {
                SLE_LOG("E528H SLE DAP host disconnected\r\n");
            }
        }
        if (!switching && g_connection == SLE_DAP_NO_CONNECTION) {
            if (role == E528H_ROLE_HOST) {
                start_scan();
            } else {
                start_advertising();
            }
        }
    }
}

static void pair_complete(uint16_t conn_id, const sle_addr_t *addr, errcode_t status)
{
    if (conn_id != g_connection || !same_address(addr, &g_peer_address)) {
        return;
    }
    if (g_active_role == E528H_ROLE_HOST) {
        if (check_status("pair complete", status)) {
            exchange_mtu(conn_id);
        } else {
            (void)sle_remove_paired_remote_device(&g_peer_address);
            (void)sle_disconnect_remote_device(&g_peer_address);
        }
    } else if (!check_status("pair complete", status)) {
        (void)sle_remove_paired_remote_device(addr);
        (void)sle_disconnect_remote_device(addr);
    }
}

static void server_mtu_changed(uint8_t server_id, uint16_t conn_id, ssap_exchange_info_t *info, errcode_t status)
{
    (void)server_id;
    if (g_active_role != E528H_ROLE_TARGET || status != ERRCODE_SUCC || conn_id != g_connection || info == NULL) {
        return;
    }
    g_mtu_size = (uint16_t)info->mtu_size;
    (void)check_status("target set data len", sle_set_data_len(conn_id, SLE_DAP_MTU));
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
    if (!check_status("MTU result", status) || info == NULL || info->mtu_size < SLE_DAP_MIN_MTU) {
        (void)sle_remove_paired_remote_device(&g_peer_address);
        (void)sle_disconnect_remote_device(&g_peer_address);
        return;
    }
    g_mtu_size = (uint16_t)info->mtu_size;
    (void)check_status("host set data len", sle_set_data_len(conn_id, SLE_DAP_MTU));
    if (!check_status("discover DAP property", ssapc_find_structure(g_client, conn_id, &find))) {
        (void)sle_remove_paired_remote_device(&g_peer_address);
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
        g_host_ready = true;
        SLE_LOG("E528H SLE DAP host link ready, handle=0x%x mtu=%u\r\n", g_host_property, (unsigned)g_mtu_size);
        request_fast_phy(conn_id, SLE_PHY_4M);
    } else {
        (void)sle_remove_paired_remote_device(&g_peer_address);
        (void)sle_disconnect_remote_device(&g_peer_address);
    }
}

static void received_reply(uint8_t client_id, uint16_t conn_id, ssapc_handle_value_t *data, errcode_t status)
{
    (void)client_id;
    if (g_active_role == E528H_ROLE_HOST && status == ERRCODE_SUCC && g_host_ready && conn_id == g_connection &&
        data != NULL && data->handle == g_host_property && data->data != NULL &&
        data->data_len > sizeof(uint32_t) && data->data_len <= sizeof(sle_dap_frame_t)) {
        (void)osal_msg_queue_write_copy(g_host_replies, data->data, data->data_len, 0);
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
    g_rx_req_scratch.connection_epoch = g_connection_epoch;
    g_rx_req_scratch.conn_id = conn_id;
    g_rx_req_scratch.packet_size = (uint16_t)(data->length - sizeof(uint32_t));
    (void)memcpy(&g_rx_req_scratch.frame, data->value, data->length);
    (void)osal_msg_queue_write_copy(g_target_requests, &g_rx_req_scratch, sizeof(g_rx_req_scratch), 0);
}

static int serve_requests_task(void *arg)
{
    (void)arg;
    uint32_t previous_epoch = 0;
    bool first_reply = true;
    for (;;) {
        uint32_t length = sizeof(g_tgt_req_buf);
        if (osal_msg_queue_read_copy(g_target_requests, &g_tgt_req_buf, &length, OSAL_WAIT_FOREVER) != OSAL_SUCCESS) {
            continue;
        }
        unsigned int irq = osal_irq_lock();
        uint32_t epoch = g_connection_epoch;
        uint16_t conn_id = g_connection;
        e528h_active_role_t role = g_active_role;
        osal_irq_restore(irq);
        if (previous_epoch != epoch) {
            e528h_dap_reset_local_port();
            previous_epoch = epoch;
            first_reply = true;
        }
        if (role != E528H_ROLE_TARGET || g_tgt_req_buf.packet_size == 0 || g_tgt_req_buf.connection_epoch != epoch ||
            g_tgt_req_buf.conn_id != conn_id) {
            continue;
        }

        g_tgt_reply_buf.sequence = g_tgt_req_buf.frame.sequence;
        uint16_t size = e528h_dap_execute(g_tgt_req_buf.frame.packet, g_tgt_req_buf.packet_size, g_tgt_reply_buf.packet);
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
            (void)wait_sle_tx_credit(50U);
            if (check_status("send reply", ssaps_notify_indicate(g_server, conn_id, &notification)) && first_reply) {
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
    g_advertising = false;
    g_scanning = false;
    g_connection_epoch++;
    (void)memset(&g_peer_address, 0, sizeof(g_peer_address));
    osal_irq_restore(irq);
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

void e528h_dap_sle_set_wifi_busy(bool busy)
{
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    if (g_wifi_radio_paused == busy) {
        if (g_role_mutex_ready) {
            osal_mutex_unlock(&g_role_mutex);
        }
        return;
    }
    g_wifi_radio_paused = busy;
    if (g_sle_enabled && !g_switching && g_connection == SLE_DAP_NO_CONNECTION) {
        if (busy) {
            if (g_advertising) {
                (void)sle_stop_announce(SLE_DAP_ADV_HANDLE);
            }
            if (g_scanning) {
                (void)sle_stop_seek();
            }
            uint64_t deadline = uapi_tcxo_get_us() + 150000ULL;
            while ((g_advertising || g_scanning) && uapi_tcxo_get_us() < deadline) {
                osal_msleep(10);
            }
        } else if (g_active_role == E528H_ROLE_HOST) {
            if (!g_scanning && !g_connecting) {
                start_scan();
            }
        } else {
            if (!g_advertising) {
                start_advertising();
            }
        }
    }
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
}

bool e528h_dap_sle_set_mode(e528h_boot_mode_t mode, bool persist)
{
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    g_runtime_mode = mode;
    bool ok = true;
    if (persist) {
        g_saved_mode = mode;
        ok = save_nv_config();
    }
    e528h_active_role_t desired = (mode == E528H_BOOT_HOST) ? E528H_ROLE_HOST : E528H_ROLE_TARGET;
    apply_active_role_locked(desired, false);
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
    return ok;
}

bool e528h_dap_sle_set_peer(const uint8_t *addr, bool persist)
{
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    if (addr == NULL || is_zero_mac(addr)) {
        g_peer_pinned = false;
        (void)memset(&g_pinned_address, 0, sizeof(g_pinned_address));
    } else {
        g_peer_pinned = true;
        g_pinned_address.type = SLE_ADDRESS_TYPE_PUBLIC;
        (void)memcpy(g_pinned_address.addr, addr, SLE_ADDR_LEN);
    }
    bool ok = true;
    if (persist) {
        ok = save_nv_config();
    }
    if (g_active_role == E528H_ROLE_HOST && g_sle_enabled) {
        apply_active_role_locked(E528H_ROLE_HOST, true);
    }
    if (g_role_mutex_ready) {
        osal_mutex_unlock(&g_role_mutex);
    }
    return ok;
}

bool e528h_dap_sle_unpair_all(void)
{
    if (g_role_mutex_ready) {
        (void)osal_mutex_lock(&g_role_mutex);
    }
    e528h_active_role_t role = g_active_role;
    if (g_sle_enabled) {
        teardown_active_radio_locked();
        (void)check_status("remove all pairs", sle_remove_all_pairs());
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
    return true;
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
    status->connected = (g_connection != SLE_DAP_NO_CONNECTION);
    status->host_ready = g_host_ready;
    status->peer_pinned = g_peer_pinned;
    status->tx_phy = g_tx_phy;
    status->mcs = g_mcs;
    status->conn_interval = g_conn_interval;
    status->mtu_size = g_mtu_size;
    (void)memcpy(status->local_addr, g_local_address.addr, SLE_ADDR_LEN);
    (void)memcpy(status->peer_addr, g_peer_address.addr, SLE_ADDR_LEN);
    (void)memcpy(status->pinned_addr, g_pinned_address.addr, SLE_ADDR_LEN);
    osal_irq_restore(irq);
}

static void drain_host_replies_locked(void)
{
    uint32_t length = sizeof(g_host_rx_frame);
    while (osal_msg_queue_read_copy(g_host_replies, &g_host_rx_frame, &length, 0) == OSAL_SUCCESS) {
        length = sizeof(g_host_rx_frame);
    }
}

static bool ensure_host_ready(uint16_t *conn_id_out, uint16_t *handle_out)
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
    bool ready = g_host_ready && (g_active_role == E528H_ROLE_HOST);
    *conn_id_out = g_connection;
    *handle_out = g_host_property;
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
    uint16_t conn_id = SLE_DAP_NO_CONNECTION;
    uint16_t handle = 0U;
    if (!ensure_host_ready(&conn_id, &handle)) {
        return false;
    }
    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }
    bool ok = false;
    if (wait_sle_tx_credit(50U)) {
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

bool e528h_dap_sle_set_conn_interval(uint16_t interval_slots)
{
    if (interval_slots < 2U || interval_slots > 0x0C80U) {
        return false;
    }
    unsigned int irq = osal_irq_lock();
    uint16_t conn_id = g_connection;
    uint32_t prev_seq = g_intv_update_seq;
    osal_irq_restore(irq);
    if (conn_id == SLE_DAP_NO_CONNECTION) {
        return false;
    }

    sle_connection_param_update_t param = {
        .conn_id = conn_id,
        .interval_min = interval_slots,
        .interval_max = interval_slots,
        .max_latency = 0U,
        .supervision_timeout = SLE_DAP_SUPERVISION_TIMEOUT,
    };
    if (!check_status("update conn interval", sle_update_connect_param(&param))) {
        return false;
    }

    uint64_t deadline = uapi_tcxo_get_us() + 500000ULL;
    while (g_intv_update_seq == prev_seq && uapi_tcxo_get_us() < deadline) {
        osal_msleep(10);
    }
    return g_intv_update_seq != prev_seq && g_intv_update_status == ERRCODE_SUCC;
}

uint16_t e528h_dap_sle_exchange(const uint8_t *packet, size_t size, uint8_t response[DAP_PACKET_SIZE])
{
    if (packet == NULL || size == 0U || size > DAP_PACKET_SIZE || response == NULL) {
        return 0;
    }
    uint16_t conn_id = SLE_DAP_NO_CONNECTION;
    uint16_t handle = 0U;
    if (!ensure_host_ready(&conn_id, &handle)) {
        return 0;
    }

    if (g_exchange_mutex_ready) {
        (void)osal_mutex_lock(&g_exchange_mutex);
    }

    drain_host_replies_locked();

    uint32_t seq = ++g_sequence;
    g_host_tx_frame.sequence = seq;
    (void)memcpy(g_host_tx_frame.packet, packet, size);
    ssapc_write_param_t write = {
        .handle = handle,
        .type = SSAP_PROPERTY_TYPE_VALUE,
        .data = (uint8_t *)&g_host_tx_frame,
        .data_len = (uint16_t)(sizeof(g_host_tx_frame.sequence) + size),
    };
    if (!wait_sle_tx_credit(50U) || !check_status("send request", ssapc_write_cmd(g_client, conn_id, &write))) {
        if (g_exchange_mutex_ready) {
            osal_mutex_unlock(&g_exchange_mutex);
        }
        return 0;
    }

    /* Do not retry a command whose reply was lost. It may have already executed. */
    uint16_t out_size = 0;
    uint64_t deadline = uapi_tcxo_get_us() + SLE_DAP_REPLY_MS * 1000U;
    uint64_t now = uapi_tcxo_get_us();
    while (now < deadline) {
        uint32_t length = sizeof(g_host_rx_frame);
        uint32_t remaining_ms = (uint32_t)((deadline - now + 999U) / 1000U);
        if (osal_msg_queue_read_copy(g_host_replies, &g_host_rx_frame, &length, LOS_MS2Tick(remaining_ms) + 1U) !=
            OSAL_SUCCESS) {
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
        .scan_interval = 400,
        .scan_window = 20,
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
        init_local_address();
    }
    if (!check_status("set local address", sle_set_local_addr(&g_local_address)) ||
        !setup_ssap_server() || !setup_ssap_client()) {
        return;
    }

    g_sle_enabled = true;
    osal_printk("E528H SLE DAP addr=%02X%02X%02X%02X%02X%02X role=%s\r\n",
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
    return check_status("register client callbacks", ssapc_register_callbacks(&client_callbacks)) &&
           check_status("register server callbacks", ssaps_register_callbacks(&server_callbacks));
}

static int sle_init_task(void *arg)
{
    (void)arg;
    /* The SDK initializes BTC after the application entry callbacks. */
    osal_msleep(1000);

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
        .pair_complete_cb = pair_complete,
        .set_phy_cb = phy_updated,
    };
    if (!check_status("register discovery callbacks", sle_announce_seek_register_callbacks(&discovery)) ||
        !check_status("register connection callbacks", sle_connection_register_callbacks(&connection)) ||
        !register_ssap_callbacks() || !check_status("start SLE", enable_sle())) {
        return 0;
    }
    return 0;
}

void e528h_dap_sle_start(void)
{
    if (osal_mutex_init(&g_role_mutex) == OSAL_SUCCESS) {
        g_role_mutex_ready = true;
    }
    if (osal_mutex_init(&g_exchange_mutex) == OSAL_SUCCESS) {
        g_exchange_mutex_ready = true;
    }
    load_nv_config();
    init_local_address();
    if (osal_msg_queue_create("E528hHostQ", SLE_DAP_QUEUE_DEPTH, &g_host_replies, 0, sizeof(sle_dap_frame_t)) !=
        OSAL_SUCCESS) {
        osal_printk("E528H SLE DAP: could not create host reply queue\r\n");
        return;
    }
    if (osal_msg_queue_create("E528hTgtQ", SLE_DAP_QUEUE_DEPTH, &g_target_requests, 0, sizeof(sle_dap_request_t)) !=
        OSAL_SUCCESS) {
        osal_msg_queue_delete(g_host_replies);
        osal_printk("E528H SLE DAP: could not create target request queue\r\n");
        return;
    }

    osal_kthread_lock();
    osal_task *init_task = osal_kthread_create(sle_init_task, NULL, "E528hDapInit", 0x2000);
    if (init_task != NULL) {
        osal_kthread_set_priority(init_task, 26);
        osal_kfree(init_task);
    } else {
        osal_printk("E528H SLE DAP: could not start init worker\r\n");
    }

    osal_task *target_task = osal_kthread_create(serve_requests_task, NULL, "E528hDapTgt", 0x2800);
    if (target_task != NULL) {
        osal_kthread_set_priority(target_task, 18);
        osal_kfree(target_task);
    } else {
        osal_printk("E528H SLE DAP: could not start target worker\r\n");
    }
    osal_kthread_unlock();
}
