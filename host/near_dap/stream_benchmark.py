# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Benchmark WS63 onboard autonomous hardware-timer SWD sampling & unidirectional SLE/UART streaming."""

from __future__ import annotations

import argparse
import json
import math
import struct
import sys
import time
from contextlib import ExitStack, closing, redirect_stdout
from typing import Optional, Sequence

from .backends import SerialDapBackend, WifiTcpDapBackend
from .constants import (
    BIN_CRC_SIZE,
    BIN_HEADER_SIZE,
    BIN_HOST_CTRL_GET_STATS,
    BIN_HOST_CTRL_RESET_STATS,
    BIN_HOST_CTRL_SET_SINK_ONLY,
    BIN_STREAM_DEFAULT_BATCH_BYTES,
    DEFAULT_SLE_INTERVAL,
    STREAM_FLAG_AUTO_ATTACH,
    STREAM_FLAG_DELTA_TS,
    STREAM_FLAG_SYNTHETIC,
)
from .protocol import StreamBatch, StreamVar


def parse_var_spec(spec: str) -> list[StreamVar]:
    """Parse comma-separated variable descriptors like ``0xE0001004:4,0x20000000:4``."""
    variables: list[StreamVar] = []
    for raw in spec.split(","):
        item = raw.strip()
        if not item:
            continue
        is_dp = False
        if item.lower().startswith("dp:"):
            is_dp = True
            item = item[3:]
        parts = item.split(":")
        addr = int(parts[0], 0)
        size = int(parts[1], 0) if len(parts) > 1 else 4
        if size not in (1, 2, 4):
            raise ValueError(f"Unsupported variable size {size} in {raw!r}; expected 1, 2, or 4")
        variables.append(StreamVar(addr=addr, size=size, is_dp_reg=is_dp))
    if not variables:
        raise ValueError("Specify at least one target variable address")
    return variables


def _percentile(sorted_vals: list[int], pct: float) -> int:
    if not sorted_vals:
        return 0
    idx = max(0, min(len(sorted_vals) - 1, math.ceil(len(sorted_vals) * pct) - 1))
    return sorted_vals[idx]


