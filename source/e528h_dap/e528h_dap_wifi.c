/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "at.h"
#include "e528h_dap_transport.h"
#include "transport/link_policy.h"
#include "transport/wifi_session.h"
#include "DAP.h"
#include "lwip/netifapi.h"
#include "lwip/sockets.h"
#include "nv.h"
#include "osal_list.h"
#include "securec.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "wifi_device.h"

#define WIFI_DAP_PORT 4441U
#define WIFI_DAP_HEADER_SIZE 8U
#define WIFI_DAP_FRAME_SIZE (WIFI_DAP_HEADER_SIZE + DAP_PACKET_SIZE)
#define WIFI_DAP_RX_BUF_SIZE (WIFI_DAP_FRAME_SIZE * DAP_PACKET_COUNT)
#define WIFI_DAP_TX_BUF_SIZE (WIFI_DAP_FRAME_SIZE * DAP_PACKET_COUNT)
#define WIFI_DAP_REQUEST_DEPTH 16U
#define WIFI_DAP_TX_FLUSH_THRESHOLD 1000U
#define WIFI_DAP_REQUEST 1U
#define WIFI_DAP_RESPONSE 2U
#define WIFI_DAP_STREAM_CTRL_REQ 3U
#define WIFI_DAP_STREAM_CTRL_RSP 4U
#define WIFI_DAP_STREAM_DATA 5U
#define WIFI_DAP_POLL_MS 100U
#define WIFI_DAP_ASSOC_POLLS 100U
#define WIFI_DAP_DHCP_POLLS 150U
#define WIFI_DAP_SOCKET_TIMEOUT_MS 500U
#define WIFI_DAP_RETRY_MS 1000U
#define WIFI_DAP_ALERT_US 4000000ULL
#define WIFI_DAP_STALE_TAKEOVER_US 2500000ULL
#define WIFI_DAP_DISCOVERY_PREFIX "NEARDAP?"
#define WIFI_DAP_DISCOVERY_PREFIX_LEN 8U
#define E528H_NV_KEY_WIFI 0x5281U
#define E528H_WIFI_NV_MAGIC 0x4E445746U /* "NDWF" */
#define E528H_WIFI_NV_VERSION 1U
#define WIFI_REASON_CODE_MIC_FAILURE 14
#define WIFI_REASON_CODE_NETWORK_NOT_FOUND 254

/* WS63 Wi-Fi HMAC/DMAC low-latency TX controls (keep SDK tree unmodified).
 * 1) Disabling small-packet TX A-MSDU (hwifi_set_amsdu_tx_active(0)) removes the
 *    10 ms LiteOS-quantized HMAC aggregation hold on <=128B responses.
 * 2) Marking TCP sport=4441 frames with mac_get_cb_icmp (cb[22] bits [7:6] = 1)
 *    in HMAC_FRAME_DATA_TX_BRIDGE_IN tells dmac_tx_process_enque_cb to clear
 *    PF_FIX_AGGR before dmac_tx_schedule, removing the 8-MPDU 20 ms hold. */
#define WIFI_HMAC_HOOK_TX_BRIDGE_IN 4U
#define WIFI_HMAC_HOOK_PRI_LOW 3U
#define WIFI_OAL_SUCC 0U
#define WIFI_OAL_CONTINUE 2U
#define WIFI_TX_CB_ICMP_OFFSET 22U
#define WIFI_TX_CB_ICMP_MASK 0xC0U
#define WIFI_TX_CB_ICMP_SET 0x40U
#define WIFI_ETH_HDR_LEN 14U
#define WIFI_IPV4_MIN_HDR_LEN 20U
#define WIFI_IP_PROTO_TCP 6U
/* During Wi-Fi bulk autonomous streaming, packets above this Ethernet length
 * skip the ICMP low-latency bypass so WS63 DMAC enables 802.11ax A-MPDU
 * performance mode; control replies and small FINAL batches stay low-latency. */
#define WIFI_STREAM_BULK_FRAME_LEN 600U
#define WIFI_STREAM_IOV_MAX 4U

#if defined(__GNUC__)
#define WIFI_HOOK_ITCM_FUNC __attribute__((section(".patch.text.on.itcm")))
#else
#define WIFI_HOOK_ITCM_FUNC
#endif

_Static_assert(E528H_STREAM_TX_HEADROOM >= WIFI_DAP_HEADER_SIZE,
               "Stream TX headroom must fit Wi-Fi DAP header");
_Static_assert((int32_t)WIFI_SEC_TYPE_OPEN == E528H_WIFI_SEC_OPEN, "WIFI_SEC_TYPE_OPEN enum mismatch");
_Static_assert((int32_t)WIFI_SEC_TYPE_WPA2PSK == E528H_WIFI_SEC_WPA2PSK, "WIFI_SEC_TYPE_WPA2PSK enum mismatch");
_Static_assert((int32_t)WIFI_SEC_TYPE_SAE == E528H_WIFI_SEC_SAE, "WIFI_SEC_TYPE_SAE enum mismatch");
_Static_assert((int32_t)WIFI_SEC_TYPE_WPA3_WPA2_PSK_MIX == E528H_WIFI_SEC_WPA3_WPA2_PSK_MIX,
               "WIFI_SEC_TYPE_WPA3_WPA2_PSK_MIX enum mismatch");

typedef struct {
    void *next;
    void *prev;
    void *dev;
    uint32_t len;
    uint32_t data_len;
    uint16_t queue_mapping;
    uint16_t pad;
    uint32_t tail;
    uint32_t end;
    uint8_t cb[48];
    uint8_t *head;
    uint8_t *data;
} wifi_oal_netbuf_t;

typedef uint32_t (*wifi_hmac_hookfn_t)(wifi_oal_netbuf_t **netbuf, void *hmac_vap);

typedef struct {
    struct osal_list_head list_entry;
    uint16_t hooknum;
    uint16_t priority;
    wifi_hmac_hookfn_t hook_func;
} wifi_hmac_netbuf_hook_t;

_Static_assert(offsetof(wifi_oal_netbuf_t, len) == 12U, "sk_buff.len ABI mismatch");
_Static_assert(offsetof(wifi_oal_netbuf_t, cb) == 32U, "sk_buff.cb ABI mismatch");
_Static_assert(offsetof(wifi_oal_netbuf_t, data) == 84U, "sk_buff.data ABI mismatch");
_Static_assert(sizeof(wifi_hmac_netbuf_hook_t) == 16U, "hmac_netbuf_hook_stru ABI mismatch");

extern uint8_t hwifi_get_amsdu_tx_active(void);
extern void hwifi_set_amsdu_tx_active(uint8_t active);
extern uint32_t hmac_register_netbuf_hook(wifi_hmac_netbuf_hook_t *netbuf_hook_new);
extern void hmac_unregister_netbuf_hook(wifi_hmac_netbuf_hook_t *netbuf_hook);

typedef enum {
    WIFI_DAP_OFF,
    WIFI_DAP_JOINING,
    WIFI_DAP_DHCP,
    WIFI_DAP_READY,
    WIFI_DAP_RETRY,
} wifi_dap_state_t;

