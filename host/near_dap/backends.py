# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Near-DAP transport backends: overlapped binary/AT serial, Wi-Fi TCP, and offline mock."""

from __future__ import annotations

import collections
import os
import queue
import re
import socket
import struct
import sys
import threading
import time
from typing import Callable, Deque, Optional, Sequence, Tuple

from .constants import (
    BIN_CMD_DAP_SLE,
    BIN_CMD_DAP_WIRED,
    BIN_CMD_EXIT_BIN,
    BIN_CMD_IDENTIFY,
    BIN_CMD_NEW_SESSION,
    BIN_CMD_PING,
    BIN_CMD_REBOOT,
    BIN_CMD_SCAN,
    BIN_CMD_SET_INTV,
    BIN_CMD_SET_MODE,
    BIN_CMD_SET_PEER,
    BIN_CMD_STREAM_CTRL_SLE,
    BIN_CMD_STREAM_CTRL_WIRED,
    BIN_CMD_STREAM_DATA,
    BIN_CMD_STREAM_HOST_CTRL,
    BIN_CMD_TRANSFER_ABORT,
    BIN_HOST_CTRL_GET_STATS,
    BIN_HOST_CTRL_SET_FLASH_FREEZE,
    BIN_HOST_CTRL_SET_RATE_POLICY,
    BIN_HOST_CTRL_SET_SINK_ONLY,
    BIN_SESSION_FLAG_SLE_RX_DMA,
    BIN_SESSION_FLAG_WIRED,
    BIN_SET_MODE_OP_UNPAIR,
    BIN_STATUS_BUSY,
    BIN_STATUS_CRC_ERR,
    BIN_STATUS_OK,
    BIN_STATUS_PARAM_ERR,
    BIN_STATUS_PAYLOAD_SIZE,
    BIN_STATUS_SLE_LINK,
    BIN_STREAM_DEFAULT_BATCH_BYTES,
    BIN_STREAM_MAX_PAYLOAD,
    BOARD_MODE_VALUES,
    DAP_DEFAULT_PACKET_COUNT,
    DAP_HID_PACKET_SIZE,
    DAP_PACKET_SIZE,
    DAP_PRODUCT_FW_VERSION,
    DAP_PRODUCT_FW_VERSION_R4,
    DEFAULT_HIGH_BAUD,
    DEFAULT_SLE_INTERVAL,
    DEFAULT_WIRED_HIGH_BAUD,
    FW_FEAT_MODE_SELECT,
    FW_FEAT_SLE_RX_DMA,
    FW_FEAT_WIRED_SESSION_PAUSE,
    STREAM_BATCH_FLAG_DELTA_TS,
    STREAM_BATCH_FLAG_FINAL,
    STREAM_BATCH_HDR_SIZE,
    STREAM_FLAG_AUTO_ATTACH,
    STREAM_FLAG_DELTA_TS,
    STREAM_MAX_VARS,
    STREAM_MEM_OP_READ,
    STREAM_MEM_OP_WRITE,
    STREAM_PROTO_VERSION,
    STREAM_START_RSP_SIZE,
    STREAM_STATS_RSP_SIZE,
    STREAM_STATUS_BUSY,
    STREAM_STATUS_OK,
    STREAM_STATUS_PARAM_ERR,
    STREAM_SUBCMD_MEM_OP,
    STREAM_SUBCMD_MEM_OP_BATCH,
    STREAM_SUBCMD_START,
    STREAM_SUBCMD_STATS,
    STREAM_SUBCMD_STOP,
    TCP_REQ_TYPE,
    TCP_RSP_TYPE,
    TCP_SIGNATURE,
    TCP_STREAM_CTRL_REQ_TYPE,
    TCP_STREAM_CTRL_RSP_TYPE,
    TCP_STREAM_DATA_TYPE,
    WIFI_DISCOVERY_PORT,
    WIFI_DISCOVERY_REQUEST,
)
from .protocol import (
    StreamBatch,
    StreamVar,
    dap_command_length,
    encode_bin_frame,
    encode_stream_mem_op_req,
    encode_stream_start_req,
    normalize_sle_mac,
    parse_at_stat_line,
    parse_bin_scan_response,
    parse_bin_status,
    parse_stream_batch,
    parse_stream_host_stats,
    parse_stream_mem_op_rsp,
    parse_stream_start_rsp,
    parse_stream_target_stats,
    parse_wifi_discovery_reply,
    pop_bin_frame,
)
from .serial_win32 import Win32SerialPort


def _dap_error_reply(request: bytes) -> bytes:
    if request[0] == 0x02:  # DAP_Connect: port disabled
        return b"\x02\x00"
    if request[0] == 0x05:  # DAP_Transfer: zero transfers, NO_ACK
        return b"\x05\x00\x07"
    if request[0] == 0x06:  # DAP_TransferBlock: 16-bit count
        return b"\x06\x00\x00\x07"
    return bytes([request[0], 0xFF])


class PipelinedOp:
    """Lightweight handle representing one in-flight CMSIS-DAP exchange."""

    def result(self) -> bytes:
        raise NotImplementedError


class _CompletedOp(PipelinedOp):
    __slots__ = ("_data",)

    def __init__(self, data: bytes) -> None:
        self._data = data

    def result(self) -> bytes:
        return self._data


class _BinaryPipelinedOp(PipelinedOp):
    """Zero-thread-pool full-duplex in-flight binary DAP operation with NACK/timeout retry."""

    __slots__ = ("_cmd", "_seq", "_trimmed", "_lock", "_event", "_status", "_payload", "_complete", "_reply",
                 "_rx_corrupt", "retry_count")

    def __init__(self, cmd: int, seq: int, trimmed: bytes) -> None:
        self._cmd = cmd
        self._seq = seq
        self._trimmed = trimmed
        self._lock = threading.Lock()
        self._event = threading.Event()
        self._status: Optional[int] = None
        self.retry_count = 0
        self._rx_corrupt = False
        self._payload: bytes = b""
        self._complete = threading.Event()
        self._reply = b""

    def deliver(self, status: int, payload: bytes, *, rx_corrupt: bool = False) -> None:
        with self._lock:
            if self._event.is_set() and self._status != BIN_STATUS_CRC_ERR:
                return
            self._status = status
            self._rx_corrupt = rx_corrupt
            self._payload = payload
            self._event.set()

    def prepare_retry(self) -> bool:
        with self._lock:
            if self._status is not None and self._status != BIN_STATUS_CRC_ERR:
                return False
            self.retry_count += 1
            self._event.clear()
            self._status = None
            return True

    def finish(self, reply: bytes) -> None:
        self._reply = reply
        self._complete.set()

    def result(self) -> bytes:
        self._complete.wait()
        return self._reply


class DapBackend:
    """Abstract CMSIS-DAP command backend."""

    def __init__(self) -> None:
        self._target_lock = threading.Lock()
        self._target_owner: Optional[DapSession] = None

    @property
    def packet_size(self) -> int:
        return DAP_PACKET_SIZE

    @property
    def packet_count(self) -> int:
        return 1

    def get_serial_number(self) -> str:
        return "NEARDAP-0001"

    def exchange(self, request: bytes) -> bytes:
        raise NotImplementedError

    def submit_async(self, request: bytes) -> PipelinedOp:
        return _CompletedOp(self.exchange(request))

    @property
    def supports_stream(self) -> bool:
        return False

    def set_stream_callback(self, callback: Optional[Callable[[int, bytes, int], None]]) -> None:
        pass

    def stream_ctrl_raw(self, payload: bytes, timeout_s: float = 2.0) -> bytes:
        raise RuntimeError("Autonomous streaming is not supported by this backend.")

    def stop_stream_if_active(self) -> None:
        pass

    def _track_stream_reply(self, subcmd: int, rsp: bytes, was_active: bool) -> None:
        if subcmd == STREAM_SUBCMD_START:
            if len(rsp) >= STREAM_START_RSP_SIZE and rsp[0] == subcmd:
                if rsp[1] == STREAM_STATUS_OK:
                    self._active_stream_sid = struct.unpack_from("<H", rsp, 8)[0]
                    if hasattr(self, "_stream_stop_pending_verify"):
                        self._stream_stop_pending_verify = False
                else:
                    self._stream_active = was_active
        elif subcmd == STREAM_SUBCMD_STOP and len(rsp) >= STREAM_STATS_RSP_SIZE:
            stats = parse_stream_target_stats(rsp)
            sid_matches = (
                self._active_stream_sid is None
                or (bool(stats["session_id"]) and stats["session_id"] == self._active_stream_sid)
            )
            if (
                stats["subcmd"] == subcmd
                and stats["status"] == STREAM_STATUS_OK
                and not stats["running"]
                and sid_matches
            ):
                self._stream_active = False
                self._active_stream_sid = None
                if hasattr(self, "_stream_stop_pending_verify"):
                    self._stream_stop_pending_verify = False

    def disconnect_target(self) -> None:
        try:
            self.exchange(bytes([0x03]))  # ID_DAP_Disconnect
        except Exception:
            pass

    def close(self) -> None:
        pass


class DapSession:
    """Arbitrate target access across all frontends using a backend."""

    def __init__(self, backend: DapBackend) -> None:
        self.backend = backend

    def claim_target(self) -> bool:
        with self.backend._target_lock:
            if self.backend._target_owner not in (None, self):
                return False
            self.backend._target_owner = self
            return True

    def owns_target(self) -> bool:
        with self.backend._target_lock:
            return self.backend._target_owner is self

    def submit(self, request: bytes) -> PipelinedOp:
        command = request[0]
        if command in (0x03, 0x07) and not self.owns_target():
            return _CompletedOp(b"\x03\x00" if command == 0x03 else b"")
        if command != 0x00 and not self.claim_target():
            return _CompletedOp(_dap_error_reply(request))
        return self.backend.submit_async(request)

    def close(self, stop_stream: bool = False) -> None:
        if not self.owns_target():
            return
        try:
            try:
                if stop_stream:
                    self.backend.stop_stream_if_active()
            finally:
                self.backend.disconnect_target()
        finally:
            with self.backend._target_lock:
                self.backend._target_owner = None


