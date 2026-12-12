# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""USB 2.1, Microsoft OS 2.0 / 1.0, and HID descriptor builders for CMSIS-DAP."""

from __future__ import annotations

import struct

from .constants import (
    CMSIS_DAP_V2_GUID,
    DAP_HID_PACKET_SIZE,
    DAP_USB_MAX_PACKET_SIZE,
    DEFAULT_BCD_DEVICE,
    MS_OS_VENDOR_CODE,
    USB_SPEED_FULL,
    USB_SPEED_HIGH,
)

# Standard HID Report Descriptor for CMSIS-DAP v1 (64-byte Vendor IN/OUT)
HID_REPORT_DESC = bytes([
    0x06, 0x00, 0xFF,           # Usage Page (Vendor Defined 0xFF00)
    0x09, 0x01,                 # Usage (0x01)
    0xA1, 0x01,                 # Collection (Application)
    0x15, 0x00,                 #   Logical Minimum (0)
    0x26, 0xFF, 0x00,           #   Logical Maximum (255)
    0x75, 0x08,                 #   Report Size (8)
    0x95, DAP_HID_PACKET_SIZE,  #   Report Count (64)
    0x09, 0x01,                 #   Usage (0x01)
    0x81, 0x02,                 #   Input (Data,Var,Abs)
    0x95, DAP_HID_PACKET_SIZE,  #   Report Count (64)
    0x09, 0x01,                 #   Usage (0x01)
    0x91, 0x02,                 #   Output (Data,Var,Abs)
    0x95, 0x01,                 #   Report Count (1)
    0x09, 0x01,                 #   Usage (0x01)
    0xB1, 0x02,                 #   Feature (Data,Var,Abs)
    0xC0,                       # End Collection
])


def encode_usb_string(text: str) -> bytes:
    raw = text.encode("utf-16le")
    return bytes([2 + len(raw), 0x03]) + raw


def build_ms_os_20_descriptor_set(guid: str = CMSIS_DAP_V2_GUID) -> bytes:
    compat_id = struct.pack("<HH8s8s", 20, 0x0003, b"WINUSB\x00\x00", b"\x00" * 8)

    prop_name = "DeviceInterfaceGUIDs\x00".encode("utf-16le")
    prop_data = f"{guid}\x00\x00".encode("utf-16le")
    reg_len = 10 + len(prop_name) + len(prop_data)
    reg_prop = (
        struct.pack("<HHHH", reg_len, 0x0004, 7, len(prop_name))
        + prop_name
        + struct.pack("<H", len(prop_data))
        + prop_data
    )

    total_len = 10 + len(compat_id) + len(reg_prop)
    header = struct.pack("<HHIH", 10, 0x0000, 0x06030000, total_len)
    return header + compat_id + reg_prop


def build_bos_descriptor(ms_os_20_len: int, vendor_code: int = MS_OS_VENDOR_CODE) -> bytes:
    ms_os_20_uuid = bytes([
        0xDF, 0x60, 0xDD, 0xD8,
        0x89, 0x45,
        0xC7, 0x4C,
        0x9C, 0xD2,
        0x65, 0x9D, 0x9E, 0x64, 0x8A, 0x9F,
    ])
    cap = (
        struct.pack("<BBBB", 28, 0x10, 0x05, 0x00)
        + ms_os_20_uuid
        + struct.pack("<IHBB", 0x06030000, ms_os_20_len, vendor_code, 0x00)
    )
    bos_hdr = struct.pack("<BBHB", 5, 0x0F, 5 + len(cap), 1)
    return bos_hdr + cap


def build_ms_os_10_compat_id() -> bytes:
    return struct.pack(
        "<IHHBB6sBB8s8s6s",
        40,
        0x0100,
        0x0004,
        1,
        0,
        b"\x00" * 6,
        0,
        1,
        b"WINUSB\x00\x00",
        b"\x00" * 8,
        b"\x00" * 6,
    )


def build_ms_os_10_ext_props(guid: str = CMSIS_DAP_V2_GUID) -> bytes:
    prop_name = "DeviceInterfaceGUIDs\x00".encode("utf-16le")
    prop_data = f"{guid}\x00\x00".encode("utf-16le")
    prop_len = 14 + len(prop_name) + len(prop_data)
    prop = (
        struct.pack("<IIH", prop_len, 7, len(prop_name))
        + prop_name
        + struct.pack("<I", len(prop_data))
        + prop_data
    )
    total_len = 10 + len(prop)
    return struct.pack("<IHHH", total_len, 0x0100, 0x0005, 1) + prop


