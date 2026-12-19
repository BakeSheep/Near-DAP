# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Binary framing, CRC-16/CCITT, CMSIS-DAP packet trimming, and socket helpers."""

from __future__ import annotations

import binascii
import dataclasses
import socket
import struct
from typing import Optional, Sequence, Tuple

from .constants import (
    BIN_BOOT_MODES,
    BIN_CRC_SIZE,
    BIN_HEADER_SIZE,
    BIN_HOST_STATS_PAYLOAD_SIZE,
    BIN_LEGACY_LINK_STATES,
    BIN_LINK_STATES,
    BIN_MAGIC,
    BIN_PHY_NAMES,
    BIN_ROLES,
    BIN_SCAN_ENTRY_SIZE,
    BIN_STATUS_EXT_PAYLOAD_SIZE,
    BIN_STATUS_PAYLOAD_SIZE,
    BIN_STATUS_V2_EXT_PAYLOAD_SIZE,
    BIN_STATUS_V2_FULL_PAYLOAD_SIZE,
    BIN_STATUS_V2_WIFI_PAYLOAD_SIZE,
    BIN_STATUS_V3_PAYLOAD_SIZE,
    BIN_STATUS_V4_PAYLOAD_SIZE,
    BIN_STREAM_DEFAULT_BATCH_BYTES,
    BIN_STREAM_MAX_PAYLOAD,
    BOARD_MODES,
    DAP_PACKET_SIZE,
    SLE_LINK_SIDES,
    STREAM_BATCH_FLAG_DELTA_TS,
    STREAM_BATCH_FLAG_FINAL,
    STREAM_BATCH_FLAG_OVERRUN,
    STREAM_BATCH_FLAG_RING_DROP,
    STREAM_BATCH_FLAG_FAULT_ISOLATED,
    STREAM_BATCH_FLAG_FAULT_MASK,
    STREAM_BATCH_FLAG_SWD_ERR,
    STREAM_BATCH_HDR_SIZE,
    STREAM_MAX_VARS,
    STREAM_MEM_OP_READ,
    STREAM_MEM_OP_RSP_SIZE,
    STREAM_MEM_OP_WRITE,
    STREAM_PROTO_VERSION,
    STREAM_START_RSP_SIZE,
    STREAM_STATS_RSP_SIZE,
    STREAM_SUBCMD_MEM_OP,
    STREAM_SUBCMD_START,
    STREAM_VAR_FLAG_DP_REG,
    SWD_OWNER_NAMES,
    WIFI_STATE_NAMES,
)


def crc16_ccitt(data: bytes) -> int:
    return binascii.crc_hqx(data, 0xFFFF)


def encode_bin_frame(
    msg_type: int,
    seq: int,
    payload: bytes = b"",
    flags: int = 0,
    max_payload: int = DAP_PACKET_SIZE,
) -> bytes:
    if len(payload) > max_payload:
        raise ValueError(f"Binary frame payload too large: {len(payload)} > {max_payload}")
    body = struct.pack("<BBHH", msg_type & 0xFF, flags & 0xFF, seq & 0xFFFF, len(payload)) + payload
    crc = crc16_ccitt(body)
    return BIN_MAGIC + body + struct.pack("<H", crc)


def pop_bin_frame(
    buf: bytearray,
    max_payload: int = DAP_PACKET_SIZE,
    on_crc_fail=None,
    *,
    expired: bool = False,
) -> Optional[Tuple[int, int, int, bytes]]:
    """On an idle deadline, skip truncated candidates but retain any later verified frames."""
    while True:
        pos = buf.find(BIN_MAGIC)
        if pos < 0:
            if not expired and buf and buf[-1] == BIN_MAGIC[0]:
                del buf[:-1]
            else:
                buf.clear()
            return None
        if pos > 0:
            del buf[:pos]
        if len(buf) < BIN_HEADER_SIZE:
            if expired:
                buf.clear()
            return None
        msg_type, flags, seq, payload_len = struct.unpack_from("<BBHH", buf, 2)
        if payload_len > max_payload:
            del buf[:1]
            continue
        frame_len = BIN_HEADER_SIZE + payload_len + BIN_CRC_SIZE
        if len(buf) < frame_len:
            if not expired:
                return None
            if on_crc_fail is not None:
                on_crc_fail(msg_type, seq)
            del buf[:1]
            continue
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