class MockDapBackend(DapBackend):
    """In-memory CMSIS-DAP v2.1.2 simulator for offline protocol testing."""

    def __init__(
        self,
        serial_number: str = "NEARDAP-MOCK01",
        packet_size: int = DAP_PACKET_SIZE,
        packet_count: int = DAP_DEFAULT_PACKET_COUNT,
    ) -> None:
        super().__init__()
        self._serial = serial_number
        self._packet_size = packet_size
        self._packet_count = packet_count
        self._lock = threading.Lock()
        self.commands_seen: list[bytes] = []
        self._stream_lock = threading.Lock()
        self._stream_callback: Optional[Callable[[int, bytes, int], None]] = None
        self._stream_stop_ev = threading.Event()
        self._stream_thread: Optional[threading.Thread] = None
        self._stream_active = False
        self._stream_session_id = 0
        self._stream_var_count = 0
        self._stream_samples_captured = 0
        self._stream_batches_sent = 0
        self._stream_start_ts_us = 0
        self._stream_last_ts_us = 0
        self._mock_mem: dict[int, int] = {}

    @property
    def supports_stream(self) -> bool:
        return True

    def set_stream_callback(self, callback: Optional[Callable[[int, bytes, int], None]]) -> None:
        self._stream_callback = callback

    def _emit_mock_batch(
        self,
        session_id: int,
        frame_seq: int,
        first_idx: int,
        base_ts_us: int,
        step_us: int,
        sample_count: int,
        var_sizes: Tuple[int, ...],
        delta_ts: bool,
        is_final: bool,
    ) -> None:
        record_bytes = (2 if delta_ts else 4) + sum(var_sizes)
        flags = (STREAM_BATCH_FLAG_DELTA_TS if delta_ts else 0) | (STREAM_BATCH_FLAG_FINAL if is_final else 0)
        body = bytearray(
            struct.pack(
                "<BBHIIQHBB",
                STREAM_PROTO_VERSION,
                flags,
                session_id,
                frame_seq,
                first_idx,
                base_ts_us,
                sample_count,
                record_bytes,
                len(var_sizes),
            )
        )
        size_fmt = {1: "B", 2: "H", 4: "I"}
        rec_fmt = struct.Struct("<" + ("H" if delta_ts else "I") + "".join(size_fmt[s] for s in var_sizes))
        for i in range(sample_count):
            sample_idx = first_idx + i
            ts_field = (0 if i == 0 else min(65535, step_us)) if delta_ts else ((base_ts_us + i * step_us) & 0xFFFFFFFF)
            vals = tuple(((sample_idx + v) & ((1 << (8 * sz)) - 1)) for v, sz in enumerate(var_sizes))
            body.extend(rec_fmt.pack(ts_field, *vals))
        cb = self._stream_callback
        if cb is not None:
            cb(frame_seq & 0xFFFF, bytes(body), time.perf_counter_ns())

    def _mock_stream_stats_rsp(self, subcmd: int, status: int = STREAM_STATUS_OK) -> bytes:
        return struct.pack(
            "<BBBBHHIIIIIIIIIIQQ",
            subcmd,
            status,
            1 if self._stream_active else 0,
            self._stream_var_count,
            self._stream_session_id,
            0,
            self._stream_samples_captured,
            0,
            self._stream_batches_sent,
            self._stream_batches_sent,
            0,
            0,
            15 if self._stream_samples_captured else 0,
            20 if self._stream_samples_captured else 0,
            17 if self._stream_samples_captured else 0,
            0,
            self._stream_start_ts_us,
            self._stream_last_ts_us,
        )

    def _stop_mock_stream_locked(self) -> None:
        self._stream_stop_ev.set()
        thread = self._stream_thread
        self._stream_thread = None
        if thread is not None and thread.is_alive():
            self._stream_lock.release()
            try:
                thread.join(timeout=1.0)
            finally:
                self._stream_lock.acquire()
        self._stream_active = False

    def stream_ctrl_raw(self, payload: bytes, timeout_s: float = 2.0) -> bytes:
        del timeout_s
        if not payload:
            return bytes([0x00, STREAM_STATUS_PARAM_ERR])
        subcmd = payload[0]
        with self._stream_lock:
            if subcmd == STREAM_SUBCMD_START:
                if len(payload) < 24:
                    return bytes([subcmd, STREAM_STATUS_PARAM_ERR]) + b"\x00" * (STREAM_START_RSP_SIZE - 2)
                ver, flags, var_count = payload[1], payload[2], payload[3]
                rate_hz, _swd_hz, max_batch_bytes, max_flush_ms = struct.unpack_from("<IIHH", payload, 4)
                if (
                    ver != STREAM_PROTO_VERSION
                    or not 1 <= var_count <= STREAM_MAX_VARS
                    or not 1 <= rate_hz <= 100_000
                    or len(payload) < 24 + var_count * 8
                ):
                    return bytes([subcmd, STREAM_STATUS_PARAM_ERR]) + b"\x00" * (STREAM_START_RSP_SIZE - 2)
                if max_batch_bytes == 0:
                    max_batch_bytes = BIN_STREAM_DEFAULT_BATCH_BYTES
                if not 64 <= max_batch_bytes <= BIN_STREAM_MAX_PAYLOAD:
                    return bytes([subcmd, STREAM_STATUS_PARAM_ERR]) + b"\x00" * (STREAM_START_RSP_SIZE - 2)
                sizes_list: list[int] = []
                for i in range(var_count):
                    sz = payload[24 + i * 8 + 4]
                    if sz not in (1, 2, 4):
                        return bytes([subcmd, STREAM_STATUS_PARAM_ERR]) + b"\x00" * (STREAM_START_RSP_SIZE - 2)
                    sizes_list.append(sz)
                var_sizes = tuple(sizes_list)
                delta_ts = bool(flags & STREAM_FLAG_DELTA_TS)
                record_bytes = (2 if delta_ts else 4) + sum(var_sizes)
                samples_per_batch = (max_batch_bytes - STREAM_BATCH_HDR_SIZE) // record_bytes
                if samples_per_batch < 1:
                    return bytes([subcmd, STREAM_STATUS_PARAM_ERR]) + b"\x00" * (STREAM_START_RSP_SIZE - 2)

                self._stop_mock_stream_locked()
                self._stream_session_id = (self._stream_session_id + 1) & 0xFFFF or 1
                session_id = self._stream_session_id
                self._stream_var_count = var_count
                self._stream_samples_captured = 0
                self._stream_batches_sent = 0
                self._stream_start_ts_us = 1_000_000
                self._stream_last_ts_us = 1_000_000
                self._stream_active = True
                self._stream_stop_ev.clear()

                step_us = max(1, int(round(1_000_000 / rate_hz)))
                batch_interval_s = max(0.005, min(0.05, (samples_per_batch * step_us) / 1e6, (max_flush_ms or 20) / 1000.0))

                def _worker() -> None:
                    fseq = 0
                    first_idx = 0
                    cur_ts = self._stream_start_ts_us
                    while not self._stream_stop_ev.is_set():
                        self._emit_mock_batch(
                            session_id,
                            fseq,
                            first_idx,
                            cur_ts,
                            step_us,
                            samples_per_batch,
                            var_sizes,
                            delta_ts,
                            is_final=False,
                        )
                        fseq += 1
                        first_idx += samples_per_batch
                        cur_ts += samples_per_batch * step_us
                        self._stream_samples_captured = first_idx
                        self._stream_batches_sent = fseq
                        self._stream_last_ts_us = cur_ts - step_us
                        if self._stream_stop_ev.wait(timeout=batch_interval_s):
                            break
                    self._emit_mock_batch(
                        session_id,
                        fseq,
                        first_idx,
                        cur_ts,
                        step_us,
                        1,
                        var_sizes,
                        delta_ts,
                        is_final=True,
                    )
                    self._stream_samples_captured = first_idx + 1
                    self._stream_batches_sent = fseq + 1
                    self._stream_last_ts_us = cur_ts

                self._stream_thread = threading.Thread(target=_worker, name="near-dap-mock-stream", daemon=True)
                self._stream_thread.start()
                batch_bytes = STREAM_BATCH_HDR_SIZE + samples_per_batch * record_bytes
                return struct.pack(
                    "<BBBBHHHHIIIII",
                    subcmd,
                    STREAM_STATUS_OK,
                    record_bytes,
                    0,
                    samples_per_batch,
                    batch_bytes,
                    session_id,
                    0,
                    0x6BA02477,
                    40_000_000,
                    max(24, int(round(40_000_000 / rate_hz))),
                    rate_hz * 1000,
                    0x23000002,
                )
            if subcmd == STREAM_SUBCMD_STOP:
                self._stop_mock_stream_locked()
                return self._mock_stream_stats_rsp(subcmd, STREAM_STATUS_OK)
            if subcmd == STREAM_SUBCMD_STATS:
                return self._mock_stream_stats_rsp(subcmd, STREAM_STATUS_OK)
            if subcmd == STREAM_SUBCMD_MEM_OP:
                if len(payload) < 12:
                    return struct.pack("<BBBBII", subcmd, STREAM_STATUS_PARAM_ERR, 0, 0, 0, 0)
                op, size, _ap, addr, val = struct.unpack_from("<BBBII", payload, 1)
                if op not in (STREAM_MEM_OP_READ, STREAM_MEM_OP_WRITE) or size not in (1, 2, 4):
                    return struct.pack("<BBBBII", subcmd, STREAM_STATUS_PARAM_ERR, size, 0, addr, 0)
                if not self._stream_active:
                    return struct.pack("<BBBBII", subcmd, STREAM_STATUS_BUSY, size, 0, addr, 0)
                mask = (1 << (size * 8)) - 1
                if op == STREAM_MEM_OP_WRITE:
                    self._mock_mem[addr] = val & mask
                    return struct.pack("<BBBBII", subcmd, STREAM_STATUS_OK, size, 1, addr, val & mask)
                read_val = self._mock_mem.get(addr, 0) & mask
                return struct.pack("<BBBBII", subcmd, STREAM_STATUS_OK, size, 1, addr, read_val)
            return bytes([subcmd, STREAM_STATUS_PARAM_ERR])

    def stop_stream_if_active(self) -> None:
        with self._stream_lock:
            if self._stream_active or self._stream_thread is not None:
                self._stop_mock_stream_locked()

    def close(self) -> None:
        self.stop_stream_if_active()

    @property
    def packet_size(self) -> int:
        return self._packet_size

    @property
    def packet_count(self) -> int:
        return self._packet_count

    def get_serial_number(self) -> str:
        return self._serial

    def exchange(self, request: bytes) -> bytes:
        trimmed = request[: dap_command_length(request, self._packet_size)]
        with self._lock:
            self.commands_seen.append(trimmed)
        if not trimmed:
            return bytes([0xFF])
        cmd = trimmed[0]
        if cmd == 0x07:
            return b""
        if self._stream_active and cmd != 0x00:
            return bytes([0xFF])
        if cmd == 0x00 and len(trimmed) == 2:  # DAP_Info
            info_id = trimmed[1]
            if info_id == 0x01:
                val = b"Near-DAP\x00"
                return bytes([0x00, len(val)]) + val
            if info_id == 0x02:
                val = b"E528H CMSIS-DAP\x00"
                return bytes([0x00, len(val)]) + val
            if info_id == 0x03:
                val = self._serial.encode("ascii") + b"\x00"
                return bytes([0x00, len(val)]) + val
            if info_id == 0x04:
                val = b"2.1.2\x00"
                return bytes([0x00, len(val)]) + val
            if info_id == 0x09:
                return bytes([0x00, len(DAP_PRODUCT_FW_VERSION)]) + DAP_PRODUCT_FW_VERSION
            if info_id == 0xF0:
                return bytes([0x00, 0x02, 0x01, 0x00])
            if info_id == 0xFE:
                return bytes([0x00, 0x01, self._packet_count & 0xFF])
            if info_id == 0xFF:
                return bytes([0x00, 0x02, self._packet_size & 0xFF, (self._packet_size >> 8) & 0xFF])
            return bytes([0x00, 0x00])
        if cmd == 0x01:
            return bytes([0x01, 0x00])
        if cmd == 0x02 and len(trimmed) == 2:
            port = trimmed[1] if trimmed[1] in (0, 1) else 0
            return bytes([0x02, 0x01 if port in (0, 1) else 0x00])
        if cmd == 0x03:
            return bytes([0x03, 0x00])
        if cmd in (0x04, 0x08, 0x09, 0x11, 0x12, 0x13):
            return bytes([cmd, 0x00])
        if cmd == 0x0A:
            return bytes([0x0A, 0x00, 0x00])
        if cmd == 0x10:
            return bytes([0x10, 0x83])
        if cmd == 0x05 and len(trimmed) >= 4:
            if trimmed[2] == 1 and trimmed[3] == 0x02:
                return bytes([0x05, 0x01, 0x01]) + struct.pack("<I", 0x6BA02477)
            return bytes([0x05, 0x00, 0x01])
        if cmd == 0x06 and len(trimmed) >= 5:
            count = struct.unpack_from("<H", trimmed, 2)[0]
            op = trimmed[4]
            if (op & 0x02) != 0:
                if 4 + 4 * count <= self._packet_size:
                    words = b"".join(struct.pack("<I", 0xA0000000 + i) for i in range(count))
                    return struct.pack("<BHB", 0x06, count, 0x01) + words
                return bytes([0xFF])
            if len(trimmed) == 5 + 4 * count:
                return struct.pack("<BHB", 0x06, count, 0x01)
            return bytes([0xFF])
        return bytes([0xFF])


