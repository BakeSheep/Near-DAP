# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Near-DAP transport backends: overlapped binary/AT serial, Wi-Fi TCP, and offline mock."""

from __future__ import annotations

import collections
import re
import socket
import struct
import sys
import threading
import time
from typing import Callable, Deque, Optional, Tuple

from .constants import (
    BIN_CMD_DAP_SLE,
    BIN_CMD_DAP_WIRED,
    BIN_CMD_EXIT_BIN,
    BIN_CMD_PING,
    BIN_CMD_SET_INTV,
    BIN_CMD_SET_ROLE,
    BIN_HEADER_SIZE,
    BIN_MAGIC,
    BIN_STATUS_CRC_ERR,
    BIN_STATUS_OK,
    BIN_STATUS_PAYLOAD_SIZE,
    BIN_STATUS_SLE_LINK,
    DAP_DEFAULT_PACKET_COUNT,
    DAP_HID_PACKET_SIZE,
    DAP_PACKET_SIZE,
    DEFAULT_HIGH_BAUD,
    DEFAULT_SLE_INTERVAL,
    DEFAULT_WIRED_HIGH_BAUD,
    TCP_REQ_TYPE,
    TCP_RSP_TYPE,
    TCP_SIGNATURE,
)
from .protocol import (
    dap_command_length,
    encode_bin_frame,
    parse_bin_status,
    pop_bin_frame,
)
from .serial_win32 import Win32SerialPort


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

    __slots__ = ("_backend", "_cmd", "_seq", "_trimmed", "_event", "_status", "_payload", "_done")

    def __init__(self, backend: "SerialDapBackend", cmd: int, seq: int, trimmed: bytes) -> None:
        self._backend = backend
        self._cmd = cmd
        self._seq = seq
        self._trimmed = trimmed
        self._event = threading.Event()
        self._status: Optional[int] = None
        self._payload: bytes = b""
        self._done = False

    def deliver(self, status: int, payload: bytes) -> None:
        if self._event.is_set():
            return
        self._status = status
        self._payload = payload
        self._event.set()

    def result(self) -> bytes:
        if self._done:
            return self._payload
        try:
            rsp = self._backend._await_binary_op(self)
            self._payload = rsp
            self._done = True
            return rsp
        finally:
            self._backend._release_binary_op(self)


class DapBackend:
    """Abstract CMSIS-DAP command backend."""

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

    def disconnect_target(self) -> None:
        try:
            self.exchange(bytes([0x03]))  # ID_DAP_Disconnect
        except Exception:
            pass

    def close(self) -> None:
        pass


