/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/uart_bridge.h"

#include <string.h>
#include "board/resources.h"
#include "e528h_dap_transport.h"
#include "soc_osal.h"
#include "tcxo.h"
#include "transport/uart0.h"
#include "transport/uart_bridge_state.h"

_Static_assert((uint32_t)E528H_BOARD_UART2_BUS == (uint32_t)UART_BUS_2, "Target UART bus mismatch");

#define UART_BRIDGE_DRV_RX_SIZE 512U
#define UART_BRIDGE_RING_SIZE 1024U
#define UART_BRIDGE_CHUNK_SIZE 256U

_Static_assert(UART_BRIDGE_CHUNK_SIZE <= E528H_UART_BRIDGE_SLE_CHUNK_MAX,
               "Bridge chunk must fit SLE UART frame limit");

static uint8_t g_uart2_drv_rx_buf[UART_BRIDGE_DRV_RX_SIZE];
static uint8_t g_uart0_idle_rx_storage[UART_BRIDGE_RING_SIZE];
static uint8_t g_uart2_rx_storage[UART_BRIDGE_RING_SIZE];
static uint8_t g_sle_to_uart0_storage[UART_BRIDGE_RING_SIZE];
static uint8_t g_sle_to_uart2_storage[UART_BRIDGE_RING_SIZE];

static e528h_byte_ring_t g_uart0_idle_rx_ring;
static e528h_byte_ring_t g_uart2_rx_ring;
static e528h_byte_ring_t g_sle_to_uart0_ring;
static e528h_byte_ring_t g_sle_to_uart2_ring;

static e528h_uart0_splitter_t g_splitter;
static e528h_uart_bridge_policy_t g_policy;

static volatile uart_rx_callback_t g_sdk_at_rx_cb;
static volatile bool g_bridge_ready;
static volatile bool g_uart2_hw_open;
static volatile bool g_wake_signaled;

static uint8_t g_step_buf[UART_BRIDGE_CHUNK_SIZE];

typedef struct {
    e528h_uart_bridge_routes_t routes;
    uint64_t now_us;
} bridge_split_ctx_t;

void e528h_uart_bridge_wake(void)
{
    unsigned int irq = osal_irq_lock();
    bool need_wake = !g_wake_signaled;
    if (need_wake) {
        g_wake_signaled = true;
    }
    osal_irq_restore(irq);
    if (need_wake) {
        e528h_uart0_rx_wake();
    }
}

static void uart0_idle_rx_cb(const void *buffer, uint16_t length, bool error)
{
    uart_rx_callback_t sdk_cb = g_sdk_at_rx_cb;
    if (!g_bridge_ready || e528h_dap_mode() == E528H_MODE_WIFI ||
        e528h_dap_bin_is_active() || e528h_dap_bin_enter_pending()) {
        if (sdk_cb != NULL) {
            sdk_cb(buffer, length, error);
        }
        return;
    }
    if (error || buffer == NULL || length == 0U) {
        return;
    }
    if (e528h_byte_ring_push(&g_uart0_idle_rx_ring, (const uint8_t *)buffer, length) > 0U) {
        e528h_uart_bridge_wake();
    }
}

static void uart2_rx_cb(const void *buffer, uint16_t length, bool error)
{
    /* Drop framing/break errors (e.g. unpowered target holding TX low) to avoid spurious noise. */
    if (!g_uart2_hw_open || error || buffer == NULL || length == 0U) {
        return;
    }
    if (e528h_byte_ring_push(&g_uart2_rx_ring, (const uint8_t *)buffer, length) > 0U) {
        e528h_uart_bridge_wake();
    }
}

uart_rx_callback_t e528h_uart_bridge_intercept_at_rx(uart_rx_callback_t sdk_cb)
{
    if (sdk_cb == NULL || sdk_cb == uart0_idle_rx_cb) {
        return sdk_cb;
    }
    g_sdk_at_rx_cb = sdk_cb;
    return uart0_idle_rx_cb;
}

