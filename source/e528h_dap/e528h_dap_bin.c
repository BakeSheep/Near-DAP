/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stddef.h>
#include <string.h>
#include "e528h_dap_transport.h"
#include "protocol/bin_frame.h"
#include "services/identify.h"
#ifdef E528H_RF_LAB
#include "services/rf_lab.h"
#endif
#include "transport/uart0.h"
#include "transport/uart0_state.h"
#include "DAP.h"
#include "soc_osal.h"
#include "tcxo.h"

#define BIN_SESSION_NONCE_SIZE 8U
#define BIN_SESSION_FLAG_WIRED 0x01U
#define BIN_SESSION_FLAG_SLE_RX_DMA 0x02U
#define BIN_SCAN_ENTRY_SIZE 18U
#define BIN_SCAN_DEFAULT_MS 1200U
#define BIN_SCAN_MIN_MS 200U
#define BIN_SCAN_MAX_MS 3000U
#define BIN_STREAM_KEEPALIVE_MIN_MS 500U
#define BIN_STREAM_DRAIN_TIMEOUT_US 250000U
#define BIN_TX_DRAIN_TIMEOUT_US 150000U
#define BIN_STATUS_PAYLOAD_SIZE 53U
#define BIN_STATUS_GIT_SHA_SIZE 8U

#define BIN_HOST_CTRL_GET_STATS 0U
#define BIN_HOST_CTRL_SET_SINK_ONLY 1U
#define BIN_HOST_CTRL_RESET_STATS 2U
#define BIN_HOST_CTRL_SET_RATE_POLICY 3U
#define BIN_HOST_CTRL_SET_FLASH_FREEZE 4U

#define BIN_RX_DMA_POLL_MIN_US 150U
#define BIN_RX_DMA_POLL_ACTIVE_US 200U
#define BIN_RX_DMA_POLL_IDLE_US 1000U
#define BIN_RX_DMA_POLL_MAX_US 2000U
#define BIN_RX_DMA_ACTIVE_WINDOW_US 50000ULL
#define BIN_ENTER_DELAY_MS 25U
#define BIN_FRAME_TIMEOUT_MS 50U

typedef enum {
    BIN_ACTION_CONTINUE = 0,
    BIN_ACTION_EXIT_AT = 1,
    BIN_ACTION_REBOOT = 2,
} bin_dispatch_action_t;

typedef enum {
    BIN_WIRED_REQ_DAP = 0,
    BIN_WIRED_REQ_AT_JOB = 1,
} bin_wired_req_kind_t;

typedef struct {
    uint16_t seq;
    uint16_t len;
    uint8_t kind;
    bool native;
    e528h_at_job_fn_t at_job;
} bin_wired_hdr_t;

typedef struct {
    bin_wired_hdr_t hdr;
    uint8_t packet[DAP_PACKET_SIZE];
} bin_wired_request_t;

static osal_semaphore g_bin_tx_wake_sem;
static bool g_bin_tx_wake_ready;
static osal_mutex g_bin_state_mutex;
static bool g_bin_state_mutex_ready;

static volatile uint32_t g_pending_enter_baud;
static volatile uint32_t g_wired_generation;
static volatile bool g_bin_wired_used;
static bool g_bin_wired_session_paused;
static uint8_t g_session_nonce[BIN_SESSION_NONCE_SIZE];
static bool g_session_nonce_valid;
static e528h_bin_sle_session_t g_sle_session;
static volatile uint16_t g_sle_stream_session_id;
static uint32_t g_sle_stream_token;
static volatile uint64_t g_sle_stream_keepalive_us;
static volatile uint64_t g_sle_stream_pending_keepalive_us;
static uint32_t g_sle_dap_sequence;
static uint16_t g_sle_ctrl_sequence;
static unsigned long g_wired_commands;
static volatile uint32_t g_wired_pending;
static volatile bool g_wired_retiring;
static bool g_bin_ready;

static e528h_bin_parser_t g_parser;
static e528h_bin_pipeline_t g_pipeline;

static uint8_t g_wired_rsp[DAP_PACKET_SIZE];
static uint8_t g_wired_dap_rsp[DAP_PACKET_SIZE];
static uint8_t g_cached_rsp_copy[DAP_PACKET_SIZE];
static uint8_t g_async_rsp[DAP_PACKET_SIZE];
static uint8_t g_sle_stream_req_copy[DAP_PACKET_SIZE];
static bin_wired_request_t g_wired_rx_req;
static bin_wired_request_t g_wired_tx_req;

static void reset_pipeline_state(void)
{
    if (g_bin_state_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
    }
    e528h_bin_pipeline_reset(&g_pipeline, g_wired_generation);
    if (g_bin_state_mutex_ready) {
        osal_mutex_unlock(&g_bin_state_mutex);
    }
}

static bool lookup_reply_cache(uint8_t type, uint16_t seq, uint8_t *status_out, uint16_t *len_out, uint8_t *buf_out)
{
    if (g_bin_state_mutex_ready) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
    }
    bool hit = e528h_bin_pipeline_lookup_cache(&g_pipeline, type, seq, status_out, len_out, buf_out);
    if (g_bin_state_mutex_ready) {
        osal_mutex_unlock(&g_bin_state_mutex);
    }
    return hit;
}

static void store_reply_cache(uint8_t type, uint16_t seq, uint8_t status, const uint8_t *data, uint16_t len)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    e528h_bin_pipeline_store_cache(&g_pipeline, type, seq, status, data, len);
    osal_mutex_unlock(&g_bin_state_mutex);
}

static void advance_seq_locked_wrapper(uint16_t seq)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    e528h_bin_pipeline_advance_seq(&g_pipeline, seq);
    osal_mutex_unlock(&g_bin_state_mutex);
}

static bool handle_sle_duplicate(uint8_t type, uint16_t seq)
{
    uint8_t status;
    uint16_t len;
    bool expired_unknown = false;
    /* A completion cannot move from in-flight to cached between these two checks. */
    (void)osal_mutex_lock(&g_bin_state_mutex);
    bool hit = e528h_bin_pipeline_lookup_cache(&g_pipeline, type, seq, &status, &len, g_cached_rsp_copy);
    bool active = !hit && e528h_bin_pipeline_sle_is_inflight_ex(&g_pipeline, type, seq, uapi_tcxo_get_us(),
                                                               &expired_unknown);
    if (expired_unknown) {
        e528h_bin_sle_session_note_unknown(&g_sle_session);
    }
    osal_mutex_unlock(&g_bin_state_mutex);
    if (hit) {
        e528h_uart0_send_frame(type, status, seq, g_cached_rsp_copy, len);
    }
    return hit || active;
}

static bool has_active_sle_inflight(void)
{
    bool expired_unknown = false;
    (void)osal_mutex_lock(&g_bin_state_mutex);
    bool active = e528h_bin_pipeline_sle_has_active_ex(&g_pipeline, uapi_tcxo_get_us(), &expired_unknown);
    if (expired_unknown) {
        e528h_bin_sle_session_note_unknown(&g_sle_session);
    }
    osal_mutex_unlock(&g_bin_state_mutex);
    return active;
}

static bool is_wired_inflight(uint16_t seq)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    bool active = e528h_bin_pipeline_wired_is_inflight(&g_pipeline, seq);
    osal_mutex_unlock(&g_bin_state_mutex);
    return active;
}

static bool mark_wired_inflight(uint16_t seq)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    bool added = e528h_bin_pipeline_wired_mark_inflight(&g_pipeline, seq);
    osal_mutex_unlock(&g_bin_state_mutex);
    return added;
}

static void clear_wired_inflight(uint16_t seq)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    e528h_bin_pipeline_wired_clear_inflight(&g_pipeline, seq);
    osal_mutex_unlock(&g_bin_state_mutex);
}

