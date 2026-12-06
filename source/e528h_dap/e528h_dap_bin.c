/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <string.h>
#include "chip_core_irq.h"
#include "e528h_dap_transport.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "uart.h"
#include "uart_porting.h"

#define BIN_MAGIC_0 0xA5U
#define BIN_MAGIC_1 0x5AU
#define BIN_PROTO_VERSION 1U

#define BIN_CMD_PING 0x01U
#define BIN_CMD_DAP_WIRED 0x02U
#define BIN_CMD_DAP_SLE 0x03U
#define BIN_CMD_SET_ROLE 0x04U
#define BIN_CMD_EXIT_BIN 0x05U
#define BIN_CMD_SET_PEER 0x06U
#define BIN_CMD_SET_INTV 0x07U

#define BIN_STATUS_OK 0x00U
#define BIN_STATUS_SLE_LINK 0x01U
#define BIN_STATUS_PARAM_ERR 0x02U
#define BIN_STATUS_CRC_ERR 0x03U
#define BIN_STATUS_UNKNOWN_CMD 0x04U

#define BIN_HEADER_SIZE 8U
#define BIN_CRC_SIZE 2U
#define BIN_FRAME_MAX_SIZE (BIN_HEADER_SIZE + DAP_PACKET_SIZE + BIN_CRC_SIZE)
#define BIN_STATUS_PAYLOAD_SIZE 29U

#define BIN_UART_DRIVER_RX_SIZE 1024U
#define BIN_RX_RING_SIZE 4096U
#define BIN_RX_RING_MASK (BIN_RX_RING_SIZE - 1U)
#define BIN_ENTER_DELAY_MS 25U
#define BIN_FRAME_TIMEOUT_MS 25U

#define BIN_CACHE_SLOTS 8U
#define BIN_INFLIGHT_SLOTS 8U
#define BIN_INFLIGHT_EXPIRE_US 1200000ULL
#define BIN_TX_RING_SLOTS 8U
#define BIN_TX_RING_MASK (BIN_TX_RING_SLOTS - 1U)
#define BIN_UART_TX_DONE_TIMEOUT_MS 100U
#define BIN_TX_DRAIN_TIMEOUT_US 150000ULL

typedef enum {
    BIN_PARSE_MAGIC_0 = 0,
    BIN_PARSE_MAGIC_1,
    BIN_PARSE_HDR,
    BIN_PARSE_BODY,
} bin_parse_state_t;

typedef struct {
    bool valid;
    uint8_t type;
    uint8_t status;
    uint16_t seq;
    uint16_t len;
    uint8_t data[DAP_PACKET_SIZE];
} bin_reply_cache_entry_t;

typedef struct {
    bool active;
    uint16_t seq;
    uint64_t sent_us;
} bin_inflight_entry_t;

typedef struct {
    uint16_t len;
    uint8_t data[BIN_FRAME_MAX_SIZE];
} bin_tx_slot_t;

static uint8_t g_uart_drv_rx_buf[BIN_UART_DRIVER_RX_SIZE];
static uint8_t g_rx_ring[BIN_RX_RING_SIZE];
static volatile uint32_t g_rx_head;
static volatile uint32_t g_rx_tail;
static volatile bool g_rx_sem_signaled;

static bin_tx_slot_t g_tx_ring[BIN_TX_RING_SLOTS];
static volatile uint32_t g_tx_head;
static volatile uint32_t g_tx_tail;
static volatile bool g_tx_busy;
static volatile bool g_tx_ready_signaled;
static volatile bool g_tx_space_waiter;

static osal_semaphore g_bin_sem;
static bool g_bin_sem_ready;
static osal_semaphore g_bin_tx_wake_sem;
static bool g_bin_tx_wake_ready;
static osal_semaphore g_tx_ready_sem;
static bool g_tx_ready_sem_ready;
static osal_semaphore g_tx_space_sem;
static bool g_tx_space_sem_ready;
static osal_semaphore g_uart_tx_done_sem;
static bool g_uart_tx_done_sem_ready;
static osal_mutex g_bin_tx_mutex;
static bool g_bin_tx_mutex_ready;
static osal_mutex g_bin_state_mutex;
static bool g_bin_state_mutex_ready;

static volatile bool g_bin_active;
static volatile uint32_t g_bin_baudrate = 115200U;
static volatile uint32_t g_pending_enter_baud;

static uint8_t g_rx_hdr[6];
static uint8_t g_rx_body[DAP_PACKET_SIZE + BIN_CRC_SIZE];
static uint8_t g_resync_buf[DAP_PACKET_SIZE + BIN_CRC_SIZE];
static uint16_t g_resync_pos;
static uint16_t g_resync_len;
static uint8_t g_wired_rsp[DAP_PACKET_SIZE];
static uint8_t g_cached_rsp_copy[DAP_PACKET_SIZE];
static uint8_t g_async_rsp[DAP_PACKET_SIZE];

static bin_reply_cache_entry_t g_reply_cache[BIN_CACHE_SLOTS];
static uint8_t g_reply_cache_next;
static bin_inflight_entry_t g_inflight[BIN_INFLIGHT_SLOTS];
static bool g_seq_armed;
static uint16_t g_expected_seq;
static bool g_gap_nacked;

static inline uint16_t bin_next_seq(uint16_t seq)
{
    return (seq == 0xFFFFU) ? 1U : (uint16_t)(seq + 1U);
}

static inline void bin_seq_advance(uint16_t seq)
{
    g_seq_armed = true;
    g_expected_seq = bin_next_seq(seq);
    g_gap_nacked = false;
}

