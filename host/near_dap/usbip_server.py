# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Pipelined USB/IP v1.1.1 server exposing a virtual CMSIS-DAP probe."""

from __future__ import annotations

import collections
import queue
import socket
import struct
import sys
import threading
from typing import Deque, Optional, Tuple

from .backends import DapBackend, DapSession, PipelinedOp, _CompletedOp
from .constants import (
    DAP_HID_PACKET_SIZE,
    ERR_ECONNRESET,
    ERR_ENOSPC,
    ERR_EPIPE,
    MAX_USBIP_TRANSFER_LEN,
    MS_OS_VENDOR_CODE,
    OP_REP_DEVLIST,
    OP_REP_IMPORT,
    OP_REQ_DEVLIST,
    OP_REQ_IMPORT,
    USBIP_CMD_SUBMIT,
    USBIP_CMD_UNLINK,
    USBIP_DIR_IN,
    USBIP_DIR_OUT,
    USBIP_RET_SUBMIT,
    USBIP_RET_UNLINK,
    USBIP_VERSION,
)
from .descriptors import HID_REPORT_DESC, VirtualCmsisDapDescriptors
from .protocol import recv_exact

_MAX_PENDING_IN = 64
_MAX_REPLY_BYTES = 32 * 1024


class UsbipSession:
    """Handles one attached USB/IP client connection with full in-order pipelining."""

    def __init__(
        self,
        conn: socket.socket,
        desc: VirtualCmsisDapDescriptors,
        backend: DapBackend,
        verbose: bool = False,
    ) -> None:
        self.conn = conn
        self.desc = desc
        self._target = DapSession(backend)
        self.verbose = verbose
        self.configuration = 1
        self._send_lock = threading.Lock()
        self._in_lock = threading.Lock()
        self._pending_in: Deque[Tuple[int, int]] = collections.deque()
        self._pending_rsp: Deque[bytes] = collections.deque()
        self._reply_bytes_reserved = 0
        self._inflight_queue: "queue.Queue[Optional[Tuple[bytes, PipelinedOp]]]" = queue.Queue()
        self._closed = threading.Event()
        self._worker = threading.Thread(target=self._dap_worker, name="near-dap-urb", daemon=True)
        self._worker.start()

    def _send_ret_submit(self, seqnum: int, status: int, actual_length: int, data: bytes = b"") -> None:
        header = struct.pack(
            ">IIIIIiiiii8s",
            USBIP_RET_SUBMIT,
            seqnum,
            0,
            0,
            0,
            status,
            actual_length,
            0,
            0,
            0,
            b"\x00" * 8,
        )
        with self._send_lock:
            if not self._closed.is_set():
                self.conn.sendall(header + data)

    def _send_ret_unlink(self, seqnum: int, status: int) -> None:
        header = struct.pack(
            ">IIIIIi24s",
            USBIP_RET_UNLINK,
            seqnum,
            0,
            0,
            0,
            status,
            b"\x00" * 24,
        )
        with self._send_lock:
            if not self._closed.is_set():
                self.conn.sendall(header)

    def _deliver_in_payload(self, payload: bytes) -> None:
        payload = payload[:self.desc.max_packet_size]
        if self.desc.protocol == "hid":
            payload = payload[:DAP_HID_PACKET_SIZE].ljust(DAP_HID_PACKET_SIZE, b"\x00")
        target: Optional[Tuple[int, int]] = None
        with self._in_lock:
            if self._pending_in:
                target = self._pending_in.popleft()
                self._reply_bytes_reserved -= self.desc.max_packet_size
            else:
                self._pending_rsp.append(payload)
        if target is not None:
            in_seq, max_len = target
            data = payload[:max_len]
            self._send_ret_submit(in_seq, 0, len(data), data)

    def _handle_dap_out(self, seqnum: int, out_data: bytes) -> None:
        if not out_data:
            self._send_ret_submit(seqnum, 0, 0)
            return
        expects_reply = out_data[0] != 0x07  # DAP_TransferAbort has no IN reply.
        status = 0
        if expects_reply:
            with self._in_lock:
                if self._reply_bytes_reserved + self.desc.max_packet_size > _MAX_REPLY_BYTES:
                    status = ERR_ENOSPC
                else:
                    self._reply_bytes_reserved += self.desc.max_packet_size
        self._send_ret_submit(seqnum, status, 0 if status else len(out_data))
        if status:
            return
        try:
            op = self._target.submit(out_data)
        except Exception as exc:
            if self.verbose:
                print(f"[USB/IP] DAP submit error: {exc}", file=sys.stderr)
            op = _CompletedOp(bytes([0xFF]))
        if expects_reply:
            self._inflight_queue.put((out_data[:2], op))

    def _clear_pending_replies(self) -> None:
        with self._in_lock:
            self._reply_bytes_reserved -= len(self._pending_rsp) * self.desc.max_packet_size
            self._pending_rsp.clear()

    def _stop_io(self) -> None:
        self._closed.set()
        try:
            self.conn.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def _dap_worker(self) -> None:
        while True:
            item = self._inflight_queue.get()
            if item is None:
                break
            req, op = item
            try:
                rsp = op.result()
                if len(req) >= 2 and req[0] == 0x00 and len(rsp) >= 3 and rsp[0] == 0x00:
                    if req[1] == 0xFF and len(rsp) == 4 and rsp[1] == 0x02:
                        reported_size = struct.unpack_from("<H", rsp, 2)[0]
                        if reported_size > self.desc.max_packet_size:
                            rsp = struct.pack("<BBH", 0x00, 0x02, self.desc.max_packet_size)
                    elif self.desc.protocol == "hid" and req[1] == 0xFE and len(rsp) == 3 and rsp[1] == 0x01:
                        rsp = bytes([0x00, 0x01, 0x01])
            except Exception as exc:
                if self.verbose:
                    print(f"[USB/IP] DAP exchange error: {exc}", file=sys.stderr)
                rsp = bytes([0xFF])
            if not self._closed.is_set():
                try:
                    self._deliver_in_payload(rsp)
                except OSError:
                    self._stop_io()

    def _handle_control(self, seqnum: int, direction: int, setup: bytes, out_data: bytes, buf_len: int) -> None:
        bm_req_type, b_request, w_value, w_index, w_length = struct.unpack("<BBHHH", setup)
        w_length = min(w_length, buf_len)
        req_type = (bm_req_type >> 5) & 0x03

        if self.verbose:
            print(
                f"[USB/IP] CTRL seq={seqnum} dir={direction} bmReq=0x{bm_req_type:02X} "
                f"bReq=0x{b_request:02X} wVal=0x{w_value:04X} wIdx=0x{w_index:04X} wLen={w_length}"
            )

        if req_type == 0:
            if b_request == 0x06 and direction == USBIP_DIR_IN:
                desc_type = (w_value >> 8) & 0xFF
                desc_idx = w_value & 0xFF
                blob: Optional[bytes] = None
                if desc_type == 0x01:
                    blob = self.desc.device_desc
                elif desc_type == 0x02:
                    blob = self.desc.config_desc
                elif desc_type == 0x03:
                    blob = self.desc.strings.get(desc_idx)
                elif desc_type == 0x0F and self.desc.protocol == "v2":
                    blob = self.desc.bos
                elif desc_type == 0x21 and self.desc.protocol == "hid":
                    blob = self.desc.hid_desc
                elif desc_type == 0x22 and self.desc.protocol == "hid":
                    blob = HID_REPORT_DESC
                if blob is not None:
                    data = blob[:w_length]
                    self._send_ret_submit(seqnum, 0, len(data), data)
                    return
                self._send_ret_submit(seqnum, ERR_EPIPE, 0)
                return

            if b_request == 0x05:
                self._send_ret_submit(seqnum, 0, 0)
                return

            if b_request == 0x09:
                self.configuration = w_value & 0xFF
                self._clear_pending_replies()
                self._send_ret_submit(seqnum, 0, 0)
                return

            if b_request == 0x08 and direction == USBIP_DIR_IN:
                data = bytes([self.configuration])[:w_length]
                self._send_ret_submit(seqnum, 0, len(data), data)
                return

            if b_request == 0x0B:
                self._send_ret_submit(seqnum, 0, 0)
                return

            if b_request == 0x0A and direction == USBIP_DIR_IN:
                data = b"\x00"[:w_length]
                self._send_ret_submit(seqnum, 0, len(data), data)
                return

            if b_request == 0x00 and direction == USBIP_DIR_IN:
                data = b"\x00\x00"[:w_length]
                self._send_ret_submit(seqnum, 0, len(data), data)
                return

            if b_request in (0x01, 0x03):
                if b_request == 0x01 and w_value == 0x0000 and (w_index & 0x7F) == 1:
                    self._clear_pending_replies()
                self._send_ret_submit(seqnum, 0, 0)
                return

        if req_type == 1 and self.desc.protocol == "hid":
            if b_request in (0x0A, 0x0B):
                self._send_ret_submit(seqnum, 0, 0)
                return
            if b_request == 0x02 and direction == USBIP_DIR_IN:
                data = b"\x00"[:w_length]
                self._send_ret_submit(seqnum, 0, len(data), data)
                return
            if b_request == 0x03 and direction == USBIP_DIR_IN:
                data = b"\x01"[:w_length]
                self._send_ret_submit(seqnum, 0, len(data), data)
                return
            if b_request == 0x09:
                self._handle_dap_out(seqnum, out_data[:w_length])
                return
            if b_request == 0x01 and direction == USBIP_DIR_IN:
                data = (b"\x00" * DAP_HID_PACKET_SIZE)[:w_length]
                self._send_ret_submit(seqnum, 0, len(data), data)
                return

        if req_type == 2 and self.desc.protocol == "v2" and b_request == MS_OS_VENDOR_CODE and direction == USBIP_DIR_IN:
            blob = None
            if w_index == 0x0007:
                blob = self.desc.ms_os_20
            elif w_index == 0x0004:
                blob = self.desc.ms_os_10_compat
            elif w_index == 0x0005:
                blob = self.desc.ms_os_10_props
            if blob is not None:
                data = blob[:w_length]
                self._send_ret_submit(seqnum, 0, len(data), data)
                return

        self._send_ret_submit(seqnum, ERR_EPIPE, 0)

    def _handle_unlink(self, seqnum: int, unlink_seqnum: int) -> None:
        removed = False
        with self._in_lock:
            for item in list(self._pending_in):
                if item[0] == unlink_seqnum:
                    self._pending_in.remove(item)
                    removed = True
                    break
        self._send_ret_unlink(seqnum, ERR_ECONNRESET if removed else 0)

    def run(self) -> None:
        try:
            while not self._closed.is_set():
                hdr = recv_exact(self.conn, 48)
                if hdr is None:
                    break
                cmd, seqnum, _devid, direction, ep = struct.unpack_from(">IIIII", hdr, 0)
                if cmd == USBIP_CMD_SUBMIT:
                    _flags, buf_len, _sf, _np, _intv, setup = struct.unpack_from(">IIiii8s", hdr, 20)
                    if buf_len > MAX_USBIP_TRANSFER_LEN:
                        if self.verbose:
                            print(
                                f"[USB/IP] Rejecting oversized URB transfer_buffer_length={buf_len}",
                                file=sys.stderr,
                            )
                        self._send_ret_submit(seqnum, ERR_EPIPE, 0)
                        break
                    out_data = b""
                    if direction == USBIP_DIR_OUT and buf_len > 0:
                        data = recv_exact(self.conn, buf_len)
                        if data is None:
                            break
                        out_data = data
                    if ep == 0:
                        self._handle_control(seqnum, direction, setup, out_data, buf_len)
                    elif ep == 1 and direction == USBIP_DIR_OUT:
                        self._handle_dap_out(seqnum, out_data)
                    elif ep == 1 and direction == USBIP_DIR_IN:
                        immediate: Optional[bytes] = None
                        status = 0
                        with self._in_lock:
                            if buf_len == 0:
                                immediate = b""
                            elif self._pending_rsp:
                                immediate = self._pending_rsp.popleft()
                                self._reply_bytes_reserved -= self.desc.max_packet_size
                            elif len(self._pending_in) >= _MAX_PENDING_IN:
                                status = ERR_ENOSPC
                            else:
                                self._pending_in.append((seqnum, buf_len))
                        if immediate is not None or status:
                            data = (immediate or b"")[:buf_len]
                            self._send_ret_submit(seqnum, status, len(data), data)
                    else:
                        self._send_ret_submit(seqnum, ERR_EPIPE, 0)
                elif cmd == USBIP_CMD_UNLINK:
                    unlink_seq = struct.unpack_from(">I", hdr, 20)[0]
                    self._handle_unlink(seqnum, unlink_seq)
                else:
                    if self.verbose:
                        print(f"[USB/IP] Unknown URB command 0x{cmd:08X}", file=sys.stderr)
                    break
        except (OSError, EOFError):
            pass
        finally:
            self._stop_io()
            self._inflight_queue.put(None)
            self._worker.join()
            with self._in_lock:
                self._pending_in.clear()
                self._pending_rsp.clear()
                self._reply_bytes_reserved = 0
            self._target.close()


