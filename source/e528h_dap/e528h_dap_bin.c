/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <string.h>
#include "chip_core_irq.h"
#include "e528h_dap_transport.h"
#include "services/identify.h"
#include "transport/uart0_state.h"
#include "DAP.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "timer.h"
#include "uart.h"
#include "uart_porting.h"
#if defined(CONFIG_UART_SUPPORT_DMA)
#include "dma.h"
#include "dma_porting.h"
#include "hal_dma.h"
#include "hal_dmac_v151_regs_def.h"
#include "hal_uart.h"
#endif

#define BIN_MAGIC_0 0xA5U
#define BIN_MAGIC_1 0x5AU
#define BIN_PROTO_VERSION 2U

#define BIN_CMD_PING 0x01U
#define BIN_CMD_DAP_WIRED 0x02U
#define BIN_CMD_DAP_SLE 0x03U
#define BIN_CMD_SET_ROLE 0x04U
#define BIN_CMD_EXIT_BIN 0x05U
#define BIN_CMD_SET_PEER 0x06U
#define BIN_CMD_SET_INTV 0x07U
#define BIN_CMD_STREAM_CTRL_SLE 0x08U
#define BIN_CMD_STREAM_CTRL_WIRED 0x09U
#define BIN_CMD_STREAM_DATA 0x0AU
#define BIN_CMD_STREAM_HOST_CTRL 0x0BU
#define BIN_CMD_NEW_SESSION 0x0CU
#define BIN_CMD_TRANSFER_ABORT 0x0DU
#define BIN_CMD_SCAN 0x0EU
#define BIN_CMD_IDENTIFY 0x0FU
#define BIN_CMD_REBOOT 0x10U
#define BIN_SESSION_NONCE_SIZE 8U
#define BIN_SESSION_FLAG_WIRED 0x01U
#define BIN_FLAG_NATIVE_DAP 0x01U
#define BIN_SCAN_ENTRY_SIZE 18U
#define BIN_SCAN_DEFAULT_MS 1200U
#define BIN_SCAN_MIN_MS 200U
#define BIN_SCAN_MAX_MS 3000U
#define BIN_IDENTIFY_DEFAULT_MS 3000U
#define BIN_IDENTIFY_MAX_MS 10000U
#define BIN_STREAM_KEEPALIVE_MIN_MS 500U
#define BIN_RX_ERROR_FALLBACK_COUNT 4U
#define BIN_RX_ERROR_QUIET_US 250000ULL
#define BIN_UART_TX_MAX_TIMEOUTS 4U
#define BIN_TX_BUSY_EXIT_TIMEOUT_US 1500000ULL

#define BIN_HOST_CTRL_GET_STATS 0U
#define BIN_HOST_CTRL_SET_SINK_ONLY 1U
#define BIN_HOST_CTRL_RESET_STATS 2U
#define BIN_HOST_STATS_PAYLOAD_SIZE 48U
#define BIN_STREAM_DRAIN_TIMEOUT_US 800000U

#define BIN_STREAM_RING_SLOTS 16U
#define BIN_STREAM_RING_MASK (BIN_STREAM_RING_SLOTS - 1U)
#define BIN_STREAM_WIRE_MAX_SIZE (BIN_HEADER_SIZE + E528H_STREAM_MAX_PAYLOAD + BIN_CRC_SIZE)

#define BIN_STATUS_OK 0x00U
#define BIN_STATUS_SLE_LINK 0x01U
#define BIN_STATUS_PARAM_ERR 0x02U
#define BIN_STATUS_CRC_ERR 0x03U
#define BIN_STATUS_UNKNOWN_CMD 0x04U
#define BIN_STATUS_BUSY 0x05U

#define BIN_HEADER_SIZE 8U
#define BIN_CRC_SIZE 2U
#define BIN_FRAME_MAX_SIZE (BIN_HEADER_SIZE + DAP_PACKET_SIZE + BIN_CRC_SIZE)
#define BIN_STATUS_PAYLOAD_SIZE 53U
#define BIN_STATUS_GIT_SHA_SIZE 8U

#define BIN_UART_DRIVER_RX_SIZE 2048U
#define BIN_RX_RING_SIZE 8192U
#define BIN_RX_RING_MASK (BIN_RX_RING_SIZE - 1U)
#define BIN_RX_DMA_NODES 4U
#define BIN_RX_DMA_NODE_BYTES (BIN_RX_RING_SIZE / BIN_RX_DMA_NODES)
#define BIN_RX_DMA_POLL_MIN_US 150U
#define BIN_RX_DMA_POLL_ACTIVE_US 200U
#define BIN_RX_DMA_POLL_IDLE_US 1000U
#define BIN_RX_DMA_POLL_MAX_US 2000U
#define BIN_RX_DMA_ACTIVE_WINDOW_US 50000ULL
#define BIN_ENTER_DELAY_MS 25U
#define BIN_FRAME_TIMEOUT_MS 50U

#define BIN_CACHE_SLOTS 8U
#define BIN_INFLIGHT_SLOTS 8U
#define BIN_INFLIGHT_EXPIRE_US 1200000ULL
#define BIN_TX_RING_SLOTS 8U
#define BIN_TX_RING_MASK (BIN_TX_RING_SLOTS - 1U)
#define BIN_UART_TX_DONE_TIMEOUT_MS 250U
#define BIN_TX_DRAIN_TIMEOUT_US 150000ULL

typedef enum {
    BIN_ACTION_CONTINUE = 0,
    BIN_ACTION_EXIT_AT = 1,
    BIN_ACTION_REBOOT = 2,
} bin_dispatch_action_t;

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
    uint8_t type;
    uint8_t subcmd;
    uint16_t seq;
    uint32_t tag;
    uint32_t link_generation;
    uint64_t sent_us;
} bin_inflight_entry_t;

typedef struct {
    uint16_t seq;
    uint16_t len;
    bool native;
    uint8_t packet[DAP_PACKET_SIZE];
} bin_wired_request_t;

typedef struct {
    uint16_t len;
    uint8_t data[BIN_FRAME_MAX_SIZE];
} bin_tx_slot_t;

typedef struct {
    uint16_t seq;
    uint16_t len;
    /* In-place binary wire buffer: [8 B hdr | payload | 2 B CRC16] eliminates extra wire copy. */
    uint8_t raw[BIN_HEADER_SIZE + E528H_STREAM_MAX_PAYLOAD + BIN_CRC_SIZE];
} bin_stream_slot_t;

typedef struct {
    uint16_t session_id;
    bool seq_armed;
    uint16_t expected_seq;
    uint32_t sle_rx_frames;
    uint32_t sle_rx_bytes;
    uint32_t sle_rx_seq_gaps;
    uint32_t uart_tx_frames;
    uint32_t uart_tx_drops;
    uint32_t sle_rx_last_frame_len;
    uint64_t sle_rx_first_us;
    uint64_t sle_rx_last_us;
} bin_stream_host_stats_t;

static uint8_t g_uart_drv_rx_buf[BIN_UART_DRIVER_RX_SIZE];
static uint8_t g_rx_ring[BIN_RX_RING_SIZE] __attribute__((aligned(64)));
static volatile uint32_t g_rx_head;
static volatile uint32_t g_rx_tail;
static volatile bool g_rx_sem_signaled;

#if defined(CONFIG_UART_SUPPORT_DMA)
typedef struct {
    uint32_t src_addr;
    uint32_t dst_addr;
    uint32_t next;
    dma_ctrl_data_t ctrl;
} bin_rx_dma_lli_t;

_Static_assert(sizeof(bin_rx_dma_lli_t) == 16U, "DMAC V151 LLI node must be 16 bytes");
_Static_assert(BIN_RX_DMA_NODE_BYTES < 4096U, "DMAC V151 transfer size must be < 4096");

static bin_rx_dma_lli_t g_uart_rx_lli[BIN_RX_DMA_NODES] __attribute__((aligned(64)));
static volatile bool g_uart_rx_dma_active;
static uint8_t g_uart_rx_dma_ch = (uint8_t)DMA_CHANNEL_NONE;
#endif
static timer_handle_t g_bin_rx_poll_timer;
static bool g_bin_rx_poll_timer_ready;
static volatile bool g_bin_rx_poll_timer_armed;

static bin_tx_slot_t g_tx_ring[BIN_TX_RING_SLOTS];
static volatile uint32_t g_tx_head;
static volatile uint32_t g_tx_tail;
static bin_stream_slot_t g_stream_tx_ring[BIN_STREAM_RING_SLOTS];
static volatile uint32_t g_stream_ring_head;
static volatile uint32_t g_stream_ring_tail;
static volatile bool g_stream_host_sink_only;
static bin_stream_host_stats_t g_host_stream_stats;
static volatile bool g_tx_busy;
static volatile bool g_uart_tx_dma_active;
static bool g_uart_dma_inited;
static volatile bool g_tx_ready_signaled;
static volatile bool g_tx_space_waiter;
static volatile bool g_stream_space_waiter;
static volatile bool g_stream_tx_in_flight;
static volatile bool g_stream_tx_paused;
static volatile uint32_t g_uart_tx_waiting;
static volatile uint32_t g_uart_tx_completed;
static uint32_t g_uart_tx_cookie;
#if defined(CONFIG_UART_SUPPORT_DMA)
static e528h_uart_tx_tracker_t g_uart_tx_dma_tracker;
static osal_semaphore g_uart_tx_dma_sem;
static bool g_uart_tx_dma_sem_ready;
#endif

static osal_semaphore g_bin_sem;
static bool g_bin_sem_ready;
static osal_semaphore g_bin_tx_wake_sem;
static bool g_bin_tx_wake_ready;
static osal_semaphore g_tx_ready_sem;
static bool g_tx_ready_sem_ready;
static osal_semaphore g_tx_space_sem;
static bool g_tx_space_sem_ready;
static osal_semaphore g_stream_space_sem;
static bool g_stream_space_sem_ready;
static osal_semaphore g_uart_tx_done_sem;
static bool g_uart_tx_done_sem_ready;
static osal_mutex g_bin_tx_mutex;
static bool g_bin_tx_mutex_ready;
static osal_mutex g_bin_state_mutex;
static bool g_bin_state_mutex_ready;

static volatile bool g_bin_active;
static volatile uint32_t g_bin_baudrate = 115200U;
static volatile uint32_t g_pending_enter_baud;
static volatile uint32_t g_wired_generation;
static volatile uint64_t g_bin_last_valid_rx_us;
static volatile uint32_t g_bin_rx_error_streak;
static volatile bool g_bin_wired_used;
static bool g_bin_wired_session_paused;
static uint8_t g_session_nonce[BIN_SESSION_NONCE_SIZE];
static bool g_session_nonce_valid;
static volatile bool g_sle_session_used;
static volatile uint16_t g_sle_stream_session_id;
static volatile uint64_t g_sle_stream_keepalive_us;
static volatile uint64_t g_sle_stream_pending_keepalive_us;
static uint32_t g_sle_dap_sequence;
static uint16_t g_sle_ctrl_sequence;
static unsigned long g_wired_commands;
static volatile uint32_t g_wired_pending;
static volatile bool g_wired_retiring;
static bool g_bin_ready;

static uint8_t g_rx_hdr[6];
static uint8_t g_rx_body[DAP_PACKET_SIZE + BIN_CRC_SIZE];
static uint8_t g_resync_buf[DAP_PACKET_SIZE + BIN_CRC_SIZE];
static uint16_t g_resync_pos;
static uint16_t g_resync_len;
static uint8_t g_wired_rsp[DAP_PACKET_SIZE];
static uint8_t g_wired_dap_rsp[DAP_PACKET_SIZE];
static uint8_t g_cached_rsp_copy[DAP_PACKET_SIZE];
static uint8_t g_async_rsp[DAP_PACKET_SIZE];
static uint8_t g_sle_stream_req_copy[DAP_PACKET_SIZE];
static bin_wired_request_t g_wired_rx_req;
static bin_wired_request_t g_wired_tx_req;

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

