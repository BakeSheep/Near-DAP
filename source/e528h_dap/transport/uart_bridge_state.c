/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/uart_bridge_state.h"

#include <string.h>

#if defined(_MSC_VER)
#include <intrin.h>
#define UART_BRIDGE_COMPILER_BARRIER() _ReadWriteBarrier()
#else
#define UART_BRIDGE_COMPILER_BARRIER() __asm__ volatile("" ::: "memory")
#endif

static uint8_t ascii_upper_u8(uint8_t ch)
{
    return (ch >= (uint8_t)'a' && ch <= (uint8_t)'z') ? (uint8_t)(ch - (uint8_t)'a' + (uint8_t)'A') : ch;
}

static bool is_pow2(uint32_t v)
{
    return v != 0U && (v & (v - 1U)) == 0U;
}

void e528h_byte_ring_init(e528h_byte_ring_t *ring, uint8_t *storage, uint32_t size_pow2)
{
    if (ring == NULL) {
        return;
    }
    if (storage == NULL || !is_pow2(size_pow2)) {
        (void)memset(ring, 0, sizeof(*ring));
        return;
    }
    ring->buf = storage;
    ring->size = size_pow2;
    ring->mask = size_pow2 - 1U;
    ring->head = 0U;
    ring->tail = 0U;
}

void e528h_byte_ring_reset(e528h_byte_ring_t *ring)
{
    if (ring == NULL) {
        return;
    }
    ring->tail = ring->head;
}

uint32_t e528h_byte_ring_push(e528h_byte_ring_t *ring, const uint8_t *data, uint32_t len)
{
    if (ring == NULL || ring->buf == NULL || ring->size == 0U || data == NULL || len == 0U) {
        return 0U;
    }
    uint32_t head = ring->head;
    uint32_t tail = ring->tail;
    uint32_t used = (head - tail) & ring->mask;
    uint32_t free_space = (ring->size - 1U) - used;
    if (free_space == 0U) {
        return 0U;
    }
    uint32_t to_copy = (len < free_space) ? len : free_space;
    uint32_t first = ring->size - head;
    if (first > to_copy) {
        first = to_copy;
    }
    (void)memcpy(ring->buf + head, data, first);
    if (to_copy > first) {
        (void)memcpy(ring->buf, data + first, to_copy - first);
    }
    UART_BRIDGE_COMPILER_BARRIER();
    ring->head = (head + to_copy) & ring->mask;
    return to_copy;
}

uint32_t e528h_byte_ring_peek(const e528h_byte_ring_t *ring, uint8_t *dst, uint32_t max_len)
{
    if (ring == NULL || ring->buf == NULL || ring->size == 0U || dst == NULL || max_len == 0U) {
        return 0U;
    }
    uint32_t head = ring->head;
    uint32_t tail = ring->tail;
    uint32_t avail = (head - tail) & ring->mask;
    if (avail == 0U) {
        return 0U;
    }
    uint32_t to_copy = (max_len < avail) ? max_len : avail;
    uint32_t first = ring->size - tail;
    if (first > to_copy) {
        first = to_copy;
    }
    (void)memcpy(dst, ring->buf + tail, first);
    if (to_copy > first) {
        (void)memcpy(dst + first, ring->buf, to_copy - first);
    }
    return to_copy;
}

void e528h_byte_ring_consume(e528h_byte_ring_t *ring, uint32_t len)
{
    if (ring == NULL || ring->size == 0U || len == 0U) {
        return;
    }
    uint32_t head = ring->head;
    uint32_t tail = ring->tail;
    uint32_t avail = (head - tail) & ring->mask;
    uint32_t step = (len < avail) ? len : avail;
    UART_BRIDGE_COMPILER_BARRIER();
    ring->tail = (tail + step) & ring->mask;
}