class SerialDapBackend(DapBackend):
    """Full-duplex pipelined CMSIS-DAP backend over E528H high-speed binary UART (or legacy AT)."""

    MODE_RE = re.compile(r"^\+E5MODE:(IDLE|WIRED|SLE|WIFI)$")
    PEER_RE = re.compile(r"^\+E5PEER:(ANY|[0-9A-F]{12})$")
    SCAN_RE = re.compile(r"^\+E5SCAN:([0-9A-F]{12}),(-?\d+),(ANY|[0-9A-F]{12}),(\d+)$")
    BIN_OK_RE = re.compile(r"^\+E5BIN:OK,(\d+),(\d+)$")

    def __init__(
        self,
        port: str,
        wireless: bool = True,
        baudrate: int = 115200,
        high_baud: Optional[int] = None,
        sle_interval: int = DEFAULT_SLE_INTERVAL,
        link_wait_s: float = 6.0,
        verbose: bool = False,
        port_factory: Optional[Callable[..., object]] = None,
        peer: Optional[str] = None,
        peer_save: bool = False,
        unpair: bool = False,
    ) -> None:
        super().__init__()
        if peer is not None:
            self._requested_peer_set = True
            self._requested_peer = normalize_sle_mac(peer)
        else:
            if peer_save:
                raise ValueError("peer_save requires peer to be specified")
            self._requested_peer_set = False
            self._requested_peer = None
        self._peer_save = bool(peer_save)
        self._unpair_on_start = bool(unpair)
        self.port_name = port
        self.wireless = wireless
        self.at_baudrate = baudrate
        self.high_baud = (DEFAULT_HIGH_BAUD if wireless else DEFAULT_WIRED_HIGH_BAUD) if high_baud is None else high_baud
        self.target_sle_interval = sle_interval
        self.verbose = verbose

        self._at_lock = threading.Lock()
        self._submit_lock = threading.Lock()
        self._retry_window = threading.Condition(self._submit_lock)
        self._retry_tail: Optional[_BinaryPipelinedOp] = None
        self._tx_lock = threading.Lock()
        self._tx_cond = threading.Condition()
        self._tx_queue: Deque[bytes] = collections.deque()
        self._tx_stop = threading.Event()
        self._tx_thread: Optional[threading.Thread] = None
        self._pending_lock = threading.Lock()
        self._pending: dict[Tuple[int, int], _BinaryPipelinedOp] = {}
        self._inflight_sem = threading.Semaphore(8)
        self._resolve_q: "queue.Queue[Optional[_BinaryPipelinedOp]]" = queue.Queue()
        self._resolve_stop = threading.Event()
        self._resolve_thread: Optional[threading.Thread] = None

        self._next_tag = 0
        self._next_seq = 1
        self._serial_number = "NEARDAP-0001"
        self._binary_mode = False
        self._binary_version = 0
        self._mode_select = False
        self._packet_size = DAP_HID_PACKET_SIZE
        self._packet_count = 1
        self._bin_rx_buf = bytearray()
        self._rx_stop = threading.Event()
        self._rx_thread: Optional[threading.Thread] = None
        self._stream_cond = threading.Condition()
        self._stream_queue: Deque[Tuple[int, bytes, int]] = collections.deque()
        self._stream_max_queue = 512
        self._stream_callback: Optional[Callable[[int, bytes, int], None]] = None
        self._stream_var_sizes: Optional[Tuple[int, ...]] = None
        self._stream_ctrl_lock = threading.Lock()
        self._active_stream_sid: Optional[int] = None
        self._stream_active = False
        self._stream_stop_pending_verify = False
        self._stream_rx_frames = 0
        self._stream_rx_bytes = 0
        self._stream_crc_errors = 0
        self._stream_queue_drops = 0
        self.last_status: Optional[dict] = None
        self.last_disconnect_confirmed: Optional[bool] = None
        self.last_disconnect_synthetic: bool = False
        self.last_exit_ack: Optional[bool] = None
        self.last_exit_status: Optional[int] = None
        self.last_stream_stop_reconciled: bool = False

        initial_baud = self.high_baud if self.high_baud > 0 else baudrate
        factory = port_factory if port_factory is not None else Win32SerialPort
        self._serial = factory(port, baudrate=initial_baud)
        try:
            self._setup_session(link_wait_s)
        except Exception:
            self._stop_tx_thread()
            self._stop_rx_thread()
            self._serial.close()
            raise
        if not self._binary_mode:
            self._inflight_sem = threading.Semaphore(1)
        self._resolve_thread = threading.Thread(target=self._resolve_uart_ops, name="near-dap-uart-ops", daemon=True)
        self._resolve_thread.start()

    @property
    def packet_size(self) -> int:
        return self._packet_size

    @property
    def packet_count(self) -> int:
        return self._packet_count

    @property
    def binary_mode(self) -> bool:
        return self._binary_mode

    @property
    def supports_stream(self) -> bool:
        return bool(self._binary_mode and (self.last_status is None or self.last_status.get("stream_supported", True)))

    def _alloc_seq(self) -> int:
        with self._pending_lock:
            seq = self._next_seq
            self._next_seq = (self._next_seq + 1) & 0xFFFF
            if self._next_seq == 0:
                self._next_seq = 1
            return seq

    # -- Background overlapped RX & coalescing TX dispatchers (active while _binary_mode=True) --
    def _start_tx_thread(self) -> None:
        if self._tx_thread is not None and self._tx_thread.is_alive():
            return
        self._tx_stop.clear()
        self._tx_thread = threading.Thread(target=self._bin_tx_loop, name="near-dap-tx", daemon=True)
        self._tx_thread.start()

    def _stop_tx_thread(self) -> None:
        self._tx_stop.set()
        with self._tx_cond:
            self._tx_queue.clear()
            self._tx_cond.notify_all()
        if hasattr(self._serial, "cancel_io"):
            try:
                self._serial.cancel_io()
            except Exception:
                pass
        if self._tx_thread is not None and self._tx_thread.is_alive():
            self._tx_thread.join(timeout=0.5)
        self._tx_thread = None

    def _enqueue_bin_tx(self, frame: bytes) -> None:
        if self._tx_thread is not None and self._tx_thread.is_alive() and not self._tx_stop.is_set():
            with self._tx_cond:
                self._tx_queue.append(frame)
                self._tx_cond.notify()
            return
        with self._tx_lock:
            self._serial.write(frame)

    def _bin_tx_loop(self) -> None:
        max_coalesce = 4096
        while True:
            with self._tx_cond:
                while not self._tx_queue and not self._tx_stop.is_set():
                    self._tx_cond.wait(timeout=0.2)
                if self._tx_stop.is_set():
                    break
                first = self._tx_queue.popleft()
                if not self._tx_queue:
                    blob = first
                else:
                    parts = [first]
                    total = len(first)
                    while self._tx_queue and total + len(self._tx_queue[0]) <= max_coalesce:
                        nxt = self._tx_queue.popleft()
                        parts.append(nxt)
                        total += len(nxt)
                    blob = b"".join(parts)
            try:
                with self._tx_lock:
                    self._serial.write(blob)
            except OSError:
                if self._tx_stop.is_set():
                    break
                time.sleep(0.005)

    def _start_rx_thread(self) -> None:
        if self._rx_thread is not None and self._rx_thread.is_alive():
            return
        self._rx_stop.clear()
        self._rx_thread = threading.Thread(target=self._bin_rx_loop, name="near-dap-rx", daemon=True)
        self._rx_thread.start()

    def _stop_rx_thread(self) -> None:
        self._rx_stop.set()
        if hasattr(self._serial, "cancel_io"):
            try:
                self._serial.cancel_io()
            except Exception:
                pass
        if self._rx_thread is not None and self._rx_thread.is_alive():
            self._rx_thread.join(timeout=0.5)
        self._rx_thread = None

    def _notify_rx_corrupt(self, r_type: int, r_seq: int) -> None:
        if r_type == BIN_CMD_STREAM_DATA:
            self._stream_crc_errors += 1
            return
        if r_type not in (BIN_CMD_DAP_SLE, BIN_CMD_DAP_WIRED, BIN_CMD_STREAM_CTRL_SLE, BIN_CMD_STREAM_CTRL_WIRED):
            return
        with self._pending_lock:
            op = self._pending.get((r_type, r_seq))
        if op is not None:
            op.deliver(BIN_STATUS_CRC_ERR, b"", rx_corrupt=True)

    def _on_stream_data(self, seq: int, payload: bytes) -> None:
        rx_ns = time.perf_counter_ns()
        self._stream_rx_frames += 1
        self._stream_rx_bytes += len(payload)
        cb = self._stream_callback
        if cb is not None:
            cb(seq, payload, rx_ns)
            return
        with self._stream_cond:
            if len(self._stream_queue) >= self._stream_max_queue:
                self._stream_queue.popleft()
                self._stream_queue_drops += 1
            self._stream_queue.append((seq, payload, rx_ns))
            self._stream_cond.notify()

    def _bin_rx_loop(self) -> None:
        buf = self._bin_rx_buf
        last_data = 0.0
        while not self._rx_stop.is_set():
            try:
                chunk = self._serial.read_some(16384)
            except OSError:
                if self._rx_stop.is_set():
                    break
                time.sleep(0.005)
                continue
            if chunk:
                buf.extend(chunk)
                last_data = time.monotonic()
            elif not buf or time.monotonic() - last_data < 0.040:
                continue
            while True:
                parsed = pop_bin_frame(buf, max_payload=BIN_STREAM_MAX_PAYLOAD,
                                       on_crc_fail=self._notify_rx_corrupt, expired=not chunk)
                if parsed is None:
                    break
                r_type, r_status, r_seq, r_payload = parsed
                if r_type == BIN_CMD_STREAM_DATA:
                    self._on_stream_data(r_seq, r_payload)
                    continue
                with self._pending_lock:
                    op = self._pending.get((r_type, r_seq))
                if op is not None:
                    op.deliver(r_status, r_payload)

    def _bin_command_sync_init(
        self,
        msg_type: int,
        payload: bytes = b"",
        timeout_s: float = 1.5,
    ) -> Optional[Tuple[int, bytes]]:
        seq = self._alloc_seq()
        max_payload = max(DAP_PACKET_SIZE, self._packet_size)
        frame = encode_bin_frame(msg_type, seq, payload, max_payload=max_payload)
        self._serial.write(frame)
        deadline = time.monotonic() + timeout_s
        while True:
            parsed = pop_bin_frame(self._bin_rx_buf, max_payload=max_payload)
            if parsed is not None:
                r_type, r_status, r_seq, r_payload = parsed
                if r_type == msg_type and r_seq == seq:
                    return (r_status, r_payload)
                continue
            if time.monotonic() >= deadline:
                return None
            chunk = self._serial.read_some(2048)
            if chunk:
                self._bin_rx_buf.extend(chunk)

    def _bin_command_active(
        self,
        msg_type: int,
        payload: bytes = b"",
        timeout_s: float = 1.0,
        seq: Optional[int] = None,
    ) -> Optional[Tuple[int, bytes]]:
        with self._submit_lock:
            use_seq = self._alloc_seq() if seq is None else seq
            op = _BinaryPipelinedOp(msg_type, use_seq, payload)
            key = (msg_type, use_seq)
            with self._pending_lock:
                self._pending[key] = op
            try:
                frame = encode_bin_frame(msg_type, use_seq, payload, max_payload=max(DAP_PACKET_SIZE, self._packet_size))
                self._enqueue_bin_tx(frame)
            except Exception:
                with self._pending_lock:
                    self._pending.pop(key, None)
                raise
        try:
            deadline = time.monotonic() + timeout_s
            if not op._event.wait(timeout=timeout_s):
                return None
            # The pipelined resolver has its own retry budget. For a direct v2
            # wired request, ask for the cached reply once, with the same seq.
            # Do not turn a device NACK or a control command into a replay.
            if (op._rx_corrupt and msg_type == BIN_CMD_DAP_WIRED and self._binary_version >= 2
                    and not self._rx_stop.is_set() and time.monotonic() < deadline and op.prepare_retry()):
                self._enqueue_bin_tx(frame)
                if not op._event.wait(timeout=max(0.0, deadline - time.monotonic())):
                    return None
            return (op._status, op._payload) if op._status is not None else None
        finally:
            with self._pending_lock:
                self._pending.pop(key, None)

    def _probe_binary_init(self, timeout_s: float = 0.12) -> Optional[dict]:
        self._bin_rx_buf.clear()
        self._serial.flush_input()
        for _ in range(2):
            res = self._bin_command_sync_init(BIN_CMD_PING, b"", timeout_s=timeout_s)
            if res is not None and res[0] == BIN_STATUS_OK and len(res[1]) >= BIN_STATUS_PAYLOAD_SIZE:
                return parse_bin_status(res[1])
        return None

    def _query_stat_unlocked(self, timeout_s: float = 0.6) -> Optional[dict]:
        self._serial.write(b"AT+E5STAT?\r\n")
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            line = self._serial.readline(min(0.2, max(0.03, deadline - time.monotonic())))
            if line is None:
                continue
            stat = parse_at_stat_line(line)
            if stat is not None:
                return stat
            if line == "ERROR":
                return None
        return None

    def _set_mode_unlocked(self, mode: str, timeout_s: float = 1.5) -> Optional[str]:
        self._serial.write(f"AT+E5MODE={mode}\r\n".encode("ascii"))
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            line = self._serial.readline(min(0.2, max(0.03, deadline - time.monotonic())))
            if line is None:
                continue
            m = self.MODE_RE.match(line)
            if m:
                return m.group(1)
            if line == "ERROR":
                return None
        return None

    def _set_peer_unlocked(
        self,
        mac: Optional[str],
        persist: bool = False,
        timeout_s: float = 2.0,
    ) -> Optional[str]:
        target = "ANY" if mac is None else mac
        suffix = ",SAVE" if persist else ""
        self._serial.write(f"AT+E5PEER={target}{suffix}\r\n".encode("ascii"))
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            line = self._serial.readline(min(0.2, max(0.03, deadline - time.monotonic())))
            if line is None:
                continue
            m = self.PEER_RE.match(line)
            if m:
                return m.group(1)
            if line == "ERROR":
                return None
        return None

    def _unpair_unlocked(self, timeout_s: float = 2.5) -> Optional[str]:
        self._serial.write(b"AT+E5PEER=UNPAIR\r\n")
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            line = self._serial.readline(min(0.2, max(0.03, deadline - time.monotonic())))
            if line is None:
                continue
            m = self.PEER_RE.match(line)
            if m:
                return m.group(1)
            if line == "OK":
                return "ANY"
            if line == "ERROR":
                return None
        return None

    def _enter_binary_from_at(self, target_baud: int) -> Optional[dict]:
        self._serial.write(f"AT+E5BIN={target_baud}\r\n".encode("ascii"))
        deadline = time.monotonic() + 0.8
        accepted_baud: Optional[int] = None
        while time.monotonic() < deadline:
            line = self._serial.readline(min(0.15, max(0.03, deadline - time.monotonic())))
            if line is None:
                continue
            m = self.BIN_OK_RE.match(line)
            if m:
                accepted_baud = int(m.group(1))
                break
            if line == "ERROR":
                return None
        if accepted_baud is None:
            return None

        time.sleep(0.05)
        self._serial.set_baudrate(accepted_baud)
        self._bin_rx_buf.clear()
        ping_deadline = time.monotonic() + 0.8
        while time.monotonic() < ping_deadline:
            res = self._bin_command_sync_init(BIN_CMD_PING, b"", timeout_s=0.12)
            if res is not None and res[0] == BIN_STATUS_OK and len(res[1]) >= BIN_STATUS_PAYLOAD_SIZE:
                return parse_bin_status(res[1])
            time.sleep(0.02)
        return None

    def _new_binary_session(self, status: dict, *, active: bool = False) -> None:
        # Each boundary needs a fresh nonce. Only retries of that boundary
        # share it. Once the RX thread runs, it owns the UART reader.
        command = self._bin_command_active if active else self._bin_command_sync_init
        nonce = os.urandom(8)
        features = status.get("features") or 0
        payload = nonce
        if not self.wireless and features & FW_FEAT_WIRED_SESSION_PAUSE:
            payload += bytes([BIN_SESSION_FLAG_WIRED])
        elif (
            self.wireless
            and (status.get("board_mode") == "SLE" or (self._binary_version < 4 and status.get("active_role") == "HOST"))
            and features & FW_FEAT_SLE_RX_DMA
            and status["baudrate"] == 2000000
        ):
            payload += bytes([BIN_SESSION_FLAG_SLE_RX_DMA])
        for attempt in range(3):
            res = command(BIN_CMD_NEW_SESSION, payload, timeout_s=1.5)
            if res == (BIN_STATUS_OK, nonce):
                return
            if res is not None and res[0] == BIN_STATUS_PARAM_ERR and len(payload) > len(nonce):
                payload = nonce
            elif res is not None and res[0] == BIN_STATUS_BUSY and attempt < 2:
                time.sleep(0.05)
        raise OSError("Near-DAP did not acknowledge the new binary session")

    def _setup_session(self, link_wait_s: float) -> None:
        status_dict: Optional[dict] = None

        if self.high_baud > 0:
            status_dict = self._probe_binary_init(timeout_s=0.10)
            if status_dict is not None and status_dict["proto_ver"] < 2:
                # Legacy firmware resets its cache only when changing UART mode.
                res = self._bin_command_sync_init(BIN_CMD_EXIT_BIN, timeout_s=0.5)
                if res != (BIN_STATUS_OK, b""):
                    raise OSError("Could not reset the existing Near-DAP binary session")
                time.sleep(0.05)
                status_dict = None
            if status_dict is not None:
                self._binary_mode = True
                self._packet_size = status_dict["packet_size"]
                self._packet_count = DAP_DEFAULT_PACKET_COUNT if status_dict.get("pipelined") else 1
                self._serial_number = f"NEARDAP-{status_dict['local_mac']}"
                if self.verbose:
                    print(f"[Near-DAP] Reattached to existing binary session @ {status_dict['baudrate']} baud")

        if not self._binary_mode:
            self._serial.set_baudrate(self.at_baudrate)
            self._serial.write(b"\r\n")
            time.sleep(0.02)
            self._serial.flush_input()
            at_status = self._query_stat_unlocked()
            if at_status is None:
                # If the board was left in binary mode at another baudrate, the 115200 AT traffic
                # above triggers framing-error auto-fallback back to 115200 AT.
                time.sleep(0.08)
                self._serial.flush_input()
                at_status = self._query_stat_unlocked()
            if at_status is not None:
                local_mac = at_status["local_mac"]
                self._serial_number = f"NEARDAP-{local_mac}"
                print(
                    f"[Near-DAP] Board on {self.port_name}: mode={at_status['board_mode']} "
                    f"link={at_status['link_state']} local={local_mac} peer={at_status['peer_mac'] or 'NONE'}"
                )
                if self.wireless and at_status["board_mode"] != "SLE":
                    print(f"[Near-DAP] Switching {self.port_name} to SLE mode...")
                    if self._set_mode_unlocked("SLE") == "SLE":
                        at_status = self._query_stat_unlocked() or at_status

            if self.high_baud > 0:
                status_dict = self._enter_binary_from_at(self.high_baud)
                if status_dict is None and self.high_baud > 921600:
                    # Auto-fallback from 2 Mbps to 921600 on marginal cables/bridges before AT fallback.
                    self._serial.set_baudrate(self.at_baudrate)
                    time.sleep(0.05)
                    self._serial.flush_input()
                    if self._query_stat_unlocked(timeout_s=0.3) is not None:
                        status_dict = self._enter_binary_from_at(921600)
                        if status_dict is not None:
                            print(
                                f"[Near-DAP] Binary mode @ {self.high_baud} unavailable; "
                                f"fell back to 921600 binary mode."
                            )
                if status_dict is not None:
                    self._binary_mode = True
                    self._packet_size = status_dict["packet_size"]
                    self._packet_count = DAP_DEFAULT_PACKET_COUNT if status_dict.get("pipelined") else 1
                    self._serial_number = f"NEARDAP-{status_dict['local_mac']}"
                else:
                    print(
                        f"[Near-DAP] Binary mode @ {self.high_baud} unavailable; falling back to 115200 AT mode."
                    )
                    self._serial.set_baudrate(self.at_baudrate)
                    self._packet_size = DAP_HID_PACKET_SIZE
                    self._packet_count = 1

        if self._binary_mode and status_dict is not None:
            self._binary_version = status_dict["proto_ver"]
            self._mode_select = self._binary_version == 4 and bool((status_dict.get("features") or 0) & FW_FEAT_MODE_SELECT)
            if self._binary_version >= 2:
                self._new_binary_session(status_dict)
                # Discard any partial frame preceding the acknowledged session boundary.
                self._bin_rx_buf.clear()
                status_dict = self._probe_binary_init(timeout_s=0.25) or status_dict
            self._start_tx_thread()
            self._start_rx_thread()
            if self._unpair_on_start:
                print(f"[Near-DAP] Clearing stored SLE pairings on {self.port_name}...")
                ok_u, st_u = self.unpair()
                if not ok_u:
                    raise OSError(f"Failed to clear SLE pairings (UNPAIR) on {self.port_name}")
                if st_u is not None:
                    status_dict = st_u
            if self._requested_peer_set:
                if self._requested_peer is not None and self._requested_peer == status_dict["local_mac"]:
                    raise ValueError(
                        f"Cannot pin {self.port_name} to its own SLE MAC ({self._requested_peer})"
                    )
                label = self._requested_peer or "ANY"
                save_note = " (saved to NV)" if self._peer_save else ""
                print(f"[Near-DAP] Setting SLE peer on {self.port_name} to {label}{save_note}...")
                ok_p, st_p = self.set_peer(self._requested_peer, persist=self._peer_save)
                if not ok_p:
                    raise OSError(f"Failed to configure SLE peer ({label}) on {self.port_name}")
                if st_p is not None:
                    status_dict = st_p
            if self.wireless and status_dict.get("board_mode") != "SLE" and (
                self._binary_version >= 4 or status_dict.get("active_role") != "HOST"
            ):
                if not self._mode_select:
                    raise OSError("Switching to SLE requires Near-DAP protocol v4 with MODE_SELECT")
                print(f"[Near-DAP] Switching {self.port_name} to SLE mode...")
                res = self._bin_command_active(
                    BIN_CMD_SET_MODE, bytes([BOARD_MODE_VALUES["SLE"]]), timeout_s=1.5
                )
                if res is None or res[0] != BIN_STATUS_OK or len(res[1]) < BIN_STATUS_PAYLOAD_SIZE:
                    raise OSError("Near-DAP did not acknowledge SLE mode")
                status_dict = parse_bin_status(res[1])
                if status_dict.get("board_mode") != "SLE":
                    raise OSError("Near-DAP did not switch to SLE mode")
                if (
                    self._binary_version >= 2
                    and status_dict["baudrate"] == 2000000
                    and (status_dict.get("features") or 0) & FW_FEAT_SLE_RX_DMA
                ):
                    self._new_binary_session(status_dict, active=True)
                    status_dict = self.query_status() or status_dict

            if self.wireless:
                deadline = time.monotonic() + link_wait_s
                while status_dict["link_state"] != "READY" and time.monotonic() < deadline:
                    time.sleep(0.08)
                    res = self._bin_command_active(BIN_CMD_PING, b"", timeout_s=0.25)
                    if res is not None and res[0] == BIN_STATUS_OK and len(res[1]) >= BIN_STATUS_PAYLOAD_SIZE:
                        status_dict = parse_bin_status(res[1])

                if status_dict["link_state"] == "READY":
                    if self._requested_peer is not None and status_dict["peer_mac"] != self._requested_peer:
                        raise OSError(
                            f"Connected to unexpected SLE target {status_dict['peer_mac']} "
                            f"(expected {self._requested_peer})"
                        )
                    phy_deadline = time.monotonic() + 0.35
                    while status_dict["tx_phy"] == "1M" and time.monotonic() < phy_deadline:
                        time.sleep(0.05)
                        res = self._bin_command_active(BIN_CMD_PING, b"", timeout_s=0.2)
                        if res is not None and res[0] == BIN_STATUS_OK and len(res[1]) >= BIN_STATUS_PAYLOAD_SIZE:
                            status_dict = parse_bin_status(res[1])
                    if (
                        status_dict.get("pipelined")
                        and self.target_sle_interval > 0
                        and status_dict["conn_interval"] != self.target_sle_interval
                    ):
                        ok_i, st_i = self.set_conn_interval(self.target_sle_interval)
                        if ok_i and st_i is not None:
                            status_dict = st_i
                    pipe_tag = f"pipe={self._packet_count}" if status_dict.get("pipelined") else "sync"
                    fw_tag = ""
                    if status_dict.get("fw_version"):
                        sha_part = f"/{status_dict['git_sha']}" if status_dict.get("git_sha") else ""
                        fw_tag = f", fw=v{status_dict['fw_version']}{sha_part}"
                    rssi_tag = (
                        f", rssi={status_dict['sle_rssi']}dBm"
                        if status_dict.get("sle_rssi") is not None and status_dict["sle_rssi"] < 0
                        else ""
                    )
                    pin_tag = (
                        f", pin={status_dict['pinned_mac'] or 'YES'}" if status_dict.get("peer_pinned") else ""
                    )
                    print(
                        f"[Near-DAP] Binary @ {status_dict['baudrate']} baud, pkt={status_dict['packet_size']}B ({pipe_tag}{fw_tag}) | "
                        f"SLE READY: {status_dict['local_mac']} <-> {status_dict['peer_mac']} "
                        f"(PHY={status_dict['tx_phy']}, MCS={status_dict['mcs']}, "
                        f"MTU={status_dict['mtu_size']}, intv={status_dict['conn_interval_ms']:.2f}ms{rssi_tag}{pin_tag})"
                    )
                else:
                    print(
                        f"[Near-DAP] Binary @ {status_dict['baudrate']} baud, pkt={status_dict['packet_size']}B | "
                        f"SLE link not ready yet (state={status_dict['link_state']}, target offline or still connecting)."
                    )
            else:
                fw_tag = ""
                if status_dict.get("fw_version"):
                    sha_part = f"/{status_dict['git_sha']}" if status_dict.get("git_sha") else ""
                    fw_tag = f", fw=v{status_dict['fw_version']}{sha_part}"
                print(
                    f"[Near-DAP] Binary wired @ {status_dict['baudrate']} baud, "
                    f"pkt={status_dict['packet_size']}B, local={status_dict['local_mac']}{fw_tag}"
                )
            self.last_status = status_dict
        else:
            if self._unpair_on_start:
                print(f"[Near-DAP] Clearing stored SLE pairings on {self.port_name}...")
                if self._unpair_unlocked() is None:
                    raise OSError(f"Failed to clear SLE pairings (AT+E5PEER=UNPAIR) on {self.port_name}")
            if self._requested_peer_set:
                if (
                    self._requested_peer is not None
                    and at_status is not None
                    and self._requested_peer == at_status["local_mac"]
                ):
                    raise ValueError(
                        f"Cannot pin {self.port_name} to its own SLE MAC ({self._requested_peer})"
                    )
                label = self._requested_peer or "ANY"
                save_note = " (saved to NV)" if self._peer_save else ""
                print(f"[Near-DAP] Setting SLE peer on {self.port_name} to {label}{save_note}...")
                if self._set_peer_unlocked(self._requested_peer, persist=self._peer_save) is None:
                    raise OSError(f"Failed to configure SLE peer ({label}) on {self.port_name}")
            if self.wireless:
                status = self._query_stat_unlocked()
                deadline = time.monotonic() + link_wait_s
                while status is not None and status["link_state"] != "READY" and time.monotonic() < deadline:
                    time.sleep(0.2)
                    status = self._query_stat_unlocked() or status
                if status is not None and status["link_state"] == "READY":
                    if self._requested_peer is not None and status["peer_mac"] != self._requested_peer:
                        raise OSError(
                            f"Connected to unexpected SLE peer {status['peer_mac']} "
                            f"(expected {self._requested_peer})"
                        )
                    print(f"[Near-DAP] Legacy AT SLE READY: local={status['local_mac']} <-> peer={status['peer_mac']}")
                else:
                    state_note = f"state={status['link_state']}, " if status is not None else ""
                    print(
                        f"[Near-DAP] Legacy AT mode active; SLE link not ready yet "
                        f"({state_note}peer offline or still connecting)."
                    )

    def get_serial_number(self) -> str:
        return self._serial_number

    def query_status(self) -> Optional[dict]:
        if not self._binary_mode:
            return None
        res = self._bin_command_active(BIN_CMD_PING, b"", timeout_s=0.4)
        if res is not None and res[0] == BIN_STATUS_OK and len(res[1]) >= BIN_STATUS_PAYLOAD_SIZE:
            self.last_status = parse_bin_status(res[1])
            return self.last_status
        return None

    def set_peer(self, peer: Optional[str], persist: bool = False) -> Tuple[bool, Optional[dict]]:
        """Configure SLE peer MAC pinning (None or 'ANY' clears pinning)."""
        mac = None if peer is None else normalize_sle_mac(peer)
        if not self._binary_mode:
            with self._at_lock:
                res = self._set_peer_unlocked(mac, persist=persist)
            return (res is not None, None)
        payload = (
            bytes([0, 1 if persist else 0])
            if mac is None
            else bytes([1, 1 if persist else 0]) + bytes.fromhex(mac)
        )
        res = self._bin_command_active(BIN_CMD_SET_PEER, payload, timeout_s=2.0)
        if res is None:
            return (False, None)
        status, rsp_payload = res
        st = parse_bin_status(rsp_payload) if len(rsp_payload) >= BIN_STATUS_PAYLOAD_SIZE else None
        if st is not None:
            self.last_status = st
        return (status == BIN_STATUS_OK, st)

    def set_mode(self, mode: str) -> Tuple[bool, Optional[dict]]:
        """Switch persisted board mode (IDLE, WIRED, SLE, WIFI)."""
        key = mode.strip().upper()
        if key not in BOARD_MODE_VALUES:
            raise ValueError(f"Unsupported board mode: {mode}")
        if not self._binary_mode:
            with self._at_lock:
                res = self._set_mode_unlocked(key)
            return (res == key, None)
        if not self._mode_select:
            return (False, None)
        res = self._bin_command_active(BIN_CMD_SET_MODE, bytes([BOARD_MODE_VALUES[key]]), timeout_s=2.0)
        if res is None:
            return (False, None)
        status, rsp_payload = res
        st = parse_bin_status(rsp_payload) if len(rsp_payload) >= BIN_STATUS_PAYLOAD_SIZE else None
        if st is not None:
            self.last_status = st
        return (status == BIN_STATUS_OK and st is not None and st.get("board_mode") == key, st)

    def unpair(self) -> Tuple[bool, Optional[dict]]:
        """Clear all stored SLE pairing keys on the attached board."""
        if not self._binary_mode:
            with self._at_lock:
                res = self._unpair_unlocked()
            return (res is not None, None)
        if not self._mode_select:
            return (False, None)
        res = self._bin_command_active(BIN_CMD_SET_MODE, bytes([BIN_SET_MODE_OP_UNPAIR]), timeout_s=2.5)
        if res is None:
            return (False, None)
        status, rsp_payload = res
        st = parse_bin_status(rsp_payload) if len(rsp_payload) >= BIN_STATUS_PAYLOAD_SIZE else None
        if st is not None:
            self.last_status = st
        return (status == BIN_STATUS_OK, st)

    def set_conn_interval(self, slots: int) -> Tuple[bool, Optional[dict]]:
        """Dynamically request a new SLE connection interval (in 0.125 ms slots)."""
        if not self._binary_mode:
            return (False, None)
        res = self._bin_command_active(BIN_CMD_SET_INTV, struct.pack("<H", slots), timeout_s=1.0)
        if res is None:
            return (False, None)
        status, payload = res
        st = parse_bin_status(payload) if len(payload) >= BIN_STATUS_PAYLOAD_SIZE else None
        if st is not None:
            self.last_status = st
        return (status == BIN_STATUS_OK, st)

    def _scan_targets_at_unlocked(self, active: bool, duration_ms: int) -> list[dict]:
        cmd = f"AT+E5SCAN={duration_ms}\r\n" if active else "AT+E5SCAN?\r\n"
        self._serial.write(cmd.encode("ascii"))
        timeout_s = (duration_ms / 1000.0 + 2.0) if active else 1.5
        deadline = time.monotonic() + timeout_s
        targets: list[dict] = []
        saw_reply = False
        while time.monotonic() < deadline:
            line = self._serial.readline(min(0.2, max(0.03, deadline - time.monotonic())))
            if line is None:
                continue
            if line == "+E5SCAN:NONE":
                saw_reply = True
                continue
            m = self.SCAN_RE.match(line)
            if m:
                saw_reply = True
                pin_val = m.group(3)
                targets.append(
                    {
                        "mac": m.group(1),
                        "rssi": int(m.group(2)),
                        "peer_pinned": pin_val != "ANY",
                        "pinned_mac": None if pin_val == "ANY" else pin_val,
                        "age_ms": int(m.group(4)),
                    }
                )
                continue
            if line == "OK" and saw_reply:
                return targets
            if line == "ERROR":
                raise RuntimeError("Board rejected SLE scan command")
        raise TimeoutError("Timed out waiting for AT+E5SCAN response")

    def scan_targets(self, *, active: bool = False, duration_ms: int = 1200) -> list[dict]:
        """Read nearby SLE target cache or trigger an active discovery scan (200..3000 ms)."""
        if active and not (200 <= duration_ms <= 3000):
            raise ValueError("duration_ms must be in 200..3000 for active scan")
        if not self._binary_mode:
            with self._at_lock:
                return self._scan_targets_at_unlocked(active, duration_ms)
        payload = struct.pack("<BH", 1, duration_ms) if active else b"\x00"
        timeout_s = max(1.5, duration_ms / 1000.0 + 2.0) if active else 1.0
        res = self._bin_command_active(BIN_CMD_SCAN, payload, timeout_s=timeout_s)
        if res is None:
            raise TimeoutError("BIN_CMD_SCAN timed out")
        status, rsp = res
        if status == BIN_STATUS_BUSY:
            raise RuntimeError("Board is busy and cannot run an active SLE scan right now")
        if status != BIN_STATUS_OK:
            raise RuntimeError(f"BIN_CMD_SCAN failed with status 0x{status:02X}")
        return parse_bin_scan_response(rsp)["targets"]

    def identify(self, duration_ms: int = 3000) -> bool:
        """Flash the board's WS2812 LED white for duration_ms (0..10000; 0 stops identify)."""
        if not (0 <= duration_ms <= 10000):
            raise ValueError("duration_ms must be in 0..10000")
        if not self._binary_mode:
            with self._at_lock:
                self._serial.write(f"AT+E5ID={duration_ms}\r\n".encode("ascii"))
                deadline = time.monotonic() + 1.0
                while time.monotonic() < deadline:
                    line = self._serial.readline(min(0.2, max(0.03, deadline - time.monotonic())))
                    if line == "OK":
                        return True
                    if line == "ERROR":
                        return False
                return False
        res = self._bin_command_active(BIN_CMD_IDENTIFY, struct.pack("<H", duration_ms), timeout_s=1.0)
        return res is not None and res[0] == BIN_STATUS_OK

    def reboot(self) -> bool:
        """Request a clean chip reboot over binary UART (BIN_CMD_REBOOT) or AT+RST."""
        if not self._binary_mode:
            with self._at_lock:
                self._serial.write(b"AT+RST\r\n")
                return True
        res = self._bin_command_active(BIN_CMD_REBOOT, b"", timeout_s=1.0)
        return res is not None and res[0] == BIN_STATUS_OK

    # -- Autonomous onboard timed sampling & unidirectional streaming API --
    @property
    def stream_rx_stats(self) -> dict:
        with self._stream_cond:
            qdepth = len(self._stream_queue)
        return {
            "rx_frames": self._stream_rx_frames,
            "rx_bytes": self._stream_rx_bytes,
            "crc_errors": self._stream_crc_errors,
            "queue_drops": self._stream_queue_drops,
            "queue_depth": qdepth,
        }

    def set_stream_callback(self, callback: Optional[Callable[[int, bytes, int], None]]) -> None:
        self._stream_callback = callback

    def clear_stream_queue(self) -> None:
        with self._stream_cond:
            self._stream_queue.clear()
            self._stream_rx_frames = 0
            self._stream_rx_bytes = 0
            self._stream_crc_errors = 0
            self._stream_queue_drops = 0

    @staticmethod
    def _is_safe_reread_addr(addr: int, size: int) -> bool:
        if size not in (1, 2, 4):
            return False
        addr_u32 = addr & 0xFFFFFFFF
        if addr_u32 >= 0x40000000:
            return False
        return (addr_u32 & (size - 1)) == 0

    @classmethod
    def _is_idempotent_stream_ctrl(cls, payload: bytes) -> bool:
        if not payload:
            return False
        subcmd = payload[0]
        if subcmd == STREAM_SUBCMD_STATS:
            return True
        if subcmd == STREAM_SUBCMD_MEM_OP:
            if len(payload) < 12 or payload[1] != STREAM_MEM_OP_READ:
                return False
            size = payload[2]
            addr = struct.unpack_from("<I", payload, 4)[0]
            return cls._is_safe_reread_addr(addr, size)
        if subcmd == STREAM_SUBCMD_MEM_OP_BATCH:
            if len(payload) < 4:
                return False
            count = payload[1]
            flags = payload[3]
            if count == 0 or count > 64 or flags != 0 or len(payload) < 4 + count * 10:
                return False
            for i in range(count):
                off = 4 + i * 10
                op = payload[off]
                size = payload[off + 1]
                addr = struct.unpack_from("<I", payload, off + 2)[0]
                if op != STREAM_MEM_OP_READ or not cls._is_safe_reread_addr(addr, size):
                    return False
            return True
        return False

    def _stream_ctrl_exchange(self, payload: bytes, timeout_s: float = 1.5, retries: int = 3) -> bytes:
        if not self._binary_mode:
            raise RuntimeError("Autonomous streaming requires high-speed binary UART mode.")
        cmd = BIN_CMD_STREAM_CTRL_SLE if self.wireless else BIN_CMD_STREAM_CTRL_WIRED
        seq = self._alloc_seq()
        last_status = None
        saw_timeout = False
        idempotent_ctrl = self._is_idempotent_stream_ctrl(payload)
        resync_budget = 1 if idempotent_ctrl else 0
        remaining = max(1, int(retries))
        while remaining > 0:
            remaining -= 1
            res = self._bin_command_active(cmd, payload, timeout_s=timeout_s, seq=seq)
            if res is None:
                saw_timeout = True
                continue
            status, rsp = res
            last_status = status
            if status == BIN_STATUS_OK and len(rsp) >= 2 and rsp[0] == payload[0]:
                return rsp
            if status == BIN_STATUS_CRC_ERR:
                if saw_timeout and idempotent_ctrl:
                    # Host may have expired the timed-out in-flight seq while advancing expected_seq;
                    # allocate a fresh seq so strictly side-effect-free STATS/safe-read ops recover cleanly.
                    seq = self._alloc_seq()
                    saw_timeout = False
                    if remaining == 0 and resync_budget > 0:
                        resync_budget -= 1
                        remaining = 1
                elif saw_timeout and payload[0] == STREAM_SUBCMD_STOP:
                    # Original STOP seq expired on Host; exit early so caller reconciles via STATS + SID check.
                    break
                time.sleep(0.005)
                continue
            if status == BIN_STATUS_SLE_LINK:
                raise RuntimeError("SLE link is not ready for autonomous streaming.")
            raise RuntimeError(f"Stream control command failed with binary status 0x{status:02X}")
        raise TimeoutError(f"Stream control command timed out (last_status={last_status})")

    def _stream_stop_locked(self, timeout_s: float = 2.0, retries: int = 3) -> bytes:
        was_active = self._stream_active
        expected_sid = self._active_stream_sid
        self.last_stream_stop_reconciled = False
        try:
            rsp = self._stream_ctrl_exchange(bytes([STREAM_SUBCMD_STOP]), timeout_s=timeout_s, retries=retries)
        except TimeoutError as exc:
            self._stream_stop_pending_verify = True
            try:
                stats_rsp = self._stream_ctrl_exchange(
                    bytes([STREAM_SUBCMD_STATS]),
                    timeout_s=min(1.5, timeout_s),
                    retries=2,
                )
            except Exception:
                raise exc
            if len(stats_rsp) < STREAM_STATS_RSP_SIZE:
                raise exc
            stats = parse_stream_target_stats(stats_rsp)
            if stats["status"] != STREAM_STATUS_OK:
                raise exc
            if not stats["running"]:
                if expected_sid is None or stats["session_id"] in (0, expected_sid):
                    self._stream_active = False
                    self._active_stream_sid = None
                    self._stream_stop_pending_verify = False
                    self.last_stream_stop_reconciled = True
                    return stats_rsp
                raise exc
            if expected_sid is not None and stats["session_id"] != expected_sid:
                # Target is running a different session ID; never send a blind STOP.
                raise exc
            # Verified via STATS that Target is still running our session: issue one bounded fresh-seq STOP.
            retry_rsp = self._stream_ctrl_exchange(bytes([STREAM_SUBCMD_STOP]), timeout_s=timeout_s, retries=1)
            self._track_stream_reply(STREAM_SUBCMD_STOP, retry_rsp, was_active)
            return retry_rsp
        self._track_stream_reply(STREAM_SUBCMD_STOP, rsp, was_active)
        return rsp

    def stream_ctrl_raw(self, payload: bytes, timeout_s: float = 2.0) -> bytes:
        if not payload or len(payload) > self._packet_size:
            raise ValueError(f"Invalid stream control length: {len(payload)}")
        subcmd = payload[0]
        with self._stream_ctrl_lock:
            if subcmd == STREAM_SUBCMD_STOP:
                return self._stream_stop_locked(timeout_s=timeout_s)
            was_active = self._stream_active
            if subcmd == STREAM_SUBCMD_START:
                if not was_active:
                    self.clear_stream_queue()
                self._stream_active = True
            try:
                rsp = self._stream_ctrl_exchange(payload, timeout_s=timeout_s)
            except TimeoutError:
                raise
            except Exception:
                if subcmd == STREAM_SUBCMD_START:
                    self._stream_active = was_active
                raise
            self._track_stream_reply(subcmd, rsp, was_active)
            return rsp

    def stop_stream_if_active(self) -> None:
        if self._stream_active:
            try:
                self.stream_stop()
            except Exception:
                pass

    def stream_host_ctrl(
        self,
        op: int = BIN_HOST_CTRL_GET_STATS,
        sink_only: bool = False,
        *,
        arg1: Optional[int] = None,
        arg2: Optional[int] = None,
    ) -> dict:
        if not self._binary_mode:
            raise RuntimeError("Autonomous streaming requires high-speed binary UART mode.")
        if op == BIN_HOST_CTRL_SET_SINK_ONLY:
            payload = bytes([op & 0xFF, 1 if sink_only else 0])
        elif op == BIN_HOST_CTRL_SET_RATE_POLICY:
            mode = 0 if arg1 is None else (int(arg1) & 0xFF)
            tier = 0 if arg2 is None else (int(arg2) & 0xFF)
            payload = bytes([op & 0xFF, mode, tier])
        elif op == BIN_HOST_CTRL_SET_FLASH_FREEZE:
            payload = bytes([op & 0xFF, 1 if arg1 else 0])
        else:
            payload = bytes([op & 0xFF])
        for _ in range(3):
            res = self._bin_command_active(BIN_CMD_STREAM_HOST_CTRL, payload, timeout_s=1.0)
            if res is None:
                continue
            status, rsp = res
            if status == BIN_STATUS_OK:
                return parse_stream_host_stats(rsp)
            if status == BIN_STATUS_CRC_ERR:
                time.sleep(0.005)
                continue
            raise RuntimeError(f"Host stream control failed (status=0x{status:02X})")
        raise TimeoutError("Host stream control command timed out")

    def set_sle_rate_policy(self, mode: str = "auto", fixed_tier: int = 0) -> bool:
        """Configure Host SLE rate policy ('auto' or test-only 'fixed' tier 0..3). Returns False if unsupported."""
        if not self._binary_mode or not self.wireless:
            return False
        mode_val = 1 if mode == "fixed" else 0
        if not (0 <= fixed_tier <= 3):
            raise ValueError(f"fixed_tier must be 0..3, got {fixed_tier}")
        try:
            self.stream_host_ctrl(BIN_HOST_CTRL_SET_RATE_POLICY, arg1=mode_val, arg2=fixed_tier)
            return True
        except RuntimeError:
            return False

    def set_sle_flash_freeze(self, frozen: bool) -> bool:
        """Explicitly mark a Flash phase on Host so adaptive rate freezes downshifts. Returns False if unsupported."""
        if not self._binary_mode or not self.wireless:
            return False
        try:
            self.stream_host_ctrl(BIN_HOST_CTRL_SET_FLASH_FREEZE, arg1=1 if frozen else 0)
            return True
        except RuntimeError:
            return False

    def stream_start(
        self,
        variables: Sequence[StreamVar],
        sample_rate_hz: int,
        *,
        swd_clock_hz: int = 8_000_000,
        flags: int = STREAM_FLAG_AUTO_ATTACH,
        max_batch_bytes: int = BIN_STREAM_DEFAULT_BATCH_BYTES,
        max_flush_ms: int = 20,
        ap_index: int = 0,
        csw_base: int = 0,
        keepalive_ms: int = 0,
    ) -> dict:
        req = encode_stream_start_req(
            variables,
            sample_rate_hz,
            swd_clock_hz=swd_clock_hz,
            flags=flags,
            max_batch_bytes=max_batch_bytes,
            max_flush_ms=max_flush_ms,
            ap_index=ap_index,
            csw_base=csw_base,
            keepalive_ms=keepalive_ms,
        )
        self.clear_stream_queue()
        self._stream_var_sizes = tuple(v.size for v in variables)
        try:
            rsp = self.stream_ctrl_raw(req, timeout_s=2.0)
        except TimeoutError:
            # Reconcile orphan target stream if Target started but its START reply was lost.
            try:
                st = self.stream_target_stats()
                if st.get("running"):
                    self.stream_stop()
                else:
                    self._stream_active = False
                    self._active_stream_sid = None
            except Exception:
                pass
            raise
        parsed = parse_stream_start_rsp(rsp)
        if parsed["status"] != STREAM_STATUS_OK:
            raise RuntimeError(f"Target rejected stream start (status={parsed['status']})")
        if parsed["subcmd"] != STREAM_SUBCMD_START or not parsed["session_id"]:
            raise RuntimeError("Invalid stream START identity")
        return parsed

    def stream_stop(self) -> dict:
        rsp = self.stream_ctrl_raw(bytes([STREAM_SUBCMD_STOP]), timeout_s=2.0)
        parsed = parse_stream_target_stats(rsp)
        if self.last_stream_stop_reconciled:
            parsed["reconciled_via_stats"] = True
        return parsed

    def stream_target_stats(self) -> dict:
        rsp = self._stream_ctrl_exchange(bytes([STREAM_SUBCMD_STATS]), timeout_s=1.5)
        return parse_stream_target_stats(rsp)

    def stream_mem_read(self, addr: int, *, size: int = 4, ap_index: int = 0) -> dict:
        """Perform an inline SWD memory read between samples while streaming is active."""
        req = encode_stream_mem_op_req(addr, op=STREAM_MEM_OP_READ, size=size, ap_index=ap_index)
        rsp = self._stream_ctrl_exchange(req, timeout_s=1.5)
        return parse_stream_mem_op_rsp(rsp)

    def stream_mem_write(self, addr: int, value: int, *, size: int = 4, ap_index: int = 0) -> dict:
        """Perform an inline SWD memory write between samples while streaming is active."""
        req = encode_stream_mem_op_req(addr, op=STREAM_MEM_OP_WRITE, size=size, value=value, ap_index=ap_index)
        rsp = self._stream_ctrl_exchange(req, timeout_s=1.5)
        return parse_stream_mem_op_rsp(rsp)

    def read_stream_batch(
        self,
        timeout_s: float = 0.5,
        var_sizes: Optional[Sequence[int]] = None,
    ) -> Optional[StreamBatch]:
        deadline = time.monotonic() + timeout_s
        with self._stream_cond:
            while not self._stream_queue:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return None
                self._stream_cond.wait(timeout=remaining)
            _seq, payload, rx_ns = self._stream_queue.popleft()
        sizes = var_sizes if var_sizes is not None else self._stream_var_sizes
        return parse_stream_batch(payload, var_sizes=sizes, received_ns=rx_ns)

    def drain_stream_batches(self, var_sizes: Optional[Sequence[int]] = None) -> list[StreamBatch]:
        with self._stream_cond:
            raw_items = list(self._stream_queue)
            self._stream_queue.clear()
        sizes = var_sizes if var_sizes is not None else self._stream_var_sizes
        return [parse_stream_batch(p, var_sizes=sizes, received_ns=ns) for _, p, ns in raw_items]

    def submit_async(self, request: bytes) -> PipelinedOp:
        trimmed = request[: dap_command_length(request, self._packet_size)]
        if not trimmed or len(trimmed) > self._packet_size:
            return _CompletedOp(bytes([0xFF]))
        if trimmed[0] == 0x07:
            if self._binary_mode and self._binary_version >= 2:
                with self._submit_lock:
                    if not self._resolve_stop.is_set():
                        route = BIN_CMD_DAP_SLE if self.wireless else BIN_CMD_DAP_WIRED
                        self._enqueue_bin_tx(encode_bin_frame(BIN_CMD_TRANSFER_ABORT, 0, bytes([route])))
            elif not self._binary_mode and not self._resolve_stop.is_set():
                at_cmd = "E5SLE" if self.wireless else "E5DAP"
                with self._tx_lock:
                    self._serial.write(f"AT+{at_cmd}=FFFF07\r\n".encode("ascii"))
            return _CompletedOp(b"")

        self._inflight_sem.acquire()
        cmd = BIN_CMD_DAP_SLE if self.wireless else BIN_CMD_DAP_WIRED
        with self._submit_lock:
            while self._retry_tail is not None and not self._resolve_stop.is_set():
                self._retry_window.wait()
            if self._resolve_stop.is_set():
                self._inflight_sem.release()
                return _CompletedOp(_dap_error_reply(trimmed))
            if not self._binary_mode:
                op = _BinaryPipelinedOp(0, 0, trimmed)
                self._resolve_q.put(op)
                return op
            seq = self._alloc_seq()
            op = _BinaryPipelinedOp(cmd, seq, trimmed)
            key = (cmd, seq)
            with self._pending_lock:
                self._pending[key] = op
            try:
                frame = encode_bin_frame(cmd, seq, trimmed, max_payload=max(DAP_PACKET_SIZE, self._packet_size))
                self._enqueue_bin_tx(frame)
            except Exception:
                with self._pending_lock:
                    self._pending.pop(key, None)
                self._inflight_sem.release()
                raise
            self._resolve_q.put(op)
        return op

    def _resolve_uart_ops(self) -> None:
        while True:
            op = self._resolve_q.get()
            if op is None:
                return
            reply = _dap_error_reply(op._trimmed)
            try:
                if not self._resolve_stop.is_set():
                    reply = self._await_binary_op(op) if op._cmd else self._exchange_at(op._trimmed)
            except (OSError, RuntimeError, ValueError) as exc:
                if self.verbose:
                    print(f"[Near-DAP] UART exchange failed: {exc}", file=sys.stderr)
            finally:
                with self._pending_lock:
                    self._pending.pop((op._cmd, op._seq), None)
                if self._retry_tail is op:
                    with self._retry_window:
                        self._retry_tail = None
                        self._retry_window.notify_all()
                self._inflight_sem.release()
                op.finish(reply)

    def _drain_retry_window(self, op: _BinaryPipelinedOp) -> None:
        # The board rejects every later sequence until the gap is closed.
        # Only the FIFO resolver updates the tail. Leave out-of-band aborts free.
        if op._cmd != BIN_CMD_DAP_SLE or self._retry_tail is not None:
            return
        with self._submit_lock, self._pending_lock:
            self._retry_tail = next(
                (item for item in reversed(self._pending.values()) if item._cmd == op._cmd), None
            )

    def _fallback_error_reply(self, trimmed: bytes) -> bytes:
        return _dap_error_reply(trimmed)

    def _await_binary_op(self, op: _BinaryPipelinedOp) -> bytes:
        timeouts = (0.35, 0.80, 1.25) if self.wireless else (0.25, 0.50, 0.80)
        reply: Optional[bytes] = None
        timeout_idx = 0
        crc_retries = 0
        max_crc_retries = 8

        while not self._resolve_stop.is_set():
            timeout_s = timeouts[min(timeout_idx, len(timeouts) - 1)]
            if op._event.wait(timeout=timeout_s) and op._status is not None:
                status = op._status
                if status == BIN_STATUS_OK and op._payload:
                    reply = op._payload
                    break
                if status == BIN_STATUS_SLE_LINK:
                    reply = None
                    break
                if status == BIN_STATUS_CRC_ERR and crc_retries < max_crc_retries:
                    self._drain_retry_window(op)
                    crc_retries += 1
                    if self.verbose:
                        print(f"[Near-DAP] UART CRC/order NACK (seq={op._seq}, crc_retry={crc_retries}), retrying...")
                    if crc_retries > 2:
                        time.sleep(0.002)
                    if op.prepare_retry():
                        self._enqueue_bin_tx(
                            encode_bin_frame(
                                op._cmd,
                                op._seq,
                                op._trimmed,
                                max_payload=max(DAP_PACKET_SIZE, self._packet_size),
                            )
                        )
                    continue
                reply = None
                break

            self._drain_retry_window(op)
            timeout_idx += 1
            if timeout_idx >= len(timeouts):
                break
            if self.verbose:
                print(f"[Near-DAP] Binary frame timeout (seq={op._seq}, attempt={timeout_idx}), retrying...")
            time.sleep(0.02)
            if op.prepare_retry():
                self._enqueue_bin_tx(
                    encode_bin_frame(
                        op._cmd,
                        op._seq,
                        op._trimmed,
                        max_payload=max(DAP_PACKET_SIZE, self._packet_size),
                    )
                )

        if op._trimmed[0] == 0x03:
            if reply is not None:
                self.last_disconnect_synthetic = False
                self.last_disconnect_confirmed = len(reply) >= 2 and reply[0] == 0x03 and reply[1] == 0x00
            else:
                self.last_disconnect_confirmed = False

        if reply is None and self.wireless and not self._resolve_stop.is_set():
            if op._trimmed[0] == 0x00:  # ID_DAP_Info local fallback while target offline
                res = self._bin_command_active(BIN_CMD_DAP_WIRED, op._trimmed, timeout_s=0.8)
                if res is not None and res[0] == BIN_STATUS_OK and res[1]:
                    return res[1]
            elif op._trimmed[0] == 0x03:
                self.last_disconnect_synthetic = True
                self.last_disconnect_confirmed = False
                return bytes([0x03, 0x00])
            elif op._trimmed[0] == 0x01:
                return bytes([0x01, 0x00])

        if reply is None:
            return self._fallback_error_reply(op._trimmed)
        return reply

    def _invoke_at_unlocked(self, at_cmd: str, payload: bytes, timeout_s: float = 2.0) -> Optional[bytes]:
        tag = f"{self._next_tag:04X}"
        self._next_tag = (self._next_tag + 1) % 0xFFFF  # FFFF is reserved for response-free aborts.
        hex_payload = payload.hex().upper()
        cmd_line = f"AT+{at_cmd}={tag}{hex_payload}\r\n".encode("ascii")
        with self._tx_lock:
            self._serial.write(cmd_line)

        prefix = f"+E5DAP:{tag}"
        err_line = f"+E5DAPERR:{tag},SLE_LINK"
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            line = self._serial.readline(min(0.25, max(0.05, deadline - time.monotonic())))
            if line is None:
                continue
            if line == err_line:
                return None
            if line.startswith(prefix):
                value = line[len(prefix) :]
                if len(value) % 2 != 0 or len(value) > 2 * DAP_HID_PACKET_SIZE:
                    raise RuntimeError(f"Malformed AT reply: {line}")
                return bytes.fromhex(value)
        raise TimeoutError(f"Timed out waiting for AT+{at_cmd} reply for command 0x{payload[0]:02X}")

    def _exchange_at(self, trimmed: bytes) -> bytes:
        with self._at_lock:
            at_cmd = "E5SLE" if self.wireless else "E5DAP"
            try:
                reply = self._invoke_at_unlocked(at_cmd, trimmed, timeout_s=2.5 if self.wireless else 1.8)
            except TimeoutError as exc:
                if self.verbose:
                    print(f"[Near-DAP] {exc}", file=sys.stderr)
                reply = None

            if trimmed[0] == 0x03:
                if reply is not None:
                    self.last_disconnect_synthetic = False
                    self.last_disconnect_confirmed = len(reply) >= 2 and reply[0] == 0x03 and reply[1] == 0x00
                else:
                    self.last_disconnect_confirmed = False

            if reply is None and self.wireless:
                if trimmed[0] == 0x00:
                    reply = self._invoke_at_unlocked("E5DAP", trimmed, timeout_s=1.0)
                elif trimmed[0] == 0x03:
                    self.last_disconnect_synthetic = True
                    self.last_disconnect_confirmed = False
                    return bytes([0x03, 0x00])
                elif trimmed[0] == 0x01:
                    return bytes([0x01, 0x00])

            if reply is None:
                return self._fallback_error_reply(trimmed)
            return reply

    def exchange(self, request: bytes) -> bytes:
        return self.submit_async(request).result()

    def close(self) -> None:
        if self._binary_mode:
            self.stop_stream_if_active()
        with self._submit_lock:
            self._resolve_stop.set()
            self._retry_window.notify_all()
            with self._pending_lock:
                for op in self._pending.values():
                    op.deliver(BIN_STATUS_SLE_LINK, b"")
            self._resolve_q.put(None)
        if self._resolve_thread is not None:
            self._resolve_thread.join()
        if self._binary_mode:
            self.last_exit_ack = False
            self.last_exit_status = None
            try:
                res = self._bin_command_active(BIN_CMD_EXIT_BIN, b"", timeout_s=0.70)
                if res is not None:
                    self.last_exit_status = res[0]
                    self.last_exit_ack = res[0] == BIN_STATUS_OK
            except Exception:
                pass
            self._binary_mode = False
        self._stop_tx_thread()
        self._stop_rx_thread()
        self._serial.close()