typedef enum {
    WIFI_REASON_NONE = 0,
    WIFI_REASON_AP_NOT_FOUND = 1,
    WIFI_REASON_AUTH_FAIL = 2,
    WIFI_REASON_ASSOC_FAIL = 3,
    WIFI_REASON_DHCP_TIMEOUT = 4,
    WIFI_REASON_LINK_LOST = 5,
    WIFI_REASON_PEER_DENIED = 6,
} wifi_dap_reason_t;

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t enabled;
    uint8_t reserved[2];
    uint32_t peer_ipv4;
    char ssid[E528H_WIFI_SSID_MAX + 1U];
    char key[E528H_WIFI_KEY_MAX + 1U];
    uint8_t pad[2];
} e528h_wifi_nv_config_t;

typedef struct {
    wifi_sta_config_stru station;
    ip4_addr_t peer;
    uint32_t generation;
    bool enabled;
} wifi_dap_config_t;

typedef struct {
    uint16_t length;
    uint8_t type;
    uint8_t packet[DAP_PACKET_SIZE];
} wifi_dap_request_t;

static const uint8_t g_dap_signature[] = {'D', 'A', 'P', 0};
static osal_mutex g_wifi_mutex;
static osal_mutex g_wifi_tx_mutex;
static osal_semaphore g_wifi_wake;
static osal_semaphore g_wifi_requests_drained;
static unsigned long g_wifi_requests;
static bool g_wifi_ready;
static bool g_wifi_event_registered;
static bool g_config_saved;
static e528h_wifi_session_t g_wifi_session = {
    .fd = -1,
};
static volatile bool g_wifi_stream_active;
static volatile bool g_sta_assoc_failed;
static volatile wifi_dap_reason_t g_last_reason;
static volatile uint64_t g_alert_until_us;
static volatile uint32_t g_denied_count;
static volatile int8_t g_cached_wifi_rssi;
static volatile uint64_t g_cached_wifi_rssi_us;
static wifi_dap_config_t g_config;
static volatile wifi_dap_state_t g_state;
static ip4_addr_t g_address;
static uint8_t g_wifi_rx_buf[WIFI_DAP_RX_BUF_SIZE];
static uint8_t g_wifi_tx_buf[WIFI_DAP_TX_BUF_SIZE];
static wifi_dap_request_t g_wifi_cmd_req;
static wifi_dap_request_t g_wifi_rx_req;
static wifi_dap_request_t g_wifi_end_req;

WIFI_HOOK_ITCM_FUNC static uint32_t wifi_dap_tx_low_latency_hook(wifi_oal_netbuf_t **netbuf, void *hmac_vap)
{
    (void)hmac_vap;
    if (netbuf == NULL || *netbuf == NULL) {
        return WIFI_OAL_CONTINUE;
    }
    wifi_oal_netbuf_t *buf = *netbuf;
    if (g_wifi_stream_active && buf->len > WIFI_STREAM_BULK_FRAME_LEN) {
        return WIFI_OAL_CONTINUE;
    }
    const uint8_t *data = buf->data;
    if (data == NULL || buf->len < WIFI_ETH_HDR_LEN + WIFI_IPV4_MIN_HDR_LEN + 4U) {
        return WIFI_OAL_CONTINUE;
    }
    if (data[12] != 0x08U || data[13] != 0x00U || (data[14] >> 4U) != 4U) {
        return WIFI_OAL_CONTINUE;
    }
    size_t ihl = (size_t)(data[14] & 0x0FU) * 4U;
    if (ihl < WIFI_IPV4_MIN_HDR_LEN || buf->len < WIFI_ETH_HDR_LEN + ihl + 4U ||
        data[WIFI_ETH_HDR_LEN + 9U] != WIFI_IP_PROTO_TCP) {
        return WIFI_OAL_CONTINUE;
    }
    size_t tcp_offset = WIFI_ETH_HDR_LEN + ihl;
    uint16_t sport = (uint16_t)(((uint16_t)data[tcp_offset] << 8U) | data[tcp_offset + 1U]);
    if (sport == WIFI_DAP_PORT) {
        buf->cb[WIFI_TX_CB_ICMP_OFFSET] = (uint8_t)((buf->cb[WIFI_TX_CB_ICMP_OFFSET] & ~WIFI_TX_CB_ICMP_MASK) |
                                                    WIFI_TX_CB_ICMP_SET);
    }
    return WIFI_OAL_CONTINUE;
}

static wifi_hmac_netbuf_hook_t g_wifi_tx_hook = {
    .hooknum = WIFI_HMAC_HOOK_TX_BRIDGE_IN,
    .priority = WIFI_HMAC_HOOK_PRI_LOW,
    .hook_func = wifi_dap_tx_low_latency_hook,
};

static wifi_dap_reason_t map_disconnect_reason(const wifi_linked_info_stru *info, int32_t reason_code)
{
    int16_t disconn = info != NULL ? info->disconn_state : WIFI_DISCONN_STATE_UNKNOWN;
    if (disconn == WIFI_DISCONN_STATE_APP_ACTIVE_DISCONN) {
        return WIFI_REASON_NONE;
    }
    if (disconn == WIFI_DISCONN_STATE_CANNOT_FIND_AP || reason_code == WIFI_REASON_CODE_NETWORK_NOT_FOUND) {
        return WIFI_REASON_AP_NOT_FOUND;
    }
    if ((disconn >= WIFI_DISCONN_STATE_AUTH_TIMEOUT && disconn <= WIFI_DISCONN_STATE_AUTH_SAE_CONFIRM_CHECK_ERR) ||
        (disconn >= WIFI_DISCONN_STATE_EAPOL_KEY1_TIMEOUT && disconn <= WIFI_DISCONN_STATE_EAPOL_KEY3_RCV_ERR) ||
        reason_code == WIFI_REASON_CODE_MIC_FAILURE) {
        return WIFI_REASON_AUTH_FAIL;
    }
    if (disconn >= WIFI_DISCONN_STATE_ASSOC_TIMEOUT && disconn <= WIFI_DISCONN_STATE_ASSOC_RCV_RSP_ERR) {
        return WIFI_REASON_ASSOC_FAIL;
    }
    if (disconn >= WIFI_DISCONN_STATE_CONNECTED_RCV_DEAUTH && disconn <= WIFI_DISCONN_STATE_LINKLOSS) {
        return WIFI_REASON_LINK_LOST;
    }
    return WIFI_REASON_ASSOC_FAIL;
}

static void record_wifi_alert(wifi_dap_reason_t reason)
{
    unsigned int irq = osal_irq_lock();
    g_last_reason = reason;
    g_alert_until_us = uapi_tcxo_get_us() + WIFI_DAP_ALERT_US;
    osal_irq_restore(irq);
}

static void wifi_connection_changed_cb(int32_t state, const wifi_linked_info_stru *info, int32_t reason_code)
{
    if (state == WIFI_STATE_AVALIABLE) {
        unsigned int irq = osal_irq_lock();
        g_sta_assoc_failed = false;
        if (g_last_reason != WIFI_REASON_PEER_DENIED) {
            g_last_reason = WIFI_REASON_NONE;
        }
        osal_irq_restore(irq);
        return;
    }
    wifi_dap_reason_t reason = map_disconnect_reason(info, reason_code);
    if (reason == WIFI_REASON_NONE) {
        return;
    }
    record_wifi_alert(reason);
    if (g_state == WIFI_DAP_JOINING) {
        g_sta_assoc_failed = true;
    }
}

