#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Automated protocol, security, and concurrency tests for Near-DAP host tooling."""

from __future__ import annotations

import ctypes
import os
import pathlib
import socket
import struct
import sys
import threading
import unittest

_HOST_DIR = str(pathlib.Path(__file__).resolve().parent.parent / "host")
if _HOST_DIR not in sys.path:
    sys.path.insert(0, _HOST_DIR)

import near_dap  # noqa: E402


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
                if cmd == "AT+E5ROLE?":
                    self.lines.append("E528H SLE DAP debug noise")
                    self.lines.append(f"+E5ROLE:AUTO,{self.role},{self.link},E21122334455,E266778899AA")
                    self.lines.append("OK")
                elif cmd == "AT+E5ROLE=HOST":
                    self.role = "HOST"
                    self.link = "READY"
                    self.lines.append("+E5ROLE:AUTO,HOST,READY,E21122334455,E266778899AA")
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
                    struct.pack("<BBHIBBBBBHH", 1, 0x47, 512, self.baud, 0, self.role, 5, 2, 10, self.conn_interval, 1500)
                    + bytes.fromhex("E20000000001")
                    + bytes.fromhex("E20000000002")
                )

            def write(self, data: bytes) -> None:
                if not self.in_bin:
                    if self.baud != 115200:
                        return
                    cmd = data.decode("ascii", errors="ignore").strip()
                    if cmd == "AT+E5ROLE?":
                        self.lines.append("+E5ROLE:AUTO,TARGET,ADV,E20000000001,000000000000")
                        self.lines.append("OK")
                    elif cmd == "AT+E5ROLE=HOST":
                        self.role = 1
                        self.lines.append("+E5ROLE:AUTO,HOST,READY,E20000000001,E20000000002")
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
                    elif mtype == near_dap.BIN_CMD_SET_INTV:
                        self.expected_seq = 1 if seq == 0xFFFF else (seq + 1)
                        self.conn_interval = struct.unpack_from("<H", payload, 0)[0]
                        self._push_rx(near_dap.encode_bin_frame(mtype, seq, self._status_payload()))
                    elif mtype == near_dap.BIN_CMD_DAP_SLE:
                        self.seen_seqs.append(seq)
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
        self.assertIn("AT+E5ROLE=HOST", legacy.written)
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


if __name__ == "__main__":
    unittest.main(verbosity=2)