static bool is_supported_baud(uint32_t baud)
{
    return baud == 115200U || baud == 460800U || baud == 921600U ||
           baud == 1500000U || baud == 2000000U;
}

static const uint16_t k_crc16_table[256] __attribute__((section(".patch.rodata.on.sram"))) = {
    0x0000U, 0x1021U, 0x2042U, 0x3063U, 0x4084U, 0x50A5U, 0x60C6U, 0x70E7U,
    0x8108U, 0x9129U, 0xA14AU, 0xB16BU, 0xC18CU, 0xD1ADU, 0xE1CEU, 0xF1EFU,
    0x1231U, 0x0210U, 0x3273U, 0x2252U, 0x52B5U, 0x4294U, 0x72F7U, 0x62D6U,
    0x9339U, 0x8318U, 0xB37BU, 0xA35AU, 0xD3BDU, 0xC39CU, 0xF3FFU, 0xE3DEU,
    0x2462U, 0x3443U, 0x0420U, 0x1401U, 0x64E6U, 0x74C7U, 0x44A4U, 0x5485U,
    0xA56AU, 0xB54BU, 0x8528U, 0x9509U, 0xE5EEU, 0xF5CFU, 0xC5ACU, 0xD58DU,
    0x3653U, 0x2672U, 0x1611U, 0x0630U, 0x76D7U, 0x66F6U, 0x5695U, 0x46B4U,
    0xB75BU, 0xA77AU, 0x9719U, 0x8738U, 0xF7DFU, 0xE7FEU, 0xD79DU, 0xC7BCU,
    0x48C4U, 0x58E5U, 0x6886U, 0x78A7U, 0x0840U, 0x1861U, 0x2802U, 0x3823U,
    0xC9CCU, 0xD9EDU, 0xE98EU, 0xF9AFU, 0x8948U, 0x9969U, 0xA90AU, 0xB92BU,
    0x5AF5U, 0x4AD4U, 0x7AB7U, 0x6A96U, 0x1A71U, 0x0A50U, 0x3A33U, 0x2A12U,
    0xDBFDU, 0xCBDCU, 0xFBBFU, 0xEB9EU, 0x9B79U, 0x8B58U, 0xBB3BU, 0xAB1AU,
    0x6CA6U, 0x7C87U, 0x4CE4U, 0x5CC5U, 0x2C22U, 0x3C03U, 0x0C60U, 0x1C41U,
    0xEDAEU, 0xFD8FU, 0xCDECU, 0xDDCDU, 0xAD2AU, 0xBD0BU, 0x8D68U, 0x9D49U,
    0x7E97U, 0x6EB6U, 0x5ED5U, 0x4EF4U, 0x3E13U, 0x2E32U, 0x1E51U, 0x0E70U,
    0xFF9FU, 0xEFBEU, 0xDFDDU, 0xCFFCU, 0xBF1BU, 0xAF3AU, 0x9F59U, 0x8F78U,
    0x9188U, 0x81A9U, 0xB1CAU, 0xA1EBU, 0xD10CU, 0xC12DU, 0xF14EU, 0xE16FU,
    0x1080U, 0x00A1U, 0x30C2U, 0x20E3U, 0x5004U, 0x4025U, 0x7046U, 0x6067U,
    0x83B9U, 0x9398U, 0xA3FBU, 0xB3DAU, 0xC33DU, 0xD31CU, 0xE37FU, 0xF35EU,
    0x02B1U, 0x1290U, 0x22F3U, 0x32D2U, 0x4235U, 0x5214U, 0x6277U, 0x7256U,
    0xB5EAU, 0xA5CBU, 0x95A8U, 0x8589U, 0xF56EU, 0xE54FU, 0xD52CU, 0xC50DU,
    0x34E2U, 0x24C3U, 0x14A0U, 0x0481U, 0x7466U, 0x6447U, 0x5424U, 0x4405U,
    0xA7DBU, 0xB7FAU, 0x8799U, 0x97B8U, 0xE75FU, 0xF77EU, 0xC71DU, 0xD73CU,
    0x26D3U, 0x36F2U, 0x0691U, 0x16B0U, 0x6657U, 0x7676U, 0x4615U, 0x5634U,
    0xD94CU, 0xC96DU, 0xF90EU, 0xE92FU, 0x99C8U, 0x89E9U, 0xB98AU, 0xA9ABU,
    0x5844U, 0x4865U, 0x7806U, 0x6827U, 0x18C0U, 0x08E1U, 0x3882U, 0x28A3U,
    0xCB7DU, 0xDB5CU, 0xEB3FU, 0xFB1EU, 0x8BF9U, 0x9BD8U, 0xABBBU, 0xBB9AU,
    0x4A75U, 0x5A54U, 0x6A37U, 0x7A16U, 0x0AF1U, 0x1AD0U, 0x2AB3U, 0x3A92U,
    0xFD2EU, 0xED0FU, 0xDD6CU, 0xCD4DU, 0xBDAAU, 0xAD8BU, 0x9DE8U, 0x8DC9U,
    0x7C26U, 0x6C07U, 0x5C64U, 0x4C45U, 0x3CA2U, 0x2C83U, 0x1CE0U, 0x0CC1U,
    0xEF1FU, 0xFF3EU, 0xCF5DU, 0xDF7CU, 0xAF9BU, 0xBFBAU, 0x8FD9U, 0x9FF8U,
    0x6E17U, 0x7E36U, 0x4E55U, 0x5E74U, 0x2E93U, 0x3EB2U, 0x0ED1U, 0x1EF0U,
};