static wifi_event_stru g_wifi_event_cb = {
    .wifi_event_connection_changed = wifi_connection_changed_cb,
};

static bool save_wifi_nv_config(const char *ssid, size_t ssid_len, const char *key, size_t key_len, ip4_addr_t peer)
{
    e528h_wifi_nv_config_t nv = {0};
    nv.magic = E528H_WIFI_NV_MAGIC;
    nv.version = E528H_WIFI_NV_VERSION;
    nv.enabled = 1U;
    nv.peer_ipv4 = ip4_addr_get_u32(&peer);
    (void)memcpy(nv.ssid, ssid, ssid_len);
    (void)memcpy(nv.key, key, key_len);
    bool ok = uapi_nv_write(E528H_NV_KEY_WIFI, (const uint8_t *)&nv, sizeof(nv)) == ERRCODE_SUCC;
    (void)memset_s(&nv, sizeof(nv), 0, sizeof(nv));
    return ok;
}

static void wifi_set_last_rx_us(uint64_t ts_us)
{
    unsigned int irq = osal_irq_lock();
    g_wifi_session.last_rx_us = ts_us;
    osal_irq_restore(irq);
}

static uint64_t wifi_get_last_rx_us(void)
{
    unsigned int irq = osal_irq_lock();
    uint64_t ts_us = g_wifi_session.last_rx_us;
    osal_irq_restore(irq);
    return ts_us;
}

static void wifi_set_socket_nonblocking(int sock, bool nonblocking)
{
    (void)lwip_fcntl(sock, F_SETFL, nonblocking ? O_NONBLOCK : 0);
}

static void clear_wifi_nv_config(void)
{
    e528h_wifi_nv_config_t empty = {0};
    bool ok = uapi_nv_write(E528H_NV_KEY_WIFI, (const uint8_t *)&empty, sizeof(empty)) == ERRCODE_SUCC;
    g_config_saved = e528h_wifi_nv_apply_clear_result(g_config_saved, ok);
}

static bool load_wifi_nv_config(void)
{
    e528h_wifi_nv_config_t nv = {0};
    uint16_t read_len = 0U;
    if (uapi_nv_read(E528H_NV_KEY_WIFI, sizeof(nv), &read_len, (uint8_t *)&nv) != ERRCODE_SUCC ||
        read_len != sizeof(nv) || nv.magic != E528H_WIFI_NV_MAGIC || nv.version != E528H_WIFI_NV_VERSION ||
        nv.enabled == 0U) {
        (void)memset_s(&nv, sizeof(nv), 0, sizeof(nv));
        return false;
    }
    nv.ssid[E528H_WIFI_SSID_MAX] = '\0';
    nv.key[E528H_WIFI_KEY_MAX] = '\0';
    size_t ssid_len = strlen(nv.ssid);
    size_t key_len = strlen(nv.key);
    ip4_addr_t peer;
    ip4_addr_set_u32(&peer, nv.peer_ipv4);
    bool valid = ssid_len > 0U && ssid_len < sizeof(g_config.station.ssid) &&
                 key_len >= 8U && key_len < sizeof(g_config.station.pre_shared_key) &&
                 e528h_wifi_peer_ipv4_allowed(lwip_ntohl(ip4_addr_get_u32(&peer)));
    if (valid) {
        (void)osal_mutex_lock(&g_wifi_mutex);
        (void)memset_s(&g_config.station, sizeof(g_config.station), 0, sizeof(g_config.station));
        (void)memcpy(g_config.station.ssid, nv.ssid, ssid_len);
        (void)memcpy(g_config.station.pre_shared_key, nv.key, key_len);
        g_config.station.security_type = WIFI_SEC_TYPE_WPA2PSK;
        g_config.station.strengthen_verify = 1;
        g_config.station.ip_type = DHCP;
        g_config.peer = peer;
        g_config.generation++;
        g_config.enabled = true;
        g_config_saved = true;
        g_state = WIFI_DAP_JOINING;
        ip4_addr_set_zero(&g_address);
        osal_mutex_unlock(&g_wifi_mutex);
    }
    (void)memset_s(&nv, sizeof(nv), 0, sizeof(nv));
    return valid;
}

static bool config_is_current(uint32_t generation)
{
    (void)osal_mutex_lock(&g_wifi_mutex);
    bool current = g_config.enabled && g_config.generation == generation;
    osal_mutex_unlock(&g_wifi_mutex);
    return current;
}

static void publish_state(uint32_t generation, wifi_dap_state_t state, ip4_addr_t address)
{
    (void)osal_mutex_lock(&g_wifi_mutex);
    if (g_config.generation == generation) {
        g_state = state;
        g_address = address;
    }
    osal_mutex_unlock(&g_wifi_mutex);
}

static bool station_is_connected(void)
{
    wifi_linked_info_stru link = {0};
    return wifi_sta_get_ap_info(&link) == ERRCODE_SUCC && link.conn_state == WIFI_CONNECTED;
}

static ip4_addr_t station_address(struct netif *netif)
{
    ip4_addr_t address = {0};
    if (station_is_connected() && netifapi_dhcp_is_bound(netif) == ERR_OK) {
        (void)netifapi_netif_get_addr(netif, &address, NULL, NULL);
    }
    return address;
}

static ip4_addr_t acquire_address(const wifi_dap_config_t *config, struct netif *netif)
{
    const ip4_addr_t no_address = {0};
    for (unsigned int i = 0; i < WIFI_DAP_ASSOC_POLLS && config_is_current(config->generation); i++) {
        if (station_is_connected()) {
            wifi_conn_sec_stru conn_sec = { .sec_type = WIFI_SEC_TYPE_INVALID, .pairwise = 0 };
            if (wifi_sta_get_last_conn_security_type(&conn_sec) != ERRCODE_SUCC ||
                !e528h_wifi_security_type_allowed((int32_t)conn_sec.sec_type)) {
                (void)wifi_sta_disconnect();
                record_wifi_alert(WIFI_REASON_AUTH_FAIL);
                return no_address;
            }
            (void)wifi_sta_set_pm(0);
            publish_state(config->generation, WIFI_DAP_DHCP, no_address);
            if (netifapi_dhcp_start(netif) != ERR_OK) {
                record_wifi_alert(WIFI_REASON_DHCP_TIMEOUT);
                return no_address;
            }
            for (unsigned int poll = 0; poll < WIFI_DAP_DHCP_POLLS && config_is_current(config->generation); poll++) {
                ip4_addr_t address = station_address(netif);
                if (!ip4_addr_isany_val(address)) {
                    unsigned int irq = osal_irq_lock();
                    if (g_last_reason != WIFI_REASON_PEER_DENIED) {
                        g_last_reason = WIFI_REASON_NONE;
                    }
                    osal_irq_restore(irq);
                    return address;
                }
                osal_msleep(WIFI_DAP_POLL_MS);
            }
            if (config_is_current(config->generation)) {
                record_wifi_alert(WIFI_REASON_DHCP_TIMEOUT);
            }
            return no_address;
        }
        if (g_sta_assoc_failed) {
            return no_address;
        }
        osal_msleep(WIFI_DAP_POLL_MS);
    }
    if (config_is_current(config->generation) && g_last_reason == WIFI_REASON_NONE) {
        record_wifi_alert(WIFI_REASON_ASSOC_FAIL);
    }
    return no_address;
}