def normalize_sle_mac(value: str) -> Optional[str]:
    """Validate and normalize an SLE peer MAC ('ANY' -> None, or 12 uppercase hex chars)."""
    text = value.strip()
    if not text:
        raise ValueError("SLE MAC address must not be empty")
    if text.upper() == "ANY":
        return None
    cleaned = text.replace(":", "").replace("-", "").upper()
    if len(cleaned) != 12 or any(c not in "0123456789ABCDEF" for c in cleaned):
        raise ValueError(f"Invalid SLE MAC address '{value}': expected 12 hex digits or ANY")
    if cleaned == "000000000000":
        raise ValueError("All-zero SLE MAC is not valid; use ANY to clear peer pinning")
    if int(cleaned[:2], 16) & 0x01:
        raise ValueError(f"Invalid SLE MAC address '{value}': multicast/broadcast addresses are not allowed")
    return cleaned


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
    peer_pinned = bool(flags & 0x08)
    pinned_mac: Optional[str] = None
    if len(payload) >= BIN_STATUS_EXT_PAYLOAD_SIZE:
        raw_pinned = payload[29:35].hex().upper()
        pinned_mac = raw_pinned if peer_pinned and raw_pinned != "000000000000" else None
    fw_version: Optional[str] = None
    max_stream_vars: Optional[int] = None
    swd_owner: Optional[str] = None
    sle_rssi: Optional[int] = None
    features: Optional[int] = None
    wifi_state: Optional[str] = None
    wifi_rssi: Optional[int] = None
    git_sha: Optional[str] = None
    recommended_pipeline: int = 1
    wifi_ip: Optional[str] = None
    if len(payload) >= BIN_STATUS_V2_EXT_PAYLOAD_SIZE:
        fw_maj, fw_min, fw_pat, max_vars, owner_code, rssi_val, feat_mask = struct.unpack_from("<BBBBBbH", payload, 35)
        fw_version = f"{fw_maj}.{fw_min}.{fw_pat}"
        max_stream_vars = max_vars
        swd_owner = SWD_OWNER_NAMES.get(owner_code, str(owner_code))
        sle_rssi = rssi_val
        features = feat_mask
    if len(payload) >= BIN_STATUS_V2_WIFI_PAYLOAD_SIZE:
        wifi_code, wifi_rssi_val = struct.unpack_from("<Bb", payload, 43)
        wifi_state = WIFI_STATE_NAMES.get(wifi_code, str(wifi_code))
        wifi_rssi = wifi_rssi_val
    if len(payload) >= BIN_STATUS_V2_FULL_PAYLOAD_SIZE:
        raw_sha = payload[45:53].split(b"\x00", 1)[0].decode("ascii", errors="ignore").strip()
        git_sha = raw_sha or None
    if len(payload) >= BIN_STATUS_V3_PAYLOAD_SIZE:
        recommended_pipeline = max(1, payload[53])
    if len(payload) >= BIN_STATUS_V4_PAYLOAD_SIZE:
        ip_bytes = payload[54:58]
        if ip_bytes != b"\x00\x00\x00\x00":
            wifi_ip = socket.inet_ntoa(ip_bytes)
    is_v4 = proto_ver >= 4 or len(payload) >= BIN_STATUS_V4_PAYLOAD_SIZE
    board_mode: Optional[str] = BOARD_MODES.get(saved_mode, str(saved_mode)) if is_v4 else None
    sle_link_side: Optional[str] = SLE_LINK_SIDES.get(active_role & 0x03, str(active_role & 0x03)) if is_v4 else None
    wifi_saved = bool(active_role & 0x04) if is_v4 else False
    link_ready = bool(flags & 0x04)
    link_map = BIN_LINK_STATES if is_v4 else BIN_LEGACY_LINK_STATES
    return {
        "proto_ver": proto_ver,
        "flags": flags,
        "sle_enabled": bool(flags & 0x01),
        "connected": bool(flags & 0x02),
        "link_ready": link_ready,
        "host_ready": link_ready,
        "peer_pinned": peer_pinned,
        "advertising": bool(flags & 0x10),
        "scanning": bool(flags & 0x20),
        "pipelined": bool(flags & 0x40),
        "stream_supported": bool(flags & 0x80),
        "packet_size": packet_size,
        "baudrate": baudrate,
        "board_mode": board_mode,
        "sle_link_side": sle_link_side,
        "wifi_saved": wifi_saved,
        "saved_mode": board_mode if is_v4 else BIN_BOOT_MODES.get(saved_mode, str(saved_mode)),
        "active_role": sle_link_side if is_v4 else BIN_ROLES.get(active_role, str(active_role)),
        "link_state": link_map.get(link_state, str(link_state)),
        "tx_phy": BIN_PHY_NAMES.get(tx_phy, f"PHY{tx_phy}"),
        "mcs": mcs,
        "conn_interval": conn_interval,
        "conn_interval_ms": conn_interval * 0.125,
        "mtu_size": mtu_size,
        "local_mac": local_mac,
        "peer_mac": peer_mac,
        "pinned_mac": pinned_mac,
        "fw_version": fw_version,
        "max_stream_vars": max_stream_vars,
        "swd_owner": swd_owner,
        "sle_rssi": sle_rssi,
        "features": features,
        "wifi_state": wifi_state,
        "wifi_rssi": wifi_rssi,
        "wifi_ip": wifi_ip,
        "git_sha": git_sha,
        "recommended_pipeline": recommended_pipeline,
    }