__attribute__((section(".patch.text.on.itcm")))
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

static void put_u64_le(uint8_t *dst, uint64_t value)
{
    put_u32_le(dst, (uint32_t)(value & 0xFFFFFFFFULL));
    put_u32_le(dst + 4U, (uint32_t)(value >> 32U));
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

static void store_reply_cache_locked(uint8_t type, uint16_t seq, uint8_t status, const uint8_t *data, uint16_t len)
{
    if (len > DAP_PACKET_SIZE) {
        return;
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
}

static void store_reply_cache(uint8_t type, uint16_t seq, uint8_t status, const uint8_t *data, uint16_t len)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    store_reply_cache_locked(type, seq, status, data, len);
    osal_mutex_unlock(&g_bin_state_mutex);
}

static void expire_sle_requests_locked(uint64_t now)
{
    for (uint8_t i = 0U; i < BIN_INFLIGHT_SLOTS; i++) {
        if (g_inflight[i].active && now - g_inflight[i].sent_us > BIN_INFLIGHT_EXPIRE_US) {
            g_inflight[i].active = false;
        }
    }
}

static bool is_inflight(uint8_t type, uint16_t seq)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    expire_sle_requests_locked(uapi_tcxo_get_us());
    bool active = false;
    for (uint8_t i = 0U; i < BIN_INFLIGHT_SLOTS; i++) {
        if (g_inflight[i].active && g_inflight[i].type == type && g_inflight[i].seq == seq) {
            active = true;
            break;
        }
    }
    osal_mutex_unlock(&g_bin_state_mutex);
    return active;
}

static bool has_active_inflight(void)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    expire_sle_requests_locked(uapi_tcxo_get_us());
    bool active = false;
    for (uint8_t i = 0U; i < BIN_INFLIGHT_SLOTS; i++) {
        if (g_inflight[i].active) {
            active = true;
            break;
        }
    }
    osal_mutex_unlock(&g_bin_state_mutex);
    return active;
}

static uint32_t next_sle_dap_tag(bool native)
{
    uint32_t kind = native ? SLE_TAG_NATIVE_DAP : SLE_TAG_BINARY_DAP;
    return kind | (++g_sle_dap_sequence & SLE_TAG_DAP_SEQUENCE_MASK);
}

static bool mark_inflight(uint8_t type, uint16_t seq, uint32_t tag, uint8_t subcmd)
{
    uint64_t now = uapi_tcxo_get_us();
    (void)osal_mutex_lock(&g_bin_state_mutex);
    expire_sle_requests_locked(now);
    bool added = false;
    for (uint8_t i = 0U; i < BIN_INFLIGHT_SLOTS; i++) {
        if (!g_inflight[i].active) {
            g_inflight[i] = (bin_inflight_entry_t) {
                .active = true, .type = type, .subcmd = subcmd, .seq = seq, .tag = tag, .sent_us = now,
                .link_generation = e528h_dap_sle_link_generation(),
            };
            added = true;
            break;
        }
    }
    osal_mutex_unlock(&g_bin_state_mutex);
    return added;
}

static bin_inflight_entry_t *find_sle_request_locked(uint32_t tag)
{
    for (uint8_t i = 0U; i < BIN_INFLIGHT_SLOTS; i++) {
        if (g_inflight[i].active && g_inflight[i].tag == tag) {
            return &g_inflight[i];
        }
    }
    return NULL;
}

static void clear_inflight(uint32_t tag)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    bin_inflight_entry_t *op = find_sle_request_locked(tag);
    if (op != NULL) {
        op->active = false;
    }
    osal_mutex_unlock(&g_bin_state_mutex);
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
        if (st->connecting) {
            return 6U; /* CONNECTING */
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

    uint8_t flags = (1U << 6U); /* bit6=pipelined, bit7=autonomous streaming supported */
    if (e528h_dap_stream_is_ready()) {
        flags |= (1U << 7U);
    }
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
    if (st.peer_pinned) {
        (void)memcpy(out + 29, st.pinned_addr, 6U);
    } else {
        (void)memset(out + 29, 0, 6U);
    }
    e528h_stream_sink_t owner = e528h_dap_port_owner();
    uint8_t owner_code = 0U;
    if (owner == E528H_STREAM_SINK_UART) {
        owner_code = 1U;
    } else if (owner == E528H_STREAM_SINK_SLE) {
        owner_code = 2U;
    } else if (owner == E528H_STREAM_SINK_WIFI) {
        owner_code = 3U;
    }
    out[35] = E528H_FW_VERSION_MAJOR;
    out[36] = E528H_FW_VERSION_MINOR;
    out[37] = E528H_FW_VERSION_PATCH;
    out[38] = E528H_STREAM_MAX_VARS;
    out[39] = owner_code;
    out[40] = (uint8_t)st.link_rssi;
    put_u16_le(out + 41, (uint16_t)E528H_FW_FEATURES);
    uint8_t wifi_state = (uint8_t)E528H_WIFI_STATE_UNAVAILABLE;
    int8_t wifi_rssi = 0;
    e528h_dap_wifi_get_summary(&wifi_state, &wifi_rssi);
    out[43] = wifi_state;
    out[44] = (uint8_t)wifi_rssi;
    (void)memset(out + 45, 0, BIN_STATUS_GIT_SHA_SIZE);
    size_t sha_len = strlen(E528H_FW_GIT_SHA);
    if (sha_len > BIN_STATUS_GIT_SHA_SIZE) {
        sha_len = BIN_STATUS_GIT_SHA_SIZE;
    }
    if (sha_len > 0U) {
        (void)memcpy(out + 45, E528H_FW_GIT_SHA, sha_len);
    }
    return BIN_STATUS_PAYLOAD_SIZE;
}

static void wake_stream_space_waiter(void)
{
    unsigned int irq = osal_irq_lock();
    bool need_up = g_stream_space_waiter;
    if (need_up) {
        g_stream_space_waiter = false;
    }
    osal_irq_restore(irq);
    if (need_up && g_stream_space_sem_ready) {
        osal_sem_up(&g_stream_space_sem);
    }
}