__attribute__((section(".patch.text.on.sram")))
static uint16_t crc16_ccitt_update(uint16_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc = (uint16_t)((crc << 8U) ^ k_crc16_table[(uint8_t)((crc >> 8U) ^ data[i])]);
    }
    return crc;
}

static void put_u16_le(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8U) & 0xFFU);
}

static void put_u32_le(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8U) & 0xFFU);
    dst[2] = (uint8_t)((value >> 16U) & 0xFFU);
    dst[3] = (uint8_t)((value >> 24U) & 0xFFU);
}

static uint16_t get_u16_le(const uint8_t *src)
{
    return (uint16_t)src[0] | (uint16_t)((uint16_t)src[1] << 8U);
}

static void reset_pipeline_state(void)
{
    if (g_bin_state_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
    }
    (void)memset(g_reply_cache, 0, sizeof(g_reply_cache));
    g_reply_cache_next = 0U;
    (void)memset(g_inflight, 0, sizeof(g_inflight));
    g_seq_armed = false;
    g_expected_seq = 1U;
    g_gap_nacked = false;
    if (g_bin_state_mutex_ready) {
        osal_mutex_unlock(&g_bin_state_mutex);
    }
}

static bool lookup_reply_cache(uint8_t type, uint16_t seq, uint8_t *status_out, uint16_t *len_out, uint8_t *buf_out)
{
    bool hit = false;
    if (g_bin_state_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
    }
    for (uint8_t i = 0; i < BIN_CACHE_SLOTS; i++) {
        if (g_reply_cache[i].valid && g_reply_cache[i].type == type && g_reply_cache[i].seq == seq) {
            *status_out = g_reply_cache[i].status;
            *len_out = g_reply_cache[i].len;
            if (g_reply_cache[i].len > 0U) {
                (void)memcpy(buf_out, g_reply_cache[i].data, g_reply_cache[i].len);
            }
            hit = true;
            break;
        }
    }
    if (g_bin_state_mutex_ready) {
        osal_mutex_unlock(&g_bin_state_mutex);
    }
    return hit;
}

static void store_reply_cache(uint8_t type, uint16_t seq, uint8_t status, const uint8_t *data, uint16_t len)
{
    if (len > DAP_PACKET_SIZE) {
        return;
    }
    if (g_bin_state_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
    }
    uint8_t slot = g_reply_cache_next;
    for (uint8_t i = 0; i < BIN_CACHE_SLOTS; i++) {
        if (g_reply_cache[i].valid && g_reply_cache[i].type == type && g_reply_cache[i].seq == seq) {
            slot = i;
            break;
        }
    }
    if (slot == g_reply_cache_next) {
        g_reply_cache_next = (uint8_t)((g_reply_cache_next + 1U) % BIN_CACHE_SLOTS);
    }
    g_reply_cache[slot].valid = true;
    g_reply_cache[slot].type = type;
    g_reply_cache[slot].status = status;
    g_reply_cache[slot].seq = seq;
    g_reply_cache[slot].len = len;
    if (len > 0U && data != NULL) {
        (void)memcpy(g_reply_cache[slot].data, data, len);
    }
    if (g_bin_state_mutex_ready) {
        osal_mutex_unlock(&g_bin_state_mutex);
    }
}

static bool is_inflight(uint16_t seq)
{
    uint64_t now = uapi_tcxo_get_us();
    bool found = false;
    if (g_bin_state_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
    }
    for (uint8_t i = 0; i < BIN_INFLIGHT_SLOTS; i++) {
        if (g_inflight[i].active) {
            if (now - g_inflight[i].sent_us > BIN_INFLIGHT_EXPIRE_US) {
                g_inflight[i].active = false;
            } else if (g_inflight[i].seq == seq) {
                found = true;
                break;
            }
        }
    }
    if (g_bin_state_mutex_ready) {
        osal_mutex_unlock(&g_bin_state_mutex);
    }
    return found;
}

static bool has_active_inflight(void)
{
    uint64_t now = uapi_tcxo_get_us();
    bool active = false;
    if (g_bin_state_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
    }
    for (uint8_t i = 0; i < BIN_INFLIGHT_SLOTS; i++) {
        if (g_inflight[i].active) {
            if (now - g_inflight[i].sent_us > BIN_INFLIGHT_EXPIRE_US) {
                g_inflight[i].active = false;
            } else {
                active = true;
                break;
            }
        }
    }
    if (g_bin_state_mutex_ready) {
        osal_mutex_unlock(&g_bin_state_mutex);
    }
    return active;
}

