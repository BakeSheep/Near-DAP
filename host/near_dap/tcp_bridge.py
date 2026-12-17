# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Pipelined OpenOCD CMSIS-DAP TCP bridge with autonomous high-speed streaming support."""

from __future__ import annotations

import collections
import queue
import socket
import struct
import sys
import threading
import time
from typing import Deque, Optional, Tuple

from .backends import DapBackend, DapSession, PipelinedOp, _CompletedOp
from .constants import (
    DAP_PRODUCT_FW_VERSION,
    FW_FEAT_SLE_RX_DMA_ACTIVE,
    STREAM_START_RSP_SIZE,
    STREAM_STATS_RSP_SIZE,
    STREAM_STATUS_OK,
    STREAM_STATUS_BUSY,
    STREAM_STATUS_PARAM_ERR,
    STREAM_STATUS_STOP_TIMEOUT,
    STREAM_SUBCMD_START,
    STREAM_SUBCMD_STATS,
    STREAM_SUBCMD_STOP,
    TCP_REQ_TYPE,
    TCP_RSP_TYPE,
    TCP_SIGNATURE,
    TCP_STREAM_CTRL_REQ_TYPE,
    TCP_STREAM_CTRL_RSP_TYPE,
    TCP_STREAM_DATA_TYPE,
)
from .protocol import recv_exact

# Padded DAP_Info exchange. The counted bytes stay unchanged for legacy
# clients. Only an explicit echo by this TCP connection opens its window.
_PIPELINE_V1 = b"DAPP\x01"
_PACKET_SIZE = b"\x00\xff"
_PACKET_COUNT = b"\x00\xfe"
_SLE_PIPELINE_MIN_RSSI_DBM = -75


def sle_pipeline_limit(
    backend: DapBackend,
    *,
    bypass_rssi_gate: bool = False,
    max_window: Optional[int] = None,
    status_out: Optional[dict] = None,
) -> int:
    query = getattr(backend, "query_status", None)
    if not getattr(backend, "wireless", False) or not callable(query):
        return 1
    # A long-lived bridge can outlast multiple radio connections. A failed
    # PING leaves last_status unchanged, so only trust this reply.
    try:
        status = query()
    except (OSError, ValueError, RuntimeError):
        return 1
    if not status:
        return 1
    if status_out is not None:
        status_out.clear()
        status_out.update(status)
    rssi = status.get("sle_rssi")
    if not bypass_rssi_gate and isinstance(rssi, (int, float)) and rssi < 0 and rssi < _SLE_PIPELINE_MIN_RSSI_DBM:
        return 1
    if (
        status.get("host_ready")
        and status.get("pipelined")
        and status.get("tx_phy") == "4M"
        and status.get("baudrate") == 2000000
        and status.get("conn_interval") == 12
        and status.get("packet_size") == 1024
        and (status.get("features") or 0) & FW_FEAT_SLE_RX_DMA_ACTIVE
    ):
        # Three and four tied on the H750. Keep one more slot in reserve.
        cap = 3 if max_window is None else max(1, min(3, int(max_window)))
        return min(cap, backend.packet_count)
    return 1


def _stream_error_rsp(subcmd: int, status: int = STREAM_STATUS_PARAM_ERR) -> bytes:
    if subcmd == STREAM_SUBCMD_START:
        return bytes([subcmd & 0xFF, status & 0xFF]) + b"\x00" * (STREAM_START_RSP_SIZE - 2)
    if subcmd in (STREAM_SUBCMD_STOP, STREAM_SUBCMD_STATS):
        return bytes([subcmd & 0xFF, status & 0xFF]) + b"\x00" * (STREAM_STATS_RSP_SIZE - 2)
    return bytes([subcmd & 0xFF, status & 0xFF])


