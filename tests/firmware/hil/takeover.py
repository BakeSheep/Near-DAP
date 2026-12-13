#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Hardware-in-the-loop takeover benchmark for Near-DAP wired preemption of SLE/Wi-Fi streams."""

from __future__ import annotations

import argparse
import json
import pathlib
import struct
import sys
import time
from typing import Any

_REPO_ROOT = pathlib.Path(__file__).resolve().parents[3]
_HOST_DIR = str(_REPO_ROOT / "host")
if _HOST_DIR not in sys.path:
    sys.path.insert(0, _HOST_DIR)

from near_dap.backends import SerialDapBackend, WifiTcpDapBackend  # noqa: E402
from near_dap.constants import (  # noqa: E402
    STREAM_FLAG_AUTO_ATTACH,
    STREAM_FLAG_DELTA_TS,
    STREAM_FLAG_KEEP_CONNECTED,
)
from near_dap.protocol import StreamVar  # noqa: E402

DPIDR_READ = bytes((0x05, 0x00, 0x01, 0x02))
DAP_CONNECT_SWD = bytes((0x02, 0x01))
DAP_DISCONNECT = bytes((0x03,))
SWD_CONF_DEFAULT = bytes((0x13, 0x00))
SWJ_SEQUENCES = (b"\xff" * 7, b"\x9e\xe7", b"\xff" * 7 + b"\x00")


def _percentile(sorted_vals: list[float], pct: float) -> float:
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return round(sorted_vals[0], 3)
    idx = (len(sorted_vals) - 1) * pct
    lo = int(idx)
    hi = min(len(sorted_vals) - 1, lo + 1)
    frac = idx - lo
    return round(sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac, 3)


def _read_dpidr_wired(backend: SerialDapBackend, swd_khz: int) -> tuple[float, str]:
    t_connect = time.perf_counter()
    rsp = backend.exchange(DAP_CONNECT_SWD)
    if rsp != b"\x02\x01":
        raise RuntimeError(f"DAP_Connect rejected: {rsp.hex(' ')}")
    clk_rsp = backend.exchange(struct.pack("<BI", 0x11, swd_khz * 1000))
    if clk_rsp != b"\x11\x00":
        raise RuntimeError(f"DAP_SWJ_Clock failed: {clk_rsp.hex(' ')}")
    cfg_rsp = backend.exchange(SWD_CONF_DEFAULT)
    if cfg_rsp != b"\x13\x00":
        raise RuntimeError(f"DAP_SWD_Configure failed: {cfg_rsp.hex(' ')}")
    for seq in SWJ_SEQUENCES:
        s_rsp = backend.exchange(bytes((0x12, len(seq) * 8)) + seq)
        if s_rsp != b"\x12\x00":
            raise RuntimeError(f"DAP_SWJ_Sequence failed: {s_rsp.hex(' ')}")
    dp_rsp = backend.exchange(DPIDR_READ)
    elapsed_ms = (time.perf_counter() - t_connect) * 1000.0
    if len(dp_rsp) != 7 or dp_rsp[:3] != b"\x05\x01\x01" or dp_rsp[3:] in (b"\x00" * 4, b"\xff" * 4):
        raise RuntimeError(f"Invalid DPIDR reply: {dp_rsp.hex(' ')}")
    dpidr = f"0x{int.from_bytes(dp_rsp[3:], 'little'):08X}"
    return elapsed_ms, dpidr


def _open_stream_backend(args: argparse.Namespace) -> SerialDapBackend | WifiTcpDapBackend:
    if args.mode == "wifi":
        if not args.wifi_host:
            raise ValueError("--wifi-host is required when --mode wifi")
        return WifiTcpDapBackend(args.wifi_host, port=args.wifi_port)
    if not args.sle_port:
        raise ValueError("--sle-port is required when --mode sle")
    return SerialDapBackend(args.sle_port, wireless=True, high_baud=args.sle_baud)


def run_takeover(args: argparse.Namespace) -> dict[str, Any]:
    stream_backend = _open_stream_backend(args)
    stream_vars = [StreamVar(args.var_addr, args.var_size)]
    stream_flags = STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS
    if args.keep_connected:
        stream_flags |= STREAM_FLAG_KEEP_CONNECTED

    new_session_ms: list[float] = []
    connect_ms: list[float] = []
    failures: list[dict[str, Any]] = []
    drop_counts: list[int] = []
    dpidrs: set[str] = set()

    try:
        for idx in range(args.iterations):
            stream_backend.stream_start(
                stream_vars,
                args.rate_hz,
                swd_clock_hz=args.swd_khz * 1000,
                flags=stream_flags,
                max_batch_bytes=args.max_batch_bytes,
                max_flush_ms=args.max_flush_ms,
            )
            time.sleep(args.warmup_s)
            if args.congested:
                # Let stream batches accumulate in the link queue before preemption.
                time.sleep(args.congest_s)

            t_session_start = time.perf_counter()
            wired: SerialDapBackend | None = None
            try:
                wired = SerialDapBackend(
                    args.wired_port,
                    wireless=False,
                    high_baud=args.wired_baud,
                )
                c_ms, dpidr = _read_dpidr_wired(wired, args.swd_khz)
                total_ms = (time.perf_counter() - t_session_start) * 1000.0
                new_session_ms.append(total_ms)
                connect_ms.append(c_ms)
                dpidrs.add(dpidr)
            except Exception as exc:  # noqa: BLE001
                failures.append({"iteration": idx, "error": str(exc)})
            finally:
                if wired is not None:
                    try:
                        wired.exchange(DAP_DISCONNECT)
                    except Exception:  # noqa: BLE001
                        pass
                    wired.close()

            try:
                stats = stream_backend.stream_target_stats()
                drop_counts.append(int(stats.get("batches_dropped_tx", 0)))
            except Exception:  # noqa: BLE001
                pass

            if args.settle_s > 0:
                time.sleep(args.settle_s)
    finally:
        try:
            stream_backend.stream_stop()
        except Exception:  # noqa: BLE001
            pass
        stream_backend.close()

    ns_sorted = sorted(new_session_ms)
    cn_sorted = sorted(connect_ms)
    return {
        "mode": args.mode,
        "queue_state": "congested" if args.congested else "idle",
        "iterations": args.iterations,
        "succeeded": len(connect_ms),
        "failed": len(failures),
        "dpidrs": sorted(dpidrs),
        "new_session_to_dpidr_ms": {
            "p50": _percentile(ns_sorted, 0.50),
            "p95": _percentile(ns_sorted, 0.95),
            "max": round(ns_sorted[-1], 3) if ns_sorted else 0.0,
            "samples": [round(v, 3) for v in new_session_ms],
        },
        "connect_to_dpidr_ms": {
            "p50": _percentile(cn_sorted, 0.50),
            "p95": _percentile(cn_sorted, 0.95),
            "max": round(cn_sorted[-1], 3) if cn_sorted else 0.0,
            "samples": [round(v, 3) for v in connect_ms],
        },
        "stream_drop_counts": drop_counts,
        "failures": failures,
    }


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("sle", "wifi"), required=True, help="Background streaming transport")
    parser.add_argument("--wired-port", required=True, help="Wired E528H target COM port")
    parser.add_argument("--wired-baud", type=int, default=2000000, help="Wired binary baud rate")
    parser.add_argument("--sle-port", help="SLE host E528H COM port (when --mode sle)")
    parser.add_argument("--sle-baud", type=int, default=2000000, help="SLE host binary baud rate")
    parser.add_argument("--wifi-host", help="Wi-Fi target IPv4 (when --mode wifi)")
    parser.add_argument("--wifi-port", type=int, default=4441, help="Wi-Fi TCP port")
    parser.add_argument("--var-addr", type=lambda v: int(v, 0), default=0x20000000, help="Target SRAM address to sample")
    parser.add_argument("--var-size", type=int, choices=(1, 2, 4), default=4, help="Variable width in bytes")
    parser.add_argument("--rate-hz", type=int, default=10000, help="Background stream rate in Hz")
    parser.add_argument("--swd-khz", type=int, default=8000, help="Requested SWD clock in kHz")
    parser.add_argument("--max-batch-bytes", type=int, default=1200, help="Stream batch payload size")
    parser.add_argument("--max-flush-ms", type=int, default=20, help="Stream max flush interval")
    parser.add_argument("--iterations", type=int, default=100, help="Number of takeover cycles")
    parser.add_argument("--warmup-s", type=float, default=0.15, help="Stream warmup duration before preemption")
    parser.add_argument("--congested", action="store_true", help="Test congested queue takeover condition")
    parser.add_argument("--congest-s", type=float, default=0.25, help="Extra queue fill wait when --congested")
    parser.add_argument("--settle-s", type=float, default=0.10, help="Delay between iterations")
    parser.add_argument("--keep-connected", action="store_true", help="Enable STREAM_FLAG_KEEP_CONNECTED on stream")
    parser.add_argument("--output", help="Optional path to write JSON report")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    report = run_takeover(args)
    encoded = json.dumps(report, indent=2)
    if args.output:
        pathlib.Path(args.output).write_text(encoded + "\n", encoding="utf-8")
    print(encoded)
    return 0 if report["failed"] == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