class UsbipServer:
    """TCP USB/IP v1.1.1 server exposing one virtual Near-DAP probe."""

    def __init__(
        self,
        host: str,
        port: int,
        desc: VirtualCmsisDapDescriptors,
        backend: DapBackend,
        verbose: bool = False,
    ) -> None:
        self.host = host
        self.port = port
        self.desc = desc
        self.backend = backend
        self.verbose = verbose
        self._attached_lock = threading.Lock()
        self._attached = False
        self._stop = threading.Event()
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind((host, port))
        self._sock.listen(4)
        self._sock.settimeout(0.5)
        self.bound_port = self._sock.getsockname()[1]

    def _handle_client(self, conn: socket.socket, addr: Tuple[str, int]) -> None:
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        attached_here = False
        try:
            hdr = recv_exact(conn, 8)
            if hdr is None:
                return
            _version, code, _status = struct.unpack(">HHI", hdr)
            if code == OP_REQ_DEVLIST:
                with self._attached_lock:
                    count = 0 if self._attached else 1
                rep = struct.pack(">HHII", USBIP_VERSION, OP_REP_DEVLIST, 0, count)
                if count == 1:
                    rep += self.desc.pack_usbip_device(include_interfaces=True)
                conn.sendall(rep)
                return

            if code == OP_REQ_IMPORT:
                raw_busid = recv_exact(conn, 32)
                if raw_busid is None:
                    return
                busid = raw_busid.split(b"\x00", 1)[0].decode("ascii", errors="ignore")
                with self._attached_lock:
                    if busid != self.desc.busid or self._attached:
                        conn.sendall(struct.pack(">HHI", USBIP_VERSION, OP_REP_IMPORT, 1))
                        return
                    self._attached = True
                    attached_here = True
                rep = struct.pack(">HHI", USBIP_VERSION, OP_REP_IMPORT, 0)
                rep += self.desc.pack_usbip_device(include_interfaces=False)
                conn.sendall(rep)
                print(
                    f"[USB/IP] Attached busid={busid} ({self.desc.protocol.upper()} "
                    f"{self.desc.max_packet_size}B, VID=0x{self.desc.vid:04X}, PID=0x{self.desc.pid:04X}) "
                    f"from {addr[0]}:{addr[1]}"
                )
                session = UsbipSession(conn, self.desc, self.backend, verbose=self.verbose)
                session.run()
                print(f"[USB/IP] Detached busid={busid}")
        except (OSError, EOFError) as exc:
            if self.verbose:
                print(f"[USB/IP] Client {addr} closed: {exc}", file=sys.stderr)
        finally:
            if attached_here:
                with self._attached_lock:
                    self._attached = False
            try:
                conn.close()
            except OSError:
                pass

    def serve_forever(self) -> None:
        while not self._stop.is_set():
            try:
                conn, addr = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            t = threading.Thread(target=self._handle_client, args=(conn, addr), daemon=True)
            t.start()

    def stop(self) -> None:
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass
