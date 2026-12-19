#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Automated protocol, security, and concurrency tests for Near-DAP host tooling."""

from __future__ import annotations

import collections
import ctypes
import io
import json
import os
import pathlib
import queue
import socket
import struct
import sys
import threading
import time
import unittest
from contextlib import ExitStack, redirect_stderr, redirect_stdout
from unittest.mock import Mock, patch

_HOST_DIR = str(pathlib.Path(__file__).resolve().parent.parent / "host")
if _HOST_DIR not in sys.path:
    sys.path.insert(0, _HOST_DIR)

import near_dap  # noqa: E402
from near_dap import stream_benchmark  # noqa: E402
from near_dap import constants as dap_constants  # noqa: E402
from near_dap.backends import PipelinedOp  # noqa: E402
from near_dap.constants import BIN_CMD_NEW_SESSION, BIN_CMD_TRANSFER_ABORT, ERR_ENOSPC  # noqa: E402
from near_dap.usbip_server import UsbipSession  # noqa: E402


def usbip_submit(
    sock: socket.socket,
    seqnum: int,
    direction: int,
    ep: int,
    buf_len: int,
    setup: bytes = b"\x00" * 8,
    out_data: bytes = b"",
) -> tuple[int, int, bytes]:
    hdr = struct.pack(
        ">IIIIIIIiii8s",
        near_dap.USBIP_CMD_SUBMIT,
        seqnum,
        0x00010001,
        direction,
        ep,
        0,
        buf_len,
        0,
        0,
        0,
        setup,
    )
    sock.sendall(hdr + out_data)
    rep_hdr = near_dap.recv_exact(sock, 48)
    assert rep_hdr is not None
    cmd, r_seq, _devid, _dir, _ep, status, actual_len = struct.unpack_from(">IIIIIii", rep_hdr, 0)
    assert cmd == near_dap.USBIP_RET_SUBMIT, f"unexpected cmd 0x{cmd:X}"
    assert r_seq == seqnum, f"seq mismatch {r_seq} != {seqnum}"
    payload = b""
    if direction == near_dap.USBIP_DIR_IN and actual_len > 0:
        payload = near_dap.recv_exact(sock, actual_len) or b""
    return status, actual_len, payload