static uint16_t build_host_stream_stats_payload(uint8_t out[BIN_HOST_STATS_PAYLOAD_SIZE])
{
    bin_stream_host_stats_t snap;
    uint32_t ring_used;
    bool sink_only;
    unsigned int irq = osal_irq_lock();
    snap = g_host_stream_stats;
    ring_used = g_stream_ring_head - g_stream_ring_tail;
    sink_only = g_stream_host_sink_only;
    osal_irq_restore(irq);

    (void)memset(out, 0, BIN_HOST_STATS_PAYLOAD_SIZE);
    out[0] = sink_only ? 1U : 0U;
    out[1] = (uint8_t)(ring_used > 255U ? 255U : ring_used);
    put_u16_le(out + 2U, snap.session_id);
    put_u32_le(out + 4U, snap.sle_rx_frames);
    put_u32_le(out + 8U, snap.sle_rx_bytes);
    put_u32_le(out + 12U, snap.sle_rx_seq_gaps);
    put_u32_le(out + 16U, snap.uart_tx_frames);
    put_u32_le(out + 20U, snap.uart_tx_drops);
    put_u32_le(out + 24U, snap.sle_rx_last_frame_len);
    put_u32_le(out + 28U, 0U);
    put_u64_le(out + 32U, snap.sle_rx_first_us);
    put_u64_le(out + 40U, snap.sle_rx_last_us);
    return BIN_HOST_STATS_PAYLOAD_SIZE;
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
    uint32_t cookie = (uint32_t)(uintptr_t)params;
    if (cookie != 0U) {
        g_uart_tx_completed = cookie;
        uint32_t waiting = g_uart_tx_waiting;
        if (waiting != 0U && (int32_t)(cookie - waiting) >= 0) {
            osal_sem_up(&g_uart_tx_done_sem);
        }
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

__attribute__((section(".patch.text.on.sram")))
static uint32_t frame_stream_slot_inplace(bin_stream_slot_t *s)
{
    uint16_t slen = s->len;
    s->raw[0] = BIN_MAGIC_0;
    s->raw[1] = BIN_MAGIC_1;
    s->raw[2] = BIN_CMD_STREAM_DATA;
    s->raw[3] = BIN_STATUS_OK;
    put_u16_le(s->raw + 4U, s->seq);
    put_u16_le(s->raw + 6U, slen);
    uint16_t crc = crc16_ccitt_update(0xFFFFU, s->raw + 2U, 6U + (size_t)slen);
    put_u16_le(s->raw + BIN_HEADER_SIZE + slen, crc);
    return BIN_HEADER_SIZE + (uint32_t)slen + BIN_CRC_SIZE;
}

#if defined(CONFIG_UART_SUPPORT_DMA)
static void uart0_tx_dma_cb(uint8_t intr, uint8_t channel, uintptr_t arg)
{
    (void)channel;
    unsigned int irq = osal_irq_lock();
    bool matched = e528h_uart_tx_tracker_complete(&g_uart_tx_dma_tracker, (uint32_t)arg, intr == 0U);
    osal_irq_restore(irq);
    if (matched && g_uart_tx_dma_sem_ready) {
        osal_sem_up(&g_uart_tx_dma_sem);
    }
}

static bool uart0_send_frame_dma(const uint8_t *data, uint32_t len)
{
    uint32_t uart_data_addr = 0U;
    if (!g_uart_tx_dma_sem_ready || len > 4095U ||
        hal_uart_ctrl(UART_BUS_0, UART_CTRL_GET_DMA_DATA_ADDR, (uintptr_t)&uart_data_addr) != ERRCODE_SUCC ||
        uart_data_addr == 0U) {
        return false;
    }

    uint32_t tx_lock = uart_porting_lock(UART_BUS_0);
    while (osal_sem_down_timeout(&g_uart_tx_dma_sem, 0U) == OSAL_SUCCESS) {
    }
    dma_ch_user_peripheral_config_t user_cfg = {
        .src = (uint32_t)(uintptr_t)data,
        .dest = uart_data_addr,
        .transfer_num = (uint16_t)len,
        .src_handshaking = 0U,
        .dest_handshaking = HAL_DMA_HANDSHAKING_UART_L_TX,
        .trans_type = HAL_DMA_TRANS_MEMORY_TO_PERIPHERAL_DMA,
        .trans_dir = HAL_DMA_TRANSFER_DIR_MEM_TO_PERIPHERAL,
        .priority = HAL_DMA_CH_PRIORITY_0,
        .src_width = HAL_DMA_TRANSFER_WIDTH_8,
        .dest_width = HAL_DMA_TRANSFER_WIDTH_8,
        .burst_length = HAL_DMA_BURST_TRANSACTION_LENGTH_1,
        .src_increment = HAL_DMA_ADDRESS_INC_INCREMENT,
        .dest_increment = HAL_DMA_ADDRESS_INC_NO_CHANGE,
        .protection = 1U,
    };
#if defined(CONFIG_SUPPORT_DATA_CACHE)
    osal_dcache_region_clean((void *)data, len);
#endif
    unsigned int irq = osal_irq_lock();
    uint32_t cookie = e528h_uart_tx_tracker_begin(&g_uart_tx_dma_tracker, (uint8_t)DMA_CHANNEL_NONE);
    osal_irq_restore(irq);

    uint8_t dma_ch = (uint8_t)DMA_CHANNEL_NONE;
    if (uapi_dma_configure_peripheral_transfer_single(&user_cfg, &dma_ch, uart0_tx_dma_cb, (uintptr_t)cookie) !=
        ERRCODE_SUCC) {
        irq = osal_irq_lock();
        (void)e528h_uart_tx_tracker_abort(&g_uart_tx_dma_tracker, cookie, NULL);
        e528h_uart_tx_tracker_mark_hw_stopped(&g_uart_tx_dma_tracker);
        osal_irq_restore(irq);
        uart_porting_unlock(UART_BUS_0, tx_lock);
        return false;
    }

    irq = osal_irq_lock();
    g_uart_tx_dma_tracker.dma_channel = dma_ch;
    osal_irq_restore(irq);

    if (uapi_dma_start_transfer(dma_ch) != ERRCODE_SUCC) {
        (void)uapi_dma_end_transfer(dma_ch);
        irq = osal_irq_lock();
        (void)e528h_uart_tx_tracker_abort(&g_uart_tx_dma_tracker, cookie, NULL);
        e528h_uart_tx_tracker_mark_hw_stopped(&g_uart_tx_dma_tracker);
        osal_irq_restore(irq);
        uart_porting_unlock(UART_BUS_0, tx_lock);
        return false;
    }

    (void)osal_sem_down_timeout(&g_uart_tx_dma_sem, BIN_UART_TX_DONE_TIMEOUT_MS);

    bool ok = false;
    uint8_t abort_ch = (uint8_t)DMA_CHANNEL_NONE;
    irq = osal_irq_lock();
    bool done = e528h_uart_tx_tracker_is_done(&g_uart_tx_dma_tracker, cookie, &ok);
    bool need_abort = !done && e528h_uart_tx_tracker_abort(&g_uart_tx_dma_tracker, cookie, &abort_ch);
    osal_irq_restore(irq);

    if (need_abort) {
        /* Stop DMA hardware before reusing the TX slot or falling back to polled UART TX. */
        if (abort_ch < B_DMA_CHANNEL_MAX_NUM) {
            (void)uapi_dma_end_transfer(abort_ch);
        }
        wait_uart0_tx_idle(20U);
        irq = osal_irq_lock();
        e528h_uart_tx_tracker_mark_hw_stopped(&g_uart_tx_dma_tracker);
        osal_irq_restore(irq);
    }

    uart_porting_unlock(UART_BUS_0, tx_lock);
    return done && ok;
}
#endif

static bool uart0_send_frame_async(const uint8_t *data, uint32_t len)
{
    if (data == NULL || len == 0U) {
        return false;
    }
#if defined(CONFIG_UART_SUPPORT_DMA)
    if (g_uart_tx_dma_active) {
        if (uart0_send_frame_dma(data, len)) {
            return true;
        }
        return uapi_uart_write(UART_BUS_0, data, len, 0) == (int32_t)len;
    }
#endif
    if (g_uart_tx_done_sem_ready) {
        /* Hold UART0 TX mutex across the whole binary frame so SDK debug prints cannot interleave mid-frame. */
        uint32_t tx_lock = uart_porting_lock(UART_BUS_0);
        if (++g_uart_tx_cookie == 0U) {
            ++g_uart_tx_cookie;
        }
        uint32_t cookie = g_uart_tx_cookie;
        g_uart_tx_waiting = cookie;
        errcode_t ret = uapi_uart_write_int(UART_BUS_0, data, len, (void *)(uintptr_t)cookie, uart0_tx_done_cb);
        if (ret == ERRCODE_SUCC) {
            /* The driver owns this buffer until its callback, including after a timed-out wait. */
            uint8_t timeouts = 0U;
            while ((int32_t)(g_uart_tx_completed - cookie) < 0) {
                if (osal_sem_down_timeout(&g_uart_tx_done_sem, BIN_UART_TX_DONE_TIMEOUT_MS) == OSAL_ETIME &&
                    (int32_t)(g_uart_tx_completed - cookie) < 0) {
                    if (++timeouts >= BIN_UART_TX_MAX_TIMEOUTS && !uapi_uart_has_pending_transmissions(UART_BUS_0)) {
                        break;
                    }
                }
            }
            bool ok = ((int32_t)(g_uart_tx_completed - cookie) >= 0);
            g_uart_tx_waiting = 0U;
            uart_porting_unlock(UART_BUS_0, tx_lock);
            return ok;
        }
        g_uart_tx_waiting = 0U;
        uart_porting_unlock(UART_BUS_0, tx_lock);
    }
    return uapi_uart_write(UART_BUS_0, data, len, 0) == (int32_t)len;
}

#if !defined(CONFIG_UART_SUPPORT_DMA)
/* Pipelined 2-fragment stream TX over uapi_uart_write_int eliminates inter-frame UART gaps. */
static void uart0_drain_stream_pipelined_int(void)
{
    if (!g_uart_tx_done_sem_ready) {
        return;
    }
    uint32_t tx_lock = uart_porting_lock(UART_BUS_0);
    uint32_t inflight_cookies[2] = {0U, 0U};
    uint8_t inflight_cnt = 0U;

    for (;;) {
        /* Top up to 2 queued fragments while no higher-priority reply is pending. */
        while (inflight_cnt < 2U && g_bin_active && !g_stream_tx_paused && g_tx_tail == g_tx_head) {
            uint32_t next_idx = g_stream_ring_tail + inflight_cnt;
            if (next_idx == g_stream_ring_head) {
                break;
            }
            bin_stream_slot_t *s = &g_stream_tx_ring[next_idx & BIN_STREAM_RING_MASK];
            if (s->len == 0U || s->len > E528H_STREAM_MAX_PAYLOAD) {
                if (inflight_cnt == 0U) {
                    __asm__ volatile("" ::: "memory");
                    g_stream_ring_tail = g_stream_ring_tail + 1U;
                    wake_stream_space_waiter();
                    continue;
                }
                break;
            }
            uint32_t wire_len = frame_stream_slot_inplace(s);
            if (++g_uart_tx_cookie == 0U) {
                ++g_uart_tx_cookie;
            }
            uint32_t cookie = g_uart_tx_cookie;
            if (inflight_cnt == 0U) {
                g_uart_tx_waiting = cookie;
            }
            if (uapi_uart_write_int(UART_BUS_0, s->raw, wire_len, (void *)(uintptr_t)cookie,
                                    uart0_tx_done_cb) != ERRCODE_SUCC) {
                if (inflight_cnt == 0U) {
                    g_uart_tx_waiting = 0U;
                    bool sent = (uapi_uart_write(UART_BUS_0, s->raw, wire_len, 0) == (int32_t)wire_len);
                    unsigned int irq = osal_irq_lock();
                    if (sent) {
                        g_host_stream_stats.uart_tx_frames++;
                    } else {
                        g_host_stream_stats.uart_tx_drops++;
                    }
                    osal_irq_restore(irq);
                    __asm__ volatile("" ::: "memory");
                    g_stream_ring_tail = g_stream_ring_tail + 1U;
                    wake_stream_space_waiter();
                }
                break;
            }
            inflight_cookies[inflight_cnt++] = cookie;
        }

        if (inflight_cnt == 0U) {
            break;
        }

        uint32_t wait_cookie = inflight_cookies[0];
        uint8_t timeouts = 0U;
        while ((int32_t)(g_uart_tx_completed - wait_cookie) < 0) {
            if (osal_sem_down_timeout(&g_uart_tx_done_sem, BIN_UART_TX_DONE_TIMEOUT_MS) == OSAL_ETIME &&
                (int32_t)(g_uart_tx_completed - wait_cookie) < 0) {
                if (++timeouts >= BIN_UART_TX_MAX_TIMEOUTS && !uapi_uart_has_pending_transmissions(UART_BUS_0)) {
                    break;
                }
            }
        }
        bool ok = ((int32_t)(g_uart_tx_completed - wait_cookie) >= 0);
        unsigned int irq = osal_irq_lock();
        if (ok) {
            g_host_stream_stats.uart_tx_frames++;
        } else {
            g_host_stream_stats.uart_tx_drops++;
        }
        if (inflight_cnt == 2U) {
            inflight_cookies[0] = inflight_cookies[1];
            inflight_cnt = 1U;
            g_uart_tx_waiting = inflight_cookies[0];
        } else {
            inflight_cnt = 0U;
            g_uart_tx_waiting = 0U;
        }
        osal_irq_restore(irq);
        __asm__ volatile("" ::: "memory");
        g_stream_ring_tail = g_stream_ring_tail + 1U;
        wake_stream_space_waiter();
    }

    g_uart_tx_waiting = 0U;
    uart_porting_unlock(UART_BUS_0, tx_lock);
}
#endif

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
        for (;;) {
            unsigned int irq = osal_irq_lock();
            if (!g_bin_active || (g_tx_tail == g_tx_head && g_stream_ring_tail == g_stream_ring_head)) {
                osal_irq_restore(irq);
                break;
            }
            g_tx_busy = true;
            if (g_tx_tail != g_tx_head) {
                osal_irq_restore(irq);
                bin_tx_slot_t *slot = &g_tx_ring[g_tx_tail & BIN_TX_RING_MASK];
                (void)uart0_send_frame_async(slot->data, slot->len);
                __asm__ volatile("" ::: "memory");
                g_tx_tail = g_tx_tail + 1U;
                g_tx_busy = false;
                if (g_tx_space_waiter && g_tx_space_sem_ready) {
                    g_tx_space_waiter = false;
                    osal_sem_up(&g_tx_space_sem);
                }
            } else if (g_stream_tx_paused) {
                g_stream_ring_tail = g_stream_ring_head;
                g_tx_busy = false;
                osal_irq_restore(irq);
                wake_stream_space_waiter();
            } else {
                g_stream_tx_in_flight = true;
                osal_irq_restore(irq);
#if !defined(CONFIG_UART_SUPPORT_DMA)
                if (g_uart_tx_done_sem_ready) {
                    uart0_drain_stream_pipelined_int();
                } else
#endif
                {
                    bin_stream_slot_t *s = &g_stream_tx_ring[g_stream_ring_tail & BIN_STREAM_RING_MASK];
                    if (s->len > 0U && s->len <= E528H_STREAM_MAX_PAYLOAD) {
                        uint32_t wire_len = frame_stream_slot_inplace(s);
                        bool sent = uart0_send_frame_async(s->raw, wire_len);
                        irq = osal_irq_lock();
                        if (sent) {
                            g_host_stream_stats.uart_tx_frames++;
                        } else {
                            g_host_stream_stats.uart_tx_drops++;
                        }
                        osal_irq_restore(irq);
                    }
                    __asm__ volatile("" ::: "memory");
                    g_stream_ring_tail = g_stream_ring_tail + 1U;
                    wake_stream_space_waiter();
                }
                g_stream_tx_in_flight = false;
                g_tx_busy = false;
            }
        }
        unsigned int irq = osal_irq_lock();
        if (g_bin_active && (g_tx_tail != g_tx_head || g_stream_ring_tail != g_stream_ring_head)) {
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

static bool queue_stream_batch_locked(uint16_t seq, const uint8_t *payload, uint16_t len)
{
    uint32_t head = g_stream_ring_head;
    if ((head - g_stream_ring_tail) >= BIN_STREAM_RING_SLOTS) {
        return false;
    }
    bin_stream_slot_t *slot = &g_stream_tx_ring[head & BIN_STREAM_RING_MASK];
    slot->seq = seq;
    slot->len = len;
    (void)memcpy(slot->raw + BIN_HEADER_SIZE, payload, len);
    __asm__ volatile("" ::: "memory");
    g_stream_ring_head = head + 1U;
    return true;
}

bool e528h_dap_bin_push_stream_data(uint16_t seq, const uint8_t *payload, uint16_t len)
{
    if (payload == NULL || len < 4U || len > E528H_STREAM_MAX_PAYLOAD) {
        return false;
    }
    uint64_t now = uapi_tcxo_get_us();
    uint16_t sid = get_u16_le(payload + 2U);
    unsigned int irq = osal_irq_lock();
    if (!g_bin_active || sid == 0U || sid != g_sle_stream_session_id) {
        osal_irq_restore(irq);
        return false;
    }
    if (g_host_stream_stats.sle_rx_frames == 0U) {
        g_host_stream_stats.sle_rx_first_us = now;
    }
    g_host_stream_stats.sle_rx_last_us = now;
    g_host_stream_stats.sle_rx_frames++;
    g_host_stream_stats.sle_rx_bytes += len;
    g_host_stream_stats.sle_rx_last_frame_len = len;
    if (g_host_stream_stats.seq_armed) {
        uint16_t gap = (uint16_t)(seq - g_host_stream_stats.expected_seq);
        g_host_stream_stats.sle_rx_seq_gaps += gap;
    }
    g_host_stream_stats.seq_armed = true;
    g_host_stream_stats.expected_seq = (uint16_t)(seq + 1U);
    bool sink_only = g_stream_host_sink_only;
    bool queued = !sink_only && !g_stream_tx_paused && queue_stream_batch_locked(seq, payload, len);
    if (!sink_only && !queued) {
        g_host_stream_stats.uart_tx_drops++;
    }
    osal_irq_restore(irq);
    if (queued) {
        signal_tx_ready();
    }
    return sink_only || queued;
}

bool e528h_dap_bin_send_stream(uint16_t seq, const uint8_t *payload, uint16_t len, const volatile bool *abort_flag)
{
    if (payload == NULL || len < 4U || len > E528H_STREAM_MAX_PAYLOAD) {
        return false;
    }
    uint64_t deadline = uapi_tcxo_get_us() + 80000ULL;
    for (;;) {
        unsigned int irq = osal_irq_lock();
        if (!g_bin_active || g_stream_tx_paused || (abort_flag != NULL && *abort_flag)) {
            osal_irq_restore(irq);
            return false;
        }
        if (queue_stream_batch_locked(seq, payload, len)) {
            if (g_host_stream_stats.session_id == 0U) {
                g_host_stream_stats.session_id = get_u16_le(payload + 2U);
            }
            osal_irq_restore(irq);
            signal_tx_ready();
            return true;
        }
        g_stream_space_waiter = true;
        osal_irq_restore(irq);

        if (uapi_tcxo_get_us() >= deadline) {
            irq = osal_irq_lock();
            g_stream_space_waiter = false;
            g_host_stream_stats.uart_tx_drops++;
            osal_irq_restore(irq);
            return false;
        }
        if (g_stream_space_sem_ready) {
            (void)osal_sem_down_timeout(&g_stream_space_sem, 5U);
        } else {
            osal_msleep(1U);
        }
    }
}

void e528h_dap_bin_reset_stream_tx(void)
{
    unsigned int irq = osal_irq_lock();
    (void)memset(&g_host_stream_stats, 0, sizeof(g_host_stream_stats));
    g_stream_tx_paused = false;
    osal_irq_restore(irq);
}

void e528h_dap_bin_abort_stream_tx(void)
{
    unsigned int irq = osal_irq_lock();
    g_stream_tx_paused = true;
    osal_irq_restore(irq);
    wake_stream_space_waiter();
    signal_tx_ready();
}

bool e528h_dap_bin_stream_tx_idle(void)
{
    unsigned int irq = osal_irq_lock();
    bool idle = g_stream_ring_tail == g_stream_ring_head && !g_stream_tx_in_flight;
    osal_irq_restore(irq);
    return idle;
}

bool e528h_dap_bin_stream_available(void)
{
    return g_sle_stream_session_id == 0U && e528h_dap_bin_stream_tx_idle();
}

static void bin_rx_poll_timer_cb(uintptr_t data)
{
    (void)data;
    unsigned int irq = osal_irq_lock();
    g_bin_rx_poll_timer_armed = false;
    bool need_up = !g_rx_sem_signaled;
    if (need_up) {
        g_rx_sem_signaled = true;
    }
    osal_irq_restore(irq);
    if (need_up && g_bin_sem_ready) {
        osal_sem_up(&g_bin_sem);
    }
}

#if defined(CONFIG_UART_SUPPORT_DMA)
static void bin_rx_dma_inv_range(uint32_t start, uint32_t end)
{
#if defined(CONFIG_SUPPORT_DATA_CACHE)
    if (start == end) {
        return;
    }
    if (end > start) {
        uint32_t a = start & ~63U;
        uint32_t b = (end + 63U) & ~63U;
        if (b > BIN_RX_RING_SIZE) {
            b = BIN_RX_RING_SIZE;
        }
        osal_dcache_region_inv(g_rx_ring + a, b - a);
    } else {
        uint32_t a = start & ~63U;
        osal_dcache_region_inv(g_rx_ring + a, BIN_RX_RING_SIZE - a);
        if (end > 0U) {
            uint32_t b = (end + 63U) & ~63U;
            if (b > BIN_RX_RING_SIZE) {
                b = BIN_RX_RING_SIZE;
            }
            osal_dcache_region_inv(g_rx_ring, b);
        }
    }
#else
    (void)start;
    (void)end;
#endif
}

static void bin_rx_dma_sync_head(void)
{
    if (!g_uart_rx_dma_active || g_uart_rx_dma_ch >= B_DMA_CHANNEL_MAX_NUM) {
        return;
    }
    dma_v151_regs_t *dma_regs = (dma_v151_regs_t *)(uintptr_t)g_dma_base_addr;
    uint32_t dest = dma_regs->ch_config[g_uart_rx_dma_ch].dest;
    uint32_t base = (uint32_t)(uintptr_t)g_rx_ring;
    uint32_t old_head = g_rx_head;
    uint32_t new_head = e528h_uart_rx_dma_calc_head(dest, base, BIN_RX_RING_SIZE, old_head);
    if (new_head != old_head) {
        bin_rx_dma_inv_range(old_head, new_head);
        __asm__ volatile("" ::: "memory");
        g_rx_head = new_head;
    }
}

static void bin_uart_frame_err_cb(uint32_t *buffer, uint32_t length)
{
    (void)buffer;
    (void)length;
    g_bin_rx_error_streak = g_bin_rx_error_streak + 1U;
    if (!g_rx_sem_signaled && g_bin_sem_ready) {
        g_rx_sem_signaled = true;
        osal_sem_up(&g_bin_sem);
    }
}

static bool start_uart0_rx_dma(void)
{
    if (!g_uart_dma_inited || !g_bin_rx_poll_timer_ready) {
        return false;
    }
    uint32_t uart_data_addr = 0U;
    if (hal_uart_ctrl(UART_BUS_0, UART_CTRL_GET_DMA_DATA_ADDR, (uintptr_t)&uart_data_addr) != ERRCODE_SUCC ||
        uart_data_addr == 0U) {
        return false;
    }
    uint8_t ch = uapi_dma_get_lli_channel(HAL_DMA_BURST_TRANSACTION_LENGTH_1, HAL_DMA_HANDSHAKING_UART_L_RX);
    if (ch >= B_DMA_CHANNEL_MAX_NUM) {
        return false;
    }
    dma_ch_user_peripheral_config_t user_cfg = {
        .src = uart_data_addr,
        .dest = (uint32_t)(uintptr_t)g_rx_ring,
        .transfer_num = BIN_RX_DMA_NODE_BYTES,
        .src_handshaking = HAL_DMA_HANDSHAKING_UART_L_RX,
        .dest_handshaking = 0U,
        .trans_type = HAL_DMA_TRANS_PERIPHERAL_TO_MEMORY_DMA,
        .trans_dir = HAL_DMA_TRANSFER_DIR_PERIPHERAL_TO_MEM,
        .priority = HAL_DMA_CH_PRIORITY_3,
        .src_width = HAL_DMA_TRANSFER_WIDTH_8,
        .dest_width = HAL_DMA_TRANSFER_WIDTH_8,
        .burst_length = HAL_DMA_BURST_TRANSACTION_LENGTH_1,
        .src_increment = HAL_DMA_ADDRESS_INC_NO_CHANGE,
        .dest_increment = HAL_DMA_ADDRESS_INC_INCREMENT,
        .protection = 1U,
    };
    if (uapi_dma_configure_peripheral_transfer_lli(ch, &user_cfg, NULL) != ERRCODE_SUCC) {
        (void)uapi_dma_end_transfer(ch);
        return false;
    }

    dma_ctrl_data_t ctrl;
    ctrl.d32 = 0U;
    ctrl.b.transfersize = BIN_RX_DMA_NODE_BYTES;
    ctrl.b.sbsize = HAL_DMA_BURST_TRANSACTION_LENGTH_1;
    ctrl.b.dbsize = HAL_DMA_BURST_TRANSACTION_LENGTH_1;
    ctrl.b.swsize = HAL_DMA_TRANSFER_WIDTH_8;
    ctrl.b.dwsize = HAL_DMA_TRANSFER_WIDTH_8;
    ctrl.b.src_ms_sel = HAL_DMA_MASTER_SELECT_0;
    ctrl.b.dest_ms_sel = HAL_DMA_MASTER_SELECT_0;
    ctrl.b.src_inc = 0U;
    ctrl.b.dest_inc = 1U;
    ctrl.b.protection = 1U;
    ctrl.b.tc_int_en = 0U; /* Circular ring: never fire TC ISR or release handshaking. */

    for (uint32_t i = 0U; i < BIN_RX_DMA_NODES; i++) {
        g_uart_rx_lli[i].src_addr = uart_data_addr;
        g_uart_rx_lli[i].dst_addr = (uint32_t)(uintptr_t)(g_rx_ring + i * BIN_RX_DMA_NODE_BYTES);
        g_uart_rx_lli[i].next = (uint32_t)(uintptr_t)&g_uart_rx_lli[(i + 1U) % BIN_RX_DMA_NODES];
        g_uart_rx_lli[i].ctrl = ctrl;
    }
#if defined(CONFIG_SUPPORT_DATA_CACHE)
    osal_dcache_region_clean(g_uart_rx_lli, sizeof(g_uart_rx_lli));
    osal_dcache_region_clean(g_rx_ring, sizeof(g_rx_ring));
    osal_dcache_region_inv(g_rx_ring, sizeof(g_rx_ring));
#endif

    dma_v151_regs_t *dma_regs = (dma_v151_regs_t *)(uintptr_t)g_dma_base_addr;
    dma_regs->ch_config[ch].src = g_uart_rx_lli[0].src_addr;
    dma_regs->ch_config[ch].dest = g_uart_rx_lli[0].dst_addr;
    dma_regs->ch_config[ch].ctrl = g_uart_rx_lli[0].ctrl;
    dma_regs->ch_config[ch].lli.d32 = g_uart_rx_lli[0].next;
    dma_cfg_data_t ch_cfg;
    ch_cfg.d32 = dma_regs->ch_config[ch].cfg.d32;
    ch_cfg.b.tc_int_mask = 0U;
    dma_regs->ch_config[ch].cfg = ch_cfg;

    if (uapi_dma_start_transfer(ch) != ERRCODE_SUCC) {
        (void)uapi_dma_end_transfer(ch);
        return false;
    }
    g_uart_rx_dma_ch = ch;
    g_uart_rx_dma_active = true;
    return true;
}

static void stop_uart0_rx_dma(void)
{
    if (g_bin_rx_poll_timer_ready) {
        (void)uapi_timer_stop(g_bin_rx_poll_timer);
        g_bin_rx_poll_timer_armed = false;
    }
    unsigned int irq = osal_irq_lock();
    bool active = g_uart_rx_dma_active;
    uint8_t ch = g_uart_rx_dma_ch;
    g_uart_rx_dma_active = false;
    g_uart_rx_dma_ch = (uint8_t)DMA_CHANNEL_NONE;
    osal_irq_restore(irq);
    if (active && ch < B_DMA_CHANNEL_MAX_NUM) {
        (void)uapi_dma_end_transfer(ch);
    }
}
#else
static inline void bin_rx_dma_sync_head(void)
{
}
#endif

bool e528h_dap_bin_rx_pending(void)
{
    bool dma_active = false;
    uint32_t dest = 0U;
#if defined(CONFIG_UART_SUPPORT_DMA)
    uint8_t ch = g_uart_rx_dma_ch;
    if (g_uart_rx_dma_active && ch < B_DMA_CHANNEL_MAX_NUM) {
        dma_v151_regs_t *dma_regs = (dma_v151_regs_t *)(uintptr_t)g_dma_base_addr;
        dest = dma_regs->ch_config[ch].dest;
        dma_active = true;
    }
#endif
    return e528h_uart_rx_has_pending_readonly(g_bin_active, dma_active, dest, (uint32_t)(uintptr_t)g_rx_ring,
                                              BIN_RX_RING_SIZE, g_rx_head, g_rx_tail, g_resync_pos, g_resync_len);
}

static bool drain_stream_tx(uint32_t timeout_us)
{
    uint64_t deadline = uapi_tcxo_get_us() + timeout_us;
    while (!e528h_dap_bin_stream_tx_idle() && uapi_tcxo_get_us() < deadline) {
        osal_msleep(1U);
    }
    return e528h_dap_bin_stream_tx_idle();
}

void e528h_dap_bin_sle_disconnected(void)
{
    unsigned int irq = osal_irq_lock();
    g_sle_stream_keepalive_us = 0ULL;
    g_sle_stream_pending_keepalive_us = 0ULL;
    if (g_sle_stream_session_id != 0U) {
        g_sle_stream_session_id = 0U;
        e528h_dap_bin_abort_stream_tx();
    }
    osal_irq_restore(irq);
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
    if (error) {
        g_bin_rx_error_streak = g_bin_rx_error_streak + 1U;
        if (!g_rx_sem_signaled && g_bin_sem_ready) {
            g_rx_sem_signaled = true;
            osal_sem_up(&g_bin_sem);
        }
        return;
    }
    if (buffer == NULL || length == 0U) {
        return;
    }
    const uint8_t *src = (const uint8_t *)buffer;
    uint32_t head = g_rx_head;
    uint32_t tail = g_rx_tail;
    uint32_t free_space = (tail - head - 1U) & BIN_RX_RING_MASK;
    uint32_t to_copy = ((uint32_t)length < free_space) ? (uint32_t)length : free_space;
    if (to_copy > 0U) {
        uint32_t first = BIN_RX_RING_SIZE - head;
        if (first > to_copy) {
            first = to_copy;
        }
        (void)memcpy(g_rx_ring + head, src, first);
        if (to_copy > first) {
            (void)memcpy(g_rx_ring, src + first, to_copy - first);
        }
        __asm__ volatile("" ::: "memory");
        g_rx_head = (head + to_copy) & BIN_RX_RING_MASK;
    }
    if (!g_rx_sem_signaled && g_bin_sem_ready) {
        g_rx_sem_signaled = true;
        osal_sem_up(&g_bin_sem);
    }
}

static void switch_uart0_to_binary(uint32_t baudrate)
{
    wait_uart0_tx_idle(50U);
    const e528h_dap_session_t at_session = { E528H_STREAM_SINK_UART, 0U };
    e528h_dap_release_session(at_session);
    g_wired_generation++;
    g_wired_retiring = false;
    g_session_nonce_valid = false;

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
    bool use_tx_dma = false;
    bool use_rx_dma = false;
#if defined(CONFIG_UART_SUPPORT_DMA)
    if (!g_uart_dma_inited) {
        if (uapi_dma_init() == ERRCODE_SUCC && uapi_dma_open() == ERRCODE_SUCC) {
            g_uart_dma_inited = true;
        }
    }
    use_tx_dma = g_uart_dma_inited;
    use_rx_dma = g_uart_dma_inited && g_bin_rx_poll_timer_ready;
#endif
    uart_extra_attr_t extra_attr = {
        .tx_dma_enable = use_tx_dma,
        .tx_int_threshold = use_tx_dma
                                ? UART_FIFO_INT_TX_LEVEL_1_2
                                : ((baudrate >= 1500000U) ? UART_FIFO_INT_TX_LEVEL_1_2 : UART_FIFO_INT_TX_LEVEL_1_4),
        .rx_dma_enable = use_rx_dma,
        .rx_int_threshold = UART_FIFO_INT_RX_LEVEL_1_CHARACTER,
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
    g_stream_ring_head = 0U;
    g_stream_ring_tail = 0U;
    g_sle_stream_session_id = 0U;
    g_sle_stream_keepalive_us = 0ULL;
    g_sle_stream_pending_keepalive_us = 0ULL;
    g_bin_last_valid_rx_us = uapi_tcxo_get_us();
    g_bin_rx_error_streak = 0U;
    g_bin_wired_used = false;
    g_stream_tx_paused = false;
    g_stream_host_sink_only = false;
    (void)memset(&g_host_stream_stats, 0, sizeof(g_host_stream_stats));
    g_tx_busy = false;
    g_tx_space_waiter = false;
    g_stream_space_waiter = false;
    g_stream_tx_in_flight = false;
    osal_irq_restore(irq);
    reset_pipeline_state();

    (void)uapi_uart_deinit(UART_BUS_0);
    if (uapi_uart_init(UART_BUS_0, &pins, &attr, &extra_attr, &buf_cfg) != ERRCODE_SUCC) {
        g_bin_active = false;
        g_uart_tx_dma_active = false;
        g_bin_baudrate = 115200U;
        e528h_dap_sle_set_async_mode(false);
        at_uart_init();
        return;
    }
    (void)osal_irq_set_priority(UART_0_IRQN, 5U);
#if defined(CONFIG_UART_SUPPORT_DMA)
    if (use_rx_dma && start_uart0_rx_dma()) {
        (void)uapi_uart_register_frame_error_callback(UART_BUS_0, bin_uart_frame_err_cb);
    } else {
        if (use_rx_dma) {
            extra_attr.rx_dma_enable = false;
            (void)uapi_uart_deinit(UART_BUS_0);
            if (uapi_uart_init(UART_BUS_0, &pins, &attr, &extra_attr, &buf_cfg) != ERRCODE_SUCC) {
                g_bin_active = false;
                g_uart_tx_dma_active = false;
                g_bin_baudrate = 115200U;
                e528h_dap_sle_set_async_mode(false);
                at_uart_init();
                return;
            }
            (void)osal_irq_set_priority(UART_0_IRQN, 5U);
        }
        (void)uapi_uart_register_rx_callback(
            UART_BUS_0,
            UART_RX_CONDITION_FULL_OR_SUFFICIENT_DATA_OR_IDLE,
            16U,
            bin_uart_rx_cb);
    }
#else
    (void)uapi_uart_register_rx_callback(
        UART_BUS_0,
        UART_RX_CONDITION_FULL_OR_SUFFICIENT_DATA_OR_IDLE,
        16U,
        bin_uart_rx_cb);
#endif
    g_bin_baudrate = baudrate;
    g_uart_tx_dma_active = use_tx_dma;
    g_bin_active = true;
    e528h_dap_sle_set_async_mode(true);
    if (g_bin_tx_wake_ready) {
        osal_sem_up(&g_bin_tx_wake_sem);
    }
    signal_tx_ready();
}

static void switch_uart0_to_at(void)
{
    /* Drain queued frames (including BIN_CMD_EXIT_BIN reply) before tearing down UART0. */
    uint64_t drain_deadline = uapi_tcxo_get_us() + BIN_TX_DRAIN_TIMEOUT_US;
    while ((g_tx_tail != g_tx_head || !e528h_dap_bin_stream_tx_idle()) && uapi_tcxo_get_us() < drain_deadline) {
        osal_msleep(1U);
    }
    if (g_bin_tx_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_tx_mutex);
    }
    unsigned int irq = osal_irq_lock();
    g_bin_active = false;
    osal_irq_restore(irq);
    /* Leave interrupts enabled until the UART task confirms its current buffer is free. */
    uint64_t busy_deadline = uapi_tcxo_get_us() + BIN_TX_BUSY_EXIT_TIMEOUT_US;
    while (g_tx_busy && uapi_tcxo_get_us() < busy_deadline) {
        osal_msleep(1U);
    }
    wait_uart0_tx_idle(50U);
#if defined(CONFIG_UART_SUPPORT_DMA)
    stop_uart0_rx_dma();
#endif
    g_bin_baudrate = 115200U;
    g_uart_tx_dma_active = false;
    g_bin_rx_error_streak = 0U;
    g_bin_wired_used = false;
    g_sle_stream_keepalive_us = 0ULL;
    g_sle_stream_pending_keepalive_us = 0ULL;
    g_tx_head = 0U;
    g_tx_tail = 0U;
    g_stream_ring_head = 0U;
    g_stream_ring_tail = 0U;
    if (g_bin_tx_mutex_ready) {
        osal_mutex_unlock(&g_bin_tx_mutex);
    }
    if (g_tx_space_waiter && g_tx_space_sem_ready) {
        g_tx_space_waiter = false;
        osal_sem_up(&g_tx_space_sem);
    }
    wake_stream_space_waiter();
    irq = osal_irq_lock();
    g_rx_head = 0U;
    g_rx_tail = 0U;
    osal_irq_restore(irq);
    reset_pipeline_state();
    at_uart_init();
}

static void wait_wired_commands(void)
{
    while (g_wired_pending != 0U) {
        osal_msleep(1U);
    }
}

static int bin_wired_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t size = sizeof(g_wired_rx_req);
        if (osal_msg_queue_read_copy(g_wired_commands, &g_wired_rx_req, &size, OSAL_WAIT_FOREVER) != OSAL_SUCCESS) {
            continue;
        }
        if (!g_wired_retiring) {
            const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, g_wired_generation };
            uint16_t len = e528h_dap_execute(g_wired_rx_req.packet, g_wired_rx_req.len, g_wired_dap_rsp, session,
                                             g_wired_rx_req.native);
            store_reply_cache(BIN_CMD_DAP_WIRED, g_wired_rx_req.seq, BIN_STATUS_OK, g_wired_dap_rsp, len);
            send_bin_frame(BIN_CMD_DAP_WIRED, BIN_STATUS_OK, g_wired_rx_req.seq, g_wired_dap_rsp, len);
        }
        unsigned int irq = osal_irq_lock();
        g_wired_pending--;
        osal_irq_restore(irq);
    }
    return 0;
}

