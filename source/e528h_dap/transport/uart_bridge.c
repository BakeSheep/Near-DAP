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
#define UART_BRIDGE_UART_CHUNK_SIZE 128U
#define UART_BRIDGE_SLE_U0_MAX_RETRIES 5U

_Static_assert(UART_BRIDGE_CHUNK_SIZE <= E528H_UART_BRIDGE_SLE_CHUNK_MAX,
               "Bridge chunk must fit SLE UART frame limit");
_Static_assert(UART_BRIDGE_UART_CHUNK_SIZE <= UART_BRIDGE_CHUNK_SIZE,
               "UART step chunk must fit shared step buffer");

static uint8_t g_uart2_drv_rx_buf[UART_BRIDGE_DRV_RX_SIZE];
static uint8_t g_uart0_idle_rx_storage[UART_BRIDGE_RING_SIZE];
static uint8_t g_uart2_rx_storage[UART_BRIDGE_RING_SIZE];
static uint8_t g_sle_to_uart0_storage[UART_BRIDGE_RING_SIZE];
static uint8_t g_uart2_tx_storage[UART_BRIDGE_RING_SIZE];

static e528h_byte_ring_t g_uart0_idle_rx_ring;
static e528h_byte_ring_t g_uart2_rx_ring;
static e528h_byte_ring_t g_sle_to_uart0_ring;
static e528h_byte_ring_t g_uart2_tx_ring;

static e528h_uart0_splitter_t g_splitter;
static e528h_uart_bridge_policy_t g_policy;

static volatile uart_rx_callback_t g_sdk_at_rx_cb;
static volatile bool g_bridge_ready;
static volatile bool g_uart2_hw_open;
static volatile bool g_uart2_tx_busy;
static volatile bool g_uart2_tx_submitting;
static volatile bool g_wake_signaled;
static volatile bool g_sle_rings_reset_pending;

static uint8_t g_step_buf[UART_BRIDGE_CHUNK_SIZE];
static uint8_t g_uart2_tx_buf[UART_BRIDGE_UART_CHUNK_SIZE];
static uint8_t g_sle_u0_tx_buf[UART_BRIDGE_CHUNK_SIZE];
static uint16_t g_sle_u0_tx_len;
static uint8_t g_sle_u0_tx_retries;