static bool send_frame(int fd, const uint8_t *frame, size_t length, const volatile bool *abort_flag)
{
    uint64_t deadline_us = uapi_tcxo_get_us() + E528H_WIFI_SEND_DEADLINE_US;
    while (length > 0U) {
        if (!e528h_wifi_send_should_continue(uapi_tcxo_get_us(), deadline_us, g_wifi_session.closing, abort_flag)) {
            return false;
        }
        ssize_t sent = lwip_send(fd, frame, length, 0);
        if (sent <= 0) {
            return false;
        }
        frame += sent;
        length -= (size_t)sent;
    }
    return true;
}

/* The connection owner closes the descriptor. A send failure retires its byte stream
 * immediately, so no sender can append another frame after a partial write. */
static void fail_client_locked(int fd)
{
    (void)e528h_wifi_session_begin_close(&g_wifi_session);
    (void)lwip_shutdown(fd, SHUT_RDWR);
}

static bool send_frame_locked(int fd, uint32_t generation, const uint8_t *frame, size_t length)
{
    (void)osal_mutex_lock(&g_wifi_tx_mutex);
    bool ok = false;
    if (e528h_wifi_session_can_send(&g_wifi_session, fd, generation)) {
        ok = send_frame(fd, frame, length, NULL);
        if (!ok) {
            fail_client_locked(fd);
        }
    }
    osal_mutex_unlock(&g_wifi_tx_mutex);
    return ok;
}

static bool send_iov(int fd, struct iovec *iov, size_t count, const volatile bool *abort_flag)
{
    uint64_t deadline_us = uapi_tcxo_get_us() + E528H_WIFI_SEND_DEADLINE_US;
    size_t idx = 0U;
    while (idx < count) {
        if (!e528h_wifi_send_should_continue(uapi_tcxo_get_us(), deadline_us, g_wifi_session.closing, abort_flag)) {
            return false;
        }
        ssize_t sent = lwip_writev(fd, &iov[idx], (int)(count - idx));
        if (sent <= 0) {
            return false;
        }
        size_t rem = (size_t)sent;
        while (idx < count && rem > 0U) {
            if (rem >= iov[idx].iov_len) {
                rem -= iov[idx].iov_len;
                idx++;
            } else {
                iov[idx].iov_base = (uint8_t *)iov[idx].iov_base + rem;
                iov[idx].iov_len -= rem;
                rem = 0U;
            }
        }
    }
    return true;
}

static bool send_iov_locked(int fd, uint32_t generation, struct iovec *iov, size_t count,
                            const volatile bool *abort_flag)
{
    (void)osal_mutex_lock(&g_wifi_tx_mutex);
    bool ok = false;
    if (e528h_wifi_session_can_send(&g_wifi_session, fd, generation)) {
        ok = send_iov(fd, iov, count, abort_flag);
        if (!ok) {
            fail_client_locked(fd);
        }
    }
    osal_mutex_unlock(&g_wifi_tx_mutex);
    return ok;
}

static void put_frame_header(uint8_t *frame, uint16_t length, uint8_t type, uint8_t flags)
{
    (void)memcpy(frame, g_dap_signature, sizeof(g_dap_signature));
    frame[4] = (uint8_t)length;
    frame[5] = (uint8_t)(length >> 8U);
    frame[6] = type;
    frame[7] = flags;
}

void e528h_dap_wifi_set_stream_active(bool active)
{
    g_wifi_stream_active = active;
}

bool e528h_dap_wifi_send_stream_batch(uint32_t generation, uint8_t *const *payloads, const uint16_t *seqs,
                                      const uint16_t *sizes, size_t count, const volatile bool *abort_flag)
{
    if (payloads == NULL || seqs == NULL || sizes == NULL || count == 0U || count > WIFI_STREAM_IOV_MAX ||
        (abort_flag != NULL && *abort_flag)) {
        return false;
    }
    int fd = g_wifi_session.fd;
    if (fd < 0 || g_wifi_session.closing) {
        return false;
    }
    struct iovec iov[WIFI_STREAM_IOV_MAX];
    for (size_t i = 0U; i < count; i++) {
        if (payloads[i] == NULL || sizes[i] == 0U || sizes[i] > E528H_STREAM_MAX_PAYLOAD) {
            return false;
        }
        uint8_t *frame = payloads[i] - WIFI_DAP_HEADER_SIZE;
        put_frame_header(frame, sizes[i], WIFI_DAP_STREAM_DATA, (uint8_t)seqs[i]);
        iov[i].iov_base = frame;
        iov[i].iov_len = (size_t)WIFI_DAP_HEADER_SIZE + (size_t)sizes[i];
    }
    return send_iov_locked(fd, generation, iov, count, abort_flag);
}

static int wifi_command_worker(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t size = sizeof(g_wifi_cmd_req);
        if (osal_msg_queue_read_copy(g_wifi_requests, &g_wifi_cmd_req, &size, OSAL_WAIT_FOREVER) != OSAL_SUCCESS) {
            continue;
        }
        const e528h_dap_session_t session = { E528H_STREAM_SINK_WIFI, g_wifi_session.generation };
        int fd = g_wifi_session.fd;
        size_t tx_len = 0U;
        do {
            if (g_wifi_cmd_req.length == 0U) {  /* Connection owner is waiting for all old requests to retire. */
                tx_len = 0U;
                osal_sem_up(&g_wifi_requests_drained);
                break;
            }
            if (!g_wifi_session.closing &&
                e528h_wifi_validate_cmd_msg(size, offsetof(wifi_dap_request_t, packet), g_wifi_cmd_req.type,
                                            g_wifi_cmd_req.length, DAP_PACKET_SIZE)) {
                bool control = g_wifi_cmd_req.type == WIFI_DAP_STREAM_CTRL_REQ;
                if (tx_len > 0U && (control || sizeof(g_wifi_tx_buf) - tx_len < WIFI_DAP_FRAME_SIZE)) {
                    (void)send_frame_locked(fd, session.generation, g_wifi_tx_buf, tx_len);
                    tx_len = 0U;
                    if (g_wifi_session.closing) {
                        size = sizeof(g_wifi_cmd_req);
                        continue;
                    }
                }
                uint8_t *frame = g_wifi_tx_buf + tx_len;
                uint8_t *rsp = frame + WIFI_DAP_HEADER_SIZE;
                uint16_t len;
                if (control) {
                    len = e528h_dap_stream_handle_ctrl(g_wifi_cmd_req.packet, g_wifi_cmd_req.length, rsp, session);
                } else {
                    len = e528h_dap_execute(g_wifi_cmd_req.packet, g_wifi_cmd_req.length, rsp, session, false);
                    /* OpenOCD direct TCP uses PacketCount=1. The host backend advertises its own window. */
                    if (g_wifi_cmd_req.length == 2U && g_wifi_cmd_req.packet[0] == ID_DAP_Info &&
                        g_wifi_cmd_req.packet[1] == DAP_ID_PACKET_COUNT && len == 3U) {
                        rsp[2] = 1U;
                    }
                }
                if (len != 0U) {
                    put_frame_header(frame, len, control ? WIFI_DAP_STREAM_CTRL_RSP : WIFI_DAP_RESPONSE, 0U);
                    tx_len += WIFI_DAP_HEADER_SIZE + len;
                    if (control || tx_len >= WIFI_DAP_TX_FLUSH_THRESHOLD) {
                        (void)send_frame_locked(fd, session.generation, g_wifi_tx_buf, tx_len);
                        tx_len = 0U;
                    }
                }
            }
            size = sizeof(g_wifi_cmd_req);
        } while (osal_msg_queue_read_copy(g_wifi_requests, &g_wifi_cmd_req, &size, 0) == OSAL_SUCCESS);
        if (tx_len > 0U) {
            (void)send_frame_locked(fd, session.generation, g_wifi_tx_buf, tx_len);
        }
    }
    return 0;
}