static bool mark_inflight(uint16_t seq)
{
    uint64_t now = uapi_tcxo_get_us();
    bool already = false;
    int free_idx = -1;
    int oldest_idx = 0;
    uint64_t oldest_us = UINT64_MAX;

    if (g_bin_state_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
    }
    for (uint8_t i = 0; i < BIN_INFLIGHT_SLOTS; i++) {
        if (g_inflight[i].active) {
            if (now - g_inflight[i].sent_us > BIN_INFLIGHT_EXPIRE_US) {
                g_inflight[i].active = false;
            } else if (g_inflight[i].seq == seq) {
                already = true;
            } else if (g_inflight[i].sent_us < oldest_us) {
                oldest_us = g_inflight[i].sent_us;
                oldest_idx = (int)i;
            }
        }
        if (!g_inflight[i].active && free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (!already) {
        int slot = (free_idx >= 0) ? free_idx : oldest_idx;
        g_inflight[slot].active = true;
        g_inflight[slot].seq = seq;
        g_inflight[slot].sent_us = now;
    }
    if (g_bin_state_mutex_ready) {
        osal_mutex_unlock(&g_bin_state_mutex);
    }
    return !already;
}

static void clear_inflight(uint16_t seq)
{
    if (g_bin_state_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
    }
    for (uint8_t i = 0; i < BIN_INFLIGHT_SLOTS; i++) {
        if (g_inflight[i].active && g_inflight[i].seq == seq) {
            g_inflight[i].active = false;
        }
    }
    if (g_bin_state_mutex_ready) {
        osal_mutex_unlock(&g_bin_state_mutex);
    }
}

static uint8_t encode_link_state(const e528h_sle_status_t *st)
{
    if (!st->sle_enabled) {
        return 0U; /* INIT */
    }
    if (st->active_role == E528H_ROLE_HOST) {
        if (st->host_ready) {
            return 5U; /* READY */
        }
        if (st->connected) {
            return 4U; /* CONN */
        }
        if (st->scanning) {
            return 3U; /* SCAN */
        }
        return 1U; /* IDLE */
    }
    if (st->connected) {
        return 4U; /* CONN */
    }
    if (st->advertising) {
        return 2U; /* ADV */
    }
    return 1U; /* IDLE */
}

static uint16_t build_status_payload(uint8_t out[BIN_STATUS_PAYLOAD_SIZE])
{
    e528h_sle_status_t st;
    e528h_dap_sle_get_status(&st);

    uint8_t flags = (1U << 6U); /* bit6 = async pipelined binary mode */
    if (st.sle_enabled) {
        flags |= (1U << 0U);
    }
    if (st.connected) {
        flags |= (1U << 1U);
    }
    if (st.host_ready) {
        flags |= (1U << 2U);
    }
    if (st.peer_pinned) {
        flags |= (1U << 3U);
    }
    if (st.advertising) {
        flags |= (1U << 4U);
    }
    if (st.scanning) {
        flags |= (1U << 5U);
    }

    out[0] = BIN_PROTO_VERSION;
    out[1] = flags;
    put_u16_le(out + 2, DAP_PACKET_SIZE);
    put_u32_le(out + 4, g_bin_baudrate);
    out[8] = (uint8_t)st.saved_mode;
    out[9] = (uint8_t)st.active_role;
    out[10] = encode_link_state(&st);
    out[11] = st.tx_phy;
    out[12] = st.mcs;
    put_u16_le(out + 13, st.conn_interval);
    put_u16_le(out + 15, st.mtu_size);
    (void)memcpy(out + 17, st.local_addr, 6U);
    (void)memcpy(out + 23, st.peer_addr, 6U);
    return BIN_STATUS_PAYLOAD_SIZE;
}

static void wait_uart0_tx_idle(uint32_t max_ms)
{
    uint64_t deadline = uapi_tcxo_get_us() + (uint64_t)max_ms * 1000ULL;
    while (uapi_uart_has_pending_transmissions(UART_BUS_0) && uapi_tcxo_get_us() < deadline) {
        uapi_tcxo_delay_us(50U);
    }
}

static void uart0_tx_done_cb(const void *buffer, uint32_t length, const void *params)
{
    (void)buffer;
    (void)length;
    (void)params;
    if (g_uart_tx_done_sem_ready) {
        osal_sem_up(&g_uart_tx_done_sem);
    }
}

static void signal_tx_ready(void)
{
    if (!g_tx_ready_sem_ready) {
        return;
    }
    unsigned int irq = osal_irq_lock();
    bool need_up = !g_tx_ready_signaled;
    if (need_up) {
        g_tx_ready_signaled = true;
    }
    osal_irq_restore(irq);
    if (need_up) {
        osal_sem_up(&g_tx_ready_sem);
    }
}

static void uart0_send_frame_async(const uint8_t *data, uint32_t len)
{
    if (data == NULL || len == 0U) {
        return;
    }
    if (g_uart_tx_done_sem_ready) {
        /* Hold UART0 TX mutex across the whole binary frame so SDK debug prints cannot interleave mid-frame. */
        uint32_t tx_lock = uart_porting_lock(UART_BUS_0);
        errcode_t ret = uapi_uart_write_int(UART_BUS_0, data, len, NULL, uart0_tx_done_cb);
        if (ret == ERRCODE_SUCC) {
            /* Always paired 1:1 with uart0_tx_done_cb (sync if len <= 64B, ISR if len > 64B). */
            (void)osal_sem_down_timeout(&g_uart_tx_done_sem, BIN_UART_TX_DONE_TIMEOUT_MS);
            uart_porting_unlock(UART_BUS_0, tx_lock);
            return;
        }
        uart_porting_unlock(UART_BUS_0, tx_lock);
    }
    (void)uapi_uart_write(UART_BUS_0, data, len, 0);
}

static int bin_uart_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!g_bin_active) {
            unsigned int irq = osal_irq_lock();
            g_tx_ready_signaled = false;
            osal_irq_restore(irq);
            if (g_tx_ready_sem_ready) {
                (void)osal_sem_down_timeout(&g_tx_ready_sem, 200U);
            } else {
                osal_msleep(20U);
            }
            continue;
        }
        while (g_bin_active && g_tx_tail != g_tx_head) {
            g_tx_busy = true;
            bin_tx_slot_t *slot = &g_tx_ring[g_tx_tail & BIN_TX_RING_MASK];
            uart0_send_frame_async(slot->data, slot->len);
            __asm__ volatile("" ::: "memory");
            g_tx_tail = g_tx_tail + 1U;
            g_tx_busy = false;
            if (g_tx_space_waiter && g_tx_space_sem_ready) {
                g_tx_space_waiter = false;
                osal_sem_up(&g_tx_space_sem);
            }
        }
        unsigned int irq = osal_irq_lock();
        if (g_bin_active && g_tx_tail != g_tx_head) {
            osal_irq_restore(irq);
            continue;
        }
        g_tx_ready_signaled = false;
        osal_irq_restore(irq);
        if (g_tx_ready_sem_ready) {
            (void)osal_sem_down_timeout(&g_tx_ready_sem, 50U);
        }
    }
    return 0;
}

