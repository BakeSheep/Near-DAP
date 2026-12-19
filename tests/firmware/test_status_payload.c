/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "fakes/test_assert.h"
#include "protocol/bin_frame.h"
#include "protocol/status_payload.h"

static void test_pipeline_recommendation_gates(void)
{
    e528h_status_sle_t sle;
    (void)memset(&sle, 0, sizeof(sle));
    sle.sle_enabled = true;
    sle.connected = true;
    sle.link_ready = true;
    sle.link_side = E528H_SLE_SIDE_RESPONDER; /* Symmetric: works on BOTH sides! */
    sle.tx_phy = 2U; /* 4M */
    sle.conn_interval = 0x0CU;
    sle.link_rssi = -45;

    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 2000000U, true, E528H_STATUS_PROFILE_FLASH) == 3U);
    sle.link_rssi = 0;
    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 2000000U, true, E528H_STATUS_PROFILE_FLASH) == 3U);
    sle.link_rssi = -76;
    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 2000000U, true, E528H_STATUS_PROFILE_FLASH) == 1U);
    sle.link_rssi = -75;
    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 2000000U, true, E528H_STATUS_PROFILE_FLASH) == 3U);
    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 2000000U, true, E528H_STATUS_PROFILE_DEBUG_RTT) == 1U);
    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 2000000U, true, E528H_STATUS_PROFILE_DEFAULT) == 1U);
    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 2000000U, false, E528H_STATUS_PROFILE_FLASH) == 1U);
    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 921600U, true, E528H_STATUS_PROFILE_FLASH) == 1U);
    sle.tx_phy = 1U;
    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 2000000U, true, E528H_STATUS_PROFILE_FLASH) == 1U);
    sle.tx_phy = 2U;
    sle.conn_interval = 0x20U;
    TEST_CHECK(e528h_sle_recommended_pipeline_depth(&sle, 2000000U, true, E528H_STATUS_PROFILE_FLASH) == 1U);
}

static void test_status_payload_v4_layout(void)
{
    e528h_status_inputs_t in;
    (void)memset(&in, 0, sizeof(in));
    in.board_mode = E528H_MODE_SLE;
    in.sle.sle_enabled = true;
    in.sle.connected = true;
    in.sle.link_ready = true;
    in.sle.link_side = E528H_SLE_SIDE_INITIATOR;
    in.sle.peer_pinned = true;
    in.sle.tx_phy = 2U;
    in.sle.mcs = 10U;
    in.sle.conn_interval = 0x0CU;
    in.sle.mtu_size = 1500U;
    in.sle.link_rssi = -42;
    for (uint8_t i = 0U; i < 6U; i++) {
        in.sle.local_addr[i] = (uint8_t)(0xE2U + i);
        in.sle.peer_addr[i] = (uint8_t)(0x10U + i);
        in.sle.pinned_addr[i] = (uint8_t)(0x10U + i);
    }
    in.stream_ready = true;
    in.uart_baudrate = 2000000U;
    in.port_owner = E528H_STREAM_SINK_WIFI;
    in.rx_dma_active = true;
    in.wifi_state = 3U; /* READY */
    in.wifi_rssi = -51;
    in.wifi_saved = true;
    in.wifi_ip[0] = 192U;
    in.wifi_ip[1] = 168U;
    in.wifi_ip[2] = 1U;
    in.wifi_ip[3] = 231U;
    in.session_profile = E528H_STATUS_PROFILE_FLASH;
    in.fw_major = 0U;
    in.fw_minor = 4U;
    in.fw_patch = 0U;
    in.fw_features = 0xFBFFU;
    in.git_sha = "abcdef1";

    uint8_t out[E528H_STATUS_PAYLOAD_SIZE];
    uint16_t len = e528h_build_status_payload(&in, out);
    TEST_CHECK(len == E528H_STATUS_PAYLOAD_SIZE);
    TEST_CHECK(out[0] == E528H_BIN_PROTO_VERSION);
    TEST_CHECK(out[8] == (uint8_t)E528H_MODE_SLE);
    TEST_CHECK((out[9] & E528H_STATUS_SIDE_MASK) == (uint8_t)E528H_SLE_SIDE_INITIATOR);
    TEST_CHECK((out[9] & E528H_STATUS_WIFI_SAVED_BIT) != 0U);
    TEST_CHECK(out[10] == 5U); /* READY */
    TEST_CHECK(out[35] == 0U && out[36] == 4U && out[37] == 0U);
    TEST_CHECK(out[39] == 3U); /* WIFI owner */
    TEST_CHECK((int8_t)out[40] == -42);
    uint16_t feats = e528h_get_u16_le(out + 41U);
    TEST_CHECK((feats & E528H_STATUS_FEAT_SLE_RX_DMA_ACTIVE) != 0U);
    TEST_CHECK(out[43] == 3U);
    TEST_CHECK((int8_t)out[44] == -51);
    TEST_CHECK(memcmp(out + 45U, "abcdef1", 7U) == 0 && out[52] == 0U);
    TEST_CHECK(out[53] == 3U);
    TEST_CHECK(out[54] == 192U && out[55] == 168U && out[56] == 1U && out[57] == 231U);

    /* When disconnected, peer_mac is zeroed and link_state reflects ADV/SCAN/OFF. */
    in.sle.connected = false;
    in.sle.link_ready = false;
    in.sle.advertising = true;
    in.board_mode = E528H_MODE_WIFI;
    (void)e528h_build_status_payload(&in, out);
    TEST_CHECK(out[8] == (uint8_t)E528H_MODE_WIFI);
    TEST_CHECK(out[10] == 2U); /* ADV */
    const uint8_t zeros[6] = {0};
    TEST_CHECK(memcmp(out + 23U, zeros, 6U) == 0);
}

int main(void)
{
    test_pipeline_recommendation_gates();
    test_status_payload_v4_layout();
    (void)printf("test_status_payload: PASS\n");
    return 0;
}
