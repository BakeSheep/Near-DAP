# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Binary framing, CRC-16/CCITT, CMSIS-DAP packet trimming, and socket helpers."""

from __future__ import annotations

import socket
import struct
from typing import Optional, Tuple

from .constants import (
    BIN_BOOT_MODES,
    BIN_CRC_SIZE,
    BIN_HEADER_SIZE,
    BIN_LINK_STATES,
    BIN_MAGIC,
    BIN_PHY_NAMES,
    BIN_ROLES,
    BIN_STATUS_PAYLOAD_SIZE,
    DAP_PACKET_SIZE,
)

# Precomputed CRC-16/CCITT-FALSE lookup table (poly 0x1021, init 0xFFFF)
_CRC16_TABLE: tuple[int, ...] = tuple(
    (
        lambda b: (
            lambda c: [
                c := ((c << 1) ^ 0x1021) & 0xFFFF if (c & 0x8000) else ((c << 1) & 0xFFFF)
                for _ in range(8)
            ][-1]
        )(b << 8)
    )(i)
    for i in range(256)
)


def crc16_ccitt(data: bytes) -> int:
    crc = 0xFFFF
    table = _CRC16_TABLE
    for b in data:
        crc = ((crc << 8) & 0xFFFF) ^ table[((crc >> 8) ^ b) & 0xFF]
    return crc


def encode_bin_frame(msg_type: int, seq: int, payload: bytes = b"", flags: int = 0) -> bytes:
    if len(payload) > DAP_PACKET_SIZE:
        raise ValueError(f"Binary frame payload too large: {len(payload)} > {DAP_PACKET_SIZE}")
    body = struct.pack("<BBHH", msg_type & 0xFF, flags & 0xFF, seq & 0xFFFF, len(payload)) + payload
    crc = crc16_ccitt(body)
    return BIN_MAGIC + body + struct.pack("<H", crc)


def pop_bin_frame(
    buf: bytearray,
    max_payload: int = DAP_PACKET_SIZE,
    on_crc_fail=None,
) -> Optional[Tuple[int, int, int, bytes]]:
    """Extract one verified binary frame from stream buffer, skipping any stray ASCII logs."""
    while True:
        pos = buf.find(BIN_MAGIC)
        if pos < 0:
            if buf and buf[-1] == BIN_MAGIC[0]:
                del buf[:-1]
            else:
                buf.clear()
            return None
        if pos > 0:
            del buf[:pos]
        if len(buf) < BIN_HEADER_SIZE + BIN_CRC_SIZE:
            return None
        msg_type, flags, seq, payload_len = struct.unpack_from("<BBHH", buf, 2)
        if payload_len > max_payload:
            del buf[:1]
            continue
        frame_len = BIN_HEADER_SIZE + payload_len + BIN_CRC_SIZE
        if len(buf) < frame_len:
            return None
        rx_crc = struct.unpack_from("<H", buf, BIN_HEADER_SIZE + payload_len)[0]
        calc_crc = crc16_ccitt(bytes(buf[2 : BIN_HEADER_SIZE + payload_len]))
        if rx_crc != calc_crc:
            if on_crc_fail is not None:
                on_crc_fail(msg_type, seq)
            del buf[:1]
            continue
        payload = bytes(buf[BIN_HEADER_SIZE : BIN_HEADER_SIZE + payload_len])
        del buf[:frame_len]
        return (msg_type, flags, seq, payload)


def parse_bin_status(payload: bytes) -> dict:
    if len(payload) < BIN_STATUS_PAYLOAD_SIZE:
        raise ValueError(f"Short status payload: {len(payload)} < {BIN_STATUS_PAYLOAD_SIZE}")
    (
        proto_ver,
        flags,
        packet_size,
        baudrate,
        saved_mode,
        active_role,
        link_state,
        tx_phy,
        mcs,
        conn_interval,
        mtu_size,
    ) = struct.unpack_from("<BBHIBBBBBHH", payload, 0)
    local_mac = payload[17:23].hex().upper()
    peer_mac = payload[23:29].hex().upper()
    return {
        "proto_ver": proto_ver,
        "flags": flags,
        "sle_enabled": bool(flags & 0x01),
        "connected": bool(flags & 0x02),
        "host_ready": bool(flags & 0x04),
        "peer_pinned": bool(flags & 0x08),
        "advertising": bool(flags & 0x10),
        "scanning": bool(flags & 0x20),
        "pipelined": bool(flags & 0x40),
        "packet_size": packet_size,
        "baudrate": baudrate,
        "saved_mode": BIN_BOOT_MODES.get(saved_mode, str(saved_mode)),
        "active_role": BIN_ROLES.get(active_role, str(active_role)),
        "link_state": BIN_LINK_STATES.get(link_state, str(link_state)),
        "tx_phy": BIN_PHY_NAMES.get(tx_phy, f"PHY{tx_phy}"),
        "mcs": mcs,
        "conn_interval": conn_interval,
        "conn_interval_ms": conn_interval * 0.125,
        "mtu_size": mtu_size,
        "local_mac": local_mac,
        "peer_mac": peer_mac,
    }


def dap_command_length(packet: bytes, max_size: int = DAP_PACKET_SIZE) -> int:
    """Return the exact logical byte length of a CMSIS-DAP request packet."""
    n = len(packet)
    if n == 0:
        return 0
    cmd = packet[0]
    if cmd in (0x00, 0x02, 0x13):  # Info, Connect, SWD_Configure
        return min(n, 2)
    if cmd in (0x03, 0x07, 0x0A):  # Disconnect, TransferAbort, ResetTarget
        return 1
    if cmd in (0x01, 0x09):        # HostStatus, Delay
        return min(n, 3)
    if cmd == 0x11:                # SWJ_Clock
        return min(n, 5)
    if cmd in (0x04, 0x08):        # TransferConfigure, WriteABORT
        return min(n, 6)
    if cmd == 0x10:                # SWJ_Pins
        return min(n, 7)
    if cmd == 0x12:                # SWJ_Sequence
        if n < 2:
            return n
        bits = packet[1]
        data_bytes = 32 if bits == 0 else (bits + 7) // 8
        return min(n, 2 + data_bytes)
    if cmd == 0x05:                # Transfer
        if n < 3:
            return n
        count = packet[2]
        idx = 3
        for _ in range(count):
            if idx >= n:
                return n
            op = packet[idx]
            idx += 1
            if (op & 0x02) == 0 or (op & 0x10) != 0:
                idx += 4
        return min(n, idx)
    if cmd == 0x06:                # TransferBlock
        if n < 5:
            return n
        count = struct.unpack_from("<H", packet, 2)[0]
        op = packet[4]
        if (op & 0x02) != 0:
            return 5
        return min(n, 5 + 4 * count)
    if cmd == 0x1D:                # SWD_Sequence
        if n < 2:
            return n
        count = packet[1]
        idx = 2
        for _ in range(count):
            if idx >= n:
                return n
            op = packet[idx]
            idx += 1
            clk = op & 0x3F
            data_bytes = 8 if clk == 0 else (clk + 7) // 8
            if (op & 0x80) == 0:
                idx += data_bytes
        return min(n, idx)
    return min(n, max_size)


def recv_exact(sock: socket.socket, size: int) -> Optional[bytes]:
    chunks = bytearray()
    while len(chunks) < size:
        part = sock.recv(size - len(chunks))
        if not part:
            if not chunks:
                return None
            raise EOFError("Peer closed connection mid-packet")
        chunks.extend(part)
    return bytes(chunks)