static void handle_discovery_probe(int udp_fd, const wifi_dap_config_t *config, ip4_addr_t address, bool client_busy)
{
    if (udp_fd < 0) {
        return;
    }
    for (unsigned burst = 0U; burst < 4U; burst++) {
        char req[32];
        struct sockaddr_in sender = {0};
        socklen_t sender_len = sizeof(sender);
        ssize_t received = lwip_recvfrom(udp_fd, req, sizeof(req) - 1U, 0, (struct sockaddr *)&sender, &sender_len);
        if (received < 0) {
            break;
        }
        if (received < (ssize_t)WIFI_DAP_DISCOVERY_PREFIX_LEN ||
            sender.sin_family != AF_INET ||
            sender.sin_addr.s_addr != ip4_addr_get_u32(&config->peer) ||
            memcmp(req, WIFI_DAP_DISCOVERY_PREFIX, WIFI_DAP_DISCOVERY_PREFIX_LEN) != 0) {
            continue;
        }
        e528h_sle_status_t sle;
        e528h_dap_sle_get_status(&sle);
        wifi_linked_info_stru link = {0};
        int rssi = 0;
        int channel = 0;
        if (wifi_sta_get_ap_info(&link) == ERRCODE_SUCC && link.conn_state == WIFI_CONNECTED) {
            rssi = (int)link.rssi;
            channel = (int)link.channel_num;
        }
        char addr_str[IP4ADDR_STRLEN_MAX];
        (void)ip4addr_ntoa_r(&address, addr_str, sizeof(addr_str));
        char rsp[96];
        int rsp_len = snprintf(rsp, sizeof(rsp), "NEARDAP!1,%02X%02X%02X%02X%02X%02X,%s,%u,%d,%d,%u\n",
                               sle.local_addr[0], sle.local_addr[1], sle.local_addr[2],
                               sle.local_addr[3], sle.local_addr[4], sle.local_addr[5],
                               addr_str, WIFI_DAP_PORT, rssi, channel, client_busy ? 1U : 0U);
        if (rsp_len > 0 && (size_t)rsp_len < sizeof(rsp)) {
            (void)lwip_sendto(udp_fd, rsp, (size_t)rsp_len, 0, (const struct sockaddr *)&sender, sender_len);
        }
    }
}

static bool accept_during_session(int listener, const wifi_dap_config_t *config, e528h_dap_session_t session,
                                  int *handover_fd)
{
    if (listener < 0) {
        return false;
    }
    struct sockaddr_in peer = {0};
    socklen_t peer_size = sizeof(peer);
    int incoming = lwip_accept(listener, (struct sockaddr *)&peer, &peer_size);
    if (incoming < 0) {
        return false;
    }
    if (peer.sin_family != AF_INET || peer.sin_addr.s_addr != ip4_addr_get_u32(&config->peer)) {
        g_denied_count++;
        record_wifi_alert(WIFI_REASON_PEER_DENIED);
        (void)lwip_close(incoming);
        return false;
    }
    uint64_t now = uapi_tcxo_get_us();
    uint64_t last_rx = wifi_get_last_rx_us();
    bool stale = e528h_wifi_session_allow_takeover(g_wifi_session.fd, g_wifi_session.closing,
                                                   e528h_dap_stream_session_active(session), last_rx, now,
                                                   E528H_WIFI_STALE_TAKEOVER_US);
    if (stale && handover_fd != NULL) {
        *handover_fd = incoming;
        return true;
    }
    (void)lwip_close(incoming);
    return false;
}

static void receive_requests(int fd, int listener, int udp_fd, const wifi_dap_config_t *config, struct netif *netif,
                             ip4_addr_t address, e528h_dap_session_t session, int *handover_fd)
{
    size_t rx_len = 0U;
    uint64_t partial_since_us = uapi_tcxo_get_us();
    uint64_t last_ip_check_us = partial_since_us;
    while (!g_wifi_session.closing && config_is_current(config->generation)) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        int max_fd = fd;
        if (listener >= 0) {
            FD_SET(listener, &readable);
            if (listener > max_fd) {
                max_fd = listener;
            }
        }
        if (udp_fd >= 0) {
            FD_SET(udp_fd, &readable);
            if (udp_fd > max_fd) {
                max_fd = udp_fd;
            }
        }
        struct timeval timeout = { .tv_sec = 0, .tv_usec = WIFI_DAP_SOCKET_TIMEOUT_MS * 1000U };
        int ready = lwip_select(max_fd + 1, &readable, NULL, NULL, &timeout);
        if (ready < 0) {
            break;
        }
        bool udp_ready = (ready > 0 && udp_fd >= 0 && FD_ISSET(udp_fd, &readable));
        bool listener_ready = (ready > 0 && listener >= 0 && FD_ISSET(listener, &readable));
        bool client_ready = (ready > 0 && FD_ISSET(fd, &readable));
        e528h_wifi_poll_actions_t actions = e528h_wifi_plan_poll_actions(ready, udp_ready, listener_ready,
                                                                         client_ready);
        if (actions.handle_udp) {
            handle_discovery_probe(udp_fd, config, address, true);
        }
        if (actions.handle_accept && accept_during_session(listener, config, session, handover_fd)) {
            break;
        }
        uint64_t now = uapi_tcxo_get_us();
        if (actions.handle_client_rx) {
            ssize_t received = lwip_recv(fd, g_wifi_rx_buf + rx_len, sizeof(g_wifi_rx_buf) - rx_len, 0);
            if (received <= 0) {
                if (received == 0 || errno != EWOULDBLOCK) {
                    break;
                }
            } else {
                now = uapi_tcxo_get_us();
                wifi_set_last_rx_us(now);
                if (rx_len == 0U) {
                    partial_since_us = now;
                }
                rx_len += (size_t)received;
                size_t consumed = 0U;
                while (rx_len - consumed >= WIFI_DAP_HEADER_SIZE && !g_wifi_session.closing) {
                    const uint8_t *header = g_wifi_rx_buf + consumed;
                    uint8_t type = 0U;
                    uint16_t length = 0U;
                    if (e528h_wifi_parse_req_header(header, DAP_PACKET_SIZE, &type, &length) != E528H_WIFI_HDR_OK) {
                        return;
                    }
                    size_t frame_len = WIFI_DAP_HEADER_SIZE + length;
                    if (rx_len - consumed < frame_len) {
                        break;
                    }
                    const uint8_t *packet = header + WIFI_DAP_HEADER_SIZE;
                    if (type == WIFI_DAP_REQUEST && length == 1U && packet[0] == ID_DAP_TransferAbort) {
                        e528h_dap_abort_transfer(session);
                    } else {
                        if (type == WIFI_DAP_STREAM_CTRL_REQ && length >= 1U && packet[0] == STREAM_SUBCMD_STOP) {
                            e528h_dap_stream_request_graceful_stop(session);
                        }
                        g_wifi_rx_req.length = length;
                        g_wifi_rx_req.type = type;
                        (void)memcpy(g_wifi_rx_req.packet, packet, length);
                        if (osal_msg_queue_write_copy(g_wifi_requests, &g_wifi_rx_req,
                                                      offsetof(wifi_dap_request_t, packet) + length,
                                                      0) != OSAL_SUCCESS) {
                            return;
                        }
                    }
                    consumed += frame_len;
                }
                if (consumed > 0U) {
                    rx_len -= consumed;
                    (void)memmove(g_wifi_rx_buf, g_wifi_rx_buf + consumed, rx_len);
                    if (rx_len > 0U) {
                        partial_since_us = now;
                    }
                }
            }
        }
        if (e528h_wifi_partial_rx_timed_out(rx_len, partial_since_us, now, E528H_WIFI_PARTIAL_RX_TIMEOUT_US)) {
            break;
        }
        if (actions.check_ip_change || (now >= last_ip_check_us && (now - last_ip_check_us) >= 500000ULL)) {
            last_ip_check_us = now;
            ip4_addr_t current = station_address(netif);
            if (!ip4_addr_cmp(&address, &current)) {
                break;
            }
        }
    }
}

