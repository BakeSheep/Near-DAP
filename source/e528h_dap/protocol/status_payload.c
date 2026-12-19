/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "protocol/status_payload.h"

#include <string.h>
#include "protocol/bin_frame.h"

static uint8_t encode_link_state(const e528h_status_sle_t *st)
{
    if (!st->sle_enabled) {
        return 0U; /* OFF */
    }
    if (st->link_ready) {
        return 5U; /* READY */
    }
    if (st->connected) {
        return 4U; /* CONN (handshake in progress) */
    }
    if (st->connecting) {
        return 6U; /* CONNECTING */
    }
    if (st->scanning) {
        return 3U; /* SCAN */
    }
    if (st->advertising) {
        return 2U; /* ADV */
    }
    return 1U; /* IDLE */
}

uint8_t e528h_sle_recommended_pipeline_depth(const e528h_status_sle_t *sle, uint32_t uart_baudrate,
                                             bool rx_dma_active, uint8_t session_profile)
{
    if (sle == NULL || session_profile != E528H_STATUS_PROFILE_FLASH) {
        return E528H_SLE_PIPELINE_DEPTH_SINGLE;
    }
    if (!sle->link_ready || sle->tx_phy != 2U || uart_baudrate != 2000000U || !rx_dma_active) {
        return E528H_SLE_PIPELINE_DEPTH_SINGLE;
    }
    if (sle->conn_interval == 0U || sle->conn_interval > E528H_SLE_PIPELINE_MAX_INTERVAL) {
        return E528H_SLE_PIPELINE_DEPTH_SINGLE;
    }
    if (sle->link_rssi < 0 && sle->link_rssi < E528H_SLE_PIPELINE_MIN_RSSI_DBM) {
        return E528H_SLE_PIPELINE_DEPTH_SINGLE;
    }
    return E528H_SLE_PIPELINE_DEPTH_FLASH;
}

uint16_t e528h_build_status_payload(const e528h_status_inputs_t *in, uint8_t out[E528H_STATUS_PAYLOAD_SIZE])
{
    if (in == NULL || out == NULL) {
        return 0U;
    }
    const e528h_status_sle_t *st = &in->sle;

    uint8_t flags = (1U << 6U); /* bit6=pipelined */
    if (in->stream_ready) {
        flags |= (1U << 7U);
    }
    if (st->sle_enabled) {
        flags |= (1U << 0U);
    }
    if (st->connected) {
        flags |= (1U << 1U);
    }
    if (st->link_ready) {
        flags |= (1U << 2U);
    }
    if (st->peer_pinned) {
        flags |= (1U << 3U);
    }
    if (st->advertising) {
        flags |= (1U << 4U);
    }
    if (st->scanning) {
        flags |= (1U << 5U);
    }

    uint8_t side_and_wifi = (uint8_t)((uint8_t)st->link_side & E528H_STATUS_SIDE_MASK);
    if (in->wifi_saved) {
        side_and_wifi |= E528H_STATUS_WIFI_SAVED_BIT;
    }

    out[0] = E528H_BIN_PROTO_VERSION;
    out[1] = flags;
    e528h_put_u16_le(out + 2U, DAP_PACKET_SIZE);
    e528h_put_u32_le(out + 4U, in->uart_baudrate);
    out[8] = (uint8_t)in->board_mode;
    out[9] = side_and_wifi;
    out[10] = encode_link_state(st);
    out[11] = st->tx_phy;
    out[12] = st->mcs;
    e528h_put_u16_le(out + 13U, st->conn_interval);
    e528h_put_u16_le(out + 15U, st->mtu_size);
    (void)memcpy(out + 17U, st->local_addr, 6U);
    if (st->connected) {
        (void)memcpy(out + 23U, st->peer_addr, 6U);
    } else {
        (void)memset(out + 23U, 0, 6U);
    }
    if (st->peer_pinned) {
        (void)memcpy(out + 29U, st->pinned_addr, 6U);
    } else {
        (void)memset(out + 29U, 0, 6U);
    }

    uint8_t owner_code = 0U;
    if (in->port_owner == E528H_STREAM_SINK_UART) {
        owner_code = 1U;
    } else if (in->port_owner == E528H_STREAM_SINK_SLE) {
        owner_code = 2U;
    } else if (in->port_owner == E528H_STREAM_SINK_WIFI) {
        owner_code = 3U;
    }

    out[35] = in->fw_major;
    out[36] = in->fw_minor;
    out[37] = in->fw_patch;
    out[38] = E528H_STATUS_MAX_STREAM_VARS;
    out[39] = owner_code;
    out[40] = (uint8_t)st->link_rssi;
    uint16_t features = in->fw_features;
    if (in->rx_dma_active) {
        features |= E528H_STATUS_FEAT_SLE_RX_DMA_ACTIVE;
    }
    e528h_put_u16_le(out + 41U, features);
    out[43] = in->wifi_state;
    out[44] = (uint8_t)in->wifi_rssi;
    (void)memset(out + 45U, 0, E528H_STATUS_GIT_SHA_SIZE);
    if (in->git_sha != NULL) {
        size_t sha_len = strlen(in->git_sha);
        if (sha_len > E528H_STATUS_GIT_SHA_SIZE) {
            sha_len = E528H_STATUS_GIT_SHA_SIZE;
        }
        if (sha_len > 0U) {
            (void)memcpy(out + 45U, in->git_sha, sha_len);
        }
    }
    out[53] = e528h_sle_recommended_pipeline_depth(st, in->uart_baudrate, in->rx_dma_active, in->session_profile);
    (void)memcpy(out + 54U, in->wifi_ip, 4U);
    return E528H_STATUS_PAYLOAD_SIZE;
}