static void send_bin_frame(uint8_t type, uint8_t status, uint16_t seq, const uint8_t *payload, uint16_t len)
{
    if (len > DAP_PACKET_SIZE) {
        return;
    }
    if (!g_tx_ready_sem_ready) {
        return;
    }
    while (g_bin_active) {
        if (g_bin_tx_mutex_ready) {
            (void)osal_mutex_lock(&g_bin_tx_mutex);
        }
        if (!g_bin_active) {
            if (g_bin_tx_mutex_ready) {
                osal_mutex_unlock(&g_bin_tx_mutex);
            }
            return;
        }
        uint32_t used = g_tx_head - g_tx_tail;
        if (used < BIN_TX_RING_SLOTS) {
            bin_tx_slot_t *slot = &g_tx_ring[g_tx_head & BIN_TX_RING_MASK];
            slot->data[0] = BIN_MAGIC_0;
            slot->data[1] = BIN_MAGIC_1;
            slot->data[2] = type;
            slot->data[3] = status;
            put_u16_le(slot->data + 4, seq);
            put_u16_le(slot->data + 6, len);
            if (len > 0U && payload != NULL) {
                (void)memcpy(slot->data + BIN_HEADER_SIZE, payload, len);
            }
            uint16_t crc = crc16_ccitt_update(0xFFFFU, slot->data + 2, 6U + (size_t)len);
            put_u16_le(slot->data + BIN_HEADER_SIZE + len, crc);
            slot->len = (uint16_t)(BIN_HEADER_SIZE + (uint32_t)len + BIN_CRC_SIZE);
            __asm__ volatile("" ::: "memory");
            g_tx_head = g_tx_head + 1U;
            if (g_bin_tx_mutex_ready) {
                osal_mutex_unlock(&g_bin_tx_mutex);
            }
            signal_tx_ready();
            return;
        }
        g_tx_space_waiter = true;
        if (g_bin_tx_mutex_ready) {
            osal_mutex_unlock(&g_bin_tx_mutex);
        }
        if (g_tx_space_sem_ready) {
            (void)osal_sem_down_timeout(&g_tx_space_sem, 5U);
        } else {
            osal_msleep(1U);
        }
    }
}

__attribute__((section(".patch.text.on.sram")))
static void bin_uart_rx_cb(const void *buffer, uint16_t length, bool error)
{
    (void)error;
    if (buffer == NULL || length == 0U) {
        return;
    }
    const uint8_t *src = (const uint8_t *)buffer;
    uint32_t head = g_rx_head;
    uint32_t tail = g_rx_tail;
    for (uint16_t i = 0; i < length; i++) {
        uint32_t next = (head + 1U) & BIN_RX_RING_MASK;
        if (next == tail) {
            break;
        }
        g_rx_ring[head] = src[i];
        head = next;
    }
    g_rx_head = head;
    if (!g_rx_sem_signaled && g_bin_sem_ready) {
        g_rx_sem_signaled = true;
        osal_sem_up(&g_bin_sem);
    }
}

static void switch_uart0_to_binary(uint32_t baudrate)
{
    wait_uart0_tx_idle(50U);

    uart_pin_config_t pins = {
        .tx_pin = 0,
        .rx_pin = 0,
        .cts_pin = PIN_NONE,
        .rts_pin = PIN_NONE,
    };
    uart_attr_t attr = {
        .baud_rate = baudrate,
        .data_bits = UART_DATA_BIT_8,
        .stop_bits = UART_STOP_BIT_1,
        .parity = UART_PARITY_NONE,
    };
    uart_extra_attr_t extra_attr = {
        .tx_dma_enable = false,
        .tx_int_threshold = UART_FIFO_INT_TX_LEVEL_1_4,
        .rx_dma_enable = false,
        .rx_int_threshold = (baudrate <= 921600U) ? UART_FIFO_INT_RX_LEVEL_1_CHARACTER : UART_FIFO_INT_RX_LEVEL_1_4,
    };
    uart_buffer_config_t buf_cfg = {
        .rx_buffer_size = sizeof(g_uart_drv_rx_buf),
        .rx_buffer = g_uart_drv_rx_buf,
    };

    unsigned int irq = osal_irq_lock();
    g_rx_head = 0U;
    g_rx_tail = 0U;
    g_tx_head = 0U;
    g_tx_tail = 0U;
    g_tx_busy = false;
    g_tx_space_waiter = false;
    osal_irq_restore(irq);
    reset_pipeline_state();

    (void)uapi_uart_deinit(UART_BUS_0);
    if (uapi_uart_init(UART_BUS_0, &pins, &attr, &extra_attr, &buf_cfg) != ERRCODE_SUCC) {
        g_bin_active = false;
        g_bin_baudrate = 115200U;
        e528h_dap_sle_set_async_mode(false);
        at_uart_init();
        return;
    }
    (void)osal_irq_set_priority(UART_0_IRQN, 5U);
    (void)uapi_uart_register_rx_callback(
        UART_BUS_0,
        UART_RX_CONDITION_FULL_OR_SUFFICIENT_DATA_OR_IDLE,
        16U,
        bin_uart_rx_cb);
    g_bin_baudrate = baudrate;
    g_bin_active = true;
    e528h_dap_sle_set_async_mode(true);
    if (g_bin_tx_wake_ready) {
        osal_sem_up(&g_bin_tx_wake_sem);
    }
    signal_tx_ready();
}