def parse_at_stat_line(line: str) -> Optional[dict]:
    """Parse +E5STAT:<MODE>,<MAC12>,<FW>,<SHA>,<SLE_STATE>,<PEER|NONE>,<PIN|ANY>,
    <SLERSSI>,<WIFI_STATE>,<WIFI_IP>,<WIFI_SAVED>,<WIFIRSSI>,<SWD_OWNER>,<FEATURES_HEX>,<SSID_HEX>.
    """
    text = line.strip()
    if not text.startswith("+E5STAT:"):
        return None
    parts = text[len("+E5STAT:") :].split(",")
    if len(parts) != 15:
        return None
    (
        mode,
        mac,
        fw_version,
        git_sha,
        sle_state,
        peer,
        pinned,
        sle_rssi_s,
        wifi_state,
        wifi_ip_s,
        wifi_saved_s,
        wifi_rssi_s,
        swd_owner,
        features_hex,
        ssid_hex,
    ) = parts
    if mode not in ("IDLE", "WIRED", "SLE", "WIFI"):
        return None
    if len(mac) != 12 or any(c not in "0123456789ABCDEFabcdef" for c in mac):
        return None
    try:
        sle_rssi = int(sle_rssi_s)
        wifi_saved = int(wifi_saved_s) != 0
        wifi_rssi = int(wifi_rssi_s)
        features = int(features_hex, 16)
    except ValueError:
        return None
    peer_mac: Optional[str] = None
    if peer != "NONE" and len(peer) == 12 and all(c in "0123456789ABCDEFabcdef" for c in peer):
        peer_mac = peer.upper()
    pinned_mac: Optional[str] = None
    if pinned != "ANY" and len(pinned) == 12 and all(c in "0123456789ABCDEFabcdef" for c in pinned):
        pinned_mac = pinned.upper()
    wifi_ip: Optional[str] = None
    if wifi_ip_s and wifi_ip_s != "0.0.0.0":
        try:
            socket.inet_aton(wifi_ip_s)
            wifi_ip = wifi_ip_s
        except OSError:
            wifi_ip = None
    wifi_ssid: Optional[str] = None
    if ssid_hex and ssid_hex != "NONE" and len(ssid_hex) % 2 == 0:
        try:
            wifi_ssid = bytes.fromhex(ssid_hex).decode("utf-8", errors="replace")
        except ValueError:
            wifi_ssid = None
    return {
        "board_mode": mode,
        "local_mac": mac.upper(),
        "fw_version": fw_version or None,
        "git_sha": git_sha if git_sha and git_sha != "unknown" else None,
        "link_state": sle_state,
        "peer_mac": peer_mac,
        "pinned_mac": pinned_mac,
        "sle_rssi": sle_rssi,
        "wifi_state": wifi_state,
        "wifi_ip": wifi_ip,
        "wifi_saved": wifi_saved,
        "wifi_rssi": wifi_rssi,
        "swd_owner": swd_owner,
        "features": features,
        "wifi_ssid": wifi_ssid,
    }