class MockDapBackend(DapBackend):
    """In-memory CMSIS-DAP v2.1.2 simulator for offline protocol testing."""

    def __init__(
        self,
        serial_number: str = "NEARDAP-MOCK01",
        packet_size: int = DAP_PACKET_SIZE,
        packet_count: int = DAP_DEFAULT_PACKET_COUNT,
    ) -> None:
        self._serial = serial_number
        self._packet_size = packet_size
        self._packet_count = packet_count
        self._lock = threading.Lock()
        self.commands_seen: list[bytes] = []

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

    ROLE_RE = re.compile(r"^\+E5ROLE:([A-Z]+),([A-Z]+),([A-Z]+),([0-9A-F]{12}),([0-9A-F]{12})$")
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
    ) -> None:
        self.port_name = port
        self.wireless = wireless
        self.at_baudrate = baudrate
        self.high_baud = (DEFAULT_HIGH_BAUD if wireless else DEFAULT_WIRED_HIGH_BAUD) if high_baud is None else high_baud
        self.target_sle_interval = sle_interval
        self.verbose = verbose

        self._at_lock = threading.Lock()
        self._submit_lock = threading.Lock()
        self._tx_lock = threading.Lock()
        self._tx_cond = threading.Condition()
        self._tx_queue: Deque[bytes] = collections.deque()
        self._tx_stop = threading.Event()
        self._tx_thread: Optional[threading.Thread] = None
        self._pending_lock = threading.Lock()
        self._pending: dict[Tuple[int, int], _BinaryPipelinedOp] = {}
        self._inflight_sem = threading.Semaphore(8)

        self._next_tag = 0
        self._next_seq = 1
        self._serial_number = "NEARDAP-0001"
        self._binary_mode = False
        self._packet_size = DAP_HID_PACKET_SIZE
        self._packet_count = 1
        self._bin_rx_buf = bytearray()
        self._rx_stop = threading.Event()
        self._rx_thread: Optional[threading.Thread] = None
        self.last_status: Optional[dict] = None

        initial_baud = self.high_baud if self.high_baud > 0 else baudrate
        factory = port_factory if port_factory is not None else Win32SerialPort
        self._serial = factory(port, baudrate=initial_baud)
        self._setup_session(link_wait_s)

    @property
    def packet_size(self) -> int:
        return self._packet_size

    @property
    def packet_count(self) -> int:
        return self._packet_count

    @property
    def binary_mode(self) -> bool:
        return self._binary_mode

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
        if r_type not in (BIN_CMD_DAP_SLE, BIN_CMD_DAP_WIRED):
            return
        with self._pending_lock:
            op = self._pending.get((r_type, r_seq))
        if op is not None:
            op.deliver(BIN_STATUS_CRC_ERR, b"")

    def _bin_rx_loop(self) -> None:
        buf = self._bin_rx_buf
        idle_ticks = 0
        while not self._rx_stop.is_set():
            try:
                chunk = self._serial.read_some(4096)
            except OSError:
                if self._rx_stop.is_set():
                    break
                time.sleep(0.005)
                continue
            if not chunk:
                if buf:
                    idle_ticks += 1
                    if idle_ticks >= 2:
                        if len(buf) >= BIN_HEADER_SIZE and buf[0] == BIN_MAGIC[0] and buf[1] == BIN_MAGIC[1]:
                            r_type, _flags, r_seq, r_len = struct.unpack_from("<BBHH", buf, 2)
                            if r_len <= DAP_PACKET_SIZE:
                                self._notify_rx_corrupt(r_type, r_seq)
                        buf.clear()
                        idle_ticks = 0
                continue
            idle_ticks = 0
            buf.extend(chunk)
            while True:
                parsed = pop_bin_frame(buf, max_payload=DAP_PACKET_SIZE, on_crc_fail=self._notify_rx_corrupt)
                if parsed is None:
                    break
                r_type, r_status, r_seq, r_payload = parsed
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
        frame = encode_bin_frame(msg_type, seq, payload)
        self._serial.write(frame)
        deadline = time.monotonic() + timeout_s
        while True:
            parsed = pop_bin_frame(self._bin_rx_buf, max_payload=DAP_PACKET_SIZE)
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
    ) -> Optional[Tuple[int, bytes]]:
        with self._submit_lock:
            seq = self._alloc_seq()
            op = _BinaryPipelinedOp(self, msg_type, seq, payload)
            key = (msg_type, seq)
            with self._pending_lock:
                self._pending[key] = op
            frame = encode_bin_frame(msg_type, seq, payload)
            self._enqueue_bin_tx(frame)
        try:
            if op._event.wait(timeout=timeout_s) and op._status is not None:
                return (op._status, op._payload)
            return None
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

    def _query_role_unlocked(self, timeout_s: float = 0.6) -> Optional[Tuple[str, str, str, str, str]]:
        self._serial.write(b"AT+E5ROLE?\r\n")
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            line = self._serial.readline(min(0.2, max(0.03, deadline - time.monotonic())))
            if line is None:
                continue
            m = self.ROLE_RE.match(line)
            if m:
                return (m.group(1), m.group(2), m.group(3), m.group(4), m.group(5))
            if line == "ERROR":
                return None
        return None

    def _set_role_unlocked(self, mode: str, timeout_s: float = 1.5) -> Optional[Tuple[str, str, str, str, str]]:
        self._serial.write(f"AT+E5ROLE={mode}\r\n".encode("ascii"))
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            line = self._serial.readline(min(0.2, max(0.03, deadline - time.monotonic())))
            if line is None:
                continue
            m = self.ROLE_RE.match(line)
            if m:
                return (m.group(1), m.group(2), m.group(3), m.group(4), m.group(5))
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

    def _setup_session(self, link_wait_s: float) -> None:
        status_dict: Optional[dict] = None

        if self.high_baud > 0:
            status_dict = self._probe_binary_init(timeout_s=0.10)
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
            at_status = self._query_role_unlocked()
            if at_status is not None:
                boot_mode, active_role, link_state, local_mac, peer_mac = at_status
                self._serial_number = f"NEARDAP-{local_mac}"
                print(
                    f"[Near-DAP] Board on {self.port_name}: boot={boot_mode} active={active_role} "
                    f"link={link_state} local={local_mac} peer={peer_mac}"
                )
                if self.wireless and active_role != "HOST":
                    print(f"[Near-DAP] Switching {self.port_name} to HOST role...")
                    at_status = self._set_role_unlocked("HOST") or at_status

            if self.high_baud > 0:
                status_dict = self._enter_binary_from_at(self.high_baud)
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
            self._start_tx_thread()
            self._start_rx_thread()
            if self.wireless and status_dict["active_role"] != "HOST":
                print(f"[Near-DAP] Switching {self.port_name} to HOST role...")
                res = self._bin_command_active(BIN_CMD_SET_ROLE, bytes([1, 0]), timeout_s=1.5)
                if res is not None and len(res[1]) >= BIN_STATUS_PAYLOAD_SIZE:
                    status_dict = parse_bin_status(res[1])

            if self.wireless:
                deadline = time.monotonic() + link_wait_s
                while status_dict["link_state"] != "READY" and time.monotonic() < deadline:
                    time.sleep(0.08)
                    res = self._bin_command_active(BIN_CMD_PING, b"", timeout_s=0.25)
                    if res is not None and res[0] == BIN_STATUS_OK and len(res[1]) >= BIN_STATUS_PAYLOAD_SIZE:
                        status_dict = parse_bin_status(res[1])

                if status_dict["link_state"] == "READY":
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
                    print(
                        f"[Near-DAP] Binary @ {status_dict['baudrate']} baud, pkt={status_dict['packet_size']}B ({pipe_tag}) | "
                        f"SLE READY: {status_dict['local_mac']} <-> {status_dict['peer_mac']} "
                        f"(PHY={status_dict['tx_phy']}, MCS={status_dict['mcs']}, "
                        f"MTU={status_dict['mtu_size']}, intv={status_dict['conn_interval_ms']:.2f}ms)"
                    )
                else:
                    print(
                        f"[Near-DAP] Binary @ {status_dict['baudrate']} baud, pkt={status_dict['packet_size']}B | "
                        "SLE link not ready yet (target offline or still connecting)."
                    )
            else:
                print(
                    f"[Near-DAP] Binary wired @ {status_dict['baudrate']} baud, "
                    f"pkt={status_dict['packet_size']}B, local={status_dict['local_mac']}"
                )
            self.last_status = status_dict
        else:
            if self.wireless:
                status = self._query_role_unlocked()
                deadline = time.monotonic() + link_wait_s
                while status is not None and status[2] != "READY" and time.monotonic() < deadline:
                    time.sleep(0.2)
                    status = self._query_role_unlocked() or status
                if status is not None and status[2] == "READY":
                    print(f"[Near-DAP] Legacy AT SLE READY: host={status[3]} <-> target={status[4]}")
                else:
                    print(
                        "[Near-DAP] Legacy AT mode active; SLE link not ready yet "
                        "(target offline or still connecting)."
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

    def submit_async(self, request: bytes) -> PipelinedOp:
        trimmed = request[: dap_command_length(request, self._packet_size)]
        if not trimmed or len(trimmed) > self._packet_size:
            return _CompletedOp(bytes([0xFF]))
        if not self._binary_mode:
            return _CompletedOp(self._exchange_at(trimmed))

        self._inflight_sem.acquire()
        cmd = BIN_CMD_DAP_SLE if self.wireless else BIN_CMD_DAP_WIRED
        with self._submit_lock:
            seq = self._alloc_seq()
            op = _BinaryPipelinedOp(self, cmd, seq, trimmed)
            key = (cmd, seq)
            with self._pending_lock:
                self._pending[key] = op
            try:
                frame = encode_bin_frame(cmd, seq, trimmed)
                self._enqueue_bin_tx(frame)
            except Exception:
                with self._pending_lock:
                    self._pending.pop(key, None)
                self._inflight_sem.release()
                raise
        return op

    def _release_binary_op(self, op: _BinaryPipelinedOp) -> None:
        with self._pending_lock:
            self._pending.pop((op._cmd, op._seq), None)
        self._inflight_sem.release()

    def _fallback_error_reply(self, trimmed: bytes) -> bytes:
        if trimmed[0] == 0x02:
            return bytes([0x02, 0x00])
        if trimmed[0] in (0x05, 0x06):
            return bytes([trimmed[0], 0x00, 0x07])
        return bytes([trimmed[0], 0xFF])

    def _await_binary_op(self, op: _BinaryPipelinedOp) -> bytes:
        timeouts = (0.35, 0.80, 1.25) if self.wireless else (0.25, 0.50, 0.80)
        reply: Optional[bytes] = None
        timeout_idx = 0
        crc_retries = 0
        max_crc_retries = 8

        while True:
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
                    crc_retries += 1
                    if self.verbose:
                        print(f"[Near-DAP] UART CRC/order NACK (seq={op._seq}, crc_retry={crc_retries}), retrying...")
                    if crc_retries > 2:
                        time.sleep(0.002)
                    op._event.clear()
                    op._status = None
                    frame = encode_bin_frame(op._cmd, op._seq, op._trimmed)
                    self._enqueue_bin_tx(frame)
                    continue
                reply = None
                break

            timeout_idx += 1
            if timeout_idx >= len(timeouts):
                break
            if self.verbose:
                print(f"[Near-DAP] Binary frame timeout (seq={op._seq}, attempt={timeout_idx}), retrying...")
            time.sleep(0.02)
            op._event.clear()
            op._status = None
            frame = encode_bin_frame(op._cmd, op._seq, op._trimmed)
            self._enqueue_bin_tx(frame)

        if reply is None and self.wireless:
            if op._trimmed[0] == 0x00:  # ID_DAP_Info local fallback while target offline
                res = self._bin_command_active(BIN_CMD_DAP_WIRED, op._trimmed, timeout_s=0.8)
                if res is not None and res[0] == BIN_STATUS_OK and res[1]:
                    return res[1]
            elif op._trimmed[0] == 0x03:
                return bytes([0x03, 0x00])
            elif op._trimmed[0] == 0x01:
                return bytes([0x01, 0x00])

        if reply is None:
            return self._fallback_error_reply(op._trimmed)
        return reply

    def _invoke_at_unlocked(self, at_cmd: str, payload: bytes, timeout_s: float = 2.0) -> Optional[bytes]:
        tag = f"{self._next_tag:04X}"
        self._next_tag = (self._next_tag + 1) & 0xFFFF
        hex_payload = payload.hex().upper()
        cmd_line = f"AT+{at_cmd}={tag}{hex_payload}\r\n".encode("ascii")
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

            if reply is None and self.wireless:
                if trimmed[0] == 0x00:
                    reply = self._invoke_at_unlocked("E5DAP", trimmed, timeout_s=1.0)
                elif trimmed[0] == 0x03:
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
            try:
                self._bin_command_active(BIN_CMD_EXIT_BIN, b"", timeout_s=0.25)
            except Exception:
                pass
            self._binary_mode = False
        self._stop_tx_thread()
        self._stop_rx_thread()
        self._serial.close()


class _TcpPipelinedOp(PipelinedOp):
    """In-flight CMSIS-DAP TCP exchange resolved in FIFO order by WifiTcpDapBackend."""

    __slots__ = ("_backend", "_trimmed", "_event", "_payload", "_error", "_done")

    def __init__(self, backend: "WifiTcpDapBackend", trimmed: bytes) -> None:
        self._backend = backend
        self._trimmed = trimmed
        self._event = threading.Event()
        self._payload: bytes = b""
        self._error: Optional[str] = None
        self._done = False

    def deliver(self, payload: bytes, error: Optional[str] = None) -> None:
        if self._event.is_set():
            return
        self._payload = payload
        self._error = error
        self._event.set()

    def result(self) -> bytes:
        if self._done:
            return self._payload
        try:
            rsp = self._backend._await_op(self)
            self._payload = rsp
            self._done = True
            return rsp
        finally:
            self._backend._release_op()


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
        self.host = host
        self.port = port
        self._packet_count = max(1, min(16, int(pipeline_depth)))
        self._packet_size = DAP_PACKET_SIZE
        self._timeout_s = timeout_s
        self.verbose = verbose
        self._serial = f"NEARDAP-WIFI-{re.sub(r'[^0-9A-Za-z]', '', host)[-12:] or 'TCP'}"

        self._tx_lock = threading.Lock()
        self._pending_lock = threading.Lock()
        self._pending_q: Deque[_TcpPipelinedOp] = collections.deque()
        self._inflight_sem = threading.Semaphore(self._packet_count)
        self._sock: Optional[socket.socket] = None
        self._sock_ready = threading.Event()
        self._stop = threading.Event()
        self._rx_thread = threading.Thread(target=self._rx_loop, name="near-dap-wifi-rx", daemon=True)
        self._rx_thread.start()

        with self._tx_lock:
            self._ensure_connected_locked()
        self._probe_info()

    @property
    def packet_size(self) -> int:
        return self._packet_size

    @property
    def packet_count(self) -> int:
        return self._packet_count

    def get_serial_number(self) -> str:
        return self._serial

    def _ensure_connected_locked(self) -> socket.socket:
        if self._sock is not None:
            return self._sock
        sock = socket.create_connection((self.host, self.port), timeout=self._timeout_s)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(0.5)
        self._sock = sock
        self._sock_ready.set()
        if self.verbose:
            print(f"[Near-DAP] Connected Wi-Fi DAP TCP {self.host}:{self.port} (pipe={self._packet_count})")
        return sock

    def _drop_socket(self, sock: Optional[socket.socket], reason: str) -> None:
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass
        if self._sock is sock:
            self._sock = None
            self._sock_ready.clear()
        with self._pending_lock:
            while self._pending_q:
                self._pending_q.popleft().deliver(b"", error=reason)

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
                sig, length, pkt_type, _rsv = struct.unpack("<IHBB", hdr)
                if sig != TCP_SIGNATURE or pkt_type != TCP_RSP_TYPE or length < 1 or length > 1024:
                    self._drop_socket(sock, "Invalid Wi-Fi DAP TCP frame")
                    continue
                payload = self._recv_exact_interruptible(sock, length)
                if payload is None:
                    self._drop_socket(sock, "Wi-Fi DAP EOF mid-frame")
                    continue
                with self._pending_lock:
                    op = self._pending_q.popleft() if self._pending_q else None
                if op is not None:
                    op.deliver(payload)
            except OSError as exc:
                self._drop_socket(sock, f"Wi-Fi DAP RX error: {exc}")

    def _recv_exact_interruptible(self, sock: socket.socket, size: int) -> Optional[bytes]:
        buf = bytearray()
        while len(buf) < size and not self._stop.is_set():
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
            if 64 <= pkt_sz <= 1024:
                self._packet_size = pkt_sz
        rsp_sn = self.exchange(bytes([0x00, 0x03]))
        if len(rsp_sn) >= 3 and rsp_sn[0] == 0x00 and rsp_sn[1] > 0:
            raw_sn = rsp_sn[2 : 2 + rsp_sn[1]].rstrip(b"\x00").decode("ascii", errors="ignore").strip()
            if raw_sn:
                self._serial = raw_sn

    def _fallback_error_reply(self, trimmed: bytes) -> bytes:
        if trimmed[0] == 0x02:
            return bytes([0x02, 0x00])
        if trimmed[0] in (0x05, 0x06):
            return bytes([trimmed[0], 0x00, 0x07])
        return bytes([trimmed[0], 0xFF])

    def _release_op(self) -> None:
        self._inflight_sem.release()

    def _await_op(self, op: _TcpPipelinedOp) -> bytes:
        if not op._event.wait(timeout=self._timeout_s) or op._error is not None or not op._payload:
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
        self._inflight_sem.acquire()
        op = _TcpPipelinedOp(self, trimmed)
        frame = struct.pack("<IHBB", TCP_SIGNATURE, len(trimmed), TCP_REQ_TYPE, 0) + trimmed
        last_exc: Optional[Exception] = None
        for attempt in range(2):
            with self._tx_lock:
                try:
                    sock = self._ensure_connected_locked()
                    with self._pending_lock:
                        self._pending_q.append(op)
                    sock.sendall(frame)
                    return op
                except OSError as exc:
                    last_exc = exc
                    with self._pending_lock:
                        try:
                            self._pending_q.remove(op)
                        except ValueError:
                            pass
                    self._drop_socket(self._sock, f"Wi-Fi DAP TX error: {exc}")
                    if attempt == 0:
                        continue
        self._inflight_sem.release()
        if self.verbose and last_exc is not None:
            print(f"[Near-DAP] Wi-Fi DAP send failed: {last_exc}", file=sys.stderr)
        return _CompletedOp(self._fallback_error_reply(trimmed))

    def exchange(self, request: bytes) -> bytes:
        return self.submit_async(request).result()

    def close(self) -> None:
        self._stop.set()
        self._sock_ready.set()
        with self._tx_lock:
            self._drop_socket(self._sock, "Backend closed")
        self._rx_thread.join(timeout=1.5)
