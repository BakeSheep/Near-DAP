/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifdef E528H_ENABLE_TEST_SERVICES

#include "fakes/serial_service.h"

#include <string.h>

#define MOCK_SERIAL_RES_OWNER_ID 0x1080U

typedef struct {
    uint8_t data[E528H_MOCK_SERIAL_FRAME_MAX];
    uint16_t len;
} mock_serial_slot_t;

typedef struct {
    mock_serial_slot_t slots[E528H_MOCK_SERIAL_QUEUE_DEPTH];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
} mock_serial_ring_t;

typedef struct {
    e528h_res_manager_t *res_mgr;
    bool open;
    e528h_dap_session_t owner;
    uint32_t held_res_mask;
    uint8_t held_dma;
    uint16_t tx_credits;
    mock_serial_ring_t tx_ring;
    mock_serial_ring_t rx_ring;
    uint32_t tx_completed;
    uint32_t busy_rejects;
    uint32_t stale_callbacks_ignored;
} mock_serial_ctx_t;

static mock_serial_ctx_t g_mock_serial;

static void ring_clear(mock_serial_ring_t *ring)
{
    ring->head = 0U;
    ring->tail = 0U;
    ring->count = 0U;
}

static bool ring_push(mock_serial_ring_t *ring, const uint8_t *data, size_t len)
{
    if (ring->count >= E528H_MOCK_SERIAL_QUEUE_DEPTH || len == 0U || len > E528H_MOCK_SERIAL_FRAME_MAX) {
        return false;
    }
    mock_serial_slot_t *slot = &ring->slots[ring->head];
    (void)memcpy(slot->data, data, len);
    slot->len = (uint16_t)len;
    ring->head = (ring->head + 1U) % E528H_MOCK_SERIAL_QUEUE_DEPTH;
    ring->count++;
    return true;
}

static bool ring_pop(mock_serial_ring_t *ring, uint8_t *out, size_t max_len, size_t *len_out)
{
    if (ring->count == 0U) {
        return false;
    }
    const mock_serial_slot_t *slot = &ring->slots[ring->tail];
    if (slot->len > max_len) {
        return false;
    }
    if (out != NULL) {
        (void)memcpy(out, slot->data, slot->len);
    }
    if (len_out != NULL) {
        *len_out = slot->len;
    }
    ring->tail = (ring->tail + 1U) % E528H_MOCK_SERIAL_QUEUE_DEPTH;
    ring->count--;
    return true;
}

static bool session_is_valid(e528h_dap_session_t session)
{
    return session.sink != E528H_DAP_NONE && session.generation != 0U;
}

static uint32_t mock_serial_capabilities(void)
{
    return E528H_SVC_CAP_NON_SWD | E528H_SVC_CAP_BOUNDED_QUEUE | E528H_SVC_CAP_TX_CREDITS | E528H_SVC_CAP_USES_DMA;
}

static int mock_serial_open(e528h_dap_session_t session, const void *cfg, size_t cfg_len)
{
    if (g_mock_serial.res_mgr == NULL) {
        return E528H_SVC_ERR_PARAM;
    }
    if (!session_is_valid(session)) {
        return E528H_SVC_ERR_STALE_SESSION;
    }
    if (g_mock_serial.open) {
        return E528H_SVC_ERR_BUSY;
    }

    e528h_mock_serial_cfg_t local_cfg = {
        .res_mask = E528H_RES_UART2_CAND,
        .dma_channels = 1U,
        .initial_credits = E528H_MOCK_SERIAL_QUEUE_DEPTH,
    };
    if (cfg != NULL) {
        if (cfg_len != sizeof(e528h_mock_serial_cfg_t)) {
            return E528H_SVC_ERR_PARAM;
        }
        (void)memcpy(&local_cfg, cfg, sizeof(local_cfg));
    }
    if (local_cfg.res_mask == E528H_RES_NONE) {
        return E528H_SVC_ERR_PARAM;
    }

    /* Two-step acquisition deliberately exercises rollback when DMA is exhausted
     * after peripheral pins were already reserved. */
    if (!e528h_res_acquire(g_mock_serial.res_mgr, MOCK_SERIAL_RES_OWNER_ID, local_cfg.res_mask, 0U)) {
        return E528H_SVC_ERR_CONFLICT;
    }
    if (local_cfg.dma_channels > 0U &&
        !e528h_res_acquire(g_mock_serial.res_mgr, MOCK_SERIAL_RES_OWNER_ID, E528H_RES_NONE, local_cfg.dma_channels)) {
        (void)e528h_res_release(g_mock_serial.res_mgr, MOCK_SERIAL_RES_OWNER_ID);
        return E528H_SVC_ERR_NO_DMA;
    }

    g_mock_serial.open = true;
    g_mock_serial.owner = session;
    g_mock_serial.held_res_mask = local_cfg.res_mask;
    g_mock_serial.held_dma = local_cfg.dma_channels;
    g_mock_serial.tx_credits = local_cfg.initial_credits;
    ring_clear(&g_mock_serial.tx_ring);
    ring_clear(&g_mock_serial.rx_ring);
    return E528H_SVC_OK;
}

