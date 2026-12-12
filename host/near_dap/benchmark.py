# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Measure CMSIS-DAP round trips and read-only SWD throughput."""

from __future__ import annotations

import argparse
import json
import math
import socket
import struct
import sys
import time
from contextlib import closing, redirect_stdout
from typing import Optional

from .backends import SerialDapBackend
from .constants import DAP_PACKET_SIZE, TCP_REQ_TYPE, TCP_RSP_TYPE, TCP_SIGNATURE
from .protocol import recv_exact

TCP_HEADER = struct.Struct("<IHBB")
INFO_PRODUCT = bytes((0x00, 0x02))
INFO_PACKET_SIZE = bytes((0x00, 0xFF))
DISCONNECT = bytes((0x03,))
DPIDR_READ = bytes((0x05, 0x00, 0x01, 0x02))


def read_tcp_response(connection: socket.socket) -> bytes:
    header = recv_exact(connection, TCP_HEADER.size)
    if header is None:
        raise OSError("DAP peer closed before sending a response")
    signature, length, packet_type, reserved = TCP_HEADER.unpack(header)
    if signature != TCP_SIGNATURE or packet_type != TCP_RSP_TYPE or reserved or not 1 <= length <= DAP_PACKET_SIZE:
        raise ValueError(f"Invalid CMSIS-DAP response header: {header.hex()}")
    payload = recv_exact(connection, length)
    if payload is None:
        raise OSError("DAP peer closed before sending the response payload")
    return payload


def tcp_exchange_batch(connection: socket.socket, request: bytes, count: int) -> list[bytes]:
    frame = TCP_HEADER.pack(TCP_SIGNATURE, len(request), TCP_REQ_TYPE, 0) + request
    connection.sendall(frame * count)
    return [read_tcp_response(connection) for _ in range(count)]


def tcp_exchange(connection: socket.socket, request: bytes) -> bytes:
    connection.sendall(TCP_HEADER.pack(TCP_SIGNATURE, len(request), TCP_REQ_TYPE, 0) + request)
    return read_tcp_response(connection)


def check_response(request: bytes, actual: bytes, expected: bytes) -> None:
    if actual != expected:
        actual_hex = actual[:16].hex(" ") if actual else "empty"
        raise ValueError(f"DAP command 0x{request[0]:02X} returned {actual_hex} (expected {expected[:16].hex(' ')})")


def require_response(exchange, request: bytes, expected: bytes) -> None:
    check_response(request, exchange(request), expected)


def measure(exchange, request: bytes, expected: bytes, samples: int, warmup: int, swd_bytes: int = 0, *, window: int = 1, exchange_batch=None) -> dict:
    def verify(count: int) -> None:
        if count == 1:
            require_response(exchange, request, expected)
        else:
            for response in exchange_batch(request, count):
                check_response(request, response, expected)

    for offset in range(0, warmup, window):
        verify(min(window, warmup - offset))
    times = []
    started = time.perf_counter_ns()
    for offset in range(0, samples, window):
        sent = time.perf_counter_ns()
        verify(min(window, samples - offset))
        times.append((time.perf_counter_ns() - sent) / 1e6)
    elapsed = (time.perf_counter_ns() - started) / 1e9
    times.sort()
    prefix = "" if window == 1 else "batch_"
    result: dict = {
        "samples": samples,
        f"{prefix}p50_ms": round(times[math.ceil(len(times) * 0.50) - 1], 3),
        f"{prefix}p95_ms": round(times[math.ceil(len(times) * 0.95) - 1], 3),
        f"{prefix}p99_ms": round(times[math.ceil(len(times) * 0.99) - 1], 3),
        "requests_per_s": round(samples / elapsed, 2),
    }
    if window > 1:
        result["batches"] = len(times)
    if swd_bytes:
        result["swd_bytes_per_request"] = swd_bytes
        result["swd_KiB_per_s"] = round(swd_bytes * samples / elapsed / 1024, 2)
    return result