static bool queue_wired_command(uint16_t seq, const uint8_t *payload, uint16_t len, bool native)
{
    g_wired_tx_req.seq = seq;
    g_wired_tx_req.len = len;
    g_wired_tx_req.native = native;
    (void)memcpy(g_wired_tx_req.packet, payload, len);
    unsigned int irq = osal_irq_lock();
    g_wired_pending++;
    osal_irq_restore(irq);
    if (osal_msg_queue_write_copy(g_wired_commands, &g_wired_tx_req, offsetof(bin_wired_request_t, packet) + len,
                                  0) == OSAL_SUCCESS) {
        return true;
    }
    irq = osal_irq_lock();
    g_wired_pending--;
    osal_irq_restore(irq);
    return false;
}

static bool retire_bin_session(void)
{
    const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, g_wired_generation };
    g_wired_retiring = true;
    e528h_dap_abort_transfer(session);
    wait_wired_commands();
    if (!e528h_dap_stream_force_stop(session)) {
        return false;
    }
    e528h_dap_release_session(session);
    if (g_bin_wired_session_paused) {
        g_bin_wired_session_paused = false;
        e528h_dap_sle_set_wired_session_busy(false);
    }

    bool sle_inflight = has_active_inflight();
    unsigned int irq = osal_irq_lock();
    bool sle_dirty = g_sle_session_used || g_sle_stream_session_id != 0U || sle_inflight;
    g_sle_stream_session_id = 0U;
    g_sle_stream_keepalive_us = 0ULL;
    g_sle_stream_pending_keepalive_us = 0ULL;
    g_bin_wired_used = false;
    g_stream_host_sink_only = false;
    g_sle_session_used = false;
    osal_irq_restore(irq);
    e528h_dap_bin_abort_stream_tx();
    e528h_dap_sle_set_stream_interval_boost(false);
    if (sle_dirty) {
        e528h_dap_sle_restart_host_link();
    }
    reset_pipeline_state();
    return drain_stream_tx(BIN_TX_DRAIN_TIMEOUT_US);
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
        (void)osal_mutex_lock(&g_bin_state_mutex);
        expire_sle_requests_locked(uapi_tcxo_get_us());
        bin_inflight_entry_t *op = find_sle_request_locked(seq32);
        if (g_bin_active && !g_wired_retiring && op != NULL &&
            op->link_generation == e528h_dap_sle_link_generation()) {
            bool control = op->type == BIN_CMD_STREAM_CTRL_SLE;
            if (control && (rsp_len < 2U || g_async_rsp[0] != op->subcmd)) {
                osal_mutex_unlock(&g_bin_state_mutex);
                continue;
            }
            if (control && g_async_rsp[1] == STREAM_STATUS_OK) {
                unsigned int irq = osal_irq_lock();
                if (g_async_rsp[0] == STREAM_SUBCMD_START && rsp_len >= 10U) {
                    g_sle_stream_session_id = get_u16_le(g_async_rsp + 8U);
                    g_host_stream_stats.session_id = g_sle_stream_session_id;
                    g_sle_stream_keepalive_us = g_sle_stream_pending_keepalive_us;
                } else if (g_async_rsp[0] == STREAM_SUBCMD_STOP) {
                    g_sle_stream_session_id = 0U;
                    g_sle_stream_keepalive_us = 0ULL;
                    g_sle_stream_pending_keepalive_us = 0ULL;
                }
                osal_irq_restore(irq);
                if (g_async_rsp[0] == STREAM_SUBCMD_START && rsp_len >= 10U) {
                    e528h_dap_led_note_stream(E528H_STREAM_SINK_SLE);
                    e528h_dap_sle_set_stream_interval_boost(true);
                } else if (g_async_rsp[0] == STREAM_SUBCMD_STOP) {
                    e528h_dap_led_clear_activity(E528H_STREAM_SINK_SLE);
                    e528h_dap_sle_set_stream_interval_boost(false);
                }
                if (g_async_rsp[0] == STREAM_SUBCMD_STOP && !drain_stream_tx(BIN_STREAM_DRAIN_TIMEOUT_US)) {
                    g_async_rsp[1] = STREAM_STATUS_STOP_TIMEOUT;
                }
            }
            store_reply_cache_locked(op->type, op->seq, BIN_STATUS_OK, g_async_rsp, rsp_len);
            send_bin_frame(op->type, BIN_STATUS_OK, op->seq, g_async_rsp, rsp_len);
            bool disconnected_dap = !control && op->subcmd == ID_DAP_Disconnect;
            op->active = false;
            if (disconnected_dap && g_sle_stream_session_id == 0U) {
                bool any_other = false;
                for (uint8_t i = 0U; i < BIN_INFLIGHT_SLOTS; i++) {
                    if (g_inflight[i].active) {
                        any_other = true;
                        break;
                    }
                }
                if (!any_other) {
                    g_sle_session_used = false;
                }
            }
        }
        osal_mutex_unlock(&g_bin_state_mutex);
    }
    return 0;
}