uint32_t e528h_byte_ring_pop(e528h_byte_ring_t *ring, uint8_t *dst, uint32_t max_len)
{
    uint32_t got = e528h_byte_ring_peek(ring, dst, max_len);
    if (got > 0U) {
        e528h_byte_ring_consume(ring, got);
    }
    return got;
}

bool e528h_byte_ring_has_data(const e528h_byte_ring_t *ring)
{
    return ring != NULL && ring->head != ring->tail;
}

/* Matches case-insensitive prefixes of "AT+E5" (5 bytes) and "AT+RST" (6 bytes). */
typedef enum {
    PREFIX_NO_MATCH = 0,
    PREFIX_PARTIAL = 1,
    PREFIX_COMPLETE = 2,
} prefix_match_t;

static prefix_match_t check_at_prefix(const uint8_t *buf, uint8_t len)
{
    static const uint8_t k_e5[5] = { 'A', 'T', '+', 'E', '5' };
    static const uint8_t k_rst[6] = { 'A', 'T', '+', 'R', 'S', 'T' };

    bool e5_ok = (len <= sizeof(k_e5));
    bool rst_ok = (len <= sizeof(k_rst));
    for (uint8_t i = 0U; i < len; i++) {
        uint8_t up = ascii_upper_u8(buf[i]);
        if (e5_ok && up != k_e5[i]) {
            e5_ok = false;
        }
        if (rst_ok && up != k_rst[i]) {
            rst_ok = false;
        }
    }
    if ((e5_ok && len == sizeof(k_e5)) || (rst_ok && len == sizeof(k_rst))) {
        return PREFIX_COMPLETE;
    }
    if (e5_ok || rst_ok) {
        return PREFIX_PARTIAL;
    }
    return PREFIX_NO_MATCH;
}

static void emit_pass_bytes(const e528h_uart0_splitter_cbs_t *cbs, void *ctx, const uint8_t *data, uint16_t len)
{
    if (cbs != NULL && cbs->emit_pass != NULL && data != NULL && len > 0U) {
        cbs->emit_pass(ctx, data, len);
    }
}

static void emit_at_bytes(const e528h_uart0_splitter_cbs_t *cbs, void *ctx, const uint8_t *data, uint16_t len)
{
    if (cbs != NULL && cbs->emit_at != NULL && data != NULL && len > 0U) {
        cbs->emit_at(ctx, data, len);
    }
}

static void flush_at_line(e528h_uart0_splitter_t *sp, const e528h_uart0_splitter_cbs_t *cbs, void *ctx)
{
    if (sp->at_line_len > 0U) {
        uint16_t n = sp->at_line_len;
        sp->at_line_len = 0U;
        sp->state = E528H_SPLIT_PASS;
        emit_at_bytes(cbs, ctx, sp->at_line, n);
    } else {
        sp->state = E528H_SPLIT_PASS;
    }
}

void e528h_uart0_splitter_init(e528h_uart0_splitter_t *sp)
{
    e528h_uart0_splitter_reset(sp);
}

void e528h_uart0_splitter_reset(e528h_uart0_splitter_t *sp)
{
    if (sp == NULL) {
        return;
    }
    (void)memset(sp, 0, sizeof(*sp));
    sp->state = E528H_SPLIT_PASS;
}