def benchmark(exchange, args, exchange_batch=None) -> dict:
    product = exchange(INFO_PRODUCT)
    size = exchange(INFO_PACKET_SIZE)
    if not product or len(product) < 3 or product[:2] != bytes((0, len(product) - 2)):
        raise ValueError("Probe did not return DAP_Info(ProductName)")
    if not size or len(size) != 4 or size[:2] != b"\x00\x02":
        raise ValueError("Probe did not return DAP_Info(PacketSize)")
    packet_size = int.from_bytes(size[2:], "little")
    if not 64 <= packet_size <= DAP_PACKET_SIZE:
        raise ValueError(f"Unsupported probe packet size: {packet_size}")
    result: dict = {
        "product": product[2:].rstrip(b"\x00").decode("utf-8"),
        "packet_size": packet_size,
        "info_rtt": measure(
            exchange,
            INFO_PRODUCT,
            product,
            args.samples,
            args.warmup,
            window=args.window,
            exchange_batch=exchange_batch,
        ),
    }
    if args.window > 1:
        result["window"] = args.window
    if args.transport_only:
        return result

    require_response(exchange, bytes((0x02, 0x01)), b"\x02\x01")
    try:
        require_response(exchange, struct.pack("<BI", 0x11, args.swd_khz * 1000), b"\x11\x00")
        require_response(exchange, bytes((0x13, 0)), b"\x13\x00")
        for sequence in (b"\xff" * 7, b"\x9e\xe7", b"\xff" * 7 + b"\x00"):
            request = bytes((0x12, len(sequence) * 8)) + sequence
            require_response(exchange, request, b"\x12\x00")

        reply = exchange(DPIDR_READ)
        if not reply or len(reply) != 7 or reply[:3] != b"\x05\x01\x01" or reply[3:] in (b"\x00" * 4, b"\xff" * 4):
            raise ValueError(f"No valid SWD DPIDR at {args.swd_khz} kHz: {reply.hex(' ') if reply else 'empty'}")
        register = reply[3:]
        result["dpidr"] = f"0x{int.from_bytes(register, 'little'):08X}"
        result["swd_khz"] = args.swd_khz
        result["dpidr_rtt"] = measure(
            exchange,
            DPIDR_READ,
            reply,
            args.samples,
            args.warmup,
            4,
            window=args.window,
            exchange_batch=exchange_batch,
        )

        words = (packet_size - 4) // 4
        read_block = struct.pack("<BBHB", 0x06, 0, words, 0x02)
        block_response = struct.pack("<BHB", 0x06, words, 1) + register * words
        result["dpidr_block"] = measure(
            exchange,
            read_block,
            block_response,
            args.samples,
            args.warmup,
            words * 4,
            window=args.window,
            exchange_batch=exchange_batch,
        )
    finally:
        try:
            exchange(DISCONNECT)
        except (OSError, ValueError):
            pass
    return result


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    transport = parser.add_mutually_exclusive_group(required=True)
    transport.add_argument("--host", help="Wi-Fi probe IPv4 or local TCP bridge host")
    transport.add_argument("--serial-port", help="Measure the local SWD probe over USB serial on Windows")
    parser.add_argument("--port", type=int, default=4441, help="TCP port (default: 4441)")
    parser.add_argument("--swd-khz", type=int, default=1000, help="Requested SWD clock in kHz (default: 1000)")
    parser.add_argument("--samples", type=int, default=1000, help="Timed requests per measurement (default: 1000)")
    parser.add_argument("--warmup", type=int, default=50, help="Warm-up requests per measurement (default: 50)")
    parser.add_argument(
        "--window",
        type=int,
        choices=range(1, 7),
        default=1,
        help="Requests per TCP batch for a Near-DAP probe (default: 1)",
    )
    parser.add_argument("--transport-only", action="store_true", help="Measure DAP_Info only, without a target MCU")
    args = parser.parse_args(argv)
    if args.samples <= 0 or args.warmup < 0 or not 1 <= args.port <= 65535 or not 1 <= args.swd_khz <= 100_000:
        parser.error("Specify valid positive sample, SWD clock, TCP port and nonnegative warm-up values")
    if args.window > 1 and not args.host:
        parser.error("--window requires a TCP probe specified with --host")

    try:
        if args.host:
            with socket.create_connection((args.host, args.port), timeout=3) as connection:
                connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                result = benchmark(
                    lambda request: tcp_exchange(connection, request),
                    args,
                    lambda request, count: tcp_exchange_batch(connection, request, count),
                )
            endpoint = f"{args.host}:{args.port}"
        else:
            with redirect_stdout(sys.stderr), closing(SerialDapBackend(args.serial_port, wireless=False)) as backend:
                result = benchmark(backend.exchange, args)
            endpoint = args.serial_port
    except (OSError, RuntimeError, ValueError) as exc:
        print(f"DAP benchmark failed: {exc}", file=sys.stderr)
        return 1
    print(json.dumps({"endpoint": endpoint, **result}, indent=2))
    return 0
