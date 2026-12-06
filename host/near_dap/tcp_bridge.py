# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Pipelined OpenOCD CMSIS-DAP TCP bridge with single-client mutual exclusion."""

from __future__ import annotations

import queue
import socket
import struct
import sys
import threading
from typing import Optional, Tuple

from .backends import DapBackend, PipelinedOp
from .constants import TCP_REQ_TYPE, TCP_RSP_TYPE, TCP_SIGNATURE
from .protocol import recv_exact


class OpenOcdTcpBridge:
    """Serves OpenOCD's CMSIS-DAP TCP backend protocol with in-order async pipelining.

    Only one TCP debug client is served at a time so stateful SWD sequences
    cannot be interleaved by a concurrent connection.
    """

    def __init__(self, host: str, port: int, backend: DapBackend, verbose: bool = False) -> None:
        self.backend = backend
        self.verbose = verbose
        self._client_lock = threading.Lock()
        self._stop = threading.Event()
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind((host, port))
        self._sock.listen(2)
        self._sock.settimeout(0.5)
        self.bound_port = self._sock.getsockname()[1]

    def _handle_client(self, conn: socket.socket) -> None:
        if not self._client_lock.acquire(blocking=False):
            if self.verbose:
                print("[TCP] Rejecting concurrent OpenOCD TCP client while a session is active.", file=sys.stderr)
            try:
                conn.close()
            except OSError:
                pass
            return

        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        max_len = self.backend.packet_size
        out_q: "queue.Queue[Optional[Tuple[PipelinedOp, bool]]]" = queue.Queue()
        client_closed = threading.Event()
        handled_any = False

        def writer_loop() -> None:
            try:
                while True:
                    item = out_q.get()
                    if item is None:
                        break
                    op, is_pkt_count_query = item
                    rsp = op.result()
                    # OpenOCD's cmsis_dap_tcp backend breaks on non-blocking peek_socket when packet_count > 1.
                    if is_pkt_count_query and len(rsp) >= 3 and rsp[0] == 0x00 and rsp[1] == 0x01 and rsp[2] > 1:
                        rsp = bytes([0x00, 0x01, 1]) + rsp[3:]
                    out = struct.pack("<IHBB", TCP_SIGNATURE, len(rsp), TCP_RSP_TYPE, 0) + rsp
                    conn.sendall(out)
            except OSError:
                client_closed.set()

        writer = threading.Thread(target=writer_loop, name="near-dap-tcp-tx", daemon=True)
        writer.start()
        try:
            while not self._stop.is_set() and not client_closed.is_set():
                hdr = recv_exact(conn, 8)
                if hdr is None:
                    break
                sig, length, pkt_type, _rsv = struct.unpack("<IHBB", hdr)
                if sig != TCP_SIGNATURE or pkt_type != TCP_REQ_TYPE or length < 1 or length > max_len:
                    break
                req = recv_exact(conn, length)
                if req is None:
                    break
                handled_any = True
                is_pkt_count_query = len(req) >= 2 and req[0] == 0x00 and req[1] == 0xFE
                op = self.backend.submit_async(req)
                out_q.put((op, is_pkt_count_query))
        except (OSError, EOFError):
            pass
        finally:
            out_q.put(None)
            writer.join(timeout=1.5)
            try:
                conn.close()
            except OSError:
                pass
            if handled_any:
                self.backend.disconnect_target()
            self._client_lock.release()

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