void e528h_uart0_splitter_feed(e528h_uart0_splitter_t *sp, const uint8_t *data, uint16_t len, uint64_t now_us,
                               const e528h_uart0_splitter_cbs_t *cbs, void *ctx)
{
    if (sp == NULL || data == NULL || len == 0U) {
        return;
    }

    uint16_t i = 0U;
    while (i < len) {
        if (sp->state == E528H_SPLIT_PASS) {
            /* Fast-path batch contiguous non-'A'/'a' bytes to avoid per-byte callback overhead. */
            uint16_t start = i;
            while (i < len && ascii_upper_u8(data[i]) != (uint8_t)'A') {
                i++;
            }
            if (i > start) {
                emit_pass_bytes(cbs, ctx, data + start, (uint16_t)(i - start));
            }
            if (i < len) {
                sp->prefix[0] = data[i++];
                sp->prefix_len = 1U;
                sp->match_start_us = now_us;
                sp->state = E528H_SPLIT_MATCHING;
            }
            continue;
        }

        if (sp->state == E528H_SPLIT_MATCHING) {
            uint8_t b = data[i++];
            if (sp->prefix_len < E528H_UART_BRIDGE_PREFIX_MAX) {
                sp->prefix[sp->prefix_len++] = b;
            }
            prefix_match_t m = check_at_prefix(sp->prefix, sp->prefix_len);
            if (m == PREFIX_COMPLETE) {
                if (cbs != NULL && cbs->on_at_begin != NULL) {
                    cbs->on_at_begin(ctx);
                }
                (void)memcpy(sp->at_line, sp->prefix, sp->prefix_len);
                sp->at_line_len = sp->prefix_len;
                sp->prefix_len = 0U;
                sp->last_at_rx_us = now_us;
                sp->state = E528H_SPLIT_AT_LINE;
            } else if (m == PREFIX_NO_MATCH) {
                if (ascii_upper_u8(b) == (uint8_t)'A' && sp->prefix_len > 1U) {
                    /* Flush all preceding bytes and immediately start a new candidate at this 'A'. */
                    emit_pass_bytes(cbs, ctx, sp->prefix, (uint16_t)(sp->prefix_len - 1U));
                    sp->prefix[0] = b;
                    sp->prefix_len = 1U;
                    sp->match_start_us = now_us;
                } else {
                    emit_pass_bytes(cbs, ctx, sp->prefix, sp->prefix_len);
                    sp->prefix_len = 0U;
                    sp->state = E528H_SPLIT_PASS;
                }
            }
            continue;
        }

        if (sp->state == E528H_SPLIT_AT_WAIT_LF) {
            if (data[i] == (uint8_t)'\n') {
                if (sp->at_line_len < E528H_UART_BRIDGE_AT_LINE_MAX) {
                    sp->at_line[sp->at_line_len++] = (uint8_t)'\n';
                }
                i++;
            }
            flush_at_line(sp, cbs, ctx);
            continue;
        }

        /* E528H_SPLIT_AT_LINE: buffer entire AT command up to CR/LF so incomplete lines never
         * poison SDK at_channel.c and CRLF commands dispatch in a single atomic callback. */
        uint8_t b = data[i++];
        if (b == (uint8_t)'\r') {
            if (sp->at_line_len < E528H_UART_BRIDGE_AT_LINE_MAX) {
                sp->at_line[sp->at_line_len++] = b;
            }
            sp->last_at_rx_us = now_us;
            if (i < len && data[i] == (uint8_t)'\n') {
                if (sp->at_line_len < E528H_UART_BRIDGE_AT_LINE_MAX) {
                    sp->at_line[sp->at_line_len++] = data[i];
                }
                i++;
                flush_at_line(sp, cbs, ctx);
            } else {
                sp->state = E528H_SPLIT_AT_WAIT_LF;
            }
        } else if (b == (uint8_t)'\n') {
            if (sp->at_line_len < E528H_UART_BRIDGE_AT_LINE_MAX) {
                sp->at_line[sp->at_line_len++] = b;
            }
            flush_at_line(sp, cbs, ctx);
        } else if ((uint32_t)sp->at_line_len + 2U <= E528H_UART_BRIDGE_AT_LINE_MAX) {
            sp->at_line[sp->at_line_len++] = b;
            sp->last_at_rx_us = now_us;
        } else {
            /* Exceeded maximum Near-DAP AT line without CR/LF: drop cleanly without poisoning AT. */
            sp->at_line_len = 0U;
            sp->state = E528H_SPLIT_PASS;
        }
    }
}