def measure_baseline_polling(
    backend: SerialDapBackend,
    addr: int,
    swd_khz: int,
    samples: int = 300,
) -> dict:
    """Measure legacy request-response CMSIS-DAP polling (sync & 6-deep pipelined) on one 32-bit variable."""
    r = backend.exchange(bytes([0x02, 0x01]))
    if r != b"\x02\x01":
        raise RuntimeError(f"DAP_Connect(SWD) failed: {r.hex(' ')}")
    try:
        backend.exchange(struct.pack("<BI", 0x11, swd_khz * 1000))
        backend.exchange(bytes([0x13, 0x00]))
        backend.exchange(bytes([0x04, 0x00, 0x50, 0x00, 0x00, 0x00]))
        for seq in (b"\xff" * 7, b"\x9e\xe7", b"\xff" * 7 + b"\x00"):
            backend.exchange(bytes([0x12, len(seq) * 8]) + seq)
        dpidr_rsp = backend.exchange(bytes([0x05, 0x00, 0x01, 0x02]))
        if len(dpidr_rsp) < 7 or dpidr_rsp[2] != 1:
            raise RuntimeError(f"SWD DPIDR read failed: {dpidr_rsp.hex(' ')}")
        dpidr = struct.unpack_from("<I", dpidr_rsp, 3)[0]
        backend.exchange(bytes([0x08, 0x00, 0x1E, 0x00, 0x00, 0x00]))
        backend.exchange(bytes([0x05, 0x00, 0x02, 0x04]) + struct.pack("<I", 0x50000000) + bytes([0x06]))
        backend.exchange(bytes([0x05, 0x00, 0x02, 0x08]) + struct.pack("<I", 0x00000000) + bytes([0x03]))
        # Configure CSW (32-bit, AddrInc=Off) and TAR once so baseline represents the fastest possible legacy poll.
        backend.exchange(
            bytes([0x05, 0x00, 0x02, 0x01])
            + struct.pack("<I", 0x23000002)
            + bytes([0x05])
            + struct.pack("<I", addr & 0xFFFFFFFF)
        )
        req_drw = bytes([0x05, 0x00, 0x01, 0x0F])  # Single AP_DRW read (minimum possible CMSIS-DAP poll)
        req_tar_drw = bytes([0x05, 0x00, 0x02, 0x05]) + struct.pack("<I", addr & 0xFFFFFFFF) + bytes([0x0F])

        def _bench(req: bytes, window: int) -> dict:
            for _ in range(20):
                backend.exchange(req)
            t0 = time.perf_counter_ns()
            if window == 1:
                for _ in range(samples):
                    rsp = backend.exchange(req)
                    if len(rsp) < 7 or rsp[2] != 1:
                        raise RuntimeError(f"Baseline poll failed: {rsp.hex(' ')}")
            else:
                pending = []
                for _ in range(samples):
                    pending.append(backend.submit_async(req))
                    if len(pending) >= window:
                        rsp = pending.pop(0).result()
                        if len(rsp) < 7 or rsp[2] != 1:
                            raise RuntimeError(f"Baseline pipe poll failed: {rsp.hex(' ')}")
                for op in pending:
                    rsp = op.result()
                    if len(rsp) < 7 or rsp[2] != 1:
                        raise RuntimeError(f"Baseline pipe poll failed: {rsp.hex(' ')}")
            elapsed_s = (time.perf_counter_ns() - t0) / 1e9
            return {
                "samples": samples,
                "rate_hz": round(samples / elapsed_s, 2),
                "avg_ms": round(elapsed_s * 1000.0 / samples, 3),
            }

        return {
            "dpidr": f"0x{dpidr:08X}",
            "addr": f"0x{addr:08X}",
            "sync_tar_drw": _bench(req_tar_drw, 1),
            "pipe6_tar_drw": _bench(req_tar_drw, 6),
            "pipe6_drw_only": _bench(req_drw, 6),
        }
    finally:
        try:
            backend.exchange(bytes([0x03]))
        except Exception:
            pass


def run_stream_case(
    backend: SerialDapBackend,
    *,
    name: str,
    variables: Sequence[StreamVar],
    sample_rate_hz: int,
    duration_s: float = 2.0,
    swd_khz: int = 8000,
    delta_ts: bool = False,
    synthetic: bool = False,
    host_sink_only: bool = False,
    max_batch_bytes: int = BIN_STREAM_DEFAULT_BATCH_BYTES,
    max_flush_ms: int = 20,
) -> dict:
    """Run one autonomous onboard-timer sampling + unidirectional streaming benchmark case."""
    flags = STREAM_FLAG_AUTO_ATTACH
    if delta_ts:
        flags |= STREAM_FLAG_DELTA_TS
    if synthetic:
        flags |= STREAM_FLAG_SYNTHETIC

    is_serial_backend = isinstance(backend, SerialDapBackend)
    if backend.wireless:
        backend.stream_host_ctrl(BIN_HOST_CTRL_SET_SINK_ONLY, sink_only=host_sink_only)
        backend.stream_host_ctrl(BIN_HOST_CTRL_RESET_STATS)
    elif is_serial_backend:
        backend.stream_host_ctrl(BIN_HOST_CTRL_RESET_STATS)

    pc_start_ns = time.perf_counter_ns()
    start_rsp = backend.stream_start(
        variables,
        sample_rate_hz,
        swd_clock_hz=swd_khz * 1000,
        flags=flags,
        max_batch_bytes=max_batch_bytes,
        max_flush_ms=max_flush_ms,
    )
    session_id = start_rsp["session_id"]

    batches: list[StreamBatch] = []
    deadline = time.monotonic() + duration_s

    try:
        if host_sink_only:
            time.sleep(duration_s)
        else:
            while time.monotonic() < deadline:
                remaining = max(0.01, min(0.1, deadline - time.monotonic()))
                batch = backend.read_stream_batch(timeout_s=remaining)
                if batch is None:
                    continue
                if batch.session_id != session_id:
                    continue
                batches.append(batch)
    finally:
        target_stats = backend.stream_stop()

    if not host_sink_only:
        drain_deadline = time.monotonic() + 0.25
        while time.monotonic() < drain_deadline:
            batch = backend.read_stream_batch(timeout_s=0.05)
            if batch is None:
                break
            if batch.session_id != session_id:
                continue
            batches.append(batch)

    host_stats = backend.stream_host_ctrl(BIN_HOST_CTRL_GET_STATS) if is_serial_backend else None
    if backend.wireless and host_sink_only:
        backend.stream_host_ctrl(BIN_HOST_CTRL_SET_SINK_ONLY, sink_only=False)

    pc_rx_stats = backend.stream_rx_stats
    result: dict = {
        "name": name,
        "requested_rate_hz": sample_rate_hz,
        "actual_timer_rate_hz": round(start_rsp["actual_rate_hz"], 2),
        "timer_clock_hz": start_rsp["timer_clock_hz"],
        "timer_load_ticks": start_rsp["timer_load_ticks"],
        "var_count": len(variables),
        "record_bytes": start_rsp["record_bytes"],
        "samples_per_batch": start_rsp["samples_per_batch"],
        "full_batch_bytes": start_rsp["batch_payload_bytes"],
        "delta_ts": delta_ts,
        "synthetic": synthetic,
        "host_sink_only": host_sink_only,
        "dpidr": f"0x{start_rsp['dpidr']:08X}" if start_rsp["dpidr"] else None,
        "target": {
            "samples_captured": target_stats["samples_captured"],
            "samples_dropped_overrun": target_stats["samples_dropped_overrun"],
            "batches_built": target_stats["batches_built"],
            "batches_sent": target_stats["batches_sent"],
            "batches_dropped_tx": target_stats["batches_dropped_tx"],
            "swd_errors": target_stats["swd_errors"],
            "swd_read_us_min": target_stats["swd_read_us_min"],
            "swd_read_us_avg": target_stats["swd_read_us_avg"],
            "swd_read_us_max": target_stats["swd_read_us_max"],
            "sle_credit_waits": target_stats["sle_credit_waits"],
        },
    }

    tgt_span_us = max(0, target_stats["last_ts_us"] - target_stats["start_ts_us"])
    if tgt_span_us > 0 and target_stats["samples_captured"] > 1:
        result["target"]["effective_sample_rate_hz"] = round(
            (target_stats["samples_captured"] - 1) / (tgt_span_us / 1e6), 2
        )

    if host_stats is not None:
        if backend.wireless:
            result["host_sle"] = {
                "sle_rx_frames": host_stats["sle_rx_frames"],
                "sle_rx_bytes": host_stats["sle_rx_bytes"],
                "sle_rx_seq_gaps": host_stats["sle_rx_seq_gaps"],
                "uart_tx_frames": host_stats["uart_tx_frames"],
                "uart_tx_drops": host_stats["uart_tx_drops"],
                "sle_rx_elapsed_us": host_stats["sle_rx_elapsed_us"],
                "sle_rx_KiB_per_s": host_stats["sle_rx_KiB_per_s"],
            }
        else:
            result["wired_uart"] = {
                "ring_used": host_stats["ring_used"],
                "uart_tx_frames": host_stats["uart_tx_frames"],
                "uart_tx_drops": host_stats["uart_tx_drops"],
            }

    if not host_sink_only:
        pc_samples = 0
        pc_payload_bytes = 0
        pc_wire_bytes = 0
        frame_gaps = 0
        expected_seq: Optional[int] = None
        dts: list[int] = []
        prev_ts: Optional[int] = None

        cyccnt_idx = next((i for i, v in enumerate(variables) if v.addr == 0xE0001004 and not v.is_dp_reg), None)
        cyccnt_deltas: list[int] = []
        cyccnt_zero_deltas = 0
        prev_cyc: Optional[int] = None

        wire_overhead = 8 if isinstance(backend, WifiTcpDapBackend) else (BIN_HEADER_SIZE + BIN_CRC_SIZE)
        for b in batches:
            if expected_seq is not None and b.frame_seq != expected_seq:
                frame_gaps += max(0, b.frame_seq - expected_seq)
            expected_seq = b.frame_seq + 1
            pc_samples += b.sample_count
            pc_payload_bytes += b.raw_len
            pc_wire_bytes += b.raw_len + wire_overhead
            for ts_us, vals in b.samples:
                if prev_ts is not None:
                    dts.append(ts_us - prev_ts)
                prev_ts = ts_us
                if cyccnt_idx is not None:
                    c = vals[cyccnt_idx]
                    if prev_cyc is not None:
                        dc = (c - prev_cyc) & 0xFFFFFFFF
                        if dc == 0:
                            cyccnt_zero_deltas += 1
                        else:
                            cyccnt_deltas.append(dc)
                    prev_cyc = c

        dts.sort()
        # Include every batch received between requesting START and delivery of the last measured batch.
        last_rx_ns = max((batch.received_ns for batch in batches), default=pc_start_ns)
        span_s = max(0, last_rx_ns - pc_start_ns) / 1e9
        pc_e2e_rate_hz = (pc_samples / span_s) if span_s > 0 else 0.0
        pc_payload_kib_s = (pc_payload_bytes / span_s / 1024.0) if span_s > 0 else 0.0
        pc_wire_kib_s = (pc_wire_bytes / span_s / 1024.0) if span_s > 0 else 0.0

        pc_summary: dict = {
            "rx_frames": len(batches),
            "rx_samples": pc_samples,
            "rx_payload_bytes": pc_payload_bytes,
            "elapsed_s": round(span_s, 6),
            "avg_batch_bytes": round(pc_payload_bytes / len(batches), 1) if batches else 0.0,
            "frame_seq_gaps": frame_gaps,
            "crc_errors": pc_rx_stats["crc_errors"],
            "queue_drops": pc_rx_stats["queue_drops"],
            "effective_sample_rate_hz": round(pc_e2e_rate_hz, 2),
            "payload_KiB_per_s": round(pc_payload_kib_s, 2),
            "uart_wire_KiB_per_s": round(pc_wire_kib_s, 2),
            "dt_us_p50": _percentile(dts, 0.50),
            "dt_us_p95": _percentile(dts, 0.95),
            "dt_us_p99": _percentile(dts, 0.99),
            "dt_us_max": dts[-1] if dts else 0,
        }
        if cyccnt_idx is not None and cyccnt_deltas:
            cyccnt_deltas.sort()
            pc_summary["stm32_cyccnt_unique_checks"] = len(cyccnt_deltas)
            pc_summary["stm32_cyccnt_stale_reads"] = cyccnt_zero_deltas
            pc_summary["stm32_cyccnt_delta_p50"] = _percentile(cyccnt_deltas, 0.50)
            pc_summary["stm32_cyccnt_delta_p99"] = _percentile(cyccnt_deltas, 0.99)
        result["pc_e2e"] = pc_summary

    return result