static void uart2_close_hw(void)
{
    if (!g_uart2_hw_open) {
        return;
    }
    g_uart2_hw_open = false;
    uint64_t deadline = uapi_tcxo_get_us() + 10000ULL;
    while (uapi_uart_has_pending_transmissions(UART_BUS_2) && uapi_tcxo_get_us() < deadline) {
        uapi_tcxo_delay_us(50U);
    }
    (void)uapi_uart_deinit(UART_BUS_2);
    e528h_dap_gpio_config_uart2(false);
    e528h_byte_ring_reset(&g_uart2_rx_ring);
    e528h_byte_ring_reset(&g_sle_to_uart2_ring);
}

static void uart2_open_hw(void)
{
    if (g_uart2_hw_open) {
        return;
    }
    e528h_dap_gpio_config_uart2(true);
    uart_pin_config_t pins = {
        .tx_pin = E528H_BOARD_PIN_UART2_TX,
        .rx_pin = E528H_BOARD_PIN_UART2_RX,
        .cts_pin = PIN_NONE,
        .rts_pin = PIN_NONE,
    };
    uart_attr_t attr = {
        .baud_rate = E528H_UART_BRIDGE_BAUD,
        .data_bits = UART_DATA_BIT_8,
        .stop_bits = UART_STOP_BIT_1,
        .parity = UART_PARITY_NONE,
    };
    uart_extra_attr_t extra_attr = {
        .tx_dma_enable = false,
        .tx_int_threshold = UART_FIFO_INT_TX_LEVEL_1_4,
        .rx_dma_enable = false,
        .rx_int_threshold = UART_FIFO_INT_RX_LEVEL_1_CHARACTER,
    };
    uart_buffer_config_t buf_cfg = {
        .rx_buffer_size = sizeof(g_uart2_drv_rx_buf),
        .rx_buffer = g_uart2_drv_rx_buf,
    };
    (void)uapi_uart_deinit(UART_BUS_2);
    if (uapi_uart_init(UART_BUS_2, &pins, &attr, &extra_attr, &buf_cfg) != ERRCODE_SUCC) {
        e528h_dap_gpio_config_uart2(false);
        return;
    }
    if (uapi_uart_register_rx_callback(UART_BUS_2, UART_RX_CONDITION_FULL_OR_SUFFICIENT_DATA_OR_IDLE, 16U,
                                       uart2_rx_cb) != ERRCODE_SUCC) {
        (void)uapi_uart_deinit(UART_BUS_2);
        e528h_dap_gpio_config_uart2(false);
        return;
    }
    e528h_byte_ring_reset(&g_uart2_rx_ring);
    g_uart2_hw_open = true;
}

static void uart2_write_bytes(const uint8_t *data, uint16_t len)
{
    if (!g_uart2_hw_open || data == NULL || len == 0U) {
        return;
    }
    (void)uapi_uart_write(UART_BUS_2, data, len, 0);
}

static void uart0_write_bridge_bytes(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0U) {
        return;
    }
    if (e528h_uart0_write_bridge(data, len)) {
        e528h_uart_bridge_policy_note_uart0_tx(&g_policy, data, len);
    }
}

static e528h_uart_bridge_routes_t eval_current_routes(uint64_t now_us)
{
    e528h_uart_bridge_policy_t pol_snap;
    unsigned int irq = osal_irq_lock();
    pol_snap = g_policy;
    osal_irq_restore(irq);

    return e528h_uart_bridge_eval_routes(&pol_snap,
                                         e528h_dap_mode(),
                                         e528h_dap_bin_is_active() || e528h_dap_bin_enter_pending(),
                                         e528h_dap_port_owner(),
                                         e528h_dap_stream_running_sink(),
                                         e528h_dap_mode_changing(),
                                         e528h_dap_sle_link_ready(),
                                         now_us);
}

static void split_on_at_begin(void *ctx_ptr)
{
    bridge_split_ctx_t *ctx = (bridge_split_ctx_t *)ctx_ptr;
    bool need_nl = false;
    bool send_pause = false;
    bool sle_ready = (e528h_dap_mode() == E528H_MODE_SLE) && e528h_dap_sle_link_ready();

    unsigned int irq = osal_irq_lock();
    e528h_uart_bridge_policy_note_at(&g_policy, ctx->now_us);
    need_nl = e528h_uart_bridge_policy_take_newline_needed(&g_policy);
    if (sle_ready && !g_policy.peer_pause_sent) {
        g_policy.peer_pause_sent = true;
        send_pause = true;
    }
    osal_irq_restore(irq);

    e528h_byte_ring_reset(&g_uart2_rx_ring);
    e528h_byte_ring_reset(&g_sle_to_uart0_ring);
    if (need_nl) {
        static const uint8_t crlf[2] = { '\r', '\n' };
        (void)e528h_uart0_write_bridge(crlf, sizeof(crlf));
    }
    if (send_pause) {
        (void)e528h_dap_sle_send_uart_ctrl(SLE_UART_CTRL_PAUSE);
    }
    ctx->routes = eval_current_routes(ctx->now_us);
}