class _TcpPipelinedOp(PipelinedOp):
    """In-flight CMSIS-DAP TCP exchange resolved in FIFO order by WifiTcpDapBackend."""

    __slots__ = ("_backend", "_trimmed", "_deadline", "_event", "_payload", "_error")

    def __init__(self, backend: "WifiTcpDapBackend", trimmed: bytes, timeout_s: float) -> None:
        self._backend = backend
        self._trimmed = trimmed
        self._deadline = time.monotonic() + timeout_s
        self._event = threading.Event()
        self._payload: bytes = b""
        self._error: Optional[str] = None

    def deliver(self, payload: bytes, error: Optional[str] = None) -> None:
        if self._event.is_set():
            return
        self._payload = payload
        self._error = error
        self._event.set()

    def result(self) -> bytes:
        return self._backend._await_op(self)


class WifiTcpDapBackend(DapBackend):
    """Full-duplex pipelined CMSIS-DAP TCP backend for E528H Wi-Fi DAP probes."""

    def __init__(
        self,
        host: str,
        port: int = 4441,
        pipeline_depth: int = DAP_DEFAULT_PACKET_COUNT,
        timeout_s: float = 3.0,
        verbose: bool = False,
    ) -> None:
        super().__init__()
        self.host = host
        self.port = port
        self._packet_count = max(1, min(16, int(pipeline_depth)))
        self._packet_size = DAP_PACKET_SIZE
        self._timeout_s = timeout_s
        self.verbose = verbose
        self._supports_transfer_abort = False
        self._serial = f"NEARDAP-WIFI-{re.sub(r'[^0-9A-Za-z]', '', host)[-12:] or 'TCP'}"

        self._tx_lock = threading.Lock()
        self._pending_lock = threading.Lock()
        self._pending_q: Deque[_TcpPipelinedOp] = collections.deque()
        self._stream_ctrl_q: Deque[_TcpPipelinedOp] = collections.deque()
        self._stream_ctrl_lock = threading.Lock()
        self._active_stream_sid: Optional[int] = None
        self._stream_cond = threading.Condition()
        self._stream_queue: Deque[Tuple[int, bytes, int]] = collections.deque()
        self._stream_queue_max = 4096
        self._stream_callback: Optional[Callable[[int, bytes, int], None]] = None
        self._stream_rx_frames = 0
        self._stream_rx_bytes = 0
        self._stream_queue_drops = 0
        self._stream_var_sizes: Tuple[int, ...] = ()
        self._stream_active = False
        self._inflight_sem = threading.Semaphore(self._packet_count)
        self._sock: Optional[socket.socket] = None
        self._sock_ready = threading.Event()
        self._stop = threading.Event()
        self._rx_thread = threading.Thread(target=self._rx_loop, name="near-dap-wifi-rx", daemon=True)
        self._rx_thread.start()

        try:
            with self._tx_lock:
                self._ensure_connected_locked()
            self._probe_info()
        except Exception:
            self.close()
            raise

    @property
    def wireless(self) -> bool:
        return False

    @property
    def binary_mode(self) -> bool:
        return True

    @property
    def supports_stream(self) -> bool:
        return True

    def set_stream_callback(self, callback: Optional[Callable[[int, bytes, int], None]]) -> None:
        self._stream_callback = callback

    @property
    def last_status(self) -> dict:
        return {
            "transport": "wifi-tcp",
            "host": self.host,
            "port": self.port,
            "packet_size": self._packet_size,
            "stream_supported": True,
        }

    @property
    def stream_rx_stats(self) -> dict:
        with self._stream_cond:
            return {
                "rx_frames": self._stream_rx_frames,
                "rx_bytes": self._stream_rx_bytes,
                "crc_errors": 0,
                "queue_drops": self._stream_queue_drops,
                "queued": len(self._stream_queue),
            }

    def clear_stream_queue(self) -> None:
        with self._stream_cond:
            self._stream_queue.clear()
            self._stream_rx_frames = 0
            self._stream_rx_bytes = 0
            self._stream_queue_drops = 0

    @property
    def packet_size(self) -> int:
        return self._packet_size

    @property
    def packet_count(self) -> int:
        return self._packet_count

    def get_serial_number(self) -> str:
        return self._serial

    def _ensure_connected_locked(self) -> socket.socket:
        with self._pending_lock:
            if self._stop.is_set():
                raise OSError("Wi-Fi backend closed")
            if self._sock is not None:
                return self._sock
        sock = socket.create_connection((self.host, self.port), timeout=self._timeout_s)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(min(0.25, self._timeout_s))
        with self._pending_lock:
            if self._stop.is_set():
                sock.close()
                raise OSError("Wi-Fi backend closed")
            self._sock = sock
            self._sock_ready.set()
        if self.verbose:
            print(f"[Near-DAP] Connected Wi-Fi DAP TCP {self.host}:{self.port} (pipe={self._packet_count})")
        return sock

    def _drop_socket(self, sock: Optional[socket.socket], reason: str) -> None:
        with self._pending_lock:
            # The socket object identifies the generation. Retire its FIFOs before publishing a replacement.
            if sock is None or self._sock is not sock:
                return
            self._sock = None
            self._sock_ready.clear()
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass
            while self._pending_q:
                self._inflight_sem.release()
                self._pending_q.popleft().deliver(b"", error=reason)
            while self._stream_ctrl_q:
                self._stream_ctrl_q.popleft().deliver(b"", error=reason)
        with self._stream_cond:
            self._stream_cond.notify_all()

    def _rx_loop(self) -> None:
        while not self._stop.is_set():
            if not self._sock_ready.wait(timeout=0.2):
                continue
            sock = self._sock
            if sock is None:
                continue
            try:
                hdr = self._recv_exact_interruptible(sock, 8)
                if hdr is None:
                    self._drop_socket(sock, "Wi-Fi DAP peer closed")
                    continue
                sig, length, pkt_type, flags = struct.unpack("<IHBB", hdr)
                if sig != TCP_SIGNATURE or length < 1:
                    self._drop_socket(sock, "Invalid Wi-Fi DAP TCP frame")
                    continue
                if pkt_type == TCP_STREAM_DATA_TYPE:
                    if length > BIN_STREAM_MAX_PAYLOAD:
                        self._drop_socket(sock, "Oversized Wi-Fi stream batch")
                        continue
                    payload = self._recv_exact_interruptible(sock, length)
                    if payload is None:
                        self._drop_socket(sock, "Wi-Fi DAP EOF mid-stream-frame")
                        continue
                    rx_ns = time.perf_counter_ns()
                    with self._pending_lock:
                        if self._sock is not sock:
                            continue
                        cb = self._stream_callback
                        with self._stream_cond:
                            self._stream_rx_frames += 1
                            self._stream_rx_bytes += length
                            if cb is None:
                                if len(self._stream_queue) >= self._stream_queue_max:
                                    self._stream_queue.popleft()
                                    self._stream_queue_drops += 1
                                self._stream_queue.append((flags, payload, rx_ns))
                                self._stream_cond.notify()
                    if cb is not None:
                        cb(flags, payload, rx_ns)
                    continue
                if pkt_type not in (TCP_RSP_TYPE, TCP_STREAM_CTRL_RSP_TYPE) or length > 1024:
                    self._drop_socket(sock, "Invalid Wi-Fi DAP TCP frame")
                    continue
                payload = self._recv_exact_interruptible(sock, length)
                if payload is None:
                    self._drop_socket(sock, "Wi-Fi DAP EOF mid-frame")
                    continue
                with self._pending_lock:
                    if self._sock is not sock:
                        continue
                    is_ctrl = pkt_type == TCP_STREAM_CTRL_RSP_TYPE
                    pending = self._stream_ctrl_q if is_ctrl else self._pending_q
                    if not pending or (is_ctrl and (len(payload) < 2 or payload[0] != pending[0]._trimmed[0])):
                        raise OSError("Unexpected Wi-Fi DAP reply")
                    op = pending.popleft()
                    if not is_ctrl:
                        self._inflight_sem.release()
                    op.deliver(payload)
            except OSError as exc:
                self._drop_socket(sock, f"Wi-Fi DAP RX error: {exc}")

    def _recv_exact_interruptible(self, sock: socket.socket, size: int) -> Optional[bytes]:
        buf = bytearray()
        while len(buf) < size and not self._stop.is_set():
            with self._pending_lock:
                if self._sock is not sock:
                    return None
                if self._pending_q and self._pending_q[0]._deadline <= time.monotonic():
                    raise OSError("Wi-Fi DAP reply timeout")
            try:
                chunk = sock.recv(size - len(buf))
            except socket.timeout:
                continue
            if not chunk:
                return None
            buf.extend(chunk)
        return bytes(buf) if len(buf) == size else None

    def _probe_info(self) -> None:
        rsp_sz = self.exchange(bytes([0x00, 0xFF]))
        if len(rsp_sz) >= 4 and rsp_sz[0] == 0x00 and rsp_sz[1] == 0x02:
            pkt_sz = struct.unpack_from("<H", rsp_sz, 2)[0]
            if 64 <= pkt_sz <= DAP_PACKET_SIZE:
                self._packet_size = pkt_sz
        rsp_sn = self.exchange(bytes([0x00, 0x03]))
        if len(rsp_sn) >= 3 and rsp_sn[0] == 0x00 and rsp_sn[1] > 0:
            raw_sn = rsp_sn[2 : 2 + rsp_sn[1]].rstrip(b"\x00").decode("ascii", errors="ignore").strip()
            if raw_sn:
                self._serial = raw_sn
        version = self.exchange(b"\x00\x09")
        # TransferAbort has no reply on these endpoints. Unknown peers may reply,
        # which would shift the FIFO by one, so match the entire DAP_Info frame.
        self._supports_transfer_abort = any(
            version == bytes([0x00, len(name)]) + name
            for name in (DAP_PRODUCT_FW_VERSION, DAP_PRODUCT_FW_VERSION_R4)
        )

    def _fallback_error_reply(self, trimmed: bytes) -> bytes:
        return _dap_error_reply(trimmed)

    def _await_op(self, op: _TcpPipelinedOp) -> bytes:
        op._event.wait()
        if op._error is not None or not op._payload:
            if self.verbose and op._error:
                print(f"[Near-DAP] {op._error}", file=sys.stderr)
            return self._fallback_error_reply(op._trimmed)
        rsp = op._payload
        # Expose full pipeline depth to USB/IP v2 clients even when firmware reports 1 for direct OpenOCD TCP.
        if (
            self._packet_count > 1
            and len(op._trimmed) == 2
            and op._trimmed[0] == 0x00
            and op._trimmed[1] == 0xFE
            and len(rsp) >= 3
            and rsp[0] == 0x00
            and rsp[1] == 0x01
        ):
            rsp = bytes([0x00, 0x01, self._packet_count & 0xFF]) + rsp[3:]
        return rsp

    def submit_async(self, request: bytes) -> PipelinedOp:
        trimmed = request[: dap_command_length(request, self._packet_size)]
        if not trimmed or len(trimmed) > self._packet_size:
            return _CompletedOp(bytes([0xFF]))
        abort = trimmed[0] == 0x07
        if abort and not self._supports_transfer_abort:
            return _CompletedOp(b"")
        if not abort:
            self._inflight_sem.acquire()
        frame = struct.pack("<IHBB", TCP_SIGNATURE, len(trimmed), TCP_REQ_TYPE, 0) + trimmed
        sock = None
        op = None
        with self._tx_lock:
            try:
                if abort:
                    with self._pending_lock:
                        sock = self._sock
                    if sock is not None:
                        sock.sendall(frame)
                    return _CompletedOp(b"")
                sock = self._ensure_connected_locked()
                with self._pending_lock:
                    if self._sock is not sock:
                        raise OSError("Wi-Fi DAP connection ended before submission")
                    op = _TcpPipelinedOp(self, trimmed, self._timeout_s)
                    self._pending_q.append(op)
                sock.sendall(frame)
            except OSError as exc:
                self._drop_socket(sock, f"Wi-Fi DAP TX error: {exc}")
                if not abort and op is None:
                    self._inflight_sem.release()
                if self.verbose:
                    print(f"[Near-DAP] Wi-Fi DAP send failed: {exc}", file=sys.stderr)
        if op is not None:
            return op
        return _CompletedOp(b"" if abort else self._fallback_error_reply(trimmed))

    def _stream_ctrl_exchange(self, payload: bytes, timeout_s: float = 2.0) -> bytes:
        if not payload or len(payload) > self._packet_size:
            raise ValueError(f"Invalid stream control length: {len(payload)}")
        frame = struct.pack("<IHBB", TCP_SIGNATURE, len(payload), TCP_STREAM_CTRL_REQ_TYPE, 0) + payload
        with self._tx_lock:
            sock = self._ensure_connected_locked()
            with self._pending_lock:
                if self._sock is not sock:
                    raise OSError("Wi-Fi DAP connection ended before stream control submission")
                op = _TcpPipelinedOp(self, payload, timeout_s)
                self._stream_ctrl_q.append(op)
            try:
                sock.sendall(frame)
            except OSError as exc:
                self._drop_socket(sock, f"Wi-Fi stream ctrl TX error: {exc}")
                raise RuntimeError(f"Wi-Fi stream control send failed: {exc}") from exc
        if not op._event.wait(timeout=timeout_s):
            self._drop_socket(sock, "Wi-Fi stream control command timed out")
            raise TimeoutError("Wi-Fi stream control command timed out")
        if op._error is not None or not op._payload:
            raise RuntimeError(op._error or "Wi-Fi stream control returned empty response")
        return op._payload

    def stream_ctrl_raw(self, payload: bytes, timeout_s: float = 3.0) -> bytes:
        if not payload or len(payload) > self._packet_size:
            raise ValueError(f"Invalid stream control length: {len(payload)}")
        subcmd = payload[0]
        with self._stream_ctrl_lock:
            was_active = self._stream_active
            if subcmd == STREAM_SUBCMD_START:
                if not was_active:
                    self.clear_stream_queue()
                self._stream_active = True  # An unacknowledged START may have reached the probe.
            rsp = self._stream_ctrl_exchange(payload, timeout_s=timeout_s)
            self._track_stream_reply(subcmd, rsp, was_active)
            return rsp

    def stop_stream_if_active(self) -> None:
        if self._stream_active:
            try:
                self.stream_stop()
            except Exception:
                pass

    def stream_start(
        self,
        variables: Sequence[StreamVar],
        sample_rate_hz: int,
        *,
        swd_clock_hz: int = 8_000_000,
        flags: int = STREAM_FLAG_AUTO_ATTACH,
        max_batch_bytes: int = BIN_STREAM_DEFAULT_BATCH_BYTES,
        max_flush_ms: int = 20,
        ap_index: int = 0,
        csw_base: int = 0,
        keepalive_ms: int = 0,
    ) -> dict:
        req = encode_stream_start_req(
            variables,
            sample_rate_hz,
            swd_clock_hz=swd_clock_hz,
            flags=flags,
            max_batch_bytes=max_batch_bytes,
            max_flush_ms=max_flush_ms,
            ap_index=ap_index,
            csw_base=csw_base,
            keepalive_ms=keepalive_ms,
        )
        self.clear_stream_queue()
        self._stream_var_sizes = tuple(v.size for v in variables)
        rsp = self.stream_ctrl_raw(req, timeout_s=3.0)
        parsed = parse_stream_start_rsp(rsp)
        if parsed["status"] != STREAM_STATUS_OK:
            raise RuntimeError(f"Target rejected Wi-Fi stream start (status={parsed['status']})")
        if parsed["subcmd"] != STREAM_SUBCMD_START or not parsed["session_id"]:
            raise RuntimeError("Invalid stream START identity")
        return parsed

    def stream_stop(self) -> dict:
        rsp = self.stream_ctrl_raw(bytes([STREAM_SUBCMD_STOP]), timeout_s=3.0)
        return parse_stream_target_stats(rsp)

    def stream_target_stats(self) -> dict:
        rsp = self._stream_ctrl_exchange(bytes([STREAM_SUBCMD_STATS]), timeout_s=2.0)
        return parse_stream_target_stats(rsp)

    def stream_mem_read(self, addr: int, *, size: int = 4, ap_index: int = 0) -> dict:
        """Perform an inline SWD memory read between samples while Wi-Fi streaming is active."""
        req = encode_stream_mem_op_req(addr, op=STREAM_MEM_OP_READ, size=size, ap_index=ap_index)
        rsp = self._stream_ctrl_exchange(req, timeout_s=2.0)
        return parse_stream_mem_op_rsp(rsp)

    def stream_mem_write(self, addr: int, value: int, *, size: int = 4, ap_index: int = 0) -> dict:
        """Perform an inline SWD memory write between samples while Wi-Fi streaming is active."""
        req = encode_stream_mem_op_req(addr, op=STREAM_MEM_OP_WRITE, size=size, value=value, ap_index=ap_index)
        rsp = self._stream_ctrl_exchange(req, timeout_s=2.0)
        return parse_stream_mem_op_rsp(rsp)

    def read_stream_batch(
        self,
        timeout_s: float = 0.5,
        var_sizes: Optional[Sequence[int]] = None,
    ) -> Optional[StreamBatch]:
        deadline = time.monotonic() + timeout_s
        with self._stream_cond:
            while not self._stream_queue:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return None
                self._stream_cond.wait(timeout=remaining)
            _seq, payload, rx_ns = self._stream_queue.popleft()
        sizes = var_sizes if var_sizes is not None else self._stream_var_sizes
        return parse_stream_batch(payload, var_sizes=sizes, received_ns=rx_ns)

    def drain_stream_batches(self, var_sizes: Optional[Sequence[int]] = None) -> list[StreamBatch]:
        with self._stream_cond:
            raw_items = list(self._stream_queue)
            self._stream_queue.clear()
        sizes = var_sizes if var_sizes is not None else self._stream_var_sizes
        return [parse_stream_batch(p, var_sizes=sizes, received_ns=ns) for _, p, ns in raw_items]

    def exchange(self, request: bytes) -> bytes:
        return self.submit_async(request).result()

    def close(self) -> None:
        if self._stream_active:
            try:
                self.stream_stop()
            except Exception:
                self._stream_active = False
        self._stop.set()
        self._sock_ready.set()
        with self._tx_lock:
            self._drop_socket(self._sock, "Backend closed")
        self._rx_thread.join(timeout=1.5)