class OpenOcdTcpBridge:
    """Serves OpenOCD CMSIS-DAP TCP (types 1/2) and Near-DAP autonomous streaming (types 3/4/5).

    Only one TCP debug client is served at a time so stateful SWD sequences
    cannot be interleaved by a concurrent connection. Standard OpenOCD clients
    using only ``TCP_REQ_TYPE`` (1) receive ``TCP_RSP_TYPE`` (2) with
    ``DAP_Info(PacketCount)`` capped to 1 by default and never see unsolicited
    stream frames. Clients supporting pipelining can opt into a larger cap.
    """

    def __init__(
        self,
        host: str,
        port: int,
        backend: DapBackend,
        verbose: bool = False,
        max_packet_count: Optional[int] = None,
        packet_count_trace: Optional[list[int]] = None,
        *,
        bypass_rssi_gate: bool = False,
        negotiated_limit: Optional[int] = None,
        connection_telemetry: Optional[list[dict]] = None,
    ) -> None:
        self.backend = backend
        self.verbose = verbose
        self._max_packet_count = None if max_packet_count is None else max(1, int(max_packet_count))
        self._packet_count_trace = packet_count_trace
        self._bypass_rssi_gate = bool(bypass_rssi_gate)
        self._negotiated_limit = None if negotiated_limit is None else max(1, min(3, int(negotiated_limit)))
        self._connection_telemetry = connection_telemetry
        self.last_connection_telemetry: Optional[dict] = None
        self._state_cond = threading.Condition()
        self._client_state = "idle"  # "idle" | "active" | "closing"
        self._stop = threading.Event()
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind((host, port))
        self._sock.listen(2)
        self._sock.settimeout(0.5)
        self.bound_port = self._sock.getsockname()[1]

    def _handle_client(self, conn: socket.socket) -> None:
        with self._state_cond:
            if self._client_state == "closing":
                deadline = time.monotonic() + 1.0
                while self._client_state == "closing" and not self._stop.is_set():
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        break
                    self._state_cond.wait(timeout=remaining)
            if self._client_state != "idle":
                if self.verbose:
                    print("[TCP] Rejecting concurrent OpenOCD TCP client while a session is active.", file=sys.stderr)
                try:
                    conn.close()
                except OSError:
                    pass
                return
            self._client_state = "active"

        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        max_len = self.backend.packet_size
        send_lock = threading.Lock()
        out_q: "queue.Queue[Optional[Tuple[PipelinedOp, bytes]]]" = queue.Queue(maxsize=2 * self.backend.packet_count)
        offer = None if self._max_packet_count is None else 1
        client_closed = threading.Event()
        target = DapSession(self.backend)
        inflight_lock = threading.Lock()
        inflight_count = 0
        telemetry: dict = {
            "offered_limit": 1,
            "client_acked_dapp_v1": False,
            "packet_count_replies": [],
            "final_packet_count": self._max_packet_count or 1,
            "peak_inflight": 0,
            "requests_handled": 0,
            "bypass_rssi_gate": self._bypass_rssi_gate,
            "negotiated_limit_cap": self._negotiated_limit,
            "status_snapshot": None,
        }
        self.last_connection_telemetry = telemetry
        if self._connection_telemetry is not None:
            self._connection_telemetry.append(telemetry)

        stream_cond = threading.Condition()
        stream_q: Deque[Tuple[int, bytes]] = collections.deque()
        stream_max_queue = 512
        stream_gate = False
        stream_stop_flag = False
        stream_in_flight = False
        stream_writer: Optional[threading.Thread] = None
        stream_callback_attached = False
        stream_active = False
        stream_start_requested = False
        stream_session_id: Optional[int] = None

        def stop_io() -> None:
            client_closed.set()
            try:
                conn.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

        def send_tcp_frame(pkt_type: int, payload: bytes, flags: int = 0) -> None:
            out = struct.pack("<IHBB", TCP_SIGNATURE, len(payload), pkt_type, flags & 0xFF) + payload
            with send_lock:
                conn.sendall(out)

        def on_stream_data(seq: int, payload: bytes, _rx_ns: int) -> None:
            with stream_cond:
                if stream_stop_flag or len(payload) < 4:
                    return
                if stream_session_id is not None and struct.unpack_from("<H", payload, 2)[0] != stream_session_id:
                    return
                if len(stream_q) >= stream_max_queue:
                    stream_q.popleft()
                stream_q.append((seq & 0xFF, payload))
                if stream_gate:
                    stream_cond.notify()

        def stream_writer_loop() -> None:
            nonlocal stream_in_flight
            try:
                while True:
                    with stream_cond:
                        while not stream_stop_flag and (not stream_gate or not stream_q):
                            stream_cond.wait(timeout=0.1)
                        if stream_stop_flag:
                            break
                        seq_byte, payload = stream_q.popleft()
                        stream_in_flight = True
                    try:
                        send_tcp_frame(TCP_STREAM_DATA_TYPE, payload, flags=seq_byte)
                    finally:
                        with stream_cond:
                            stream_in_flight = False
                            if not stream_q:
                                stream_cond.notify_all()
            except OSError:
                stop_io()
                with stream_cond:
                    stream_in_flight = False
                    stream_cond.notify_all()

        def ensure_stream_writer() -> None:
            nonlocal stream_writer
            if stream_writer is None:
                stream_writer = threading.Thread(target=stream_writer_loop, name="near-dap-tcp-stream-tx", daemon=True)
                stream_writer.start()

        def detach_stream_callback() -> None:
            nonlocal stream_callback_attached, stream_gate, stream_session_id
            if stream_callback_attached:
                self.backend.set_stream_callback(None)
                stream_callback_attached = False
            with stream_cond:
                stream_gate = False
                stream_session_id = None
                stream_q.clear()
                stream_cond.notify_all()

        def writer_loop() -> None:
            nonlocal inflight_count
            offered = 0
            cap = self._max_packet_count or 1
            while True:
                item = out_q.get()
                try:
                    if item is None:
                        break
                    op, query = item
                    try:
                        rsp = op.result()
                    finally:
                        with inflight_lock:
                            inflight_count = max(0, inflight_count - 1)
                    if client_closed.is_set():
                        continue
                    if query.startswith(_PACKET_SIZE):
                        offered = 0
                        if query == _PACKET_SIZE and offer and offer > 1 and rsp == b"\x00\x02\x00\x04":
                            offered = offer
                            telemetry["offered_limit"] = offer
                            rsp += _PIPELINE_V1
                        else:
                            telemetry["offered_limit"] = 1
                    elif query.startswith(_PACKET_COUNT):
                        acknowledged = offered if query == _PACKET_COUNT + _PIPELINE_V1 else 0
                        offered = 0
                        if len(rsp) >= 3 and rsp[:2] == b"\x00\x01":
                            if acknowledged and rsp[2]:
                                cap = min(acknowledged, rsp[2])
                                telemetry["client_acked_dapp_v1"] = True
                            pkt_count_cap = max(1, min(cap, self.backend.packet_count))
                            if rsp[2] > pkt_count_cap:
                                rsp = bytes([0x00, 0x01, pkt_count_cap]) + rsp[3:]
                            telemetry["final_packet_count"] = rsp[2]
                            telemetry["packet_count_replies"].append(rsp[2])
                            if self._packet_count_trace is not None:
                                self._packet_count_trace.append(rsp[2])
                    send_tcp_frame(TCP_RSP_TYPE, rsp)
                except Exception as exc:
                    if self.verbose:
                        print(f"[TCP] DAP exchange failed: {exc}", file=sys.stderr)
                    stop_io()
                finally:
                    out_q.task_done()

        writer = threading.Thread(target=writer_loop, name="near-dap-tcp-tx", daemon=True)
        writer.start()
        try:
            while not self._stop.is_set() and not client_closed.is_set():
                hdr = recv_exact(conn, 8)
                if hdr is None:
                    break
                sig, length, pkt_type, rsv = struct.unpack("<IHBB", hdr)
                if (
                    sig != TCP_SIGNATURE
                    or pkt_type not in (TCP_REQ_TYPE, TCP_STREAM_CTRL_REQ_TYPE)
                    or rsv != 0
                    or length < 1
                    or length > max_len
                ):
                    break
                req = recv_exact(conn, length)
                if req is None:
                    break
                if pkt_type == TCP_STREAM_CTRL_REQ_TYPE:
                    out_q.join()
                    if client_closed.is_set():
                        break
                    subcmd = req[0]
                    if not self.backend.supports_stream:
                        send_tcp_frame(TCP_STREAM_CTRL_RSP_TYPE, _stream_error_rsp(subcmd, STREAM_STATUS_PARAM_ERR))
                        continue
                    if subcmd == STREAM_SUBCMD_START:
                        if stream_active or not target.claim_target():
                            send_tcp_frame(TCP_STREAM_CTRL_RSP_TYPE, _stream_error_rsp(subcmd, STREAM_STATUS_BUSY))
                            continue
                        ensure_stream_writer()
                        with stream_cond:
                            stream_gate = False
                            stream_q.clear()
                        self.backend.set_stream_callback(on_stream_data)
                        stream_callback_attached = True
                        stream_start_requested = True
                        try:
                            rsp = self.backend.stream_ctrl_raw(req, timeout_s=3.0)
                        except Exception as exc:
                            if self.verbose:
                                print(f"[TCP] Stream start error: {exc}", file=sys.stderr)
                            detach_stream_callback()
                            send_tcp_frame(
                                TCP_STREAM_CTRL_RSP_TYPE, _stream_error_rsp(subcmd, STREAM_STATUS_PARAM_ERR)
                            )
                            continue
                        if len(rsp) >= STREAM_START_RSP_SIZE and rsp[1] == STREAM_STATUS_OK:
                            stream_active = True
                        send_tcp_frame(TCP_STREAM_CTRL_RSP_TYPE, rsp)
                        if stream_active:
                            with stream_cond:
                                stream_session_id = struct.unpack_from("<H", rsp, 8)[0]
                                stream_q = collections.deque(
                                    item for item in stream_q if struct.unpack_from("<H", item[1], 2)[0] == stream_session_id
                                )
                                stream_gate = True
                                stream_cond.notify_all()
                        else:
                            detach_stream_callback()
                    elif subcmd == STREAM_SUBCMD_STOP:
                        if not target.claim_target():
                            send_tcp_frame(TCP_STREAM_CTRL_RSP_TYPE, _stream_error_rsp(subcmd, STREAM_STATUS_BUSY))
                            continue
                        try:
                            rsp = self.backend.stream_ctrl_raw(req, timeout_s=3.0)
                        except Exception as exc:
                            if self.verbose:
                                print(f"[TCP] Stream stop error: {exc}", file=sys.stderr)
                            rsp = _stream_error_rsp(subcmd, STREAM_STATUS_PARAM_ERR)
                        # Wait briefly for any batches queued before STOP reply (including FINAL) to flush.
                        drain_deadline = time.monotonic() + 0.8
                        with stream_cond:
                            while (stream_q or stream_in_flight) and not client_closed.is_set():
                                remaining = drain_deadline - time.monotonic()
                                if remaining <= 0:
                                    break
                                stream_cond.wait(timeout=remaining)
                            drained = not stream_q and not stream_in_flight
                        if not drained and len(rsp) >= 2 and rsp[1] == STREAM_STATUS_OK:
                            rsp = rsp[:1] + bytes([STREAM_STATUS_STOP_TIMEOUT]) + rsp[2:]
                        send_tcp_frame(TCP_STREAM_CTRL_RSP_TYPE, rsp)
                        if (len(rsp) >= STREAM_STATS_RSP_SIZE and rsp[0] == subcmd
                                and rsp[1] == STREAM_STATUS_OK and rsp[2] == 0 and stream_session_id
                                and struct.unpack_from("<H", rsp, 4)[0] == stream_session_id):
                            stream_active = False
                            detach_stream_callback()
                    else:
                        try:
                            rsp = self.backend.stream_ctrl_raw(req, timeout_s=2.0)
                        except Exception as exc:
                            if self.verbose:
                                print(f"[TCP] Stream ctrl error: {exc}", file=sys.stderr)
                            rsp = _stream_error_rsp(subcmd, STREAM_STATUS_PARAM_ERR)
                        send_tcp_frame(TCP_STREAM_CTRL_RSP_TYPE, rsp)
                    continue

                if stream_callback_attached and not stream_active:
                    detach_stream_callback()
                query = req if req[0] == 0 else b""
                # Avoid PINGs for port probes and clients without discovery.
                if query == _PACKET_SIZE and offer is None:
                    snap: dict = {}
                    offer = sle_pipeline_limit(
                        self.backend,
                        bypass_rssi_gate=self._bypass_rssi_gate,
                        max_window=self._negotiated_limit,
                        status_out=snap,
                    )
                    if snap:
                        telemetry["status_snapshot"] = {
                            "conn_interval": snap.get("conn_interval"),
                            "tx_phy": snap.get("tx_phy"),
                            "mcs": snap.get("mcs"),
                            "sle_rssi": snap.get("sle_rssi"),
                            "baudrate": snap.get("baudrate"),
                            "packet_size": snap.get("packet_size"),
                            "rx_dma_active": bool((snap.get("features") or 0) & FW_FEAT_SLE_RX_DMA_ACTIVE),
                        }
                if req == _PACKET_COUNT + _PIPELINE_V1:
                    req = _PACKET_COUNT
                if req[:2] == b"\x00\x09":
                    op = _CompletedOp(bytes([0x00, len(DAP_PRODUCT_FW_VERSION)]) + DAP_PRODUCT_FW_VERSION)
                else:
                    op = target.submit(req)
                if req[0] != 0x07:  # DAP_TransferAbort has no response.
                    with inflight_lock:
                        inflight_count += 1
                        telemetry["requests_handled"] += 1
                        if inflight_count > telemetry["peak_inflight"]:
                            telemetry["peak_inflight"] = inflight_count
                    out_q.put((op, query))
        except (OSError, EOFError):
            pass
        finally:
            with self._state_cond:
                self._client_state = "closing"
            stop_io()
            if stream_callback_attached:
                detach_stream_callback()
            with stream_cond:
                stream_stop_flag = True
                stream_cond.notify_all()
            if stream_writer is not None:
                stream_writer.join()
            out_q.put(None)
            writer.join()
            try:
                conn.close()
            except OSError:
                pass
            try:
                target.close(stop_stream=stream_start_requested)
            finally:
                with self._state_cond:
                    self._client_state = "idle"
                    self._state_cond.notify_all()

    def serve_forever(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _addr = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle_client, args=(conn,), daemon=True).start()

    def stop(self) -> None:
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass
