/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/uart0.h"
#include <string.h>
#include "board/resources.h"
#include "chip_core_irq.h"
#include "e528h_dap_transport.h"
#include "protocol/bin_frame.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "timer.h"
#include "transport/uart0_state.h"
#include "uart.h"
#include "uart_porting.h"
#if defined(CONFIG_UART_SUPPORT_DMA)
#include "dma.h"
#include "dma_porting.h"
#include "hal_dma.h"
#include "hal_dmac_v151_regs_def.h"
#include "hal_uart.h"
#endif

_Static_assert((uint32_t)E528H_BOARD_UART0_BUS == (uint32_t)UART_BUS_0, "Primary UART bus mismatch");
_Static_assert((uint32_t)E528H_BOARD_TIMER_SOFT_INDEX == (uint32_t)TIMER_INDEX_1, "Shared software timer mismatch");

extern errcode_t __real_uapi_uart_register_rx_callback(uart_bus_t bus, uart_rx_condition_t condition,
                                                      uint32_t size, uart_rx_callback_t callback);

#if defined(__GNUC__) && !defined(NEAR_DAP_HOST_TEST)
#define UART0_SRAM_FUNC __attribute__((section(".patch.text.on.sram")))
#else
#define UART0_SRAM_FUNC
#endif

#define UART0_DRIVER_RX_SIZE 2048U
#define UART0_RX_RING_SIZE 8192U
#define UART0_RX_RING_MASK (UART0_RX_RING_SIZE - 1U)
#define UART0_RX_DMA_NODES 4U
#define UART0_RX_DMA_NODE_BYTES (UART0_RX_RING_SIZE / UART0_RX_DMA_NODES)

#define UART0_TX_RING_SLOTS 8U
#define UART0_TX_RING_MASK (UART0_TX_RING_SLOTS - 1U)
#define UART0_STREAM_RING_SLOTS 16U
#define UART0_STREAM_RING_MASK (UART0_STREAM_RING_SLOTS - 1U)

#define UART0_TX_DONE_TIMEOUT_MS 250U
#define UART0_TX_MAX_TIMEOUTS 4U
#define UART0_TX_INT_DEADLINE_US 1000000ULL
#define UART0_TX_DRAIN_TIMEOUT_US 150000ULL
#define UART0_TX_BUSY_EXIT_TIMEOUT_US 1500000ULL

typedef struct {
    uint16_t len;
    uint8_t data[E528H_BIN_FRAME_MAX_SIZE];
} uart0_tx_slot_t;

typedef struct {
    uint16_t seq;
    uint16_t len;
    /* In-place binary wire buffer: [8 B hdr | payload | 2 B CRC16] eliminates extra wire copy. */
    uint8_t raw[E528H_BIN_HEADER_SIZE + E528H_STREAM_MAX_PAYLOAD + E528H_BIN_CRC_SIZE];
} uart0_stream_slot_t;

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
    uint32_t sle_rx_sid_rejected;
    uint64_t sle_rx_first_us;
    uint64_t sle_rx_last_us;
    e528h_uart_stream_evidence_t evidence;
} uart0_host_stream_stats_t;

static uint8_t g_uart_drv_rx_buf[UART0_DRIVER_RX_SIZE];
static uint8_t g_rx_ring[UART0_RX_RING_SIZE] __attribute__((aligned(64)));
static volatile uint32_t g_rx_head;
static volatile uint32_t g_rx_tail;
static volatile bool g_rx_sem_signaled;
static volatile e528h_uart_rx_mode_t g_rx_mode;
static e528h_bin_rx_err_tracker_t g_rx_err;

#if defined(CONFIG_UART_SUPPORT_DMA)
typedef struct {
    uint32_t src_addr;
    uint32_t dst_addr;
    uint32_t next;
    dma_ctrl_data_t ctrl;
} uart0_rx_dma_lli_t;

_Static_assert(sizeof(uart0_rx_dma_lli_t) == 16U, "DMAC V151 LLI node must be 16 bytes");
_Static_assert(UART0_RX_DMA_NODE_BYTES < 4096U, "DMAC V151 transfer size must be < 4096");

static uart0_rx_dma_lli_t g_uart_rx_lli[UART0_RX_DMA_NODES] __attribute__((aligned(64)));
static volatile bool g_uart_rx_dma_active;
static uint8_t g_uart_rx_dma_ch = (uint8_t)DMA_CHANNEL_NONE;
static e528h_uart_tx_tracker_t g_uart_tx_dma_tracker;
static osal_semaphore g_uart_tx_dma_sem;
static bool g_uart_tx_dma_sem_ready;
#endif

static timer_handle_t g_rx_poll_timer;
static bool g_rx_poll_timer_ready;
static volatile bool g_rx_poll_timer_armed;

static uart0_tx_slot_t g_tx_ring[UART0_TX_RING_SLOTS];
static e528h_uart_tx_ring_t g_tx_ring_ctrl;
static uart0_stream_slot_t g_stream_tx_ring[UART0_STREAM_RING_SLOTS];
static e528h_uart_stream_ring_t g_stream_ring_ctrl;
static volatile bool g_stream_host_sink_only;
static uart0_host_stream_stats_t g_host_stream_stats;

static volatile bool g_tx_busy;
static volatile bool g_tx_irq_fault;
static volatile bool g_uart_tx_dma_active;
static bool g_uart_dma_inited;
static volatile bool g_tx_ready_signaled;
static volatile bool g_stream_tx_in_flight;
static e528h_uart_tx_int_t g_tx_int;

static osal_semaphore g_rx_sem;
static bool g_rx_sem_ready;
static osal_semaphore g_tx_ready_sem;
static bool g_tx_ready_sem_ready;
static osal_semaphore g_tx_space_sem;
static bool g_tx_space_sem_ready;
static osal_semaphore g_stream_space_sem;
static bool g_stream_space_sem_ready;
static osal_semaphore g_uart_tx_done_sem;
static bool g_uart_tx_done_sem_ready;
static osal_mutex g_tx_mutex;
static bool g_tx_mutex_ready;

static volatile bool g_uart0_bin_active;
static volatile uint32_t g_uart0_baudrate = 115200U;

bool e528h_uart0_is_supported_baud(uint32_t baud)
{
    return baud == 115200U || baud == 460800U || baud == 921600U || baud == 1500000U || baud == 2000000U;
}