class TestNearDapUsbip(unittest.TestCase):
    def test_dap_command_length_trimming(self) -> None:
        # Padded 64-byte HID/Bulk packets must trim to exact logical CMSIS-DAP lengths
        self.assertEqual(near_dap.dap_command_length(bytes([0x00, 0x02]) + b"\x00" * 62), 2)
        self.assertEqual(near_dap.dap_command_length(bytes([0x03]) + b"\x00" * 63), 1)
        self.assertEqual(near_dap.dap_command_length(bytes([0x11, 0xA0, 0x86, 0x01, 0x00]) + b"\x00" * 59), 5)
        self.assertEqual(
            near_dap.dap_command_length(bytes([0x12, 16, 0x9E, 0xE7]) + b"\x00" * 60),
            4,
        )
        # DAP_Transfer: 1 read (1 byte) + 1 write (1 + 4 bytes) => 3 + 1 + 5 = 9 bytes
        xfer = bytes([0x05, 0x00, 0x02, 0x02, 0x00, 0x11, 0x22, 0x33, 0x44]) + b"\x00" * 55
        self.assertEqual(near_dap.dap_command_length(xfer), 9)
        # DAP_TransferBlock read (RnW=1) => 5 bytes; write 2 words => 13 bytes
        self.assertEqual(near_dap.dap_command_length(bytes([0x06, 0, 2, 0, 0x02]) + b"\x00" * 59), 5)
        self.assertEqual(near_dap.dap_command_length(bytes([0x06, 0, 2, 0, 0x00]) + b"\xAA" * 8 + b"\x00" * 51), 13)

    def test_usbip_v2_winusb_enumeration_and_dap_exchange(self) -> None:
        backend = near_dap.MockDapBackend("NEARDAP-E2AABBCCDDEE")
        desc = near_dap.VirtualCmsisDapDescriptors(
            protocol="v2",
            vid=near_dap.DEFAULT_VID,
            pid=near_dap.DEFAULT_PID,
            serial_number=backend.get_serial_number(),
        )
        server = near_dap.UsbipServer("127.0.0.1", 0, desc, backend)
        t = threading.Thread(target=server.serve_forever, daemon=True)
        t.start()
        try:
            # 1. OP_REQ_DEVLIST
            with socket.create_connection(("127.0.0.1", server.bound_port), timeout=2.0) as s:
                s.sendall(struct.pack(">HHI", near_dap.USBIP_VERSION, near_dap.OP_REQ_DEVLIST, 0))
                hdr = near_dap.recv_exact(s, 12)
                assert hdr is not None
                ver, code, status, count = struct.unpack(">HHII", hdr)
                self.assertEqual((ver, code, status, count), (0x0111, 0x0005, 0, 1))
                dev = near_dap.recv_exact(s, 312)
                iface = near_dap.recv_exact(s, 4)
                assert dev is not None and iface is not None
                busid = dev[256:288].split(b"\x00", 1)[0].decode("ascii")
                self.assertEqual(busid, "1-1")
                self.assertEqual(iface[0], 0xFF)  # Vendor specific (WinUSB)

            # 2. OP_REQ_IMPORT + Full Enumeration + MS OS 2.0 + Bulk OUT/IN + UNLINK
            with socket.create_connection(("127.0.0.1", server.bound_port), timeout=2.0) as s:
                s.sendall(struct.pack(">HHI32s", near_dap.USBIP_VERSION, near_dap.OP_REQ_IMPORT, 0, b"1-1"))
                rep = near_dap.recv_exact(s, 8 + 312)
                assert rep is not None
                ver, code, status = struct.unpack_from(">HHI", rep, 0)
                self.assertEqual((ver, code, status), (0x0111, 0x0003, 0))

                # Device descriptor (bcdUSB = 0x0210, pid.codes test VID/PID 0x1209:0x0001)
                st, ln, dev_desc = usbip_submit(
                    s, 1, near_dap.USBIP_DIR_IN, 0, 18, struct.pack("<BBHHH", 0x80, 0x06, 0x0100, 0, 18)
                )
                self.assertEqual((st, ln), (0, 18))
                bcd_usb = struct.unpack_from("<H", dev_desc, 2)[0]
                vid = struct.unpack_from("<H", dev_desc, 8)[0]
                pid = struct.unpack_from("<H", dev_desc, 10)[0]
                self.assertEqual((bcd_usb, vid, pid), (0x0210, 0x1209, 0x0001))

                # Configuration descriptor: verify Bulk OUT (0x01) precedes Bulk IN (0x81) & wMaxPacketSize=512
                st, ln, cfg_desc = usbip_submit(
                    s, 2, near_dap.USBIP_DIR_IN, 0, 64, struct.pack("<BBHHH", 0x80, 0x06, 0x0200, 0, 64)
                )
                self.assertEqual((st, ln), (0, 32))
                self.assertEqual(cfg_desc[18 + 2], 0x01)  # EP1 OUT
                self.assertEqual(struct.unpack_from("<H", cfg_desc, 18 + 4)[0], 512)
                self.assertEqual(cfg_desc[25 + 2], 0x81)  # EP1 IN
                self.assertEqual(struct.unpack_from("<H", cfg_desc, 25 + 4)[0], 512)

                # BOS descriptor & MS OS 2.0 platform UUID {D8DD60DF-4589-4CC7-9CD2-659D9E648A9F}
                st, ln, bos = usbip_submit(
                    s, 3, near_dap.USBIP_DIR_IN, 0, 64, struct.pack("<BBHHH", 0x80, 0x06, 0x0F00, 0, 64)
                )
                self.assertEqual((st, ln), (0, 33))
                self.assertEqual(bos[9:13], bytes([0xDF, 0x60, 0xDD, 0xD8]))
                ms_os_len = struct.unpack_from("<H", bos, 29)[0]

                # MS OS 2.0 Descriptor Set (WINUSB + CMSIS-DAP v2 DeviceInterfaceGUIDs)
                st, ln, ms20 = usbip_submit(
                    s,
                    4,
                    near_dap.USBIP_DIR_IN,
                    0,
                    ms_os_len,
                    struct.pack("<BBHHH", 0xC0, near_dap.MS_OS_VENDOR_CODE, 0, 0x0007, ms_os_len),
                )
                self.assertEqual((st, ln), (0, ms_os_len))
                self.assertIn(b"WINUSB\x00\x00", ms20)
                self.assertIn(near_dap.CMSIS_DAP_V2_GUID.encode("utf-16le"), ms20)

                # Interface string contains "CMSIS-DAP"
                st, ln, iface_str = usbip_submit(
                    s, 5, near_dap.USBIP_DIR_IN, 0, 64, struct.pack("<BBHHH", 0x80, 0x06, 0x0304, 0x0409, 64)
                )
                self.assertEqual(st, 0)
                self.assertIn("CMSIS-DAP", iface_str[2:].decode("utf-16le"))

                # Bulk OUT (padded DAP_Info Product) + Bulk IN
                st, ln, _ = usbip_submit(
                    s, 6, near_dap.USBIP_DIR_OUT, 1, 64, out_data=bytes([0x00, 0x02]) + b"\x00" * 62
                )
                self.assertEqual((st, ln), (0, 64))
                st, ln, dap_rsp = usbip_submit(s, 7, near_dap.USBIP_DIR_IN, 1, 64)
                self.assertEqual(st, 0)
                self.assertIn(b"E528H CMSIS-DAP", dap_rsp)

                # Bulk OUT (DPIDR read) + Bulk IN
                st, ln, _ = usbip_submit(s, 8, near_dap.USBIP_DIR_OUT, 1, 4, out_data=bytes([0x05, 0x00, 0x01, 0x02]))
                self.assertEqual((st, ln), (0, 4))
                st, ln, dpidr_rsp = usbip_submit(s, 9, near_dap.USBIP_DIR_IN, 1, 512)
                self.assertEqual((st, ln), (0, 7))
                self.assertEqual(struct.unpack_from("<I", dpidr_rsp, 3)[0], 0x6BA02477)

                # Bulk OUT/IN 512-byte DAP_TransferBlock read (127 words = 508 bytes + 4-byte header = 512 bytes)
                blk_req = struct.pack("<BBHB", 0x06, 0x00, 127, 0x0F)
                st, ln, _ = usbip_submit(s, 12, near_dap.USBIP_DIR_OUT, 1, len(blk_req), out_data=blk_req)
                self.assertEqual((st, ln), (0, 5))
                st, ln, blk_rsp = usbip_submit(s, 13, near_dap.USBIP_DIR_IN, 1, 512)
                self.assertEqual((st, ln), (0, 512))
                self.assertEqual(struct.unpack_from("<BHB", blk_rsp, 0), (0x06, 127, 0x01))
                self.assertEqual(struct.unpack_from("<I", blk_rsp, 4 + 4 * 126)[0], 0xA0000000 + 126)

                # Pending IN URB + USBIP_CMD_UNLINK cancels cleanly with -ECONNRESET (-104)
                pending_in = struct.pack(
                    ">IIIIIIIiii8s",
                    near_dap.USBIP_CMD_SUBMIT,
                    10,
                    0x00010001,
                    near_dap.USBIP_DIR_IN,
                    1,
                    0,
                    64,
                    0,
                    0,
                    0,
                    b"\x00" * 8,
                )
                unlink_cmd = struct.pack(
                    ">IIIIII24s",
                    near_dap.USBIP_CMD_UNLINK,
                    11,
                    0x00010001,
                    0,
                    0,
                    10,
                    b"\x00" * 24,
                )
                s.sendall(pending_in + unlink_cmd)
                unlink_rep = near_dap.recv_exact(s, 48)
                assert unlink_rep is not None
                cmd, r_seq, _d, _dir, _ep, u_status = struct.unpack_from(">IIIIIi", unlink_rep, 0)
                self.assertEqual((cmd, r_seq, u_status), (near_dap.USBIP_RET_UNLINK, 11, near_dap.ERR_ECONNRESET))
        finally:
            server.stop()

    def test_usbip_rejects_oversized_transfer_length(self) -> None:
        backend = near_dap.MockDapBackend("NEARDAP-SEC01")
        desc = near_dap.VirtualCmsisDapDescriptors(
            protocol="v2",
            vid=near_dap.DEFAULT_VID,
            pid=near_dap.DEFAULT_PID,
            serial_number=backend.get_serial_number(),
        )
        server = near_dap.UsbipServer("127.0.0.1", 0, desc, backend)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            with socket.create_connection(("127.0.0.1", server.bound_port), timeout=2.0) as s:
                s.sendall(struct.pack(">HHI32s", near_dap.USBIP_VERSION, near_dap.OP_REQ_IMPORT, 0, b"1-1"))
                _ = near_dap.recv_exact(s, 8 + 312)
                oversized = near_dap.MAX_USBIP_TRANSFER_LEN + 1
                st, ln, _ = usbip_submit(s, 1, near_dap.USBIP_DIR_OUT, 1, oversized)
                self.assertEqual((st, ln), (near_dap.ERR_EPIPE, 0))
        finally:
            server.stop()

    def test_usbip_control_capacity_and_pending_urb_limits(self) -> None:
        desc = near_dap.VirtualCmsisDapDescriptors("v2", near_dap.DEFAULT_VID, near_dap.DEFAULT_PID, "MOCK")
        client, server = socket.socketpair()
        session = UsbipSession(server, desc, near_dap.MockDapBackend())
        worker = threading.Thread(target=session.run, daemon=True)
        worker.start()

        def unlink(seq: int, target: int) -> int:
            client.sendall(struct.pack(">IIIIII24s", near_dap.USBIP_CMD_UNLINK, seq, 0, 0, 0, target, b""))
            rsp = near_dap.recv_exact(client, 48)
            return struct.unpack_from(">i", rsp, 20)[0]

        try:
            client.settimeout(2)
            device_setup = struct.pack("<BBHHH", 0x80, 6, 0x0100, 0, 255)
            vendor_setup = struct.pack("<BBHHH", 0xC0, near_dap.MS_OS_VENDOR_CODE, 0, 7, 255)
            self.assertEqual(usbip_submit(client, 1, 1, 0, 7, setup=device_setup), (0, 7, desc.device_desc[:7]))
            self.assertEqual(usbip_submit(client, 2, 1, 0, 0, setup=device_setup), (0, 0, b""))
            self.assertEqual(usbip_submit(client, 3, 1, 0, 5, setup=vendor_setup), (0, 5, desc.ms_os_20[:5]))

            for seq in range(10, 74):
                client.sendall(struct.pack(">IIIIIIIiii8s", near_dap.USBIP_CMD_SUBMIT, seq, 0, 1, 1, 0, 512, 0, 0, 0, b""))
            self.assertEqual(usbip_submit(client, 74, 1, 1, 512), (ERR_ENOSPC, 0, b""))
            self.assertEqual(unlink(75, 10), -104)
            client.sendall(struct.pack(">IIIIIIIiii8s", near_dap.USBIP_CMD_SUBMIT, 76, 0, 1, 1, 0, 512, 0, 0, 0, b""))
            for seq in (*range(11, 74), 76):
                self.assertEqual(unlink(100 + seq, seq), -104)

            for seq in range(200, 264):
                self.assertEqual(usbip_submit(client, seq, 0, 1, 2, out_data=b"\x00\x04"), (0, 2, b""))
            self.assertEqual(usbip_submit(client, 264, 0, 1, 2, out_data=b"\x00\x04"), (ERR_ENOSPC, 0, b""))
            self.assertEqual(usbip_submit(client, 265, 1, 1, 512)[2], b"\x00\x062.1.2\x00")
            self.assertEqual(usbip_submit(client, 266, 0, 1, 2, out_data=b"\x00\x04"), (0, 2, b""))
        finally:
            client.close()
            worker.join(timeout=2)
            server.close()
        self.assertFalse(worker.is_alive())
        self.assertFalse(session._pending_in or session._pending_rsp)
        self.assertEqual(session._reply_bytes_reserved, 0)

    def test_usbip_hid_v1_and_tcp_bridge(self) -> None:
        backend = near_dap.MockDapBackend("NEARDAP-HID01")
        desc = near_dap.VirtualCmsisDapDescriptors(
            protocol="hid",
            vid=near_dap.DEFAULT_VID,
            pid=near_dap.DEFAULT_PID,
            serial_number=backend.get_serial_number(),
        )
        usbip_srv = near_dap.UsbipServer("127.0.0.1", 0, desc, backend)
        tcp_srv = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, backend)
        threading.Thread(target=usbip_srv.serve_forever, daemon=True).start()
        threading.Thread(target=tcp_srv.serve_forever, daemon=True).start()
        try:
            # HID mode: verify HID report descriptor + 64-byte padded IN response when IN is submitted BEFORE OUT
            with socket.create_connection(("127.0.0.1", usbip_srv.bound_port), timeout=2.0) as s:
                s.sendall(struct.pack(">HHI32s", near_dap.USBIP_VERSION, near_dap.OP_REQ_IMPORT, 0, b"1-1"))
                _ = near_dap.recv_exact(s, 8 + 312)
                st, ln, rdesc = usbip_submit(
                    s, 1, near_dap.USBIP_DIR_IN, 0, 128, struct.pack("<BBHHH", 0x81, 0x06, 0x2200, 0, 128)
                )
                self.assertEqual((st, ln), (0, len(near_dap.HID_REPORT_DESC)))
                self.assertEqual(rdesc, near_dap.HID_REPORT_DESC)

                # Submit IN URB first (like hidusb.sys polling loop), then OUT URB
                in_urb = struct.pack(
                    ">IIIIIIIiii8s",
                    near_dap.USBIP_CMD_SUBMIT,
                    2,
                    0x00010001,
                    near_dap.USBIP_DIR_IN,
                    1,
                    0,
                    64,
                    0,
                    0,
                    1,
                    b"\x00" * 8,
                )
                out_payload = bytes([0x00, 0xFF]) + b"\x00" * 62  # DAP_Info(PacketSize)
                out_urb = (
                    struct.pack(
                        ">IIIIIIIiii8s",
                        near_dap.USBIP_CMD_SUBMIT,
                        3,
                        0x00010001,
                        near_dap.USBIP_DIR_OUT,
                        1,
                        0,
                        64,
                        0,
                        0,
                        1,
                        b"\x00" * 8,
                    )
                    + out_payload
                )
                s.sendall(in_urb + out_urb)

                replies = {}
                for _ in range(2):
                    hdr = near_dap.recv_exact(s, 48)
                    assert hdr is not None
                    cmd, seq, _d, _dir, _ep, st, alen = struct.unpack_from(">IIIIIii", hdr, 0)
                    self.assertEqual((cmd, st), (near_dap.USBIP_RET_SUBMIT, 0))
                    data = near_dap.recv_exact(s, alen) if seq == 2 else b""
                    replies[seq] = (alen, data)
                self.assertEqual(replies[3][0], 64)
                self.assertEqual(replies[2][0], 64)
                self.assertEqual(replies[2][1][:4], bytes([0x00, 0x02, 64, 0]))

            # TCP bridge mode works cleanly on the same backend
            with socket.create_connection(("127.0.0.1", tcp_srv.bound_port), timeout=2.0) as s:
                req = bytes([0x00, 0x04])  # DAP_Info(FW_VER)
                s.sendall(struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(req), near_dap.TCP_REQ_TYPE, 0) + req)
                hdr = near_dap.recv_exact(s, 8)
                assert hdr is not None
                sig, length, ptype, _ = struct.unpack("<IHBB", hdr)
                self.assertEqual((sig, ptype), (near_dap.TCP_SIGNATURE, near_dap.TCP_RSP_TYPE))
                rsp = near_dap.recv_exact(s, length)
                self.assertEqual(rsp, b"\x00\x062.1.2\x00")
        finally:
            usbip_srv.stop()
            tcp_srv.stop()

    def test_tcp_bridge_mutual_exclusion_and_safe_disconnect(self) -> None:
        backend = near_dap.MockDapBackend("NEARDAP-TCP01")
        tcp_srv = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, backend)
        threading.Thread(target=tcp_srv.serve_forever, daemon=True).start()
        try:
            with socket.create_connection(("127.0.0.1", tcp_srv.bound_port), timeout=2.0) as s1:
                req = bytes([0x00, 0x04])
                frame = struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(req), near_dap.TCP_REQ_TYPE, 0) + req
                s1.sendall(frame)
                hdr1 = near_dap.recv_exact(s1, 8)
                assert hdr1 is not None
                _, ln1, _, _ = struct.unpack("<IHBB", hdr1)
                self.assertEqual(near_dap.recv_exact(s1, ln1), b"\x00\x062.1.2\x00")

                # A second concurrent TCP client must be rejected without invoking disconnect_target()
                with socket.create_connection(("127.0.0.1", tcp_srv.bound_port), timeout=2.0) as s2:
                    s2.settimeout(1.0)
                    self.assertEqual(s2.recv(8), b"")

                self.assertNotIn(bytes([0x03]), backend.commands_seen)

                # First session still works uninterrupted
                s1.sendall(frame)
                hdr2 = near_dap.recv_exact(s1, 8)
                assert hdr2 is not None
                _, ln2, _, _ = struct.unpack("<IHBB", hdr2)
                self.assertEqual(near_dap.recv_exact(s1, ln2), b"\x00\x062.1.2\x00")
        finally:
            tcp_srv.stop()

    def test_shared_target_keeps_select_and_tar_when_other_frontend_closes(self) -> None:
        class StatefulProbe(near_dap.MockDapBackend):
            def __init__(self) -> None:
                super().__init__()
                self.connected = False
                self.select = 0
                self.tar = 0

            def exchange(self, req: bytes) -> bytes:
                reply = super().exchange(req)
                if req[0] == 0x02:
                    self.connected = True
                elif req[0] == 0x03:
                    self.connected = False
                    self.select = self.tar = 0
                elif req[0] == 0x05 and self.connected:
                    if req[3] == 0x08:
                        self.select = struct.unpack_from("<I", req, 4)[0]
                    elif req[3] == 0x05:
                        self.tar = struct.unpack_from("<I", req, 4)[0]
                    elif req[3] == 0x0F:
                        data = {(0x02000000, 0x20000200): 0xC0DEC0DE}.get((self.select, self.tar), 0)
                        return struct.pack("<BBBI", 5, 1, 1, data)
                return reply

        backend = StatefulProbe()
        desc = near_dap.VirtualCmsisDapDescriptors("v2", near_dap.DEFAULT_VID, near_dap.DEFAULT_PID, "MOCK")
        usbip = near_dap.UsbipServer("127.0.0.1", 0, desc, backend)
        tcp = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, backend)
        for server in (usbip, tcp):
            threading.Thread(target=server.serve_forever, daemon=True).start()

        select_ap = b"\x05\x00\x01\x08" + struct.pack("<I", 0x02000000)
        select_tar = b"\x05\x00\x01\x05" + struct.pack("<I", 0x20000200)
        read_drw = b"\x05\x00\x01\x0f"
        try:
            with socket.create_connection(("127.0.0.1", usbip.bound_port), timeout=2) as usb:
                usb.sendall(struct.pack(">HHI32s", near_dap.USBIP_VERSION, near_dap.OP_REQ_IMPORT, 0, b"1-1"))
                self.assertIsNotNone(near_dap.recv_exact(usb, 320))
                for index, req in enumerate((b"\x02\x01", select_ap, select_tar)):
                    usbip_submit(usb, index * 2 + 1, 0, 1, len(req), out_data=req)
                    self.assertEqual(usbip_submit(usb, index * 2 + 2, 1, 1, 512)[2][0], req[0])

                peer = near_dap.WifiTcpDapBackend("127.0.0.1", tcp.bound_port)
                try:
                    self.assertEqual(peer.exchange(b"\x00\x04"), b"\x00\x062.1.2\x00")
                    self.assertEqual(peer.exchange(b"\x02\x01"), b"\x02\x00")
                    self.assertEqual(peer.exchange(b"\x05\x00\x01\x05" + b"\x00" * 4), b"\x05\x00\x07")
                    self.assertEqual(peer.exchange(b"\x06\x00\x01\x00\x02"), b"\x06\x00\x00\x07")
                    self.assertEqual(peer.exchange(b"\x03"), b"\x03\x00")
                finally:
                    peer.close()

                deadline = time.monotonic() + 2
                while tcp._client_state != "idle" and time.monotonic() < deadline:
                    time.sleep(0.005)
                self.assertTrue(backend.connected)
                self.assertNotIn(b"\x03", backend.commands_seen)
                usbip_submit(usb, 7, 0, 1, len(read_drw), out_data=read_drw)
                self.assertEqual(usbip_submit(usb, 8, 1, 1, 512)[2], struct.pack("<BBBI", 5, 1, 1, 0xC0DEC0DE))
            deadline = time.monotonic() + 2
            while backend._target_owner is not None and time.monotonic() < deadline:
                time.sleep(0.005)
            self.assertFalse(backend.connected)
            self.assertIn(b"\x03", backend.commands_seen)
        finally:
            usbip.stop()
            tcp.stop()

    def test_win32_dcb_and_ms_os_10_descriptors(self) -> None:
        if os.name == "nt":
            self.assertEqual(ctypes.sizeof(near_dap.DCB), 28)
            self.assertEqual(ctypes.sizeof(near_dap.COMMTIMEOUTS), 20)
            self.assertEqual(ctypes.sizeof(near_dap.OVERLAPPED), 32 if ctypes.sizeof(ctypes.c_void_p) == 8 else 20)
            self.assertEqual(near_dap.DCB.BaudRate.offset, 4)
            self.assertEqual(near_dap.DCB.ByteSize.offset, 18)
            self.assertEqual(near_dap.DCB.StopBits.offset, 20)

        desc = near_dap.VirtualCmsisDapDescriptors("v2", near_dap.DEFAULT_VID, near_dap.DEFAULT_PID, "NEARDAP-001122334455")
        self.assertIn(0xEE, desc.strings)
        self.assertEqual(desc.strings[0xEE][0], len(desc.strings[0xEE]))
        self.assertIn(b"WINUSB\x00\x00", desc.ms_os_10_compat)
        self.assertIn(near_dap.CMSIS_DAP_V2_GUID.encode("utf-16le"), desc.ms_os_10_props)

    def test_short_frame_followed_by_complete_reply_at_idle(self) -> None:
        cmd = near_dap.BIN_CMD_DAP_WIRED
        payload = bytes.fromhex("06800001") + bytes.fromhex("7724a06b") * 128
        frame = near_dap.encode_bin_frame(cmd, 6564, payload, max_payload=1024)
        self.assertEqual(len(frame), 526)
        buf = bytearray(frame[:320] + frame[358:])
        self.assertEqual(len(buf), 488)
        # The next complete response is shorter than the 38 missing bytes.
        buf.extend(near_dap.encode_bin_frame(cmd, 6565, b"\x03\x00"))
        failed = []
        self.assertIsNone(near_dap.pop_bin_frame(buf, max_payload=1024))
        self.assertEqual(near_dap.pop_bin_frame(buf, max_payload=1024, expired=True,
                                               on_crc_fail=lambda t, s: failed.append((t, s))),
                         (cmd, 0, 6565, b"\x03\x00"))
        self.assertEqual(failed, [(cmd, 6564)])
        self.assertFalse(buf)

        # Four requests in flight on COM17: seq 7829 ended after 418 bytes,
        # including the original CRC. The next frame arrived in the same read.
        frame = near_dap.encode_bin_frame(cmd, 7829, payload, max_payload=1024)
        following = near_dap.encode_bin_frame(cmd, 7830, payload, max_payload=1024)
        buf.extend(frame[:192] + frame[300:] + following[:124])
        failed.clear()
        self.assertIsNone(near_dap.pop_bin_frame(buf, max_payload=1024,
                                                on_crc_fail=lambda t, s: failed.append((t, s))))
        self.assertEqual(failed, [(cmd, 7829)])
        self.assertEqual(buf, following[:124])
        buf.extend(following[124:])
        self.assertEqual(near_dap.pop_bin_frame(buf, max_payload=1024), (cmd, 0, 7830, payload))
        self.assertFalse(buf)

        # A valid fragmented outer frame may contain a full frame in its payload.
        inner = near_dap.encode_bin_frame(cmd, 30, b"\x01\x00")
        outer = near_dap.encode_bin_frame(cmd, 31, inner + b"\x00")
        buf.extend(outer[:-2])
        self.assertIsNone(near_dap.pop_bin_frame(buf))
        buf.extend(outer[-2:])
        self.assertEqual(near_dap.pop_bin_frame(buf), (cmd, 0, 31, inner + b"\x00"))

    def test_binary_framing_crc_and_resync(self) -> None:
        # Standard CRC-16/CCITT-FALSE check vector ("123456789" -> 0x29B1)
        self.assertEqual(near_dap.crc16_ccitt(b"123456789"), 0x29B1)

        payload_512 = bytes(i & 0xFF for i in range(512))
        good_frame = near_dap.encode_bin_frame(near_dap.BIN_CMD_DAP_SLE, 0x1234, payload_512, flags=0)
        corrupted = bytearray(good_frame)
        corrupted[-1] ^= 0xFF

        # Interleave stray SDK logs + false magic + corrupted frame + valid 512B frame
        stream = bytearray(
            b"APP|[SYS INFO] mem: used:97864\r\n"
            + b"\xA5\x5A\xFF\x00\x01\x00\xFF\x09"  # bogus len > 512
            + bytes(corrupted)
            + b"xo update temp:3\r\n"
            + good_frame
        )
        parsed = near_dap.pop_bin_frame(stream)
        self.assertIsNotNone(parsed)
        assert parsed is not None
        self.assertEqual(parsed, (near_dap.BIN_CMD_DAP_SLE, 0, 0x1234, payload_512))
        self.assertEqual(len(stream), 0)

        # Verify 29-byte status payload parser with synthetic locally-administered MACs
        status_raw = (
            struct.pack("<BBHIBBBBBHH", 1, 0x07, 512, 2000000, 0, 1, 5, 2, 10, 0x14, 1500)
            + bytes.fromhex("E20000000001")
            + bytes.fromhex("E20000000002")
        )
        st = near_dap.parse_bin_status(status_raw)
        self.assertEqual(st["packet_size"], 512)
        self.assertEqual(st["baudrate"], 2000000)
        self.assertEqual(st["active_role"], "HOST")
        self.assertEqual(st["link_state"], "READY")
        self.assertEqual(st["tx_phy"], "4M")
        self.assertEqual(st["mcs"], 10)
        self.assertEqual(st["mtu_size"], 1500)
        self.assertEqual(st["local_mac"], "E20000000001")
        self.assertEqual(st["peer_mac"], "E20000000002")

    def test_serial_backend_binary_upgrade_and_legacy_fallback(self) -> None:
        # 1. Legacy firmware without AT+E5BIN falls back seamlessly to 115200 AT mode
        class LegacyFakeSerial:
            def __init__(self) -> None:
                self.baud = 115200
                self.role = "TARGET"
                self.link = "ADV"
                self.sle_up = True
                self.lines: list[str] = []
                self.written: list[str] = []

            def set_baudrate(self, baud: int) -> None:
                self.baud = baud
                self.flush_input()

            def flush_input(self) -> None:
                self.lines.clear()

            def read_some(self, _max_bytes: int = 2048) -> bytes:
                return b""

            def write(self, data: bytes) -> None:
                if self.baud != 115200:
                    return
                cmd = data.decode("ascii", errors="ignore").strip()
                if not cmd:
                    return
                self.written.append(cmd)
                if cmd == "AT+E5STAT?":
                    self.lines.append("E528H SLE DAP debug noise")
                    mode = "SLE" if self.role == "HOST" else "IDLE"
                    self.lines.append(
                        f"+E5STAT:{mode},E21122334455,0.4.0,dev,{self.link},E266778899AA,ANY,-45,OFF,0.0.0.0,0,0,NONE,FFFF,NONE"
                    )
                    self.lines.append("OK")
                elif cmd == "AT+E5MODE=SLE":
                    self.role = "HOST"
                    self.link = "READY"
                    self.lines.append("+E5MODE:SLE")
                    self.lines.append("OK")
                elif cmd.startswith("AT+E5BIN"):
                    self.lines.append("ERROR")
                elif cmd.startswith("AT+E5SLE="):
                    tag = cmd[9:13]
                    if not self.sle_up:
                        self.lines.append(f"+E5DAPERR:{tag},SLE_LINK")
                    else:
                        self.lines.append(f"+E5DAP:{tag}0201")
                    self.lines.append("OK")
                elif cmd.startswith("AT+E5DAP="):
                    tag = cmd[9:13]
                    self.lines.append(f"+E5DAP:{tag}0006322E312E3200")
                    self.lines.append("OK")

            def readline(self, _timeout_s: float) -> str | None:
                return self.lines.pop(0) if self.lines else None

            def close(self) -> None:
                pass

        # 2. High-speed firmware upgrades via AT+E5BIN -> 512B binary mode -> clean EXIT_BIN
        class BinaryFakeSerial:
            def __init__(self) -> None:
                self.baud = 115200
                self.in_bin = False
                self.exited_bin = False
                self.role = 0  # TARGET
                self.conn_interval = 0x14
                self.lines: list[str] = []
                self.rx_bytes = bytearray()
                self.rx_lock = threading.Lock()
                self.rx_ev = threading.Event()
                self.tx_buf = bytearray()
                self.inject_crc_err_once = True
                self.inject_gbn_drop_seq: int | None = None
                self.expected_seq: int | None = None
                self.seen_seqs: list[int] = []
                self.executed_seqs: list[int] = []
                self.version = 1
                self.features = 0
                self.nonce: bytes | None = None
                self.reply_cache: dict[int, bytes] = {}
                self.drop_reply_once = False
                self.truncate_reply_once = False
                self.abort_received = threading.Event()

            def set_baudrate(self, baud: int) -> None:
                self.baud = baud
                self.flush_input()

            def flush_input(self) -> None:
                self.lines.clear()
                with self.rx_lock:
                    self.rx_bytes.clear()
                    self.rx_ev.clear()

            def cancel_io(self) -> None:
                self.rx_ev.set()

            def _push_rx(self, data: bytes) -> None:
                with self.rx_lock:
                    self.rx_bytes.extend(data)
                    self.rx_ev.set()

            def _status_payload(self) -> bytes:
                return (
                    struct.pack("<BBHIBBBBBHH", self.version, 0x47, 512, self.baud, 0, self.role, 5, 2, 10,
                                self.conn_interval, 1500)
                    + bytes.fromhex("E20000000001")
                    + bytes.fromhex("E20000000002")
                    + (struct.pack("<12xH", self.features) if self.features else b"")
                )

            def write(self, data: bytes) -> None:
                if not self.in_bin:
                    if self.baud != 115200:
                        return
                    cmd = data.decode("ascii", errors="ignore").strip()
                    if cmd == "AT+E5STAT?":
                        mode = "SLE" if self.role == 1 else "IDLE"
                        link = "READY" if self.role == 1 else "OFF"
                        peer = "E20000000002" if self.role == 1 else "NONE"
                        self.lines.append(
                            f"+E5STAT:{mode},E20000000001,0.4.0,dev,{link},{peer},ANY,0,OFF,0.0.0.0,0,0,NONE,FFFF,NONE"
                        )
                        self.lines.append("OK")
                    elif cmd == "AT+E5MODE=SLE":
                        self.role = 1
                        self.lines.append("+E5MODE:SLE")
                        self.lines.append("OK")
                    elif cmd.startswith("AT+E5BIN="):
                        req_baud = int(cmd.split("=", 1)[1])
                        self.lines.append(f"+E5BIN:OK,{req_baud},512")
                        self.lines.append("OK")
                        self.in_bin = True
                    return

                self.tx_buf.extend(data)
                while True:
                    frame = near_dap.pop_bin_frame(self.tx_buf)
                    if frame is None:
                        return
                    mtype, _flags, seq, payload = frame
                    if mtype == near_dap.BIN_CMD_PING:
                        self.expected_seq = 1 if seq == 0xFFFF else (seq + 1)
                        self._push_rx(b"APP|[SYS INFO] stray log\r\n" + near_dap.encode_bin_frame(mtype, seq, self._status_payload()))
                    elif mtype == BIN_CMD_NEW_SESSION:
                        if self.nonce != payload:
                            for stale_seq, reply in self.reply_cache.items():
                                self._push_rx(near_dap.encode_bin_frame(near_dap.BIN_CMD_DAP_WIRED, stale_seq, reply))
                            self.reply_cache.clear()
                            self.nonce = payload
                        self.expected_seq = seq + 1
                        self._push_rx(near_dap.encode_bin_frame(mtype, seq, payload[:8]))
                    elif mtype == BIN_CMD_TRANSFER_ABORT:
                        self.abort_received.set()
                    elif mtype == near_dap.BIN_CMD_SET_INTV:
                        self.expected_seq = 1 if seq == 0xFFFF else (seq + 1)
                        self.conn_interval = struct.unpack_from("<H", payload, 0)[0]
                        self._push_rx(near_dap.encode_bin_frame(mtype, seq, self._status_payload()))
                    elif mtype in (near_dap.BIN_CMD_DAP_SLE, near_dap.BIN_CMD_DAP_WIRED):
                        self.seen_seqs.append(seq)
                        if self.version >= 2 and seq in self.reply_cache:
                            self._push_rx(near_dap.encode_bin_frame(mtype, seq, self.reply_cache[seq]))
                            continue
                        if self.inject_crc_err_once:
                            self.inject_crc_err_once = False
                            self._push_rx(near_dap.encode_bin_frame(mtype, seq, b"", flags=near_dap.BIN_STATUS_CRC_ERR))
                            continue
                        if self.inject_gbn_drop_seq is not None and seq == self.inject_gbn_drop_seq:
                            self.inject_gbn_drop_seq = None
                            self._push_rx(near_dap.encode_bin_frame(mtype, seq, b"", flags=near_dap.BIN_STATUS_CRC_ERR))
                            continue
                        if self.expected_seq is not None and seq != self.expected_seq:
                            self._push_rx(near_dap.encode_bin_frame(mtype, seq, b"", flags=near_dap.BIN_STATUS_CRC_ERR))
                            continue
                        self.expected_seq = 1 if seq == 0xFFFF else (seq + 1)
                        self.executed_seqs.append(seq)
                        if payload[0] == 0x06:
                            cnt = struct.unpack_from("<H", payload, 2)[0]
                            rsp = struct.pack("<BHB", 0x06, cnt, 0x01)
                        elif payload[0] == 0x05:
                            rsp = bytes([0x05, payload[2], 0x01]) + struct.pack("<I", 0x10000000 + seq)
                        else:
                            rsp = bytes([payload[0], 0x00])
                        if self.version >= 2:
                            self.reply_cache[seq] = rsp
                        if self.drop_reply_once:
                            self.drop_reply_once = False
                            continue
                        if self.truncate_reply_once:
                            self.truncate_reply_once = False
                            self._push_rx(near_dap.encode_bin_frame(mtype, seq, rsp)[:-3])
                            continue
                        self._push_rx(near_dap.encode_bin_frame(mtype, seq, rsp))
                    elif mtype == near_dap.BIN_CMD_EXIT_BIN:
                        self._push_rx(near_dap.encode_bin_frame(mtype, seq, b""))
                        self.in_bin = False
                        self.exited_bin = True

            def readline(self, _timeout_s: float) -> str | None:
                return self.lines.pop(0) if self.lines else None

            def read_some(self, max_bytes: int = 2048) -> bytes:
                self.rx_ev.wait(timeout=0.02)
                with self.rx_lock:
                    out = bytes(self.rx_bytes[:max_bytes])
                    del self.rx_bytes[:max_bytes]
                    if not self.rx_bytes:
                        self.rx_ev.clear()
                    return out

            def close(self) -> None:
                self.rx_ev.set()

        # Test legacy AT fallback
        legacy = LegacyFakeSerial()
        backend = near_dap.SerialDapBackend(
            "COM99", wireless=True, high_baud=2000000, link_wait_s=1.0, port_factory=lambda *_a, **_kw: legacy
        )
        self.assertFalse(backend.binary_mode)
        self.assertEqual(backend.packet_size, 64)
        self.assertEqual(backend.get_serial_number(), "NEARDAP-E21122334455")
        self.assertIn("AT+E5MODE=SLE", legacy.written)
        self.assertEqual(backend.exchange(bytes([0x02, 0x01]) + b"\x00" * 62), bytes([0x02, 0x01]))
        legacy.sle_up = False
        self.assertEqual(backend.exchange(bytes([0x00, 0x04])), b"\x00\x062.1.2\x00")
        backend.close()

        # Test high-speed binary mode upgrade + 509-byte TransferBlock write + clean EXIT_BIN
        fast = BinaryFakeSerial()
        fast_backend = near_dap.SerialDapBackend(
            "COM99", wireless=True, high_baud=921600, link_wait_s=1.0, port_factory=lambda *_a, **_kw: fast
        )
        self.assertTrue(fast_backend.binary_mode)
        self.assertEqual(fast_backend.packet_size, 512)
        self.assertEqual(fast_backend.packet_count, 6)
        self.assertEqual(fast_backend.get_serial_number(), "NEARDAP-E20000000001")
        write_126_words = struct.pack("<BBHB", 0x06, 0x00, 126, 0x0D) + b"\x5A" * (126 * 4)
        self.assertEqual(len(write_126_words), 509)
        self.assertEqual(fast_backend.exchange(write_126_words), struct.pack("<BHB", 0x06, 126, 0x01))
        # Verify CRC NACK triggered idempotent retransmit with the exact same seq
        self.assertEqual(len(fast.seen_seqs), 2)
        self.assertEqual(fast.seen_seqs[0], fast.seen_seqs[1])
        # Verify 6-deep async pipelining (all 6 submitted before awaiting any result)
        ops = [fast_backend.submit_async(bytes([0x05, 0x00, 0x01, 0x02])) for _ in range(6)]
        vals = [struct.unpack_from("<I", op.result(), 3)[0] for op in ops]
        self.assertEqual(len(set(vals)), 6)
        # Verify strict in-order Go-Back-N recovery when a mid-pipeline frame gets CRC NACKed
        fast.executed_seqs.clear()
        fast.inject_gbn_drop_seq = fast_backend._next_seq + 1
        gbn_ops = [fast_backend.submit_async(bytes([0x05, 0x00, 0x01, 0x02])) for _ in range(6)]
        gbn_vals = [struct.unpack_from("<I", op.result(), 3)[0] for op in gbn_ops]
        self.assertEqual(len(set(gbn_vals)), 6)
        self.assertEqual(fast.executed_seqs, sorted(fast.executed_seqs))
        self.assertEqual(len(fast.executed_seqs), 6)
        # Refill continuously past a gap. Recovery must stop at the window
        # already in flight, without replaying an accepted transfer.
        fast.executed_seqs.clear()
        fast.seen_seqs.clear()
        first_seq = fast_backend._next_seq
        fast.inject_gbn_drop_seq = first_seq + 1
        ops = []
        values = []
        for _ in range(96):
            if len(ops) == 6:
                values.append(struct.unpack_from("<I", ops.pop(0).result(), 3)[0])
            ops.append(fast_backend.submit_async(b"\x05\x00\x01\x02"))
        values.extend(struct.unpack_from("<I", op.result(), 3)[0] for op in ops)
        self.assertEqual(fast.executed_seqs, list(range(first_seq, first_seq + 96)))
        self.assertEqual(values, [0x10000000 + seq for seq in fast.executed_seqs])
        self.assertLessEqual(len(fast.seen_seqs), 96 + fast_backend.packet_count)
        # Verify dynamic SLE connection interval command
        ok, st = fast_backend.set_conn_interval(0x08)
        self.assertTrue(ok)
        self.assertIsNotNone(st)
        assert st is not None
        self.assertEqual(st["conn_interval"], 0x08)
        fast_backend.close()
        self.assertTrue(fast.exited_bin)

        # Verify wired mode defaults to 2 Mbps and handles pipelined coalesced writes cleanly
        wired_fake = BinaryFakeSerial()
        wired_fake.inject_crc_err_once = False
        wired_backend = near_dap.SerialDapBackend(
            "COM99", wireless=False, port_factory=lambda *_a, **_kw: wired_fake
        )
        self.assertEqual(wired_backend.high_baud, near_dap.DEFAULT_WIRED_HIGH_BAUD)
        self.assertEqual(wired_fake.baud, 2000000)
        wired_backend.close()
        self.assertTrue(wired_fake.exited_bin)

        for wireless, baud, features, expected_flags in (
            (True, 2000000, 0x200, b"\x02"),
            (True, 921600, 0x200, b""),
            (True, 2000000, 0, b""),
            (False, 2000000, 0x240, b"\x01"),
        ):
            relay = BinaryFakeSerial()
            relay.version = 2
            relay.features = features
            backend = near_dap.SerialDapBackend(
                "COM99", wireless=wireless, high_baud=baud, port_factory=lambda *_a, **_kw: relay
            )
            try:
                self.assertIsNotNone(relay.nonce)
                self.assertEqual((relay.nonce or b"")[8:], expected_flags)
            finally:
                backend.close()

        resumed = BinaryFakeSerial()
        resumed.version = 2
        resumed.in_bin = True
        resumed.baud = 2000000
        resumed.inject_crc_err_once = False
        resumed.drop_reply_once = True
        resumed.reply_cache[4] = b"\x05\x01\x01OLD!"
        backend = near_dap.SerialDapBackend("COM99", wireless=False, port_factory=lambda *_a, **_kw: resumed)
        try:
            op = backend.submit_async(b"\x05\x00\x01\x02")
            self.assertEqual(backend.exchange(b"\x07"), b"")
            self.assertTrue(resumed.abort_received.wait(timeout=1))
            self.assertEqual(op.result(), b"\x05\x01\x01" + struct.pack("<I", 0x10000004))
            self.assertEqual(resumed.seen_seqs.count(4), 2)
            self.assertEqual(resumed.executed_seqs.count(4), 1)

            cmd = near_dap.BIN_CMD_DAP_WIRED
            for direct in (True, False):
                resumed.truncate_reply_once = True
                seq = backend._next_seq
                request = b"\x05\x00\x01\x02"
                expected = b"\x05\x01\x01" + struct.pack("<I", 0x10000000 + seq)
                if direct:
                    self.assertEqual(backend._bin_command_active(cmd, request), (0, expected))
                else:
                    self.assertEqual(backend.exchange(request), expected)
                self.assertEqual(resumed.seen_seqs.count(seq), 2)
                self.assertEqual(resumed.executed_seqs.count(seq), 1)

            # A device NACK must remain visible to a direct caller.
            resumed.inject_crc_err_once = True
            seq = backend._next_seq
            self.assertEqual(backend._bin_command_active(cmd, request), (near_dap.BIN_STATUS_CRC_ERR, b""))
            self.assertEqual(resumed.seen_seqs.count(seq), 1)
            self.assertEqual(backend._bin_command_active(cmd, request, seq=seq)[0], 0)

            for _ in range(8):
                backend.submit_async(b"\x05\x00\x01\x02")
            deadline = time.monotonic() + 2
            while backend._pending and time.monotonic() < deadline:
                time.sleep(0.005)
            self.assertFalse(backend._pending)
            permits = [backend._inflight_sem.acquire(blocking=False) for _ in range(8)]
            self.assertEqual(permits, [True] * 8)
            for _ in permits:
                backend._inflight_sem.release()
            self.assertEqual(backend.exchange(b"\x05\x00\x01\x02")[:3], b"\x05\x01\x01")
        finally:
            backend.close()

    def test_wifi_tcp_backend_pipelining_and_usbip_v2(self) -> None:
        mock_target = near_dap.MockDapBackend("NEARDAP-WIFITEST01", packet_size=512, packet_count=1)
        tcp_server = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, mock_target)
        t_tcp = threading.Thread(target=tcp_server.serve_forever, daemon=True)
        t_tcp.start()
        wifi_backend = None
        usbip_server = None
        try:
            wifi_backend = near_dap.WifiTcpDapBackend("127.0.0.1", tcp_server.bound_port, pipeline_depth=6)
            self.assertEqual(wifi_backend.packet_size, 512)
            self.assertEqual(wifi_backend.packet_count, 6)
            self.assertEqual(wifi_backend.get_serial_number(), "NEARDAP-WIFITEST01")
            # Firmware TCP server reports packet_count=1, but WifiTcpDapBackend upgrades it to 6 for USB/IP v2.
            self.assertEqual(wifi_backend.exchange(bytes([0x00, 0xFE])), bytes([0x00, 0x01, 0x06]))

            # Verify 6-deep async pipelining over TCP
            ops = [wifi_backend.submit_async(bytes([0x00, 0x02])) for _ in range(6)]
            replies = [op.result() for op in ops]
            for rsp in replies:
                self.assertIn(b"E528H CMSIS-DAP", rsp)

            # Verify USB/IP v2 session over WifiTcpDapBackend
            desc = near_dap.VirtualCmsisDapDescriptors(
                protocol="v2",
                vid=near_dap.DEFAULT_VID,
                pid=near_dap.DEFAULT_PID,
                serial_number=wifi_backend.get_serial_number(),
                max_packet_size=wifi_backend.packet_size,
            )
            usbip_server = near_dap.UsbipServer("127.0.0.1", 0, desc, wifi_backend)
            t_usb = threading.Thread(target=usbip_server.serve_forever, daemon=True)
            t_usb.start()
            with socket.create_connection(("127.0.0.1", usbip_server.bound_port), timeout=2.0) as s:
                s.sendall(struct.pack(">HHI32s", near_dap.USBIP_VERSION, near_dap.OP_REQ_IMPORT, 0, b"1-1"))
                rep = near_dap.recv_exact(s, 8 + 312)
                assert rep is not None
                self.assertEqual(struct.unpack_from(">HHI", rep, 0), (0x0111, 0x0003, 0))
                st, ln, _ = usbip_submit(s, 1, near_dap.USBIP_DIR_OUT, 1, 2, out_data=bytes([0x00, 0xFE]))
                self.assertEqual((st, ln), (0, 2))
                st, ln, rsp = usbip_submit(s, 2, near_dap.USBIP_DIR_IN, 1, 512)
                self.assertEqual((st, ln, rsp), (0, 3, bytes([0x00, 0x01, 0x06])))
        finally:
            if usbip_server is not None:
                usbip_server.stop()
            if wifi_backend is not None:
                wifi_backend.close()
            tcp_server.stop()

    def test_wifi_timeout_and_old_socket_cleanup_preserve_new_requests(self) -> None:
        listener = socket.socket()
        listener.bind(("127.0.0.1", 0))
        listener.listen(3)
        listener.settimeout(3)
        stop_received = threading.Event()
        send_stop_reply = threading.Event()
        errors: list[Exception] = []

        def receive(conn: socket.socket) -> tuple[int, bytes]:
            header = near_dap.recv_exact(conn, 8)
            sig, length, kind, _ = struct.unpack("<IHBB", header)
            self.assertEqual(sig, near_dap.TCP_SIGNATURE)
            return kind, near_dap.recv_exact(conn, length)

        def reply(conn: socket.socket, kind: int, payload: bytes) -> None:
            conn.sendall(struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(payload), kind, 0) + payload)

        def probe() -> None:
            try:
                first, _ = listener.accept()
                with first:
                    first.settimeout(2)
                    for _ in range(3):
                        self.assertEqual(receive(first)[1][0], 0)
                        reply(first, near_dap.TCP_RSP_TYPE, b"\x00\x00")
                    self.assertEqual(receive(first), (near_dap.TCP_STREAM_CTRL_REQ_TYPE, b"\x01"))
                    reply(first, near_dap.TCP_STREAM_CTRL_RSP_TYPE, start_rsp)
                    self.assertEqual(receive(first), (near_dap.TCP_STREAM_CTRL_REQ_TYPE, b"\x03"))

                    replacement, _ = listener.accept()
                    with replacement:
                        replacement.settimeout(2)
                        self.assertEqual(receive(replacement), (near_dap.TCP_STREAM_CTRL_REQ_TYPE, b"\x02"))
                        stop_received.set()
                        self.assertTrue(send_stop_reply.wait(timeout=2))
                        try:
                            reply(first, near_dap.TCP_STREAM_CTRL_RSP_TYPE, b"\x03\x00")
                        except OSError:
                            pass
                        reply(replacement, near_dap.TCP_STREAM_CTRL_RSP_TYPE, stop_rsp)
                        for _ in range(2):
                            self.assertEqual(receive(replacement)[1], b"\x06\x00\x01\x00\x02")

                last, _ = listener.accept()
                with last:
                    last.settimeout(2)
                    self.assertEqual(receive(last)[1], b"\x00\x04")
                    reply(last, near_dap.TCP_RSP_TYPE, b"\x00\x062.1.2\x00")
            except Exception as exc:
                errors.append(exc)

        start_rsp = struct.pack("<B7xH22x", 1, 7)
        stop_rsp = struct.pack("<B3xH58x", 2, 7)
        worker = threading.Thread(target=probe, daemon=True)
        worker.start()
        backend = near_dap.WifiTcpDapBackend("127.0.0.1", listener.getsockname()[1], pipeline_depth=2, timeout_s=0.75)
        try:
            self.assertEqual(backend.exchange(b"\x07"), b"")  # Legacy peer has no response-free abort support.
            self.assertEqual(backend.stream_ctrl_raw(b"\x01"), start_rsp)
            old_socket = backend._sock
            with self.assertRaises(TimeoutError):
                backend.stream_ctrl_raw(b"\x03", timeout_s=0.05)
            self.assertTrue(backend._stream_active)
            stopped: list[bytes] = []

            def stop_stream() -> None:
                try:
                    stopped.append(backend.stream_ctrl_raw(b"\x02", timeout_s=1))
                except Exception as exc:
                    errors.append(exc)

            stop_thread = threading.Thread(target=stop_stream, daemon=True)
            stop_thread.start()
            self.assertTrue(stop_received.wait(timeout=2))
            backend._drop_socket(old_socket, "late cleanup of previous socket")
            send_stop_reply.set()
            stop_thread.join(timeout=2)
            self.assertEqual(stopped, [stop_rsp])
            self.assertFalse(backend._stream_active)

            missing = [backend.submit_async(b"\x06\x00\x01\x00\x02") for _ in range(2)]
            for op in missing:
                self.assertTrue(op._event.wait(timeout=2))
            self.assertFalse(backend._pending_q)
            permits = [backend._inflight_sem.acquire(blocking=False) for _ in range(2)]
            self.assertEqual(permits, [True, True])
            for _ in permits:
                backend._inflight_sem.release()
            self.assertEqual(backend.exchange(b"\x00\x04"), b"\x00\x062.1.2\x00")
            for op in missing:
                self.assertEqual(op.result(), b"\x06\x00\x00\x07")
        finally:
            send_stop_reply.set()
            backend.close()
            listener.close()
            worker.join(timeout=3)
        self.assertFalse(errors)

    def test_tcp_transfer_abort_checks_exact_firmware_response(self) -> None:
        for name, supported in (
            (b"Near-DAP 2\x00", True),
            (b"Near-DAP 2 Fast-R4\x00", True),
            (b"Near-DAP 2 Fast-R40\x00", False),
            (b"Near-DAP 2 Fast-R4", False),
            (b"", False),
        ):
            with self.subTest(name=name):
                probe = Mock(spec=near_dap.WifiTcpDapBackend)
                probe.exchange.side_effect = [
                    b"\x00\x02\x00\x04",
                    b"\x00\x00",
                    bytes([0, len(name)]) + name,
                ]
                near_dap.WifiTcpDapBackend._probe_info(probe)
                self.assertEqual(probe._supports_transfer_abort, supported)

    def test_tcp_transfer_abort_completes_only_the_original_request(self) -> None:
        started = threading.Event()
        cancelled = threading.Event()

        class Transfer(PipelinedOp):
            def result(self) -> bytes:
                if not cancelled.wait(timeout=2):
                    raise TimeoutError("test probe did not receive the abort")
                return struct.pack("<BHBI", 6, 1, 1, 0x12345678)

        class AbortableProbe(near_dap.MockDapBackend):
            def submit_async(self, request: bytes) -> PipelinedOp:
                if request[0] == 0x06:
                    started.set()
                    return Transfer()
                if request[0] == 0x07:
                    cancelled.set()
                return super().submit_async(request)

        probe = AbortableProbe()
        bridge = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, probe)
        threading.Thread(target=bridge.serve_forever, daemon=True).start()
        peer = near_dap.WifiTcpDapBackend("127.0.0.1", bridge.bound_port)
        try:
            self.assertEqual(peer.exchange(b"\x07"), b"")
            self.assertFalse(cancelled.is_set())
            transfer = peer.submit_async(b"\x06\x00\x04\x00\x02")
            self.assertTrue(started.wait(timeout=1))
            self.assertEqual(peer.exchange(b"\x07"), b"")
            self.assertEqual(transfer.result(), struct.pack("<BHBI", 6, 1, 1, 0x12345678))
            self.assertEqual(peer.exchange(b"\x00\x04"), b"\x00\x062.1.2\x00")
        finally:
            peer.close()
            bridge.stop()

    def test_stream_benchmark_separates_board_timing_and_pc_delivery(self) -> None:
        def run(delivery_ns: int) -> dict:
            backend = Mock(wireless=False)
            backend.stream_rx_stats = {"crc_errors": 0, "queue_drops": 0}
            backend.stream_stop.return_value = dict.fromkeys(
                (
                    "samples_dropped_overrun", "batches_dropped_tx", "swd_errors", "swd_read_us_min",
                    "swd_read_us_avg", "swd_read_us_max", "sle_credit_waits",
                ),
                0,
            )
            backend.stream_stop.return_value.update(
                samples_captured=2, batches_built=2, batches_sent=2, start_ts_us=1000, last_ts_us=2000
            )

            def start(*_args, **_kwargs) -> dict:
                now_ns = time.perf_counter_ns()
                batches = []
                for index in range(2):
                    ts = 1000 * (index + 1)
                    frame = struct.pack("<BBHIIQHBBII", 1, 0, 7, index, index, ts, 1, 8, 1, ts, index)
                    batches.append(near_dap.parse_stream_batch(frame, received_ns=now_ns + (index + 1) * delivery_ns))
                backend.read_stream_batch.side_effect = [*batches, None]
                return {
                    "session_id": 7, "actual_rate_hz": 1000, "timer_clock_hz": 24000000, "timer_load_ticks": 24000,
                    "record_bytes": 8, "samples_per_batch": 1, "batch_payload_bytes": 32, "dpidr": 0,
                }

            backend.stream_start.side_effect = start
            return stream_benchmark.run_stream_case(
                backend, name="pc-clock", variables=[near_dap.StreamVar(0x20000000)], sample_rate_hz=1000, duration_s=0
            )

        fast = run(50_000_000)
        slow = run(100_000_000)
        self.assertEqual(fast["target"], slow["target"])
        self.assertEqual(fast["pc_e2e"]["rx_payload_bytes"], slow["pc_e2e"]["rx_payload_bytes"])
        self.assertGreater(fast["pc_e2e"]["effective_sample_rate_hz"], slow["pc_e2e"]["effective_sample_rate_hz"])
        self.assertGreater(fast["pc_e2e"]["payload_KiB_per_s"], slow["pc_e2e"]["payload_KiB_per_s"])

    def test_stream_benchmark_stdout_is_json_even_during_backend_setup(self) -> None:
        def create_backend(*_args, **_kwargs):
            print("transport setup")
            return Mock(binary_mode=True, last_status={"stream_supported": True}, wireless=False)

        for option, value, backend_name in (
            ("--port", "COM99", "SerialDapBackend"),
            ("--wifi-host", "127.0.0.1", "WifiTcpDapBackend"),
        ):
            with self.subTest(backend=backend_name):
                stdout = io.StringIO()
                stderr = io.StringIO()
                with redirect_stdout(stdout), redirect_stderr(stderr):
                    with patch.object(stream_benchmark, backend_name, side_effect=create_backend):
                        with patch.object(stream_benchmark, "run_stream_case", return_value={"verified": True}):
                            self.assertEqual(stream_benchmark.main([option, value, "--rate-hz", "1"]), 0)
                self.assertEqual(json.loads(stdout.getvalue())["case"], {"verified": True})
                self.assertIn("transport setup", stderr.getvalue())

    def test_stream_protocol_codec_and_large_frame_resync(self) -> None:
        # 1. Start request encoding
        vars_list = [
            near_dap.StreamVar(0xE0001004, 4),
            near_dap.StreamVar(0x20000000, 2),
            near_dap.StreamVar(0x20000002, 1),
        ]
        req = near_dap.encode_stream_start_req(
            vars_list,
            20000,
            swd_clock_hz=8_000_000,
            flags=near_dap.STREAM_FLAG_AUTO_ATTACH | near_dap.STREAM_FLAG_DELTA_TS,
            max_batch_bytes=1200,
            max_flush_ms=15,
        )
        self.assertEqual(len(req), 24 + 3 * 8)
        self.assertEqual(req[0], near_dap.STREAM_SUBCMD_START)
        self.assertEqual(req[3], 3)
        self.assertEqual(struct.unpack_from("<I", req, 4)[0], 20000)

        # 2. Batch decoding (u32 ts with 32-bit wraparound + mixed 4B/2B/1B vars)
        base_ts = (1 << 32) - 50
        rec_bytes = 4 + 4 + 2 + 1
        batch_hdr = struct.pack(
            "<BBHIIQHBB",
            1,
            0,
            7,
            42,
            1000,
            base_ts,
            3,
            rec_bytes,
            3,
        )
        records = b"".join(
            struct.pack("<IIHB", (base_ts + i * 40) & 0xFFFFFFFF, 0x1000 + i, 0x200 + i, 0x30 + i)
            for i in range(3)
        )
        batch = near_dap.parse_stream_batch(batch_hdr + records, var_sizes=(4, 2, 1))
        self.assertEqual(batch.session_id, 7)
        self.assertEqual(batch.frame_seq, 42)
        self.assertEqual(batch.sample_count, 3)
        self.assertFalse(batch.delta_ts)
        self.assertEqual([ts for ts, _ in batch.samples], [base_ts, base_ts + 40, base_ts + 80])
        self.assertEqual(batch.samples[2][1], (0x1002, 0x202, 0x32))

        # 3. Compact delta-u16 batch decoding (~1200B full frame = 196 samples of 1x u32)
        n_delta = 196
        delta_hdr = struct.pack(
            "<BBHIIQHBB",
            1,
            near_dap.STREAM_BATCH_FLAG_DELTA_TS | near_dap.STREAM_BATCH_FLAG_FINAL,
            9,
            100,
            19600,
            5_000_000,
            n_delta,
            6,
            1,
        )
        delta_recs = b"".join(
            struct.pack("<HI", 0 if i == 0 else 50, 0xABC00000 + i) for i in range(n_delta)
        )
        full_1200 = delta_hdr + delta_recs
        self.assertEqual(len(full_1200), 1200)
        delta_batch = near_dap.parse_stream_batch(full_1200, var_sizes=(4,))
        self.assertTrue(delta_batch.delta_ts)
        self.assertTrue(delta_batch.is_final)
        self.assertEqual(delta_batch.samples[0], (5_000_000, (0xABC00000,)))
        self.assertEqual(delta_batch.samples[-1], (5_000_000 + 195 * 50, (0xABC00000 + 195,)))

        # 4. Large 1200B BIN_CMD_STREAM_DATA framing + CRC + resync through stray logs
        wire_1200 = near_dap.encode_bin_frame(
            near_dap.BIN_CMD_STREAM_DATA,
            100,
            full_1200,
            max_payload=near_dap.BIN_STREAM_MAX_PAYLOAD,
        )
        bad_1200 = bytearray(wire_1200)
        bad_1200[-2] ^= 0x55
        stream = bytearray(b"stray log\r\n" + bytes(bad_1200) + b"noise" + wire_1200)
        crc_fails: list[tuple[int, int]] = []
        parsed = near_dap.pop_bin_frame(
            stream,
            max_payload=near_dap.BIN_STREAM_MAX_PAYLOAD,
            on_crc_fail=lambda t, s: crc_fails.append((t, s)),
        )
        self.assertIsNotNone(parsed)
        assert parsed is not None
        self.assertEqual(parsed, (near_dap.BIN_CMD_STREAM_DATA, 0, 100, full_1200))
        self.assertEqual(crc_fails, [(near_dap.BIN_CMD_STREAM_DATA, 100)])

        # 5. Maximum 48 variables fit in a single 512 B STREAM_START frame and 255 B record_bytes limit
        self.assertEqual(near_dap.STREAM_MAX_VARS, 48)
        vars_48 = [near_dap.StreamVar(0x20000000 + i * 4, 4) for i in range(48)]
        req_48 = near_dap.encode_stream_start_req(
            vars_48,
            800,
            swd_clock_hz=8_000_000,
            flags=near_dap.STREAM_FLAG_AUTO_ATTACH | near_dap.STREAM_FLAG_DELTA_TS,
            max_batch_bytes=1200,
        )
        self.assertEqual(len(req_48), 24 + 48 * 8)
        self.assertLessEqual(len(req_48), near_dap.DAP_PACKET_SIZE)
        self.assertEqual(req_48[3], 48)
        with self.assertRaises(ValueError):
            near_dap.encode_stream_start_req(vars_48 + [near_dap.StreamVar(0x20000100, 4)], 800)

        rec_48 = 2 + 48 * 4  # 194 B <= 255 B uint8_t record_bytes; 6 samples fit in 1200 B (1188 B)
        hdr_48 = struct.pack(
            "<BBHIIQHBB",
            1,
            near_dap.STREAM_BATCH_FLAG_DELTA_TS,
            11,
            1,
            0,
            2_000_000,
            6,
            rec_48,
            48,
        )
        recs_48 = b"".join(
            struct.pack("<H48I", 0 if s == 0 else 1250, *(s * 100 + i for i in range(48)))
            for s in range(6)
        )
        batch_48 = near_dap.parse_stream_batch(hdr_48 + recs_48, var_sizes=(4,) * 48)
        self.assertEqual(batch_48.sample_count, 6)
        self.assertEqual(batch_48.var_count, 48)
        self.assertEqual(batch_48.samples[5][1][47], 547)

    def test_serial_backend_autonomous_streaming_flow(self) -> None:
        class StreamFakeSerial:
            def __init__(self) -> None:
                self.baud = 115200
                self.in_bin = False
                self.rx_buf = bytearray()
                self.out_buf = bytearray()
                self.out_cond = threading.Condition()
                self.closed = False
                self.sink_only = False
                self.started = False
                self.stopped = False

            def _push_out(self, data: bytes) -> None:
                with self.out_cond:
                    self.out_buf.extend(data)
                    self.out_cond.notify_all()

            def _status_payload(self) -> bytes:
                # bit0..2=SLE READY, bit6=pipelined, bit7=stream_supported => 0xC7
                return (
                    struct.pack("<BBHIBBBBBHH", 1, 0xC7, 512, self.baud, 0, 1, 5, 2, 10, 0x0C, 1500)
                    + bytes.fromhex("E2BB006329A6")
                    + bytes.fromhex("E2826BF1714E")
                )

            def _host_stats_payload(self) -> bytes:
                return struct.pack(
                    "<BBHIIIIIIIQQ",
                    1 if self.sink_only else 0,
                    0,
                    1,
                    2,
                    2400,
                    0,
                    2,
                    0,
                    1200,
                    0,
                    1_000_000,
                    1_010_000,
                )

            def set_baudrate(self, baud: int) -> None:
                self.baud = baud

            def flush_input(self) -> None:
                pass

            def cancel_io(self) -> None:
                with self.out_cond:
                    self.out_cond.notify_all()

            def write(self, data: bytes) -> None:
                if not self.in_bin:
                    text = data.decode("ascii", errors="ignore")
                    if "AT+E5ROLE?" in text:
                        self._push_out(b"+E5ROLE:AUTO,HOST,READY,E2BB006329A6,E2826BF1714E\r\nOK\r\n")
                    elif "AT+E5BIN=" in text:
                        self.in_bin = True
                        self._push_out(b"+E5BIN:OK,2000000,512\r\nOK\r\n")
                    return
                self.rx_buf.extend(data)
                while True:
                    parsed = near_dap.pop_bin_frame(self.rx_buf)
                    if parsed is None:
                        break
                    msg_type, _flags, seq, payload = parsed
                    if msg_type == near_dap.BIN_CMD_PING:
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, self._status_payload()))
                    elif msg_type == near_dap.BIN_CMD_STREAM_HOST_CTRL:
                        op = payload[0]
                        if op == near_dap.BIN_HOST_CTRL_SET_SINK_ONLY:
                            self.sink_only = bool(payload[1])
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, self._host_stats_payload()))
                    elif msg_type == near_dap.BIN_CMD_STREAM_CTRL_SLE:
                        sub = payload[0]
                        if sub == near_dap.STREAM_SUBCMD_START:
                            self.started = True
                            rsp = struct.pack(
                                "<BBBBHHHHIIIII",
                                near_dap.STREAM_SUBCMD_START,
                                0,
                                8,
                                0,
                                147,
                                1200,
                                1,
                                0,
                                0x6BA02477,
                                40_000_000,
                                4000,
                                10_000_000,
                                0x23000002,
                            )
                            self._push_out(near_dap.encode_bin_frame(msg_type, seq, rsp))
                            # Immediately push two 1200B unidirectional stream batch frames
                            for fseq in range(2):
                                bflags = near_dap.STREAM_BATCH_FLAG_FINAL if fseq == 1 else 0
                                base_ts = 1_000_000 + fseq * 147 * 100
                                bhdr = struct.pack(
                                    "<BBHIIQHBB",
                                    1,
                                    bflags,
                                    1,
                                    fseq,
                                    fseq * 147,
                                    base_ts,
                                    147,
                                    8,
                                    1,
                                )
                                brecs = b"".join(
                                    struct.pack("<II", base_ts + i * 100, 0x5000 + fseq * 147 + i)
                                    for i in range(147)
                                )
                                self._push_out(
                                    near_dap.encode_bin_frame(
                                        near_dap.BIN_CMD_STREAM_DATA,
                                        fseq,
                                        bhdr + brecs,
                                        max_payload=near_dap.BIN_STREAM_MAX_PAYLOAD,
                                    )
                                )
                        elif sub in (near_dap.STREAM_SUBCMD_STOP, near_dap.STREAM_SUBCMD_STATS):
                            if sub == near_dap.STREAM_SUBCMD_STOP:
                                self.stopped = True
                            st_rsp = struct.pack(
                                "<BBBBHHIIIIIIIIIIQQ",
                                sub,
                                0,
                                0,
                                1,
                                1,
                                0,
                                294,
                                0,
                                2,
                                2,
                                0,
                                0,
                                22,
                                31,
                                25,
                                0,
                                1_000_000,
                                1_029_300,
                            )
                            self._push_out(near_dap.encode_bin_frame(msg_type, seq, st_rsp))
                    elif msg_type == near_dap.BIN_CMD_EXIT_BIN:
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, b""))

            def read_some(self, max_bytes: int = 16384) -> bytes:
                with self.out_cond:
                    if not self.out_buf and not self.closed:
                        self.out_cond.wait(timeout=0.05)
                    if not self.out_buf:
                        return b""
                    chunk = bytes(self.out_buf[:max_bytes])
                    del self.out_buf[:max_bytes]
                    return chunk

            def readline(self, timeout_s: float) -> str | None:
                with self.out_cond:
                    nl = self.out_buf.find(b"\n")
                    if nl < 0:
                        self.out_cond.wait(timeout=timeout_s)
                        nl = self.out_buf.find(b"\n")
                    if nl < 0:
                        return None
                    line = bytes(self.out_buf[: nl + 1])
                    del self.out_buf[: nl + 1]
                    return line.decode("ascii").strip()

            def close(self) -> None:
                with self.out_cond:
                    self.closed = True
                    self.out_cond.notify_all()

        fake = StreamFakeSerial()
        backend = near_dap.SerialDapBackend(
            "COM99",
            wireless=True,
            high_baud=2_000_000,
            port_factory=lambda *_a, **_kw: fake,
        )
        try:
            self.assertTrue(backend.binary_mode)
            assert backend.last_status is not None
            self.assertTrue(backend.last_status["stream_supported"])

            hs0 = backend.stream_host_ctrl(near_dap.BIN_HOST_CTRL_RESET_STATS)
            self.assertFalse(hs0["sink_only"])

            start_info = backend.stream_start([near_dap.StreamVar(0xE0001004, 4)], sample_rate_hz=10000)
            self.assertEqual(start_info["dpidr"], 0x6BA02477)
            self.assertEqual(start_info["samples_per_batch"], 147)
            self.assertEqual(start_info["batch_payload_bytes"], 1200)

            b0 = backend.read_stream_batch(timeout_s=1.0)
            b1 = backend.read_stream_batch(timeout_s=1.0)
            self.assertIsNotNone(b0)
            self.assertIsNotNone(b1)
            assert b0 is not None and b1 is not None
            self.assertEqual((b0.frame_seq, b0.sample_count, b0.raw_len), (0, 147, 1200))
            self.assertEqual((b1.frame_seq, b1.sample_count, b1.is_final), (1, 147, True))
            self.assertEqual(b0.samples[0], (1_000_000, (0x5000,)))
            self.assertEqual(b1.samples[-1], (1_000_000 + 293 * 100, (0x5000 + 293,)))

            tgt_stats = backend.stream_stop()
            self.assertEqual(tgt_stats["samples_captured"], 294)
            self.assertEqual(tgt_stats["swd_read_us_avg"], 25)

            hs1 = backend.stream_host_ctrl(near_dap.BIN_HOST_CTRL_GET_STATS)
            self.assertEqual(hs1["sle_rx_frames"], 2)
            self.assertGreater(hs1["sle_rx_KiB_per_s"], 200.0)
        finally:
            backend.close()
        self.assertTrue(fake.started and fake.stopped)

    def test_wifi_tcp_autonomous_streaming_32_vars(self) -> None:
        """Verify WifiTcpDapBackend handles 32-variable stream control and unsolicited data batches."""
        vars32 = [near_dap.StreamVar(0x24000000 + 4 * i, 4) for i in range(32)]
        record_bytes = 2 + 32 * 4  # delta-ts (2B) + 32 * u32 (128B) = 130B
        samples_per_batch = (1200 - near_dap.STREAM_BATCH_HDR_SIZE) // record_bytes
        self.assertEqual(samples_per_batch, 9)

        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        srv.listen(1)
        port = srv.getsockname()[1]
        server_state = {"started": False, "stopped": False}

        def _send_tcp(conn: socket.socket, pkt_type: int, payload: bytes, flags: int = 0) -> None:
            conn.sendall(struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(payload), pkt_type, flags) + payload)

        def _serve() -> None:
            conn, _ = srv.accept()
            with conn:
                while True:
                    hdr = near_dap.recv_exact(conn, 8)
                    if hdr is None:
                        break
                    sig, length, pkt_type, _flags = struct.unpack("<IHBB", hdr)
                    assert sig == near_dap.TCP_SIGNATURE
                    payload = near_dap.recv_exact(conn, length)
                    assert payload is not None
                    if pkt_type == near_dap.TCP_REQ_TYPE:
                        if payload == bytes([0x00, 0xFF]):
                            _send_tcp(conn, near_dap.TCP_RSP_TYPE, struct.pack("<BBH", 0x00, 0x02, 512))
                        elif payload == bytes([0x00, 0x03]):
                            sn = b"WS63-WIFI-TEST\x00"
                            _send_tcp(conn, near_dap.TCP_RSP_TYPE, bytes([0x00, len(sn)]) + sn)
                        else:
                            _send_tcp(conn, near_dap.TCP_RSP_TYPE, bytes([payload[0], 0x00]))
                    elif pkt_type == near_dap.TCP_STREAM_CTRL_REQ_TYPE:
                        subcmd = payload[0]
                        if subcmd == near_dap.STREAM_SUBCMD_START:
                            server_state["started"] = True
                            var_count = payload[3]
                            self.assertEqual(var_count, 32)
                            rsp = struct.pack(
                                "<BBBBHHHHIIIII",
                                near_dap.STREAM_SUBCMD_START,
                                near_dap.STREAM_STATUS_OK,
                                record_bytes,
                                0,
                                samples_per_batch,
                                near_dap.STREAM_BATCH_HDR_SIZE + samples_per_batch * record_bytes,
                                7,
                                0,
                                0x6BA02477,
                                24_000_000,
                                12_000,
                                2_000_000,
                                0x23000012,
                            )
                            _send_tcp(conn, near_dap.TCP_STREAM_CTRL_RSP_TYPE, rsp)
                            # Push one unsolicited 32-var batch over Wi-Fi TCP
                            body = bytearray(
                                struct.pack(
                                    "<BBHIIQHBB",
                                    near_dap.STREAM_PROTO_VERSION,
                                    near_dap.STREAM_BATCH_FLAG_DELTA_TS | near_dap.STREAM_BATCH_FLAG_FINAL,
                                    7,
                                    0,
                                    0,
                                    5_000_000,
                                    samples_per_batch,
                                    record_bytes,
                                    32,
                                )
                            )
                            for s_idx in range(samples_per_batch):
                                dt = 0 if s_idx == 0 else 500
                                body.extend(struct.pack("<H", dt))
                                for v_idx in range(32):
                                    body.extend(struct.pack("<I", (s_idx << 8) | v_idx))
                            _send_tcp(conn, near_dap.TCP_STREAM_DATA_TYPE, bytes(body), flags=0)
                        elif subcmd == near_dap.STREAM_SUBCMD_STOP:
                            server_state["stopped"] = True
                            st_rsp = struct.pack(
                                "<BBBBHHIIIIIIIIIIQQ",
                                near_dap.STREAM_SUBCMD_STOP,
                                near_dap.STREAM_STATUS_OK,
                                0,
                                32,
                                7,
                                0,
                                samples_per_batch,
                                0,
                                1,
                                1,
                                0,
                                0,
                                240,
                                260,
                                250,
                                0,
                                5_000_000,
                                5_004_000,
                            )
                            _send_tcp(conn, near_dap.TCP_STREAM_CTRL_RSP_TYPE, st_rsp)

        t = threading.Thread(target=_serve, daemon=True)
        t.start()
        try:
            backend = near_dap.WifiTcpDapBackend("127.0.0.1", port=port)
            try:
                self.assertEqual(backend.get_serial_number(), "WS63-WIFI-TEST")
                info = backend.stream_start(
                    vars32,
                    sample_rate_hz=2000,
                    flags=near_dap.STREAM_FLAG_AUTO_ATTACH | near_dap.STREAM_FLAG_DELTA_TS,
                )
                self.assertEqual(info["record_bytes"], 130)
                self.assertEqual(info["samples_per_batch"], 9)
                batch = backend.read_stream_batch(timeout_s=1.0)
                self.assertIsNotNone(batch)
                assert batch is not None
                self.assertEqual(batch.var_count, 32)
                self.assertEqual(batch.sample_count, 9)
                self.assertTrue(batch.is_final)
                self.assertEqual(batch.samples[0][0], 5_000_000)
                self.assertEqual(batch.samples[0][1][0], 0)
                self.assertEqual(batch.samples[0][1][31], 31)
                self.assertEqual(batch.samples[8][0], 5_004_000)
                self.assertEqual(batch.samples[8][1][31], (8 << 8) | 31)
                stats = backend.stream_stop()
                self.assertEqual(stats["samples_captured"], 9)
                self.assertEqual(stats["swd_read_us_avg"], 250)
            finally:
                backend.close()
        finally:
            srv.close()
            t.join(timeout=2.0)
        self.assertTrue(server_state["started"] and server_state["stopped"])

    def _make_wired_stream_fake_serial(self):
        class WiredStreamFakeSerial:
            def __init__(self) -> None:
                self.baud = 115200
                self.in_bin = False
                self.exited_bin = False
                self.rx_buf = bytearray()
                self.out_buf = bytearray()
                self.out_cond = threading.Condition()
                self.closed = False
                self.stream_active = False
                self.start_count = 0
                self.stop_count = 0
                self.disconnect_count = 0
                self.saw_sle_stream_cmd = False
                self.role_commands: list[str] = []
                self.start_seqs: list[int] = []
                self.inject_start_crc_nack_once = True
                self.uart_tx_frames = 0
                self.session_id = 0
                self.last_var_count = 0
                self.last_record_bytes = 0
                self.last_samples_per_batch = 0
                self.last_delta_ts = False

            def _push_out(self, data: bytes) -> None:
                with self.out_cond:
                    self.out_buf.extend(data)
                    self.out_cond.notify_all()

            def _status_payload(self) -> bytes:
                # bit0=sle_enabled, bit6=pipelined, bit7=stream_supported => 0xC1; active_role=0 (TARGET)
                return (
                    struct.pack("<BBHIBBBBBHH", 1, 0xC1, 512, self.baud, 0, 0, 2, 0, 4, 0x0C, 0)
                    + bytes.fromhex("E2AA11223344")
                    + bytes.fromhex("000000000000")
                )

            def _host_stats_payload(self) -> bytes:
                return struct.pack(
                    "<BBHIIIIIIIQQ",
                    0,
                    0,
                    self.session_id,
                    0,
                    0,
                    0,
                    self.uart_tx_frames,
                    0,
                    0,
                    0,
                    0,
                    0,
                )

            def _make_batch(self, fseq: int, first_idx: int, sample_count: int, is_final: bool) -> bytes:
                bflags = (near_dap.STREAM_BATCH_FLAG_DELTA_TS if self.last_delta_ts else 0) | (
                    near_dap.STREAM_BATCH_FLAG_FINAL if is_final else 0
                )
                base_ts = 2_000_000 + first_idx * 250
                body = bytearray(
                    struct.pack(
                        "<BBHIIQHBB",
                        near_dap.STREAM_PROTO_VERSION,
                        bflags,
                        self.session_id,
                        fseq,
                        first_idx,
                        base_ts,
                        sample_count,
                        self.last_record_bytes,
                        self.last_var_count,
                    )
                )
                for s_idx in range(sample_count):
                    if self.last_delta_ts:
                        body.extend(struct.pack("<H", 0 if s_idx == 0 else 250))
                    else:
                        body.extend(struct.pack("<I", (base_ts + s_idx * 250) & 0xFFFFFFFF))
                    for v_idx in range(self.last_var_count):
                        body.extend(struct.pack("<I", ((first_idx + s_idx) << 8) | v_idx))
                return bytes(body)

            def set_baudrate(self, baud: int) -> None:
                self.baud = baud

            def flush_input(self) -> None:
                pass

            def cancel_io(self) -> None:
                with self.out_cond:
                    self.out_cond.notify_all()

            def write(self, data: bytes) -> None:
                if not self.in_bin:
                    text = data.decode("ascii", errors="ignore").strip()
                    if text.startswith("AT+E5ROLE"):
                        self.role_commands.append(text)
                        self._push_out(b"+E5ROLE:AUTO,TARGET,ADV,E2AA11223344,000000000000\r\nOK\r\n")
                    elif text.startswith("AT+E5BIN="):
                        req_baud = int(text.split("=", 1)[1])
                        self.in_bin = True
                        self._push_out(f"+E5BIN:OK,{req_baud},512\r\nOK\r\n".encode("ascii"))
                    return
                self.rx_buf.extend(data)
                while True:
                    parsed = near_dap.pop_bin_frame(self.rx_buf)
                    if parsed is None:
                        break
                    msg_type, _flags, seq, payload = parsed
                    if msg_type == near_dap.BIN_CMD_PING:
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, self._status_payload()))
                    elif msg_type == near_dap.BIN_CMD_STREAM_CTRL_SLE:
                        self.saw_sle_stream_cmd = True
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, b"", flags=near_dap.BIN_STATUS_SLE_LINK))
                    elif msg_type == near_dap.BIN_CMD_STREAM_HOST_CTRL:
                        op = payload[0]
                        if op == near_dap.BIN_HOST_CTRL_RESET_STATS:
                            self.uart_tx_frames = 0
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, self._host_stats_payload()))
                    elif msg_type == near_dap.BIN_CMD_DAP_WIRED:
                        cmd = payload[0]
                        if cmd == 0x00 and len(payload) == 2:
                            if payload[1] == 0xFE:
                                rsp = bytes([0x00, 0x01, 0x06])
                            elif payload[1] == 0xFF:
                                rsp = struct.pack("<BBH", 0x00, 0x02, 512)
                            elif payload[1] == 0x03:
                                sn = b"NEARDAP-WIRED01\x00"
                                rsp = bytes([0x00, len(sn)]) + sn
                            elif payload[1] == 0x02:
                                prod = b"E528H CMSIS-DAP\x00"
                                rsp = bytes([0x00, len(prod)]) + prod
                            else:
                                rsp = bytes([0x00, 0x00])
                        elif self.stream_active:
                            rsp = bytes([0xFF])
                        elif cmd == 0x02:
                            rsp = bytes([0x02, 0x01])
                        elif cmd == 0x03:
                            self.disconnect_count += 1
                            rsp = bytes([0x03, 0x00])
                        elif cmd == 0x05 and len(payload) >= 4 and payload[3] == 0x02:
                            rsp = bytes([0x05, 0x01, 0x01]) + struct.pack("<I", 0x6BA02477)
                        else:
                            rsp = bytes([cmd, 0x00])
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, rsp))
                    elif msg_type == near_dap.BIN_CMD_STREAM_CTRL_WIRED:
                        sub = payload[0]
                        if sub == near_dap.STREAM_SUBCMD_START:
                            self.start_seqs.append(seq)
                            if self.inject_start_crc_nack_once:
                                self.inject_start_crc_nack_once = False
                                self._push_out(
                                    near_dap.encode_bin_frame(msg_type, seq, b"", flags=near_dap.BIN_STATUS_CRC_ERR)
                                )
                                continue
                            self.start_count += 1
                            self.session_id += 1
                            self.uart_tx_frames = 0
                            flags = payload[2]
                            var_count = payload[3]
                            max_batch = struct.unpack_from("<H", payload, 12)[0] or near_dap.BIN_STREAM_DEFAULT_BATCH_BYTES
                            delta_ts = bool(flags & near_dap.STREAM_FLAG_DELTA_TS)
                            rec_bytes = (2 if delta_ts else 4) + var_count * 4
                            spb = (max_batch - near_dap.STREAM_BATCH_HDR_SIZE) // rec_bytes
                            self.last_var_count = var_count
                            self.last_record_bytes = rec_bytes
                            self.last_samples_per_batch = spb
                            self.last_delta_ts = delta_ts
                            self.stream_active = True
                            rsp = struct.pack(
                                "<BBBBHHHHIIIII",
                                near_dap.STREAM_SUBCMD_START,
                                near_dap.STREAM_STATUS_OK,
                                rec_bytes,
                                0,
                                spb,
                                near_dap.STREAM_BATCH_HDR_SIZE + spb * rec_bytes,
                                self.session_id,
                                0,
                                0x6BA02477,
                                40_000_000,
                                10_000,
                                4_000_000,
                                0x23000012,
                            )
                            self._push_out(near_dap.encode_bin_frame(msg_type, seq, rsp))
                            batch0 = self._make_batch(0, 0, spb, is_final=False)
                            self.uart_tx_frames += 1
                            self._push_out(
                                near_dap.encode_bin_frame(
                                    near_dap.BIN_CMD_STREAM_DATA,
                                    0,
                                    batch0,
                                    max_payload=near_dap.BIN_STREAM_MAX_PAYLOAD,
                                )
                            )
                        elif sub == near_dap.STREAM_SUBCMD_STOP:
                            was_active = self.stream_active
                            self.stream_active = False
                            self.stop_count += 1
                            if was_active:
                                # Simulate firmware draining FINAL batch onto UART BEFORE sending STOP reply.
                                batch1 = self._make_batch(1, self.last_samples_per_batch, self.last_samples_per_batch, is_final=True)
                                self.uart_tx_frames += 1
                                self._push_out(
                                    near_dap.encode_bin_frame(
                                        near_dap.BIN_CMD_STREAM_DATA,
                                        1,
                                        batch1,
                                        max_payload=near_dap.BIN_STREAM_MAX_PAYLOAD,
                                    )
                                )
                            total_samples = self.last_samples_per_batch * 2
                            st_rsp = struct.pack(
                                "<BBBBHHIIIIIIIIIIQQ",
                                sub,
                                near_dap.STREAM_STATUS_OK,
                                0,
                                self.last_var_count,
                                self.session_id,
                                0,
                                total_samples,
                                0,
                                2,
                                2,
                                0,
                                0,
                                15,
                                20,
                                17,
                                0,
                                2_000_000,
                                2_000_000 + max(0, total_samples - 1) * 250,
                            )
                            self._push_out(near_dap.encode_bin_frame(msg_type, seq, st_rsp))
                        elif sub == near_dap.STREAM_SUBCMD_STATS:
                            st_rsp = struct.pack(
                                "<BBBBHHIIIIIIIIIIQQ",
                                sub,
                                near_dap.STREAM_STATUS_OK,
                                1 if self.stream_active else 0,
                                self.last_var_count,
                                self.session_id,
                                0,
                                self.last_samples_per_batch,
                                0,
                                1,
                                1,
                                0,
                                0,
                                15,
                                20,
                                17,
                                0,
                                2_000_000,
                                2_000_000 + max(0, self.last_samples_per_batch - 1) * 250,
                            )
                            self._push_out(near_dap.encode_bin_frame(msg_type, seq, st_rsp))
                    elif msg_type == near_dap.BIN_CMD_EXIT_BIN:
                        self.stream_active = False
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, b""))
                        self.in_bin = False
                        self.exited_bin = True

            def read_some(self, max_bytes: int = 16384) -> bytes:
                with self.out_cond:
                    if not self.out_buf and not self.closed:
                        self.out_cond.wait(timeout=0.05)
                    if not self.out_buf:
                        return b""
                    chunk = bytes(self.out_buf[:max_bytes])
                    del self.out_buf[:max_bytes]
                    return chunk

            def readline(self, timeout_s: float) -> str | None:
                with self.out_cond:
                    nl = self.out_buf.find(b"\n")
                    if nl < 0:
                        self.out_cond.wait(timeout=timeout_s)
                        nl = self.out_buf.find(b"\n")
                    if nl < 0:
                        return None
                    line = bytes(self.out_buf[: nl + 1])
                    del self.out_buf[: nl + 1]
                    return line.decode("ascii").strip()

            def close(self) -> None:
                with self.out_cond:
                    self.closed = True
                    self.out_cond.notify_all()

        return WiredStreamFakeSerial()

    def test_serial_backend_wired_autonomous_streaming_and_openocd_compat(self) -> None:
        fake = self._make_wired_stream_fake_serial()
        backend = near_dap.SerialDapBackend(
            "COM99",
            wireless=False,
            port_factory=lambda *_a, **_kw: fake,
        )
        try:
            self.assertTrue(backend.binary_mode)
            self.assertTrue(backend.supports_stream)
            self.assertEqual(fake.baud, near_dap.DEFAULT_WIRED_HIGH_BAUD)
            # Wired mode must not promote the board to SLE HOST role.
            self.assertNotIn("AT+E5ROLE=HOST", fake.role_commands)

            # 1. OpenOCD-style wired SWD exchange works before streaming.
            self.assertEqual(backend.exchange(bytes([0x02, 0x01])), bytes([0x02, 0x01]))
            dpidr_rsp = backend.exchange(bytes([0x05, 0x00, 0x01, 0x02]))
            self.assertEqual(struct.unpack_from("<I", dpidr_rsp, 3)[0], 0x6BA02477)
            self.assertEqual(backend.exchange(bytes([0x03])), bytes([0x03, 0x00]))

            # 2. Wired 32-var autonomous streaming uses BIN_CMD_STREAM_CTRL_WIRED and idempotent seq retry.
            vars32 = [near_dap.StreamVar(0x24000000 + 4 * i, 4) for i in range(32)]
            start_info = backend.stream_start(
                vars32,
                sample_rate_hz=4000,
                flags=near_dap.STREAM_FLAG_AUTO_ATTACH | near_dap.STREAM_FLAG_DELTA_TS,
                max_batch_bytes=1200,
            )
            self.assertFalse(fake.saw_sle_stream_cmd)
            self.assertEqual(len(fake.start_seqs), 2)
            self.assertEqual(fake.start_seqs[0], fake.start_seqs[1])
            self.assertEqual(start_info["record_bytes"], 130)
            self.assertEqual(start_info["samples_per_batch"], 9)

            # While streaming is active, DAP_Info remains responsive while SWD commands return ID_DAP_Invalid.
            self.assertEqual(backend.exchange(bytes([0x00, 0xFE])), bytes([0x00, 0x01, 0x06]))
            self.assertEqual(backend.exchange(bytes([0x05, 0x00, 0x01, 0x02])), bytes([0xFF]))

            b0 = backend.read_stream_batch(timeout_s=1.0)
            self.assertIsNotNone(b0)
            assert b0 is not None
            self.assertEqual((b0.frame_seq, b0.var_count, b0.sample_count, b0.is_final), (0, 32, 9, False))
            self.assertEqual(b0.samples[0][1][31], 31)

            stats = backend.stream_stop()
            self.assertEqual(stats["samples_captured"], 18)
            b1 = backend.read_stream_batch(timeout_s=1.0)
            self.assertIsNotNone(b1)
            assert b1 is not None
            self.assertTrue(b1.is_final)
            self.assertEqual(b1.samples[-1][1][31], (17 << 8) | 31)

            uart_stats = backend.stream_host_ctrl(near_dap.BIN_HOST_CTRL_GET_STATS)
            self.assertEqual((uart_stats["uart_tx_frames"], uart_stats["uart_tx_drops"]), (2, 0))

            # 3. OpenOCD-style wired SWD exchange immediately works again after stopping stream.
            self.assertEqual(backend.exchange(bytes([0x02, 0x01])), bytes([0x02, 0x01]))
            dpidr_after = backend.exchange(bytes([0x05, 0x00, 0x01, 0x02]))
            self.assertEqual(struct.unpack_from("<I", dpidr_after, 3)[0], 0x6BA02477)
            self.assertEqual(backend.exchange(bytes([0x03])), bytes([0x03, 0x00]))
        finally:
            backend.close()
        self.assertTrue(fake.exited_bin)

    def test_tcp_bridge_wired_streaming_and_openocd_coexistence(self) -> None:
        fake = self._make_wired_stream_fake_serial()
        fake.inject_start_crc_nack_once = False
        wired_backend = near_dap.SerialDapBackend(
            "COM99",
            wireless=False,
            port_factory=lambda *_a, **_kw: fake,
        )
        tcp_srv = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, wired_backend)
        threading.Thread(target=tcp_srv.serve_forever, daemon=True).start()

        def tcp_dap_exchange(sock: socket.socket, req: bytes) -> bytes:
            sock.sendall(struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(req), near_dap.TCP_REQ_TYPE, 0) + req)
            hdr = near_dap.recv_exact(sock, 8)
            assert hdr is not None
            sig, length, ptype, rsv = struct.unpack("<IHBB", hdr)
            self.assertEqual((sig, ptype, rsv), (near_dap.TCP_SIGNATURE, near_dap.TCP_RSP_TYPE, 0))
            rsp = near_dap.recv_exact(sock, length)
            assert rsp is not None
            return rsp

        try:
            # 1. OpenOCD TCP client gets PacketCount=1 and normal SWD sampling.
            with socket.create_connection(("127.0.0.1", tcp_srv.bound_port), timeout=2.0) as s:
                self.assertEqual(tcp_dap_exchange(s, bytes([0x00, 0xFE])), bytes([0x00, 0x01, 0x01]))
                self.assertEqual(tcp_dap_exchange(s, bytes([0x02, 0x01])), bytes([0x02, 0x01]))
                dpidr = tcp_dap_exchange(s, bytes([0x05, 0x00, 0x01, 0x02]))
                self.assertEqual(struct.unpack_from("<I", dpidr, 3)[0], 0x6BA02477)

            # 2. Dedicated high-speed streaming client connects over the exact same TCP port 4441.
            vars32 = [near_dap.StreamVar(0x24000000 + 4 * i, 4) for i in range(32)]
            tcp_client = near_dap.TcpDapBackend("127.0.0.1", port=tcp_srv.bound_port)
            try:
                self.assertEqual(tcp_client.get_serial_number(), "NEARDAP-WIRED01")
                info = tcp_client.stream_start(
                    vars32,
                    sample_rate_hz=4000,
                    flags=near_dap.STREAM_FLAG_AUTO_ATTACH | near_dap.STREAM_FLAG_DELTA_TS,
                )
                self.assertEqual(info["samples_per_batch"], 9)
                b0 = tcp_client.read_stream_batch(timeout_s=1.0)
                self.assertIsNotNone(b0)
                assert b0 is not None
                self.assertEqual((b0.frame_seq, b0.var_count, b0.sample_count), (0, 32, 9))
                self.assertEqual(b0.samples[0][1][31], 31)

                stats = tcp_client.stream_stop()
                self.assertEqual(stats["samples_captured"], 18)
                b1 = tcp_client.read_stream_batch(timeout_s=1.0)
                self.assertIsNotNone(b1)
                assert b1 is not None
                self.assertTrue(b1.is_final)
                self.assertEqual(b1.samples[-1][1][31], (17 << 8) | 31)
            finally:
                tcp_client.close()

            # 3. Abrupt disconnect mid-stream must automatically stop streaming and release SWD.
            stops_before = fake.stop_count
            with socket.create_connection(("127.0.0.1", tcp_srv.bound_port), timeout=2.0) as s:
                start_req = near_dap.encode_stream_start_req(
                    [near_dap.StreamVar(0x24000000, 4)],
                    sample_rate_hz=2000,
                    flags=near_dap.STREAM_FLAG_AUTO_ATTACH | near_dap.STREAM_FLAG_DELTA_TS,
                )
                s.sendall(
                    struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(start_req), near_dap.TCP_STREAM_CTRL_REQ_TYPE, 0)
                    + start_req
                )
                hdr = near_dap.recv_exact(s, 8)
                assert hdr is not None
                sig, length, ptype, _ = struct.unpack("<IHBB", hdr)
                self.assertEqual((sig, ptype), (near_dap.TCP_SIGNATURE, near_dap.TCP_STREAM_CTRL_RSP_TYPE))
                rsp = near_dap.recv_exact(s, length)
                assert rsp is not None
                self.assertEqual(rsp[1], near_dap.STREAM_STATUS_OK)
                # Drop connection without sending STREAM_STOP.

            # 4. OpenOCD TCP client reconnects immediately and gets clean DAP frames (zero stray stream frames).
            with socket.create_connection(("127.0.0.1", tcp_srv.bound_port), timeout=2.0) as s:
                self.assertEqual(tcp_dap_exchange(s, bytes([0x00, 0xFE])), bytes([0x00, 0x01, 0x01]))
                self.assertEqual(tcp_dap_exchange(s, bytes([0x02, 0x01])), bytes([0x02, 0x01]))
                dpidr2 = tcp_dap_exchange(s, bytes([0x05, 0x00, 0x01, 0x02]))
                self.assertEqual(struct.unpack_from("<I", dpidr2, 3)[0], 0x6BA02477)
            self.assertGreater(fake.stop_count, stops_before)
            self.assertFalse(fake.stream_active)
        finally:
            tcp_srv.stop()
            wired_backend.close()

    def test_tcp_bridge_legacy_at_unsupported_and_mock_usbip_coexistence(self) -> None:
        # 1. Legacy AT backend (supports_stream=False) rejects stream control cleanly without breaking OpenOCD.
        class LegacyWiredAtSerial:
            def __init__(self) -> None:
                self.baud = 115200
                self.lines: list[str] = []

            def set_baudrate(self, baud: int) -> None:
                self.baud = baud

            def flush_input(self) -> None:
                self.lines.clear()

            def read_some(self, _max_bytes: int = 2048) -> bytes:
                return b""

            def write(self, data: bytes) -> None:
                cmd = data.decode("ascii", errors="ignore").strip()
                if cmd == "AT+E5ROLE?":
                    self.lines.extend(["+E5ROLE:AUTO,TARGET,ADV,E2AA00112233,000000000000", "OK"])
                elif cmd.startswith("AT+E5BIN"):
                    self.lines.append("ERROR")
                elif cmd.startswith("AT+E5DAP="):
                    tag = cmd[9:13]
                    body = bytes.fromhex(cmd[13:])
                    if body == bytes([0x00, 0x04]):
                        self.lines.extend([f"+E5DAP:{tag}0006322E312E3200", "OK"])
                    elif body == bytes([0x03]):
                        self.lines.extend([f"+E5DAP:{tag}0300", "OK"])
                    else:
                        self.lines.extend([f"+E5DAP:{tag}{body[0]:02X}00", "OK"])

            def readline(self, _timeout_s: float) -> str | None:
                return self.lines.pop(0) if self.lines else None

            def close(self) -> None:
                pass

        legacy_backend = near_dap.SerialDapBackend(
            "COM99",
            wireless=False,
            high_baud=2_000_000,
            port_factory=lambda *_a, **_kw: LegacyWiredAtSerial(),
        )
        legacy_tcp = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, legacy_backend)
        threading.Thread(target=legacy_tcp.serve_forever, daemon=True).start()
        try:
            self.assertFalse(legacy_backend.supports_stream)
            with socket.create_connection(("127.0.0.1", legacy_tcp.bound_port), timeout=2.0) as s:
                start_req = near_dap.encode_stream_start_req([near_dap.StreamVar(0x20000000, 4)], sample_rate_hz=1000)
                s.sendall(
                    struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(start_req), near_dap.TCP_STREAM_CTRL_REQ_TYPE, 0)
                    + start_req
                )
                hdr = near_dap.recv_exact(s, 8)
                assert hdr is not None
                sig, length, ptype, _ = struct.unpack("<IHBB", hdr)
                self.assertEqual((sig, ptype, length), (near_dap.TCP_SIGNATURE, near_dap.TCP_STREAM_CTRL_RSP_TYPE, 32))
                rsp = near_dap.recv_exact(s, length)
                assert rsp is not None
                self.assertEqual(rsp[1], near_dap.STREAM_STATUS_PARAM_ERR)

                # OpenOCD TCP request still works right after on the same connection.
                req = bytes([0x00, 0x04])
                s.sendall(struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(req), near_dap.TCP_REQ_TYPE, 0) + req)
                hdr2 = near_dap.recv_exact(s, 8)
                assert hdr2 is not None
                sig2, length2, ptype2, _ = struct.unpack("<IHBB", hdr2)
                self.assertEqual((sig2, ptype2), (near_dap.TCP_SIGNATURE, near_dap.TCP_RSP_TYPE))
                self.assertEqual(near_dap.recv_exact(s, length2), b"\x00\x062.1.2\x00")
        finally:
            legacy_tcp.stop()
            legacy_backend.close()

        # 2. USB/IP enumeration can coexist with a TCP client's exclusive streaming session.
        mock_backend = near_dap.MockDapBackend("NEARDAP-MOCKSTREAM")
        desc = near_dap.VirtualCmsisDapDescriptors(
            protocol="v2",
            vid=near_dap.DEFAULT_VID,
            pid=near_dap.DEFAULT_PID,
            serial_number=mock_backend.get_serial_number(),
        )
        usbip_srv = near_dap.UsbipServer("127.0.0.1", 0, desc, mock_backend)
        tcp_srv = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, mock_backend)
        threading.Thread(target=usbip_srv.serve_forever, daemon=True).start()
        threading.Thread(target=tcp_srv.serve_forever, daemon=True).start()
        try:
            with socket.create_connection(("127.0.0.1", usbip_srv.bound_port), timeout=2.0) as usb:
                usb.sendall(struct.pack(">HHI32s", near_dap.USBIP_VERSION, near_dap.OP_REQ_IMPORT, 0, b"1-1"))
                self.assertIsNotNone(near_dap.recv_exact(usb, 8 + 312))

                st, _, _ = usbip_submit(usb, 1, near_dap.USBIP_DIR_OUT, 1, 2, out_data=b"\x00\x04")
                self.assertEqual(st, 0)
                self.assertEqual(usbip_submit(usb, 2, near_dap.USBIP_DIR_IN, 1, 512)[2], b"\x00\x062.1.2\x00")

                # Stream over TCP bridge while USB/IP remains attached.
                tcp_client = near_dap.TcpDapBackend("127.0.0.1", port=tcp_srv.bound_port)
                try:
                    info = tcp_client.stream_start(
                        [near_dap.StreamVar(0x20000000, 4), near_dap.StreamVar(0x20000004, 2)],
                        sample_rate_hz=2000,
                        flags=near_dap.STREAM_FLAG_AUTO_ATTACH | near_dap.STREAM_FLAG_DELTA_TS,
                    )
                    self.assertEqual(info["record_bytes"], 8)
                    batch = tcp_client.read_stream_batch(timeout_s=1.0)
                    self.assertIsNotNone(batch)
                    assert batch is not None
                    self.assertEqual(batch.var_count, 2)
                    self.assertGreater(batch.sample_count, 0)
                    usbip_submit(usb, 3, near_dap.USBIP_DIR_OUT, 1, 4, out_data=b"\x05\x00\x01\x02")
                    self.assertEqual(usbip_submit(usb, 4, near_dap.USBIP_DIR_IN, 1, 512)[2], b"\x05\x00\x07")
                    stats = tcp_client.stream_stop()
                    self.assertGreater(stats["samples_captured"], 0)
                finally:
                    tcp_client.close()

                deadline = time.monotonic() + 2
                while mock_backend._target_owner is not None and time.monotonic() < deadline:
                    time.sleep(0.005)
                st, _, _ = usbip_submit(usb, 5, near_dap.USBIP_DIR_OUT, 1, 4, out_data=b"\x05\x00\x01\x02")
                self.assertEqual(st, 0)
                st, _, dpidr2 = usbip_submit(usb, 6, near_dap.USBIP_DIR_IN, 1, 512)
                self.assertEqual(st, 0)
                self.assertEqual(struct.unpack_from("<I", dpidr2, 3)[0], 0x6BA02477)
        finally:
            usbip_srv.stop()
            tcp_srv.stop()
            mock_backend.close()

    def test_sle_mac_normalization_and_extended_status(self) -> None:
        self.assertIsNone(near_dap.normalize_sle_mac("any"))
        self.assertIsNone(near_dap.normalize_sle_mac("  ANY  "))
        self.assertEqual(near_dap.normalize_sle_mac("e2:82:6b:f1:71:4e"), "E2826BF1714E")
        self.assertEqual(near_dap.normalize_sle_mac("E2-82-6B-F1-71-4E"), "E2826BF1714E")
        self.assertEqual(near_dap.normalize_sle_mac("e2826bf1714e"), "E2826BF1714E")
        for bad in ("", "000000000000", "E30000000001", "FFFFFFFFFFFF", "E2826B", "E2ZZ00112233"):
            with self.assertRaises(ValueError):
                near_dap.normalize_sle_mac(bad)

        # Legacy 29-byte status with CONNECTING (state=6) still parses cleanly.
        legacy_raw = (
            struct.pack("<BBHIBBBBBHH", 2, 0x41, 512, 921600, 0, 1, 6, 0, 4, 0x0C, 0)
            + bytes.fromhex("E20000000001")
            + bytes.fromhex("E20000000002")
        )
        legacy_st = near_dap.parse_bin_status(legacy_raw)
        self.assertEqual(legacy_st["link_state"], "CONNECTING")
        self.assertIsNone(legacy_st["pinned_mac"])

        # Extended 35-byte status exposes pinned_mac when bit3 (peer_pinned) is set.
        ext_pinned_raw = (
            struct.pack("<BBHIBBBBBHH", 2, 0x4F, 512, 921600, 0, 1, 5, 2, 10, 0x0C, 1500)
            + bytes.fromhex("E20000000001")
            + bytes.fromhex("E20000000002")
            + bytes.fromhex("E20000000002")
        )
        ext_st = near_dap.parse_bin_status(ext_pinned_raw)
        self.assertTrue(ext_st["peer_pinned"])
        self.assertEqual(ext_st["pinned_mac"], "E20000000002")

        ext_unpinned_raw = (
            struct.pack("<BBHIBBBBBHH", 2, 0x47, 512, 921600, 0, 1, 5, 2, 10, 0x0C, 1500)
            + bytes.fromhex("E20000000001")
            + bytes.fromhex("E20000000002")
            + bytes.fromhex("E20000000002")
        )
        self.assertIsNone(near_dap.parse_bin_status(ext_unpinned_raw)["pinned_mac"])

    def test_serial_backend_peer_pinning_unpair_and_mismatch_rejection(self) -> None:
        class PeerBinFakeSerial:
            def __init__(self, connected_peer: str = "E2826BF1714E") -> None:
                self.baud = 921600
                self.in_bin = True
                self.rx_buf = bytearray()
                self.out_buf = bytearray()
                self.out_cond = threading.Condition()
                self.local_mac = "E2BB006329A6"
                self.connected_peer = connected_peer
                self.pinned_mac: str | None = None
                self.link_state = 6  # CONNECTING initially, transitions to READY on ping
                self.pings_after_pin = 0
                self.commands: list[tuple[int, bytes]] = []

            def _push_out(self, data: bytes) -> None:
                with self.out_cond:
                    self.out_buf.extend(data)
                    self.out_cond.notify_all()

            def _status_payload(self) -> bytes:
                ready = self.link_state == 5
                flags = 0xC1 | (0x06 if ready else 0x00) | (0x08 if self.pinned_mac else 0x00)
                peer_bytes = bytes.fromhex(self.connected_peer if ready else "000000000000")
                pin_bytes = bytes.fromhex(self.pinned_mac) if self.pinned_mac else bytes(6)
                return (
                    struct.pack(
                        "<BBHIBBBBBHH",
                        4,
                        flags,
                        512,
                        self.baud,
                        2,
                        1,
                        self.link_state,
                        2 if ready else 0,
                        10 if ready else 4,
                        0x0C,
                        1500 if ready else 0,
                    )
                    + bytes.fromhex(self.local_mac)
                    + peer_bytes
                    + pin_bytes
                    + struct.pack("<BBBBBbH", 0, 4, 0, 48, 0, -50, 0xC000) + bytes(15)
                )

            def set_baudrate(self, baud: int) -> None:
                self.baud = baud

            def flush_input(self) -> None:
                pass

            def cancel_io(self) -> None:
                with self.out_cond:
                    self.out_cond.notify_all()

            def write(self, data: bytes) -> None:
                self.rx_buf.extend(data)
                while True:
                    parsed = near_dap.pop_bin_frame(self.rx_buf)
                    if parsed is None:
                        break
                    msg_type, _flags, seq, payload = parsed
                    self.commands.append((msg_type, payload))
                    if msg_type == near_dap.BIN_CMD_NEW_SESSION:
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, payload))
                    elif msg_type == near_dap.BIN_CMD_PING:
                        self.pings_after_pin += 1
                        if self.pings_after_pin >= 2:
                            self.link_state = 5  # READY
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, self._status_payload()))
                    elif msg_type == near_dap.BIN_CMD_SET_MODE:
                        if payload[:1] == b"\x04":
                            self.link_state = 3  # SCAN
                            self.pings_after_pin = 0
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, self._status_payload()))
                    elif msg_type == near_dap.BIN_CMD_SET_PEER:
                        pinned = payload[0] != 0
                        self.pinned_mac = payload[2:8].hex().upper() if pinned else None
                        self.link_state = 6  # CONNECTING
                        self.pings_after_pin = 0
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, self._status_payload()))
                    elif msg_type == near_dap.BIN_CMD_EXIT_BIN:
                        self._push_out(near_dap.encode_bin_frame(msg_type, seq, b""))

            def read_some(self, max_bytes: int = 2048) -> bytes:
                with self.out_cond:
                    if not self.out_buf:
                        self.out_cond.wait(timeout=0.02)
                    if not self.out_buf:
                        return b""
                    chunk = bytes(self.out_buf[:max_bytes])
                    del self.out_buf[:max_bytes]
                    return chunk

            def readline(self, timeout_s: float = 0.2):
                return None

            def close(self) -> None:
                pass

        # 1. Binary mode --unpair + --peer + --peer-save + runtime set_peer("ANY")
        fake_ok = PeerBinFakeSerial(connected_peer="E2826BF1714E")
        backend = near_dap.SerialDapBackend(
            "COM99",
            wireless=True,
            high_baud=921600,
            link_wait_s=2.0,
            port_factory=lambda *a, **kw: fake_ok,
            peer="e2:82:6b:f1:71:4e",
            peer_save=True,
            unpair=True,
        )
        try:
            self.assertIn((near_dap.BIN_CMD_SET_MODE, b"\x04"), fake_ok.commands)
            self.assertIn(
                (near_dap.BIN_CMD_SET_PEER, b"\x01\x01" + bytes.fromhex("E2826BF1714E")),
                fake_ok.commands,
            )
            assert backend.last_status is not None
            self.assertEqual(backend.last_status["link_state"], "READY")
            self.assertEqual(backend.last_status["peer_mac"], "E2826BF1714E")
            self.assertEqual(backend.last_status["pinned_mac"], "E2826BF1714E")

            ok_any, st_any = backend.set_peer("ANY", persist=True)
            self.assertTrue(ok_any)
            assert st_any is not None
            self.assertFalse(st_any["peer_pinned"])
            self.assertIsNone(st_any["pinned_mac"])
            self.assertIn((near_dap.BIN_CMD_SET_PEER, b"\x00\x01"), fake_ok.commands)
        finally:
            backend.close()

        # 2. Pinning board to its own local MAC is rejected
        fake_self = PeerBinFakeSerial(connected_peer="E2826BF1714E")
        with self.assertRaises(ValueError):
            near_dap.SerialDapBackend(
                "COM99",
                wireless=True,
                high_baud=921600,
                link_wait_s=1.0,
                port_factory=lambda *a, **kw: fake_self,
                peer="E2BB006329A6",
            )

        # 3. Connecting to wrong target MAC while pinned raises OSError
        fake_wrong = PeerBinFakeSerial(connected_peer="E29999999999")
        with self.assertRaises(OSError):
            near_dap.SerialDapBackend(
                "COM99",
                wireless=True,
                high_baud=921600,
                link_wait_s=2.0,
                port_factory=lambda *a, **kw: fake_wrong,
                peer="E2826BF1714E",
            )

        # 4. Legacy AT mode supports --unpair, --peer/--peer-save, and target MAC verification
        class PeerAtFakeSerial:
            def __init__(self, connected_peer: str = "E266778899AA") -> None:
                self.lines: list[str] = []
                self.cmds: list[str] = []
                self.connected_peer = connected_peer

            def set_baudrate(self, _baud: int) -> None:
                pass

            def flush_input(self) -> None:
                self.lines.clear()

            def read_some(self, _max_bytes: int = 2048) -> bytes:
                return b""

            def write(self, data: bytes) -> None:
                cmd = data.decode("ascii", errors="ignore").strip()
                if not cmd:
                    return
                self.cmds.append(cmd)
                if cmd == "AT+E5STAT?":
                    self.lines.extend(
                        [
                            f"+E5STAT:SLE,E21122334455,0.4.0,dev,READY,{self.connected_peer},ANY,-42,OFF,0.0.0.0,0,0,NONE,FFFF,NONE",
                            "OK",
                        ]
                    )
                elif cmd == "AT+E5PEER=UNPAIR":
                    self.lines.extend(["+E5PEER:ANY", "OK"])
                elif cmd.startswith("AT+E5PEER="):
                    val = cmd.split("=", 1)[1].split(",", 1)[0]
                    self.lines.extend([f"+E5PEER:{val}", "OK"])

            def readline(self, timeout_s: float = 0.2):
                if self.lines:
                    return self.lines.pop(0)
                return None

            def close(self) -> None:
                pass

        fake_at = PeerAtFakeSerial(connected_peer="E266778899AA")
        at_backend = near_dap.SerialDapBackend(
            "COM99",
            wireless=True,
            high_baud=0,
            link_wait_s=1.0,
            port_factory=lambda *a, **kw: fake_at,
            peer="E266778899AA",
            peer_save=True,
            unpair=True,
        )
        try:
            self.assertIn("AT+E5PEER=UNPAIR", fake_at.cmds)
            self.assertIn("AT+E5PEER=E266778899AA,SAVE", fake_at.cmds)
        finally:
            at_backend.close()

        fake_at_wrong = PeerAtFakeSerial(connected_peer="E2AAAAAAAAAA")
        with self.assertRaises(OSError):
            near_dap.SerialDapBackend(
                "COM99",
                wireless=True,
                high_baud=0,
                link_wait_s=1.0,
                port_factory=lambda *a, **kw: fake_at_wrong,
                peer="E266778899AA",
            )

    def test_p0_bin_scan_identify_reboot_and_keepalive_codec(self) -> None:
        # 1. Verify STREAM_START keepalive_ms backward compatibility (0 == legacy zero reserved bytes)
        vars_spec = [near_dap.StreamVar(addr=0x20000100, size=4)]
        req_default = near_dap.encode_stream_start_req(vars_spec, 1000)
        self.assertEqual(len(req_default), 32)
        self.assertEqual(req_default[17:20], b"\x00\x00\x00")
        req_ka = near_dap.encode_stream_start_req(vars_spec, 1000, keepalive_ms=2500)
        self.assertEqual(req_ka[17], 0)
        self.assertEqual(struct.unpack_from("<H", req_ka, 18)[0], 2500)
        self.assertEqual(req_ka[:17], req_default[:17])
        self.assertEqual(req_ka[20:], req_default[20:])
        with self.assertRaises(ValueError):
            near_dap.encode_stream_start_req(vars_spec, 1000, keepalive_ms=70000)

        # 2. Verify parse_bin_scan_response codec
        entry_pinned = bytes.fromhex("E20000000011") + struct.pack("<bB", -42, 1) + bytes.fromhex("E20000000001") + struct.pack("<I", 120)
        entry_any = bytes.fromhex("E20000000022") + struct.pack("<bB", -68, 0) + b"\x00" * 6 + struct.pack("<I", 350)
        parsed = near_dap.parse_bin_scan_response(bytes([2, 1]) + entry_pinned + entry_any)
        self.assertTrue(parsed["active"])
        self.assertEqual(len(parsed["targets"]), 2)
        self.assertEqual(parsed["targets"][0]["mac"], "E20000000011")
        self.assertEqual(parsed["targets"][0]["rssi"], -42)
        self.assertTrue(parsed["targets"][0]["peer_pinned"])
        self.assertEqual(parsed["targets"][0]["pinned_mac"], "E20000000001")
        self.assertEqual(parsed["targets"][0]["age_ms"], 120)
        self.assertEqual(parsed["targets"][1]["mac"], "E20000000022")
        self.assertEqual(parsed["targets"][1]["rssi"], -68)
        self.assertFalse(parsed["targets"][1]["peer_pinned"])
        self.assertIsNone(parsed["targets"][1]["pinned_mac"])
        with self.assertRaises(ValueError):
            near_dap.parse_bin_scan_response(b"\x01")
        with self.assertRaises(ValueError):
            near_dap.parse_bin_scan_response(b"\x02\x01" + entry_pinned)

        # 3. Verify SerialDapBackend binary scan_targets / identify / reboot and BUSY handling
        class ControlBinFakeSerial:
            def __init__(self) -> None:
                self.in_buf = bytearray()
                self.out_buf = bytearray()
                self.lock = threading.Lock()
                self.ev = threading.Event()
                self.commands: list[tuple[int, bytes]] = []
                self.scan_busy = False
                self.rebooted = False

            def _status_payload(self) -> bytes:
                return (
                    struct.pack("<BBHIBBBBBHH", 2, 0xC7, 512, 921600, 0, 1, 5, 2, 10, 0x0C, 1500)
                    + bytes.fromhex("E20000000001")
                    + bytes.fromhex("E20000000011")
                    + b"\x00" * 6
                )

            def set_baudrate(self, _baud: int) -> None:
                pass

            def flush_input(self) -> None:
                with self.lock:
                    self.out_buf.clear()
                    self.ev.clear()

            def cancel_io(self) -> None:
                self.ev.set()

            def _reply(self, mtype: int, seq: int, payload: bytes = b"", status: int = near_dap.BIN_STATUS_OK) -> None:
                with self.lock:
                    self.out_buf.extend(near_dap.encode_bin_frame(mtype, seq, payload, flags=status))
                    self.ev.set()

            def write(self, data: bytes) -> None:
                self.in_buf.extend(data)
                while True:
                    frame = near_dap.pop_bin_frame(self.in_buf)
                    if frame is None:
                        return
                    mtype, _flags, seq, payload = frame
                    self.commands.append((mtype, payload))
                    if mtype == near_dap.BIN_CMD_PING:
                        self._reply(mtype, seq, self._status_payload())
                    elif mtype == near_dap.BIN_CMD_NEW_SESSION:
                        self._reply(mtype, seq, payload)
                    elif mtype == near_dap.BIN_CMD_SCAN:
                        active = len(payload) >= 1 and payload[0] == 1
                        if active and self.scan_busy:
                            self._reply(mtype, seq, b"", status=near_dap.BIN_STATUS_BUSY)
                        else:
                            rsp = bytes([2, 1 if active else 0]) + entry_pinned + entry_any
                            self._reply(mtype, seq, rsp)
                    elif mtype == near_dap.BIN_CMD_IDENTIFY:
                        self._reply(mtype, seq, b"")
                    elif mtype == near_dap.BIN_CMD_REBOOT:
                        self.rebooted = True
                        self._reply(mtype, seq, b"")
                    elif mtype == near_dap.BIN_CMD_EXIT_BIN:
                        self._reply(mtype, seq, b"")

            def read_some(self, max_bytes: int = 2048) -> bytes:
                self.ev.wait(timeout=0.02)
                with self.lock:
                    chunk = bytes(self.out_buf[:max_bytes])
                    del self.out_buf[:max_bytes]
                    if not self.out_buf:
                        self.ev.clear()
                    return chunk

            def readline(self, _timeout_s: float = 0.2):
                return None

            def close(self) -> None:
                self.ev.set()

        fake = ControlBinFakeSerial()
        backend = near_dap.SerialDapBackend(
            "COM99", wireless=True, high_baud=921600, link_wait_s=1.0, port_factory=lambda *_a, **_kw: fake
        )
        try:
            cached = backend.scan_targets(active=False)
            self.assertEqual([t["mac"] for t in cached], ["E20000000011", "E20000000022"])
            self.assertIn((near_dap.BIN_CMD_SCAN, b"\x00"), fake.commands)

            active_targets = backend.scan_targets(active=True, duration_ms=800)
            self.assertEqual(len(active_targets), 2)
            self.assertIn((near_dap.BIN_CMD_SCAN, struct.pack("<BH", 1, 800)), fake.commands)

            with self.assertRaises(ValueError):
                backend.scan_targets(active=True, duration_ms=50)

            fake.scan_busy = True
            with self.assertRaises(RuntimeError):
                backend.scan_targets(active=True, duration_ms=500)

            self.assertTrue(backend.identify(2500))
            self.assertIn((near_dap.BIN_CMD_IDENTIFY, struct.pack("<H", 2500)), fake.commands)
            with self.assertRaises(ValueError):
                backend.identify(20000)

            self.assertTrue(backend.reboot())
            self.assertTrue(fake.rebooted)
            self.assertIn((near_dap.BIN_CMD_REBOOT, b""), fake.commands)
        finally:
            backend.close()

    def test_p0_at_fallback_wake_retry_and_at_scan_identify(self) -> None:
        # Simulate a board left in high-speed binary mode: the first 115200 AT+E5ROLE? triggers
        # framing-error auto-fallback (no reply), and the automatic second retry succeeds.
        class WakingAtFakeSerial:
            def __init__(self) -> None:
                self.lines: list[str] = []
                self.cmds: list[str] = []
                self.role_queries = 0

            def set_baudrate(self, _baud: int) -> None:
                pass

            def flush_input(self) -> None:
                self.lines.clear()

            def read_some(self, _max_bytes: int = 2048) -> bytes:
                return b""

            def write(self, data: bytes) -> None:
                cmd = data.decode("ascii", errors="ignore").strip()
                if not cmd:
                    return
                self.cmds.append(cmd)
                if cmd == "AT+E5STAT?":
                    self.role_queries += 1
                    if self.role_queries >= 2:
                        self.lines.extend(
                            [
                                "+E5STAT:SLE,E20000000001,0.4.0,dev,READY,E20000000011,ANY,-40,OFF,0.0.0.0,0,0,NONE,FFFF,NONE",
                                "OK",
                            ]
                        )
                elif cmd == "AT+E5SCAN=600":
                    self.lines.extend(
                        [
                            "+E5SCAN:E20000000011,-45,E20000000001,80",
                            "+E5SCAN:E20000000022,-60,ANY,210",
                            "OK",
                        ]
                    )
                elif cmd == "AT+E5ID=1500":
                    self.lines.append("OK")

            def readline(self, _timeout_s: float = 0.2):
                return self.lines.pop(0) if self.lines else None

            def close(self) -> None:
                pass

        waking = WakingAtFakeSerial()
        backend = near_dap.SerialDapBackend(
            "COM99", wireless=True, high_baud=0, link_wait_s=1.0, port_factory=lambda *_a, **_kw: waking
        )
        try:
            self.assertEqual(backend.get_serial_number(), "NEARDAP-E20000000001")
            self.assertGreaterEqual(waking.role_queries, 2)
            targets = backend.scan_targets(active=True, duration_ms=600)
            self.assertEqual(len(targets), 2)
            self.assertEqual(targets[0]["pinned_mac"], "E20000000001")
            self.assertIsNone(targets[1]["pinned_mac"])
            self.assertTrue(backend.identify(1500))
            self.assertIn("AT+E5ID=1500", waking.cmds)
        finally:
            backend.close()

    def test_p0_wifi_udp_discovery_parser_and_loopback(self) -> None:
        parsed = near_dap.parse_wifi_discovery_reply(b"NEARDAP!1,E2BB006329A6,192.0.2.10,4441,-52,6,0\n")
        self.assertEqual(
            parsed,
            {
                "version": 1,
                "mac": "E2BB006329A6",
                "ipv4": "192.0.2.10",
                "port": 4441,
                "rssi": -52,
                "channel": 6,
                "busy": False,
            },
        )
        self.assertIsNone(near_dap.parse_wifi_discovery_reply(b"NEARDAP!2,E2BB006329A6,192.0.2.10,4441,-52,6,0\n"))
        self.assertIsNone(near_dap.parse_wifi_discovery_reply(b"NEARDAP!1,BADMAC,192.0.2.10,4441,-52,6,0\n"))
        self.assertIsNone(near_dap.parse_wifi_discovery_reply(b"NEARDAP!1,E2BB006329A6,999.0.0.1,4441,-52,6,0\n"))

        # Loopback UDP responder simulating a Wi-Fi DAP probe on ephemeral port
        responder = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        responder.bind(("127.0.0.1", 0))
        udp_port = responder.getsockname()[1]
        responder.settimeout(2.0)
        stop_ev = threading.Event()

        def _serve_udp() -> None:
            while not stop_ev.is_set():
                try:
                    data, addr = responder.recvfrom(64)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if data.startswith(b"NEARDAP?"):
                    responder.sendto(b"NEARDAP!1,E2AA11223344,192.0.2.42,4441,-48,11,1\n", addr)

        t = threading.Thread(target=_serve_udp, daemon=True)
        t.start()
        try:
            probes = near_dap.discover_wifi_probes(timeout_s=0.3, broadcast_addr="127.0.0.1", port=udp_port)
            self.assertEqual(len(probes), 1)
            self.assertEqual(probes[0]["mac"], "E2AA11223344")
            self.assertEqual(probes[0]["ipv4"], "192.0.2.42")
            self.assertEqual(probes[0]["rssi"], -48)
            self.assertEqual(probes[0]["channel"], 11)
            self.assertTrue(probes[0]["busy"])
        finally:
            stop_ev.set()
            responder.close()
            t.join(timeout=1.0)

    def test_p1_extended_status_execute_commands_and_stream_mem_op(self) -> None:
        # 1. Verify 43-byte BIN_CMD_PING status decoding (backward-compatible with 29B/35B)
        base35 = (
            struct.pack("<BBHIBBBBBHH", 2, 0xCF, 512, 921600, 0, 1, 5, 2, 10, 0x0C, 1500)
            + bytes.fromhex("E20000000001")
            + bytes.fromhex("E20000000002")
            + bytes.fromhex("E20000000002")
        )
        st35 = near_dap.parse_bin_status(base35)
        self.assertIsNone(st35["fw_version"])
        self.assertIsNone(st35["sle_rssi"])

        ext43 = base35 + struct.pack("<BBBBBbH", 0, 2, 0, 48, 2, -31, 0x003F)
        st43 = near_dap.parse_bin_status(ext43)
        self.assertEqual(st43["fw_version"], "0.2.0")
        self.assertEqual(st43["max_stream_vars"], 48)
        self.assertEqual(st43["swd_owner"], "SLE")
        self.assertEqual(st43["sle_rssi"], -31)
        self.assertEqual(st43["features"], 0x003F)
        self.assertIsNone(st43["wifi_state"])
        self.assertIsNone(st43["wifi_rssi"])
        self.assertIsNone(st43["git_sha"])

        ext53 = (
            base35
            + struct.pack("<BBBBBbH", 0, 2, 0, 48, 1, -26, 0x007F)
            + struct.pack("<Bb", 3, -44)
            + b"1b1e152\x00"
        )
        st53 = near_dap.parse_bin_status(ext53)
        self.assertEqual(st53["swd_owner"], "UART")
        self.assertEqual(st53["sle_rssi"], -26)
        self.assertEqual(st53["features"], 0x007F)
        self.assertEqual(st53["wifi_state"], "READY")
        self.assertEqual(st53["wifi_rssi"], -44)
        self.assertEqual(st53["git_sha"], "1b1e152")

        # 2. Verify dap_command_length for ID_DAP_ExecuteCommands (0x7F)
        sub1 = bytes([0x04, 0x00, 0xF4, 0x01, 0x64, 0x00])  # TransferConfigure (6B)
        sub2 = bytes([0x05, 0x00, 0x01, 0x02])  # Transfer read DPIDR (4B)
        sub3 = bytes([0x09, 0xE8, 0x03])  # Delay 1000us (3B)
        atomic_pkt = bytes([0x7F, 3]) + sub1 + sub2 + sub3 + b"\x00" * 40
        self.assertEqual(near_dap.dap_command_length(atomic_pkt), 2 + 6 + 4 + 3)

        # 3. Verify STREAM_SUBCMD_MEM_OP codec + alignment validation + RING_DROP + stats error fields
        req_w = near_dap.encode_stream_mem_op_req(0x20001004, op=near_dap.STREAM_MEM_OP_WRITE, size=4, value=0x12345678)
        self.assertEqual(len(req_w), 12)
        with self.assertRaises(ValueError):
            near_dap.encode_stream_mem_op_req(0x20001002, op=near_dap.STREAM_MEM_OP_WRITE, size=4, value=1)
        with self.assertRaises(ValueError):
            near_dap.encode_stream_mem_op_req(0x20001001, op=near_dap.STREAM_MEM_OP_READ, size=2)

        stats_raw = struct.pack(
            "<BBBBHBBIIIIIIIIIIQQ",
            near_dap.STREAM_SUBCMD_STATS,
            near_dap.STREAM_STATUS_OK,
            1,
            2,
            7,
            1,  # last_err_var_idx = 1
            4,  # last_err_ack = FAULT (4)
            100,
            0,
            5,
            5,
            0,
            2,
            20,
            40,
            25,
            0,
            1000,
            2000,
        )
        parsed_stats = near_dap.parse_stream_target_stats(stats_raw)
        self.assertEqual(parsed_stats["last_err_var_idx"], 1)
        self.assertEqual(parsed_stats["last_err_ack"], 4)

        batch_raw = (
            struct.pack(
                "<BBHIIQHBB",
                1,
                near_dap.STREAM_BATCH_FLAG_DELTA_TS | near_dap.STREAM_BATCH_FLAG_RING_DROP,
                7,
                1,
                0,
                100000,
                1,
                6,
                1,
            )
            + struct.pack("<HI", 0, 0xCAFEBABE)
        )
        batch = near_dap.parse_stream_batch(batch_raw, var_sizes=(4,))
        self.assertTrue(batch.had_ring_drop)
        self.assertFalse(batch.had_swd_error)

        # 4. Verify live inline stream_mem_write / stream_mem_read over Wi-Fi TCP bridge -> MockDapBackend
        mock = near_dap.MockDapBackend("NEARDAP-P1TEST", packet_size=512)
        bridge = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, mock)
        t_bridge = threading.Thread(target=bridge.serve_forever, daemon=True)
        t_bridge.start()
        wifi = near_dap.WifiTcpDapBackend("127.0.0.1", bridge.bound_port)
        try:
            # Before starting stream, inline mem op returns BUSY
            busy_rsp = wifi.stream_mem_read(0x20001000, size=4)
            self.assertEqual(busy_rsp["status"], near_dap.STREAM_STATUS_BUSY)

            wifi.stream_start(
                [near_dap.StreamVar(addr=0x20001000, size=4)],
                sample_rate_hz=200,
                flags=near_dap.STREAM_FLAG_AUTO_ATTACH | near_dap.STREAM_FLAG_DELTA_TS | near_dap.STREAM_FLAG_SKIP_SWD_ERR,
            )
            wr_rsp = wifi.stream_mem_write(0x20001004, 0xDEADBEEF, size=4)
            self.assertEqual(wr_rsp["status"], near_dap.STREAM_STATUS_OK)
            self.assertEqual(wr_rsp["ack"], 1)
            rd_rsp = wifi.stream_mem_read(0x20001004, size=4)
            self.assertEqual(rd_rsp["status"], near_dap.STREAM_STATUS_OK)
            self.assertEqual(rd_rsp["value"], 0xDEADBEEF)
            wifi.stream_stop()
        finally:
            wifi.close()
            bridge.stop()
            mock.close()

    def test_wired_new_session_flag_and_legacy_fallback(self) -> None:
        """Verify SerialDapBackend(wireless=False) passes BIN_SESSION_FLAG_WIRED when advertised
        and falls back cleanly to legacy 8-byte NEW_SESSION on PARAM_ERR."""
        for reject_9b in (False, True):
            seen_new_session_lens: list[int] = []
            seen_wired_flags: list[int] = []

            class WiredFlagFakeSerial:
                def __init__(self) -> None:
                    self.baud = 115200
                    self.bin_mode = False
                    self.rx_buf = bytearray()
                    self.tx_buf = bytearray()
                    self.at_lines: list[str] = []
                    self.adv_paused = False

                def set_baudrate(self, baud: int) -> None:
                    self.baud = baud

                def flush_input(self) -> None:
                    self.rx_buf.clear()
                    self.at_lines.clear()

                def _status_payload(self) -> bytes:
                    flags = 0xC1 | (0x00 if self.adv_paused else 0x10)
                    return (
                        struct.pack("<BBHIBBBBBHH", 2, flags, 512, self.baud, 0, 0, 1 if self.adv_paused else 2, 0, 4, 12, 0)
                        + bytes.fromhex("E21122334455")
                        + bytes(6)
                        + bytes(6)
                        + struct.pack("<BBBBBbH", 0, 2, 0, 48, 0, 0, 0x007F)
                        + struct.pack("<Bb", 0, 0)
                        + b"1b1e152\x00"
                    )

                def write(self, data: bytes) -> None:
                    if not self.bin_mode:
                        cmd = data.decode("ascii", errors="ignore").strip()
                        if cmd == "AT+E5ROLE?":
                            self.at_lines.extend(["+E5ROLE:AUTO,TARGET,ADV,E21122334455,000000000000", "OK"])
                        elif cmd.startswith("AT+E5BIN="):
                            self.bin_mode = True
                            self.at_lines.extend([f"+E5BIN:OK,{cmd.split('=', 1)[1]},512", "OK"])
                        return
                    self.tx_buf.extend(data)
                    while True:
                        frame = near_dap.pop_bin_frame(self.tx_buf)
                        if frame is None:
                            break
                        cmd_type, _flags, seq, payload = frame
                        if cmd_type == near_dap.BIN_CMD_PING:
                            self.rx_buf.extend(
                                near_dap.encode_bin_frame(
                                    cmd_type, seq, self._status_payload(), flags=near_dap.BIN_STATUS_OK
                                )
                            )
                        elif cmd_type == near_dap.BIN_CMD_NEW_SESSION:
                            seen_new_session_lens.append(len(payload))
                            if len(payload) == 9:
                                seen_wired_flags.append(payload[8])
                                if reject_9b:
                                    self.rx_buf.extend(
                                        near_dap.encode_bin_frame(
                                            cmd_type, seq, b"", flags=near_dap.BIN_STATUS_PARAM_ERR
                                        )
                                    )
                                    continue
                                if payload[8] & near_dap.BIN_SESSION_FLAG_WIRED:
                                    self.adv_paused = True
                            self.rx_buf.extend(
                                near_dap.encode_bin_frame(cmd_type, seq, payload[:8], flags=near_dap.BIN_STATUS_OK)
                            )
                        elif cmd_type == near_dap.BIN_CMD_EXIT_BIN:
                            self.adv_paused = False
                            self.bin_mode = False
                            self.rx_buf.extend(
                                near_dap.encode_bin_frame(cmd_type, seq, b"", flags=near_dap.BIN_STATUS_OK)
                            )

                def readline(self, _timeout_s: float) -> str | None:
                    return self.at_lines.pop(0) if self.at_lines else None

                def read_some(self, max_bytes: int = 2048) -> bytes:
                    if not self.rx_buf:
                        return b""
                    out = bytes(self.rx_buf[:max_bytes])
                    del self.rx_buf[:max_bytes]
                    return out

                def close(self) -> None:
                    pass

            fake = WiredFlagFakeSerial()
            backend = near_dap.SerialDapBackend(
                "COM99",
                wireless=False,
                high_baud=921600,
                port_factory=lambda *_a, **_kw: fake,
            )
            try:
                st = backend.query_status()
                assert st is not None
                self.assertEqual(st["git_sha"], "1b1e152")
                self.assertEqual(st["wifi_state"], "OFF")
                if reject_9b:
                    self.assertEqual(seen_new_session_lens, [9, 8])
                    self.assertTrue(st["advertising"])
                else:
                    self.assertEqual(seen_new_session_lens, [9])
                    self.assertEqual(seen_wired_flags, [near_dap.BIN_SESSION_FLAG_WIRED])
                    self.assertFalse(st["advertising"])
            finally:
                backend.close()
            self.assertFalse(fake.adv_paused)

    def test_p0_perf_default_2mbps_fallback_and_full_mss_stream(self) -> None:
        """Verify 2 Mbps default wireless baud with 921600 binary fallback, 1452 B MSS stream batch, and 100 kHz rate."""
        self.assertEqual(near_dap.DEFAULT_HIGH_BAUD, 2000000)
        self.assertEqual(near_dap.BIN_STREAM_MAX_PAYLOAD, 1452)

        # Full TCP MSS stream batch (24 B header + 238 * 6 B = 1452 B) + 100 kHz start request
        start_req = near_dap.encode_stream_start_req(
            [near_dap.StreamVar(0x20000000, 4)],
            sample_rate_hz=100_000,
            swd_clock_hz=12_000_000,
            flags=near_dap.STREAM_FLAG_DELTA_TS,
            max_batch_bytes=1452,
        )
        self.assertEqual(struct.unpack_from("<IIH", start_req, 4), (100_000, 12_000_000, 1452))
        hdr = struct.pack(
            "<BBHIIQHBB",
            near_dap.STREAM_PROTO_VERSION,
            near_dap.STREAM_BATCH_FLAG_DELTA_TS,
            7,
            1,
            0,
            1_000_000,
            238,
            6,
            1,
        )
        body = b"".join(struct.pack("<HI", 0 if i == 0 else 10, i) for i in range(238))
        batch_payload = hdr + body
        self.assertEqual(len(batch_payload), 1452)
        wire = bytearray(
            near_dap.encode_bin_frame(
                near_dap.BIN_CMD_STREAM_DATA, 1, batch_payload, max_payload=near_dap.BIN_STREAM_MAX_PAYLOAD
            )
        )
        parsed_frame = near_dap.pop_bin_frame(wire, max_payload=near_dap.BIN_STREAM_MAX_PAYLOAD)
        self.assertIsNotNone(parsed_frame)
        assert parsed_frame is not None
        batch = near_dap.parse_stream_batch(parsed_frame[3], (4,))
        self.assertEqual(batch.sample_count, 238)
        self.assertEqual(batch.samples[0], (1_000_000, (0,)))
        self.assertEqual(batch.samples[-1], (1_000_000 + 2370, (237,)))

        # Default wireless SerialDapBackend tries 2 Mbps first and falls back to 921600 binary if 2 Mbps fails.
        attempted_bauds: list[int] = []

        class Marginal2MbpsSerial:
            def __init__(self) -> None:
                self.baud = 115200
                self.bin_mode = False
                self.at_lines: list[str] = []
                self.rx_buf = bytearray()
                self.tx_buf = bytearray()

            def _status_payload(self) -> bytes:
                return (
                    struct.pack("<BBHIBBBBBHH", 2, 0xC7, 512, self.baud, 0, 1, 5, 2, 10, 0x0C, 1500)
                    + bytes.fromhex("E21122334455")
                    + bytes.fromhex("E266778899AA")
                    + b"\x00" * 6
                )

            def set_baudrate(self, baud: int) -> None:
                self.baud = baud
                self.at_lines.clear()
                self.rx_buf.clear()

            def flush_input(self) -> None:
                self.at_lines.clear()
                self.rx_buf.clear()

            def write(self, data: bytes) -> None:
                if not self.bin_mode:
                    cmd = data.decode("ascii", errors="ignore").strip()
                    if cmd == "AT+E5STAT?":
                        self.at_lines.extend(
                            [
                                "+E5STAT:SLE,E21122334455,0.4.0,dev,READY,E266778899AA,ANY,-42,OFF,0.0.0.0,0,0,NONE,FFFF,NONE",
                                "OK",
                            ]
                        )
                    elif cmd.startswith("AT+E5BIN="):
                        req_baud = int(cmd.split("=", 1)[1])
                        attempted_bauds.append(req_baud)
                        if req_baud > 921600:
                            self.at_lines.append("ERROR")
                        else:
                            self.bin_mode = True
                            self.at_lines.extend([f"+E5BIN:OK,{req_baud},512", "OK"])
                    return
                self.tx_buf.extend(data)
                while True:
                    frame = near_dap.pop_bin_frame(self.tx_buf)
                    if frame is None:
                        break
                    cmd_type, _flags, seq, payload = frame
                    if cmd_type == near_dap.BIN_CMD_PING:
                        self.rx_buf.extend(
                            near_dap.encode_bin_frame(cmd_type, seq, self._status_payload(), flags=near_dap.BIN_STATUS_OK)
                        )
                    elif cmd_type == near_dap.BIN_CMD_NEW_SESSION:
                        self.rx_buf.extend(
                            near_dap.encode_bin_frame(cmd_type, seq, payload[:8], flags=near_dap.BIN_STATUS_OK)
                        )
                    elif cmd_type == near_dap.BIN_CMD_EXIT_BIN:
                        self.bin_mode = False
                        self.rx_buf.extend(near_dap.encode_bin_frame(cmd_type, seq, b"", flags=near_dap.BIN_STATUS_OK))

            def readline(self, _timeout_s: float) -> str | None:
                return self.at_lines.pop(0) if self.at_lines else None

            def read_some(self, max_bytes: int = 2048) -> bytes:
                if not self.rx_buf:
                    return b""
                out = bytes(self.rx_buf[:max_bytes])
                del self.rx_buf[:max_bytes]
                return out

            def close(self) -> None:
                pass

        fake = Marginal2MbpsSerial()
        backend = near_dap.SerialDapBackend(
            "COM99", wireless=True, link_wait_s=1.0, port_factory=lambda *_a, **_kw: fake
        )
        try:
            self.assertEqual(backend.high_baud, 2000000)
            self.assertEqual(attempted_bauds, [2000000, 921600])
            self.assertTrue(backend.binary_mode)
            self.assertEqual(fake.baud, 921600)
        finally:
            backend.close()

    def test_legacy_opcode_is_never_sent_for_mode_or_unpair(self) -> None:
        self.assertEqual(near_dap.BIN_CMD_SET_MODE, 0x12)
        backend = object.__new__(near_dap.SerialDapBackend)
        backend._binary_mode = True
        backend._binary_version = 2
        backend._mode_select = False
        backend._bin_command_active = Mock()
        self.assertEqual(backend.set_mode("WIFI"), (False, None))
        self.assertEqual(backend.unpair(), (False, None))
        backend._bin_command_active.assert_not_called()

    def test_v4_batch_isolation_mask_is_required(self) -> None:
        flags = dap_constants.STREAM_BATCH_FLAG_FAULT_ISOLATED | dap_constants.STREAM_BATCH_FLAG_FAULT_MASK
        data = struct.pack("<BBHIIQHBBIII", 1, flags, 1, 1, 0, 0, 1, 12, 2, 1, 42, 0)
        with self.assertRaises(ValueError):
            near_dap.parse_stream_batch(data)
        batch = near_dap.parse_stream_batch(data + struct.pack("<QBB", 2, 1, 4))
        self.assertEqual((batch.faulted_var_mask, batch.last_err_var_idx, batch.last_err_ack), (2, 1, 4))
        # The first notification was dropped. A later delta-timestamp batch still carries the mask.
        flags = dap_constants.STREAM_BATCH_FLAG_FAULT_MASK | dap_constants.STREAM_BATCH_FLAG_DELTA_TS
        data = struct.pack("<BBHIIQHBBHII", 1, flags, 1, 2, 1, 5, 1, 10, 2, 0, 42, 0)
        batch = near_dap.parse_stream_batch(data + struct.pack("<QBB", 2, 1, 4))
        self.assertEqual((batch.faulted_var_mask, batch.last_err_var_idx), (2, 1))

    def test_v4_status_payload_and_at_stat_parser(self) -> None:
        raw = (
            struct.pack("<BBHIBBBBBHH", 4, 0xC7, 1024, 2000000, 3, 0x05, 5, 2, 10, 12, 1500)
            + bytes.fromhex("E21122334455")
            + bytes.fromhex("E266778899AA")
            + bytes.fromhex("E266778899AA")
            + struct.pack("<BBBBBbH", 0, 4, 0, 48, 3, -44, 0xC000)
            + struct.pack("<Bb", 3, -55)
            + b"abc1234\x00"
            + bytes([3, 192, 168, 1, 88])
        )
        self.assertEqual(len(raw), near_dap.BIN_STATUS_V4_PAYLOAD_SIZE)
        st = near_dap.parse_bin_status(raw)
        self.assertEqual(st["proto_ver"], 4)
        self.assertEqual(st["board_mode"], "WIFI")
        self.assertEqual(st["sle_link_side"], "INITIATOR")
        self.assertTrue(st["wifi_saved"])
        self.assertTrue(st["link_ready"])
        self.assertEqual(st["wifi_ip"], "192.168.1.88")
        stat = near_dap.parse_at_stat_line(
            "+E5STAT:WIFI,E21122334455,0.4.0,abc1234,OFF,NONE,ANY,0,READY,192.168.1.88,1,-55,WIFI,FFFF,4C61625F4150"
        )
        assert stat is not None
        self.assertEqual(stat["board_mode"], "WIFI")
        self.assertEqual(stat["local_mac"], "E21122334455")
        self.assertIsNone(stat["peer_mac"])
        self.assertIsNone(stat["pinned_mac"])
        self.assertEqual(stat["wifi_ip"], "192.168.1.88")
        self.assertTrue(stat["wifi_saved"])
        self.assertEqual(stat["wifi_ssid"], "Lab_AP")

    def test_binary_frame_1024_byte_limit(self) -> None:
        payload_1024 = bytes((i * 7) & 0xFF for i in range(1024))
        frame_1024 = near_dap.encode_bin_frame(near_dap.BIN_CMD_DAP_SLE, 0x0042, payload_1024)
        rx = bytearray(frame_1024)
        self.assertEqual(near_dap.pop_bin_frame(rx), (near_dap.BIN_CMD_DAP_SLE, 0, 0x0042, payload_1024))
        with self.assertRaises(ValueError):
            near_dap.encode_bin_frame(near_dap.BIN_CMD_DAP_SLE, 1, b"\x00" * 1025)

    def test_usbip_v2_limits_large_dap_packets_to_bulk_endpoint_size(self) -> None:
        backend = near_dap.MockDapBackend("NEARDAP-1024TEST", packet_size=1024, packet_count=6)
        desc = near_dap.VirtualCmsisDapDescriptors(
            protocol="v2",
            vid=near_dap.DEFAULT_VID,
            pid=near_dap.DEFAULT_PID,
            serial_number=backend.get_serial_number(),
            max_packet_size=backend.packet_size,
        )
        self.assertEqual(desc.max_packet_size, 512)
        usbip = near_dap.UsbipServer("127.0.0.1", 0, desc, backend)
        t_usbip = threading.Thread(target=usbip.serve_forever, daemon=True)
        t_usbip.start()
        try:
            with socket.create_connection(("127.0.0.1", usbip.bound_port), timeout=2.0) as s:
                s.sendall(struct.pack(">HHI32s", near_dap.USBIP_VERSION, near_dap.OP_REQ_IMPORT, 0, b"1-1"))
                self.assertIsNotNone(near_dap.recv_exact(s, 8 + 312))
                st, ln, _ = usbip_submit(s, 1, near_dap.USBIP_DIR_OUT, 1, 2, out_data=b"\x00\xff")
                self.assertEqual((st, ln), (0, 2))
                st, ln, rsp = usbip_submit(s, 2, near_dap.USBIP_DIR_IN, 1, 512)
                self.assertEqual((st, ln, rsp), (0, 4, struct.pack("<BBH", 0x00, 0x02, 512)))
        finally:
            usbip.stop()
            t_usbip.join(timeout=2.0)

    def test_v4_wired_restarts_dma_session_after_switching_to_sle(self) -> None:
        serial = near_dap.SerialDapBackend
        features = dap_constants.FW_FEAT_SLE_RX_DMA | dap_constants.FW_FEAT_MODE_SELECT
        target = dict(proto_ver=4, board_mode="WIRED", packet_size=1024, pipelined=True,
                      baudrate=2000000, features=features, local_mac="E21122334455")
        sessions = []

        def initial(command, payload, **_kwargs):
            self.assertEqual(command, BIN_CMD_NEW_SESSION)
            self.assertEqual(len(payload), 8)
            sessions.append(payload)
            return near_dap.BIN_STATUS_OK, payload

        def active(command, payload=b"", **_kwargs):
            if command == BIN_CMD_NEW_SESSION:
                self.assertEqual(payload[8], dap_constants.BIN_SESSION_FLAG_SLE_RX_DMA)
                sessions.append(payload)
                if len(sessions) == 2:
                    return near_dap.BIN_STATUS_BUSY, b""
                return near_dap.BIN_STATUS_OK, payload[:8]
            self.assertIn(command, (near_dap.BIN_CMD_SET_MODE, near_dap.BIN_CMD_PING))
            if command == near_dap.BIN_CMD_SET_MODE:
                self.assertEqual(payload, bytes([2]))
            mask = features
            if command == near_dap.BIN_CMD_PING:
                mask |= dap_constants.FW_FEAT_SLE_RX_DMA_ACTIVE
            status = (struct.pack("<BBHIBBBBBHH", 4, 0xC7, 1024, 2000000, 2, 1, 5, 2, 10, 12, 1500)
                      + bytes(18) + struct.pack("<BBBBBbH", 0, 4, 0, 48, 0, -50, mask) + bytes(15))
            return near_dap.BIN_STATUS_OK, status

        with ExitStack() as stack:
            stack.enter_context(patch.object(serial, "_probe_binary_init", return_value=target))
            stack.enter_context(patch.object(serial, "_bin_command_sync_init", side_effect=initial))
            stack.enter_context(patch.object(serial, "_bin_command_active", side_effect=active))
            stack.enter_context(patch.object(serial, "_start_tx_thread"))
            stack.enter_context(patch.object(serial, "_start_rx_thread"))
            sleep = stack.enter_context(patch("near_dap.backends.time.sleep"))
            backend = serial("COM99", wireless=True, high_baud=2000000, sle_interval=12, port_factory=Mock())
            try:
                self.assertEqual(len(sessions), 3)
                self.assertNotEqual(sessions[0], sessions[1][:8])
                self.assertEqual(sessions[1], sessions[2])
                sleep.assert_called_with(0.05)
                self.assertTrue(backend.last_status["features"] & dap_constants.FW_FEAT_SLE_RX_DMA_ACTIVE)
            finally:
                backend._binary_mode = False
                backend.close()

    def test_tcp_pipeline_negotiation_is_per_connection(self) -> None:
        backend = near_dap.MockDapBackend("NEARDAP-TCP", packet_size=1024, packet_count=6)
        backend.wireless = True
        ready = dict(host_ready=True, pipelined=True, baudrate=2000000, tx_phy="4M",
                     conn_interval=12, packet_size=1024, features=dap_constants.FW_FEAT_SLE_RX_DMA_ACTIVE)
        backend.last_status = dict(ready, host_ready=False, conn_interval=0)
        backend.query_status = Mock(return_value=ready)
        packet_counts = []
        bridge = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, backend, packet_count_trace=packet_counts)
        thread = threading.Thread(target=bridge.serve_forever, daemon=True)
        thread.start()

        def exchange(sock, data):
            sock.sendall(struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(data), 1, 0) + data)
            size = struct.unpack("<IHBB", near_dap.recv_exact(sock, 8))[1]
            return near_dap.recv_exact(sock, size)

        try:
            for ack, limit in ((b"DAPP\x01", 3), (b"", 1), (b"DAPP\x02", 1)):
                with socket.create_connection(("127.0.0.1", bridge.bound_port), timeout=2) as c:
                    self.assertEqual(exchange(c, b"\x00\xfeDAPP\x01"), b"\x00\x01\x01")
                    self.assertEqual(exchange(c, b"\x00\xff"), b"\x00\x02\x00\x04DAPP\x01")
                    exchange(c, b"\x00\x09")
                    exchange(c, b"\x00\xf0")
                    self.assertEqual(exchange(c, b"\x00\xfe" + ack), bytes((0, 1, limit)))
                    self.assertEqual(exchange(c, b"\x00\xfeDAPP\x01"), bytes((0, 1, limit)))
                    exchange(c, b"\x00\xff")
            self.assertEqual(backend.query_status.call_count, 3)
            self.assertEqual(packet_counts, [1, 3, 3, 1, 1, 1, 1, 1, 1])
            backend.last_status = ready
            stale = [None, TimeoutError(), dict(ready, features=0), dict(ready, tx_phy="1M"),
                     dict(ready, conn_interval=32)]
            backend.query_status.side_effect = stale
            for _ in stale:
                with socket.create_connection(("127.0.0.1", bridge.bound_port), timeout=2) as c:
                    self.assertEqual(exchange(c, b"\x00\xff"), b"\x00\x02\x00\x04")
                    self.assertEqual(exchange(c, b"\x00\xfeDAPP\x01"), b"\x00\x01\x01")
            self.assertEqual(backend.query_status.call_count, 3 + len(stale))
        finally:
            bridge.stop()
            thread.join(timeout=2)

    def test_tcp_bridge_1024_byte_blocks_and_pipeline_cap(self) -> None:
        backend = near_dap.MockDapBackend("NEARDAP-1024TEST", packet_size=1024, packet_count=6)

        def send_tcp(sock: socket.socket, payload: bytes) -> None:
            sock.sendall(struct.pack("<IHBB", near_dap.TCP_SIGNATURE, len(payload), near_dap.TCP_REQ_TYPE, 0) + payload)

        def recv_tcp(sock: socket.socket) -> bytes:
            hdr = near_dap.recv_exact(sock, 8)
            self.assertIsNotNone(hdr)
            sig, length, ptype, _rsv = struct.unpack("<IHBB", hdr)
            self.assertEqual((sig, ptype), (near_dap.TCP_SIGNATURE, near_dap.TCP_RSP_TYPE))
            body = near_dap.recv_exact(sock, length)
            self.assertIsNotNone(body)
            return body

        for cap, expected_count in ((1, 1), (3, 3), (6, 6), (7, 6)):
            bridge = near_dap.OpenOcdTcpBridge("127.0.0.1", 0, backend, max_packet_count=cap)
            t_tcp = threading.Thread(target=bridge.serve_forever, daemon=True)
            t_tcp.start()
            try:
                with socket.create_connection(("127.0.0.1", bridge.bound_port), timeout=2.0) as c:
                    # DAP_Info(PacketSize) returns full 1024 B over TCP
                    send_tcp(c, b"\x00\xff")
                    self.assertEqual(recv_tcp(c), struct.pack("<BBH", 0x00, 0x02, 1024))
                    # DAP_Info(PacketCount) respects max_packet_count cap
                    send_tcp(c, b"\x00\xfe")
                    self.assertEqual(recv_tcp(c), bytes([0x00, 0x01, expected_count]))
                    # 254-word write (5 + 254*4 = 1021 B) and 255-word read (4 + 255*4 = 1024 B)
                    write_req = struct.pack("<BBHB", 0x06, 0x00, 254, 0x00) + (b"\x12\x34\x56\x78" * 254)
                    send_tcp(c, write_req)
                    self.assertEqual(recv_tcp(c), struct.pack("<BHB", 0x06, 254, 0x01))
                    # Pipeline 6 back-to-back 1024 B reads before draining responses
                    read_req = struct.pack("<BBHB", 0x06, 0x00, 255, 0x02)
                    for _ in range(6):
                        send_tcp(c, read_req)
                    for _ in range(6):
                        rsp = recv_tcp(c)
                        self.assertEqual(len(rsp), 1024)
                        self.assertEqual(rsp[:4], struct.pack("<BHB", 0x06, 255, 0x01))
            finally:
                bridge.stop()
                t_tcp.join(timeout=2.0)

    def test_stream_ctrl_exchange_timeout_crc_err_seq_recovery(self) -> None:
        # P1.3: after a timeout, if Host expired the old seq and NACKs with CRC_ERR,
        # strictly side-effect-free STATS and safe-address (<0x40000000) aligned READ ops
        # allocate a fresh seq, while STOP reconciles via STATS + SID before any fresh-seq retry,
        # and START / WRITE / EXPECT / peripheral / unaligned reads never blindly re-sequence.
        def make_stub() -> near_dap.SerialDapBackend:
            b = object.__new__(near_dap.SerialDapBackend)
            b._binary_mode = True
            b.wireless = True
            b._next_seq = 10
            b._pending_lock = threading.Lock()
            b._stream_ctrl_lock = threading.Lock()
            b._packet_size = 512
            b._stream_active = True
            b._active_stream_sid = 7
            b._stream_stop_pending_verify = False
            b.last_stream_stop_reconciled = False
            return b

        # 1) Classification matrix matches C firmware e528h_bin_sle_cmd_is_idempotent()
        cls = near_dap.SerialDapBackend
        self.assertTrue(cls._is_idempotent_stream_ctrl(bytes([near_dap.STREAM_SUBCMD_STATS])))
        self.assertFalse(cls._is_idempotent_stream_ctrl(bytes([near_dap.STREAM_SUBCMD_STOP])))
        self.assertFalse(cls._is_idempotent_stream_ctrl(bytes([near_dap.STREAM_SUBCMD_START, 0])))
        self.assertTrue(
            cls._is_idempotent_stream_ctrl(
                near_dap.encode_stream_mem_op_req(0x20000000, op=near_dap.STREAM_MEM_OP_READ, size=4)
            )
        )
        self.assertTrue(
            cls._is_idempotent_stream_ctrl(
                near_dap.encode_stream_mem_op_req(0x08000000, op=near_dap.STREAM_MEM_OP_READ, size=4)
            )
        )
        # Peripheral / MMIO (>= 0x40000000), unaligned, short payload, WRITE, and EXPECT are rejected
        self.assertFalse(
            cls._is_idempotent_stream_ctrl(
                near_dap.encode_stream_mem_op_req(0x40000000, op=near_dap.STREAM_MEM_OP_READ, size=4)
            )
        )
        self.assertFalse(
            cls._is_idempotent_stream_ctrl(
                near_dap.encode_stream_mem_op_req(0x40010000, op=near_dap.STREAM_MEM_OP_READ, size=4)
            )
        )
        self.assertFalse(
            cls._is_idempotent_stream_ctrl(
                near_dap.encode_stream_mem_op_req(0x20000000, op=near_dap.STREAM_MEM_OP_WRITE, size=4)
            )
        )
        self.assertFalse(cls._is_idempotent_stream_ctrl(bytes([near_dap.STREAM_SUBCMD_MEM_OP, near_dap.STREAM_MEM_OP_READ])))
        unaligned_read = struct.pack("<BBBBII", near_dap.STREAM_SUBCMD_MEM_OP, near_dap.STREAM_MEM_OP_READ, 4, 0, 0x20000002, 0)
        self.assertFalse(cls._is_idempotent_stream_ctrl(unaligned_read))
        batch_ok = struct.pack("<BBBB", dap_constants.STREAM_SUBCMD_MEM_OP_BATCH, 1, 0, 0) + struct.pack(
            "<BBII", near_dap.STREAM_MEM_OP_READ, 4, 0x20000000, 0
        )
        batch_expect = struct.pack("<BBBB", dap_constants.STREAM_SUBCMD_MEM_OP_BATCH, 1, 0, 0) + struct.pack(
            "<BBII", 2, 4, 0x20000000, 0x1234
        )
        batch_periph = struct.pack("<BBBB", dap_constants.STREAM_SUBCMD_MEM_OP_BATCH, 1, 0, 0) + struct.pack(
            "<BBII", near_dap.STREAM_MEM_OP_READ, 4, 0x40011000, 0
        )
        self.assertTrue(cls._is_idempotent_stream_ctrl(batch_ok))
        self.assertFalse(cls._is_idempotent_stream_ctrl(batch_expect))
        self.assertFalse(cls._is_idempotent_stream_ctrl(batch_periph))

        # 2) STATS re-sequences after timeout + CRC_ERR
        b_stats = make_stub()
        seen_stats_seqs: list[int] = []

        def fake_stats_cmd(_cmd: int, payload: bytes, timeout_s: float = 1.5, seq: int = 0):
            seen_stats_seqs.append(seq)
            if len(seen_stats_seqs) == 1:
                return None  # Timed out waiting for SLE reply
            if len(seen_stats_seqs) == 2:
                return (near_dap.BIN_STATUS_CRC_ERR, b"")  # Host expired old seq
            return (near_dap.BIN_STATUS_OK, bytes([payload[0], near_dap.STREAM_STATUS_OK]))

        b_stats._bin_command_active = fake_stats_cmd
        rsp = b_stats._stream_ctrl_exchange(bytes([near_dap.STREAM_SUBCMD_STATS]), retries=3)
        self.assertEqual(rsp, bytes([near_dap.STREAM_SUBCMD_STATS, near_dap.STREAM_STATUS_OK]))
        self.assertEqual(seen_stats_seqs, [10, 10, 11])

        # 3) Normal CRC_ERR without prior timeout keeps the same seq (even for STOP)
        b_crc = make_stub()
        seen_crc_seqs: list[int] = []

        def fake_crc_cmd(_cmd: int, payload: bytes, timeout_s: float = 1.5, seq: int = 0):
            seen_crc_seqs.append(seq)
            if len(seen_crc_seqs) == 1:
                return (near_dap.BIN_STATUS_CRC_ERR, b"")
            return (near_dap.BIN_STATUS_OK, bytes([payload[0], near_dap.STREAM_STATUS_OK]))

        b_crc._bin_command_active = fake_crc_cmd
        rsp = b_crc._stream_ctrl_exchange(bytes([near_dap.STREAM_SUBCMD_STOP]), retries=3)
        self.assertEqual(rsp, bytes([near_dap.STREAM_SUBCMD_STOP, near_dap.STREAM_STATUS_OK]))
        self.assertEqual(seen_crc_seqs, [10, 10])

        # 4) stream_stop() reconciles via STATS after timeout+CRC_ERR:
        # 4a) Target already stopped (running=0, same SID) -> no blind fresh-seq STOP issued
        b_rec_done = make_stub()
        rec_done_log: list[tuple[int, int]] = []

        def fake_rec_done(_cmd: int, payload: bytes, timeout_s: float = 1.5, seq: int = 0):
            rec_done_log.append((payload[0], seq))
            if payload[0] == near_dap.STREAM_SUBCMD_STOP:
                return None if len(rec_done_log) == 1 else (near_dap.BIN_STATUS_CRC_ERR, b"")
            return (near_dap.BIN_STATUS_OK, struct.pack("<BBBBH58x", near_dap.STREAM_SUBCMD_STATS, 0, 0, 1, 7))

        b_rec_done._bin_command_active = fake_rec_done
        st_done = b_rec_done.stream_stop()
        self.assertFalse(st_done["running"])
        self.assertTrue(st_done.get("reconciled_via_stats"))
        self.assertFalse(b_rec_done._stream_active)
        self.assertEqual(rec_done_log, [(near_dap.STREAM_SUBCMD_STOP, 10), (near_dap.STREAM_SUBCMD_STOP, 10), (near_dap.STREAM_SUBCMD_STATS, 11)])

        # 4b) Target still running same SID -> STATS verifies SID, then issues 1 bounded fresh-seq STOP
        b_rec_run = make_stub()
        rec_run_log: list[tuple[int, int]] = []

        def fake_rec_run(_cmd: int, payload: bytes, timeout_s: float = 1.5, seq: int = 0):
            rec_run_log.append((payload[0], seq))
            if payload[0] == near_dap.STREAM_SUBCMD_STOP and seq == 10:
                return None if len(rec_run_log) == 1 else (near_dap.BIN_STATUS_CRC_ERR, b"")
            if payload[0] == near_dap.STREAM_SUBCMD_STATS:
                return (near_dap.BIN_STATUS_OK, struct.pack("<BBBBH58x", near_dap.STREAM_SUBCMD_STATS, 0, 1, 1, 7))
            return (near_dap.BIN_STATUS_OK, struct.pack("<BBBBH58x", near_dap.STREAM_SUBCMD_STOP, 0, 0, 1, 7))

        b_rec_run._bin_command_active = fake_rec_run
        st_run = b_rec_run.stream_stop()
        self.assertEqual(st_run["subcmd"], near_dap.STREAM_SUBCMD_STOP)
        self.assertFalse(st_run["running"])
        self.assertFalse(b_rec_run._stream_active)
        self.assertEqual(
            rec_run_log,
            [
                (near_dap.STREAM_SUBCMD_STOP, 10),
                (near_dap.STREAM_SUBCMD_STOP, 10),
                (near_dap.STREAM_SUBCMD_STATS, 11),
                (near_dap.STREAM_SUBCMD_STOP, 12),
            ],
        )

        # 4c) Target running a DIFFERENT SID -> never issues blind STOP, keeps _stream_active=True
        b_rec_other = make_stub()
        rec_other_log: list[tuple[int, int]] = []

        def fake_rec_other(_cmd: int, payload: bytes, timeout_s: float = 1.5, seq: int = 0):
            rec_other_log.append((payload[0], seq))
            if payload[0] == near_dap.STREAM_SUBCMD_STOP:
                return None if len(rec_other_log) == 1 else (near_dap.BIN_STATUS_CRC_ERR, b"")
            return (near_dap.BIN_STATUS_OK, struct.pack("<BBBBH58x", near_dap.STREAM_SUBCMD_STATS, 0, 1, 1, 99))

        b_rec_other._bin_command_active = fake_rec_other
        with self.assertRaises(TimeoutError):
            b_rec_other.stream_stop()
        self.assertTrue(b_rec_other._stream_active)
        self.assertTrue(b_rec_other._stream_stop_pending_verify)
        self.assertEqual(
            rec_other_log,
            [(near_dap.STREAM_SUBCMD_STOP, 10), (near_dap.STREAM_SUBCMD_STOP, 10), (near_dap.STREAM_SUBCMD_STATS, 11)],
        )

        # 5) Non-idempotent START must NOT allocate a new seq after timeout+CRC_ERR
        b_start = make_stub()
        seen_start_seqs: list[int] = []

        def fake_start_cmd(_cmd: int, _payload: bytes, timeout_s: float = 1.5, seq: int = 0):
            seen_start_seqs.append(seq)
            return None if len(seen_start_seqs) == 1 else (near_dap.BIN_STATUS_CRC_ERR, b"")

        b_start._bin_command_active = fake_start_cmd
        with self.assertRaises(TimeoutError):
            b_start._stream_ctrl_exchange(bytes([near_dap.STREAM_SUBCMD_START, 0]), retries=3)
        self.assertEqual(seen_start_seqs, [10, 10, 10])

        # 6) Safe-address read-only MEM_OP gets an extra resync shot even when CRC_ERR lands on the final retry.
        b_mem = make_stub()
        seen_mem_seqs: list[int] = []
        mem_read_req = near_dap.encode_stream_mem_op_req(0x20000000, op=near_dap.STREAM_MEM_OP_READ, size=4)

        def fake_mem_cmd(_cmd: int, payload: bytes, timeout_s: float = 1.5, seq: int = 0):
            seen_mem_seqs.append(seq)
            if len(seen_mem_seqs) <= 2:
                return None
            if len(seen_mem_seqs) == 3:
                return (near_dap.BIN_STATUS_CRC_ERR, b"")
            return (near_dap.BIN_STATUS_OK, bytes([payload[0], near_dap.STREAM_STATUS_OK]))

        b_mem._bin_command_active = fake_mem_cmd
        rsp = b_mem._stream_ctrl_exchange(mem_read_req, retries=3)
        self.assertEqual(rsp, bytes([near_dap.STREAM_SUBCMD_MEM_OP, near_dap.STREAM_STATUS_OK]))
        self.assertEqual(seen_mem_seqs, [10, 10, 10, 11])

        # 7) Peripheral-address MEM_OP read must NOT allocate a fresh seq after timeout+CRC_ERR
        b_periph = make_stub()
        seen_periph_seqs: list[int] = []
        periph_req = near_dap.encode_stream_mem_op_req(0x40010000, op=near_dap.STREAM_MEM_OP_READ, size=4)

        def fake_periph_cmd(_cmd: int, _payload: bytes, timeout_s: float = 1.5, seq: int = 0):
            seen_periph_seqs.append(seq)
            return None if len(seen_periph_seqs) == 1 else (near_dap.BIN_STATUS_CRC_ERR, b"")

        b_periph._bin_command_active = fake_periph_cmd
        with self.assertRaises(TimeoutError):
            b_periph._stream_ctrl_exchange(periph_req, retries=3)
        self.assertEqual(seen_periph_seqs, [10, 10, 10])

        # 8) Synthesized DAP_Disconnect (03 00) on link failure is NEVER marked confirmed
        b_disc = make_stub()
        b_disc._resolve_stop = threading.Event()
        b_disc._retry_tail = None
        b_disc._pending = {}
        b_disc._submit_lock = threading.Lock()
        b_disc.verbose = False
        b_disc.last_disconnect_confirmed = None
        b_disc.last_disconnect_synthetic = False
        op_fail = near_dap.backends._BinaryPipelinedOp(near_dap.BIN_CMD_DAP_SLE, 20, bytes([0x03]))
        op_fail.deliver(near_dap.BIN_STATUS_SLE_LINK, b"")
        self.assertEqual(b_disc._await_binary_op(op_fail), bytes([0x03, 0x00]))
        self.assertTrue(b_disc.last_disconnect_synthetic)
        self.assertFalse(b_disc.last_disconnect_confirmed)
        op_ok = near_dap.backends._BinaryPipelinedOp(near_dap.BIN_CMD_DAP_SLE, 21, bytes([0x03]))
        op_ok.deliver(near_dap.BIN_STATUS_OK, bytes([0x03, 0x00]))
        self.assertEqual(b_disc._await_binary_op(op_ok), bytes([0x03, 0x00]))
        self.assertFalse(b_disc.last_disconnect_synthetic)
        self.assertTrue(b_disc.last_disconnect_confirmed)

        # 9) Weak-signal RSSI (< -75 dBm) gates off SLE TCP pipelining.
        from near_dap.tcp_bridge import sle_pipeline_limit

        weak_backend = near_dap.MockDapBackend("NEARDAP-WEAK", packet_size=1024, packet_count=6)
        weak_backend.wireless = True
        weak_backend.query_status = Mock(return_value=dict(
            host_ready=True, pipelined=True, baudrate=2000000, tx_phy="4M",
            conn_interval=12, packet_size=1024, features=dap_constants.FW_FEAT_SLE_RX_DMA_ACTIVE, sle_rssi=-90,
        ))
        self.assertEqual(sle_pipeline_limit(weak_backend), 1)
        weak_backend.query_status = Mock(return_value=dict(
            host_ready=True, pipelined=True, baudrate=2000000, tx_phy="4M",
            conn_interval=12, packet_size=1024, features=dap_constants.FW_FEAT_SLE_RX_DMA_ACTIVE, sle_rssi=-60,
        ))
        self.assertEqual(sle_pipeline_limit(weak_backend), 3)

    def test_p1_normal_paths_30_rounds_and_exit_ack(self) -> None:
        # P1.1/P1.3 acceptance: 30 rounds across normal STOP->EXIT, KEEP_CONNECTED->Disconnect,
        # synthetic stream, duplicate STOP, and immediate re-START with zero timeouts and clean EXIT_BIN ack.
        var = near_dap.StreamVar(0x20000000, 4)

        class LoopDevice:
            def __init__(self) -> None:
                self.running = False
                self.sid = 0
                self.exit_timeouts: list[float] = []

            def handle(self, cmd: int, payload: bytes, timeout_s: float = 1.5, seq: int = 0):
                if cmd == near_dap.BIN_CMD_EXIT_BIN:
                    self.exit_timeouts.append(timeout_s)
                    return (near_dap.BIN_STATUS_OK, b"")
                if cmd == near_dap.BIN_CMD_STREAM_CTRL_SLE:
                    sub = payload[0]
                    if sub == near_dap.STREAM_SUBCMD_START:
                        self.running = True
                        self.sid = (self.sid + 1) & 0xFFFF or 1
                        rsp = struct.pack(
                            "<BBBBHHHHIIIII",
                            sub, 0, 2, 1, 10, 50, self.sid, 0,
                            0x6BA02477, 40_000_000, 40_000, 1_000_000, 0x23000052,
                        )
                        return (near_dap.BIN_STATUS_OK, rsp)
                    if sub == near_dap.STREAM_SUBCMD_STOP:
                        self.running = False
                        rsp = struct.pack("<BBBBH58x", sub, 0, 0, 1, self.sid)
                        return (near_dap.BIN_STATUS_OK, rsp)
                    if sub == near_dap.STREAM_SUBCMD_STATS:
                        rsp = struct.pack("<BBBBH58x", sub, 0, 1 if self.running else 0, 1, self.sid)
                        return (near_dap.BIN_STATUS_OK, rsp)
                return (near_dap.BIN_STATUS_OK, bytes([payload[0], 0]))

        dev = LoopDevice()
        for idx in range(30):
            b = object.__new__(near_dap.SerialDapBackend)
            b._binary_mode = True
            b.wireless = True
            b._next_seq = 1
            b._pending_lock = threading.Lock()
            b._pending = {}
            b._submit_lock = threading.Lock()
            b._retry_window = threading.Condition(b._submit_lock)
            b._retry_tail = None
            b._resolve_stop = threading.Event()
            b._resolve_q = queue.Queue()
            b._resolve_thread = None
            b._tx_thread = None
            b._rx_thread = None
            b._tx_stop = threading.Event()
            b._tx_cond = threading.Condition()
            b._tx_queue = collections.deque()
            b._rx_stop = threading.Event()
            b._serial = Mock()
            b._stream_cond = threading.Condition()
            b._stream_queue = collections.deque()
            b._stream_ctrl_lock = threading.Lock()
            b._packet_size = 512
            b._stream_active = False
            b._active_stream_sid = None
            b._stream_stop_pending_verify = False
            b.last_stream_stop_reconciled = False
            b.last_exit_ack = None
            b.last_exit_status = None
            b._bin_command_active = dev.handle

            flags = dap_constants.STREAM_FLAG_SYNTHETIC if (idx % 3 == 0) else (
                dap_constants.STREAM_FLAG_KEEP_CONNECTED if (idx % 3 == 1) else dap_constants.STREAM_FLAG_AUTO_ATTACH
            )
            st1 = b.stream_start([var], 1000, flags=flags)
            self.assertEqual(st1["status"], near_dap.STREAM_STATUS_OK)
            stop1 = b.stream_stop()
            self.assertFalse(stop1["running"])
            self.assertEqual(stop1["session_id"], st1["session_id"])
            # Duplicate STOP and immediate re-START both stay clean
            stop_dup = b.stream_stop()
            self.assertFalse(stop_dup["running"])
            st2 = b.stream_start([var], 1000, flags=flags)
            self.assertNotEqual(st2["session_id"], st1["session_id"])
            stop2 = b.stream_stop()
            self.assertFalse(stop2["running"])
            self.assertFalse(b._stream_active)
            b.close()
            self.assertTrue(b.last_exit_ack)
            self.assertEqual(b.last_exit_status, near_dap.BIN_STATUS_OK)
        self.assertEqual(len(dev.exit_timeouts), 30)
        self.assertTrue(all(t >= 0.70 for t in dev.exit_timeouts))


if __name__ == "__main__":
    unittest.main(verbosity=2)
