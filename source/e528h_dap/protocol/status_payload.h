/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_PROTOCOL_STATUS_PAYLOAD_H
#define E528H_PROTOCOL_STATUS_PAYLOAD_H

#include <stdbool.h>
#include <stdint.h>
#include "core/session.h"
#include "transport/sle_state.h"
#include "DAP_config.h"

#define E528H_STATUS_PAYLOAD_SIZE 58U
#define E528H_STATUS_GIT_SHA_SIZE 8U

#define E528H_STATUS_MAX_STREAM_VARS 48U
#define E528H_STATUS_FEAT_SLE_RX_DMA_ACTIVE (1U << 10U)
#define E528H_STATUS_PROFILE_DEFAULT 0U
#define E528H_STATUS_PROFILE_FLASH 1U
#define E528H_STATUS_PROFILE_DEBUG_RTT 2U
#define E528H_STATUS_PROFILE_STREAM 3U

/* Byte 9 bitfield: bits 0..1 = internal SLE link side (0=NONE,1=INITIATOR,2=RESPONDER), bit 2 = wifi_saved. */
#define E528H_STATUS_SIDE_MASK 0x03U
#define E528H_STATUS_WIFI_SAVED_BIT 0x04U

#define E528H_SLE_PIPELINE_MIN_RSSI_DBM (-75)
#define E528H_SLE_PIPELINE_MAX_INTERVAL 0x0CU
#define E528H_SLE_PIPELINE_DEPTH_FLASH 3U
#define E528H_SLE_PIPELINE_DEPTH_SINGLE 1U

typedef struct {
    e528h_sle_link_side_t link_side;
    bool sle_enabled;
    bool advertising;
    bool scanning;
    bool connecting;
    bool connected;
    bool link_ready;
    bool peer_pinned;
    uint8_t tx_phy;
    uint8_t mcs;
    uint16_t conn_interval;
    uint16_t mtu_size;
    int8_t link_rssi;
    uint8_t local_addr[6];
    uint8_t peer_addr[6];
    uint8_t pinned_addr[6];
} e528h_status_sle_t;

typedef struct {
    e528h_mode_t board_mode;
    e528h_status_sle_t sle;
    bool stream_ready;
    uint32_t uart_baudrate;
    e528h_stream_sink_t port_owner;
    bool rx_dma_active;
    uint8_t wifi_state;
    int8_t wifi_rssi;
    bool wifi_saved;
    uint8_t wifi_ip[4];
    uint8_t session_profile;
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t fw_patch;
    uint16_t fw_features;
    const char *git_sha;
} e528h_status_inputs_t;

uint8_t e528h_sle_recommended_pipeline_depth(const e528h_status_sle_t *sle, uint32_t uart_baudrate,
                                             bool rx_dma_active, uint8_t session_profile);

uint16_t e528h_build_status_payload(const e528h_status_inputs_t *in, uint8_t out[E528H_STATUS_PAYLOAD_SIZE]);

#endif