class VirtualCmsisDapDescriptors:
    """USB descriptor bundle for CMSIS-DAP v2 (WinUSB HS/FS) or v1 (HID FS)."""

    def __init__(
        self,
        protocol: str,
        vid: int,
        pid: int,
        serial_number: str,
        busid: str = "1-1",
        max_packet_size: int = DAP_USB_MAX_PACKET_SIZE,
    ) -> None:
        self.protocol = protocol
        self.vid = vid
        self.pid = pid
        self.bcd_device = DEFAULT_BCD_DEVICE
        self.busid = busid
        self.serial_number = serial_number
        if protocol == "v2":
            high_speed = max_packet_size >= DAP_USB_MAX_PACKET_SIZE
            self.max_packet_size = DAP_USB_MAX_PACKET_SIZE if high_speed else 64
            self.usb_speed = USB_SPEED_HIGH if high_speed else USB_SPEED_FULL
        else:
            self.max_packet_size = DAP_HID_PACKET_SIZE
            self.usb_speed = USB_SPEED_FULL

        self.ms_os_20 = build_ms_os_20_descriptor_set()
        self.bos = build_bos_descriptor(len(self.ms_os_20))
        self.ms_os_10_compat = build_ms_os_10_compat_id()
        self.ms_os_10_props = build_ms_os_10_ext_props()

        self.device_desc = struct.pack(
            "<BBHBBBBHHHBBBB",
            18,
            0x01,
            0x0210 if protocol == "v2" else 0x0200,
            0x00,
            0x00,
            0x00,
            64,
            vid,
            pid,
            self.bcd_device,
            1,
            2,
            3,
            1,
        )

        if protocol == "v2":
            self.iface_class = 0xFF
            iface = struct.pack("<BBBBBBBBB", 9, 0x04, 0, 0, 2, 0xFF, 0x00, 0x00, 4)
            ep_out = struct.pack("<BBBBHB", 7, 0x05, 0x01, 0x02, self.max_packet_size, 0)
            ep_in = struct.pack("<BBBBHB", 7, 0x05, 0x81, 0x02, self.max_packet_size, 0)
            body = iface + ep_out + ep_in
        else:
            self.iface_class = 0x03
            iface = struct.pack("<BBBBBBBBB", 9, 0x04, 0, 0, 2, 0x03, 0x00, 0x00, 4)
            self.hid_desc = struct.pack("<BBHBBBH", 9, 0x21, 0x0111, 0, 1, 0x22, len(HID_REPORT_DESC))
            ep_in = struct.pack("<BBBBHB", 7, 0x05, 0x81, 0x03, DAP_HID_PACKET_SIZE, 1)
            ep_out = struct.pack("<BBBBHB", 7, 0x05, 0x01, 0x03, DAP_HID_PACKET_SIZE, 1)
            body = iface + self.hid_desc + ep_in + ep_out

        cfg_hdr = struct.pack("<BBHBBBBB", 9, 0x02, 9 + len(body), 1, 1, 0, 0x80, 50)
        self.config_desc = cfg_hdr + body

        self.strings = {
            0: b"\x04\x03\x09\x04",
            1: encode_usb_string("Near-DAP"),
            2: encode_usb_string("Near-DAP CMSIS-DAP"),
            3: encode_usb_string(serial_number),
            4: encode_usb_string(
                "Near-DAP CMSIS-DAP v2" if protocol == "v2" else "Near-DAP CMSIS-DAP v1"
            ),
        }
        if protocol == "v2":
            msft_raw = "MSFT100".encode("utf-16le") + bytes([MS_OS_VENDOR_CODE, 0x00])
            self.strings[0xEE] = bytes([2 + len(msft_raw), 0x03]) + msft_raw

    def pack_usbip_device(self, include_interfaces: bool) -> bytes:
        path = f"/sys/devices/pci0000:00/0000:00:01.0/usb1/{self.busid}".encode("ascii")
        busid = self.busid.encode("ascii")
        dev = struct.pack(
            ">256s32sIIIHHHBBBBBB",
            path,
            busid,
            1,
            1,
            self.usb_speed,
            self.vid,
            self.pid,
            self.bcd_device,
            0x00,
            0x00,
            0x00,
            1,
            1,
            1,
        )
        if include_interfaces:
            dev += struct.pack(">BBBB", self.iface_class, 0x00, 0x00, 0x00)
        return dev