void e528h_uart0_splitter_poll(e528h_uart0_splitter_t *sp, uint64_t now_us,
                               const e528h_uart0_splitter_cbs_t *cbs, void *ctx)
{
    if (sp == NULL) {
        return;
    }
    if (sp->state == E528H_SPLIT_MATCHING && now_us >= sp->match_start_us &&
        (now_us - sp->match_start_us) >= E528H_UART_BRIDGE_PREFIX_TIMEOUT_US) {
        if (sp->prefix_len > 0U) {
            emit_pass_bytes(cbs, ctx, sp->prefix, sp->prefix_len);
            sp->prefix_len = 0U;
        }
        sp->state = E528H_SPLIT_PASS;
    } else if (sp->state == E528H_SPLIT_AT_LINE && now_us >= sp->last_at_rx_us &&
               (now_us - sp->last_at_rx_us) >= E528H_UART_BRIDGE_AT_LINE_TIMEOUT_US) {
        /* Discard stale unterminated AT line so SDK at_channel stays clean for future commands. */
        sp->at_line_len = 0U;
        sp->state = E528H_SPLIT_PASS;
    } else if (sp->state == E528H_SPLIT_AT_WAIT_LF && now_us >= sp->last_at_rx_us &&
               (now_us - sp->last_at_rx_us) >= E528H_UART_BRIDGE_CRLF_WAIT_US) {
        flush_at_line(sp, cbs, ctx);
    }
}

bool e528h_uart0_splitter_pending_timeout(const e528h_uart0_splitter_t *sp)
{
    return sp != NULL && sp->state != E528H_SPLIT_PASS;
}

void e528h_uart_bridge_policy_init(e528h_uart_bridge_policy_t *pol)
{
    if (pol == NULL) {
        return;
    }
    (void)memset(pol, 0, sizeof(*pol));
}

void e528h_uart_bridge_policy_note_at(e528h_uart_bridge_policy_t *pol, uint64_t now_us)
{
    if (pol == NULL) {
        return;
    }
    pol->at_guard_until_us = now_us + E528H_UART_BRIDGE_AT_GUARD_US;
}

bool e528h_uart_bridge_policy_take_newline_needed(e528h_uart_bridge_policy_t *pol)
{
    if (pol == NULL || !pol->uart0_tx_needs_newline) {
        return false;
    }
    pol->uart0_tx_needs_newline = false;
    return true;
}

void e528h_uart_bridge_policy_note_uart0_tx(e528h_uart_bridge_policy_t *pol, const uint8_t *data, uint16_t len)
{
    if (pol == NULL || data == NULL || len == 0U) {
        return;
    }
    uint8_t last = data[len - 1U];
    pol->uart0_tx_needs_newline = (last != (uint8_t)'\n' && last != (uint8_t)'\r');
}

void e528h_uart_bridge_policy_on_sle_ctrl(e528h_uart_bridge_policy_t *pol, bool pause)
{
    if (pol == NULL) {
        return;
    }
    pol->remote_explicit_pause = pause;
    if (!pause) {
        pol->remote_dap_pause_until_us = 0ULL;
    }
}

void e528h_uart_bridge_policy_on_remote_dap(e528h_uart_bridge_policy_t *pol, uint64_t now_us)
{
    if (pol == NULL) {
        return;
    }
    pol->remote_dap_pause_until_us = now_us + E528H_UART_BRIDGE_IMPLICIT_DAP_PAUSE_US;
}

void e528h_uart_bridge_policy_on_sle_disconnect(e528h_uart_bridge_policy_t *pol)
{
    if (pol == NULL) {
        return;
    }
    pol->remote_explicit_pause = false;
    pol->remote_dap_pause_until_us = 0ULL;
    pol->peer_pause_sent = false;
}

bool e528h_uart_bridge_policy_at_muted(const e528h_uart_bridge_policy_t *pol, uint64_t now_us)
{
    return pol != NULL && pol->at_guard_until_us != 0ULL && now_us < pol->at_guard_until_us;
}

