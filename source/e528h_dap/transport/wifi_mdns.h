/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TRANSPORT_WIFI_MDNS_H
#define E528H_TRANSPORT_WIFI_MDNS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define E528H_MDNS_PORT 5353U
#define E528H_MDNS_MAX_PACKET 320U
#define E528H_MDNS_TTL_SEC 120U

typedef struct {
    uint8_t mac[6];
    uint8_t ipv4[4];
    uint16_t port;
    bool busy;
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t fw_patch;
} e528h_mdns_info_t;

/* Formats "neardap-<mac6>" (lowercase last 3 MAC bytes, 14 chars + NUL). */
void e528h_mdns_format_hostname(const uint8_t mac[6], char out[20]);

/* Returns true if pkt is a valid mDNS query targeting _neardap._tcp.local,
 * _services._dns-sd._udp.local, this board's instance, or this board's .local host. */
bool e528h_mdns_query_matches(const uint8_t *pkt, size_t len, const uint8_t local_mac[6]);

/* Encodes an RFC 6762 mDNS response / unsolicited announcement (PTR + SRV + TXT + A).
 * Returns encoded byte length, or 0 on error / insufficient capacity. */
size_t e528h_mdns_build_response(uint8_t *out, size_t cap, const e528h_mdns_info_t *info);

#endif
