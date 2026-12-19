#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Self-contained router-side Wi-Fi CMSIS-DAP + autonomous streaming benchmark worker.

Uses Python 3.8+ standard library only so it can be streamed directly over SSH to a
router (e.g. ``ssh root@<router-ip> "python3 - --config-b64 ..." < wifi_router_worker.py``)
with zero file installation and zero PC-to-router network hop in the measurement path.
"""

from __future__ import annotations

import argparse
import base64
import collections
import hashlib
import json
import math
import re
import select
import socket
import struct
import subprocess
import time
from typing import Deque, Optional, Sequence

TCP_SIGNATURE = 0x00504144
TCP_HDR = struct.Struct("<IHBB")
TCP_REQ = 1
TCP_RSP = 2
TCP_STREAM_CTRL_REQ = 3
TCP_STREAM_CTRL_RSP = 4
TCP_STREAM_DATA = 5

STREAM_PROTO_VER = 1
STREAM_SUBCMD_START = 0x01
STREAM_SUBCMD_STOP = 0x02
STREAM_SUBCMD_STATS = 0x03
STREAM_SUBCMD_MEM_OP = 0x04

STREAM_FLAG_DELTA_TS = 1 << 0
STREAM_FLAG_AUTO_ATTACH = 1 << 1
STREAM_FLAG_SYNTHETIC = 1 << 3
STREAM_BATCH_FLAG_DELTA_TS = 1 << 0
STREAM_BATCH_FLAG_FAULT_MASK = 1 << 6
STREAM_STATUS_OK = 0

DHCSR_ADDR = 0xE000EDF0
DHCSR_DBGKEY_HALT = 0xA05F0003
DHCSR_DBGKEY_RUN = 0xA05F0001
DHCSR_S_HALT = 1 << 17
AIRCR_ADDR = 0xE000ED0C
AIRCR_VECTKEY_SYSRESETREQ = 0x05FA0004
CPUID_ADDR = 0xE000ED00

DP_IDCODE_RD = 0x02
DP_CTRL_STAT_WR = 0x04
DP_CTRL_STAT_RD = 0x06
DP_SELECT_WR = 0x08
AP_CSW_WR = 0x01
AP_CSW_RD = 0x03
AP_TAR_WR = 0x05
AP_DRW_WR = 0x0D
AP_DRW_RD = 0x0F

_STREAM_START_HDR = struct.Struct("<BBBBIIHHBBHI")
_STREAM_VAR_ENTRY = struct.Struct("<IBBH")
_STREAM_START_RSP = struct.Struct("<BBBBHHHHIIIII")
_STREAM_STATS_RSP = struct.Struct("<BBBBHBBIIIIIIIIIIQQ")
_STREAM_MEM_OP = struct.Struct("<BBBBII")
_STREAM_BATCH_HDR = struct.Struct("<BBHIIQHBB")


def _pct(sorted_vals: Sequence[float], p: float) -> float:
    if not sorted_vals:
        return 0.0
    idx = max(0, min(len(sorted_vals) - 1, math.ceil(len(sorted_vals) * p) - 1))
    return float(sorted_vals[idx])


def _prng_words(count: int, seed: int) -> list[int]:
    x = seed & 0xFFFFFFFF
    out: list[int] = []
    for _ in range(count):
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= (x >> 17) & 0xFFFFFFFF
        x ^= (x << 5) & 0xFFFFFFFF
        out.append(x)
    return out


def _recv_exact(sock: socket.socket, n: int) -> Optional[bytes]:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


class DirectTcpClient:
    """Zero-thread synchronous/pipelined Near-DAP TCP client supporting DAP + streaming Types 1..5."""

    def __init__(self, host: str, port: int = 4441, timeout_s: float = 4.0) -> None:
        self.host = host
        self.port = port
        self.timeout_s = timeout_s
        self.sock: Optional[socket.socket] = None
        self.packet_size = 1024
        self.product = ""
        self.stream_q: Deque[tuple[int, bytes, int]] = collections.deque()

    def connect(self) -> None:
        self.close()
        s = socket.create_connection((self.host, self.port), timeout=self.timeout_s)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.settimeout(self.timeout_s)
        self.sock = s
        self.stream_q.clear()
        prod = self.dap_exchange(bytes((0x00, 0x02)))
        if len(prod) >= 3 and prod[0] == 0:
            self.product = prod[2 : 2 + prod[1]].rstrip(b"\x00").decode("utf-8", errors="replace")
        sz = self.dap_exchange(bytes((0x00, 0xFF)))
        if len(sz) == 4 and sz[:2] == b"\x00\x02":
            self.packet_size = max(64, min(1452, struct.unpack_from("<H", sz, 2)[0]))

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    def _send_frame(self, pkt_type: int, payload: bytes) -> None:
        assert self.sock is not None
        self.sock.sendall(TCP_HDR.pack(TCP_SIGNATURE, len(payload), pkt_type, 0) + payload)

    def _read_frame(self, timeout_s: Optional[float] = None) -> Optional[tuple[int, int, bytes, int]]:
        assert self.sock is not None
        if timeout_s is not None:
            r, _, _ = select.select([self.sock], [], [], max(0.0, timeout_s))
            if not r:
                return None
        hdr = _recv_exact(self.sock, TCP_HDR.size)
        if hdr is None:
            raise OSError("TCP probe closed connection")
        sig, length, pkt_type, flags = TCP_HDR.unpack(hdr)
        if sig != TCP_SIGNATURE or not 1 <= length <= 1452:
            raise ValueError(f"Invalid TCP frame header: {hdr.hex()}")
        payload = _recv_exact(self.sock, length)
        if payload is None:
            raise OSError("TCP probe truncated payload")
        return pkt_type, flags, payload, time.perf_counter_ns()

    def dap_exchange(self, payload: bytes) -> bytes:
        self._send_frame(TCP_REQ, payload)
        while True:
            frame = self._read_frame()
            assert frame is not None
            pkt_type, flags, body, rx_ns = frame
            if pkt_type == TCP_STREAM_DATA:
                self.stream_q.append((flags, body, rx_ns))
                continue
            if pkt_type != TCP_RSP:
                raise ValueError(f"Unexpected TCP frame type {pkt_type} while awaiting DAP reply")
            return body

    def dap_exchange_batch(self, payloads: Sequence[bytes]) -> list[bytes]:
        assert self.sock is not None
        wire = b"".join(TCP_HDR.pack(TCP_SIGNATURE, len(p), TCP_REQ, 0) + p for p in payloads)
        self.sock.sendall(wire)
        out: list[bytes] = []
        while len(out) < len(payloads):
            frame = self._read_frame()
            assert frame is not None
            pkt_type, flags, body, rx_ns = frame
            if pkt_type == TCP_STREAM_DATA:
                self.stream_q.append((flags, body, rx_ns))
                continue
            if pkt_type != TCP_RSP:
                raise ValueError(f"Unexpected TCP frame type {pkt_type} in batch")
            out.append(body)
        return out

    def stream_ctrl(self, payload: bytes, expected_subcmd: int) -> bytes:
        self._send_frame(TCP_STREAM_CTRL_REQ, payload)
        deadline = time.monotonic() + self.timeout_s
        while True:
            rem = max(0.05, deadline - time.monotonic())
            frame = self._read_frame(timeout_s=rem)
            if frame is None:
                raise TimeoutError(f"Timed out waiting for stream ctrl subcmd {expected_subcmd}")
            pkt_type, flags, body, rx_ns = frame
            if pkt_type == TCP_STREAM_DATA:
                self.stream_q.append((flags, body, rx_ns))
                continue
            if pkt_type != TCP_STREAM_CTRL_RSP or not body or body[0] != expected_subcmd:
                raise ValueError(f"Unexpected stream ctrl reply type={pkt_type} subcmd={body[0] if body else -1}")
            return body

    def read_stream_raw(self, timeout_s: float = 0.05) -> Optional[tuple[int, bytes, int]]:
        if self.stream_q:
            return self.stream_q.popleft()
        frame = self._read_frame(timeout_s=timeout_s)
        if frame is None:
            return None
        pkt_type, flags, body, rx_ns = frame
        if pkt_type == TCP_STREAM_DATA:
            return flags, body, rx_ns
        return None


def _parse_stream_start_rsp(body: bytes) -> dict:
    (
        subcmd,
        status,
        record_bytes,
        _r1,
        samples_per_batch,
        batch_payload_bytes,
        session_id,
        _r2,
        dpidr,
        timer_clock_hz,
        timer_load_ticks,
        actual_rate_milli_hz,
        csw_used,
    ) = _STREAM_START_RSP.unpack_from(body, 0)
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


def _parse_stream_stats_rsp(body: bytes) -> dict:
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
    ) = _STREAM_STATS_RSP.unpack_from(body, 0)
    return {
        "subcmd": subcmd,
        "status": status,
        "running": bool(running),
        "var_count": var_count,
        "session_id": session_id,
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


def _parse_stream_batch(payload: bytes, var_count: int, rx_ns: int) -> dict:
    version, flags, session_id, frame_seq, first_idx, base_ts_us, sample_count, record_bytes, hdr_vars = (
        _STREAM_BATCH_HDR.unpack_from(payload, 0)
    )
    delta_ts = bool(flags & STREAM_BATCH_FLAG_DELTA_TS)
    rec_fmt = struct.Struct("<" + ("H" if delta_ts else "I") + "I" * var_count)
    trailer = 10 if flags & STREAM_BATCH_FLAG_FAULT_MASK else 0
    if (version != STREAM_PROTO_VER or hdr_vars != var_count or record_bytes != rec_fmt.size
            or len(payload) != _STREAM_BATCH_HDR.size + sample_count * record_bytes + trailer):
        raise ValueError("Invalid Wi-Fi stream batch")
    samples: list[tuple[int, tuple[int, ...]]] = []
    off = _STREAM_BATCH_HDR.size
    if delta_ts:
        cur_ts = base_ts_us
        for i in range(sample_count):
            fields = rec_fmt.unpack_from(payload, off)
            off += record_bytes
            if i > 0:
                cur_ts += fields[0]
            samples.append((cur_ts, fields[1:]))
    else:
        hi = base_ts_us & ~0xFFFFFFFF
        lo = base_ts_us & 0xFFFFFFFF
        for _ in range(sample_count):
            fields = rec_fmt.unpack_from(payload, off)
            off += record_bytes
            ts_lo = fields[0]
            ts_full = hi + ts_lo + (0x100000000 if ts_lo < lo else 0)
            samples.append((ts_full, fields[1:]))
    return {
        "version": version,
        "flags": flags,
        "session_id": session_id,
        "frame_seq": frame_seq,
        "first_sample_idx": first_idx,
        "sample_count": sample_count,
        "raw_len": len(payload),
        "faulted_var_mask": struct.unpack_from("<Q", payload, len(payload) - trailer)[0] if trailer else 0,
        "var_count": hdr_vars,
        "samples": samples,
        "received_ns": rx_ns,
    }


def _swd_connect(client: DirectTcpClient, swd_khz: int, idle_cycles: int = 2) -> int:
    assert client.dap_exchange(bytes((0x02, 0x01))) == b"\x02\x01"
    assert client.dap_exchange(struct.pack("<BI", 0x11, swd_khz * 1000)) == b"\x11\x00"
    assert client.dap_exchange(bytes((0x13, 0x00))) == b"\x13\x00"
    assert client.dap_exchange(struct.pack("<BBHH", 0x04, idle_cycles, 80, 0)) == b"\x04\x00"
    for seq in (b"\xff" * 7, b"\x9e\xe7", b"\xff" * 7 + b"\x00"):
        assert client.dap_exchange(bytes((0x12, len(seq) * 8)) + seq) == b"\x12\x00"
    rsp = client.dap_exchange(bytes((0x05, 0x00, 0x01, DP_IDCODE_RD)))
    if len(rsp) < 7 or rsp[2] != 1:
        raise RuntimeError(f"SWD DPIDR read failed at {swd_khz} kHz")
    dpidr = struct.unpack_from("<I", rsp, 3)[0]
    if dpidr in (0, 0xFFFFFFFF):
        raise RuntimeError(f"Invalid DPIDR 0x{dpidr:08X}")
    client.dap_exchange(bytes((0x08, 0x00, 0x1E, 0x00, 0x00, 0x00)))
    for _ in range(10):
        pwr = client.dap_exchange(
            bytes((0x05, 0x00, 0x02, DP_CTRL_STAT_WR)) + struct.pack("<I", 0x50000000) + bytes((DP_CTRL_STAT_RD,))
        )
        if len(pwr) >= 7 and pwr[2] == 1 and (struct.unpack_from("<I", pwr, 3)[0] & 0xA0000000) == 0xA0000000:
            break
        time.sleep(0.005)
    client.dap_exchange(bytes((0x05, 0x00, 0x01, DP_SELECT_WR)) + struct.pack("<I", 0))
    csw_val = 0x23000012
    csw_rsp = client.dap_exchange(bytes((0x05, 0x00, 0x01, AP_CSW_RD)))
    if len(csw_rsp) >= 7 and csw_rsp[2] == 1:
        raw_csw = struct.unpack_from("<I", csw_rsp, 3)[0]
        if raw_csw != 0:
            csw_val = (raw_csw & ~0x00000037) | 0x00000012
    client.dap_exchange(bytes((0x05, 0x00, 0x01, AP_CSW_WR)) + struct.pack("<I", csw_val))
    return dpidr


def _swd_disconnect(client: DirectTcpClient) -> None:
    try:
        client.dap_exchange(bytes((0x03,)))
    except Exception:
        pass


def _swd_read_word(client: DirectTcpClient, addr: int) -> int:
    req = bytes((0x05, 0x00, 0x02, AP_TAR_WR)) + struct.pack("<I", addr & 0xFFFFFFFF) + bytes((AP_DRW_RD,))
    rsp = client.dap_exchange(req)
    if len(rsp) < 7 or rsp[2] != 1:
        raise RuntimeError(f"SWD read_word(0x{addr:08X}) failed")
    return struct.unpack_from("<I", rsp, 3)[0]


def _swd_write_word(client: DirectTcpClient, addr: int, val: int) -> None:
    req = (
        bytes((0x05, 0x00, 0x02, AP_TAR_WR))
        + struct.pack("<I", addr & 0xFFFFFFFF)
        + bytes((AP_DRW_WR,))
        + struct.pack("<I", val & 0xFFFFFFFF)
    )
    rsp = client.dap_exchange(req)
    if len(rsp) < 3 or rsp[2] != 1:
        raise RuntimeError(f"SWD write_word(0x{addr:08X}) failed")


def _plan_chunks(base_addr: int, total_words: int, max_words: int) -> list[tuple[int, int]]:
    out: list[tuple[int, int]] = []
    addr = base_addr & 0xFFFFFFFF
    rem = total_words
    while rem > 0:
        page_words = (((addr & ~0x3FF) + 0x400) - addr) // 4
        n = min(rem, max_words, page_words)
        out.append((addr, n))
        addr = (addr + n * 4) & 0xFFFFFFFF
        rem -= n
    return out


def _mem_write_words(client: DirectTcpClient, base_addr: int, words: Sequence[int], window_pairs: int = 3) -> None:
    max_words = max(1, (client.packet_size - 5) // 4)
    chunks = _plan_chunks(base_addr, len(words), max_words)
    off = 0
    for i in range(0, len(chunks), window_pairs):
        group = chunks[i : i + window_pairs]
        reqs: list[bytes] = []
        expected_counts: list[int] = []
        for addr, cnt in group:
            reqs.append(bytes((0x05, 0x00, 0x01, AP_TAR_WR)) + struct.pack("<I", addr))
            reqs.append(struct.pack("<BBHB", 0x06, 0, cnt, AP_DRW_WR) + struct.pack(f"<{cnt}I", *words[off : off + cnt]))
            off += cnt
            expected_counts.append(cnt)
        rsps = client.dap_exchange_batch(reqs)
        for j, cnt in enumerate(expected_counts):
            r_tar = rsps[2 * j]
            r_blk = rsps[2 * j + 1]
            if len(r_tar) < 3 or r_tar[2] != 1:
                raise RuntimeError("TAR write failed during SRAM block write")
            if len(r_blk) < 4 or r_blk[3] != 1 or struct.unpack_from("<H", r_blk, 1)[0] != cnt:
                raise RuntimeError("TransferBlock write failed")


def _mem_read_words(client: DirectTcpClient, base_addr: int, total_words: int, window_pairs: int = 3) -> list[int]:
    max_words = max(1, (client.packet_size - 4) // 4)
    chunks = _plan_chunks(base_addr, total_words, max_words)
    out: list[int] = []
    for i in range(0, len(chunks), window_pairs):
        group = chunks[i : i + window_pairs]
        reqs: list[bytes] = []
        expected_counts: list[int] = []
        for addr, cnt in group:
            reqs.append(bytes((0x05, 0x00, 0x01, AP_TAR_WR)) + struct.pack("<I", addr))
            reqs.append(struct.pack("<BBHB", 0x06, 0, cnt, AP_DRW_RD))
            expected_counts.append(cnt)
        rsps = client.dap_exchange_batch(reqs)
        for j, cnt in enumerate(expected_counts):
            r_tar = rsps[2 * j]
            r_blk = rsps[2 * j + 1]
            if len(r_tar) < 3 or r_tar[2] != 1:
                raise RuntimeError("TAR write failed during block read")
            if len(r_blk) < 4 + cnt * 4 or r_blk[3] != 1 or struct.unpack_from("<H", r_blk, 1)[0] != cnt:
                raise RuntimeError("TransferBlock read failed")
            out.extend(struct.unpack_from(f"<{cnt}I", r_blk, 4))
    return out


def _measure_dap_rtt(client: DirectTcpClient, req: bytes, expected: bytes, samples: int, warmup: int, window: int, swd_bytes: int = 0) -> dict:
    for off in range(0, warmup, window):
        cnt = min(window, warmup - off)
        for rsp in client.dap_exchange_batch([req] * cnt):
            if rsp != expected:
                raise RuntimeError(f"Warmup mismatch for cmd 0x{req[0]:02X}")
    times: list[float] = []
    t0 = time.perf_counter_ns()
    for off in range(0, samples, window):
        cnt = min(window, samples - off)
        ts = time.perf_counter_ns()
        for rsp in client.dap_exchange_batch([req] * cnt):
            if rsp != expected:
                raise RuntimeError(f"Measure mismatch for cmd 0x{req[0]:02X}")
        times.append((time.perf_counter_ns() - ts) / 1e6)
    elapsed = max(1e-9, (time.perf_counter_ns() - t0) / 1e9)
    times.sort()
    prefix = "" if window == 1 else "batch_"
    res: dict = {
        "samples": samples,
        f"{prefix}p50_ms": round(_pct(times, 0.50), 3),
        f"{prefix}p95_ms": round(_pct(times, 0.95), 3),
        f"{prefix}p99_ms": round(_pct(times, 0.99), 3),
        "requests_per_s": round(samples / elapsed, 2),
    }
    if window > 1:
        res["batches"] = len(times)
    if swd_bytes:
        res["swd_bytes_per_request"] = swd_bytes
        res["swd_KiB_per_s"] = round(swd_bytes * samples / elapsed / 1024.0, 2)
    return res


def _collect_router_telemetry(probe_ip: str, ping_count: int = 10) -> dict:
    telemetry: dict = {"runtime": "python3", "probe_ip": probe_ip}
    # 1. Ping probe IP directly from router
    try:
        proc = subprocess.run(
            ["ping", "-c", str(ping_count), "-W", "1", probe_ip],
            capture_output=True,
            text=True,
            timeout=ping_count + 5,
            check=False,
        )
        out = proc.stdout + "\n" + proc.stderr
        m_loss = re.search(r"(\d+(?:\.\d+)?)%\s+packet loss", out)
        m_rtt = re.search(r"=\s*([0-9.]+)/([0-9.]+)/([0-9.]+)", out)
        telemetry["ping"] = {
            "count": ping_count,
            "loss_pct": float(m_loss.group(1)) if m_loss else None,
            "min_ms": float(m_rtt.group(1)) if m_rtt else None,
            "avg_ms": float(m_rtt.group(2)) if m_rtt else None,
            "max_ms": float(m_rtt.group(3)) if m_rtt else None,
        }
    except Exception as exc:
        telemetry["ping"] = {"error": str(exc)}

    # 2. UDP LAN discovery from router
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
            udp.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            udp.settimeout(1.2)
            t0 = time.perf_counter_ns()
            udp.sendto(b"NEARDAP?1\n", (probe_ip, 4441))
            data, _sender = udp.recvfrom(256)
            disc_ms = (time.perf_counter_ns() - t0) / 1e6
        text = data.decode("ascii", errors="replace").strip()
        parts = text.split(",")
        if len(parts) >= 7 and parts[0] == "NEARDAP!1":
            telemetry["udp_discovery"] = {
                "rtt_ms": round(disc_ms, 3),
                "mac": parts[1],
                "ipv4": parts[2],
                "port": int(parts[3]),
                "rssi": int(parts[4]),
                "channel": int(parts[5]),
                "busy": parts[6] == "1",
            }
        else:
            telemetry["udp_discovery"] = {"rtt_ms": round(disc_ms, 3), "raw": text}
    except Exception as exc:
        telemetry["udp_discovery"] = {"error": str(exc)}

    # 3. Router iw station dump (best-effort on OpenWrt)
    try:
        arp = subprocess.run(["ip", "neigh", "show", probe_ip], capture_output=True, text=True, timeout=3, check=False)
        m_mac = re.search(r"lladdr\s+([0-9a-fA-F:]{17})", arp.stdout)
        probe_mac = m_mac.group(1).lower() if m_mac else ""
        if probe_mac:
            devs = subprocess.run(["iw", "dev"], capture_output=True, text=True, timeout=3, check=False)
            ifaces = re.findall(r"Interface\s+(\S+)", devs.stdout)
            for iface in ifaces:
                st = subprocess.run(
                    ["iw", "dev", iface, "station", "get", probe_mac],
                    capture_output=True,
                    text=True,
                    timeout=3,
                    check=False,
                )
                if st.returncode == 0 and st.stdout.strip():
                    station: dict = {"iface": iface, "mac": probe_mac}
                    for key, pat in (
                        ("signal_dbm", r"signal:\s*(-?\d+)"),
                        ("signal_avg_dbm", r"signal avg:\s*(-?\d+)"),
                        ("tx_retries", r"tx retries:\s*(\d+)"),
                        ("tx_failed", r"tx failed:\s*(\d+)"),
                        ("rx_drop_misc", r"rx drop misc:\s*(\d+)"),
                        ("tx_bitrate", r"tx bitrate:\s*(.+)"),
                        ("rx_bitrate", r"rx bitrate:\s*(.+)"),
                        ("expected_throughput", r"expected throughput:\s*(.+)"),
                    ):
                        m = re.search(pat, st.stdout)
                        if m:
                            val = m.group(1).strip()
                            station[key] = int(val) if key.endswith(("dbm", "retries", "failed", "misc")) else val
                    telemetry["iw_station"] = station
                    break
    except Exception:
        pass

    return telemetry


def _run_stream_one(
    client: DirectTcpClient,
    *,
    name: str,
    layout: str,
    addrs: Sequence[int],
    rate_hz: int,
    duration_s: float,
    swd_khz: int,
    batch_bytes: int,
    synthetic: bool,
    baseline_pipe6_hz: float,
) -> dict:
    flags = STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS | (STREAM_FLAG_SYNTHETIC if synthetic else 0)
    req = bytearray(
        _STREAM_START_HDR.pack(
            STREAM_SUBCMD_START,
            STREAM_PROTO_VER,
            flags,
            len(addrs),
            rate_hz,
            swd_khz * 1000,
            batch_bytes,
            20,
            0,
            0,
            0,
            0,
        )
    )
    for a in addrs:
        req.extend(_STREAM_VAR_ENTRY.pack(a & 0xFFFFFFFF, 4, 0, 0))

    client.stream_q.clear()
    pc_start_ns = time.perf_counter_ns()
    start_rsp = _parse_stream_start_rsp(client.stream_ctrl(bytes(req), STREAM_SUBCMD_START))
    if start_rsp["status"] != STREAM_STATUS_OK or not start_rsp["session_id"]:
        raise RuntimeError(f"Wi-Fi stream start rejected: status={start_rsp['status']}")
    sid = start_rsp["session_id"]

    batches: list[dict] = []
    deadline = time.monotonic() + duration_s
    try:
        while time.monotonic() < deadline:
            rem = max(0.01, min(0.08, deadline - time.monotonic()))
            item = client.read_stream_raw(timeout_s=rem)
            if item is None:
                continue
            _flags, payload, rx_ns = item
            b = _parse_stream_batch(payload, len(addrs), rx_ns)
            if b["session_id"] == sid:
                batches.append(b)
    finally:
        tgt = _parse_stream_stats_rsp(client.stream_ctrl(bytes((STREAM_SUBCMD_STOP,)), STREAM_SUBCMD_STOP))

    drain_end = time.monotonic() + 0.2
    while time.monotonic() < drain_end:
        item = client.read_stream_raw(timeout_s=0.04)
        if item is None:
            break
        _flags, payload, rx_ns = item
        b = _parse_stream_batch(payload, len(addrs), rx_ns)
        if b["session_id"] == sid:
            batches.append(b)

    total_samples = 0
    total_bytes = 0
    seq_gaps = 0
    expected_seq = discontinuities = 0
    dts: list[int] = []
    prev_ts: Optional[int] = None
    for b in batches:
        delta = (b["frame_seq"] - expected_seq) & 0xFFFFFFFF
        if delta or b["first_sample_idx"] != total_samples or not b["sample_count"]:
            discontinuities += 1
        if delta < 0x80000000:
            seq_gaps += delta
        expected_seq = (b["frame_seq"] + 1) & 0xFFFFFFFF
        total_samples += b["sample_count"]
        total_bytes += b["raw_len"]
        for ts_us, _vals in b["samples"]:
            if prev_ts is not None:
                dts.append(ts_us - prev_ts)
            prev_ts = ts_us
    dts.sort()
    last_rx_ns = max((b["received_ns"] for b in batches), default=pc_start_ns)
    span_s = max(1e-9, (last_rx_ns - pc_start_ns) / 1e9)
    e2e_hz = total_samples / span_s
    payload_kib_s = total_bytes / span_s / 1024.0
    tgt_span_us = max(0, tgt["last_ts_us"] - tgt["start_ts_us"])
    tgt_hz = round((tgt["samples_captured"] - 1) / (tgt_span_us / 1e6), 2) if tgt_span_us > 0 and tgt["samples_captured"] > 1 else 0.0

    result: dict = {
        "name": name,
        "layout": layout,
        "requested_rate_hz": rate_hz,
        "transport": "wifi", "duration_s": duration_s,
        "control": {
            "start_subcmd": start_rsp["subcmd"], "start_status": start_rsp["status"], "start_sid": sid,
            "stop_subcmd": tgt["subcmd"], "stop_status": tgt["status"], "stop_sid": tgt["session_id"],
            "running": tgt["running"],
        },
        "actual_timer_rate_hz": round(start_rsp["actual_rate_hz"], 2),
        "var_count": len(addrs),
        "record_bytes": start_rsp["record_bytes"],
        "samples_per_batch": start_rsp["samples_per_batch"],
        "full_batch_bytes": start_rsp["batch_payload_bytes"],
        "synthetic": synthetic,
        "target": {
            "samples_captured": tgt["samples_captured"],
            "start_ts_us": tgt["start_ts_us"], "last_ts_us": tgt["last_ts_us"],
            "samples_dropped_overrun": tgt["samples_dropped_overrun"],
            "batches_built": tgt["batches_built"],
            "batches_sent": tgt["batches_sent"],
            "batches_dropped_tx": tgt["batches_dropped_tx"],
            "swd_errors": tgt["swd_errors"],
            "swd_read_us_min": tgt["swd_read_us_min"],
            "swd_read_us_avg": tgt["swd_read_us_avg"],
            "swd_read_us_max": tgt["swd_read_us_max"],
            "effective_sample_rate_hz": tgt_hz,
        },
        "pc_e2e": {
            "rx_frames": len(batches),
            "first_frame_seq": batches[0]["frame_seq"] if batches else None,
            "last_frame_seq": batches[-1]["frame_seq"] if batches else None,
            "first_sample_idx": batches[0]["first_sample_idx"] if batches else None,
            "end_sample_idx": batches[-1]["first_sample_idx"] + batches[-1]["sample_count"] if batches else None,
            "discontinuities": discontinuities,
            "rx_samples": total_samples,
            "rx_payload_bytes": total_bytes,
            "elapsed_s": round(span_s, 6),
            "frame_seq_gaps": seq_gaps,
            "crc_errors": 0,
            "queue_drops": 0,
            "effective_sample_rate_hz": round(e2e_hz, 2),
            "payload_KiB_per_s": round(payload_kib_s, 2),
            "dt_us_p50": int(_pct(dts, 0.50)),
            "dt_us_p95": int(_pct(dts, 0.95)),
            "dt_us_p99": int(_pct(dts, 0.99)),
            "dt_us_max": int(dts[-1]) if dts else 0,
        },
        "total_points_per_s": round(e2e_hz * len(addrs), 2),
    }
    if len(addrs) == 1 and baseline_pipe6_hz > 0:
        result["speedup_vs_polling_x"] = round(e2e_hz / baseline_pipe6_hz, 2)
    return result


def run_wifi_suite(cfg: dict) -> dict:
    probe_ip = str(cfg["probe_ip"])
    probe_port = int(cfg.get("probe_port", 4441))
    swd_khz = int(cfg.get("swd_khz", 8000))
    quick = bool(cfg.get("quick", False))
    sections = set(cfg.get("sections", ["link", "memory_io", "sampling", "inline_mem_op", "recovery", "burnin_45s"]))
    has_nreset = bool(cfg.get("has_nreset", False))

    single_addr = int(cfg["single_var_addr"])
    cont_48 = [int(a) for a in cfg["cont_48_addrs"]]
    scat_48 = [int(a) for a in cfg["scattered_48_addrs"]]
    scratch_base = int(cfg["scratch_ram_base"])
    scratch_size = int(cfg.get("scratch_ram_size", 65536))
    inline_addr = int(cfg["inline_write_addr"])
    flash_base = int(cfg.get("flash_base", 0x08000000))
    flash_size = int(cfg.get("flash_size", 0))
    flash_sha256 = str(cfg.get("flash_sha256", "")).upper()

    rtt_samples = int(cfg.get("rtt_samples", 100 if quick else 300))
    rtt_warmup = int(cfg.get("rtt_warmup", 10 if quick else 20))
    sweep_rounds = int(cfg.get("sweep_rounds", 10 if quick else 20))
    stream_dur = float(cfg.get("stream_duration_s", 1.5 if quick else 3.5))
    baseline_samples = int(cfg.get("baseline_samples", 80 if quick else 200))
    mem_op_iters = int(cfg.get("mem_op_iters", 15 if quick else 50))
    reset_cycles = int(cfg.get("reset_cycles", 3 if quick else 10))
    burnin_dur = float(cfg.get("burnin_duration_s", 10.0 if quick else 45.0))

    report: dict = {
        "mode": "wifi",
        "scope": "board_to_router",
        "env": _collect_router_telemetry(probe_ip, ping_count=8 if quick else 20),
    }

    client = DirectTcpClient(probe_ip, probe_port)
    client.connect()
    try:
        report["env"]["product"] = client.product
        report["env"]["packet_size"] = client.packet_size

        # 1. Link RTT (w=1/6) & clock sweep
        if "link" in sections:
            info_req = bytes((0x00, 0x02))
            info_rsp = client.dap_exchange(info_req)
            dpidr = _swd_connect(client, swd_khz)
            try:
                dpidr_req = bytes((0x05, 0x00, 0x01, DP_IDCODE_RD))
                dpidr_rsp = client.dap_exchange(dpidr_req)
                blk_words = max(1, (client.packet_size - 4) // 4)
                blk_req = struct.pack("<BBHB", 0x06, 0, blk_words, DP_IDCODE_RD)
                blk_rsp = struct.pack("<BHB", 0x06, blk_words, 1) + dpidr_rsp[3:7] * blk_words

                w1 = {
                    "product": client.product,
                    "packet_size": client.packet_size,
                    "dpidr": f"0x{dpidr:08X}",
                    "swd_khz": swd_khz,
                    "info_rtt": _measure_dap_rtt(client, info_req, info_rsp, rtt_samples, rtt_warmup, 1),
                    "dpidr_rtt": _measure_dap_rtt(client, dpidr_req, dpidr_rsp, rtt_samples, rtt_warmup, 1, 4),
                    "dpidr_block": _measure_dap_rtt(client, blk_req, blk_rsp, rtt_samples, rtt_warmup, 1, blk_words * 4),
                }
                w6 = {
                    "product": client.product,
                    "packet_size": client.packet_size,
                    "window": 6,
                    "dpidr": f"0x{dpidr:08X}",
                    "swd_khz": swd_khz,
                    "info_rtt": _measure_dap_rtt(client, info_req, info_rsp, rtt_samples, rtt_warmup, 6),
                    "dpidr_rtt": _measure_dap_rtt(client, dpidr_req, dpidr_rsp, rtt_samples, rtt_warmup, 6, 4),
                    "dpidr_block": _measure_dap_rtt(client, blk_req, blk_rsp, rtt_samples, rtt_warmup, 6, blk_words * 4),
                }
            finally:
                _swd_disconnect(client)

            tiers: list[dict] = []
            highest = 0
            for khz in (500, 2000, 4000, 8000, 12000):
                entry: dict = {"swd_khz": khz}
                try:
                    d = _swd_connect(client, khz)
                    reg = struct.pack("<I", d)
                    std_ok = sum(
                        1
                        for _ in range(sweep_rounds)
                        if client.dap_exchange(bytes((0x05, 0x00, 0x01, DP_IDCODE_RD)))[3:7] == reg
                    )
                    b16_req = struct.pack("<BBHB", 0x06, 0, 16, DP_IDCODE_RD)
                    b16_exp = struct.pack("<BHB", 0x06, 16, 1) + reg * 16
                    b16_ok = sum(1 for _ in range(sweep_rounds) if client.dap_exchange(b16_req) == b16_exp)
                    b128_w = min(128, (client.packet_size - 4) // 4)
                    b128_req = struct.pack("<BBHB", 0x06, 0, b128_w, DP_IDCODE_RD)
                    b128_exp = struct.pack("<BHB", 0x06, b128_w, 1) + reg * b128_w
                    b128_ok = sum(1 for _ in range(sweep_rounds) if client.dap_exchange(b128_req) == b128_exp)
                    fw = max(1, (client.packet_size - 4) // 4)
                    f_req = struct.pack("<BBHB", 0x06, 0, fw, DP_IDCODE_RD)
                    f_exp = struct.pack("<BHB", 0x06, fw, 1) + reg * fw
                    t0 = time.perf_counter_ns()
                    f_ok = sum(1 for _ in range(sweep_rounds) if client.dap_exchange(f_req) == f_exp)
                    el = max(1e-9, (time.perf_counter_ns() - t0) / 1e9)
                    ok = std_ok == sweep_rounds and b16_ok == sweep_rounds and b128_ok == sweep_rounds and f_ok == sweep_rounds
                    entry.update(
                        {
                            "dpidr": f"0x{d:08X}",
                            "std_pass": f"{std_ok}/{sweep_rounds}",
                            "blk16_pass": f"{b16_ok}/{sweep_rounds}",
                            "blk128_pass": f"{b128_ok}/{sweep_rounds}",
                            "full_block_words": fw,
                            "full_block_pass": f"{f_ok}/{sweep_rounds}",
                            "full_block_KiB_per_s": round(f_ok * fw * 4 / el / 1024.0, 2),
                            "passed": ok,
                        }
                    )
                    if ok:
                        highest = max(highest, khz)
                except Exception as exc:
                    entry.update({"passed": False, "error": str(exc)})
                finally:
                    _swd_disconnect(client)
                tiers.append(entry)
            report["link"] = {"window1": w1, "window6": w6, "clock_sweep": {"highest_stable_khz": highest, "tiers": tiers}}

        # 2. Memory I/O (64 KiB SRAM W/R, 16x16 KiB integrity, Flash readback SHA-256)
        if "memory_io" in sections:
            dpidr = _swd_connect(client, swd_khz)
            needs_resume = False
            try:
                cpuid = _swd_read_word(client, CPUID_ADDR)
                if flash_size > 0:
                    fwords = (flash_size + 3) // 4
                    t3 = time.perf_counter_ns()
                    fraw_w = _mem_read_words(client, flash_base, fwords)
                    fl_s = max(1e-9, (time.perf_counter_ns() - t3) / 1e9)
                    fraw_b = struct.pack(f"<{len(fraw_w)}I", *fraw_w)[:flash_size]
                    actual_sha = hashlib.sha256(fraw_b).hexdigest().upper()
                    flash_res: dict = {
                        "base": f"0x{flash_base:08X}",
                        "bytes": len(fraw_b),
                        "elapsed_s": round(fl_s, 4),
                        "KiB_per_s": round(flash_size / fl_s / 1024.0, 2),
                        "expected_sha256": flash_sha256,
                        "actual_sha256": actual_sha,
                        "sha256_match": bool(flash_sha256) and actual_sha == flash_sha256,
                    }
                else:
                    flash_res = {"skipped": True}

                if not flash_res.get("sha256_match") or flash_res["bytes"] != flash_size:
                    report["memory_io"] = {"error": "Flash verification failed", "flash_readback": flash_res}
                    return report

                _swd_write_word(client, DHCSR_ADDR, DHCSR_DBGKEY_HALT)
                halted = False
                for _ in range(40):
                    if _swd_read_word(client, DHCSR_ADDR) & DHCSR_S_HALT:
                        halted = True
                        break
                    time.sleep(0.005)
                if not halted:
                    raise RuntimeError("Halt not confirmed, refusing SRAM writes")
                needs_resume = True
                words = _prng_words(scratch_size // 4, 0x13579BDF)
                t0 = time.perf_counter_ns()
                _mem_write_words(client, scratch_base, words)
                wr_s = max(1e-9, (time.perf_counter_ns() - t0) / 1e9)
                t1 = time.perf_counter_ns()
                got = _mem_read_words(client, scratch_base, len(words))
                rd_s = max(1e-9, (time.perf_counter_ns() - t1) / 1e9)
                if len(got) != len(words):
                    raise RuntimeError("Short SRAM readback")
                mismatches = sum(1 for a, b in zip(words, got) if a != b)

                rw_rounds = 4 if quick else 16
                chunk_bytes = min(scratch_size, 16384)
                chunk_words = chunk_bytes // 4
                rw_errs = 0
                t2 = time.perf_counter_ns()
                for r in range(rw_rounds):
                    pat = _prng_words(chunk_words, 0x2468ACE1 + r * 0x9E3779B9)
                    _mem_write_words(client, scratch_base, pat)
                    rg = _mem_read_words(client, scratch_base, chunk_words)
                    if len(rg) != len(pat):
                        raise RuntimeError("Short SRAM integrity readback")
                    rw_errs += sum(1 for a, b in zip(pat, rg) if a != b)
                rw_s = max(1e-9, (time.perf_counter_ns() - t2) / 1e9)

                _swd_write_word(client, DHCSR_ADDR, DHCSR_DBGKEY_RUN)
                needs_resume = False
                try:
                    _swd_write_word(client, AIRCR_ADDR, AIRCR_VECTKEY_SYSRESETREQ)
                except Exception:
                    pass
                time.sleep(0.15)
                report["memory_io"] = {
                    "swd_khz": swd_khz,
                    "dpidr": f"0x{dpidr:08X}",
                    "cpuid": f"0x{cpuid:08X}",
                    "halted_for_sram": halted,
                    "sram_write_64k": {
                        "addr": f"0x{scratch_base:08X}",
                        "bytes": scratch_size,
                        "elapsed_s": round(wr_s, 4),
                        "KiB_per_s": round(scratch_size / wr_s / 1024.0, 2),
                        "verify_errors": mismatches,
                    },
                    "sram_read_64k": {
                        "addr": f"0x{scratch_base:08X}",
                        "bytes": scratch_size,
                        "elapsed_s": round(rd_s, 4),
                        "KiB_per_s": round(scratch_size / rd_s / 1024.0, 2),
                        "verify_errors": mismatches,
                    },
                    "rw_integrity": {
                        "rounds": rw_rounds,
                        "chunk_bytes": chunk_bytes,
                        "total_rw_bytes": rw_rounds * chunk_bytes * 2,
                        "elapsed_s": round(rw_s, 4),
                        "combined_KiB_per_s": round(rw_rounds * chunk_bytes * 2 / rw_s / 1024.0, 2),
                        "word_errors": rw_errs,
                    },
                    "flash_readback": flash_res,
                }
                if mismatches or rw_errs:
                    return report
            finally:
                try:
                    if needs_resume:
                        _swd_write_word(client, DHCSR_ADDR, DHCSR_DBGKEY_RUN)
                finally:
                    _swd_disconnect(client)

        # 3. Sampling matrix (polling baseline + 1/4/8/16/48 cont & scat + synthetic ceiling)
        if "sampling" in sections:
            dpidr = _swd_connect(client, swd_khz)
            try:
                client.dap_exchange(
                    bytes((0x05, 0x00, 0x02, AP_CSW_WR))
                    + struct.pack("<I", 0x23000002)
                    + bytes((AP_TAR_WR,))
                    + struct.pack("<I", single_addr)
                )
                req_drw = bytes((0x05, 0x00, 0x01, AP_DRW_RD))
                req_tar_drw = bytes((0x05, 0x00, 0x02, AP_TAR_WR)) + struct.pack("<I", single_addr) + bytes((AP_DRW_RD,))

                def _poll(req: bytes, w: int) -> dict:
                    for _ in range(20):
                        client.dap_exchange(req)
                    t0 = time.perf_counter_ns()
                    for off in range(0, baseline_samples, w):
                        cnt = min(w, baseline_samples - off)
                        rsps = client.dap_exchange_batch([req] * cnt)
                        for r in rsps:
                            if len(r) < 7 or r[2] != 1:
                                raise RuntimeError("Polling failed")
                    el = max(1e-9, (time.perf_counter_ns() - t0) / 1e9)
                    return {
                        "samples": baseline_samples,
                        "rate_hz": round(baseline_samples / el, 2),
                        "avg_ms": round(el * 1000.0 / baseline_samples, 3),
                    }

                baseline = {
                    "dpidr": f"0x{dpidr:08X}",
                    "addr": f"0x{single_addr:08X}",
                    "sync_tar_drw": _poll(req_tar_drw, 1),
                    "pipe6_tar_drw": _poll(req_tar_drw, 6),
                    "pipe6_drw_only": _poll(req_drw, 6),
                }
            finally:
                _swd_disconnect(client)

            pipe6_hz = max(baseline["pipe6_tar_drw"]["rate_hz"], baseline["pipe6_drw_only"]["rate_hz"])
            plan = [
                ("1u32_steady", "single", [single_addr], 25000, 1360, False),
                ("1u32_peak", "single", [single_addr], 30000, 1360, False),
                ("4u32_cont", "continuous", cont_48[:4], 12500, 1360, False),
                ("4u32_scat", "scattered", scat_48[:4], 7800, 1360, False),
                ("8u32_cont", "continuous", cont_48[:8], 8500, 1360, False),
                ("8u32_scat", "scattered", scat_48[:8], 4200, 1360, False),
                ("16u32_cont", "continuous", cont_48[:16], 4500, 1360, False),
                ("16u32_scat", "scattered", scat_48[:16], 2150, 1360, False),
                ("48u32_cont", "continuous", cont_48[:48], 1400, 1360, False),
                ("48u32_scat", "scattered", scat_48[:48], 700, 1360, False),
                ("synthetic_wifi_tcp_limit", "synthetic", cont_48[:32], 10000, 1360, True),
            ]
            cases: list[dict] = []
            for name, layout, addrs, rate_hz, batch_b, synth in plan:
                try:
                    cases.append(
                        _run_stream_one(
                            client,
                            name=name,
                            layout=layout,
                            addrs=addrs,
                            rate_hz=rate_hz,
                            duration_s=stream_dur,
                            swd_khz=swd_khz,
                            batch_bytes=batch_b,
                            synthetic=synth,
                            baseline_pipe6_hz=pipe6_hz,
                        )
                    )
                except Exception as exc:
                    cases.append({"name": name, "layout": layout, "var_count": len(addrs), "error": str(exc)})
            report["sampling"] = {
                "swd_khz": swd_khz,
                "duration_s": stream_dur,
                "baseline_polling": baseline,
                "cases": cases,
            }

        # 4. Inline MEM_OP during live streaming
        if "inline_mem_op" in sections:
            addrs = cont_48[:4]
            req = bytearray(
                _STREAM_START_HDR.pack(
                    STREAM_SUBCMD_START,
                    STREAM_PROTO_VER,
                    STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
                    len(addrs),
                    2000,
                    swd_khz * 1000,
                    1360,
                    20,
                    0,
                    0,
                    0,
                    0,
                )
            )
            for a in addrs:
                req.extend(_STREAM_VAR_ENTRY.pack(a & 0xFFFFFFFF, 4, 0, 0))
            client.stream_q.clear()
            st_rsp = _parse_stream_start_rsp(client.stream_ctrl(bytes(req), STREAM_SUBCMD_START))
            sid = st_rsp["session_id"]
            if not sid or st_rsp["status"] != STREAM_STATUS_OK:
                raise RuntimeError("Unconfirmed Wi-Fi stream start")
            wr_ms: list[float] = []
            rd_ms: list[float] = []
            ok_cnt = 0
            batches_in: list[dict] = []
            try:
                time.sleep(0.15)
                for idx in range(mem_op_iters):
                    val = (0xA5000000 | ((idx * 0x10203 + 0x55AA) & 0x00FFFFFF)) & 0xFFFFFFFF
                    tw = time.perf_counter_ns()
                    w_raw = client.stream_ctrl(_STREAM_MEM_OP.pack(STREAM_SUBCMD_MEM_OP, 1, 4, 0, inline_addr, val), STREAM_SUBCMD_MEM_OP)
                    wr_ms.append((time.perf_counter_ns() - tw) / 1e6)
                    tr = time.perf_counter_ns()
                    r_raw = client.stream_ctrl(_STREAM_MEM_OP.pack(STREAM_SUBCMD_MEM_OP, 0, 4, 0, inline_addr, 0), STREAM_SUBCMD_MEM_OP)
                    rd_ms.append((time.perf_counter_ns() - tr) / 1e6)
                    _, w_st, _, _, _, _ = _STREAM_MEM_OP.unpack_from(w_raw, 0)
                    _, r_st, _, _, _, r_val = _STREAM_MEM_OP.unpack_from(r_raw, 0)
                    if w_st == STREAM_STATUS_OK and r_st == STREAM_STATUS_OK and r_val == val:
                        ok_cnt += 1
                    while client.stream_q:
                        _f, p, ns = client.stream_q.popleft()
                        b = _parse_stream_batch(p, len(addrs), ns)
                        if b["session_id"] == sid:
                            batches_in.append(b)
                    time.sleep(0.01)
            finally:
                tgt = _parse_stream_stats_rsp(client.stream_ctrl(bytes((STREAM_SUBCMD_STOP,)), STREAM_SUBCMD_STOP))
                if tgt["status"] != STREAM_STATUS_OK or tgt["running"] or tgt["session_id"] != sid:
                    raise RuntimeError("Unconfirmed Wi-Fi stream stop")
            while client.stream_q:
                _f, p, ns = client.stream_q.popleft()
                b = _parse_stream_batch(p, len(addrs), ns)
                if b["session_id"] == sid:
                    batches_in.append(b)
            seq_gaps = 0
            exp_seq: Optional[int] = None
            dts: list[int] = []
            prev_ts: Optional[int] = None
            tot_samp = 0
            for b in batches_in:
                if exp_seq is not None and b["frame_seq"] != exp_seq:
                    seq_gaps += max(0, b["frame_seq"] - exp_seq)
                exp_seq = b["frame_seq"] + 1
                tot_samp += b["sample_count"]
                for ts_us, _v in b["samples"]:
                    if prev_ts is not None:
                        dts.append(ts_us - prev_ts)
                    prev_ts = ts_us
            wr_ms.sort()
            rd_ms.sort()
            dts.sort()
            report["inline_mem_op"] = {
                "addr": f"0x{inline_addr:08X}",
                "stream_rate_hz": 2000,
                "iterations": mem_op_iters,
                "verify_ok": ok_cnt,
                "verify_pass_rate": round(ok_cnt / max(1, mem_op_iters), 4),
                "write_p50_ms": round(_pct(wr_ms, 0.50), 3),
                "write_p95_ms": round(_pct(wr_ms, 0.95), 3),
                "write_p99_ms": round(_pct(wr_ms, 0.99), 3),
                "read_p50_ms": round(_pct(rd_ms, 0.50), 3),
                "read_p95_ms": round(_pct(rd_ms, 0.95), 3),
                "read_p99_ms": round(_pct(rd_ms, 0.99), 3),
                "stream_rx_frames": len(batches_in),
                "stream_rx_samples": tot_samp,
                "stream_seq_gaps": seq_gaps,
                "stream_swd_errors": tgt["swd_errors"],
                "stream_dt_us_p50": int(_pct(dts, 0.50)),
                "stream_dt_us_p95": int(_pct(dts, 0.95)),
                "stream_dt_us_max": int(dts[-1]) if dts else 0,
            }

        # 5. Target reset AUTO_ATTACH recovery
        if "recovery" in sections:
            req = bytearray(
                _STREAM_START_HDR.pack(
                    STREAM_SUBCMD_START,
                    STREAM_PROTO_VER,
                    STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
                    1,
                    1000,
                    swd_khz * 1000,
                    1360,
                    20,
                    0,
                    0,
                    0,
                    0,
                )
            )
            req.extend(_STREAM_VAR_ENTRY.pack(single_addr & 0xFFFFFFFF, 4, 0, 0))
            client.stream_q.clear()
            st_rsp = _parse_stream_start_rsp(client.stream_ctrl(bytes(req), STREAM_SUBCMD_START))
            sid = st_rsp["session_id"]
            if not sid or st_rsp["status"] != STREAM_STATUS_OK:
                raise RuntimeError("Unconfirmed Wi-Fi stream start")
            rec_ms: list[float] = []
            recovered = 0
            details: list[dict] = []
            try:
                time.sleep(0.25)
                for c in range(reset_cycles):
                    pre_val: Optional[int] = None
                    dl = time.monotonic() + 0.8
                    while time.monotonic() < dl:
                        it = client.read_stream_raw(timeout_s=0.05)
                        if it is not None:
                            b = _parse_stream_batch(it[1], 1, it[2])
                            if b["session_id"] == sid and b["samples"]:
                                pre_val = b["samples"][-1][1][0]
                                break
                    if pre_val is None:
                        details.append({"cycle": c + 1, "ok": False, "reason": "no_pre_samples"})
                        continue
                    client.stream_q.clear()
                    t_trig = time.perf_counter_ns()
                    try:
                        if has_nreset:
                            client.dap_exchange(struct.pack("<BBBI", 0x10, 0x00, 0x80, 0))
                            time.sleep(0.02)
                            client.dap_exchange(struct.pack("<BBBI", 0x10, 0x80, 0x80, 0))
                        else:
                            client.stream_ctrl(
                                _STREAM_MEM_OP.pack(STREAM_SUBCMD_MEM_OP, 1, 4, 0, AIRCR_ADDR, AIRCR_VECTKEY_SYSRESETREQ),
                                STREAM_SUBCMD_MEM_OP,
                            )
                    except Exception:
                        pass
                    dl = time.monotonic() + 4.0
                    saw_reset = False
                    first_post: Optional[int] = None
                    done_ms: Optional[float] = None
                    while time.monotonic() < dl:
                        it = client.read_stream_raw(timeout_s=0.05)
                        if it is None:
                            continue
                        b = _parse_stream_batch(it[1], 1, it[2])
                        if b["session_id"] != sid:
                            continue
                        for _ts, vals in b["samples"]:
                            cur = vals[0]
                            if not saw_reset:
                                if cur < pre_val or (pre_val == 0 and cur > 0):
                                    saw_reset = True
                                    first_post = cur
                            elif first_post is not None and cur > first_post:
                                done_ms = (time.perf_counter_ns() - t_trig) / 1e6
                                break
                        if done_ms is not None:
                            break
                    if done_ms is not None:
                        recovered += 1
                        rec_ms.append(done_ms)
                        details.append({"cycle": c + 1, "ok": True, "pre_val": pre_val, "post_val": first_post, "recovery_ms": round(done_ms, 2)})
                    else:
                        details.append({"cycle": c + 1, "ok": False, "pre_val": pre_val, "saw_reset": saw_reset})
                    time.sleep(0.25)
            finally:
                tgt = _parse_stream_stats_rsp(client.stream_ctrl(bytes((STREAM_SUBCMD_STOP,)), STREAM_SUBCMD_STOP))
                if tgt["status"] != STREAM_STATUS_OK or tgt["running"] or tgt["session_id"] != sid:
                    raise RuntimeError("Unconfirmed Wi-Fi stream stop")
            rec_ms.sort()
            report["recovery"] = {
                "trigger_mode": "nreset_pin" if has_nreset else "aircr_sysresetreq",
                "cycles": reset_cycles,
                "recovered": recovered,
                "success_rate": round(recovered / max(1, reset_cycles), 4),
                "avg_recovery_ms": round(sum(rec_ms) / len(rec_ms), 2) if rec_ms else 0.0,
                "p50_recovery_ms": round(_pct(rec_ms, 0.50), 2),
                "p95_recovery_ms": round(_pct(rec_ms, 0.95), 2),
                "max_recovery_ms": round(rec_ms[-1], 2) if rec_ms else 0.0,
                "target_swd_errors": tgt["swd_errors"],
                "details": details,
            }

        # 6. 45s sustained burn-in
        if "burnin_45s" in sections:
            res = _run_stream_one(
                client,
                name=f"burnin_{int(burnin_dur)}s_8u32",
                layout="burnin",
                addrs=cont_48[:8],
                rate_hz=6500,
                duration_s=burnin_dur,
                swd_khz=swd_khz,
                batch_bytes=1360,
                synthetic=False,
                baseline_pipe6_hz=0.0,
            )
            res["duration_s"] = burnin_dur
            res["payload_MiB"] = round(res["pc_e2e"]["rx_payload_bytes"] / (1024.0 * 1024.0), 3)
            report["burnin_45s"] = res
    finally:
        client.close()

    if __package__:
        from .stream_checks import assess_router_report
        return assess_router_report(report)
    # SSH runs this file by itself. The controller grades its raw measurements.
    return report


def _load_config(args: argparse.Namespace) -> dict:
    if args.config_b64:
        raw = base64.b64decode(args.config_b64.encode("ascii")).decode("utf-8")
        return json.loads(raw)
    if args.config_file:
        with open(args.config_file, "r", encoding="utf-8") as fh:
            return json.load(fh)
    raise ValueError("Provide --config-b64 or --config-file")


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Router-local Near-DAP Wi-Fi benchmark worker (stdlib-only)")
    parser.add_argument("--config-b64", help="Base64-encoded JSON benchmark configuration")
    parser.add_argument("--config-file", help="Path to JSON benchmark configuration")
    args = parser.parse_args(argv)
    cfg = _load_config(args)
    report = run_wifi_suite(cfg)
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