static void switch_uart0_to_at(void)
{
    e528h_dap_sle_set_async_mode(false);
    /* Drain queued frames (including BIN_CMD_EXIT_BIN reply) before tearing down UART0. */
    uint64_t drain_deadline = uapi_tcxo_get_us() + BIN_TX_DRAIN_TIMEOUT_US;
    while ((g_tx_tail != g_tx_head || g_tx_busy) && uapi_tcxo_get_us() < drain_deadline) {
        osal_msleep(1U);
    }
    if (g_bin_tx_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_tx_mutex);
    }
    wait_uart0_tx_idle(50U);
    osal_msleep(5U);
    g_bin_active = false;
    g_bin_baudrate = 115200U;
    g_tx_head = 0U;
    g_tx_tail = 0U;
    if (g_bin_tx_mutex_ready) {
        osal_mutex_unlock(&g_bin_tx_mutex);
    }
    if (g_tx_space_waiter && g_tx_space_sem_ready) {
        g_tx_space_waiter = false;
        osal_sem_up(&g_tx_space_sem);
    }
    unsigned int irq = osal_irq_lock();
    g_rx_head = 0U;
    g_rx_tail = 0U;
    osal_irq_restore(irq);
    reset_pipeline_state();
    at_uart_init();
}

static int bin_sle_reply_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!g_bin_active) {
            if (g_bin_tx_wake_ready) {
                (void)osal_sem_down_timeout(&g_bin_tx_wake_sem, 200U);
            } else {
                osal_msleep(20U);
            }
            continue;
        }
        uint32_t seq32 = 0U;
        uint16_t rsp_len = 0U;
        if (!e528h_dap_sle_recv_async(&seq32, g_async_rsp, &rsp_len, 100U)) {
            continue;
        }
        if (!g_bin_active) {
            continue;
        }
        uint16_t seq = (uint16_t)(seq32 & 0xFFFFU);
        clear_inflight(seq);
        store_reply_cache(BIN_CMD_DAP_SLE, seq, BIN_STATUS_OK, g_async_rsp, rsp_len);
        send_bin_frame(BIN_CMD_DAP_SLE, BIN_STATUS_OK, seq, g_async_rsp, rsp_len);
    }
    return 0;
}

