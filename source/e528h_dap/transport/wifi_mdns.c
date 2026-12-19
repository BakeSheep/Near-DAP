/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "transport/wifi_mdns.h"

#include <stdio.h>
#include <string.h>

#define MDNS_TYPE_A   1U
#define MDNS_TYPE_PTR 12U
#define MDNS_TYPE_TXT 16U
#define MDNS_TYPE_SRV 33U
#define MDNS_TYPE_ANY 255U
#define MDNS_CLASS_IN 1U
#define MDNS_CLASS_FLUSH 0x8001U

static uint16_t rd_u16_be(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8U) | (uint16_t)p[1];
}

static void wr_u16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8U);
    p[1] = (uint8_t)(v & 0xFFU);
}

static void wr_u32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24U);
    p[1] = (uint8_t)((v >> 16U) & 0xFFU);
    p[2] = (uint8_t)((v >> 8U) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

static char to_lower_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool str_ieq(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (to_lower_ascii(*a) != to_lower_ascii(*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

void e528h_mdns_format_hostname(const uint8_t mac[6], char out[20])
{
    if (out == NULL) {
        return;
    }
    if (mac == NULL) {
        (void)snprintf(out, 20U, "neardap-000000");
        return;
    }
    (void)snprintf(out, 20U, "neardap-%02x%02x%02x", (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
}

/* Decodes a DNS wire name (with bounded compression jumps) into a dotted lowercase string. */
static bool decode_dns_name(const uint8_t *pkt, size_t len, size_t *offset_io, char *out, size_t out_cap)
{
    size_t pos = *offset_io;
    size_t out_len = 0U;
    size_t end_pos = 0U;
    bool jumped = false;
    uint8_t jumps = 0U;

    while (pos < len) {
        uint8_t lab = pkt[pos];
        if (lab == 0U) {
            pos++;
            if (!jumped) {
                end_pos = pos;
            }
            out[out_len] = '\0';
            *offset_io = end_pos;
            return true;
        }
        if ((lab & 0xC0U) == 0xC0U) {
            if (pos + 1U >= len || jumps >= 8U) {
                return false;
            }
            uint16_t ptr = (uint16_t)(((uint16_t)(lab & 0x3FU) << 8U) | pkt[pos + 1U]);
            if (ptr >= len) {
                return false;
            }
            if (!jumped) {
                end_pos = pos + 2U;
                jumped = true;
            }
            pos = ptr;
            jumps++;
            continue;
        }
        if ((lab & 0xC0U) != 0U || pos + 1U + lab > len) {
            return false;
        }
        if (out_len > 0U) {
            if (out_len + 1U >= out_cap) {
                return false;
            }
            out[out_len++] = '.';
        }
        if (out_len + lab >= out_cap) {
            return false;
        }
        for (uint8_t i = 0U; i < lab; i++) {
            out[out_len++] = to_lower_ascii((char)pkt[pos + 1U + i]);
        }
        pos += 1U + lab;
    }
    return false;
}

bool e528h_mdns_query_matches(const uint8_t *pkt, size_t len, const uint8_t local_mac[6])
{
    if (pkt == NULL || len < 12U || local_mac == NULL) {
        return false;
    }
    uint16_t flags = rd_u16_be(pkt + 2U);
    if ((flags & 0x8000U) != 0U) {
        return false; /* Ignore mDNS responses (QR=1). */
    }
    uint16_t qdcount = rd_u16_be(pkt + 4U);
    if (qdcount == 0U || qdcount > 16U) {
        return false;
    }

    char host[20];
    e528h_mdns_format_hostname(local_mac, host);
    char host_fqdn[32];
    char inst_fqdn[56];
    (void)snprintf(host_fqdn, sizeof(host_fqdn), "%s.local", host);
    (void)snprintf(inst_fqdn, sizeof(inst_fqdn), "%s._neardap._tcp.local", host);

    size_t offset = 12U;
    for (uint16_t i = 0U; i < qdcount; i++) {
        char qname[96];
        if (!decode_dns_name(pkt, len, &offset, qname, sizeof(qname)) || offset + 4U > len) {
            return false;
        }
        uint16_t qtype = rd_u16_be(pkt + offset);
        uint16_t qclass = rd_u16_be(pkt + offset + 2U) & 0x7FFFU;
        offset += 4U;
        if (qclass != MDNS_CLASS_IN && qclass != MDNS_TYPE_ANY) {
            continue;
        }
        if (str_ieq(qname, "_neardap._tcp.local") && (qtype == MDNS_TYPE_PTR || qtype == MDNS_TYPE_ANY)) {
            return true;
        }
        if (str_ieq(qname, "_services._dns-sd._udp.local") && (qtype == MDNS_TYPE_PTR || qtype == MDNS_TYPE_ANY)) {
            return true;
        }
        if (str_ieq(qname, inst_fqdn) &&
            (qtype == MDNS_TYPE_SRV || qtype == MDNS_TYPE_TXT || qtype == MDNS_TYPE_ANY)) {
            return true;
        }
        if (str_ieq(qname, host_fqdn) && (qtype == MDNS_TYPE_A || qtype == MDNS_TYPE_ANY)) {
            return true;
        }
    }
    return false;
}

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
    bool overflow;
} mdns_writer_t;

static void w_bytes(mdns_writer_t *w, const void *src, size_t n)
{
    if (w->overflow || n > (w->cap - w->pos)) {
        w->overflow = true;
        return;
    }
    (void)memcpy(w->buf + w->pos, src, n);
    w->pos += n;
}

static void w_u8(mdns_writer_t *w, uint8_t v)
{
    w_bytes(w, &v, 1U);
}

static void w_u16(mdns_writer_t *w, uint16_t v)
{
    uint8_t b[2];
    wr_u16_be(b, v);
    w_bytes(w, b, 2U);
}

static void w_u32(mdns_writer_t *w, uint32_t v)
{
    uint8_t b[4];
    wr_u32_be(b, v);
    w_bytes(w, b, 4U);
}

static void w_label(mdns_writer_t *w, const char *s)
{
    size_t n = strlen(s);
    if (n == 0U || n > 63U) {
        w->overflow = true;
        return;
    }
    w_u8(w, (uint8_t)n);
    w_bytes(w, s, n);
}

static void w_ptr(mdns_writer_t *w, uint16_t off)
{
    w_u16(w, (uint16_t)(0xC000U | (off & 0x3FFFU)));
}

static void w_txt_kv(mdns_writer_t *w, const char *kv)
{
    size_t n = strlen(kv);
    if (n > 255U) {
        w->overflow = true;
        return;
    }
    w_u8(w, (uint8_t)n);
    w_bytes(w, kv, n);
}

size_t e528h_mdns_build_response(uint8_t *out, size_t cap, const e528h_mdns_info_t *info)
{
    if (out == NULL || info == NULL || cap < 64U) {
        return 0U;
    }
    char host[20];
    e528h_mdns_format_hostname(info->mac, host);

    char txt_mac[20];
    char txt_busy[10];
    char txt_fw[20];
    (void)snprintf(txt_mac, sizeof(txt_mac), "mac=%02X%02X%02X%02X%02X%02X",
                   (unsigned)info->mac[0], (unsigned)info->mac[1], (unsigned)info->mac[2],
                   (unsigned)info->mac[3], (unsigned)info->mac[4], (unsigned)info->mac[5]);
    (void)snprintf(txt_busy, sizeof(txt_busy), "busy=%u", info->busy ? 1U : 0U);
    (void)snprintf(txt_fw, sizeof(txt_fw), "fw=%u.%u.%u",
                   (unsigned)info->fw_major, (unsigned)info->fw_minor, (unsigned)info->fw_patch);

    mdns_writer_t w = { .buf = out, .cap = cap, .pos = 0U, .overflow = false };

    /* DNS header: ID=0, Flags=0x8400 (Response + Authoritative), QD=0, AN=4, NS=0, AR=0. */
    w_u16(&w, 0U);
    w_u16(&w, 0x8400U);
    w_u16(&w, 0U);
    w_u16(&w, 4U);
    w_u16(&w, 0U);
    w_u16(&w, 0U);

    /* RR 1: PTR _neardap._tcp.local -> <host>._neardap._tcp.local */
    uint16_t off_service = (uint16_t)w.pos;
    w_label(&w, "_neardap");
    w_label(&w, "_tcp");
    uint16_t off_local = (uint16_t)w.pos;
    w_label(&w, "local");
    w_u8(&w, 0U);
    w_u16(&w, MDNS_TYPE_PTR);
    w_u16(&w, MDNS_CLASS_IN);
    w_u32(&w, E528H_MDNS_TTL_SEC);
    size_t ptr_rdlen_pos = w.pos;
    w_u16(&w, 0U);
    uint16_t off_inst = (uint16_t)w.pos;
    w_label(&w, host);
    w_ptr(&w, off_service);
    if (!w.overflow) {
        wr_u16_be(out + ptr_rdlen_pos, (uint16_t)(w.pos - ptr_rdlen_pos - 2U));
    }

    /* RR 2: SRV <host>._neardap._tcp.local -> port, <host>.local */
    w_ptr(&w, off_inst);
    w_u16(&w, MDNS_TYPE_SRV);
    w_u16(&w, MDNS_CLASS_FLUSH);
    w_u32(&w, E528H_MDNS_TTL_SEC);
    size_t srv_rdlen_pos = w.pos;
    w_u16(&w, 0U);
    w_u16(&w, 0U); /* priority */
    w_u16(&w, 0U); /* weight */
    w_u16(&w, info->port);
    uint16_t off_host = (uint16_t)w.pos;
    w_label(&w, host);
    w_ptr(&w, off_local);
    if (!w.overflow) {
        wr_u16_be(out + srv_rdlen_pos, (uint16_t)(w.pos - srv_rdlen_pos - 2U));
    }

    /* RR 3: TXT <host>._neardap._tcp.local */
    w_ptr(&w, off_inst);
    w_u16(&w, MDNS_TYPE_TXT);
    w_u16(&w, MDNS_CLASS_FLUSH);
    w_u32(&w, E528H_MDNS_TTL_SEC);
    size_t txt_rdlen_pos = w.pos;
    w_u16(&w, 0U);
    w_txt_kv(&w, "v=1");
    w_txt_kv(&w, txt_mac);
    w_txt_kv(&w, txt_busy);
    w_txt_kv(&w, txt_fw);
    if (!w.overflow) {
        wr_u16_be(out + txt_rdlen_pos, (uint16_t)(w.pos - txt_rdlen_pos - 2U));
    }

    /* RR 4: A <host>.local -> ipv4 */
    w_ptr(&w, off_host);
    w_u16(&w, MDNS_TYPE_A);
    w_u16(&w, MDNS_CLASS_FLUSH);
    w_u32(&w, E528H_MDNS_TTL_SEC);
    w_u16(&w, 4U);
    w_bytes(&w, info->ipv4, 4U);

    return w.overflow ? 0U : w.pos;
}