static int serve_client(int fd, int listener, int udp_fd, const wifi_dap_config_t *config, struct netif *netif,
                        ip4_addr_t address)
{
    int enabled = 1;
    int handover_fd = -1;
    wifi_set_socket_nonblocking(fd, false);
#if LWIP_SO_SNDRCVTIMEO_NONSTANDARD
    const int timeout = WIFI_DAP_SOCKET_TIMEOUT_MS;
#else
    const struct timeval timeout = { .tv_usec = WIFI_DAP_SOCKET_TIMEOUT_MS * 1000U };
#endif
    if (lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0 ||
        lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
        return -1;
    }
    (void)lwip_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled));
    const int keepalive_idle = 3;
    const int keepalive_interval = 1;
    const int keepalive_probes = 3;
    (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepalive_idle, sizeof(keepalive_idle));
    (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepalive_interval, sizeof(keepalive_interval));
    (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepalive_probes, sizeof(keepalive_probes));

    (void)osal_mutex_lock(&g_wifi_tx_mutex);
    uint64_t open_us = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    uint32_t gen = e528h_wifi_session_open(&g_wifi_session, fd, open_us);
    osal_irq_restore(irq);
    const e528h_dap_session_t session = { E528H_STREAM_SINK_WIFI, gen };
    osal_mutex_unlock(&g_wifi_tx_mutex);

    receive_requests(fd, listener, udp_fd, config, netif, address, session, &handover_fd);

    /* FW-H19: mark closing and shut down fd BEFORE locking g_wifi_tx_mutex so any
     * blocked lwip_send/lwip_writev unblocks immediately instead of stalling teardown. */
    int shutdown_fd = e528h_wifi_session_begin_close(&g_wifi_session);
    g_wifi_stream_active = false;
    e528h_dap_abort_transfer(session);
    e528h_dap_stream_request_stop(session);
    if (shutdown_fd >= 0) {
        (void)lwip_shutdown(shutdown_fd, SHUT_RDWR);
    }
    (void)osal_mutex_lock(&g_wifi_tx_mutex);
    e528h_wifi_session_detach_fd(&g_wifi_session);
    osal_mutex_unlock(&g_wifi_tx_mutex);

    (void)osal_msg_queue_write_copy(g_wifi_requests, &g_wifi_end_req, offsetof(wifi_dap_request_t, packet),
                                  OSAL_WAIT_FOREVER);
    (void)osal_sem_down(&g_wifi_requests_drained);
    (void)e528h_dap_stream_force_stop(session);
    e528h_dap_release_session(session);
    return handover_fd;
}

static int open_discovery_socket(void)
{
    int udp_fd = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp_fd < 0) {
        return -1;
    }
    const int reuse = 1;
    (void)lwip_setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in local = {0};
    local.sin_family = AF_INET;
    local.sin_port = htons(WIFI_DAP_PORT);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if (lwip_bind(udp_fd, (const struct sockaddr *)&local, sizeof(local)) != 0) {
        (void)lwip_close(udp_fd);
        return -1;
    }
    wifi_set_socket_nonblocking(udp_fd, true);
    return udp_fd;
}

static void serve_station(const wifi_dap_config_t *config, struct netif *netif, ip4_addr_t address)
{
    int listener = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener < 0) {
        return;
    }
    const int reuse = 1;
    (void)lwip_setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in local = {0};
    local.sin_family = AF_INET;
    local.sin_port = htons(WIFI_DAP_PORT);
    local.sin_addr.s_addr = ip4_addr_get_u32(&address);
    if (lwip_bind(listener, (const struct sockaddr *)&local, sizeof(local)) != 0 || lwip_listen(listener, 2) != 0) {
        (void)lwip_close(listener);
        return;
    }
    wifi_set_socket_nonblocking(listener, true);
    int udp_fd = open_discovery_socket();
    publish_state(config->generation, WIFI_DAP_READY, address);
    e528h_dap_sle_set_wifi_busy(true);
    while (config_is_current(config->generation)) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener, &readable);
        int max_fd = listener;
        if (udp_fd >= 0) {
            FD_SET(udp_fd, &readable);
            if (udp_fd > max_fd) {
                max_fd = udp_fd;
            }
        }
        struct timeval timeout = { .tv_usec = WIFI_DAP_SOCKET_TIMEOUT_MS * 1000U };
        int ready = lwip_select(max_fd + 1, &readable, NULL, NULL, &timeout);
        if (ready <= 0) {
            ip4_addr_t current = station_address(netif);
            if (ready < 0 || !ip4_addr_cmp(&address, &current)) {
                break;
            }
            continue;
        }
        if (udp_fd >= 0 && FD_ISSET(udp_fd, &readable)) {
            handle_discovery_probe(udp_fd, config, address, false);
        }
        if (FD_ISSET(listener, &readable)) {
            struct sockaddr_in peer = {0};
            socklen_t peer_size = sizeof(peer);
            int client = lwip_accept(listener, (struct sockaddr *)&peer, &peer_size);
            if (client >= 0) {
                if (peer.sin_family == AF_INET && peer.sin_addr.s_addr == ip4_addr_get_u32(&config->peer)) {
                    while (client >= 0 && config_is_current(config->generation)) {
                        int next_client = serve_client(client, listener, udp_fd, config, netif, address);
                        (void)lwip_close(client);
                        client = next_client;
                    }
                    if (client >= 0) {
                        (void)lwip_close(client);
                    }
                } else {
                    g_denied_count++;
                    record_wifi_alert(WIFI_REASON_PEER_DENIED);
                    (void)lwip_close(client);
                }
            }
        }
    }
    e528h_dap_sle_set_wifi_busy(false);
    if (udp_fd >= 0) {
        (void)lwip_close(udp_fd);
    }
    (void)lwip_close(listener);
}