typedef struct {
    e528h_uart_bridge_routes_t routes;
    uint64_t now_us;
    bool sle_tx_backpressure;
    bool sle_ctrl_retry;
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
    if (!g_bridge_ready) {
        uart_rx_callback_t sdk_cb = g_sdk_at_rx_cb;
        if (sdk_cb != NULL) {
            sdk_cb(buffer, length, error);
        }
        return;
    }
    /* Once the bridge is active, E528hDapBin is the sole caller of g_sdk_at_rx_cb across all modes
     * (including WIFI) so SDK at_channel.c is never re-entered concurrently from ISR and task context. */
    if (e528h_dap_bin_is_active() || e528h_dap_bin_enter_pending() || error || buffer == NULL || length == 0U) {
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

#if defined(CONFIG_UART_SUPPORT_TX_INT) || defined(NEAR_DAP_HOST_TEST)
static void uart2_tx_done_cb(const void *buffer, uint32_t length, const void *params)
{
    (void)buffer;
    (void)length;
    (void)params;
    g_uart2_tx_busy = false;
    if (!g_uart2_tx_submitting) {
        e528h_uart_bridge_wake();
    }
}
#endif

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
    uint64_t deadline = uapi_tcxo_get_us() + 25000ULL;
    while ((g_uart2_tx_busy || uapi_uart_has_pending_transmissions(UART_BUS_2)) && uapi_tcxo_get_us() < deadline) {
        osal_msleep(1U);
    }
    (void)uapi_uart_deinit(UART_BUS_2);
    e528h_dap_gpio_config_uart2(false);
    g_uart2_tx_busy = false;
    e528h_byte_ring_reset(&g_uart2_rx_ring);
    e528h_byte_ring_reset(&g_uart2_tx_ring);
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
    /* RX 1/4 FIFO (16 B) + hardware IDLE interrupt prevents 1-byte IRQ storms and SLE micro-packets. */
    uart_extra_attr_t extra_attr = {
        .tx_dma_enable = false,
        .tx_int_threshold = UART_FIFO_INT_TX_LEVEL_1_4,
        .rx_dma_enable = false,
        .rx_int_threshold = UART_FIFO_INT_RX_LEVEL_1_4,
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
    g_uart2_tx_busy = false;
    e528h_byte_ring_reset(&g_uart2_rx_ring);
    e528h_byte_ring_reset(&g_uart2_tx_ring);
    g_uart2_hw_open = true;
}

static bool uart2_start_tx_async(uint16_t len)
{
    if (!g_uart2_hw_open || len == 0U || len > sizeof(g_uart2_tx_buf) || g_uart2_tx_busy) {
        return false;
    }
#if defined(CONFIG_UART_SUPPORT_TX_INT) || defined(NEAR_DAP_HOST_TEST)
    g_uart2_tx_submitting = true;
    g_uart2_tx_busy = true;
    errcode_t ret = uapi_uart_write_int(UART_BUS_2, g_uart2_tx_buf, len, NULL, uart2_tx_done_cb);
    g_uart2_tx_submitting = false;
    if (ret == ERRCODE_SUCC) {
        return true;
    }
    g_uart2_tx_busy = false;
#endif
    return uapi_uart_write(UART_BUS_2, g_uart2_tx_buf, len, 0) == (int32_t)len;
}

static void uart0_write_bridge_bytes(const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0U) {
        return;
    }
    if (e528h_uart0_write_bridge(data, len)) {
        unsigned int irq = osal_irq_lock();
        e528h_uart_bridge_policy_note_uart0_tx(&g_policy, data, len);
        osal_irq_restore(irq);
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

static bool try_send_sle_ctrl(e528h_uart_bridge_sle_ctrl_action_t action)
{
    if (action == E528H_SLE_CTRL_NONE) {
        return true;
    }
    uint32_t op = (action == E528H_SLE_CTRL_SEND_PAUSE) ? SLE_UART_CTRL_PAUSE : SLE_UART_CTRL_RESUME;
    if (!e528h_dap_sle_send_uart_ctrl(op)) {
        return false;
    }
    unsigned int irq = osal_irq_lock();
    e528h_uart_bridge_policy_commit_sle_ctrl(&g_policy, action);
    osal_irq_restore(irq);
    return true;
}

static void split_on_at_begin(void *ctx_ptr)
{
    bridge_split_ctx_t *ctx = (bridge_split_ctx_t *)ctx_ptr;
    bool need_nl = false;
    e528h_uart_bridge_sle_ctrl_action_t ctrl_action = E528H_SLE_CTRL_NONE;
    e528h_mode_t mode = e528h_dap_mode();
    bool sle_ready = e528h_dap_sle_link_ready();

    unsigned int irq = osal_irq_lock();
    e528h_uart_bridge_policy_note_at(&g_policy, ctx->now_us);
    need_nl = e528h_uart_bridge_policy_take_newline_needed(&g_policy);
    ctrl_action = e528h_uart_bridge_policy_next_sle_ctrl(&g_policy, mode, sle_ready, false, ctx->now_us);
    osal_irq_restore(irq);

    e528h_byte_ring_reset(&g_uart2_rx_ring);
    e528h_byte_ring_reset(&g_sle_to_uart0_ring);
    g_sle_u0_tx_len = 0U;
    g_sle_u0_tx_retries = 0U;
    if (need_nl) {
        static const uint8_t crlf[2] = { '\r', '\n' };
        (void)e528h_uart0_write_bridge(crlf, sizeof(crlf));
    }
    if (ctrl_action == E528H_SLE_CTRL_SEND_PAUSE && !try_send_sle_ctrl(ctrl_action)) {
        ctx->sle_ctrl_retry = true;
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
        (void)e528h_byte_ring_push(&g_uart2_tx_ring, data, len);
    } else if (ctx->routes.uart0_rx_route == E528H_UART_ROUTE_SLE) {
        uint16_t offset = 0U;
        while (offset < len) {
            uint16_t chunk = (uint16_t)(len - offset);
            if (chunk > E528H_UART_BRIDGE_SLE_CHUNK_MAX) {
                chunk = E528H_UART_BRIDGE_SLE_CHUNK_MAX;
            }
            if (!e528h_dap_sle_send_uart_data(SLE_UART_DIR_FROM_UART0, data + offset, chunk)) {
                uint16_t rem = (uint16_t)(len - offset);
                if (rem > sizeof(g_sle_u0_tx_buf)) {
                    rem = (uint16_t)sizeof(g_sle_u0_tx_buf);
                }
                (void)memcpy(g_sle_u0_tx_buf, data + offset, rem);
                g_sle_u0_tx_len = rem;
                g_sle_u0_tx_retries = 0U;
                ctx->sle_tx_backpressure = true;
                break;
            }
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
    e528h_byte_ring_init(&g_uart2_tx_ring, g_uart2_tx_storage, sizeof(g_uart2_tx_storage));
    e528h_uart0_splitter_init(&g_splitter);
    e528h_uart_bridge_policy_init(&g_policy);
    g_uart2_tx_busy = false;
    g_uart2_tx_submitting = false;
    g_sle_rings_reset_pending = false;
    g_sle_u0_tx_len = 0U;
    g_sle_u0_tx_retries = 0U;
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
    bool need_sle_reset = g_sle_rings_reset_pending;
    if (need_sle_reset) {
        g_sle_rings_reset_pending = false;
    }
    osal_irq_restore(irq);

    e528h_mode_t norm_mode = e528h_mode_normalize((uint8_t)e528h_dap_mode());
    if (need_sle_reset) {
        e528h_byte_ring_reset(&g_sle_to_uart0_ring);
        if (norm_mode == E528H_MODE_SLE) {
            e528h_byte_ring_reset(&g_uart2_tx_ring);
        }
        g_sle_u0_tx_len = 0U;
        g_sle_u0_tx_retries = 0U;
    }

    /* In WIFI mode, passthrough is disabled: keep UART2 closed, discard any stale splitter/bridge
     * state, and forward UART0 bytes straight to the SDK AT callback in task context. */
    if (norm_mode == E528H_MODE_WIFI) {
        uart2_close_hw();
        e528h_uart0_splitter_reset(&g_splitter);
        e528h_byte_ring_reset(&g_sle_to_uart0_ring);
        e528h_byte_ring_reset(&g_uart2_tx_ring);
        g_sle_u0_tx_len = 0U;
        g_sle_u0_tx_retries = 0U;

        uint32_t n = e528h_byte_ring_pop(&g_uart0_idle_rx_ring, g_step_buf, UART_BRIDGE_UART_CHUNK_SIZE);
        uart_rx_callback_t sdk_cb = g_sdk_at_rx_cb;
        if (n > 0U && sdk_cb != NULL) {
            sdk_cb(g_step_buf, (uint16_t)n, false);
        }
        if (next_wait_ms_out != NULL) {
            *next_wait_ms_out = e528h_byte_ring_has_data(&g_uart0_idle_rx_ring) ? 0U : 200U;
        }
        return;
    }

    uint64_t now = uapi_tcxo_get_us();
    bridge_split_ctx_t ctx = {
        .routes = eval_current_routes(now),
        .now_us = now,
        .sle_tx_backpressure = false,
        .sle_ctrl_retry = false,
    };

    if (ctx.routes.uart2_hw_wanted) {
        uart2_open_hw();
    } else {
        uart2_close_hw();
    }

    /* 1. Process at most one bounded UART0 idle RX chunk through the AT+E5/AT+RST splitter. */
    if (g_sle_u0_tx_len > 0U) {
        if (ctx.routes.uart0_rx_route == E528H_UART_ROUTE_SLE) {
            if (e528h_dap_sle_send_uart_data(SLE_UART_DIR_FROM_UART0, g_sle_u0_tx_buf, g_sle_u0_tx_len)) {
                g_sle_u0_tx_len = 0U;
                g_sle_u0_tx_retries = 0U;
            } else if (++g_sle_u0_tx_retries >= UART_BRIDGE_SLE_U0_MAX_RETRIES) {
                g_sle_u0_tx_len = 0U;
                g_sle_u0_tx_retries = 0U;
            } else {
                ctx.sle_tx_backpressure = true;
            }
        } else {
            g_sle_u0_tx_len = 0U;
            g_sle_u0_tx_retries = 0U;
        }
    }
    if (g_sle_u0_tx_len == 0U) {
        uint32_t n = e528h_byte_ring_pop(&g_uart0_idle_rx_ring, g_step_buf, UART_BRIDGE_UART_CHUNK_SIZE);
        if (n > 0U) {
            ctx.now_us = uapi_tcxo_get_us();
            e528h_uart0_splitter_feed(&g_splitter, g_step_buf, (uint16_t)n, ctx.now_us, &g_split_cbs, &ctx);
        }
    }
    ctx.now_us = uapi_tcxo_get_us();
    e528h_uart0_splitter_poll(&g_splitter, ctx.now_us, &g_split_cbs, &ctx);

    /* Re-evaluate routes after processing any AT command that may have changed mode or armed guard. */
    ctx.now_us = uapi_tcxo_get_us();
    ctx.routes = eval_current_routes(ctx.now_us);
    if (!ctx.routes.uart2_hw_wanted) {
        uart2_close_hw();
    }

    /* 2. Forward at most one bounded chunk from local UART2 RX (Target MCU -> UART0 or SLE). */
    if (ctx.routes.uart2_rx_route == E528H_UART_ROUTE_LOCAL) {
        uint32_t n = e528h_byte_ring_pop(&g_uart2_rx_ring, g_step_buf, UART_BRIDGE_UART_CHUNK_SIZE);
        if (n > 0U) {
            uart0_write_bridge_bytes(g_step_buf, (uint16_t)n);
        }
    } else if (ctx.routes.uart2_rx_route == E528H_UART_ROUTE_SLE) {
        uint32_t n = e528h_byte_ring_peek(&g_uart2_rx_ring, g_step_buf, UART_BRIDGE_CHUNK_SIZE);
        if (n > 0U) {
            if (e528h_dap_sle_send_uart_data(SLE_UART_DIR_FROM_UART2, g_step_buf, (uint16_t)n)) {
                e528h_byte_ring_consume(&g_uart2_rx_ring, n);
            } else {
                ctx.sle_tx_backpressure = true;
            }
        }
    } else {
        e528h_byte_ring_reset(&g_uart2_rx_ring);
    }

    /* 3. Forward at most one bounded chunk from SLE -> local UART0 TX (remote Target -> local PC). */
    if (ctx.routes.uart0_tx_from_bridge_allowed) {
        uint32_t n = e528h_byte_ring_pop(&g_sle_to_uart0_ring, g_step_buf, UART_BRIDGE_UART_CHUNK_SIZE);
        if (n > 0U) {
            uart0_write_bridge_bytes(g_step_buf, (uint16_t)n);
        }
    } else {
        e528h_byte_ring_reset(&g_sle_to_uart0_ring);
    }

    /* 4. Kick off async interrupt-driven local UART2 TX (local or remote PC -> local Target MCU). */
    bool uart2_tx_allowed = g_uart2_hw_open &&
                            (ctx.routes.uart0_rx_route == E528H_UART_ROUTE_LOCAL || ctx.routes.sle_to_uart2_allowed);
    if (uart2_tx_allowed) {
        if (!g_uart2_tx_busy) {
            uint32_t n = e528h_byte_ring_peek(&g_uart2_tx_ring, g_uart2_tx_buf, sizeof(g_uart2_tx_buf));
            if (n > 0U && uart2_start_tx_async((uint16_t)n)) {
                e528h_byte_ring_consume(&g_uart2_tx_ring, n);
            }
        }
    } else {
        e528h_byte_ring_reset(&g_uart2_tx_ring);
    }

    /* 5. Reconcile SLE peer PAUSE/RESUME control state, retrying automatically if credit timed out. */
    now = uapi_tcxo_get_us();
    bool busy = e528h_dap_bin_is_active() || e528h_dap_bin_enter_pending() ||
                e528h_dap_port_owner() != E528H_DAP_NONE ||
                e528h_dap_stream_running_sink() != E528H_DAP_NONE ||
                e528h_dap_mode_changing();
    e528h_mode_t cur_mode = e528h_dap_mode();
    bool sle_ready = e528h_dap_sle_link_ready();

    irq = osal_irq_lock();
    bool at_muted = e528h_uart_bridge_policy_at_muted(&g_policy, now);
    bool remote_paused = e528h_uart_bridge_policy_remote_paused(&g_policy, now);
    e528h_uart_bridge_sle_ctrl_action_t ctrl_action =
        e528h_uart_bridge_policy_next_sle_ctrl(&g_policy, cur_mode, sle_ready, busy, now);
    bool peer_paused = g_policy.peer_pause_sent;
    osal_irq_restore(irq);

    if (ctrl_action != E528H_SLE_CTRL_NONE) {
        if (try_send_sle_ctrl(ctrl_action)) {
            peer_paused = (ctrl_action == E528H_SLE_CTRL_SEND_PAUSE);
        } else {
            ctx.sle_ctrl_retry = true;
        }
    }

    if (next_wait_ms_out != NULL) {
        bool ready_work = (g_sle_u0_tx_len == 0U && e528h_byte_ring_has_data(&g_uart0_idle_rx_ring)) ||
                          (!ctx.sle_tx_backpressure && e528h_byte_ring_has_data(&g_uart2_rx_ring)) ||
                          e528h_byte_ring_has_data(&g_sle_to_uart0_ring) ||
                          (uart2_tx_allowed && !g_uart2_tx_busy && e528h_byte_ring_has_data(&g_uart2_tx_ring));
        if (ready_work) {
            *next_wait_ms_out = 0U;
        } else if (ctx.sle_tx_backpressure || e528h_uart0_splitter_pending_timeout(&g_splitter)) {
            *next_wait_ms_out = 5U;
        } else if (ctx.sle_ctrl_retry) {
            *next_wait_ms_out = 20U;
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
    g_sle_u0_tx_len = 0U;
    g_sle_u0_tx_retries = 0U;

    e528h_mode_t mode = e528h_dap_mode();
    bool sle_ready = e528h_dap_sle_link_ready();
    unsigned int irq = osal_irq_lock();
    g_policy.uart0_tx_needs_newline = false;
    e528h_uart_bridge_sle_ctrl_action_t ctrl_action =
        e528h_uart_bridge_policy_next_sle_ctrl(&g_policy, mode, sle_ready, true, 0ULL);
    osal_irq_restore(irq);

    if (ctrl_action == E528H_SLE_CTRL_SEND_PAUSE) {
        (void)try_send_sle_ctrl(ctrl_action);
    }
}

void e528h_uart_bridge_on_bin_exit(void)
{
    e528h_uart0_splitter_reset(&g_splitter);
    e528h_byte_ring_reset(&g_uart0_idle_rx_ring);
    e528h_byte_ring_reset(&g_sle_to_uart0_ring);
    g_sle_u0_tx_len = 0U;
    g_sle_u0_tx_retries = 0U;

    e528h_mode_t mode = e528h_dap_mode();
    bool sle_ready = e528h_dap_sle_link_ready();
    unsigned int irq = osal_irq_lock();
    g_policy.at_guard_until_us = 0ULL;
    g_policy.uart0_tx_needs_newline = false;
    e528h_uart_bridge_sle_ctrl_action_t ctrl_action =
        e528h_uart_bridge_policy_next_sle_ctrl(&g_policy, mode, sle_ready, false, 0ULL);
    osal_irq_restore(irq);

    if (ctrl_action == E528H_SLE_CTRL_SEND_RESUME) {
        (void)try_send_sle_ctrl(ctrl_action);
    }
    e528h_uart_bridge_wake();
}

void e528h_uart_bridge_on_sle_data(uint32_t dir_flag, const uint8_t *data, uint16_t len)
{
    if (!g_bridge_ready || g_sle_rings_reset_pending || data == NULL || len == 0U ||
        e528h_dap_mode() != E528H_MODE_SLE) {
        return;
    }
    if (dir_flag == SLE_UART_DIR_FROM_UART2) {
        if (!e528h_dap_bin_is_active() && !e528h_dap_bin_enter_pending() &&
            e528h_byte_ring_push(&g_sle_to_uart0_ring, data, len) > 0U) {
            e528h_uart_bridge_wake();
        }
    } else if (dir_flag == SLE_UART_DIR_FROM_UART0) {
        if (g_uart2_hw_open && e528h_byte_ring_push(&g_uart2_tx_ring, data, len) > 0U) {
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
    /* Defer ring resets to E528hDapBin (the sole SPSC consumer) to avoid concurrent tail writes. */
    unsigned int irq = osal_irq_lock();
    e528h_uart_bridge_policy_on_sle_disconnect(&g_policy);
    g_sle_rings_reset_pending = true;
    osal_irq_restore(irq);
    if (g_bridge_ready) {
        e528h_uart_bridge_wake();
    }
}

bool e528h_uart_bridge_suppress_logs(void)
{
    e528h_mode_t mode = e528h_mode_normalize((uint8_t)e528h_dap_mode());
    return g_bridge_ready && (mode == E528H_MODE_WIRED || mode == E528H_MODE_SLE);
}