static void split_emit_at(void *ctx_ptr, const uint8_t *data, uint16_t len)
{
    bridge_split_ctx_t *ctx = (bridge_split_ctx_t *)ctx_ptr;
    unsigned int irq = osal_irq_lock();
    e528h_uart_bridge_policy_note_at(&g_policy, ctx->now_us);
    osal_irq_restore(irq);

    uart_rx_callback_t sdk_cb = g_sdk_at_rx_cb;
    if (sdk_cb != NULL && data != NULL && len > 0U) {
        sdk_cb(data, len, false);
    }
}

static void split_emit_pass(void *ctx_ptr, const uint8_t *data, uint16_t len)
{
    bridge_split_ctx_t *ctx = (bridge_split_ctx_t *)ctx_ptr;
    if (data == NULL || len == 0U) {
        return;
    }
    if (ctx->routes.uart0_rx_route == E528H_UART_ROUTE_LOCAL) {
        uart2_write_bytes(data, len);
    } else if (ctx->routes.uart0_rx_route == E528H_UART_ROUTE_SLE) {
        uint16_t offset = 0U;
        while (offset < len) {
            uint16_t chunk = (uint16_t)(len - offset);
            if (chunk > E528H_UART_BRIDGE_SLE_CHUNK_MAX) {
                chunk = E528H_UART_BRIDGE_SLE_CHUNK_MAX;
            }
            (void)e528h_dap_sle_send_uart_data(SLE_UART_DIR_FROM_UART0, data + offset, chunk);
            offset = (uint16_t)(offset + chunk);
        }
    }
}

static const e528h_uart0_splitter_cbs_t g_split_cbs = {
    .on_at_begin = split_on_at_begin,
    .emit_at = split_emit_at,
    .emit_pass = split_emit_pass,
};

void e528h_uart_bridge_init(void)
{
    e528h_byte_ring_init(&g_uart0_idle_rx_ring, g_uart0_idle_rx_storage, sizeof(g_uart0_idle_rx_storage));
    e528h_byte_ring_init(&g_uart2_rx_ring, g_uart2_rx_storage, sizeof(g_uart2_rx_storage));
    e528h_byte_ring_init(&g_sle_to_uart0_ring, g_sle_to_uart0_storage, sizeof(g_sle_to_uart0_storage));
    e528h_byte_ring_init(&g_sle_to_uart2_ring, g_sle_to_uart2_storage, sizeof(g_sle_to_uart2_storage));
    e528h_uart0_splitter_init(&g_splitter);
    e528h_uart_bridge_policy_init(&g_policy);
    e528h_dap_gpio_config_uart2(false);
    g_bridge_ready = true;
}