static void wake_stream_space_waiter(void)
{
    unsigned int irq = osal_irq_lock();
    bool need_up = g_stream_ring_ctrl.space_waiter;
    if (need_up) {
        g_stream_ring_ctrl.space_waiter = false;
    }
    osal_irq_restore(irq);
    if (need_up && g_stream_space_sem_ready) {
        osal_sem_up(&g_stream_space_sem);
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
    if (cookie != 0U && e528h_uart_tx_int_complete(&g_tx_int, cookie) && g_uart_tx_done_sem_ready) {
        osal_sem_up(&g_uart_tx_done_sem);
    }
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

    (void)osal_sem_down_timeout(&g_uart_tx_dma_sem, UART0_TX_DONE_TIMEOUT_MS);

    bool ok = false;
    uint8_t abort_ch = (uint8_t)DMA_CHANNEL_NONE;
    irq = osal_irq_lock();
    bool done = e528h_uart_tx_tracker_is_done(&g_uart_tx_dma_tracker, cookie, &ok);
    bool need_abort = !done && e528h_uart_tx_tracker_abort(&g_uart_tx_dma_tracker, cookie, &abort_ch);
    osal_irq_restore(irq);

    if (need_abort) {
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
    if (data == NULL || len == 0U || g_tx_irq_fault) {
        return false;
    }
#if defined(CONFIG_UART_SUPPORT_DMA)
    /* A WS63 TX DMA burst overlapping a Fast-R4 GPIO read can corrupt SWD
     * parity. A pipelined wired command may start while its predecessor's
     * reply is still on the wire. Keep all local replies on the IRQ FIFO. */
    if (g_uart_tx_dma_active && e528h_uart_tx_dma_allowed(e528h_dap_bin_wired_active(),
                                                        e528h_dap_stream_running_sink() != E528H_DAP_NONE)) {
        if (uart0_send_frame_dma(data, len)) {
            return true;
        }
        return uapi_uart_write(UART_BUS_0, data, len, 0) == (int32_t)len;
    }
#endif
    if (g_uart_tx_done_sem_ready) {
        uint32_t tx_lock = uart_porting_lock(UART_BUS_0);
        while (osal_sem_down_timeout(&g_uart_tx_done_sem, 0U) == OSAL_SUCCESS) {
        }
        uint32_t cookie = e528h_uart_tx_int_alloc_cookie(&g_tx_int);
        e528h_uart_tx_int_arm_wait(&g_tx_int, cookie);
        errcode_t ret = uapi_uart_write_int(UART_BUS_0, data, len, (void *)(uintptr_t)cookie, uart0_tx_done_cb);
        if (ret == ERRCODE_SUCC) {
            uint8_t timeouts = 0U;
            uint64_t deadline = uapi_tcxo_get_us() + UART0_TX_INT_DEADLINE_US;
            while (!e528h_uart_tx_int_is_reached(&g_tx_int, cookie)) {
                int wait_ret = osal_sem_down_timeout(&g_uart_tx_done_sem, UART0_TX_DONE_TIMEOUT_MS);
                if (e528h_uart_tx_int_is_reached(&g_tx_int, cookie)) {
                    break;
                }
                bool timed = (wait_ret == OSAL_ETIME);
                if (e528h_uart_tx_int_timed_out(uapi_tcxo_get_us(), deadline,
                                                uapi_uart_has_pending_transmissions(UART_BUS_0),
                                                timed ? &timeouts : NULL, UART0_TX_MAX_TIMEOUTS)) {
                    break;
                }
            }
            bool ok = e528h_uart_tx_int_is_reached(&g_tx_int, cookie);
            e528h_uart_tx_int_arm_wait(&g_tx_int, 0U);
            uart_porting_unlock(UART_BUS_0, tx_lock);
            if (!ok) {
                /* The SDK may still own this pointer. Block ring reuse until
                 * the BIN worker has torn down the UART and its fragment queue. */
                g_tx_irq_fault = true;
                e528h_uart0_rx_wake();
            }
            return ok;
        }
        e528h_uart_tx_int_arm_wait(&g_tx_int, 0U);
        uart_porting_unlock(UART_BUS_0, tx_lock);
    }
    return uapi_uart_write(UART_BUS_0, data, len, 0) == (int32_t)len;
}

#if !defined(CONFIG_UART_SUPPORT_DMA)
static void uart0_drain_stream_pipelined_int(void)
{
    if (!g_uart_tx_done_sem_ready) {
        return;
    }
    uint32_t tx_lock = uart_porting_lock(UART_BUS_0);
    while (osal_sem_down_timeout(&g_uart_tx_done_sem, 0U) == OSAL_SUCCESS) {
    }
    uint32_t inflight_cookies[2] = {0U, 0U};
    uint8_t inflight_cnt = 0U;

    for (;;) {
        while (inflight_cnt < 2U && g_uart0_bin_active && !g_stream_ring_ctrl.paused &&
               g_tx_ring_ctrl.tail == g_tx_ring_ctrl.head) {
            uint32_t next_idx = g_stream_ring_ctrl.tail + inflight_cnt;
            if (next_idx == g_stream_ring_ctrl.head) {
                break;
            }
            uart0_stream_slot_t *s = &g_stream_tx_ring[next_idx & UART0_STREAM_RING_MASK];
            if (s->len == 0U || s->len > E528H_STREAM_MAX_PAYLOAD) {
                if (inflight_cnt == 0U) {
                    bool wake = false;
                    unsigned int irq = osal_irq_lock();
                    (void)e528h_uart_stream_ring_consume(&g_stream_ring_ctrl, 1U, &wake);
                    osal_irq_restore(irq);
                    if (wake && g_stream_space_sem_ready) {
                        osal_sem_up(&g_stream_space_sem);
                    }
                    continue;
                }
                break;
            }
            uint32_t wire_len = e528h_bin_encode_stream_inplace(s->raw, s->seq, s->len);
            uint32_t cookie = e528h_uart_tx_int_alloc_cookie(&g_tx_int);
            if (inflight_cnt == 0U) {
                e528h_uart_tx_int_arm_wait(&g_tx_int, cookie);
            }
            if (uapi_uart_write_int(UART_BUS_0, s->raw, wire_len, (void *)(uintptr_t)cookie,
                                    uart0_tx_done_cb) != ERRCODE_SUCC) {
                if (inflight_cnt == 0U) {
                    e528h_uart_tx_int_arm_wait(&g_tx_int, 0U);
                    bool sent = (uapi_uart_write(UART_BUS_0, s->raw, wire_len, 0) == (int32_t)wire_len);
                    bool wake = false;
                    unsigned int irq = osal_irq_lock();
                    if (sent) {
                        g_host_stream_stats.uart_tx_frames++;
                    } else {
                        g_host_stream_stats.uart_tx_drops++;
                    }
                    (void)e528h_uart_stream_ring_consume(&g_stream_ring_ctrl, 1U, &wake);
                    osal_irq_restore(irq);
                    if (wake && g_stream_space_sem_ready) {
                        osal_sem_up(&g_stream_space_sem);
                    }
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
        uint64_t deadline = uapi_tcxo_get_us() + UART0_TX_INT_DEADLINE_US;
        while (!e528h_uart_tx_int_is_reached(&g_tx_int, wait_cookie)) {
            int wait_ret = osal_sem_down_timeout(&g_uart_tx_done_sem, UART0_TX_DONE_TIMEOUT_MS);
            if (e528h_uart_tx_int_is_reached(&g_tx_int, wait_cookie)) {
                break;
            }
            bool timed = (wait_ret == OSAL_ETIME);
            if (e528h_uart_tx_int_timed_out(uapi_tcxo_get_us(), deadline,
                                            uapi_uart_has_pending_transmissions(UART_BUS_0),
                                            timed ? &timeouts : NULL, UART0_TX_MAX_TIMEOUTS)) {
                break;
            }
        }
        bool ok = e528h_uart_tx_int_is_reached(&g_tx_int, wait_cookie);
        bool wake = false;
        unsigned int irq = osal_irq_lock();
        if (ok) {
            g_host_stream_stats.uart_tx_frames++;
        } else {
            g_host_stream_stats.uart_tx_drops++;
        }
        if (inflight_cnt == 2U) {
            inflight_cookies[0] = inflight_cookies[1];
            inflight_cnt = 1U;
            e528h_uart_tx_int_arm_wait(&g_tx_int, inflight_cookies[0]);
        } else {
            inflight_cnt = 0U;
            e528h_uart_tx_int_arm_wait(&g_tx_int, 0U);
        }
        (void)e528h_uart_stream_ring_consume(&g_stream_ring_ctrl, 1U, &wake);
        osal_irq_restore(irq);
        if (wake && g_stream_space_sem_ready) {
            osal_sem_up(&g_stream_space_sem);
        }
    }

    e528h_uart_tx_int_arm_wait(&g_tx_int, 0U);
    uart_porting_unlock(UART_BUS_0, tx_lock);
}
#endif

static int uart0_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!g_uart0_bin_active) {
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
            if (!g_uart0_bin_active ||
                (g_tx_ring_ctrl.tail == g_tx_ring_ctrl.head &&
                 g_stream_ring_ctrl.tail == g_stream_ring_ctrl.head)) {
                osal_irq_restore(irq);
                break;
            }
            g_tx_busy = true;
            if (g_tx_ring_ctrl.tail != g_tx_ring_ctrl.head) {
                uint32_t tail_idx = g_tx_ring_ctrl.tail;
                osal_irq_restore(irq);
                uart0_tx_slot_t *slot = &g_tx_ring[tail_idx & UART0_TX_RING_MASK];
                (void)uart0_send_frame_async(slot->data, slot->len);
                bool wake_tx = false;
                irq = osal_irq_lock();
                (void)e528h_uart_tx_ring_consume_one(&g_tx_ring_ctrl, &wake_tx);
                g_tx_busy = false;
                osal_irq_restore(irq);
                if (wake_tx && g_tx_space_sem_ready) {
                    osal_sem_up(&g_tx_space_sem);
                }
            } else if (g_stream_ring_ctrl.paused) {
                bool wake_stream = false;
                uint32_t drop_cnt = g_stream_ring_ctrl.head - g_stream_ring_ctrl.tail;
                (void)e528h_uart_stream_ring_consume(&g_stream_ring_ctrl, drop_cnt, &wake_stream);
                g_tx_busy = false;
                osal_irq_restore(irq);
                if (wake_stream && g_stream_space_sem_ready) {
                    osal_sem_up(&g_stream_space_sem);
                }
            } else {
                g_stream_tx_in_flight = true;
                uint32_t tail_idx = g_stream_ring_ctrl.tail;
                osal_irq_restore(irq);
#if !defined(CONFIG_UART_SUPPORT_DMA)
                if (g_uart_tx_done_sem_ready) {
                    uart0_drain_stream_pipelined_int();
                } else
#endif
                {
                    uart0_stream_slot_t *s = &g_stream_tx_ring[tail_idx & UART0_STREAM_RING_MASK];
                    if (s->len > 0U && s->len <= E528H_STREAM_MAX_PAYLOAD) {
                        uint32_t wire_len = e528h_bin_encode_stream_inplace(s->raw, s->seq, s->len);
                        bool sent = uart0_send_frame_async(s->raw, wire_len);
                        irq = osal_irq_lock();
                        if (sent) {
                            g_host_stream_stats.uart_tx_frames++;
                        } else {
                            g_host_stream_stats.uart_tx_drops++;
                        }
                        osal_irq_restore(irq);
                    }
                    bool wake_stream = false;
                    irq = osal_irq_lock();
                    (void)e528h_uart_stream_ring_consume(&g_stream_ring_ctrl, 1U, &wake_stream);
                    osal_irq_restore(irq);
                    if (wake_stream && g_stream_space_sem_ready) {
                        osal_sem_up(&g_stream_space_sem);
                    }
                }
                irq = osal_irq_lock();
                g_stream_tx_in_flight = false;
                g_tx_busy = false;
                osal_irq_restore(irq);
            }
        }
        unsigned int irq = osal_irq_lock();
        if (g_uart0_bin_active &&
            (g_tx_ring_ctrl.tail != g_tx_ring_ctrl.head || g_stream_ring_ctrl.tail != g_stream_ring_ctrl.head)) {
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

static void rx_poll_timer_cb(uintptr_t data)
{
    (void)data;
    unsigned int irq = osal_irq_lock();
    g_rx_poll_timer_armed = false;
    bool need_up = !g_rx_sem_signaled;
    if (need_up) {
        g_rx_sem_signaled = true;
    }
    osal_irq_restore(irq);
    if (need_up && g_rx_sem_ready) {
        osal_sem_up(&g_rx_sem);
    }
}

#if defined(CONFIG_UART_SUPPORT_DMA)
static void rx_dma_inv_range(uint32_t start, uint32_t end)
{
#if defined(CONFIG_SUPPORT_DATA_CACHE)
    if (start == end) {
        return;
    }
    if (end > start) {
        uint32_t a = start & ~63U;
        uint32_t b = (end + 63U) & ~63U;
        if (b > UART0_RX_RING_SIZE) {
            b = UART0_RX_RING_SIZE;
        }
        osal_dcache_region_inv(g_rx_ring + a, b - a);
    } else {
        uint32_t a = start & ~63U;
        osal_dcache_region_inv(g_rx_ring + a, UART0_RX_RING_SIZE - a);
        if (end > 0U) {
            uint32_t b = (end + 63U) & ~63U;
            if (b > UART0_RX_RING_SIZE) {
                b = UART0_RX_RING_SIZE;
            }
            osal_dcache_region_inv(g_rx_ring, b);
        }
    }
#else
    (void)start;
    (void)end;
#endif
}

static void bin_uart_frame_err_cb(uint32_t *buffer, uint32_t length)
{
    (void)buffer;
    (void)length;
    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    e528h_bin_rx_err_note_error(&g_rx_err, now, E528H_UART0_RX_ERROR_QUIET_US);
    bool need_up = !g_rx_sem_signaled;
    if (need_up) {
        g_rx_sem_signaled = true;
    }
    osal_irq_restore(irq);
    if (need_up && g_rx_sem_ready) {
        osal_sem_up(&g_rx_sem);
    }
}

static void release_uart0_rx_dma(uint8_t ch)
{
    /* V151 leaves LLI intact on disable and on single-block setup. Clear our
     * ring before another owner (including UART TX) can reuse the channel. */
    unsigned int irq = osal_irq_lock();
    if (uapi_dma_end_transfer(ch) == ERRCODE_SUCC) {
        dma_v151_regs_t *regs = (dma_v151_regs_t *)(uintptr_t)g_dma_base_addr;
        regs->ch_config[ch].lli.d32 = 0U;
    }
    osal_irq_restore(irq);
}

static bool start_uart0_rx_dma(void)
{
    if (!g_uart_dma_inited || !g_rx_poll_timer_ready) {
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
        .transfer_num = UART0_RX_DMA_NODE_BYTES,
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
    ctrl.b.transfersize = UART0_RX_DMA_NODE_BYTES;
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

    for (uint32_t i = 0U; i < UART0_RX_DMA_NODES; i++) {
        g_uart_rx_lli[i].src_addr = uart_data_addr;
        g_uart_rx_lli[i].dst_addr = (uint32_t)(uintptr_t)(g_rx_ring + i * UART0_RX_DMA_NODE_BYTES);
        g_uart_rx_lli[i].next = (uint32_t)(uintptr_t)&g_uart_rx_lli[(i + 1U) % UART0_RX_DMA_NODES];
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
        release_uart0_rx_dma(ch);
        return false;
    }
    g_uart_rx_dma_ch = ch;
    g_uart_rx_dma_active = true;
    g_rx_mode = E528H_UART_RX_MODE_DMA;
    return true;
}

static void stop_uart0_rx_dma(void)
{
    if (g_rx_poll_timer_ready) {
        (void)uapi_timer_stop(g_rx_poll_timer);
        g_rx_poll_timer_armed = false;
    }
    unsigned int irq = osal_irq_lock();
    bool active = g_uart_rx_dma_active;
    uint8_t ch = g_uart_rx_dma_ch;
    g_uart_rx_dma_active = false;
    g_uart_rx_dma_ch = (uint8_t)DMA_CHANNEL_NONE;
    if (g_rx_mode == E528H_UART_RX_MODE_DMA) {
        g_rx_mode = E528H_UART_RX_MODE_OFF;
    }
    osal_irq_restore(irq);
    if (active && ch < B_DMA_CHANNEL_MAX_NUM) {
        release_uart0_rx_dma(ch);
    }
}
#endif

UART0_SRAM_FUNC
static void bin_uart_rx_cb(const void *buffer, uint16_t length, bool error)
{
    if (g_rx_mode != E528H_UART_RX_MODE_IRQ) {
        return;
    }
    if (error) {
        uint64_t now = uapi_tcxo_get_us();
        unsigned int irq = osal_irq_lock();
        e528h_bin_rx_err_note_error(&g_rx_err, now, E528H_UART0_RX_ERROR_QUIET_US);
        bool need_up = !g_rx_sem_signaled;
        if (need_up) {
            g_rx_sem_signaled = true;
        }
        osal_irq_restore(irq);
        if (need_up && g_rx_sem_ready) {
            osal_sem_up(&g_rx_sem);
        }
        return;
    }
    if (buffer == NULL || length == 0U) {
        return;
    }
    uint32_t new_head = g_rx_head;
    uint32_t copied = e528h_uart_rx_irq_push(g_rx_ring, UART0_RX_RING_SIZE, g_rx_head, g_rx_tail,
                                             (const uint8_t *)buffer, length, &new_head);
    if (copied > 0U) {
        __asm__ volatile("" ::: "memory");
        g_rx_head = new_head;
    }
    if (!g_rx_sem_signaled && g_rx_sem_ready) {
        g_rx_sem_signaled = true;
        osal_sem_up(&g_rx_sem);
    }
}

void e528h_uart0_rx_sync_head(void)
{
#if defined(CONFIG_UART_SUPPORT_DMA)
    if (g_rx_mode != E528H_UART_RX_MODE_DMA || !g_uart_rx_dma_active || g_uart_rx_dma_ch >= B_DMA_CHANNEL_MAX_NUM) {
        return;
    }
    dma_v151_regs_t *dma_regs = (dma_v151_regs_t *)(uintptr_t)g_dma_base_addr;
    uint32_t dest = dma_regs->ch_config[g_uart_rx_dma_ch].dest;
    uint32_t base = (uint32_t)(uintptr_t)g_rx_ring;
    uint32_t old_head = g_rx_head;
    uint32_t new_head = e528h_uart_rx_dma_calc_head(dest, base, UART0_RX_RING_SIZE, old_head);
    if (new_head != old_head) {
        rx_dma_inv_range(old_head, new_head);
        __asm__ volatile("" ::: "memory");
        g_rx_head = new_head;
    }
#endif
}

bool e528h_uart0_rx_has_data(void)
{
    return g_rx_tail != g_rx_head;
}

bool e528h_uart0_rx_pop_byte(uint8_t *byte_out)
{
    uint32_t tail = g_rx_tail;
    if (tail == g_rx_head || byte_out == NULL) {
        return false;
    }
    *byte_out = g_rx_ring[tail];
    __asm__ volatile("" ::: "memory");
    g_rx_tail = (tail + 1U) & UART0_RX_RING_MASK;
    return true;
}

uint32_t e528h_uart0_rx_pop_chunk(uint8_t *dst, uint32_t max_len)
{
    if (dst == NULL || max_len == 0U) {
        return 0U;
    }
    uint32_t head = g_rx_head;
    uint32_t tail = g_rx_tail;
    if (head == tail) {
        return 0U;
    }
    uint32_t avail = (head >= tail) ? (head - tail) : (UART0_RX_RING_SIZE - tail);
    uint32_t chunk = (max_len < avail) ? max_len : avail;
    (void)memcpy(dst, g_rx_ring + tail, chunk);
    __asm__ volatile("" ::: "memory");
    g_rx_tail = (tail + chunk) & UART0_RX_RING_MASK;
    return chunk;
}

bool e528h_uart0_rx_has_pending_readonly(uint16_t resync_pos, uint16_t resync_len)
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
    return e528h_uart_rx_has_pending_readonly(g_uart0_bin_active, dma_active, dest, (uint32_t)(uintptr_t)g_rx_ring,
                                              UART0_RX_RING_SIZE, g_rx_head, g_rx_tail, resync_pos, resync_len);
}

void e528h_uart0_rx_wake(void)
{
    if (g_rx_sem_ready) {
        osal_sem_up(&g_rx_sem);
    }
}

void e528h_uart0_rx_wait_inactive(uint32_t timeout_ms)
{
    if (g_rx_sem_ready) {
        (void)osal_sem_down_timeout(&g_rx_sem, timeout_ms);
    } else {
        osal_msleep(20U);
    }
}

void e528h_uart0_rx_wait_dma(uint32_t step_us)
{
#if defined(CONFIG_UART_SUPPORT_DMA)
    unsigned int irq = osal_irq_lock();
    g_rx_sem_signaled = false;
    bool need_arm = !g_rx_poll_timer_armed;
    if (need_arm) {
        g_rx_poll_timer_armed = true;
    }
    osal_irq_restore(irq);

    if (need_arm) {
        if (uapi_timer_start(g_rx_poll_timer, step_us, rx_poll_timer_cb, 0U) != ERRCODE_SUCC) {
            rx_poll_timer_cb(0U);
            osal_msleep(1U);
            return;
        }
    }
    (void)osal_sem_down_timeout(&g_rx_sem, 10U);
#else
    (void)step_us;
#endif
}

bool e528h_uart0_rx_wait_irq(uint32_t timeout_ms, bool has_pending_work)
{
    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    bool need_fallback = e528h_bin_rx_err_should_fallback(&g_rx_err, g_uart0_bin_active, g_uart0_baudrate, now,
                                                          E528H_UART0_RX_ERROR_QUIET_US,
                                                          E528H_UART0_RX_ERROR_FALLBACK_COUNT);
    if (g_rx_head != g_rx_tail || has_pending_work || need_fallback || g_tx_irq_fault) {
        osal_irq_restore(irq);
        return false;
    }
    g_rx_sem_signaled = false;
    osal_irq_restore(irq);
    return osal_sem_down_timeout(&g_rx_sem, timeout_ms) == OSAL_ETIME;
}

void e528h_uart0_note_rx_valid(uint64_t now_us)
{
    unsigned int irq = osal_irq_lock();
    e528h_bin_rx_err_note_valid(&g_rx_err, now_us);
    osal_irq_restore(irq);
}

uint64_t e528h_uart0_last_rx_us(void)
{
    unsigned int irq = osal_irq_lock();
    uint64_t ts = g_rx_err.last_valid_rx_us;
    osal_irq_restore(irq);
    return ts;
}

bool e528h_uart0_should_fallback(uint64_t now_us)
{
    unsigned int irq = osal_irq_lock();
    bool fallback = e528h_bin_rx_err_should_fallback(&g_rx_err, g_uart0_bin_active, g_uart0_baudrate, now_us,
                                                     E528H_UART0_RX_ERROR_QUIET_US,
                                                     E528H_UART0_RX_ERROR_FALLBACK_COUNT);
    osal_irq_restore(irq);
    return fallback || g_tx_irq_fault;
}

static bool configure_binary_uart(uint32_t baudrate, bool sle_rx)
{
    (void)sle_rx;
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
    bool use_tx_dma = false;
    bool use_rx_dma = false;
#if defined(CONFIG_UART_SUPPORT_DMA)
    if (!g_uart_dma_inited) {
        if (uapi_dma_init() == ERRCODE_SUCC && uapi_dma_open() == ERRCODE_SUCC) {
            g_uart_dma_inited = true;
        }
    }
    use_tx_dma = g_uart_dma_inited;
    use_rx_dma = sle_rx && E528H_BOARD_SLE_RX_DMA && g_uart_dma_inited && g_rx_poll_timer_ready;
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

    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    g_rx_head = 0U;
    g_rx_tail = 0U;
    g_rx_mode = E528H_UART_RX_MODE_OFF;
    e528h_uart_tx_ring_init(&g_tx_ring_ctrl, UART0_TX_RING_SLOTS);
    e528h_uart_stream_ring_reset(&g_stream_ring_ctrl);
    e528h_bin_rx_err_reset(&g_rx_err, now);
    g_stream_host_sink_only = false;
    (void)memset(&g_host_stream_stats, 0, sizeof(g_host_stream_stats));
    g_tx_busy = false;
    g_stream_tx_in_flight = false;
    osal_irq_restore(irq);

    (void)uapi_uart_deinit(UART_BUS_0);
    if (uapi_uart_init(UART_BUS_0, &pins, &attr, &extra_attr, &buf_cfg) != ERRCODE_SUCC) {
        g_uart0_bin_active = false;
        g_uart_tx_dma_active = false;
        g_uart0_baudrate = 115200U;
        at_uart_init();
        return false;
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
                g_uart0_bin_active = false;
                g_uart_tx_dma_active = false;
                g_uart0_baudrate = 115200U;
                at_uart_init();
                return false;
            }
            (void)osal_irq_set_priority(UART_0_IRQN, 5U);
        }
        g_rx_mode = E528H_UART_RX_MODE_IRQ;
        (void)__real_uapi_uart_register_rx_callback(
            UART_BUS_0,
            UART_RX_CONDITION_FULL_OR_SUFFICIENT_DATA_OR_IDLE,
            16U,
            bin_uart_rx_cb);
    }
#else
    g_rx_mode = E528H_UART_RX_MODE_IRQ;
    (void)__real_uapi_uart_register_rx_callback(
        UART_BUS_0,
        UART_RX_CONDITION_FULL_OR_SUFFICIENT_DATA_OR_IDLE,
        16U,
        bin_uart_rx_cb);
#endif
    g_uart0_baudrate = baudrate;
    g_uart_tx_dma_active = use_tx_dma;
    g_tx_irq_fault = false;
    g_uart0_bin_active = true;
    signal_tx_ready();
    return true;
}

bool e528h_uart0_enter_binary(uint32_t baudrate)
{
    return configure_binary_uart(baudrate, false);
}

/* Only called by the RX task after retiring the previous session, before
 * acknowledging NEW_SESSION. Never reset the UART underneath a TX owner. */
bool e528h_uart0_select_sle_rx(bool use_dma)
{
    if (use_dma == e528h_uart0_rx_dma_active()) {
        return true;
    }
    /* Wait outside the producer lock. Recheck atomically before disabling TX:
     * a normal reply may have arrived while we acquired the mutex. */
    uint64_t deadline = uapi_tcxo_get_us() + UART0_TX_DRAIN_TIMEOUT_US;
    do {
        if (e528h_uart_tx_drained(&g_tx_ring_ctrl, &g_stream_ring_ctrl, g_tx_busy, g_stream_tx_in_flight)) {
            (void)osal_mutex_lock(&g_tx_mutex);
            unsigned int irq = osal_irq_lock();
            bool active = g_uart0_bin_active && !g_tx_irq_fault;
            bool idle = active && e528h_uart_tx_drained(&g_tx_ring_ctrl, &g_stream_ring_ctrl, g_tx_busy,
                                                       g_stream_tx_in_flight);
            if (idle) {
                g_uart0_bin_active = false;
            }
            osal_irq_restore(irq);
            if (idle) {
#if defined(CONFIG_UART_SUPPORT_DMA)
                stop_uart0_rx_dma();
#endif
                bool ok = configure_binary_uart(g_uart0_baudrate, use_dma);
                osal_mutex_unlock(&g_tx_mutex);
                return ok;
            }
            osal_mutex_unlock(&g_tx_mutex);
            if (!active) {
                return false;
            }
        }
        osal_msleep(1U);
    } while (uapi_tcxo_get_us() < deadline);
    return false;
}

void e528h_uart0_exit_to_at(void)
{
    uint64_t drain_deadline = uapi_tcxo_get_us() + UART0_TX_DRAIN_TIMEOUT_US;
    while ((g_tx_ring_ctrl.tail != g_tx_ring_ctrl.head || !e528h_uart0_stream_tx_idle()) &&
           uapi_tcxo_get_us() < drain_deadline) {
        osal_msleep(1U);
    }
    if (g_tx_mutex_ready) {
        (void)osal_mutex_lock(&g_tx_mutex);
    }
    unsigned int irq = osal_irq_lock();
    g_uart0_bin_active = false;
    g_stream_ring_ctrl.paused = true;
    osal_irq_restore(irq);

    uint64_t busy_deadline = uapi_tcxo_get_us() + UART0_TX_BUSY_EXIT_TIMEOUT_US;
    while ((g_tx_busy || g_stream_ring_ctrl.writing) && uapi_tcxo_get_us() < busy_deadline) {
        osal_msleep(1U);
    }
    wait_uart0_tx_idle(50U);
#if defined(CONFIG_UART_SUPPORT_DMA)
    stop_uart0_rx_dma();
#endif
    bool wake_tx = false;
    irq = osal_irq_lock();
    g_rx_mode = E528H_UART_RX_MODE_OFF;
    g_uart0_baudrate = 115200U;
    g_uart_tx_dma_active = false;
    e528h_bin_rx_err_reset(&g_rx_err, uapi_tcxo_get_us());
    e528h_uart_tx_ring_reset(&g_tx_ring_ctrl, &wake_tx);
    e528h_uart_stream_ring_reset(&g_stream_ring_ctrl);
    g_rx_head = 0U;
    g_rx_tail = 0U;
    osal_irq_restore(irq);

    if (g_tx_mutex_ready) {
        osal_mutex_unlock(&g_tx_mutex);
    }
    if (wake_tx && g_tx_space_sem_ready) {
        osal_sem_up(&g_tx_space_sem);
    }
    wake_stream_space_waiter();
    at_uart_init();
}

bool e528h_uart0_is_active(void)
{
    return g_uart0_bin_active;
}

uint32_t e528h_uart0_get_baudrate(void)
{
    return g_uart0_baudrate;
}

bool e528h_uart0_rx_dma_active(void)
{
#if defined(CONFIG_UART_SUPPORT_DMA)
    return g_uart_rx_dma_active;
#else
    return false;
#endif
}

typedef struct {
    uint32_t wired;
    uint32_t link;
} sle_reply_generation_t;

static void send_frame_internal(const sle_reply_generation_t *generation, uint8_t type, uint8_t status,
                                uint16_t seq, const uint8_t *payload, uint16_t len)
{
    if (len > DAP_PACKET_SIZE || !g_tx_ready_sem_ready) {
        return;
    }
    while (g_uart0_bin_active) {
        if (g_tx_mutex_ready) {
            (void)osal_mutex_lock(&g_tx_mutex);
        }
        /* Serialize the final generation check with NEW_SESSION's acknowledgement.
         * Recheck after every wait for ring space. */
        if (!g_uart0_bin_active || g_tx_irq_fault || (generation != NULL &&
            (!e528h_dap_bin_wired_session_is_current(generation->wired) ||
             generation->link != e528h_dap_sle_link_generation()))) {
            if (g_tx_mutex_ready) {
                osal_mutex_unlock(&g_tx_mutex);
            }
            return;
        }
        uint32_t head = g_tx_ring_ctrl.head;
        uint32_t tail = g_tx_ring_ctrl.tail;
        if ((head - tail) < UART0_TX_RING_SLOTS) {
            uart0_tx_slot_t *slot = &g_tx_ring[head & UART0_TX_RING_MASK];
            slot->len = e528h_bin_encode_frame(slot->data, type, status, seq, payload, len);
            __asm__ volatile("" ::: "memory");
            g_tx_ring_ctrl.head = head + 1U;
            if (g_tx_mutex_ready) {
                osal_mutex_unlock(&g_tx_mutex);
            }
            signal_tx_ready();
            return;
        }
        unsigned int irq = osal_irq_lock();
        bool need_wait = e528h_uart_tx_ring_try_wait(&g_tx_ring_ctrl);
        osal_irq_restore(irq);
        if (g_tx_mutex_ready) {
            osal_mutex_unlock(&g_tx_mutex);
        }
        if (!need_wait) {
            continue;
        }
        if (g_tx_space_sem_ready) {
            (void)osal_sem_down_timeout(&g_tx_space_sem, 5U);
        } else {
            osal_msleep(1U);
        }
    }
}

void e528h_uart0_send_frame(uint8_t type, uint8_t status, uint16_t seq, const uint8_t *payload, uint16_t len)
{
    send_frame_internal(NULL, type, status, seq, payload, len);
}

void e528h_uart0_send_sle_reply(uint32_t wired_gen, uint32_t link_gen, uint8_t type, uint16_t seq,
                                const uint8_t *payload, uint16_t len)
{
    const sle_reply_generation_t generation = { wired_gen, link_gen };
    send_frame_internal(&generation, type, E528H_BIN_STATUS_OK, seq, payload, len);
}

bool e528h_uart0_write_bridge(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0U || g_uart0_bin_active) {
        return false;
    }
    uint32_t tx_lock = uart_porting_lock(UART_BUS_0);
    if (g_uart0_bin_active) {
        uart_porting_unlock(UART_BUS_0, tx_lock);
        return false;
    }
    bool ok = false;
    if (g_uart_tx_done_sem_ready) {
        while (osal_sem_down_timeout(&g_uart_tx_done_sem, 0U) == OSAL_SUCCESS) {
        }
        uint32_t cookie = e528h_uart_tx_int_alloc_cookie(&g_tx_int);
        e528h_uart_tx_int_arm_wait(&g_tx_int, cookie);
        if (uapi_uart_write_int(UART_BUS_0, data, len, (void *)(uintptr_t)cookie, uart0_tx_done_cb) == ERRCODE_SUCC) {
            uint64_t deadline = uapi_tcxo_get_us() + 250000ULL;
            while (!e528h_uart_tx_int_is_reached(&g_tx_int, cookie) && uapi_tcxo_get_us() < deadline) {
                (void)osal_sem_down_timeout(&g_uart_tx_done_sem, 50U);
            }
            ok = e528h_uart_tx_int_is_reached(&g_tx_int, cookie);
            e528h_uart_tx_int_arm_wait(&g_tx_int, 0U);
            uart_porting_unlock(UART_BUS_0, tx_lock);
            return ok;
        }
        e528h_uart_tx_int_arm_wait(&g_tx_int, 0U);
    }
    ok = (uapi_uart_write(UART_BUS_0, data, len, 0) == (int32_t)len);
    uart_porting_unlock(UART_BUS_0, tx_lock);
    return ok;
}

bool e528h_uart0_stream_push_sle(uint16_t seq, const uint8_t *payload, uint16_t len, uint16_t expected_sid)
{
    if (payload == NULL || len < 4U || len > E528H_STREAM_MAX_PAYLOAD) {
        return false;
    }
    uint64_t now = uapi_tcxo_get_us();
    uint16_t sid = e528h_get_u16_le(payload + 2U);
    uint32_t slot_idx = 0U;
    uint32_t epoch = 0U;

    unsigned int irq = osal_irq_lock();
    if (!g_uart0_bin_active || g_tx_irq_fault || sid == 0U || sid != expected_sid) {
        if (g_uart0_bin_active && (sid == 0U || sid != expected_sid)) {
            g_host_stream_stats.sle_rx_sid_rejected++;
        }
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
    if (sink_only) {
        e528h_uart_stream_observe(&g_host_stream_stats.evidence, seq, payload, len);
    }
    bool reserved = !sink_only && e528h_uart_stream_ring_reserve(&g_stream_ring_ctrl, &slot_idx, &epoch);
    if (!sink_only && !reserved) {
        g_host_stream_stats.uart_tx_drops++;
    }
    osal_irq_restore(irq);

    if (sink_only) {
        return true;
    }
    if (!reserved) {
        return false;
    }

    /* Copy stream batch payload outside irq_lock to prevent TIMER_2 jitter (FW-M8). */
    uart0_stream_slot_t *slot = &g_stream_tx_ring[slot_idx & UART0_STREAM_RING_MASK];
    slot->seq = seq;
    slot->len = len;
    (void)memcpy(slot->raw + E528H_BIN_HEADER_SIZE, payload, len);
    __asm__ volatile("" ::: "memory");

    irq = osal_irq_lock();
    bool committed = e528h_uart_stream_ring_commit(&g_stream_ring_ctrl, slot_idx, epoch, g_uart0_bin_active);
    if (!committed) {
        g_host_stream_stats.uart_tx_drops++;
    }
    osal_irq_restore(irq);

    if (committed) {
        signal_tx_ready();
    }
    return committed;
}

bool e528h_uart0_stream_send_wired(uint16_t seq, const uint8_t *payload, uint16_t len,
                                   const volatile bool *abort_flag)
{
    if (payload == NULL || len < 4U || len > E528H_STREAM_MAX_PAYLOAD) {
        return false;
    }
    uint64_t deadline = uapi_tcxo_get_us() + 80000ULL;
    for (;;) {
        uint32_t slot_idx = 0U;
        uint32_t epoch = 0U;
        unsigned int irq = osal_irq_lock();
        if (!g_uart0_bin_active || g_tx_irq_fault || g_stream_ring_ctrl.paused ||
            (abort_flag != NULL && *abort_flag)) {
            osal_irq_restore(irq);
            return false;
        }
        bool reserved = e528h_uart_stream_ring_reserve(&g_stream_ring_ctrl, &slot_idx, &epoch);
        if (!reserved) {
            g_stream_ring_ctrl.space_waiter = true;
            osal_irq_restore(irq);

            if (uapi_tcxo_get_us() >= deadline) {
                irq = osal_irq_lock();
                g_stream_ring_ctrl.space_waiter = false;
                g_host_stream_stats.uart_tx_drops++;
                osal_irq_restore(irq);
                return false;
            }
            if (g_stream_space_sem_ready) {
                (void)osal_sem_down_timeout(&g_stream_space_sem, 5U);
            } else {
                osal_msleep(1U);
            }
            continue;
        }
        osal_irq_restore(irq);

        /* Copy payload with interrupts enabled (FW-M8). */
        uart0_stream_slot_t *slot = &g_stream_tx_ring[slot_idx & UART0_STREAM_RING_MASK];
        slot->seq = seq;
        slot->len = len;
        (void)memcpy(slot->raw + E528H_BIN_HEADER_SIZE, payload, len);
        __asm__ volatile("" ::: "memory");

        irq = osal_irq_lock();
        bool still_ok = g_uart0_bin_active && !(abort_flag != NULL && *abort_flag);
        bool committed = e528h_uart_stream_ring_commit(&g_stream_ring_ctrl, slot_idx, epoch, still_ok);
        if (committed && g_host_stream_stats.session_id == 0U) {
            g_host_stream_stats.session_id = e528h_get_u16_le(payload + 2U);
        }
        osal_irq_restore(irq);
        if (committed) {
            signal_tx_ready();
        }
        return committed;
    }
}

void e528h_uart0_stream_reset(void)
{
    unsigned int irq = osal_irq_lock();
    (void)memset(&g_host_stream_stats, 0, sizeof(g_host_stream_stats));
    g_stream_ring_ctrl.paused = false;
    osal_irq_restore(irq);
}

void e528h_uart0_stream_abort(void)
{
    unsigned int irq = osal_irq_lock();
    g_stream_ring_ctrl.paused = true;
    osal_irq_restore(irq);
    wake_stream_space_waiter();
    signal_tx_ready();
}

bool e528h_uart0_stream_tx_idle(void)
{
    unsigned int irq = osal_irq_lock();
    bool idle = (g_stream_ring_ctrl.tail == g_stream_ring_ctrl.head) && !g_stream_tx_in_flight &&
                !g_stream_ring_ctrl.writing;
    osal_irq_restore(irq);
    return idle;
}

bool e528h_uart0_stream_drain(uint32_t timeout_us)
{
    uint64_t deadline = uapi_tcxo_get_us() + timeout_us;
    while (!e528h_uart0_stream_tx_idle() && uapi_tcxo_get_us() < deadline) {
        osal_msleep(1U);
    }
    return e528h_uart0_stream_tx_idle();
}

void e528h_uart0_host_stream_set_session_id(uint16_t session_id)
{
    unsigned int irq = osal_irq_lock();
    g_host_stream_stats.session_id = session_id;
    osal_irq_restore(irq);
}

void e528h_uart0_host_stream_set_sink_only(bool sink_only)
{
    unsigned int irq = osal_irq_lock();
    g_stream_host_sink_only = sink_only;
    osal_irq_restore(irq);
}

void e528h_uart0_host_stream_reset_stats(void)
{
    unsigned int irq = osal_irq_lock();
    uint16_t session_id = g_host_stream_stats.session_id;
    (void)memset(&g_host_stream_stats, 0, sizeof(g_host_stream_stats));
    g_host_stream_stats.session_id = session_id;
    osal_irq_restore(irq);
}

uint32_t e528h_uart0_host_stream_uart_tx_drops(void)
{
    unsigned int irq = osal_irq_lock();
    uint32_t drops = g_host_stream_stats.uart_tx_drops;
    osal_irq_restore(irq);
    return drops;
}

uint16_t e528h_uart0_host_stream_build_stats(uint8_t out[E528H_UART0_HOST_STATS_PAYLOAD_SIZE])
{
    uart0_host_stream_stats_t snap;
    uint32_t ring_used;
    bool sink_only;
    unsigned int irq = osal_irq_lock();
    snap = g_host_stream_stats;
    ring_used = g_stream_ring_ctrl.head - g_stream_ring_ctrl.tail;
    sink_only = g_stream_host_sink_only;
    osal_irq_restore(irq);

    (void)memset(out, 0, E528H_UART0_HOST_STATS_PAYLOAD_SIZE);
    out[0] = sink_only ? 1U : 0U;
    out[1] = (uint8_t)(ring_used > 255U ? 255U : ring_used);
    e528h_put_u16_le(out + 2U, snap.session_id);
    e528h_put_u32_le(out + 4U, snap.sle_rx_frames);
    e528h_put_u32_le(out + 8U, snap.sle_rx_bytes);
    e528h_put_u32_le(out + 12U, snap.sle_rx_seq_gaps);
    e528h_put_u32_le(out + 16U, snap.uart_tx_frames);
    e528h_put_u32_le(out + 20U, snap.uart_tx_drops);
    e528h_put_u32_le(out + 24U, snap.sle_rx_last_frame_len);
    e528h_put_u32_le(out + 28U, snap.sle_rx_sid_rejected);
    e528h_put_u64_le(out + 32U, snap.sle_rx_first_us);
    e528h_put_u64_le(out + 40U, snap.sle_rx_last_us);
    if (!sink_only) {
        return 48U;
    }
    /* Keep the legacy 48-byte prefix unchanged. IDX1 follows only for Host-only streams. */
    (void)memcpy(out + 48U, "IDX1", 4U);
    e528h_put_u32_le(out + 52U, snap.evidence.first_frame);
    e528h_put_u32_le(out + 56U, snap.evidence.last_frame);
    e528h_put_u32_le(out + 60U, snap.evidence.first_sample);
    e528h_put_u32_le(out + 64U, snap.evidence.end_sample);
    e528h_put_u32_le(out + 68U, snap.evidence.samples);
    e528h_put_u32_le(out + 72U, snap.evidence.discontinuities);
    return E528H_UART0_HOST_STATS_PAYLOAD_SIZE;
}

bool e528h_uart0_init(void)
{
    e528h_uart_tx_int_init(&g_tx_int);
    e528h_uart_tx_ring_init(&g_tx_ring_ctrl, UART0_TX_RING_SLOTS);
    e528h_uart_stream_ring_init(&g_stream_ring_ctrl, UART0_STREAM_RING_SLOTS);
    e528h_bin_rx_err_reset(&g_rx_err, 0ULL);

    if (osal_mutex_init(&g_tx_mutex) == OSAL_SUCCESS) {
        g_tx_mutex_ready = true;
    }
    if (osal_sem_init(&g_rx_sem, 0) != OSAL_SUCCESS) {
        osal_printk("E528H BIN DAP: could not create rx semaphore\r\n");
        return false;
    }
    g_rx_sem_ready = true;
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
    if (E528H_BOARD_SLE_RX_DMA && uapi_timer_create(TIMER_INDEX_1, &g_rx_poll_timer) == ERRCODE_SUCC) {
        g_rx_poll_timer_ready = true;
    }
    if (!g_tx_mutex_ready || !g_tx_ready_sem_ready) {
        osal_printk("E528H BIN DAP: could not initialize UART0 sync\r\n");
        return false;
    }

    osal_kthread_lock();
    osal_task *uart_tx_task_handle = osal_kthread_create(uart0_tx_task, NULL, "E528hUartTx", 0x1000);
    if (uart_tx_task_handle != NULL) {
        /* Above bt_sdk/bt_service (12) so 15 us DMA re-arm never starves the 64 B UART TX FIFO. */
        osal_kthread_set_priority(uart_tx_task_handle, 11);
        osal_kfree(uart_tx_task_handle);
    } else {
        osal_printk("E528H BIN DAP: could not start uart tx worker\r\n");
    }
    osal_kthread_unlock();
    return uart_tx_task_handle != NULL;
}