def discover_wifi_probes(
    timeout_s: float = 1.0,
    broadcast_addr: str = "255.255.255.255",
    port: int = WIFI_DISCOVERY_PORT,
) -> list[dict]:
    """Broadcast a LAN UDP discovery request to nearby Wi-Fi probes."""
    found: dict[Tuple[str, str], dict] = {}
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.settimeout(min(0.15, max(0.05, timeout_s)))
        sock.sendto(WIFI_DISCOVERY_REQUEST, (broadcast_addr, port))
        deadline = time.monotonic() + max(0.05, timeout_s)
        retransmit_at = time.monotonic() + timeout_s * 0.45 if timeout_s >= 0.4 else None
        while True:
            now = time.monotonic()
            if now >= deadline:
                break
            if retransmit_at is not None and now >= retransmit_at:
                sock.sendto(WIFI_DISCOVERY_REQUEST, (broadcast_addr, port))
                retransmit_at = None
            sock.settimeout(min(0.15, max(0.02, deadline - now)))
            try:
                data, sender = sock.recvfrom(256)
            except socket.timeout:
                continue
            parsed = parse_wifi_discovery_reply(data)
            if parsed is not None:
                parsed["sender_ip"] = sender[0]
                found[(parsed["mac"], parsed["ipv4"])] = parsed
    finally:
        sock.close()
    return sorted(found.values(), key=lambda item: (-item["rssi"], item["mac"]))


TcpDapBackend = WifiTcpDapBackend
