# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""CLI entry point for the Near-DAP virtual USB/IP CMSIS-DAP bridge."""

from __future__ import annotations

import argparse
import sys
import threading
import time
from typing import Optional

from .backends import DapBackend, MockDapBackend, SerialDapBackend, WifiTcpDapBackend
from .constants import (
    DAP_DEFAULT_PACKET_COUNT,
    DEFAULT_HIGH_BAUD,
    DEFAULT_PID,
    DEFAULT_SLE_INTERVAL,
    DEFAULT_VID,
    DEFAULT_WIRED_HIGH_BAUD,
)
from .descriptors import VirtualCmsisDapDescriptors
from .protocol import normalize_sle_mac
from .tcp_bridge import OpenOcdTcpBridge
from .usbip_server import UsbipServer

_LOOPBACK_HOSTS = {"127.0.0.1", "localhost", "::1"}


def parse_hex_u16(value: str) -> int:
    num = int(value, 0)
    if not (0 <= num <= 0xFFFF):
        raise argparse.ArgumentTypeError("Must be a 16-bit integer (0x0000-0xFFFF)")
    return num


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Near-DAP Virtual USB CMSIS-DAP Server (USB/IP v1.1.1 + OpenOCD TCP)"
    )
    parser.add_argument("--port", help="PC-side E528H serial port (e.g. COM3)")
    parser.add_argument("--wifi-host", help="E528H Wi-Fi DAP TCP host/IPv4 (e.g. 192.0.2.10 or 127.0.0.1)")
    parser.add_argument("--wifi-port", type=int, default=4441, help="E528H Wi-Fi DAP TCP port (default: 4441)")
    parser.add_argument(
        "--wifi-pipeline",
        type=int,
        default=DAP_DEFAULT_PACKET_COUNT,
        help=f"Wi-Fi DAP async pipeline depth exposed to USB/IP v2 (default: {DAP_DEFAULT_PACKET_COUNT})",
    )
    parser.add_argument("--baud", type=int, default=115200, help="Initial AT serial baud rate (default: 115200)")
    parser.add_argument(
        "--high-baud",
        type=int,
        default=None,
        help=(
            f"High-speed binary UART baud rate (921600/1500000/2000000, 0 for legacy AT; "
            f"default: {DEFAULT_WIRED_HIGH_BAUD} for --wired, {DEFAULT_HIGH_BAUD} for wireless)"
        ),
    )
    parser.add_argument("--wired", action="store_true", help="Use local wired SWD instead of SLE wireless")
    parser.add_argument("--mock", action="store_true", help="Use built-in mock CMSIS-DAP backend (for testing)")
    parser.add_argument(
        "--protocol",
        choices=("v2", "hid"),
        default="v2",
        help="Virtual USB protocol: v2 (WinUSB bulk 512B, default) or hid (CMSIS-DAP v1 64B)",
    )
    parser.add_argument(
        "--vid",
        type=parse_hex_u16,
        default=DEFAULT_VID,
        help=f"Virtual USB VID (default: 0x{DEFAULT_VID:04X}, pid.codes test range)",
    )
    parser.add_argument(
        "--pid",
        type=parse_hex_u16,
        default=DEFAULT_PID,
        help=f"Virtual USB PID (default: 0x{DEFAULT_PID:04X}, pid.codes test range)",
    )
    parser.add_argument("--busid", default="1-1", help="USB/IP busid (default: 1-1)")
    parser.add_argument("--usbip-host", default="127.0.0.1", help="USB/IP bind address (default: 127.0.0.1)")
    parser.add_argument("--usbip-port", type=int, default=3240, help="USB/IP TCP port (default: 3240)")
    parser.add_argument(
        "--tcp-port",
        type=int,
        default=4441,
        help="Also serve OpenOCD TCP bridge on this port (0 to disable, default: 4441)",
    )
    parser.add_argument(
        "--link-wait",
        type=float,
        default=6.0,
        help="Seconds to wait for SLE target link on startup (default: 6.0)",
    )
    parser.add_argument(
        "--sle-interval",
        type=lambda v: int(v, 0),
        default=DEFAULT_SLE_INTERVAL,
        help=(
            f"SLE connection interval in 0.125 ms slots "
            f"(e.g. 0x0C=1.50ms, 0x10=2.00ms, 0=keep peer default; default: 0x{DEFAULT_SLE_INTERVAL:02X})"
        ),
    )
    parser.add_argument(
        "--peer",
        help="Pin SLE link to a specific peer MAC (12 hex chars or colon-separated) or ANY to unpin",
    )
    parser.add_argument(
        "--peer-save",
        action="store_true",
        help="Persist --peer setting into board NV flash",
    )
    parser.add_argument(
        "--unpair",
        action="store_true",
        help="Clear all stored SLE pairing keys on the board before connecting",
    )
    parser.add_argument("--verbose", action="store_true", help="Log control transfers and diagnostics")
    args = parser.parse_args(argv)

    if not args.mock and not args.port and not args.wifi_host:
        parser.error("Specify --port COMx, --wifi-host HOST (or --mock for offline testing).")
    if args.port and args.wifi_host:
        parser.error("Specify either --port or --wifi-host, not both.")
    if args.peer_save and not args.peer:
        parser.error("--peer-save requires --peer.")
    if (args.peer or args.unpair) and not args.port:
        parser.error("--peer and --unpair require --port.")
    if args.peer:
        try:
            normalize_sle_mac(args.peer)
        except ValueError as exc:
            parser.error(str(exc))

    if args.usbip_host.lower() not in _LOOPBACK_HOSTS:
        print(
            f"[WARNING] Binding unauthenticated USB/IP server to non-loopback address {args.usbip_host}. "
            "Only do this on a trusted private network (see SECURITY.md).",
            file=sys.stderr,
        )

    backend: DapBackend
    if args.mock:
        backend = MockDapBackend()
        print(f"[Near-DAP] Running with MOCK backend (pkt={backend.packet_size}B, count={backend.packet_count}).")
    elif args.wifi_host:
        backend = WifiTcpDapBackend(
            host=args.wifi_host,
            port=args.wifi_port,
            pipeline_depth=args.wifi_pipeline,
            verbose=args.verbose,
        )
        print(
            f"[Near-DAP] Connected to Wi-Fi DAP {args.wifi_host}:{args.wifi_port} "
            f"(pkt={backend.packet_size}B, pipe={backend.packet_count}, serial={backend.get_serial_number()})."
        )
    else:
        backend = SerialDapBackend(
            port=args.port,
            wireless=not args.wired,
            baudrate=args.baud,
            high_baud=args.high_baud,
            sle_interval=args.sle_interval,
            link_wait_s=args.link_wait,
            verbose=args.verbose,
            peer=args.peer,
            peer_save=args.peer_save,
            unpair=args.unpair,
        )

    desc = VirtualCmsisDapDescriptors(
        protocol=args.protocol,
        vid=args.vid,
        pid=args.pid,
        serial_number=backend.get_serial_number(),
        busid=args.busid,
        max_packet_size=backend.packet_size,
    )

    usbip_server = UsbipServer(args.usbip_host, args.usbip_port, desc, backend, verbose=args.verbose)
    tcp_bridge: Optional[OpenOcdTcpBridge] = None
    threads = [threading.Thread(target=usbip_server.serve_forever, name="usbip-server", daemon=True)]

    print(
        f"[USB/IP] Listening on {args.usbip_host}:{usbip_server.bound_port} "
        f"(busid={args.busid}, protocol={args.protocol}, max_pkt={desc.max_packet_size}B, "
        f"VID=0x{args.vid:04X}, PID=0x{args.pid:04X}, serial={desc.serial_number})"
    )
    print(f"[USB/IP] Attach from Windows with: usbip.exe attach -r {args.usbip_host} -b {args.busid}")

    if args.tcp_port > 0:
        tcp_bridge = OpenOcdTcpBridge("127.0.0.1", args.tcp_port, backend, verbose=args.verbose)
        threads.append(threading.Thread(target=tcp_bridge.serve_forever, name="tcp-bridge", daemon=True))
        print(
            f"[TCP] OpenOCD CMSIS-DAP TCP bridge listening on 127.0.0.1:{tcp_bridge.bound_port} "
            f"(max_pkt={backend.packet_size}B, pipe={backend.packet_count}, "
            f"stream={'yes' if backend.supports_stream else 'no'})"
        )

    for t in threads:
        t.start()

    try:
        while True:
            time.sleep(0.5)
    except KeyboardInterrupt:
        print("\n[Near-DAP] Shutting down...")
    finally:
        usbip_server.stop()
        if tcp_bridge is not None:
            tcp_bridge.stop()
        backend.close()
    return 0