static void abort_bin_transfer(uint8_t route)
{
    if (route == BIN_CMD_DAP_WIRED) {
        const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, g_wired_generation };
        e528h_dap_abort_transfer(session);
    } else if (route == BIN_CMD_DAP_SLE) {
        const uint8_t abort[] = { ID_DAP_TransferAbort };
        (void)e528h_dap_sle_send_async(next_sle_dap_tag(false), abort, sizeof(abort));
    }
}

static uint16_t build_scan_payload(uint8_t *out, bool active_scan)
{
    e528h_scan_entry_t entries[E528H_SCAN_CACHE_MAX];
    size_t count = e528h_dap_sle_get_scan_cache(entries, E528H_SCAN_CACHE_MAX);
    out[0] = (uint8_t)count;
    out[1] = active_scan ? 1U : 0U;
    uint16_t offset = 2U;
    for (size_t i = 0; i < count; i++) {
        (void)memcpy(out + offset, entries[i].addr, 6U);
        out[offset + 6U] = (uint8_t)entries[i].rssi;
        out[offset + 7U] = entries[i].peer_pinned ? 1U : 0U;
        if (entries[i].peer_pinned) {
            (void)memcpy(out + offset + 8U, entries[i].pinned_addr, 6U);
        } else {
            (void)memset(out + offset + 8U, 0, 6U);
        }
        put_u32_le(out + offset + 14U, entries[i].age_ms);
        offset = (uint16_t)(offset + BIN_SCAN_ENTRY_SIZE);
    }
    return offset;
}