def run_benchmark_suite(backend: SerialDapBackend, args) -> dict:
    """Execute the full Near-DAP autonomous sampling & SLE/wired/TCP throughput benchmark suite."""
    transport = "tcp" if args.wifi_host else ("sle" if backend.wireless else "wired")
    report: dict = {
        "port": args.port,
        "transport": transport,
        "wireless": backend.wireless,
        "status": backend.last_status,
        "swd_khz": args.swd_khz,
    }

    if not args.skip_baseline:
        report["baseline_polling"] = measure_baseline_polling(
            backend, addr=args.cyccnt_addr, swd_khz=args.swd_khz, samples=200
        )

    cases: list[dict] = []
    v_cyc = [StreamVar(addr=args.cyccnt_addr, size=4)]
    v_4sram = [StreamVar(addr=args.sram_addr + 4 * i, size=4) for i in range(4)]

    # 1. Real STM32 SWD autonomous timed sampling -> SLE 4M + 2M UART -> PC
    swd_profiles = [
        ("swd_1var_1kHz_u32ts", v_cyc, 1000, False),
        ("swd_1var_5kHz_u32ts", v_cyc, 5000, False),
        ("swd_1var_10kHz_u32ts", v_cyc, 10000, False),
        ("swd_1var_20kHz_u32ts", v_cyc, 20000, False),
        ("swd_1var_24kHz_u32ts", v_cyc, 24000, False),
        ("swd_1var_30kHz_delta16", v_cyc, 30000, True),
        ("swd_4var_5kHz_u32ts", v_4sram, 5000, False),
        ("swd_4var_9kHz_delta16", v_4sram, 9000, True),
    ]
    for name, vars_list, rate_hz, delta_ts in swd_profiles:
        cases.append(
            run_stream_case(
                backend,
                name=name,
                variables=vars_list,
                sample_rate_hz=rate_hz,
                duration_s=args.duration,
                swd_khz=args.swd_khz,
                delta_ts=delta_ts,
                max_batch_bytes=args.batch_bytes,
            )
        )

    # 2. Pure SLE 4M air-throughput ceiling (Host WS63 sink_only=True, no UART bottleneck)
    if backend.wireless:
        v_8synth = [StreamVar(addr=args.sram_addr + 4 * i, size=4) for i in range(8)]
        v_16synth = [StreamVar(addr=args.sram_addr + 4 * i, size=4) for i in range(16)]
        cases.append(
            run_stream_case(
                backend,
                name="sle_air_only_swd_1var_35kHz_u32ts",
                variables=v_cyc,
                sample_rate_hz=35000,
                duration_s=args.duration,
                swd_khz=args.swd_khz,
                delta_ts=False,
                host_sink_only=True,
                max_batch_bytes=args.batch_bytes,
            )
        )
        cases.append(
            run_stream_case(
                backend,
                name="sle_air_only_synth_8var_14kHz_1200B",
                variables=v_8synth,
                sample_rate_hz=14000,
                duration_s=args.duration,
                swd_khz=args.swd_khz,
                delta_ts=False,
                synthetic=True,
                host_sink_only=True,
                max_batch_bytes=args.batch_bytes,
            )
        )
        # Also test SLE connection interval 0x14 (2.50 ms, matching SLE speed demo) for max unidirectional air rate
        orig_intv = backend.last_status["conn_interval"] if backend.last_status else DEFAULT_SLE_INTERVAL
        ok_intv, _ = backend.set_conn_interval(0x14)
        if ok_intv:
            cases.append(
                run_stream_case(
                    backend,
                    name="sle_air_only_synth_16var_8kHz_intv2.5ms_1360B",
                    variables=v_16synth,
                    sample_rate_hz=8000,
                    duration_s=args.duration,
                    swd_khz=args.swd_khz,
                    delta_ts=False,
                    synthetic=True,
                    host_sink_only=True,
                    max_batch_bytes=1360,
                )
            )
            backend.set_conn_interval(orig_intv)

    report["cases"] = cases
    return report


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="PC-side E528H serial port (e.g. COM17)")
    parser.add_argument(
        "--wifi-host",
        "--tcp-host",
        dest="wifi_host",
        help="Target E528H Wi-Fi TCP IP/host or local OpenOcdTcpBridge host (e.g. 127.0.0.1)",
    )
    parser.add_argument(
        "--wifi-port",
        "--tcp-port",
        dest="wifi_port",
        type=int,
        default=4441,
        help="Wi-Fi DAP or local TCP bridge port (default: 4441)",
    )
    parser.add_argument("--wired", action="store_true", help="Benchmark local wired SWD board instead of SLE wireless")
    parser.add_argument("--high-baud", type=int, default=2_000_000, help="Binary UART baud rate (default: 2000000)")
    parser.add_argument(
        "--sle-interval",
        type=lambda v: int(v, 0),
        default=DEFAULT_SLE_INTERVAL,
        help="SLE connection interval in 0.125 ms slots (default: 0x0C = 1.50 ms)",
    )
    parser.add_argument("--swd-khz", type=int, default=8000, help="Target SWD clock in kHz (default: 8000)")
    parser.add_argument("--batch-bytes", type=int, default=BIN_STREAM_DEFAULT_BATCH_BYTES, help="Max batch frame bytes (default: 1200)")
    parser.add_argument("--duration", type=float, default=2.0, help="Seconds per streaming case (default: 2.0)")
    parser.add_argument("--vars", help="Comma-separated addr[:size] list for single-case mode (e.g. 0xE0001004:4)")
    parser.add_argument("--rate-hz", type=int, help="Sample rate in Hz for single-case mode (omit to run full suite)")
    parser.add_argument("--delta-ts", action="store_true", help="Use compact 16-bit microsecond delta timestamps")
    parser.add_argument("--synthetic", action="store_true", help="Synthetic counter mode (skip SWD to test pure SLE+UART)")
    parser.add_argument("--host-sink-only", action="store_true", help="Count SLE RX on Host WS63 without UART forwarding")
    parser.add_argument("--cyccnt-addr", type=lambda v: int(v, 0), default=0xE0001004, help="Live STM32 counter address (default: 0xE0001004 DWT->CYCCNT)")
    parser.add_argument("--sram-addr", type=lambda v: int(v, 0), default=0x20000000, help="Target SRAM base address for multi-var tests (default: 0x20000000)")
    parser.add_argument("--skip-baseline", action="store_true", help="Skip legacy CMSIS-DAP polling baseline")
    parser.add_argument("--verbose", action="store_true", help="Verbose transport logs")
    args = parser.parse_args(argv)
    if not args.port and not args.wifi_host:
        parser.error("Specify either --port (serial/SLE/wired) or --wifi-host/--tcp-host (Wi-Fi or local TCP bridge)")

    with redirect_stdout(sys.stderr), ExitStack() as stack:
        if args.wifi_host:
            backend = WifiTcpDapBackend(args.wifi_host, port=args.wifi_port, verbose=args.verbose)
            endpoint_label = f"{args.wifi_host}:{args.wifi_port}"
        else:
            backend = SerialDapBackend(
                args.port,
                wireless=not args.wired,
                high_baud=args.high_baud,
                sle_interval=args.sle_interval,
                link_wait_s=6.0,
                verbose=args.verbose,
            )
            endpoint_label = args.port

        stack.enter_context(closing(backend))
        if not backend.binary_mode:
            print("Failed to enter binary UART mode.", file=sys.stderr)
            return 1
        if backend.last_status and not backend.last_status.get("stream_supported"):
            print("Board firmware does not advertise autonomous streaming support (bit7=0).", file=sys.stderr)
            return 2

        if args.rate_hz is not None:
            variables = parse_var_spec(args.vars) if args.vars else [StreamVar(addr=args.cyccnt_addr, size=4)]
            report = {
                "endpoint": endpoint_label,
                "transport": "tcp" if args.wifi_host else ("sle" if backend.wireless else "wired"),
                "wireless": backend.wireless,
                "status": backend.last_status,
                "case": run_stream_case(
                    backend,
                    name="custom",
                    variables=variables,
                    sample_rate_hz=args.rate_hz,
                    duration_s=args.duration,
                    swd_khz=args.swd_khz,
                    delta_ts=args.delta_ts,
                    synthetic=args.synthetic,
                    host_sink_only=args.host_sink_only,
                    max_batch_bytes=args.batch_bytes,
                ),
            }
        else:
            report = run_benchmark_suite(backend, args)
            report["endpoint"] = endpoint_label

    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