static bool dispatch_bin_frame(uint8_t type, uint16_t seq, uint8_t *payload, uint16_t len)
{
    uint8_t status_buf[BIN_STATUS_PAYLOAD_SIZE];
    switch (type) {
        case BIN_CMD_PING: {
            if (!g_seq_armed || seq == g_expected_seq || !has_active_inflight()) {
                bin_seq_advance(seq);
            }
            uint16_t st_len = build_status_payload(status_buf);
            send_bin_frame(type, BIN_STATUS_OK, seq, status_buf, st_len);
            return false;
        }
        case BIN_CMD_DAP_WIRED: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return false;
            }
            uint8_t c_status = BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                send_bin_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return false;
            }
            if (g_seq_armed && seq != g_expected_seq) {
                int16_t delta = (int16_t)(seq - g_expected_seq);
                if (delta > 0 && delta <= 16 && !g_gap_nacked) {
                    g_gap_nacked = true;
                    send_bin_frame(type, BIN_STATUS_CRC_ERR, g_expected_seq, NULL, 0U);
                }
                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return false;
            }
            bin_seq_advance(seq);
            uint16_t rsp_len = e528h_dap_execute(payload, len, g_wired_rsp);
            if (rsp_len == 0U || rsp_len > DAP_PACKET_SIZE) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return false;
            }
            store_reply_cache(type, seq, BIN_STATUS_OK, g_wired_rsp, rsp_len);
            send_bin_frame(type, BIN_STATUS_OK, seq, g_wired_rsp, rsp_len);
            return false;
        }
        case BIN_CMD_DAP_SLE: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return false;
            }
            uint8_t c_status = BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                send_bin_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return false;
            }
            if (is_inflight(seq)) {
                /* Already in flight on SLE; async reply task will transmit response once Target replies. */
                return false;
            }
            if (g_seq_armed && seq != g_expected_seq) {
                /* Enforce strict in-order Go-Back-N execution for stateful CMSIS-DAP commands. */
                int16_t delta = (int16_t)(seq - g_expected_seq);
                if (delta > 0 && delta <= 16 && !g_gap_nacked) {
                    g_gap_nacked = true;
                    send_bin_frame(type, BIN_STATUS_CRC_ERR, g_expected_seq, NULL, 0U);
                }
                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return false;
            }
            bin_seq_advance(seq);
            if (!mark_inflight(seq)) {
                return false;
            }
            if (!e528h_dap_sle_send_async((uint32_t)seq, payload, len)) {
                clear_inflight(seq);
                send_bin_frame(type, BIN_STATUS_SLE_LINK, seq, NULL, 0U);
            }
            return false;
        }
        case BIN_CMD_SET_ROLE: {
            if (!g_seq_armed || seq == g_expected_seq) {
                bin_seq_advance(seq);
            }
            if (len < 1U) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return false;
            }
            uint8_t mode = payload[0];
            bool persist = (len >= 2U) && (payload[1] != 0U);
            bool ok = false;
            if (mode == 3U && !persist) {
                ok = e528h_dap_sle_unpair_all();
            } else if (mode <= 2U) {
                ok = e528h_dap_sle_set_mode((e528h_boot_mode_t)mode, persist);
            }
            uint16_t st_len = build_status_payload(status_buf);
            send_bin_frame(type, ok ? BIN_STATUS_OK : BIN_STATUS_PARAM_ERR, seq, status_buf, st_len);
            return false;
        }
        case BIN_CMD_SET_PEER: {
            if (!g_seq_armed || seq == g_expected_seq) {
                bin_seq_advance(seq);
            }
            if (len < 2U) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return false;
            }
            bool pinned = payload[0] != 0U;
            bool persist = payload[1] != 0U;
            bool ok = false;
            if (!pinned) {
                ok = e528h_dap_sle_set_peer(NULL, persist);
            } else if (len >= 8U) {
                ok = e528h_dap_sle_set_peer(payload + 2, persist);
            }
            uint16_t st_len = build_status_payload(status_buf);
            send_bin_frame(type, ok ? BIN_STATUS_OK : BIN_STATUS_PARAM_ERR, seq, status_buf, st_len);
            return false;
        }
        case BIN_CMD_SET_INTV: {
            if (!g_seq_armed || seq == g_expected_seq) {
                bin_seq_advance(seq);
            }
            if (len < 2U) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return false;
            }
            uint16_t slots = get_u16_le(payload);
            bool ok = e528h_dap_sle_set_conn_interval(slots);
            uint16_t st_len = build_status_payload(status_buf);
            send_bin_frame(type, ok ? BIN_STATUS_OK : BIN_STATUS_PARAM_ERR, seq, status_buf, st_len);
            return false;
        }
        case BIN_CMD_EXIT_BIN: {
            e528h_dap_sle_set_async_mode(false);
            send_bin_frame(type, BIN_STATUS_OK, seq, NULL, 0U);
            return true;
        }
        default:
            send_bin_frame(type, BIN_STATUS_UNKNOWN_CMD, seq, NULL, 0U);
            return false;
    }
}

static int bin_worker_task(void *arg)
{
    (void)arg;
    bin_parse_state_t state = BIN_PARSE_MAGIC_0;
    uint16_t idx = 0U;
    uint16_t body_len = 0U;

    for (;;) {
        uint32_t enter_baud = g_pending_enter_baud;
        if (enter_baud != 0U) {
            g_pending_enter_baud = 0U;
            /* Let AT framework finish transmitting trailing "OK\r\n" at 115200 baud. */
            osal_msleep(BIN_ENTER_DELAY_MS);
            state = BIN_PARSE_MAGIC_0;
            idx = 0U;
            body_len = 0U;
            g_resync_pos = 0U;
            g_resync_len = 0U;
            switch_uart0_to_binary(enter_baud);
            continue;
        }

        if (!g_bin_active) {
            (void)osal_sem_down_timeout(&g_bin_sem, 200U);
            continue;
        }

        bool exited = false;
        while (g_resync_pos < g_resync_len || g_rx_tail != g_rx_head) {
            uint8_t byte;
            if (g_resync_pos < g_resync_len) {
                byte = g_resync_buf[g_resync_pos++];
            } else {
                byte = g_rx_ring[g_rx_tail];
                g_rx_tail = (g_rx_tail + 1U) & BIN_RX_RING_MASK;
            }

            switch (state) {
                case BIN_PARSE_MAGIC_0:
                    if (byte == BIN_MAGIC_0) {
                        state = BIN_PARSE_MAGIC_1;
                    }
                    break;
                case BIN_PARSE_MAGIC_1:
                    if (byte == BIN_MAGIC_1) {
                        state = BIN_PARSE_HDR;
                        idx = 0U;
                    } else if (byte != BIN_MAGIC_0) {
                        state = BIN_PARSE_MAGIC_0;
                    }
                    break;
                case BIN_PARSE_HDR:
                    g_rx_hdr[idx++] = byte;
                    if (idx == 6U) {
                        uint16_t payload_len = get_u16_le(g_rx_hdr + 4);
                        if (payload_len > DAP_PACKET_SIZE) {
                            state = BIN_PARSE_MAGIC_0;
                            idx = 0U;
                        } else {
                            body_len = (uint16_t)(payload_len + BIN_CRC_SIZE);
                            idx = 0U;
                            state = BIN_PARSE_BODY;
                        }
                    }
                    break;
                case BIN_PARSE_BODY:
                    g_rx_body[idx++] = byte;
                    if (idx == body_len) {
                        uint8_t type = g_rx_hdr[0];
                        uint16_t seq = get_u16_le(g_rx_hdr + 2);
                        uint16_t payload_len = get_u16_le(g_rx_hdr + 4);
                        uint16_t rx_crc = get_u16_le(g_rx_body + payload_len);
                        uint16_t calc_crc = crc16_ccitt_update(0xFFFFU, g_rx_hdr, 6U);
                        calc_crc = crc16_ccitt_update(calc_crc, g_rx_body, payload_len);
                        state = BIN_PARSE_MAGIC_0;
                        idx = 0U;
                        if (rx_crc == calc_crc) {
                            if (dispatch_bin_frame(type, seq, g_rx_body, payload_len)) {
                                switch_uart0_to_at();
                                exited = true;
                            }
                        } else {
                            if (type >= BIN_CMD_PING && type <= BIN_CMD_SET_INTV) {
                                if (g_seq_armed && seq == g_expected_seq) {
                                    g_gap_nacked = true;
                                }
                                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                            }
                            /* Recover any subsequent pipelined frame that bled into a truncated body. */
                            uint16_t resync_at = body_len;
                            for (uint16_t k = 0U; k + 1U < body_len; k++) {
                                if (g_rx_body[k] == BIN_MAGIC_0 && g_rx_body[k + 1U] == BIN_MAGIC_1) {
                                    resync_at = k;
                                    break;
                                }
                            }
                            if (resync_at == body_len && body_len > 0U && g_rx_body[body_len - 1U] == BIN_MAGIC_0) {
                                resync_at = (uint16_t)(body_len - 1U);
                            }
                            if (resync_at < body_len && g_resync_pos == g_resync_len) {
                                uint16_t rem = (uint16_t)(body_len - resync_at);
                                (void)memcpy(g_resync_buf, g_rx_body + resync_at, rem);
                                g_resync_pos = 0U;
                                g_resync_len = rem;
                            }
                        }
                    }
                    break;
                default:
                    state = BIN_PARSE_MAGIC_0;
                    idx = 0U;
                    break;
            }
            if (exited) {
                break;
            }
        }
        if (exited) {
            continue;
        }

        unsigned int irq = osal_irq_lock();
        if (g_rx_head != g_rx_tail || g_pending_enter_baud != 0U) {
            osal_irq_restore(irq);
            continue;
        }
        g_rx_sem_signaled = false;
        osal_irq_restore(irq);

        if (osal_sem_down_timeout(&g_bin_sem, BIN_FRAME_TIMEOUT_MS) == OSAL_ETIME) {
            if (state == BIN_PARSE_BODY) {
                uint8_t type = g_rx_hdr[0];
                uint16_t seq = get_u16_le(g_rx_hdr + 2);
                if (type >= BIN_CMD_PING && type <= BIN_CMD_SET_INTV) {
                    if (g_seq_armed && seq == g_expected_seq) {
                        g_gap_nacked = true;
                    }
                    send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                }
            }
            if (state != BIN_PARSE_MAGIC_0) {
                state = BIN_PARSE_MAGIC_0;
                idx = 0U;
            }
        }
    }
    return 0;
}