static bool is_fast_inline_wired_dap(uint8_t cmd)
{
    return cmd == ID_DAP_Info || cmd == ID_DAP_HostStatus || cmd == ID_DAP_SWJ_Clock ||
           cmd == ID_DAP_TransferConfigure || cmd == ID_DAP_SWD_Configure;
}

static bin_dispatch_action_t dispatch_bin_frame(uint8_t type, uint16_t seq, uint8_t *payload, uint16_t len, bool native)
{
    uint8_t status_buf[BIN_STATUS_PAYLOAD_SIZE];
    const e528h_dap_session_t wired_session = { E528H_STREAM_SINK_UART, g_wired_generation };
    if (g_wired_retiring && type != BIN_CMD_NEW_SESSION && type != BIN_CMD_EXIT_BIN &&
        type != BIN_CMD_PING && type != BIN_CMD_REBOOT) {
        if (type != BIN_CMD_TRANSFER_ABORT) {
            send_bin_frame(type, BIN_STATUS_BUSY, seq, NULL, 0U);
        }
        return BIN_ACTION_CONTINUE;
    }
    if ((type == BIN_CMD_DAP_WIRED || type == BIN_CMD_DAP_SLE) && len == 1U && payload[0] == ID_DAP_TransferAbort) {
        if (!g_seq_armed || seq == g_expected_seq) {
            bin_seq_advance(seq);
        }
        abort_bin_transfer(type);
        return BIN_ACTION_CONTINUE;
    }
    switch (type) {
        case BIN_CMD_NEW_SESSION:
            if (len != BIN_SESSION_NONCE_SIZE && len != (BIN_SESSION_NONCE_SIZE + 1U)) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            {
                bool wired_session_mode = (len == (BIN_SESSION_NONCE_SIZE + 1U)) &&
                                          ((payload[BIN_SESSION_NONCE_SIZE] & BIN_SESSION_FLAG_WIRED) != 0U);
                if (!g_session_nonce_valid || memcmp(g_session_nonce, payload, sizeof(g_session_nonce)) != 0 ||
                    g_wired_retiring) {
                    if (!retire_bin_session()) {
                        send_bin_frame(type, BIN_STATUS_BUSY, seq, NULL, 0U);
                        return BIN_ACTION_CONTINUE;
                    }
                    g_wired_generation++;
                    (void)memcpy(g_session_nonce, payload, sizeof(g_session_nonce));
                    g_session_nonce_valid = true;
                    g_wired_retiring = false;
                }
                if (wired_session_mode && !g_bin_wired_session_paused) {
                    g_bin_wired_used = true;
                    g_bin_wired_session_paused = true;
                    e528h_dap_sle_set_wired_session_busy(true);
                }
            }
            if (!g_seq_armed || (int16_t)(seq - g_expected_seq) >= 0) {
                bin_seq_advance(seq);
            }
            send_bin_frame(type, BIN_STATUS_OK, seq, payload, BIN_SESSION_NONCE_SIZE);
            return BIN_ACTION_CONTINUE;
        case BIN_CMD_TRANSFER_ABORT:
            if (seq == 0U && len == 1U) {
                abort_bin_transfer(payload[0]);
            }
            return BIN_ACTION_CONTINUE;
        case BIN_CMD_PING: {
            bool can_resync = !g_session_nonce_valid || (int16_t)(seq - g_expected_seq) > 0;
            if (!g_seq_armed || seq == g_expected_seq ||
                (can_resync && g_wired_pending == 0U && !has_active_inflight())) {
                bin_seq_advance(seq);
            }
            uint16_t st_len = build_status_payload(status_buf);
            send_bin_frame(type, BIN_STATUS_OK, seq, status_buf, st_len);
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_DAP_WIRED: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t c_status = BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                send_bin_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            if (g_seq_armed && seq != g_expected_seq) {
                int16_t delta = (int16_t)(seq - g_expected_seq);
                if (delta > 0 && delta <= 16 && !g_gap_nacked) {
                    g_gap_nacked = true;
                    send_bin_frame(type, BIN_STATUS_CRC_ERR, g_expected_seq, NULL, 0U);
                }
                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (g_wired_pending == 0U && is_fast_inline_wired_dap(payload[0])) {
                if (payload[0] != ID_DAP_Info) {
                    g_bin_wired_used = true;
                    if (!g_sle_session_used && !g_bin_wired_session_paused) {
                        g_bin_wired_session_paused = true;
                        e528h_dap_sle_set_wired_session_busy(true);
                    }
                }
                bin_seq_advance(seq);
                uint16_t rsp_len = e528h_dap_execute(payload, len, g_wired_dap_rsp, wired_session, native);
                store_reply_cache(BIN_CMD_DAP_WIRED, seq, BIN_STATUS_OK, g_wired_dap_rsp, rsp_len);
                send_bin_frame(BIN_CMD_DAP_WIRED, BIN_STATUS_OK, seq, g_wired_dap_rsp, rsp_len);
                return BIN_ACTION_CONTINUE;
            }
            if (queue_wired_command(seq, payload, len, native)) {
                if (payload[0] != ID_DAP_Info) {
                    g_bin_wired_used = true;
                    if (!g_sle_session_used && !g_bin_wired_session_paused) {
                        g_bin_wired_session_paused = true;
                        e528h_dap_sle_set_wired_session_busy(true);
                    }
                }
                bin_seq_advance(seq);
            } else {
                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
            }
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_DAP_SLE: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t c_status = BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                send_bin_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            if (is_inflight(type, seq)) {
                /* Already in flight on SLE; async reply task will transmit response once Target replies. */
                return BIN_ACTION_CONTINUE;
            }
            if (g_seq_armed && seq != g_expected_seq) {
                /* Enforce strict in-order Go-Back-N execution for stateful CMSIS-DAP commands. */
                int16_t delta = (int16_t)(seq - g_expected_seq);
                if (delta > 0 && delta <= 16 && !g_gap_nacked) {
                    g_gap_nacked = true;
                    send_bin_frame(type, BIN_STATUS_CRC_ERR, g_expected_seq, NULL, 0U);
                }
                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint32_t tag = next_sle_dap_tag(native);
            if (!mark_inflight(type, seq, tag, payload[0])) {
                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            bin_seq_advance(seq);
            if (!e528h_dap_sle_send_async(tag, payload, len)) {
                clear_inflight(tag);
                send_bin_frame(type, BIN_STATUS_SLE_LINK, seq, NULL, 0U);
            } else if (payload[0] != ID_DAP_Info && payload[0] != ID_DAP_Disconnect) {
                g_sle_session_used = true;
                if (g_bin_wired_session_paused) {
                    g_bin_wired_session_paused = false;
                    e528h_dap_sle_set_wired_session_busy(false);
                }
            }
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_SET_ROLE: {
            if (!g_seq_armed || seq == g_expected_seq) {
                bin_seq_advance(seq);
            }
            if (len < 1U) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t mode = payload[0];
            bool persist = (len >= 2U) && (payload[1] != 0U);
            bool ok = false;
            if (mode == 3U && !persist) {
                ok = e528h_dap_sle_unpair_all();
            } else if (mode <= 2U) {
                if (g_bin_wired_session_paused) {
                    g_bin_wired_session_paused = false;
                    e528h_dap_sle_set_wired_session_busy(false);
                }
                ok = e528h_dap_sle_set_mode((e528h_boot_mode_t)mode, persist);
            }
            uint16_t st_len = build_status_payload(status_buf);
            send_bin_frame(type, ok ? BIN_STATUS_OK : BIN_STATUS_PARAM_ERR, seq, status_buf, st_len);
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_SET_PEER: {
            if (!g_seq_armed || seq == g_expected_seq) {
                bin_seq_advance(seq);
            }
            if (len < 2U) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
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
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_SET_INTV: {
            if (!g_seq_armed || seq == g_expected_seq) {
                bin_seq_advance(seq);
            }
            if (len < 2U) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint16_t slots = get_u16_le(payload);
            bool ok = e528h_dap_sle_set_conn_interval(slots);
            uint16_t st_len = build_status_payload(status_buf);
            send_bin_frame(type, ok ? BIN_STATUS_OK : BIN_STATUS_PARAM_ERR, seq, status_buf, st_len);
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_STREAM_CTRL_SLE: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t c_status = BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                send_bin_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            if (is_inflight(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            if (g_seq_armed && seq != g_expected_seq) {
                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            const uint8_t *fwd_payload = payload;
            if (payload[0] == STREAM_SUBCMD_START && g_sle_stream_session_id == 0U) {
                if (e528h_dap_stream_session_active(wired_session) || !e528h_dap_bin_stream_tx_idle()) {
                    bin_seq_advance(seq);
                    send_bin_frame(type, BIN_STATUS_BUSY, seq, NULL, 0U);
                    return BIN_ACTION_CONTINUE;
                }
                e528h_dap_bin_reset_stream_tx();
                uint64_t ka_us = 0ULL;
                if (len >= 20U) {
                    uint16_t ka_ms = get_u16_le(payload + 18U);
                    if (ka_ms != 0U) {
                        if (ka_ms < BIN_STREAM_KEEPALIVE_MIN_MS) {
                            ka_ms = BIN_STREAM_KEEPALIVE_MIN_MS;
                        }
                        ka_us = (uint64_t)ka_ms * 1000ULL;
                        /* Host monitors PC UART keepalive and stops Target over SLE on timeout. */
                        (void)memcpy(g_sle_stream_req_copy, payload, len);
                        g_sle_stream_req_copy[18] = 0U;
                        g_sle_stream_req_copy[19] = 0U;
                        fwd_payload = g_sle_stream_req_copy;
                    }
                }
                g_sle_stream_pending_keepalive_us = ka_us;
            }
            uint32_t tag = SLE_TAG_STREAM_CTRL | (uint32_t)++g_sle_ctrl_sequence;
            if (!mark_inflight(type, seq, tag, payload[0])) {
                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            bin_seq_advance(seq);
            if (!e528h_dap_sle_send_async(tag, fwd_payload, len)) {
                clear_inflight(tag);
                g_sle_stream_pending_keepalive_us = 0ULL;
                send_bin_frame(type, BIN_STATUS_SLE_LINK, seq, NULL, 0U);
            } else if (payload[0] == STREAM_SUBCMD_START) {
                g_sle_session_used = true;
                if (g_bin_wired_session_paused) {
                    g_bin_wired_session_paused = false;
                    e528h_dap_sle_set_wired_session_busy(false);
                }
            }
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_STREAM_CTRL_WIRED: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t c_status = BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                send_bin_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            if (g_seq_armed && seq != g_expected_seq) {
                send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            g_bin_wired_used = true;
            if (!g_sle_session_used && !g_bin_wired_session_paused) {
                g_bin_wired_session_paused = true;
                e528h_dap_sle_set_wired_session_busy(true);
            }
            bin_seq_advance(seq);
            wait_wired_commands();
            uint16_t rsp_len = e528h_dap_stream_handle_ctrl(payload, len, g_wired_rsp, wired_session);
            if (rsp_len == 0U || rsp_len > DAP_PACKET_SIZE) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            store_reply_cache(type, seq, BIN_STATUS_OK, g_wired_rsp, rsp_len);
            send_bin_frame(type, BIN_STATUS_OK, seq, g_wired_rsp, rsp_len);
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_STREAM_HOST_CTRL: {
            if (!g_seq_armed || seq == g_expected_seq || !has_active_inflight()) {
                bin_seq_advance(seq);
            }
            uint8_t op = (len >= 1U) ? payload[0] : BIN_HOST_CTRL_GET_STATS;
            if (op == BIN_HOST_CTRL_SET_SINK_ONLY) {
                if (len < 2U) {
                    send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                    return BIN_ACTION_CONTINUE;
                }
                g_stream_host_sink_only = (payload[1] != 0U);
            } else if (op == BIN_HOST_CTRL_RESET_STATS) {
                unsigned int irq = osal_irq_lock();
                uint16_t session_id = g_host_stream_stats.session_id;
                (void)memset(&g_host_stream_stats, 0, sizeof(g_host_stream_stats));
                g_host_stream_stats.session_id = session_id;
                osal_irq_restore(irq);
            } else if (op != BIN_HOST_CTRL_GET_STATS) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t host_stats[BIN_HOST_STATS_PAYLOAD_SIZE];
            uint16_t st_len = build_host_stream_stats_payload(host_stats);
            send_bin_frame(type, BIN_STATUS_OK, seq, host_stats, st_len);
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_SCAN: {
            if (!g_seq_armed || seq == g_expected_seq) {
                bin_seq_advance(seq);
            }
            bool active = false;
            uint32_t duration_ms = BIN_SCAN_DEFAULT_MS;
            if (len == 0U || (len == 1U && payload[0] == 0U)) {
                active = false;
            } else if (payload[0] == 1U && (len == 1U || len == 3U)) {
                active = true;
                if (len == 3U) {
                    duration_ms = get_u16_le(payload + 1U);
                    if (duration_ms == 0U) {
                        duration_ms = BIN_SCAN_DEFAULT_MS;
                    } else if (duration_ms < BIN_SCAN_MIN_MS || duration_ms > BIN_SCAN_MAX_MS) {
                        send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                        return BIN_ACTION_CONTINUE;
                    }
                }
            } else {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (active && (!e528h_dap_bin_stream_available() || !e528h_dap_sle_active_scan(duration_ms))) {
                send_bin_frame(type, BIN_STATUS_BUSY, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t scan_rsp[2U + E528H_SCAN_CACHE_MAX * BIN_SCAN_ENTRY_SIZE];
            uint16_t rsp_len = build_scan_payload(scan_rsp, active);
            send_bin_frame(type, BIN_STATUS_OK, seq, scan_rsp, rsp_len);
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_IDENTIFY: {
            if (!g_seq_armed || seq == g_expected_seq) {
                bin_seq_advance(seq);
            }
            bool use_default = (len == 0U);
            uint32_t duration_ms = 0U;
            if (len == 2U) {
                duration_ms = get_u16_le(payload);
            } else if (!use_default) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (!e528h_identify_trigger(duration_ms, use_default)) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            send_bin_frame(type, BIN_STATUS_OK, seq, NULL, 0U);
            return BIN_ACTION_CONTINUE;
        }
        case BIN_CMD_EXIT_BIN: {
            if (!retire_bin_session()) {
                send_bin_frame(type, BIN_STATUS_BUSY, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            e528h_dap_sle_set_async_mode(false);
            send_bin_frame(type, BIN_STATUS_OK, seq, NULL, 0U);
            return BIN_ACTION_EXIT_AT;
        }
        case BIN_CMD_REBOOT: {
            if (len > 1U) {
                send_bin_frame(type, BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (!retire_bin_session()) {
                send_bin_frame(type, BIN_STATUS_BUSY, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            e528h_dap_sle_set_async_mode(false);
            send_bin_frame(type, BIN_STATUS_OK, seq, NULL, 0U);
            return BIN_ACTION_REBOOT;
        }
        default:
            send_bin_frame(type, BIN_STATUS_UNKNOWN_CMD, seq, NULL, 0U);
            return BIN_ACTION_CONTINUE;
    }
}

static uint8_t ascii_to_upper(uint8_t byte)
{
    return (byte >= (uint8_t)'a' && byte <= (uint8_t)'z') ? (uint8_t)(byte - (uint8_t)'a' + (uint8_t)'A') : byte;
}

static bool match_at_escape(uint8_t esc_win[6], uint8_t byte)
{
    (void)memmove(esc_win, esc_win + 1U, 5U);
    esc_win[5] = ascii_to_upper(byte);
    return memcmp(esc_win + 1U, "AT+E5", 5U) == 0 || memcmp(esc_win, "AT+RST", 6U) == 0;
}

static bool should_fallback_on_rx_errors(void)
{
    if (!g_bin_active || g_bin_baudrate == 115200U || g_bin_rx_error_streak < BIN_RX_ERROR_FALLBACK_COUNT) {
        return false;
    }
    uint64_t now = uapi_tcxo_get_us();
    uint64_t last_rx = g_bin_last_valid_rx_us;
    return now >= last_rx && (now - last_rx) >= BIN_RX_ERROR_QUIET_US;
}

static void check_sle_stream_keepalive(void)
{
    unsigned int irq = osal_irq_lock();
    uint16_t sid = g_sle_stream_session_id;
    uint64_t ka_us = g_sle_stream_keepalive_us;
    uint64_t last_rx = g_bin_last_valid_rx_us;
    osal_irq_restore(irq);
    if (sid == 0U || ka_us == 0ULL) {
        return;
    }
    uint64_t now = uapi_tcxo_get_us();
    if (now >= last_rx && (now - last_rx) >= ka_us) {
        irq = osal_irq_lock();
        g_sle_stream_session_id = 0U;
        g_sle_stream_keepalive_us = 0ULL;
        g_sle_stream_pending_keepalive_us = 0ULL;
        osal_irq_restore(irq);
        e528h_dap_bin_abort_stream_tx();
        e528h_dap_sle_set_stream_interval_boost(false);
        e528h_dap_led_clear_activity(E528H_STREAM_SINK_SLE);
        const uint8_t stop_cmd[] = { STREAM_SUBCMD_STOP };
        uint32_t tag = SLE_TAG_STREAM_CTRL | (uint32_t)++g_sle_ctrl_sequence;
        (void)e528h_dap_sle_send_async(tag, stop_cmd, sizeof(stop_cmd));
    }
}

static int bin_worker_task(void *arg)
{
    (void)arg;
    bin_parse_state_t state = BIN_PARSE_MAGIC_0;
    uint16_t idx = 0U;
    uint16_t body_len = 0U;
    uint64_t parse_last_rx_us = 0ULL;
    uint8_t esc_win[6] = {0};

    for (;;) {
        uint32_t enter_baud = g_pending_enter_baud;
        if (enter_baud != 0U) {
            g_pending_enter_baud = 0U;
            /* Let AT framework finish transmitting trailing "OK\r\n" at 115200 baud. */
            osal_msleep(BIN_ENTER_DELAY_MS);
            state = BIN_PARSE_MAGIC_0;
            idx = 0U;
            body_len = 0U;
            parse_last_rx_us = 0ULL;
            g_resync_pos = 0U;
            g_resync_len = 0U;
            (void)memset(esc_win, 0, sizeof(esc_win));
            switch_uart0_to_binary(enter_baud);
            continue;
        }

        if (!g_bin_active) {
            (void)osal_sem_down_timeout(&g_bin_sem, 200U);
            continue;
        }

        check_sle_stream_keepalive();
        if (should_fallback_on_rx_errors()) {
            (void)retire_bin_session();
            e528h_dap_sle_set_async_mode(false);
            switch_uart0_to_at();
            state = BIN_PARSE_MAGIC_0;
            idx = 0U;
            parse_last_rx_us = 0ULL;
            (void)memset(esc_win, 0, sizeof(esc_win));
            continue;
        }

        bin_rx_dma_sync_head();
        bool exited = false;
        bool consumed_any = false;
        while (g_resync_pos < g_resync_len || g_rx_tail != g_rx_head) {
            consumed_any = true;
            if (state == BIN_PARSE_BODY) {
                uint16_t rem = (uint16_t)(body_len - idx);
                if (g_resync_pos < g_resync_len) {
                    uint16_t avail = (uint16_t)(g_resync_len - g_resync_pos);
                    uint16_t chunk = (rem < avail) ? rem : avail;
                    (void)memcpy(g_rx_body + idx, g_resync_buf + g_resync_pos, chunk);
                    g_resync_pos = (uint16_t)(g_resync_pos + chunk);
                    idx = (uint16_t)(idx + chunk);
                } else {
                    uint32_t head = g_rx_head;
                    uint32_t tail = g_rx_tail;
                    if (head != tail) {
                        uint32_t avail = (head >= tail) ? (head - tail) : (BIN_RX_RING_SIZE - tail);
                        uint16_t chunk = (rem < avail) ? rem : (uint16_t)avail;
                        (void)memcpy(g_rx_body + idx, g_rx_ring + tail, chunk);
                        __asm__ volatile("" ::: "memory");
                        g_rx_tail = (tail + chunk) & BIN_RX_RING_MASK;
                        idx = (uint16_t)(idx + chunk);
                    }
                }
                if (idx < body_len) {
                    bin_rx_dma_sync_head();
                    continue;
                }
                uint8_t type = g_rx_hdr[0];
                uint16_t seq = get_u16_le(g_rx_hdr + 2);
                uint16_t payload_len = get_u16_le(g_rx_hdr + 4);
                uint16_t rx_crc = get_u16_le(g_rx_body + payload_len);
                uint16_t calc_crc = crc16_ccitt_update(0xFFFFU, g_rx_hdr, 6U);
                calc_crc = crc16_ccitt_update(calc_crc, g_rx_body, payload_len);
                state = BIN_PARSE_MAGIC_0;
                idx = 0U;
                if (rx_crc == calc_crc) {
                    g_bin_last_valid_rx_us = uapi_tcxo_get_us();
                    g_bin_rx_error_streak = 0U;
                    bool native = (g_rx_hdr[1] & BIN_FLAG_NATIVE_DAP) != 0U;
                    bin_dispatch_action_t action = dispatch_bin_frame(type, seq, g_rx_body, payload_len, native);
                    if (action == BIN_ACTION_EXIT_AT) {
                        switch_uart0_to_at();
                        exited = true;
                    } else if (action == BIN_ACTION_REBOOT) {
                        switch_uart0_to_at();
                        e528h_dap_reboot_now();
                        exited = true;
                    }
                } else {
                    if (type >= BIN_CMD_PING && type <= BIN_CMD_REBOOT && type != BIN_CMD_TRANSFER_ABORT) {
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
                        uint16_t rem_bytes = (uint16_t)(body_len - resync_at);
                        (void)memcpy(g_resync_buf, g_rx_body + resync_at, rem_bytes);
                        g_resync_pos = 0U;
                        g_resync_len = rem_bytes;
                    }
                }
                if (exited) {
                    break;
                }
                bin_rx_dma_sync_head();
                continue;
            }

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
                        (void)memset(esc_win, 0, sizeof(esc_win));
                    } else if (match_at_escape(esc_win, byte)) {
                        uint64_t now = uapi_tcxo_get_us();
                        uint64_t last_rx = g_bin_last_valid_rx_us;
                        if (now >= last_rx && (now - last_rx) >= BIN_RX_ERROR_QUIET_US) {
                            (void)retire_bin_session();
                            e528h_dap_sle_set_async_mode(false);
                            switch_uart0_to_at();
                            (void)memset(esc_win, 0, sizeof(esc_win));
                            exited = true;
                        }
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
                default:
                    state = BIN_PARSE_MAGIC_0;
                    idx = 0U;
                    break;
            }
            if (exited) {
                break;
            }
            if (g_rx_tail == g_rx_head && g_resync_pos == g_resync_len) {
                bin_rx_dma_sync_head();
            }
        }
        if (exited) {
            continue;
        }
        if (consumed_any) {
            parse_last_rx_us = uapi_tcxo_get_us();
        }

#if defined(CONFIG_UART_SUPPORT_DMA)
        if (g_uart_rx_dma_active) {
            bin_rx_dma_sync_head();
            if (g_rx_head != g_rx_tail || g_pending_enter_baud != 0U || should_fallback_on_rx_errors()) {
                continue;
            }
            uint64_t now = uapi_tcxo_get_us();
            if (state != BIN_PARSE_MAGIC_0 && parse_last_rx_us != 0ULL && now >= parse_last_rx_us &&
                (now - parse_last_rx_us) >= (uint64_t)BIN_FRAME_TIMEOUT_MS * 1000ULL) {
                if (state == BIN_PARSE_BODY) {
                    uint8_t type = g_rx_hdr[0];
                    uint16_t seq = get_u16_le(g_rx_hdr + 2);
                    if (type >= BIN_CMD_PING && type <= BIN_CMD_REBOOT && type != BIN_CMD_TRANSFER_ABORT) {
                        if (g_seq_armed && seq == g_expected_seq) {
                            g_gap_nacked = true;
                        }
                        send_bin_frame(type, BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                    }
                    if (idx > 0U && g_resync_pos == g_resync_len) {
                        uint16_t resync_at = idx;
                        for (uint16_t k = 0U; k + 1U < idx; k++) {
                            if (g_rx_body[k] == BIN_MAGIC_0 && g_rx_body[k + 1U] == BIN_MAGIC_1) {
                                resync_at = k;
                                break;
                            }
                        }
                        if (resync_at < idx) {
                            uint16_t rem_bytes = (uint16_t)(idx - resync_at);
                            (void)memcpy(g_resync_buf, g_rx_body + resync_at, rem_bytes);
                            g_resync_pos = 0U;
                            g_resync_len = rem_bytes;
                        }
                    }
                }
                state = BIN_PARSE_MAGIC_0;
                idx = 0U;
                continue;
            }

            uint32_t step_us = BIN_RX_DMA_POLL_IDLE_US;
            if (state == BIN_PARSE_BODY && body_len > idx) {
                uint32_t rem = (uint32_t)(body_len - idx);
                uint32_t byte_us = (g_bin_baudrate >= 2000000U) ? 5U : ((g_bin_baudrate >= 1500000U) ? 7U : 11U);
                step_us = rem * byte_us + 50U;
                if (step_us < BIN_RX_DMA_POLL_MIN_US) {
                    step_us = BIN_RX_DMA_POLL_MIN_US;
                } else if (step_us > BIN_RX_DMA_POLL_MAX_US) {
                    step_us = BIN_RX_DMA_POLL_MAX_US;
                }
            } else if ((now >= g_bin_last_valid_rx_us && (now - g_bin_last_valid_rx_us) < BIN_RX_DMA_ACTIVE_WINDOW_US) ||
                       has_active_inflight()) {
                step_us = BIN_RX_DMA_POLL_ACTIVE_US;
            }

            unsigned int irq = osal_irq_lock();
            g_rx_sem_signaled = false;
            bool need_arm = !g_bin_rx_poll_timer_armed;
            if (need_arm) {
                g_bin_rx_poll_timer_armed = true;
            }
            osal_irq_restore(irq);

            if (need_arm) {
                if (uapi_timer_start(g_bin_rx_poll_timer, step_us, bin_rx_poll_timer_cb, 0U) != ERRCODE_SUCC) {
                    bin_rx_poll_timer_cb(0U);
                    osal_msleep(1U);
                    continue;
                }
            }
            (void)osal_sem_down_timeout(&g_bin_sem, 10U);
            continue;
        }
#endif

        unsigned int irq = osal_irq_lock();
        if (g_rx_head != g_rx_tail || g_pending_enter_baud != 0U || should_fallback_on_rx_errors()) {
            osal_irq_restore(irq);
            continue;
        }
        g_rx_sem_signaled = false;
        osal_irq_restore(irq);

        if (osal_sem_down_timeout(&g_bin_sem, BIN_FRAME_TIMEOUT_MS) == OSAL_ETIME) {
            if (state == BIN_PARSE_BODY) {
                uint8_t type = g_rx_hdr[0];
                uint16_t seq = get_u16_le(g_rx_hdr + 2);
                if (type >= BIN_CMD_PING && type <= BIN_CMD_REBOOT && type != BIN_CMD_TRANSFER_ABORT) {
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
    if (!is_supported_baud(baudrate) || !g_bin_ready) {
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

bool e528h_dap_bin_wired_active(void)
{
    return g_bin_active && g_bin_wired_used;
}

bool e528h_dap_bin_wired_session_is_current(uint32_t generation)
{
    return g_bin_active ? !g_wired_retiring && generation == g_wired_generation : generation == 0U;
}

uint64_t e528h_dap_bin_last_rx_us(void)
{
    unsigned int irq = osal_irq_lock();
    uint64_t ts = g_bin_last_valid_rx_us;
    osal_irq_restore(irq);
    return ts;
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
    if (osal_sem_init(&g_stream_space_sem, 0) == OSAL_SUCCESS) {
        g_stream_space_sem_ready = true;
    }
    if (osal_sem_init(&g_uart_tx_done_sem, 0) == OSAL_SUCCESS) {
        g_uart_tx_done_sem_ready = true;
    }
#if defined(CONFIG_UART_SUPPORT_DMA)
    e528h_uart_tx_tracker_init(&g_uart_tx_dma_tracker);
    if (osal_sem_init(&g_uart_tx_dma_sem, 0) == OSAL_SUCCESS) {
        g_uart_tx_dma_sem_ready = true;
    }
#endif
    if (uapi_timer_create(TIMER_INDEX_1, &g_bin_rx_poll_timer) == ERRCODE_SUCC) {
        g_bin_rx_poll_timer_ready = true;
    }
    if (!g_bin_tx_mutex_ready || !g_bin_state_mutex_ready || !g_tx_ready_sem_ready ||
        osal_msg_queue_create("bin_wired", BIN_INFLIGHT_SLOTS, &g_wired_commands, 0,
                              sizeof(bin_wired_request_t)) != OSAL_SUCCESS) {
        osal_printk("E528H BIN DAP: could not initialize UART workers\r\n");
        return;
    }

    osal_kthread_lock();
    osal_task *uart_tx_task = osal_kthread_create(bin_uart_tx_task, NULL, "E528hUartTx", 0x1000);
    if (uart_tx_task != NULL) {
        /* Above bt_sdk/bt_service (12) so 15 us DMA re-arm never starves the 64 B UART TX FIFO. */
        osal_kthread_set_priority(uart_tx_task, 11);
        osal_kfree(uart_tx_task);
    } else {
        osal_printk("E528H BIN DAP: could not start uart tx worker\r\n");
    }
    osal_task *rx_task = osal_kthread_create(bin_worker_task, NULL, "E528hDapBin", 0x2000);
    if (rx_task != NULL) {
        osal_kthread_set_priority(rx_task, 15);
        osal_kfree(rx_task);
    } else {
        osal_printk("E528H BIN DAP: could not start rx worker\r\n");
    }
    osal_task *tx_task = osal_kthread_create(bin_sle_reply_task, NULL, "E528hDapBinTx", 0x2000);
    if (tx_task != NULL) {
        osal_kthread_set_priority(tx_task, 15);
        osal_kfree(tx_task);
    } else {
        osal_printk("E528H BIN DAP: could not start tx worker\r\n");
    }
    osal_task *wired_task = osal_kthread_create(bin_wired_task, NULL, "E528hWired", 0x1000);
    if (wired_task != NULL) {
        /* Keep one level below E528hDapBin so TRANSFER_ABORT preempts busy wired SWD transfers immediately. */
        osal_kthread_set_priority(wired_task, 16);
        osal_kfree(wired_task);
    } else {
        osal_printk("E528H BIN DAP: could not start wired command worker\r\n");
    }
    g_bin_ready = uart_tx_task != NULL && rx_task != NULL && tx_task != NULL && wired_task != NULL;
    osal_kthread_unlock();
}