static void run_station(wifi_dap_config_t *config)
{
    if (wifi_is_wifi_inited() == 0) {
        return;
    }
    if (!g_wifi_event_registered && wifi_register_event_cb(&g_wifi_event_cb) == ERRCODE_SUCC) {
        g_wifi_event_registered = true;
    }
    g_sta_assoc_failed = false;
    uint8_t saved_amsdu_active = hwifi_get_amsdu_tx_active();
    hwifi_set_amsdu_tx_active(0U);
    if (wifi_is_sta_enabled() != 0) {
        (void)wifi_sta_disconnect();
        (void)wifi_sta_disable();
    }
    if (wifi_sta_enable() != ERRCODE_SUCC) {
        hwifi_set_amsdu_tx_active(saved_amsdu_active);
        return;
    }
    bool hook_registered = (hmac_register_netbuf_hook(&g_wifi_tx_hook) == WIFI_OAL_SUCC);
    struct netif *netif = netifapi_netif_find("wlan0");
    bool sta_connected = (netif != NULL && wifi_sta_connect(&config->station) == ERRCODE_SUCC);
    (void)memset_s(config->station.pre_shared_key, sizeof(config->station.pre_shared_key),
                   0, sizeof(config->station.pre_shared_key));
    if (sta_connected) {
        ip4_addr_t address = acquire_address(config, netif);
        if (!ip4_addr_isany_val(address) && config_is_current(config->generation)) {
            (void)wifi_sta_set_pm(0);
            serve_station(config, netif, address);
        }
        (void)netifapi_dhcp_stop(netif);
    }
    if (hook_registered) {
        hmac_unregister_netbuf_hook(&g_wifi_tx_hook);
    }
    (void)wifi_sta_disable();
    hwifi_set_amsdu_tx_active(saved_amsdu_active);
}

static int wifi_worker(void *argument)
{
    (void)argument;
    const ip4_addr_t no_address = {0};
    for (;;) {
        (void)osal_mutex_lock(&g_wifi_mutex);
        wifi_dap_config_t config = g_config;
        osal_mutex_unlock(&g_wifi_mutex);
        if (!config.enabled) {
            (void)osal_sem_down(&g_wifi_wake);
            continue;
        }
        publish_state(config.generation, WIFI_DAP_JOINING, no_address);
        run_station(&config);
        (void)memset_s(config.station.pre_shared_key, sizeof(config.station.pre_shared_key),
                       0, sizeof(config.station.pre_shared_key));
        if (config_is_current(config.generation)) {
            publish_state(config.generation, WIFI_DAP_RETRY, no_address);
            osal_msleep(WIFI_DAP_RETRY_MS);
        }
    }
    return 0;
}

void e528h_dap_wifi_start(void)
{
    osal_task *task;
    osal_task *commands;
    if (osal_mutex_init(&g_wifi_mutex) != OSAL_SUCCESS) {
        return;
    }
    if (osal_mutex_init(&g_wifi_tx_mutex) != OSAL_SUCCESS) {
        goto destroy_wifi_mutex;
    }
    if (osal_sem_init(&g_wifi_wake, 0) != OSAL_SUCCESS) {
        goto destroy_tx_mutex;
    }
    if (osal_sem_init(&g_wifi_requests_drained, 0) != OSAL_SUCCESS) {
        goto destroy_wake;
    }
    if (osal_msg_queue_create("wifi_dap", WIFI_DAP_REQUEST_DEPTH, &g_wifi_requests, 0,
                              sizeof(wifi_dap_request_t)) != OSAL_SUCCESS) {
        goto destroy_drained;
    }
    osal_kthread_lock();
    task = osal_kthread_create(wifi_worker, NULL, "E528hDapWifi", 0x2000);
    commands = osal_kthread_create(wifi_command_worker, NULL, "E528hWifiCmd", 0x1400);
    if (task != NULL && commands != NULL) {
        osal_kthread_set_priority(task, 14);
        osal_kthread_set_priority(commands, 14);
        osal_kfree(task);
        osal_kfree(commands);
        g_wifi_ready = true;
        osal_kthread_unlock();
        if (load_wifi_nv_config()) {
            osal_sem_up(&g_wifi_wake);
        }
        return;
    }
    if (task != NULL) {
        osal_kthread_destroy(task, 0U);
    }
    if (commands != NULL) {
        osal_kthread_destroy(commands, 0U);
    }
    osal_kthread_unlock();
    osal_msg_queue_delete(g_wifi_requests);
destroy_drained:
    osal_sem_destroy(&g_wifi_requests_drained);
destroy_wake:
    osal_sem_destroy(&g_wifi_wake);
destroy_tx_mutex:
    osal_mutex_destroy(&g_wifi_tx_mutex);
destroy_wifi_mutex:
    osal_mutex_destroy(&g_wifi_mutex);
}

bool e528h_dap_wifi_configure(const char *ssid, const char *key, const char *peer_ipv4, bool persist)
{
    ip4_addr_t peer;
    char canonical[IP4ADDR_STRLEN_MAX];
    if (!g_wifi_ready || ssid == NULL || key == NULL || peer_ipv4 == NULL || !ip4addr_aton(peer_ipv4, &peer) ||
        ip4addr_ntoa_r(&peer, canonical, sizeof(canonical)) == NULL || strcmp(peer_ipv4, canonical) != 0 ||
        !e528h_wifi_peer_ipv4_allowed(lwip_ntohl(ip4_addr_get_u32(&peer)))) {
        return false;
    }
    size_t ssid_length = strlen(ssid);
    size_t key_length = strlen(key);
    if (ssid_length == 0 || ssid_length >= sizeof(g_config.station.ssid) || key_length < 8 ||
        key_length >= sizeof(g_config.station.pre_shared_key)) {
        return false;
    }
    if (key_length == E528H_WIFI_KEY_MAX && strspn(key, "0123456789abcdefABCDEF") != key_length) {
        return false;
    }
    (void)osal_mutex_lock(&g_wifi_mutex);
    if (persist) {
        if (!save_wifi_nv_config(ssid, ssid_length, key, key_length, peer)) {
            osal_mutex_unlock(&g_wifi_mutex);
            return false;
        }
        g_config_saved = true;
    } else {
        clear_wifi_nv_config();
    }
    bool wake = !g_config.enabled;
    (void)memset_s(&g_config.station, sizeof(g_config.station), 0, sizeof(g_config.station));
    (void)memcpy(g_config.station.ssid, ssid, ssid_length);
    (void)memcpy(g_config.station.pre_shared_key, key, key_length);
    g_config.station.security_type = WIFI_SEC_TYPE_WPA2PSK;
    g_config.station.strengthen_verify = 1;
    g_config.station.ip_type = DHCP;
    g_config.peer = peer;
    g_config.generation++;
    g_config.enabled = true;
    g_state = WIFI_DAP_JOINING;
    g_denied_count = 0U;
    unsigned int irq = osal_irq_lock();
    g_last_reason = WIFI_REASON_NONE;
    g_alert_until_us = 0ULL;
    g_cached_wifi_rssi = 0;
    g_cached_wifi_rssi_us = 0ULL;
    osal_irq_restore(irq);
    ip4_addr_set_zero(&g_address);
    osal_mutex_unlock(&g_wifi_mutex);
    if (wake) {
        osal_sem_up(&g_wifi_wake);
    }
    return true;
}