bool e528h_dap_bin_schedule_enter(uint32_t baudrate)
{
    if (!is_supported_baud(baudrate) || !g_bin_sem_ready) {
        return false;
    }
    g_pending_enter_baud = baudrate;
    osal_sem_up(&g_bin_sem);
    return true;
}

bool e528h_dap_bin_is_active(void)
{
    return g_bin_active;
}

uint32_t e528h_dap_bin_get_baudrate(void)
{
    return g_bin_baudrate;
}

void e528h_dap_bin_start(void)
{
    if (osal_mutex_init(&g_bin_tx_mutex) == OSAL_SUCCESS) {
        g_bin_tx_mutex_ready = true;
    }
    if (osal_mutex_init(&g_bin_state_mutex) == OSAL_SUCCESS) {
        g_bin_state_mutex_ready = true;
    }
    if (osal_sem_init(&g_bin_sem, 0) != OSAL_SUCCESS) {
        osal_printk("E528H BIN DAP: could not create rx semaphore\r\n");
        return;
    }
    g_bin_sem_ready = true;
    if (osal_sem_init(&g_bin_tx_wake_sem, 0) == OSAL_SUCCESS) {
        g_bin_tx_wake_ready = true;
    }
    if (osal_sem_init(&g_tx_ready_sem, 0) == OSAL_SUCCESS) {
        g_tx_ready_sem_ready = true;
    }
    if (osal_sem_init(&g_tx_space_sem, 0) == OSAL_SUCCESS) {
        g_tx_space_sem_ready = true;
    }
    if (osal_sem_init(&g_uart_tx_done_sem, 0) == OSAL_SUCCESS) {
        g_uart_tx_done_sem_ready = true;
    }

    osal_kthread_lock();
    osal_task *uart_tx_task = osal_kthread_create(bin_uart_tx_task, NULL, "E528hUartTx", 0x1000);
    if (uart_tx_task != NULL) {
        osal_kthread_set_priority(uart_tx_task, 17);
        osal_kfree(uart_tx_task);
    } else {
        osal_printk("E528H BIN DAP: could not start uart tx worker\r\n");
    }
    osal_task *rx_task = osal_kthread_create(bin_worker_task, NULL, "E528hDapBin", 0x2000);
    if (rx_task != NULL) {
        osal_kthread_set_priority(rx_task, 18);
        osal_kfree(rx_task);
    } else {
        osal_printk("E528H BIN DAP: could not start rx worker\r\n");
    }
    osal_task *tx_task = osal_kthread_create(bin_sle_reply_task, NULL, "E528hDapBinTx", 0x2000);
    if (tx_task != NULL) {
        osal_kthread_set_priority(tx_task, 18);
        osal_kfree(tx_task);
    } else {
        osal_printk("E528H BIN DAP: could not start tx worker\r\n");
    }
    osal_kthread_unlock();
}