static uint32_t next_sle_dap_tag(bool native)
{
    uint32_t kind = native ? SLE_TAG_NATIVE_DAP : SLE_TAG_BINARY_DAP;
    return kind | (++g_sle_dap_sequence & SLE_TAG_DAP_SEQUENCE_MASK);
}

static bool mark_sle_inflight(uint8_t type, uint16_t seq, uint32_t tag, uint8_t subcmd, uint8_t stream_flags,
                              uint16_t expected_sid, uint64_t expire_us, bool idempotent, uint32_t *link_gen_out)
{
    uint64_t now = uapi_tcxo_get_us();
    uint32_t gen = e528h_dap_sle_link_generation();
    bool expired_unknown = false;
    (void)osal_mutex_lock(&g_bin_state_mutex);
    bool pre_dap_owned = g_sle_session.remote_dap_owned;
    bool added = e528h_bin_pipeline_sle_mark_inflight_meta(
        &g_pipeline, type, seq, tag, subcmd, stream_flags, expected_sid, pre_dap_owned, gen, now, expire_us,
        idempotent, &expired_unknown);
    if (expired_unknown) {
        e528h_bin_sle_session_note_unknown(&g_sle_session);
    }
    osal_mutex_unlock(&g_bin_state_mutex);
    if (link_gen_out != NULL) {
        *link_gen_out = gen;
    }
    return added;
}

static void clear_sle_inflight(uint32_t tag)
{
    (void)osal_mutex_lock(&g_bin_state_mutex);
    e528h_bin_pipeline_sle_clear_by_tag(&g_pipeline, tag);
    osal_mutex_unlock(&g_bin_state_mutex);
}

static bool check_and_nack_data_seq(uint8_t type, uint16_t seq, bool send_expected_gap)
{
    bool nack_expected = false;
    uint16_t expected_seq = 0U;
    (void)osal_mutex_lock(&g_bin_state_mutex);
    e528h_bin_seq_result_t res =
        e528h_bin_pipeline_check_data_seq(&g_pipeline, seq, send_expected_gap ? &nack_expected : NULL, &expected_seq);
    osal_mutex_unlock(&g_bin_state_mutex);
    if (res == E528H_BIN_SEQ_OK) {
        return true;
    }
    if (send_expected_gap && nack_expected) {
        e528h_uart0_send_frame(type, E528H_BIN_STATUS_CRC_ERR, expected_seq, NULL, 0U);
    }
    e528h_uart0_send_frame(type, E528H_BIN_STATUS_CRC_ERR, seq, NULL, 0U);
    return false;
}

static bool check_and_nack_stream_ctrl_seq(uint8_t type, uint16_t seq)
{
    uint64_t now = uapi_tcxo_get_us();
    bool expired_unknown = false;
    (void)osal_mutex_lock(&g_bin_state_mutex);
    bool any_inflight = (g_wired_pending != 0U) ||
                        e528h_bin_pipeline_sle_has_active_ex(&g_pipeline, now, &expired_unknown);
    if (expired_unknown) {
        e528h_bin_sle_session_note_unknown(&g_sle_session);
    }
    e528h_bin_seq_result_t res = e528h_bin_pipeline_check_ctrl_seq(&g_pipeline, seq, true, any_inflight);
    osal_mutex_unlock(&g_bin_state_mutex);
    if (res != E528H_BIN_SEQ_OK) {
        e528h_uart0_send_frame(type, E528H_BIN_STATUS_CRC_ERR, seq, NULL, 0U);
        return false;
    }
    return true;
}

static bool accept_ctrl_seq(uint8_t type, uint16_t seq)
{
    uint64_t now = uapi_tcxo_get_us();
    bool expired_unknown = false;
    (void)osal_mutex_lock(&g_bin_state_mutex);
    bool any_inflight = (g_wired_pending != 0U) ||
                        e528h_bin_pipeline_sle_has_active_ex(&g_pipeline, now, &expired_unknown);
    if (expired_unknown) {
        e528h_bin_sle_session_note_unknown(&g_sle_session);
    }
    e528h_bin_seq_result_t res = e528h_bin_pipeline_accept_ctrl_seq(&g_pipeline, type, seq, any_inflight);
    osal_mutex_unlock(&g_bin_state_mutex);
    if (res != E528H_BIN_SEQ_OK) {
        e528h_uart0_send_frame(type, E528H_BIN_STATUS_CRC_ERR, seq, NULL, 0U);
        return false;
    }
    return true;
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

    out[0] = E528H_BIN_PROTO_VERSION;
    out[1] = flags;
    e528h_put_u16_le(out + 2U, DAP_PACKET_SIZE);
    e528h_put_u32_le(out + 4U, e528h_uart0_get_baudrate());
    out[8] = (uint8_t)st.saved_mode;
    out[9] = (uint8_t)st.active_role;
    out[10] = encode_link_state(&st);
    out[11] = st.tx_phy;
    out[12] = st.mcs;
    e528h_put_u16_le(out + 13U, st.conn_interval);
    e528h_put_u16_le(out + 15U, st.mtu_size);
    (void)memcpy(out + 17U, st.local_addr, 6U);
    (void)memcpy(out + 23U, st.peer_addr, 6U);
    if (st.peer_pinned) {
        (void)memcpy(out + 29U, st.pinned_addr, 6U);
    } else {
        (void)memset(out + 29U, 0, 6U);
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
    e528h_put_u16_le(out + 41U, (uint16_t)(E528H_FW_FEATURES |
                         (e528h_uart0_rx_dma_active() ? E528H_FEAT_SLE_RX_DMA_ACTIVE : 0U)));
    uint8_t wifi_state = (uint8_t)E528H_WIFI_STATE_UNAVAILABLE;
    int8_t wifi_rssi = 0;
    e528h_dap_wifi_get_summary(&wifi_state, &wifi_rssi);
    out[43] = wifi_state;
    out[44] = (uint8_t)wifi_rssi;
    (void)memset(out + 45U, 0, BIN_STATUS_GIT_SHA_SIZE);
    size_t sha_len = strlen(E528H_FW_GIT_SHA);
    if (sha_len > BIN_STATUS_GIT_SHA_SIZE) {
        sha_len = BIN_STATUS_GIT_SHA_SIZE;
    }
    if (sha_len > 0U) {
        (void)memcpy(out + 45U, E528H_FW_GIT_SHA, sha_len);
    }
    return BIN_STATUS_PAYLOAD_SIZE;
}

bool e528h_dap_bin_push_stream_data(uint16_t seq, const uint8_t *payload, uint16_t len)
{
    uint16_t expected_sid = g_sle_stream_session_id;
    return e528h_uart0_stream_push_sle(seq, payload, len, expected_sid);
}

bool e528h_dap_bin_send_stream(uint16_t seq, const uint8_t *payload, uint16_t len, const volatile bool *abort_flag)
{
    return e528h_uart0_stream_send_wired(seq, payload, len, abort_flag);
}

void e528h_dap_bin_reset_stream_tx(void)
{
    e528h_uart0_stream_reset();
}

void e528h_dap_bin_abort_stream_tx(void)
{
    e528h_uart0_stream_abort();
}

bool e528h_dap_bin_stream_tx_idle(void)
{
    return e528h_uart0_stream_tx_idle();
}

bool e528h_dap_bin_stream_available(void)
{
    return g_sle_stream_session_id == 0U && e528h_uart0_stream_tx_idle();
}

bool e528h_dap_bin_rx_pending(void)
{
    return e528h_uart0_rx_has_pending_readonly(g_parser.resync_pos, g_parser.resync_len);
}

void e528h_dap_bin_sle_disconnected(void)
{
    unsigned int irq = osal_irq_lock();
    g_sle_stream_keepalive_us = 0ULL;
    g_sle_stream_pending_keepalive_us = 0ULL;
    bool had_stream = (g_sle_stream_session_id != 0U);
    if (had_stream) {
        g_sle_stream_session_id = 0U;
    }
    e528h_bin_sle_session_on_disconnect(&g_sle_session);
    g_sle_stream_token = 0U;
    osal_irq_restore(irq);
    /* Wake TX / space waiters outside irq_lock (FW-H1). */
    e528h_dap_sle_set_flash_freeze(false);
    if (had_stream) {
        e528h_uart0_stream_abort();
    }
}

static void switch_uart0_to_binary(uint32_t baudrate)
{
    const e528h_dap_session_t at_session = { E528H_STREAM_SINK_UART, 0U };
    e528h_dap_release_session(at_session);
    g_wired_generation++;
    g_wired_retiring = false;
    g_session_nonce_valid = false;

    unsigned int irq = osal_irq_lock();
    g_sle_stream_session_id = 0U;
    g_sle_stream_token = 0U;
    g_sle_stream_keepalive_us = 0ULL;
    g_sle_stream_pending_keepalive_us = 0ULL;
    g_bin_wired_used = false;
    e528h_bin_sle_session_reset(&g_sle_session);
    osal_irq_restore(irq);
    reset_pipeline_state();

    if (!e528h_uart0_enter_binary(baudrate)) {
        e528h_dap_sle_set_async_mode(false);
        return;
    }
    e528h_dap_sle_set_async_mode(true);
    if (g_bin_tx_wake_ready) {
        osal_sem_up(&g_bin_tx_wake_sem);
    }
}

static void switch_uart0_to_at(void)
{
    unsigned int irq = osal_irq_lock();
    g_bin_wired_used = false;
    g_sle_stream_keepalive_us = 0ULL;
    g_sle_stream_pending_keepalive_us = 0ULL;
    osal_irq_restore(irq);
    e528h_uart0_exit_to_at();
    reset_pipeline_state();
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
        if (g_wired_rx_req.hdr.kind == BIN_WIRED_REQ_AT_JOB) {
            if (g_wired_rx_req.hdr.at_job != NULL) {
                g_wired_rx_req.hdr.at_job();
            }
            continue;
        }
        if (!g_wired_retiring) {
            const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, g_wired_generation };
            uint16_t len = e528h_dap_execute(g_wired_rx_req.packet, g_wired_rx_req.hdr.len, g_wired_dap_rsp, session,
                                             g_wired_rx_req.hdr.native);
            (void)osal_mutex_lock(&g_bin_state_mutex);
            e528h_bin_pipeline_store_cache(&g_pipeline, E528H_BIN_CMD_DAP_WIRED, g_wired_rx_req.hdr.seq,
                                           E528H_BIN_STATUS_OK, g_wired_dap_rsp, len);
            e528h_bin_pipeline_wired_clear_inflight(&g_pipeline, g_wired_rx_req.hdr.seq);
            osal_mutex_unlock(&g_bin_state_mutex);
            e528h_uart0_send_frame(E528H_BIN_CMD_DAP_WIRED, E528H_BIN_STATUS_OK, g_wired_rx_req.hdr.seq,
                                   g_wired_dap_rsp, len);
        } else {
            clear_wired_inflight(g_wired_rx_req.hdr.seq);
        }
        unsigned int irq = osal_irq_lock();
        g_wired_pending--;
        osal_irq_restore(irq);
    }
    return 0;
}