void e528h_dap_wifi_stop(void)
{
    if (!g_wifi_ready) {
        return;
    }
    (void)osal_mutex_lock(&g_wifi_mutex);
    (void)memset_s(&g_config.station, sizeof(g_config.station), 0, sizeof(g_config.station));
    clear_wifi_nv_config();
    g_config.enabled = false;
    g_config.generation++;
    g_state = WIFI_DAP_OFF;
    g_denied_count = 0U;
    unsigned int irq = osal_irq_lock();
    g_last_reason = WIFI_REASON_NONE;
    g_alert_until_us = 0ULL;
    g_cached_wifi_rssi = 0;
    g_cached_wifi_rssi_us = 0ULL;
    osal_irq_restore(irq);
    ip4_addr_set_zero(&g_config.peer);
    ip4_addr_set_zero(&g_address);
    osal_mutex_unlock(&g_wifi_mutex);
}

void e528h_dap_wifi_report(void)
{
    static const char *const names[] = { "OFF", "JOINING", "DHCP", "READY", "RETRY" };
    static const char *const reasons[] = {
        "NONE", "AP_NOT_FOUND", "AUTH_FAIL", "ASSOC_FAIL", "DHCP_TIMEOUT", "LINK_LOST", "PEER_DENIED",
    };
    if (!g_wifi_ready) {
        uapi_at_report("+E5WIFI:UNAVAILABLE,0.0.0.0,4441\r\n");
        return;
    }
    (void)osal_mutex_lock(&g_wifi_mutex);
    wifi_dap_state_t state = g_state;
    ip4_addr_t address = g_address;
    ip4_addr_t peer = g_config.peer;
    bool saved = g_config_saved;
    osal_mutex_unlock(&g_wifi_mutex);

    wifi_dap_reason_t reason = g_last_reason;
    if ((size_t)reason >= sizeof(reasons) / sizeof(reasons[0])) {
        reason = WIFI_REASON_NONE;
    }
    wifi_linked_info_stru link = {0};
    int rssi = 0;
    int channel = 0;
    if (state != WIFI_DAP_OFF && wifi_sta_get_ap_info(&link) == ERRCODE_SUCC && link.conn_state == WIFI_CONNECTED) {
        rssi = (int)link.rssi;
        channel = (int)link.channel_num;
        uint64_t now = uapi_tcxo_get_us();
        unsigned int irq = osal_irq_lock();
        g_cached_wifi_rssi = (int8_t)link.rssi;
        g_cached_wifi_rssi_us = now;
        osal_irq_restore(irq);
    } else if (state == WIFI_DAP_OFF) {
        unsigned int irq = osal_irq_lock();
        g_cached_wifi_rssi = 0;
        g_cached_wifi_rssi_us = 0ULL;
        osal_irq_restore(irq);
    }
    char address_string[IP4ADDR_STRLEN_MAX];
    char peer_string[IP4ADDR_STRLEN_MAX];
    char line[96];
    (void)ip4addr_ntoa_r(&address, address_string, sizeof(address_string));
    (void)ip4addr_ntoa_r(&peer, peer_string, sizeof(peer_string));
    (void)snprintf(line, sizeof(line), "+E5WIFI:%s,%s,%u\r\n", names[state], address_string, WIFI_DAP_PORT);
    uapi_at_report(line);
    (void)snprintf(line, sizeof(line), "+E5WIFIINFO:%s,%d,%d,%s,%u,%u,%u\r\n",
                   reasons[reason], rssi, channel, peer_string,
                   (g_wifi_session.fd >= 0 && !g_wifi_session.closing) ? 1U : 0U,
                   (unsigned)g_denied_count, saved ? 1U : 0U);
    uapi_at_report(line);
}

void e528h_dap_wifi_get_summary(uint8_t *state_out, int8_t *rssi_out)
{
    uint8_t st_code = (uint8_t)E528H_WIFI_STATE_UNAVAILABLE;
    int8_t rssi = 0;
    if (g_wifi_ready) {
        wifi_dap_state_t state = g_state;
        st_code = (uint8_t)state;
        if (state == WIFI_DAP_READY) {
            uint64_t now = uapi_tcxo_get_us();
            unsigned int irq = osal_irq_lock();
            uint64_t last = g_cached_wifi_rssi_us;
            int8_t cached = g_cached_wifi_rssi;
            osal_irq_restore(irq);
            if (e528h_dap_stream_running_sink() == E528H_DAP_NONE &&
                (last == 0ULL || (now >= last && (now - last) >= 2000000ULL))) {
                wifi_linked_info_stru link = {0};
                if (wifi_sta_get_ap_info(&link) == ERRCODE_SUCC && link.conn_state == WIFI_CONNECTED) {
                    cached = (int8_t)link.rssi;
                    irq = osal_irq_lock();
                    g_cached_wifi_rssi = cached;
                    g_cached_wifi_rssi_us = now;
                    osal_irq_restore(irq);
                }
            }
            rssi = cached;
        } else if (state == WIFI_DAP_OFF) {
            unsigned int irq = osal_irq_lock();
            g_cached_wifi_rssi = 0;
            g_cached_wifi_rssi_us = 0ULL;
            osal_irq_restore(irq);
        }
    }
    if (state_out != NULL) {
        *state_out = st_code;
    }
    if (rssi_out != NULL) {
        *rssi_out = rssi;
    }
}

bool e528h_dap_wifi_ready(void)
{
    return g_state == WIFI_DAP_READY;
}

e528h_wifi_led_state_t e528h_dap_wifi_led_state(void)
{
    wifi_dap_state_t state = g_state;
    if (state == WIFI_DAP_OFF) {
        return E528H_WIFI_LED_OFF;
    }
    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    uint64_t alert_until = g_alert_until_us;
    osal_irq_restore(irq);
    if (state == WIFI_DAP_RETRY || (alert_until != 0ULL && now < alert_until)) {
        return E528H_WIFI_LED_ALERT;
    }
    if (state == WIFI_DAP_READY) {
        return E528H_WIFI_LED_READY;
    }
    return E528H_WIFI_LED_CONNECTING;
}

uint64_t e528h_dap_wifi_last_rx_us(void)
{
    return wifi_get_last_rx_us();
}

bool e528h_dap_wifi_session_is_current(uint32_t generation)
{
    return e528h_wifi_session_is_current(&g_wifi_session, generation);
}
