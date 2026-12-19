/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include <string.h>
#include "transport/wifi_mdns.h"
#include "test_assert.h"

static void test_mdns_hostname_query_and_response(void)
{
    const uint8_t mac[6] = { 0xE2U, 0x11U, 0x22U, 0xABU, 0xCDU, 0xEFU };
    char host[20];
    e528h_mdns_format_hostname(mac, host);
    TEST_CHECK(strcmp(host, "neardap-abcdef") == 0);

    /* Query for PTR _neardap._tcp.local matches. */
    const uint8_t q_ptr[] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        8, '_', 'n', 'e', 'a', 'r', 'd', 'a', 'p',
        4, '_', 't', 'c', 'p',
        5, 'l', 'o', 'c', 'a', 'l',
        0,
        0x00, 0x0C, /* PTR */
        0x00, 0x01  /* IN */
    };
    TEST_CHECK(e528h_mdns_query_matches(q_ptr, sizeof(q_ptr), mac));

    /* Query for A neardap-abcdef.local (case-insensitive) matches; different MAC does not. */
    const uint8_t q_host[] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        14, 'N', 'E', 'A', 'R', 'D', 'A', 'P', '-', 'A', 'B', 'C', 'D', 'E', 'F',
        5, 'l', 'o', 'c', 'a', 'l',
        0,
        0x00, 0x01, /* A */
        0x00, 0x01  /* IN */
    };
    TEST_CHECK(e528h_mdns_query_matches(q_host, sizeof(q_host), mac));
    const uint8_t other_mac[6] = { 0xE2U, 0x11U, 0x22U, 0x00U, 0x00U, 0x01U };
    TEST_CHECK(!e528h_mdns_query_matches(q_host, sizeof(q_host), other_mac));

    /* Unrelated service query does not match. */
    const uint8_t q_http[] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        5, '_', 'h', 't', 't', 'p',
        4, '_', 't', 'c', 'p',
        5, 'l', 'o', 'c', 'a', 'l',
        0,
        0x00, 0x0C, 0x00, 0x01
    };
    TEST_CHECK(!e528h_mdns_query_matches(q_http, sizeof(q_http), mac));

    /* Build response: valid header (QR=1, AA=1, AN=4), contains IPv4 & TXT & port 4441, not matched as query. */
    e528h_mdns_info_t info = {
        .mac = { 0xE2U, 0x11U, 0x22U, 0xABU, 0xCDU, 0xEFU },
        .ipv4 = { 192U, 168U, 1U, 231U },
        .port = 4441U,
        .busy = false,
        .fw_major = 0U,
        .fw_minor = 4U,
        .fw_patch = 0U,
    };
    uint8_t rsp[E528H_MDNS_MAX_PACKET];
    size_t n = e528h_mdns_build_response(rsp, sizeof(rsp), &info);
    TEST_CHECK(n > 64U && n <= sizeof(rsp));
    TEST_CHECK(rsp[2] == 0x84U && rsp[3] == 0x00U);
    TEST_CHECK(rsp[6] == 0x00U && rsp[7] == 0x04U); /* 4 answer RRs */
    TEST_CHECK(!e528h_mdns_query_matches(rsp, n, mac));
    TEST_CHECK(memcmp(rsp + n - 4U, info.ipv4, 4U) == 0);

    /* Insufficient capacity returns 0 cleanly without buffer overrun. */
    uint8_t tiny[32];
    TEST_CHECK(e528h_mdns_build_response(tiny, sizeof(tiny), &info) == 0U);
}

int main(void)
{
    test_mdns_hostname_query_and_response();
    (void)printf("test_wifi_mdns: PASS\n");
    return 0;
}