void e528h_uart_bridge_step(uint32_t *next_wait_ms_out)
{
    if (!g_bridge_ready) {
        if (next_wait_ms_out != NULL) {
            *next_wait_ms_out = 200U;
        }
        return;
    }

    unsigned int irq = osal_irq_lock();
    g_wake_signaled = false;
    osal_irq_restore(irq);

    uint64_t now = uapi_tcxo_get_us();
    bridge_split_ctx_t ctx = {
        .routes = eval_current_routes(now),
        .now_us = now,
    };

    if (ctx.routes.uart2_hw_wanted) {
        uart2_open_hw();
    } else {
        uart2_close_hw();
    }

    /* 1. Drain UART0 idle RX bytes through the AT+E5/AT+RST prefix splitter. */
    for (;;) {
        uint32_t n = e528h_byte_ring_pop(&g_uart0_idle_rx_ring, g_step_buf, sizeof(g_step_buf));
        if (n == 0U) {
            break;
        }
        ctx.now_us = uapi_tcxo_get_us();
        e528h_uart0_splitter_feed(&g_splitter, g_step_buf, (uint16_t)n, ctx.now_us, &g_split_cbs, &ctx);
    }
    ctx.now_us = uapi_tcxo_get_us();
    e528h_uart0_splitter_poll(&g_splitter, ctx.now_us, &g_split_cbs, &ctx);

    /* Re-evaluate routes after processing any AT prefix that may have armed the guard window. */
    ctx.now_us = uapi_tcxo_get_us();
    ctx.routes = eval_current_routes(ctx.now_us);

    /* 2. Drain local UART2 RX (Target MCU -> local UART0 TX or SLE peer UART0 TX). */
    for (;;) {
        uint32_t n = e528h_byte_ring_pop(&g_uart2_rx_ring, g_step_buf, sizeof(g_step_buf));
        if (n == 0U) {
            break;
        }
        if (ctx.routes.uart2_rx_route == E528H_UART_ROUTE_LOCAL) {
            uart0_write_bridge_bytes(g_step_buf, (uint16_t)n);
        } else if (ctx.routes.uart2_rx_route == E528H_UART_ROUTE_SLE) {
            (void)e528h_dap_sle_send_uart_data(SLE_UART_DIR_FROM_UART2, g_step_buf, (uint16_t)n);
        }
    }

    /* 3. Drain SLE -> local UART0 TX (remote Target MCU -> local PC). */
    for (;;) {
        uint32_t n = e528h_byte_ring_pop(&g_sle_to_uart0_ring, g_step_buf, sizeof(g_step_buf));
        if (n == 0U) {
            break;
        }
        if (ctx.routes.uart0_tx_from_bridge_allowed) {
            uart0_write_bridge_bytes(g_step_buf, (uint16_t)n);
        }
    }

    /* 4. Drain SLE -> local UART2 TX (remote PC -> local Target MCU). */
    for (;;) {
        uint32_t n = e528h_byte_ring_pop(&g_sle_to_uart2_ring, g_step_buf, sizeof(g_step_buf));
        if (n == 0U) {
            break;
        }
        if (ctx.routes.sle_to_uart2_allowed && g_uart2_hw_open) {
            uart2_write_bytes(g_step_buf, (uint16_t)n);
        }
    }

    /* 5. If an AT guard previously paused the SLE peer without entering binary mode, resume once quiet. */
    bool send_resume = false;
    bool at_muted = false;
    bool remote_paused = false;
    bool peer_paused = false;
    now = uapi_tcxo_get_us();
    bool busy = e528h_dap_bin_is_active() || e528h_dap_bin_enter_pending() ||
                e528h_dap_port_owner() != E528H_DAP_NONE ||
                e528h_dap_stream_running_sink() != E528H_DAP_NONE ||
                e528h_dap_mode_changing();
    irq = osal_irq_lock();
    at_muted = e528h_uart_bridge_policy_at_muted(&g_policy, now);
    remote_paused = e528h_uart_bridge_policy_remote_paused(&g_policy, now);
    if (g_policy.peer_pause_sent && !busy && !at_muted) {
        g_policy.peer_pause_sent = false;
        send_resume = true;
    }
    peer_paused = g_policy.peer_pause_sent;
    osal_irq_restore(irq);

    if (send_resume && e528h_dap_mode() == E528H_MODE_SLE && e528h_dap_sle_link_ready()) {
        (void)e528h_dap_sle_send_uart_ctrl(SLE_UART_CTRL_RESUME);
    }

    if (next_wait_ms_out != NULL) {
        if (e528h_byte_ring_has_data(&g_uart0_idle_rx_ring) || e528h_byte_ring_has_data(&g_uart2_rx_ring) ||
            e528h_byte_ring_has_data(&g_sle_to_uart0_ring) || e528h_byte_ring_has_data(&g_sle_to_uart2_ring)) {
            *next_wait_ms_out = 0U;
        } else if (e528h_uart0_splitter_pending_timeout(&g_splitter)) {
            *next_wait_ms_out = 10U;
        } else if (at_muted || remote_paused || peer_paused) {
            *next_wait_ms_out = 50U;
        } else {
            *next_wait_ms_out = 200U;
        }
    }
}