static bool queue_wired_command(uint16_t seq, const uint8_t *payload, uint16_t len, bool native)
{
    if (!mark_wired_inflight(seq)) {
        return false;
    }
    g_wired_tx_req.hdr.seq = seq;
    g_wired_tx_req.hdr.len = len;
    g_wired_tx_req.hdr.kind = BIN_WIRED_REQ_DAP;
    g_wired_tx_req.hdr.native = native;
    g_wired_tx_req.hdr.at_job = NULL;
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
    clear_wired_inflight(seq);
    return false;
}

bool e528h_dap_bin_submit_at_job(e528h_at_job_fn_t fn)
{
    if (fn == NULL || !g_bin_ready) {
        return false;
    }
    bin_wired_hdr_t hdr = {
        .seq = 0U,
        .len = 0U,
        .kind = BIN_WIRED_REQ_AT_JOB,
        .native = false,
        .at_job = fn,
    };
    return osal_msg_queue_write_copy(g_wired_commands, &hdr, sizeof(hdr), 0) == OSAL_SUCCESS;
}

static bool retire_bin_session(void)
{
    const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, g_wired_generation };
    (void)osal_mutex_lock(&g_bin_state_mutex);
    g_wired_retiring = true;
    osal_mutex_unlock(&g_bin_state_mutex);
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

    bool sle_inflight = has_active_sle_inflight();
    (void)osal_mutex_lock(&g_bin_state_mutex);
    unsigned int irq = osal_irq_lock();
    bool sle_dirty = e528h_bin_sle_session_is_dirty(&g_sle_session, sle_inflight) || g_sle_stream_session_id != 0U;
    uint32_t active_link_gen = g_sle_session.active_stream_link_gen;
    uint32_t active_stream_token = g_sle_stream_token;
    g_sle_stream_session_id = 0U;
    g_sle_stream_token = 0U;
    g_sle_stream_keepalive_us = 0ULL;
    g_sle_stream_pending_keepalive_us = 0ULL;
    g_bin_wired_used = false;
    e528h_bin_sle_session_reset(&g_sle_session);
    osal_irq_restore(irq);
    osal_mutex_unlock(&g_bin_state_mutex);
    e528h_uart0_host_stream_set_sink_only(false);
    e528h_dap_sle_set_flash_freeze(false);
    e528h_uart0_stream_abort();
    if (sle_dirty) {
        e528h_dap_sle_set_stream_interval_boost_for(false, active_link_gen, active_stream_token);
        e528h_dap_sle_restart_host_link();
    } else {
        e528h_dap_sle_set_stream_interval_boost_for(false, e528h_dap_sle_link_generation(), active_stream_token);
    }
    reset_pipeline_state();
    return e528h_uart0_stream_drain(BIN_TX_DRAIN_TIMEOUT_US);
}

