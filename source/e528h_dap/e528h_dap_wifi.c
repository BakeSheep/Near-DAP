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
#include "DAP.h"
#include "lwip/netifapi.h"
#include "lwip/sockets.h"
#include "osal_list.h"
#include "securec.h"
#include "soc_osal.h"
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
static volatile int g_wifi_client_fd = -1;
static volatile uint32_t g_wifi_client_generation;
static volatile bool g_wifi_client_closing;
static wifi_dap_config_t g_config;
static volatile wifi_dap_state_t g_state;
static ip4_addr_t g_address;
static uint8_t g_wifi_rx_buf[WIFI_DAP_RX_BUF_SIZE];
static uint8_t g_wifi_tx_buf[WIFI_DAP_TX_BUF_SIZE];
static uint8_t g_wifi_stream_tx_frame[WIFI_DAP_HEADER_SIZE + E528H_STREAM_MAX_PAYLOAD];

static uint32_t wifi_dap_tx_low_latency_hook(wifi_oal_netbuf_t **netbuf, void *hmac_vap)
{
    (void)hmac_vap;
    if (netbuf == NULL || *netbuf == NULL) {
        return WIFI_OAL_CONTINUE;
    }
    wifi_oal_netbuf_t *buf = *netbuf;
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
            publish_state(config->generation, WIFI_DAP_DHCP, no_address);
            if (netifapi_dhcp_start(netif) != ERR_OK) {
                return no_address;
            }
            for (unsigned int poll = 0; poll < WIFI_DAP_DHCP_POLLS && config_is_current(config->generation); poll++) {
                ip4_addr_t address = station_address(netif);
                if (!ip4_addr_isany_val(address)) {
                    return address;
                }
                osal_msleep(WIFI_DAP_POLL_MS);
            }
            break;
        }
        osal_msleep(WIFI_DAP_POLL_MS);
    }
    return no_address;
}