void e528h_uart_bridge_on_bin_enter(void)
{
    uart2_close_hw();
    e528h_uart0_splitter_reset(&g_splitter);
    e528h_byte_ring_reset(&g_uart0_idle_rx_ring);
    e528h_byte_ring_reset(&g_sle_to_uart0_ring);

    bool send_pause = false;
    bool sle_ready = (e528h_dap_mode() == E528H_MODE_SLE) && e528h_dap_sle_link_ready();
    unsigned int irq = osal_irq_lock();
    g_policy.uart0_tx_needs_newline = false;
    if (sle_ready && !g_policy.peer_pause_sent) {
        g_policy.peer_pause_sent = true;
        send_pause = true;
    }
    osal_irq_restore(irq);

    if (send_pause) {
        (void)e528h_dap_sle_send_uart_ctrl(SLE_UART_CTRL_PAUSE);
    }
}

void e528h_uart_bridge_on_bin_exit(void)
{
    e528h_uart0_splitter_reset(&g_splitter);
    e528h_byte_ring_reset(&g_uart0_idle_rx_ring);
    e528h_byte_ring_reset(&g_sle_to_uart0_ring);

    bool send_resume = false;
    unsigned int irq = osal_irq_lock();
    g_policy.at_guard_until_us = 0ULL;
    g_policy.uart0_tx_needs_newline = false;
    if (g_policy.peer_pause_sent) {
        g_policy.peer_pause_sent = false;
        send_resume = true;
    }
    osal_irq_restore(irq);

    if (send_resume && e528h_dap_mode() == E528H_MODE_SLE && e528h_dap_sle_link_ready()) {
        (void)e528h_dap_sle_send_uart_ctrl(SLE_UART_CTRL_RESUME);
    }
    e528h_uart_bridge_wake();
}

void e528h_uart_bridge_on_sle_data(uint32_t dir_flag, const uint8_t *data, uint16_t len)
{
    if (!g_bridge_ready || data == NULL || len == 0U || e528h_dap_mode() != E528H_MODE_SLE) {
        return;
    }
    if (dir_flag == SLE_UART_DIR_FROM_UART2) {
        if (!e528h_dap_bin_is_active() && !e528h_dap_bin_enter_pending() &&
            e528h_byte_ring_push(&g_sle_to_uart0_ring, data, len) > 0U) {
            e528h_uart_bridge_wake();
        }
    } else if (dir_flag == SLE_UART_DIR_FROM_UART0) {
        if (g_uart2_hw_open && e528h_byte_ring_push(&g_sle_to_uart2_ring, data, len) > 0U) {
            e528h_uart_bridge_wake();
        }
    }
}

void e528h_uart_bridge_on_sle_ctrl(uint32_t ctrl_op)
{
    if (!g_bridge_ready) {
        return;
    }
    if (ctrl_op == SLE_UART_CTRL_PAUSE || ctrl_op == SLE_UART_CTRL_RESUME) {
        unsigned int irq = osal_irq_lock();
        e528h_uart_bridge_policy_on_sle_ctrl(&g_policy, ctrl_op == SLE_UART_CTRL_PAUSE);
        osal_irq_restore(irq);
        e528h_uart_bridge_wake();
    }
}

void e528h_uart_bridge_on_remote_dap_activity(void)
{
    if (!g_bridge_ready) {
        return;
    }
    uint64_t now = uapi_tcxo_get_us();
    unsigned int irq = osal_irq_lock();
    e528h_uart_bridge_policy_on_remote_dap(&g_policy, now);
    osal_irq_restore(irq);
    e528h_uart_bridge_wake();
}

void e528h_uart_bridge_on_sle_disconnect(void)
{
    unsigned int irq = osal_irq_lock();
    e528h_uart_bridge_policy_on_sle_disconnect(&g_policy);
    osal_irq_restore(irq);
    e528h_byte_ring_reset(&g_sle_to_uart0_ring);
    e528h_byte_ring_reset(&g_sle_to_uart2_ring);
    if (g_bridge_ready) {
        e528h_uart_bridge_wake();
    }
}

bool e528h_uart_bridge_suppress_logs(void)
{
    e528h_mode_t mode = e528h_mode_normalize((uint8_t)e528h_dap_mode());
    return g_bridge_ready && (mode == E528H_MODE_WIRED || mode == E528H_MODE_SLE);
}