def parse_bin_scan_response(payload: bytes) -> dict:
    """Decode BIN_CMD_SCAN response: [count:u8][active:u8][entries:count*18B]."""
    if len(payload) < 2:
        raise ValueError(f"Short scan payload: {len(payload)} < 2")
    count, active_flag = payload[0], payload[1]
    expected_len = 2 + count * BIN_SCAN_ENTRY_SIZE
    if len(payload) < expected_len:
        raise ValueError(f"Truncated scan payload: {len(payload)} < {expected_len}")
    targets: list[dict] = []
    offset = 2
    for _ in range(count):
        mac = payload[offset : offset + 6].hex().upper()
        rssi = struct.unpack_from("<b", payload, offset + 6)[0]
        peer_pinned = bool(payload[offset + 7])
        raw_pin = payload[offset + 8 : offset + 14].hex().upper()
        pinned_mac = raw_pin if peer_pinned and raw_pin != "000000000000" else None
        age_ms = struct.unpack_from("<I", payload, offset + 14)[0]
        targets.append(
            {
                "mac": mac,
                "rssi": rssi,
                "peer_pinned": peer_pinned,
                "pinned_mac": pinned_mac,
                "age_ms": age_ms,
            }
        )
        offset += BIN_SCAN_ENTRY_SIZE
    return {"active": bool(active_flag), "targets": targets}