static bool send_frame(int fd, const uint8_t *frame, size_t length)
{
    while (length > 0U) {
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
    g_wifi_client_closing = true;
    (void)lwip_shutdown(fd, SHUT_RDWR);
}

static bool send_frame_locked(int fd, uint32_t generation, const uint8_t *frame, size_t length)
{
    (void)osal_mutex_lock(&g_wifi_tx_mutex);
    bool ok = false;
    if (!g_wifi_client_closing && g_wifi_client_fd == fd && g_wifi_client_generation == generation) {
        ok = send_frame(fd, frame, length);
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

bool e528h_dap_wifi_send_stream(uint32_t generation, uint16_t seq, const uint8_t *payload, uint16_t size,
                               const volatile bool *abort_flag)
{
    if (payload == NULL || size == 0U || size > E528H_STREAM_MAX_PAYLOAD ||
        (abort_flag != NULL && *abort_flag)) {
        return false;
    }
    int fd = g_wifi_client_fd;
    if (fd < 0) {
        return false;
    }
    put_frame_header(g_wifi_stream_tx_frame, size, WIFI_DAP_STREAM_DATA, (uint8_t)seq);
    (void)memcpy(g_wifi_stream_tx_frame + WIFI_DAP_HEADER_SIZE, payload, size);
    return send_frame_locked(fd, generation, g_wifi_stream_tx_frame, WIFI_DAP_HEADER_SIZE + size);
}

static int wifi_command_worker(void *arg)
{
    (void)arg;
    wifi_dap_request_t req;
    for (;;) {
        uint32_t size = sizeof(req);
        if (osal_msg_queue_read_copy(g_wifi_requests, &req, &size, OSAL_WAIT_FOREVER) != OSAL_SUCCESS) {
            continue;
        }
        const e528h_dap_session_t session = { E528H_STREAM_SINK_WIFI, g_wifi_client_generation };
        int fd = g_wifi_client_fd;
        size_t tx_len = 0U;
        do {
            if (req.length == 0U) {  /* Connection owner is waiting for all old requests to retire. */
                tx_len = 0U;
                osal_sem_up(&g_wifi_requests_drained);
                break;
            }
            if (!g_wifi_client_closing) {
                bool control = req.type == WIFI_DAP_STREAM_CTRL_REQ;
                if (tx_len > 0U && (control || sizeof(g_wifi_tx_buf) - tx_len < WIFI_DAP_FRAME_SIZE)) {
                    (void)send_frame_locked(fd, session.generation, g_wifi_tx_buf, tx_len);
                    tx_len = 0U;
                    if (g_wifi_client_closing) {
                        size = sizeof(req);
                        continue;
                    }
                }
                uint8_t *frame = g_wifi_tx_buf + tx_len;
                uint8_t *rsp = frame + WIFI_DAP_HEADER_SIZE;
                uint16_t len;
                if (control) {
                    len = e528h_dap_stream_handle_ctrl(req.packet, req.length, rsp, session);
                } else {
                    len = e528h_dap_execute(req.packet, req.length, rsp, session, false);
                    /* OpenOCD direct TCP uses PacketCount=1. The host backend advertises its own window. */
                    if (req.length == 2U && req.packet[0] == ID_DAP_Info &&
                        req.packet[1] == DAP_ID_PACKET_COUNT && len == 3U) {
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
            size = sizeof(req);
        } while (osal_msg_queue_read_copy(g_wifi_requests, &req, &size, 0) == OSAL_SUCCESS);
        if (tx_len > 0U) {
            (void)send_frame_locked(fd, session.generation, g_wifi_tx_buf, tx_len);
        }
    }
    return 0;
}

static void receive_requests(int fd, struct netif *netif, ip4_addr_t address, uint32_t config_generation,
                             e528h_dap_session_t session)
{
    size_t rx_len = 0U;
    wifi_dap_request_t req;
    while (!g_wifi_client_closing && config_is_current(config_generation)) {
        ssize_t received = lwip_recv(fd, g_wifi_rx_buf + rx_len, sizeof(g_wifi_rx_buf) - rx_len, 0);
        if (received <= 0) {
            if (received == 0 || errno != EWOULDBLOCK || rx_len != 0U) {
                break;
            }
            ip4_addr_t current = station_address(netif);
            if (!ip4_addr_cmp(&address, &current)) {
                break;
            }
            continue;
        }
        rx_len += (size_t)received;
        size_t consumed = 0U;
        while (rx_len - consumed >= WIFI_DAP_HEADER_SIZE && !g_wifi_client_closing) {
            const uint8_t *header = g_wifi_rx_buf + consumed;
            uint16_t length = (uint16_t)header[4] | (uint16_t)((uint16_t)header[5] << 8U);
            uint8_t type = header[6];
            if (memcmp(header, g_dap_signature, sizeof(g_dap_signature)) != 0 ||
                (type != WIFI_DAP_REQUEST && type != WIFI_DAP_STREAM_CTRL_REQ) || header[7] != 0U ||
                length == 0U || length > DAP_PACKET_SIZE) {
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
                req.length = length;
                req.type = type;
                (void)memcpy(req.packet, packet, length);
                if (osal_msg_queue_write_copy(g_wifi_requests, &req, offsetof(wifi_dap_request_t, packet) + length,
                                              0) != OSAL_SUCCESS) {
                    return;
                }
            }
            consumed += frame_len;
        }
        if (consumed > 0U) {
            rx_len -= consumed;
            (void)memmove(g_wifi_rx_buf, g_wifi_rx_buf + consumed, rx_len);
        }
    }
}

static void serve_client(int fd, struct netif *netif, ip4_addr_t address, uint32_t generation)
{
    int enabled = 1;
#if LWIP_SO_SNDRCVTIMEO_NONSTANDARD
    const int timeout = WIFI_DAP_SOCKET_TIMEOUT_MS;
#else
    const struct timeval timeout = { .tv_usec = WIFI_DAP_SOCKET_TIMEOUT_MS * 1000U };
#endif
    if (lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0 ||
        lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
        return;
    }
    (void)lwip_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled));
    const int keepalive_idle = 10;
    const int keepalive_interval = 2;
    const int keepalive_probes = 3;
    (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepalive_idle, sizeof(keepalive_idle));
    (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepalive_interval, sizeof(keepalive_interval));
    (void)lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepalive_probes, sizeof(keepalive_probes));

    (void)osal_mutex_lock(&g_wifi_tx_mutex);
    const e528h_dap_session_t session = { E528H_STREAM_SINK_WIFI, ++g_wifi_client_generation };
    g_wifi_client_fd = fd;
    g_wifi_client_closing = false;
    osal_mutex_unlock(&g_wifi_tx_mutex);

    receive_requests(fd, netif, address, generation, session);
    g_wifi_client_closing = true;
    e528h_dap_abort_transfer(session);
    e528h_dap_stream_request_stop(session);
    (void)osal_mutex_lock(&g_wifi_tx_mutex);
    fail_client_locked(fd);
    g_wifi_client_fd = -1;
    osal_mutex_unlock(&g_wifi_tx_mutex);

    wifi_dap_request_t end = {0};
    (void)osal_msg_queue_write_copy(g_wifi_requests, &end, offsetof(wifi_dap_request_t, packet), OSAL_WAIT_FOREVER);
    (void)osal_sem_down(&g_wifi_requests_drained);
    (void)e528h_dap_stream_force_stop(session);
    e528h_dap_release_session(session);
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
    if (lwip_bind(listener, (const struct sockaddr *)&local, sizeof(local)) != 0 || lwip_listen(listener, 1) != 0) {
        (void)lwip_close(listener);
        return;
    }
    publish_state(config->generation, WIFI_DAP_READY, address);
    e528h_dap_sle_set_wifi_busy(true);
    while (config_is_current(config->generation)) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener, &readable);
        struct timeval timeout = { .tv_usec = WIFI_DAP_SOCKET_TIMEOUT_MS * 1000U };
        int ready = lwip_select(listener + 1, &readable, NULL, NULL, &timeout);
        if (ready <= 0) {
            ip4_addr_t current = station_address(netif);
            if (ready < 0 || !ip4_addr_cmp(&address, &current)) {
                break;
            }
            continue;
        }
        struct sockaddr_in peer = {0};
        socklen_t peer_size = sizeof(peer);
        int client = lwip_accept(listener, (struct sockaddr *)&peer, &peer_size);
        if (client >= 0) {
            if (peer.sin_family == AF_INET && peer.sin_addr.s_addr == ip4_addr_get_u32(&config->peer)) {
                serve_client(client, netif, address, config->generation);
            }
            (void)lwip_close(client);
        }
    }
    e528h_dap_sle_set_wifi_busy(false);
    (void)lwip_close(listener);
}

static void run_station(wifi_dap_config_t *config)
{
    if (wifi_is_wifi_inited() == 0) {
        return;
    }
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
    if (netif != NULL && wifi_sta_connect(&config->station) == ERRCODE_SUCC) {
        (void)memset_s(config->station.pre_shared_key, sizeof(config->station.pre_shared_key),
                       0, sizeof(config->station.pre_shared_key));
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
        osal_kthread_set_priority(task, 15);
        osal_kthread_set_priority(commands, 15);
        osal_kfree(task);
        osal_kfree(commands);
        g_wifi_ready = true;
        osal_kthread_unlock();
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

bool e528h_dap_wifi_configure(const char *ssid, const char *key, const char *peer_ipv4)
{
    ip4_addr_t peer;
    char canonical[IP4ADDR_STRLEN_MAX];
    if (!g_wifi_ready || peer_ipv4 == NULL || !ip4addr_aton(peer_ipv4, &peer) ||
        ip4addr_ntoa_r(&peer, canonical, sizeof(canonical)) == NULL || strcmp(peer_ipv4, canonical) != 0 ||
        ip4_addr_isany_val(peer) || ip4_addr_isloopback(&peer) || ip4_addr_ismulticast(&peer) ||
        ip4_addr_get_u32(&peer) == IPADDR_BROADCAST) {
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
    bool wake = !g_config.enabled;
    (void)memset_s(&g_config.station, sizeof(g_config.station), 0, sizeof(g_config.station));
    (void)memcpy(g_config.station.ssid, ssid, ssid_length);
    (void)memcpy(g_config.station.pre_shared_key, key, key_length);
    g_config.station.security_type = WIFI_SEC_TYPE_WPA2PSK;
    g_config.station.ip_type = DHCP;
    g_config.peer = peer;
    g_config.generation++;
    g_config.enabled = true;
    g_state = WIFI_DAP_JOINING;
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
    g_config.enabled = false;
    g_config.generation++;
    g_state = WIFI_DAP_OFF;
    ip4_addr_set_zero(&g_address);
    osal_mutex_unlock(&g_wifi_mutex);
}

void e528h_dap_wifi_report(void)
{
    static const char *const names[] = { "OFF", "JOINING", "DHCP", "READY", "RETRY" };
    if (!g_wifi_ready) {
        uapi_at_report("+E5WIFI:UNAVAILABLE,0.0.0.0,4441\r\n");
        return;
    }
    (void)osal_mutex_lock(&g_wifi_mutex);
    wifi_dap_state_t state = g_state;
    ip4_addr_t address = g_address;
    osal_mutex_unlock(&g_wifi_mutex);
    char address_string[IP4ADDR_STRLEN_MAX];
    char line[48];
    (void)ip4addr_ntoa_r(&address, address_string, sizeof(address_string));
    (void)snprintf(line, sizeof(line), "+E5WIFI:%s,%s,%u\r\n", names[state], address_string, WIFI_DAP_PORT);
    uapi_at_report(line);
}

bool e528h_dap_wifi_ready(void)
{
    return g_state == WIFI_DAP_READY;
}

bool e528h_dap_wifi_session_is_current(uint32_t generation)
{
    return !g_wifi_client_closing && g_wifi_client_fd >= 0 && generation == g_wifi_client_generation;
}