static int bin_sle_reply_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!e528h_uart0_is_active()) {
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

        bool valid_reply = false;
        bool control = false;
        bool stream_started = false;
        bool stream_start_failed = false;
        bool stream_stop_reply = false;
        bool stream_stop_hdr_ok = false;
        uint8_t op_type = 0U;
        uint8_t op_subcmd = 0U;
        uint8_t op_stream_flags = 0U;
        uint16_t op_seq = 0U;
        uint16_t op_expected_sid = 0U;
        bool op_pre_dap_owned = false;
        uint32_t wired_gen = 0U;
        uint32_t link_gen = 0U;
        uint32_t stop_stream_token = 0U;
        bool expired_unknown = false;

        (void)osal_mutex_lock(&g_bin_state_mutex);
        (void)e528h_bin_pipeline_expire_sle_ex(&g_pipeline, uapi_tcxo_get_us(), &expired_unknown);
        if (expired_unknown) {
            e528h_bin_sle_session_note_unknown(&g_sle_session);
        }
        e528h_bin_sle_inflight_t *op = e528h_bin_pipeline_sle_find_by_tag(&g_pipeline, seq32);
        if (e528h_uart0_is_active() && !g_wired_retiring && op != NULL &&
            g_pipeline.wired_generation == g_wired_generation && op->link_generation == e528h_dap_sle_link_generation()) {
            control = (op->type == E528H_BIN_CMD_STREAM_CTRL_SLE);
            if (!control || (rsp_len >= 2U && g_async_rsp[0] == op->subcmd)) {
                valid_reply = true;
                op_type = op->type;
                op_subcmd = op->subcmd;
                op_stream_flags = op->stream_flags;
                op_seq = op->seq;
                op_expected_sid = op->expected_sid;
                op_pre_dap_owned = op->pre_stream_dap_owned;
                wired_gen = g_pipeline.wired_generation;
                link_gen = op->link_generation;
                stop_stream_token = g_sle_stream_token;
                op->completing = true;
                if (control && op_subcmd == STREAM_SUBCMD_START) {
                    if (g_async_rsp[1] == STREAM_STATUS_OK && rsp_len >= 10U) {
                        uint16_t sid = e528h_get_u16_le(g_async_rsp + 8U);
                        if (sid != 0U) {
                            unsigned int irq = osal_irq_lock();
                            g_sle_stream_session_id = sid;
                            g_sle_stream_token = seq32;
                            g_sle_stream_keepalive_us = g_sle_stream_pending_keepalive_us;
                            osal_irq_restore(irq);
                            e528h_uart0_host_stream_set_session_id(sid);
                            e528h_dap_sle_set_active_stream_sid(sid, link_gen);
                            stream_started = true;
                        } else {
                            stream_start_failed = true;
                        }
                    } else if (g_sle_stream_session_id == 0U) {
                        unsigned int irq = osal_irq_lock();
                        g_sle_stream_pending_keepalive_us = 0ULL;
                        osal_irq_restore(irq);
                        stream_start_failed = true;
                    }
                } else if (control && op_subcmd == STREAM_SUBCMD_STOP) {
                    stream_stop_reply = true;
                    uint16_t rsp_sid = (rsp_len >= 6U) ? e528h_get_u16_le(g_async_rsp + 4U) : 0U;
                    stream_stop_hdr_ok = (rsp_len >= 6U && g_async_rsp[1] == STREAM_STATUS_OK && g_async_rsp[2] == 0U &&
                                          (op_expected_sid == 0U || rsp_sid == op_expected_sid));
                    if (stream_stop_hdr_ok && op_expected_sid != 0U) {
                        /* Stop accepting further stream data into UART0 while draining already-queued frames. */
                        unsigned int irq = osal_irq_lock();
                        g_sle_stream_session_id = 0U;
                        g_sle_stream_keepalive_us = 0ULL;
                        g_sle_stream_pending_keepalive_us = 0ULL;
                        osal_irq_restore(irq);
                    }
                }
            }
        }
        /* Release g_bin_state_mutex BEFORE blocking stream drain or UART TX (FW-H4). */
        osal_mutex_unlock(&g_bin_state_mutex);

        if (!valid_reply) {
            continue;
        }
        bool uart_drained = true;
        if (stream_started) {
            e528h_dap_led_clear_error();
            e528h_dap_led_note_stream(E528H_STREAM_SINK_SLE);
        } else if (stream_start_failed) {
            if (g_async_rsp[1] == STREAM_STATUS_SWD_FAIL || g_async_rsp[1] == STREAM_STATUS_TIMER_FAIL) {
                e528h_dap_led_note_error();
            }
            e528h_dap_sle_set_stream_interval_boost_for(false, link_gen, seq32);
        } else if (stream_stop_reply && stream_stop_hdr_ok) {
            e528h_dap_led_clear_activity(E528H_STREAM_SINK_SLE);
            uart_drained = e528h_uart0_stream_drain(BIN_STREAM_DRAIN_TIMEOUT_US);
            if (!uart_drained) {
                g_async_rsp[1] = STREAM_STATUS_STOP_TIMEOUT;
            }
        }
        bool still_valid = false;
        bool stop_committed_clean = false;
        (void)osal_mutex_lock(&g_bin_state_mutex);
        if (e528h_uart0_is_active() && !g_wired_retiring && wired_gen == g_wired_generation) {
            still_valid = e528h_bin_pipeline_sle_finish(&g_pipeline, seq32, wired_gen,
                                                        e528h_dap_sle_link_generation(), g_async_rsp, rsp_len);
            if (still_valid) {
                if (control && op_subcmd == STREAM_SUBCMD_START) {
                    e528h_bin_sle_session_note_start_reply(&g_sle_session, link_gen, op_stream_flags,
                                                           op_pre_dap_owned, g_async_rsp, rsp_len);
                } else if (stream_stop_reply) {
                    stop_committed_clean = e528h_bin_sle_session_note_stop_reply(
                        &g_sle_session, link_gen, op_expected_sid, g_async_rsp, rsp_len, uart_drained, true);
                    if (stop_committed_clean && op_expected_sid != 0U) {
                        g_sle_stream_token = 0U;
                    }
                } else if (!control && op_subcmd == ID_DAP_Disconnect) {
                    bool other_inflight = e528h_bin_pipeline_sle_has_active(&g_pipeline, uapi_tcxo_get_us());
                    (void)e528h_bin_sle_session_note_dap_reply(&g_sle_session, op_subcmd, g_async_rsp, rsp_len,
                                                               other_inflight);
                }
            }
        }
        osal_mutex_unlock(&g_bin_state_mutex);
        if (still_valid) {
            e528h_uart0_send_sle_reply(wired_gen, link_gen, op_type, op_seq, g_async_rsp, rsp_len);
            if (stream_stop_reply && stop_committed_clean && op_expected_sid != 0U) {
                /* Schedule deferred interval restore & rate recovery AFTER a confirmed clean STOP reply. */
                e528h_dap_sle_on_stream_stop_confirmed(link_gen);
                e528h_dap_sle_set_stream_interval_boost_for(false, link_gen, stop_stream_token);
            }
        }
    }
    return 0;
}

static void abort_bin_transfer(uint8_t route)
{
    if (route == E528H_BIN_CMD_DAP_WIRED) {
        const e528h_dap_session_t session = { E528H_STREAM_SINK_UART, g_wired_generation };
        e528h_dap_abort_transfer(session);
    } else if (route == E528H_BIN_CMD_DAP_SLE) {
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
        e528h_put_u32_le(out + offset + 14U, entries[i].age_ms);
        offset = (uint16_t)(offset + BIN_SCAN_ENTRY_SIZE);
    }
    return offset;
}

static bool is_fast_inline_wired_dap(uint8_t cmd)
{
    return cmd == ID_DAP_Info || cmd == ID_DAP_HostStatus || cmd == ID_DAP_SWJ_Clock ||
           cmd == ID_DAP_TransferConfigure || cmd == ID_DAP_SWD_Configure;
}

static bool select_session_rx(uint8_t flags)
{
    if ((flags & BIN_SESSION_FLAG_SLE_RX_DMA) == 0U) {
        return e528h_uart0_select_sle_rx(false);
    }
    e528h_sle_status_t st;
    e528h_dap_sle_get_status(&st);
    uint8_t wifi = E528H_WIFI_STATE_UNAVAILABLE;
    int8_t rssi = 0;
    e528h_dap_wifi_get_summary(&wifi, &rssi);
    bool local_busy = (wifi != E528H_WIFI_STATE_OFF && wifi != E528H_WIFI_STATE_UNAVAILABLE) ||
                      e528h_dap_port_owner() != E528H_DAP_NONE ||
                      e528h_dap_stream_running_sink() != E528H_DAP_NONE;
    return e528h_uart0_select_sle_rx(e528h_uart_sle_rx_dma_allowed(
        e528h_uart0_get_baudrate(), true, (flags & BIN_SESSION_FLAG_WIRED) != 0U,
        st.active_role == E528H_ROLE_HOST, local_busy));
}