def parse_wifi_discovery_reply(data: bytes) -> Optional[dict]:
    """Parse a UDP LAN discovery reply: NEARDAP!1,<MAC>,<IPV4>,<PORT>,<RSSI>,<CHANNEL>,<BUSY>."""
    try:
        text = data.decode("ascii").strip()
    except UnicodeDecodeError:
        return None
    if not text.startswith("NEARDAP!1,"):
        return None
    parts = text.split(",")
    if len(parts) != 7:
        return None
    mac, ipv4, port_s, rssi_s, chan_s, busy_s = parts[1:]
    if len(mac) != 12 or any(c not in "0123456789ABCDEFabcdef" for c in mac):
        return None
    try:
        socket.inet_aton(ipv4)
        port = int(port_s)
        rssi = int(rssi_s)
        channel = int(chan_s)
        busy = int(busy_s)
    except (OSError, ValueError):
        return None
    if not (1 <= port <= 65535) or busy not in (0, 1):
        return None
    return {
        "version": 1,
        "mac": mac.upper(),
        "ipv4": ipv4,
        "port": port,
        "rssi": rssi,
        "channel": channel,
        "busy": bool(busy),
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
    if cmd == 0x7F:  # DAP_ExecuteCommands
        if n < 2:
            return n
        count = packet[1]
        idx = 2
        for _ in range(count):
            if idx >= n:
                return n
            sub_len = dap_command_length(packet[idx:], max_size=n - idx)
            if sub_len <= 0:
                return n
            idx += sub_len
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


@dataclasses.dataclass(frozen=True)
class StreamVar:
    """Single target MCU variable descriptor for onboard autonomous sampling."""

    addr: int
    size: int = 4
    is_dp_reg: bool = False


@dataclasses.dataclass
class StreamBatch:
    """Decoded batch frame pushed from Target WS63 (~1200 B payload)."""

    version: int
    flags: int
    session_id: int
    frame_seq: int
    first_sample_idx: int
    base_ts_us: int
    sample_count: int
    record_bytes: int
    var_count: int
    raw_len: int
    samples: list[Tuple[int, Tuple[int, ...]]]
    received_ns: int = 0
    faulted_var_mask: int = 0
    last_err_var_idx: int = 255
    last_err_ack: int = 0

    @property
    def delta_ts(self) -> bool:
        return bool(self.flags & STREAM_BATCH_FLAG_DELTA_TS)

    @property
    def is_final(self) -> bool:
        return bool(self.flags & STREAM_BATCH_FLAG_FINAL)

    @property
    def had_overrun(self) -> bool:
        return bool(self.flags & STREAM_BATCH_FLAG_OVERRUN)

    @property
    def had_swd_error(self) -> bool:
        return bool(self.flags & STREAM_BATCH_FLAG_SWD_ERR)

    @property
    def had_ring_drop(self) -> bool:
        return bool(self.flags & STREAM_BATCH_FLAG_RING_DROP)


_STREAM_START_HDR = struct.Struct("<BBBBIIHHBBHI")
_STREAM_VAR_ENTRY = struct.Struct("<IBBH")
_STREAM_START_RSP = struct.Struct("<BBBBHHHHIIIII")
_STREAM_STATS_RSP = struct.Struct("<BBBBHBBIIIIIIIIIIQQ")
_STREAM_MEM_OP = struct.Struct("<BBBBII")
_STREAM_HOST_STATS = struct.Struct("<BBHIIIIIIIQQ")
_STREAM_BATCH_HDR = struct.Struct("<BBHIIQHBB")
_SIZE_FMT = {1: "B", 2: "H", 4: "I"}


def encode_stream_start_req(
    variables: Sequence[StreamVar],
    sample_rate_hz: int,
    *,
    swd_clock_hz: int = 8_000_000,
    flags: int = 0,
    max_batch_bytes: int = BIN_STREAM_DEFAULT_BATCH_BYTES,
    max_flush_ms: int = 20,
    ap_index: int = 0,
    csw_base: int = 0,
    keepalive_ms: int = 0,
) -> bytes:
    if not 1 <= len(variables) <= STREAM_MAX_VARS:
        raise ValueError(f"variables must contain 1..{STREAM_MAX_VARS} entries")
    if not 1 <= sample_rate_hz <= 100_000:
        raise ValueError("sample_rate_hz must be in 1..100000")
    if not 64 <= max_batch_bytes <= BIN_STREAM_MAX_PAYLOAD:
        raise ValueError(f"max_batch_bytes must be in 64..{BIN_STREAM_MAX_PAYLOAD}")
    if not 0 <= keepalive_ms <= 0xFFFF:
        raise ValueError("keepalive_ms must be in 0..65535")
    out = bytearray(
        _STREAM_START_HDR.pack(
            STREAM_SUBCMD_START,
            STREAM_PROTO_VERSION,
            flags & 0xFF,
            len(variables),
            sample_rate_hz,
            swd_clock_hz,
            max_batch_bytes,
            max_flush_ms,
            ap_index & 0xFF,
            0,
            keepalive_ms & 0xFFFF,
            csw_base & 0xFFFFFFFF,
        )
    )
    for var in variables:
        if var.size not in (1, 2, 4):
            raise ValueError(f"Unsupported variable size: {var.size}")
        vflags = STREAM_VAR_FLAG_DP_REG if var.is_dp_reg else 0
        out.extend(_STREAM_VAR_ENTRY.pack(var.addr & 0xFFFFFFFF, var.size, vflags, 0))
    return bytes(out)


def parse_stream_start_rsp(payload: bytes) -> dict:
    if len(payload) < STREAM_START_RSP_SIZE:
        raise ValueError(f"Short stream start response: {len(payload)} < {STREAM_START_RSP_SIZE}")
    (
        subcmd,
        status,
        record_bytes,
        _reserved,
        samples_per_batch,
        batch_payload_bytes,
        session_id,
        _reserved2,
        dpidr,
        timer_clock_hz,
        timer_load_ticks,
        actual_rate_milli_hz,
        csw_used,
    ) = _STREAM_START_RSP.unpack_from(payload, 0)
    return {
        "subcmd": subcmd,
        "status": status,
        "record_bytes": record_bytes,
        "samples_per_batch": samples_per_batch,
        "batch_payload_bytes": batch_payload_bytes,
        "session_id": session_id,
        "dpidr": dpidr,
        "timer_clock_hz": timer_clock_hz,
        "timer_load_ticks": timer_load_ticks,
        "actual_rate_hz": actual_rate_milli_hz / 1000.0,
        "csw_used": csw_used,
    }


def encode_stream_mem_op_req(
    addr: int,
    *,
    op: int = STREAM_MEM_OP_READ,
    size: int = 4,
    value: int = 0,
    ap_index: int = 0,
) -> bytes:
    """Encode STREAM_SUBCMD_MEM_OP (0x04) inline memory read/write request during streaming."""
    if op not in (STREAM_MEM_OP_READ, STREAM_MEM_OP_WRITE):
        raise ValueError(f"Unsupported mem op: {op}")
    if size not in (1, 2, 4):
        raise ValueError(f"Unsupported mem op size: {size}")
    if (size == 2 and (addr & 1) != 0) or (size == 4 and (addr & 3) != 0):
        raise ValueError(f"Unaligned address 0x{addr:08X} for size {size}")
    return _STREAM_MEM_OP.pack(
        STREAM_SUBCMD_MEM_OP,
        op & 0xFF,
        size & 0xFF,
        ap_index & 0xFF,
        addr & 0xFFFFFFFF,
        value & 0xFFFFFFFF,
    )


def parse_stream_mem_op_rsp(payload: bytes) -> dict:
    if len(payload) < STREAM_MEM_OP_RSP_SIZE:
        raise ValueError(f"Short stream mem_op response: {len(payload)} < {STREAM_MEM_OP_RSP_SIZE}")
    subcmd, status, size, ack, addr, value = _STREAM_MEM_OP.unpack_from(payload, 0)
    return {
        "subcmd": subcmd,
        "status": status,
        "size": size,
        "ack": ack,
        "addr": addr,
        "value": value,
    }


def parse_stream_target_stats(payload: bytes) -> dict:
    if len(payload) < STREAM_STATS_RSP_SIZE:
        raise ValueError(f"Short stream stats response: {len(payload)} < {STREAM_STATS_RSP_SIZE}")
    (
        subcmd,
        status,
        running,
        var_count,
        session_id,
        last_err_var_idx,
        last_err_ack,
        samples_captured,
        samples_dropped_overrun,
        batches_built,
        batches_sent,
        batches_dropped_tx,
        swd_errors,
        swd_read_us_min,
        swd_read_us_max,
        swd_read_us_avg,
        sle_credit_waits,
        start_ts_us,
        last_ts_us,
    ) = _STREAM_STATS_RSP.unpack_from(payload, 0)
    stats = {
        "subcmd": subcmd,
        "status": status,
        "running": bool(running),
        "var_count": var_count,
        "session_id": session_id,
        "last_err_var_idx": None if last_err_var_idx == 0xFF else last_err_var_idx,
        "last_err_ack": last_err_ack,
        "samples_captured": samples_captured,
        "samples_dropped_overrun": samples_dropped_overrun,
        "batches_built": batches_built,
        "batches_sent": batches_sent,
        "batches_dropped_tx": batches_dropped_tx,
        "swd_errors": swd_errors,
        "swd_read_us_min": swd_read_us_min,
        "swd_read_us_max": swd_read_us_max,
        "swd_read_us_avg": swd_read_us_avg,
        "sle_credit_waits": sle_credit_waits,
        "start_ts_us": start_ts_us,
        "last_ts_us": last_ts_us,
    }
    if len(payload) >= STREAM_STATS_RSP_SIZE + 24 and payload[64:68] in (b"STG1", b"STG2"):
        drop_ring, drop_tx_submit, drop_preempt, credit_wait_us, tx_submit_ok = struct.unpack_from("<5I", payload, 68)
        stats["batches_dropped_ring"] = drop_ring
        stats["batches_dropped_tx_submit"] = drop_tx_submit
        stats["batches_dropped_preempt"] = drop_preempt
        stats["sle_credit_wait_us"] = credit_wait_us
        stats["sle_tx_submit_ok"] = tx_submit_ok
        if payload[64:68] == b"STG2" and len(payload) >= STREAM_STATS_RSP_SIZE + 32:
            stats["faulted_var_mask"] = struct.unpack_from("<Q", payload, 88)[0]
    return stats


def parse_stream_host_stats(payload: bytes) -> dict:
    if len(payload) < BIN_HOST_STATS_PAYLOAD_SIZE:
        raise ValueError(f"Short host stream stats: {len(payload)} < {BIN_HOST_STATS_PAYLOAD_SIZE}")
    (
        sink_only,
        ring_used,
        session_id,
        sle_rx_frames,
        sle_rx_bytes,
        sle_rx_seq_gaps,
        uart_tx_frames,
        uart_tx_drops,
        sle_rx_last_frame_len,
        sle_rx_sid_rejected,
        sle_rx_first_us,
        sle_rx_last_us,
    ) = _STREAM_HOST_STATS.unpack_from(payload, 0)
    elapsed_us = max(0, sle_rx_last_us - sle_rx_first_us)
    # Use (sle_rx_bytes - first_frame_len) or total bytes when frames > 1 for exact interval rate
    sle_kib_s = 0.0
    if elapsed_us > 0 and sle_rx_frames > 1:
        sle_kib_s = (sle_rx_bytes / (elapsed_us / 1e6)) / 1024.0
    stats = {
        "sink_only": bool(sink_only),
        "ring_used": ring_used,
        "session_id": session_id,
        "sle_rx_frames": sle_rx_frames,
        "sle_rx_bytes": sle_rx_bytes,
        "sle_rx_seq_gaps": sle_rx_seq_gaps,
        "uart_tx_frames": uart_tx_frames,
        "uart_tx_drops": uart_tx_drops,
        "sle_rx_last_frame_len": sle_rx_last_frame_len,
        "sle_rx_sid_rejected": sle_rx_sid_rejected,
        "sle_rx_first_us": sle_rx_first_us,
        "sle_rx_last_us": sle_rx_last_us,
        "sle_rx_elapsed_us": elapsed_us,
        "sle_rx_KiB_per_s": round(sle_kib_s, 2),
    }
    if sink_only and payload[48:52] == b"IDX1" and len(payload) >= 76:
        keys = ("first_frame_seq", "last_frame_seq", "first_sample_idx", "end_sample_idx", "rx_samples", "discontinuities")
        stats.update(zip(keys, struct.unpack_from("<6I", payload, 52)))
    return stats


def parse_stream_batch(
    payload: bytes, var_sizes: Optional[Sequence[int]] = None, *, received_ns: int = 0
) -> StreamBatch:
    if len(payload) < STREAM_BATCH_HDR_SIZE:
        raise ValueError(f"Short stream batch payload: {len(payload)} < {STREAM_BATCH_HDR_SIZE}")
    (
        version,
        flags,
        session_id,
        frame_seq,
        first_sample_idx,
        base_ts_us,
        sample_count,
        record_bytes,
        var_count,
    ) = _STREAM_BATCH_HDR.unpack_from(payload, 0)
    has_mask = bool(flags & STREAM_BATCH_FLAG_FAULT_MASK)
    expected_len = STREAM_BATCH_HDR_SIZE + sample_count * record_bytes + (10 if has_mask else 0)
    if len(payload) < expected_len:
        raise ValueError(f"Truncated stream batch: {len(payload)} < {expected_len}")
    mask, err_idx, ack = struct.unpack_from("<QBB", payload, expected_len - 10) if has_mask else (0, 255, 0)
    if (flags & STREAM_BATCH_FLAG_FAULT_ISOLATED and not has_mask) or (has_mask and (not mask or mask >> var_count)):
        raise ValueError("Invalid stream fault mask")

    delta_ts = bool(flags & STREAM_BATCH_FLAG_DELTA_TS)
    if var_sizes is None:
        sizes = tuple(4 for _ in range(var_count))
    else:
        sizes = tuple(var_sizes)
        if len(sizes) != var_count:
            raise ValueError(f"var_sizes length {len(sizes)} != var_count {var_count}")

    ts_fmt = "H" if delta_ts else "I"
    rec_struct = struct.Struct("<" + ts_fmt + "".join(_SIZE_FMT[s] for s in sizes))
    if rec_struct.size != record_bytes:
        raise ValueError(f"Record size mismatch: struct={rec_struct.size} header={record_bytes}")

    samples: list[Tuple[int, Tuple[int, ...]]] = []
    offset = STREAM_BATCH_HDR_SIZE
    if delta_ts:
        cur_ts = base_ts_us
        for idx in range(sample_count):
            fields = rec_struct.unpack_from(payload, offset)
            offset += record_bytes
            if idx > 0:
                cur_ts += fields[0]
            samples.append((cur_ts, fields[1:]))
    else:
        hi_base = base_ts_us & ~0xFFFFFFFF
        lo_base = base_ts_us & 0xFFFFFFFF
        for _ in range(sample_count):
            fields = rec_struct.unpack_from(payload, offset)
            offset += record_bytes
            ts_lo = fields[0]
            ts_full = hi_base + ts_lo
            if ts_lo < lo_base:
                ts_full += 0x100000000
            samples.append((ts_full, fields[1:]))

    return StreamBatch(
        version=version,
        flags=flags,
        session_id=session_id,
        frame_seq=frame_seq,
        first_sample_idx=first_sample_idx,
        base_ts_us=base_ts_us,
        sample_count=sample_count,
        record_bytes=record_bytes,
        var_count=var_count,
        raw_len=expected_len,
        faulted_var_mask=mask,
        last_err_var_idx=err_idx,
        last_err_ack=ack,
        samples=samples,
        received_ns=received_ns,
    )