static int mock_serial_submit(e528h_dap_session_t session, const uint8_t *data, size_t len)
{
    if (!g_mock_serial.open) {
        return E528H_SVC_ERR_NOT_OPEN;
    }
    if (!e528h_dap_same_session(g_mock_serial.owner, session)) {
        return E528H_SVC_ERR_STALE_SESSION;
    }
    if (data == NULL || len == 0U || len > E528H_MOCK_SERIAL_FRAME_MAX) {
        return E528H_SVC_ERR_PARAM;
    }
    if (g_mock_serial.tx_credits == 0U || g_mock_serial.tx_ring.count >= E528H_MOCK_SERIAL_QUEUE_DEPTH) {
        g_mock_serial.busy_rejects++;
        return E528H_SVC_ERR_BUSY;
    }
    if (!ring_push(&g_mock_serial.tx_ring, data, len)) {
        g_mock_serial.busy_rejects++;
        return E528H_SVC_ERR_BUSY;
    }
    g_mock_serial.tx_credits--;
    return E528H_SVC_OK;
}

static void mock_serial_cancel(e528h_dap_session_t session)
{
    if (!g_mock_serial.open || !e528h_dap_same_session(g_mock_serial.owner, session)) {
        return;
    }
    ring_clear(&g_mock_serial.tx_ring);
    ring_clear(&g_mock_serial.rx_ring);
}

static void mock_serial_close_internal(e528h_dap_session_t session)
{
    if (!g_mock_serial.open || !e528h_dap_same_session(g_mock_serial.owner, session)) {
        return;
    }
    ring_clear(&g_mock_serial.tx_ring);
    ring_clear(&g_mock_serial.rx_ring);
    if (g_mock_serial.res_mgr != NULL) {
        (void)e528h_res_release(g_mock_serial.res_mgr, MOCK_SERIAL_RES_OWNER_ID);
    }
    g_mock_serial.open = false;
    g_mock_serial.owner.sink = E528H_DAP_NONE;
    g_mock_serial.owner.generation = 0U;
    g_mock_serial.held_res_mask = E528H_RES_NONE;
    g_mock_serial.held_dma = 0U;
    g_mock_serial.tx_credits = 0U;
}

static void mock_serial_close(e528h_dap_session_t session)
{
    mock_serial_close_internal(session);
}

static void mock_serial_on_disconnect(e528h_dap_session_t session)
{
    mock_serial_close_internal(session);
}

static const e528h_service_ops_t g_mock_serial_ops = {
    .id = E528H_SERVICE_SERIAL_MOCK,
    .capabilities = mock_serial_capabilities,
    .open = mock_serial_open,
    .submit = mock_serial_submit,
    .cancel = mock_serial_cancel,
    .close = mock_serial_close,
    .on_disconnect = mock_serial_on_disconnect,
};

void e528h_mock_serial_bind_resources(e528h_res_manager_t *mgr)
{
    g_mock_serial.res_mgr = mgr;
}

void e528h_mock_serial_reset(void)
{
    e528h_res_manager_t *mgr = g_mock_serial.res_mgr;
    if (g_mock_serial.open && mgr != NULL) {
        (void)e528h_res_release(mgr, MOCK_SERIAL_RES_OWNER_ID);
    }
    (void)memset(&g_mock_serial, 0, sizeof(g_mock_serial));
    g_mock_serial.res_mgr = mgr;
}

const e528h_service_ops_t *e528h_mock_serial_service_ops(void)
{
    return &g_mock_serial_ops;
}

void e528h_mock_serial_grant_credits(uint16_t credits)
{
    if (!g_mock_serial.open) {
        return;
    }
    uint32_t next = (uint32_t)g_mock_serial.tx_credits + (uint32_t)credits;
    g_mock_serial.tx_credits = next > UINT16_MAX ? UINT16_MAX : (uint16_t)next;
}

bool e528h_mock_serial_drain_tx(uint8_t *out, size_t max_len, size_t *len_out)
{
    if (!g_mock_serial.open) {
        return false;
    }
    if (!ring_pop(&g_mock_serial.tx_ring, out, max_len, len_out)) {
        return false;
    }
    g_mock_serial.tx_completed++;
    return true;
}

bool e528h_mock_serial_inject_rx(uint32_t session_gen, const uint8_t *data, size_t len)
{
    if (!g_mock_serial.open || g_mock_serial.owner.generation != session_gen) {
        g_mock_serial.stale_callbacks_ignored++;
        return false;
    }
    return ring_push(&g_mock_serial.rx_ring, data, len);
}

bool e528h_mock_serial_pop_rx(e528h_dap_session_t session, uint8_t *out, size_t max_len, size_t *len_out)
{
    if (!g_mock_serial.open || !e528h_dap_same_session(g_mock_serial.owner, session)) {
        return false;
    }
    return ring_pop(&g_mock_serial.rx_ring, out, max_len, len_out);
}

bool e528h_mock_serial_on_hw_complete(uint32_t callback_gen)
{
    if (!g_mock_serial.open || g_mock_serial.owner.generation != callback_gen) {
        g_mock_serial.stale_callbacks_ignored++;
        return false;
    }
    g_mock_serial.tx_completed++;
    return true;
}

void e528h_mock_serial_get_stats(e528h_mock_serial_stats_t *out)
{
    if (out == NULL) {
        return;
    }
    out->open = g_mock_serial.open;
    out->owner = g_mock_serial.owner;
    out->tx_queued = g_mock_serial.tx_ring.count;
    out->rx_queued = g_mock_serial.rx_ring.count;
    out->tx_completed = g_mock_serial.tx_completed;
    out->busy_rejects = g_mock_serial.busy_rejects;
    out->stale_callbacks_ignored = g_mock_serial.stale_callbacks_ignored;
    out->tx_credits = g_mock_serial.tx_credits;
}

#endif /* E528H_ENABLE_TEST_SERVICES */
