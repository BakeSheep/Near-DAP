# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Protocol constants for Near-DAP USB/IP, CMSIS-DAP, and high-speed binary UART."""

from __future__ import annotations

# ---------------------------------------------------------------------------
# USB/IP v1.1.1
# ---------------------------------------------------------------------------
USBIP_VERSION = 0x0111
OP_REQ_DEVLIST = 0x8005
OP_REP_DEVLIST = 0x0005
OP_REQ_IMPORT = 0x8003
OP_REP_IMPORT = 0x0003

USBIP_CMD_SUBMIT = 0x00000001
USBIP_CMD_UNLINK = 0x00000002
USBIP_RET_SUBMIT = 0x00000003
USBIP_RET_UNLINK = 0x00000004

USBIP_DIR_OUT = 0
USBIP_DIR_IN = 1

USB_SPEED_FULL = 2  # 12 Mbps (64-byte Bulk & Interrupt endpoints)
USB_SPEED_HIGH = 3  # 480 Mbps (512-byte High-Speed Bulk endpoints)

# Linux errno values expected on USB/IP wire status fields
ERR_EPIPE = -32
ERR_ECONNRESET = -104
ERR_ENOENT = -2

# Upper bound on USB/IP URB OUT payload length to guard against OOM from malformed peers
MAX_USBIP_TRANSFER_LEN = 65536

# ---------------------------------------------------------------------------
# USB 2.1 + MS OS 2.0/1.0 + CMSIS-DAP
# ---------------------------------------------------------------------------
DAP_HID_PACKET_SIZE = 64
DAP_PACKET_SIZE = 512
DAP_DEFAULT_PACKET_COUNT = 6
DEFAULT_HIGH_BAUD = 921600
DEFAULT_WIRED_HIGH_BAUD = 2000000
DEFAULT_SLE_INTERVAL = 0x0C  # 1.50 ms (12 * 0.125 ms)

# Official pid.codes test VID/PID (0x1209:0x0001-0x000F) pending dedicated PID registration.
# Override via --vid / --pid if needed.
DEFAULT_VID = 0x1209
DEFAULT_PID = 0x0001
DEFAULT_BCD_DEVICE = 0x0212
MS_OS_VENDOR_CODE = 0x20
CMSIS_DAP_V2_GUID = "{CDB3B5AD-293B-4663-AA36-1AAE46463776}"

TCP_SIGNATURE = 0x00504144
TCP_REQ_TYPE = 1
TCP_RSP_TYPE = 2

# ---------------------------------------------------------------------------
# E528H High-Speed Binary UART Protocol
# ---------------------------------------------------------------------------
BIN_MAGIC = b"\xA5\x5A"
BIN_HEADER_SIZE = 8
BIN_CRC_SIZE = 2
BIN_STATUS_PAYLOAD_SIZE = 29

BIN_CMD_PING = 0x01
BIN_CMD_DAP_WIRED = 0x02
BIN_CMD_DAP_SLE = 0x03
BIN_CMD_SET_ROLE = 0x04
BIN_CMD_EXIT_BIN = 0x05
BIN_CMD_SET_PEER = 0x06
BIN_CMD_SET_INTV = 0x07

BIN_STATUS_OK = 0x00
BIN_STATUS_SLE_LINK = 0x01
BIN_STATUS_PARAM_ERR = 0x02
BIN_STATUS_CRC_ERR = 0x03
BIN_STATUS_UNKNOWN_CMD = 0x04

BIN_BOOT_MODES = {0: "AUTO", 1: "HOST", 2: "TARGET"}
BIN_ROLES = {0: "TARGET", 1: "HOST"}
BIN_LINK_STATES = {0: "INIT", 1: "IDLE", 2: "ADV", 3: "SCAN", 4: "CONN", 5: "READY"}
BIN_PHY_NAMES = {0: "1M", 1: "2M", 2: "4M"}