bool e528h_uart_bridge_policy_remote_paused(const e528h_uart_bridge_policy_t *pol, uint64_t now_us)
{
    if (pol == NULL) {
        return false;
    }
    if (pol->remote_explicit_pause) {
        return true;
    }
    return pol->remote_dap_pause_until_us != 0ULL && now_us < pol->remote_dap_pause_until_us;
}

e528h_uart_bridge_sle_ctrl_action_t e528h_uart_bridge_policy_next_sle_ctrl(const e528h_uart_bridge_policy_t *pol,
                                                                           e528h_mode_t mode,
                                                                           bool sle_link_ready,
                                                                           bool busy,
                                                                           uint64_t now_us)
{
    if (pol == NULL || !sle_link_ready || e528h_mode_normalize((uint8_t)mode) != E528H_MODE_SLE) {
        return E528H_SLE_CTRL_NONE;
    }
    bool want_pause = busy || e528h_uart_bridge_policy_at_muted(pol, now_us);
    if (want_pause && !pol->peer_pause_sent) {
        return E528H_SLE_CTRL_SEND_PAUSE;
    }
    if (!want_pause && pol->peer_pause_sent) {
        return E528H_SLE_CTRL_SEND_RESUME;
    }
    return E528H_SLE_CTRL_NONE;
}

void e528h_uart_bridge_policy_commit_sle_ctrl(e528h_uart_bridge_policy_t *pol,
                                              e528h_uart_bridge_sle_ctrl_action_t sent_action)
{
    if (pol == NULL) {
        return;
    }
    if (sent_action == E528H_SLE_CTRL_SEND_PAUSE) {
        pol->peer_pause_sent = true;
    } else if (sent_action == E528H_SLE_CTRL_SEND_RESUME) {
        pol->peer_pause_sent = false;
    }
}

e528h_uart_bridge_routes_t e528h_uart_bridge_eval_routes(const e528h_uart_bridge_policy_t *pol,
                                                         e528h_mode_t mode,
                                                         bool bin_active,
                                                         e528h_stream_sink_t swd_owner,
                                                         e528h_stream_sink_t stream_sink,
                                                         bool mode_changing,
                                                         bool sle_link_ready,
                                                         uint64_t now_us)
{
    e528h_uart_bridge_routes_t r;
    (void)memset(&r, 0, sizeof(r));

    e528h_mode_t norm = e528h_mode_normalize((uint8_t)mode);
    if (norm == E528H_MODE_WIFI) {
        return r;
    }

    bool swd_busy = (swd_owner != E528H_DAP_NONE) || (stream_sink != E528H_DAP_NONE);
    if (mode_changing || swd_busy) {
        return r;
    }

    bool at_muted = e528h_uart_bridge_policy_at_muted(pol, now_us);

    if (norm == E528H_MODE_WIRED) {
        if (bin_active) {
            return r;
        }
        r.uart2_hw_wanted = true;
        r.uart0_rx_route = E528H_UART_ROUTE_LOCAL;
        if (!at_muted) {
            r.uart2_rx_route = E528H_UART_ROUTE_LOCAL;
            r.uart0_tx_from_bridge_allowed = true;
        }
        return r;
    }

    /* E528H_MODE_SLE: symmetric peer bridge.
     * Note: on a Target board (not in local UART0 binary mode), bin_active is false while
     * the remote Host's binary session pauses it via SLE_TAG_UART_CTRL or DAP activity. */
    if (!sle_link_ready) {
        return r;
    }

    bool remote_paused = e528h_uart_bridge_policy_remote_paused(pol, now_us);
    if (!bin_active && !remote_paused) {
        r.uart2_hw_wanted = true;
        r.uart2_rx_route = E528H_UART_ROUTE_SLE;
        r.sle_to_uart2_allowed = true;
    }
    if (!bin_active) {
        r.uart0_rx_route = E528H_UART_ROUTE_SLE;
        if (!at_muted) {
            r.uart0_tx_from_bridge_allowed = true;
        }
    }
    return r;
}