static bin_dispatch_action_t dispatch_bin_frame(uint8_t type, uint16_t seq, uint8_t *payload, uint16_t len, bool native)
{
    uint8_t status_buf[BIN_STATUS_PAYLOAD_SIZE];
    const e528h_dap_session_t wired_session = { E528H_STREAM_SINK_UART, g_wired_generation };
    if (g_wired_retiring && type != E528H_BIN_CMD_NEW_SESSION && type != E528H_BIN_CMD_EXIT_BIN &&
        type != E528H_BIN_CMD_PING && type != E528H_BIN_CMD_REBOOT) {
        if (type != E528H_BIN_CMD_TRANSFER_ABORT) {
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_BUSY, seq, NULL, 0U);
        }
        return BIN_ACTION_CONTINUE;
    }
    if ((type == E528H_BIN_CMD_DAP_WIRED || type == E528H_BIN_CMD_DAP_SLE) && len == 1U &&
        payload[0] == ID_DAP_TransferAbort) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
        if (!g_pipeline.seq_armed || seq == g_pipeline.expected_seq) {
            e528h_bin_pipeline_advance_seq(&g_pipeline, seq);
        }
        osal_mutex_unlock(&g_bin_state_mutex);
        abort_bin_transfer(type);
        return BIN_ACTION_CONTINUE;
    }
    switch (type) {
        case E528H_BIN_CMD_NEW_SESSION:
            if (len != BIN_SESSION_NONCE_SIZE && len != (BIN_SESSION_NONCE_SIZE + 1U)) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            {
                uint8_t flags = len > BIN_SESSION_NONCE_SIZE ? payload[BIN_SESSION_NONCE_SIZE] : 0U;
                bool wired_session_mode = (flags & BIN_SESSION_FLAG_WIRED) != 0U;
                if (!g_session_nonce_valid || memcmp(g_session_nonce, payload, sizeof(g_session_nonce)) != 0 ||
                    g_wired_retiring) {
                    if (!retire_bin_session() || !select_session_rx(flags)) {
                        e528h_uart0_send_frame(type, E528H_BIN_STATUS_BUSY, seq, NULL, 0U);
                        return BIN_ACTION_CONTINUE;
                    }
                    (void)osal_mutex_lock(&g_bin_state_mutex);
                    g_pipeline.wired_generation = ++g_wired_generation;
                    (void)memcpy(g_session_nonce, payload, sizeof(g_session_nonce));
                    g_session_nonce_valid = true;
                    g_wired_retiring = false;
                    osal_mutex_unlock(&g_bin_state_mutex);
                    e528h_dap_led_clear_error();
                }
                if (wired_session_mode && !g_bin_wired_session_paused) {
                    g_bin_wired_used = true;
                    g_bin_wired_session_paused = true;
                    e528h_dap_sle_set_wired_session_busy(true);
                }
            }
            (void)osal_mutex_lock(&g_bin_state_mutex);
            if (!g_pipeline.seq_armed || (int16_t)(seq - g_pipeline.expected_seq) >= 0) {
                e528h_bin_pipeline_advance_seq(&g_pipeline, seq);
            }
            osal_mutex_unlock(&g_bin_state_mutex);
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_OK, seq, payload, BIN_SESSION_NONCE_SIZE);
            return BIN_ACTION_CONTINUE;
        case E528H_BIN_CMD_TRANSFER_ABORT:
            if (seq == 0U && len == 1U) {
                abort_bin_transfer(payload[0]);
            }
            return BIN_ACTION_CONTINUE;
        case E528H_BIN_CMD_PING: {
            (void)osal_mutex_lock(&g_bin_state_mutex);
            bool can_resync = !g_session_nonce_valid || (int16_t)(seq - g_pipeline.expected_seq) > 0;
            bool idle = (g_wired_pending == 0U) && !e528h_bin_pipeline_sle_has_active(&g_pipeline, uapi_tcxo_get_us());
            if (!g_pipeline.seq_armed || seq == g_pipeline.expected_seq || (can_resync && idle)) {
                e528h_bin_pipeline_advance_seq(&g_pipeline, seq);
            }
            osal_mutex_unlock(&g_bin_state_mutex);
            uint16_t st_len = build_status_payload(status_buf);
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_OK, seq, status_buf, st_len);
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_DAP_WIRED: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t c_status = E528H_BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                e528h_uart0_send_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            /* Duplicate retry while wired command is still running on E528hWired (FW-H5). */
            if (is_wired_inflight(seq)) {
                return BIN_ACTION_CONTINUE;
            }
            if (!check_and_nack_data_seq(type, seq, true)) {
                return BIN_ACTION_CONTINUE;
            }
            if (e528h_uart0_rx_dma_active() && payload[0] != ID_DAP_Info) {
                advance_seq_locked_wrapper(seq);
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_BUSY, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (g_wired_pending == 0U && is_fast_inline_wired_dap(payload[0])) {
                if (payload[0] != ID_DAP_Info) {
                    g_bin_wired_used = true;
                    if (!e528h_bin_sle_session_is_dirty(&g_sle_session, false) && !g_bin_wired_session_paused) {
                        g_bin_wired_session_paused = true;
                        e528h_dap_sle_set_wired_session_busy(true);
                    }
                }
                advance_seq_locked_wrapper(seq);
                uint16_t rsp_len = e528h_dap_execute(payload, len, g_wired_dap_rsp, wired_session, native);
                store_reply_cache(E528H_BIN_CMD_DAP_WIRED, seq, E528H_BIN_STATUS_OK, g_wired_dap_rsp, rsp_len);
                e528h_uart0_send_frame(E528H_BIN_CMD_DAP_WIRED, E528H_BIN_STATUS_OK, seq, g_wired_dap_rsp, rsp_len);
                return BIN_ACTION_CONTINUE;
            }
            if (queue_wired_command(seq, payload, len, native)) {
                if (payload[0] != ID_DAP_Info) {
                    g_bin_wired_used = true;
                    if (!e528h_bin_sle_session_is_dirty(&g_sle_session, false) && !g_bin_wired_session_paused) {
                        g_bin_wired_session_paused = true;
                        e528h_dap_sle_set_wired_session_busy(true);
                    }
                }
                advance_seq_locked_wrapper(seq);
            } else {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_CRC_ERR, seq, NULL, 0U);
            }
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_DAP_SLE: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (handle_sle_duplicate(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            if (!check_and_nack_data_seq(type, seq, true)) {
                return BIN_ACTION_CONTINUE;
            }
            if (payload[0] != ID_DAP_Info && payload[0] != ID_DAP_Disconnect) {
                /* Wait for any pending interval restore and post-STOP rate recovery before interactive DAP. */
                e528h_dap_sle_ensure_param_settled(true);
                e528h_dap_sle_ensure_rate_recovered();
            }
            uint32_t tag = next_sle_dap_tag(native);
            bool idempotent = e528h_bin_sle_cmd_is_idempotent(type, payload, len);
            uint64_t expire_us = e528h_bin_sle_cmd_expire_us(type, payload, len);
            if (!mark_sle_inflight(type, seq, tag, payload[0], 0U, 0U, expire_us, idempotent, NULL)) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            advance_seq_locked_wrapper(seq);
            if (!e528h_dap_sle_send_async(tag, payload, len)) {
                clear_sle_inflight(tag);
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_SLE_LINK, seq, NULL, 0U);
            } else if (payload[0] != ID_DAP_Info && payload[0] != ID_DAP_Disconnect) {
                e528h_dap_led_note_command(E528H_STREAM_SINK_SLE, payload[0]);
                (void)osal_mutex_lock(&g_bin_state_mutex);
                e528h_bin_sle_session_note_dap_sent(&g_sle_session, payload[0]);
                osal_mutex_unlock(&g_bin_state_mutex);
                if (g_bin_wired_session_paused) {
                    g_bin_wired_session_paused = false;
                    e528h_dap_sle_set_wired_session_busy(false);
                }
            } else if (payload[0] == ID_DAP_Disconnect) {
                e528h_dap_led_clear_activity(E528H_STREAM_SINK_SLE);
            }
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_SET_ROLE: {
            uint8_t c_status = E528H_BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                e528h_uart0_send_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            if (len < 1U) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t mode = payload[0];
            bool persist = (len >= 2U) && (payload[1] != 0U);
            if (!(mode <= 2U || (mode == 3U && !persist))) {
                uint16_t st_len = build_status_payload(status_buf);
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, status_buf, st_len);
                return BIN_ACTION_CONTINUE;
            }
            if (!accept_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            if (mode != 3U && mode != E528H_BOOT_HOST && !e528h_uart0_select_sle_rx(false)) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_BUSY, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            advance_seq_locked_wrapper(seq);
            bool ok = false;
            if (mode == 3U) {
                ok = e528h_dap_sle_unpair_all();
            } else {
                if (g_bin_wired_session_paused) {
                    g_bin_wired_session_paused = false;
                    e528h_dap_sle_set_wired_session_busy(false);
                }
                ok = e528h_dap_sle_set_mode((e528h_boot_mode_t)mode, persist);
            }
            uint8_t rsp_status = ok ? E528H_BIN_STATUS_OK : E528H_BIN_STATUS_PARAM_ERR;
            uint16_t st_len = build_status_payload(status_buf);
            store_reply_cache(type, seq, rsp_status, status_buf, st_len);
            e528h_uart0_send_frame(type, rsp_status, seq, status_buf, st_len);
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_SET_PEER: {
            uint8_t c_status = E528H_BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                e528h_uart0_send_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            if (len < 2U) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            bool pinned = payload[0] != 0U;
            bool persist = payload[1] != 0U;
            if (pinned && len < 8U) {
                uint16_t st_len = build_status_payload(status_buf);
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, status_buf, st_len);
                return BIN_ACTION_CONTINUE;
            }
            if (!accept_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            bool ok = pinned ? e528h_dap_sle_set_peer(payload + 2U, persist) : e528h_dap_sle_set_peer(NULL, persist);
            uint8_t rsp_status = ok ? E528H_BIN_STATUS_OK : E528H_BIN_STATUS_PARAM_ERR;
            uint16_t st_len = build_status_payload(status_buf);
            store_reply_cache(type, seq, rsp_status, status_buf, st_len);
            e528h_uart0_send_frame(type, rsp_status, seq, status_buf, st_len);
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_SET_INTV: {
            uint8_t c_status = E528H_BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                e528h_uart0_send_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            if (len < 2U) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (!accept_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            uint16_t slots = e528h_get_u16_le(payload);
            bool ok = e528h_dap_sle_set_conn_interval(slots);
            uint8_t rsp_status = ok ? E528H_BIN_STATUS_OK : E528H_BIN_STATUS_PARAM_ERR;
            uint16_t st_len = build_status_payload(status_buf);
            store_reply_cache(type, seq, rsp_status, status_buf, st_len);
            e528h_uart0_send_frame(type, rsp_status, seq, status_buf, st_len);
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_STREAM_CTRL_SLE: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (handle_sle_duplicate(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            if (!check_and_nack_stream_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            const uint8_t *fwd_payload = payload;
            bool pre_boosted = false;
            uint32_t tag = SLE_TAG_STREAM_CTRL | (uint32_t)++g_sle_ctrl_sequence;
            uint32_t boost_link_gen = e528h_dap_sle_link_generation();
            uint8_t stream_flags = (payload[0] == STREAM_SUBCMD_START && len >= 3U) ? payload[2] : 0U;
            uint16_t expected_sid = (payload[0] == STREAM_SUBCMD_STOP) ? g_sle_stream_session_id : 0U;
            if (payload[0] == STREAM_SUBCMD_START && g_sle_stream_session_id == 0U) {
                if (e528h_dap_stream_session_active(wired_session) || !e528h_uart0_stream_tx_idle()) {
                    advance_seq_locked_wrapper(seq);
                    e528h_uart0_send_frame(type, E528H_BIN_STATUS_BUSY, seq, NULL, 0U);
                    return BIN_ACTION_CONTINUE;
                }
                e528h_uart0_stream_reset();
                uint64_t ka_us = 0ULL;
                if (len >= 20U) {
                    uint16_t ka_ms = e528h_get_u16_le(payload + 18U);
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
                unsigned int irq = osal_irq_lock();
                g_sle_stream_pending_keepalive_us = ka_us;
                osal_irq_restore(irq);
                /* Boost SLE interval to 4.00 ms BEFORE Target begins high-rate sampling. */
                e528h_dap_sle_set_stream_interval_boost_for(true, boost_link_gen, tag);
                pre_boosted = true;
            }
            bool idempotent = e528h_bin_sle_cmd_is_idempotent(type, payload, len);
            uint64_t expire_us = e528h_bin_sle_cmd_expire_us(type, payload, len);
            if (!mark_sle_inflight(type, seq, tag, payload[0], stream_flags, expected_sid, expire_us, idempotent,
                                   &boost_link_gen)) {
                if (pre_boosted) {
                    e528h_dap_sle_set_stream_interval_boost_for(false, boost_link_gen, tag);
                }
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_CRC_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            advance_seq_locked_wrapper(seq);
            if (!e528h_dap_sle_send_async(tag, fwd_payload, len)) {
                clear_sle_inflight(tag);
                unsigned int irq = osal_irq_lock();
                g_sle_stream_pending_keepalive_us = 0ULL;
                osal_irq_restore(irq);
                if (pre_boosted) {
                    e528h_dap_sle_set_stream_interval_boost_for(false, boost_link_gen, tag);
                }
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_SLE_LINK, seq, NULL, 0U);
            } else if (payload[0] == STREAM_SUBCMD_START) {
                if (g_bin_wired_session_paused) {
                    g_bin_wired_session_paused = false;
                    e528h_dap_sle_set_wired_session_busy(false);
                }
            }
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_STREAM_CTRL_WIRED: {
            if (len == 0U || len > DAP_PACKET_SIZE) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t c_status = E528H_BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                e528h_uart0_send_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            if (!check_and_nack_data_seq(type, seq, false)) {
                return BIN_ACTION_CONTINUE;
            }
            if (e528h_uart0_rx_dma_active()) {
                advance_seq_locked_wrapper(seq);
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_BUSY, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            g_bin_wired_used = true;
            if (!e528h_bin_sle_session_is_dirty(&g_sle_session, false) && !g_bin_wired_session_paused) {
                g_bin_wired_session_paused = true;
                e528h_dap_sle_set_wired_session_busy(true);
            }
            advance_seq_locked_wrapper(seq);
            wait_wired_commands();
            uint16_t rsp_len = e528h_dap_stream_handle_ctrl(payload, len, g_wired_rsp, wired_session);
            if (rsp_len == 0U || rsp_len > DAP_PACKET_SIZE) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            store_reply_cache(type, seq, E528H_BIN_STATUS_OK, g_wired_rsp, rsp_len);
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_OK, seq, g_wired_rsp, rsp_len);
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_STREAM_HOST_CTRL: {
            uint8_t c_status = E528H_BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                e528h_uart0_send_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t op = (len >= 1U) ? payload[0] : BIN_HOST_CTRL_GET_STATS;
            bool valid_op = (op == BIN_HOST_CTRL_GET_STATS) ||
                            (op == BIN_HOST_CTRL_RESET_STATS) ||
                            (op == BIN_HOST_CTRL_SET_SINK_ONLY && len >= 2U) ||
                            (op == BIN_HOST_CTRL_SET_RATE_POLICY && len >= 3U && payload[1] <= 1U && payload[2] <= 3U) ||
                            (op == BIN_HOST_CTRL_SET_FLASH_FREEZE && len >= 2U);
            if (!valid_op) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (!accept_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            if (op == BIN_HOST_CTRL_SET_SINK_ONLY) {
                e528h_uart0_host_stream_set_sink_only(payload[1] != 0U);
            } else if (op == BIN_HOST_CTRL_RESET_STATS) {
                e528h_uart0_host_stream_reset_stats();
            } else if (op == BIN_HOST_CTRL_SET_RATE_POLICY) {
                (void)e528h_dap_sle_set_rate_policy(payload[1], payload[2]);
            } else if (op == BIN_HOST_CTRL_SET_FLASH_FREEZE) {
                (void)e528h_dap_sle_set_flash_freeze(payload[1] != 0U);
            }
            uint8_t host_stats[E528H_UART0_HOST_STATS_PAYLOAD_SIZE];
            uint16_t st_len = e528h_uart0_host_stream_build_stats(host_stats);
            store_reply_cache(type, seq, E528H_BIN_STATUS_OK, host_stats, st_len);
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_OK, seq, host_stats, st_len);
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_SCAN: {
            uint8_t c_status = E528H_BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                e528h_uart0_send_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            bool active = false;
            uint32_t duration_ms = BIN_SCAN_DEFAULT_MS;
            if (len == 0U || (len == 1U && payload[0] == 0U)) {
                active = false;
            } else if (payload[0] == 1U && (len == 1U || len == 3U)) {
                active = true;
                if (len == 3U) {
                    duration_ms = e528h_get_u16_le(payload + 1U);
                    if (duration_ms == 0U) {
                        duration_ms = BIN_SCAN_DEFAULT_MS;
                    } else if (duration_ms < BIN_SCAN_MIN_MS || duration_ms > BIN_SCAN_MAX_MS) {
                        e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                        return BIN_ACTION_CONTINUE;
                    }
                }
            } else {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (!accept_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            if (active && (!e528h_dap_bin_stream_available() || !e528h_dap_sle_active_scan(duration_ms))) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_BUSY, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            uint8_t scan_rsp[2U + E528H_SCAN_CACHE_MAX * BIN_SCAN_ENTRY_SIZE];
            uint16_t rsp_len = build_scan_payload(scan_rsp, active);
            store_reply_cache(type, seq, E528H_BIN_STATUS_OK, scan_rsp, rsp_len);
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_OK, seq, scan_rsp, rsp_len);
            return BIN_ACTION_CONTINUE;
        }
#ifdef E528H_RF_LAB
        case E528H_BIN_CMD_RF_POWER: {
            /* Power changes are confined to AT before a session. BIN only reads the level. */
            if (!accept_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            uint8_t info[E528H_PWR_REPLY_SIZE];
            if (len == 0U && e528h_rf_lab_power(NULL, 0U, info)) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_OK, seq, info, sizeof(info));
            } else {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
            }
            return BIN_ACTION_CONTINUE;
        }
#endif
        case E528H_BIN_CMD_IDENTIFY: {
            uint8_t c_status = E528H_BIN_STATUS_OK;
            uint16_t c_len = 0U;
            if (lookup_reply_cache(type, seq, &c_status, &c_len, g_cached_rsp_copy)) {
                e528h_uart0_send_frame(type, c_status, seq, c_len > 0U ? g_cached_rsp_copy : NULL, c_len);
                return BIN_ACTION_CONTINUE;
            }
            bool use_default = (len == 0U);
            uint32_t duration_ms = 0U;
            if (len == 2U) {
                duration_ms = e528h_get_u16_le(payload);
            } else if (!use_default) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (!use_default && duration_ms > E528H_IDENTIFY_MAX_MS) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (!accept_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            (void)e528h_identify_trigger(duration_ms, use_default);
            store_reply_cache(type, seq, E528H_BIN_STATUS_OK, NULL, 0U);
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_OK, seq, NULL, 0U);
            return BIN_ACTION_CONTINUE;
        }
        case E528H_BIN_CMD_EXIT_BIN: {
            if (!accept_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            if (!retire_bin_session()) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_BUSY, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            e528h_dap_sle_set_async_mode(false);
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_OK, seq, NULL, 0U);
            return BIN_ACTION_EXIT_AT;
        }
        case E528H_BIN_CMD_REBOOT: {
            if (len > 1U) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_PARAM_ERR, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            if (!accept_ctrl_seq(type, seq)) {
                return BIN_ACTION_CONTINUE;
            }
            if (!retire_bin_session()) {
                e528h_uart0_send_frame(type, E528H_BIN_STATUS_BUSY, seq, NULL, 0U);
                return BIN_ACTION_CONTINUE;
            }
            e528h_dap_sle_set_async_mode(false);
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_OK, seq, NULL, 0U);
            return BIN_ACTION_REBOOT;
        }
        default:
            e528h_uart0_send_frame(type, E528H_BIN_STATUS_UNKNOWN_CMD, seq, NULL, 0U);
            return BIN_ACTION_CONTINUE;
    }
}

static void check_sle_stream_keepalive(void)
{
    unsigned int irq = osal_irq_lock();
    uint16_t sid = g_sle_stream_session_id;
    uint64_t ka_us = g_sle_stream_keepalive_us;
    osal_irq_restore(irq);
    if (sid == 0U || ka_us == 0ULL) {
        return;
    }
    uint64_t last_rx = e528h_uart0_last_rx_us();
    uint64_t now = uapi_tcxo_get_us();
    if (now >= last_rx && (now - last_rx) >= ka_us) {
        (void)osal_mutex_lock(&g_bin_state_mutex);
        irq = osal_irq_lock();
        g_sle_stream_session_id = 0U;
        uint32_t tok = g_sle_stream_token;
        uint32_t lgen = g_sle_session.active_stream_link_gen;
        g_sle_stream_token = 0U;
        g_sle_stream_keepalive_us = 0ULL;
        g_sle_stream_pending_keepalive_us = 0ULL;
        e528h_bin_sle_session_note_unknown(&g_sle_session);
        osal_irq_restore(irq);
        osal_mutex_unlock(&g_bin_state_mutex);
        e528h_uart0_stream_abort();
        e528h_dap_sle_set_stream_interval_boost_for(false, lgen, tok);
        e528h_dap_led_clear_activity(E528H_STREAM_SINK_SLE);
        /* Retry SLE stream stop and escalate to link restart if stop fails while still linked (FW-M5). */
        const uint8_t stop_cmd[] = { STREAM_SUBCMD_STOP };
        bool stop_sent = false;
        for (uint8_t attempt = 0U; attempt < 3U && !stop_sent; attempt++) {
            uint32_t tag = SLE_TAG_STREAM_CTRL | (uint32_t)++g_sle_ctrl_sequence;
            if (e528h_dap_sle_send_async(tag, stop_cmd, sizeof(stop_cmd))) {
                stop_sent = true;
            } else if (attempt + 1U < 3U && e528h_dap_sle_link_ready()) {
                osal_msleep(20U);
            }
        }
        if (!stop_sent && e528h_dap_sle_link_ready()) {
            e528h_dap_sle_restart_host_link();
        }
    }
}

static void handle_crc_nack(uint8_t type, uint16_t seq)
{
    if (!e528h_bin_cmd_allows_nack(type)) {
        return;
    }
    (void)osal_mutex_lock(&g_bin_state_mutex);
    if (g_pipeline.seq_armed && seq == g_pipeline.expected_seq) {
        g_pipeline.gap_nacked = true;
    }
    osal_mutex_unlock(&g_bin_state_mutex);
    e528h_uart0_send_frame(type, E528H_BIN_STATUS_CRC_ERR, seq, NULL, 0U);
}

static int bin_worker_task(void *arg)
{
    (void)arg;
    e528h_bin_parser_reset(&g_parser);

    for (;;) {
        uint32_t enter_baud = 0U;
        unsigned int irq = osal_irq_lock();
        enter_baud = g_pending_enter_baud;
        osal_irq_restore(irq);

        if (enter_baud != 0U) {
            /* Keep g_pending_enter_baud non-zero across the AT delay to block re-entry (FW-M3). */
            osal_msleep(BIN_ENTER_DELAY_MS);
            e528h_bin_parser_reset(&g_parser);
            switch_uart0_to_binary(enter_baud);
            irq = osal_irq_lock();
            g_pending_enter_baud = 0U;
            osal_irq_restore(irq);
            continue;
        }

        if (!e528h_uart0_is_active()) {
            e528h_uart0_rx_wait_inactive(200U);
            continue;
        }

        check_sle_stream_keepalive();
        if (e528h_uart0_should_fallback(uapi_tcxo_get_us())) {
            e528h_dap_led_note_error();
            (void)retire_bin_session();
            e528h_dap_sle_set_async_mode(false);
            switch_uart0_to_at();
            e528h_bin_parser_reset(&g_parser);
            continue;
        }

        e528h_uart0_rx_sync_head();
        bool exited = false;
        bool consumed_any = false;
        while (g_parser.resync_pos < g_parser.resync_len || e528h_uart0_rx_has_data()) {
            consumed_any = true;
            e528h_bin_frame_view_t frame;
            e528h_bin_parse_event_t ev = E528H_BIN_EVENT_NONE;

            if (g_parser.resync_pos < g_parser.resync_len) {
                ev = e528h_bin_parser_feed_resync(&g_parser, &frame);
            } else if (g_parser.state == E528H_BIN_PARSE_BODY) {
                uint16_t rem = (uint16_t)(g_parser.body_len - g_parser.idx);
                uint32_t chunk = e528h_uart0_rx_pop_chunk(g_parser.body + g_parser.idx, rem);
                g_parser.idx = (uint16_t)(g_parser.idx + (uint16_t)chunk);
                if (g_parser.idx >= g_parser.body_len) {
                    ev = e528h_bin_parser_finish_body(&g_parser, &frame);
                }
            } else {
                uint8_t byte = 0U;
                if (!e528h_uart0_rx_pop_byte(&byte)) {
                    break;
                }
                ev = e528h_bin_parser_feed_byte(&g_parser, byte, &frame);
            }

            if (ev == E528H_BIN_EVENT_FRAME_OK) {
                e528h_uart0_note_rx_valid(uapi_tcxo_get_us());
                bin_dispatch_action_t action =
                    dispatch_bin_frame(frame.type, frame.seq, frame.payload, frame.len, frame.native);
                if (action == BIN_ACTION_EXIT_AT) {
                    switch_uart0_to_at();
                    e528h_bin_parser_reset(&g_parser);
                    exited = true;
                } else if (action == BIN_ACTION_REBOOT) {
                    switch_uart0_to_at();
                    e528h_dap_reboot_now();
                    exited = true;
                }
            } else if (ev == E528H_BIN_EVENT_CRC_ERR) {
                handle_crc_nack(frame.type, frame.seq);
            } else if (ev == E528H_BIN_EVENT_AT_ESCAPE) {
                uint64_t now = uapi_tcxo_get_us();
                uint64_t last_rx = e528h_uart0_last_rx_us();
                if (now >= last_rx && (now - last_rx) >= E528H_UART0_RX_ERROR_QUIET_US) {
                    (void)retire_bin_session();
                    e528h_dap_sle_set_async_mode(false);
                    switch_uart0_to_at();
                    e528h_bin_parser_reset(&g_parser);
                    exited = true;
                }
            }

            if (exited) {
                break;
            }
            if (!e528h_uart0_rx_has_data() && g_parser.resync_pos == g_parser.resync_len) {
                e528h_uart0_rx_sync_head();
            }
        }
        if (exited) {
            continue;
        }
        if (consumed_any) {
            g_parser.parse_last_rx_us = uapi_tcxo_get_us();
        }

        if (e528h_uart0_rx_dma_active()) {
            e528h_uart0_rx_sync_head();
            uint64_t now = uapi_tcxo_get_us();
            if (e528h_uart0_rx_has_data() || g_pending_enter_baud != 0U ||
                e528h_uart0_should_fallback(now)) {
                continue;
            }
            if (g_parser.state != E528H_BIN_PARSE_MAGIC_0 && g_parser.parse_last_rx_us != 0ULL &&
                now >= g_parser.parse_last_rx_us &&
                (now - g_parser.parse_last_rx_us) >= (uint64_t)BIN_FRAME_TIMEOUT_MS * 1000ULL) {
                uint8_t nack_type = 0U;
                uint16_t nack_seq = 0U;
                if (e528h_bin_parser_handle_timeout(&g_parser, &nack_type, &nack_seq)) {
                    handle_crc_nack(nack_type, nack_seq);
                }
                continue;
            }

            uint32_t step_us = BIN_RX_DMA_POLL_IDLE_US;
            uint32_t baud = e528h_uart0_get_baudrate();
            uint64_t last_rx = e528h_uart0_last_rx_us();
            if (g_parser.state == E528H_BIN_PARSE_BODY && g_parser.body_len > g_parser.idx) {
                uint32_t rem = (uint32_t)(g_parser.body_len - g_parser.idx);
                uint32_t byte_us = (baud >= 2000000U) ? 5U : ((baud >= 1500000U) ? 7U : 11U);
                step_us = rem * byte_us + 50U;
                if (step_us < BIN_RX_DMA_POLL_MIN_US) {
                    step_us = BIN_RX_DMA_POLL_MIN_US;
                } else if (step_us > BIN_RX_DMA_POLL_MAX_US) {
                    step_us = BIN_RX_DMA_POLL_MAX_US;
                }
            } else if ((now >= last_rx && (now - last_rx) < BIN_RX_DMA_ACTIVE_WINDOW_US) ||
                       has_active_sle_inflight()) {
                step_us = BIN_RX_DMA_POLL_ACTIVE_US;
            }
            e528h_uart0_rx_wait_dma(step_us);
            continue;
        }

        if (e528h_uart0_rx_wait_irq(BIN_FRAME_TIMEOUT_MS, g_pending_enter_baud != 0U)) {
            uint8_t nack_type = 0U;
            uint16_t nack_seq = 0U;
            if (e528h_bin_parser_handle_timeout(&g_parser, &nack_type, &nack_seq)) {
                handle_crc_nack(nack_type, nack_seq);
            }
        }
    }
    return 0;
}

bool e528h_dap_bin_schedule_enter(uint32_t baudrate)
{
    if (!e528h_uart0_is_supported_baud(baudrate) || !g_bin_ready) {
        return false;
    }
    unsigned int irq = osal_irq_lock();
    bool scheduled = e528h_uart_enter_try_schedule(e528h_uart0_is_active(), &g_pending_enter_baud, baudrate);
    osal_irq_restore(irq);
    if (!scheduled) {
        return false;
    }
    e528h_uart0_rx_wake();
    return true;
}

bool e528h_dap_bin_is_active(void)
{
    return e528h_uart0_is_active();
}

bool e528h_dap_bin_wired_active(void)
{
    return e528h_uart0_is_active() && g_bin_wired_used;
}

bool e528h_dap_bin_wired_session_is_current(uint32_t generation)
{
    return e528h_uart0_is_active() ? !g_wired_retiring && generation == g_wired_generation : generation == 0U;
}

uint64_t e528h_dap_bin_last_rx_us(void)
{
    return e528h_uart0_last_rx_us();
}

uint32_t e528h_dap_bin_get_baudrate(void)
{
    return e528h_uart0_get_baudrate();
}

void e528h_dap_bin_start(void)
{
    if (osal_mutex_init(&g_bin_state_mutex) == OSAL_SUCCESS) {
        g_bin_state_mutex_ready = true;
    }
    if (osal_sem_init(&g_bin_tx_wake_sem, 0) == OSAL_SUCCESS) {
        g_bin_tx_wake_ready = true;
    }
    if (!g_bin_state_mutex_ready || !e528h_uart0_init() ||
        osal_msg_queue_create("bin_wired", E528H_BIN_INFLIGHT_SLOTS, &g_wired_commands, 0,
                              sizeof(bin_wired_request_t)) != OSAL_SUCCESS) {
        osal_printk("E528H BIN DAP: could not initialize UART workers\r\n");
        return;
    }

    osal_kthread_lock();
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
    g_bin_ready = rx_task != NULL && tx_task != NULL && wired_task != NULL;
    osal_kthread_unlock();
}
