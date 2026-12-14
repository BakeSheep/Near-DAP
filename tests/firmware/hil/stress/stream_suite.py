# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Autonomous hardware-timer streaming, inline MEM_OP, keepalive, cycling, and endurance stress (wired & SLE)."""

from __future__ import annotations

import struct
import time
from contextlib import closing
from typing import Any

from near_dap.backends import SerialDapBackend
from near_dap.constants import (
    BIN_CRC_SIZE,
    BIN_HEADER_SIZE,
    BIN_HOST_CTRL_GET_STATS,
    BIN_HOST_CTRL_RESET_STATS,
    BIN_HOST_CTRL_SET_SINK_ONLY,
    STREAM_BATCH_FLAG_FINAL,
    STREAM_FLAG_AUTO_ATTACH,
    STREAM_FLAG_DELTA_TS,
    STREAM_FLAG_KEEP_CONNECTED,
    STREAM_FLAG_SYNTHETIC,
    STREAM_STATUS_BUSY,
    STREAM_STATUS_OK,
    STREAM_STATUS_PARAM_ERR,
    STREAM_SUBCMD_MEM_OP,
    STREAM_SUBCMD_START,
    STREAM_SUBCMD_STOP,
)
from near_dap.protocol import StreamBatch, StreamVar, encode_stream_start_req

from .common import (
    DPIDR_READ,
    Suite,
    TargetLayout,
    detect_expected_dpidr,
    percentile_int,
    swd_connect,
    swd_disconnect,
)


def run_stream_case(
    b: SerialDapBackend,
    *,
    name: str,
    variables: list[StreamVar],
    rate_hz: int,
    duration_s: float = 2.0,
    swd_khz: int = 8000,
    delta_ts: bool = True,
    synthetic: bool = False,
    host_sink_only: bool = False,
    max_batch_bytes: int = 1200,
    max_flush_ms: int = 20,
    keep_connected: bool = False,
    keepalive_ms: int = 0,
    wireless: bool = False,
) -> dict[str, Any]:
    flags = STREAM_FLAG_AUTO_ATTACH
    if delta_ts:
        flags |= STREAM_FLAG_DELTA_TS
    if synthetic:
        flags |= STREAM_FLAG_SYNTHETIC
    if keep_connected:
        flags |= STREAM_FLAG_KEEP_CONNECTED

    if wireless:
        b.stream_host_ctrl(BIN_HOST_CTRL_SET_SINK_ONLY, sink_only=host_sink_only)
    b.stream_host_ctrl(BIN_HOST_CTRL_RESET_STATS)
    pc_start_ns = time.perf_counter_ns()
    # Note: SerialDapBackend.stream_start() resets per-stream RX CRC & queue-drop counters to 0.
    sr = b.stream_start(
        variables,
        rate_hz,
        swd_clock_hz=swd_khz * 1000,
        flags=flags,
        max_batch_bytes=max_batch_bytes,
        max_flush_ms=max_flush_ms,
        keepalive_ms=keepalive_ms,
    )
    sid = sr["session_id"]
    batches: list[StreamBatch] = []
    deadline = time.monotonic() + duration_s
    try:
        if host_sink_only:
            time.sleep(duration_s)
        else:
            while time.monotonic() < deadline:
                rem = max(0.01, min(0.1, deadline - time.monotonic()))
                bt = b.read_stream_batch(timeout_s=rem)
                if bt is not None and bt.session_id == sid:
                    batches.append(bt)
    finally:
        t_stop = time.perf_counter()
        tgt = b.stream_stop()
        stop_ms = (time.perf_counter() - t_stop) * 1000.0

    if not host_sink_only:
        drain_dl = time.monotonic() + (0.30 if wireless else 0.25)
        while time.monotonic() < drain_dl:
            bt = b.read_stream_batch(timeout_s=0.05)
            if bt is None:
                break
            if bt.session_id == sid:
                batches.append(bt)

    host_st = b.stream_host_ctrl(BIN_HOST_CTRL_GET_STATS)
    if wireless and host_sink_only:
        b.stream_host_ctrl(BIN_HOST_CTRL_SET_SINK_ONLY, sink_only=False)
    rx_stats = b.stream_rx_stats

    tgt_span_us = max(0, tgt["last_ts_us"] - tgt["start_ts_us"])
    tgt_eff_hz = (
        (tgt["samples_captured"] - 1) / (tgt_span_us / 1e6)
        if tgt_span_us > 0 and tgt["samples_captured"] > 1
        else 0.0
    )

    metrics: dict[str, Any] = {
        "name": name,
        "req_hz": rate_hz,
        "swd_khz": swd_khz,
        "vars": len(variables),
        "batch_limit": max_batch_bytes,
        "reported_batch_bytes": sr["batch_payload_bytes"],
        "stop_ms": round(stop_ms, 1),
        "tgt_samples": tgt["samples_captured"],
        "tgt_eff_hz": round(tgt_eff_hz, 1),
        "overruns": tgt["samples_dropped_overrun"],
        "batches_built": tgt["batches_built"],
        "batches_sent": tgt["batches_sent"],
        "batches_dropped_tx": tgt["batches_dropped_tx"],
        "swd_errors": tgt["swd_errors"],
        "swd_us_min_avg_max": [tgt["swd_read_us_min"], tgt["swd_read_us_avg"], tgt["swd_read_us_max"]],
        "sle_credit_waits": tgt["sle_credit_waits"],
        "sle_rx_frames": host_st["sle_rx_frames"],
        "sle_rx_seq_gaps": host_st["sle_rx_seq_gaps"],
        "sle_rx_KiB_s": host_st["sle_rx_KiB_per_s"],
        "uart_tx_frames": host_st["uart_tx_frames"],
        "uart_tx_drops": host_st["uart_tx_drops"],
        "pc_crc_errors": rx_stats["crc_errors"],
        "pc_queue_drops": rx_stats["queue_drops"],
    }

    if not host_sink_only:
        pc_samples = 0
        pc_payload_bytes = 0
        pc_wire_bytes = 0
        frame_gaps = 0
        exp_seq = None
        saw_final = False
        dts: list[int] = []
        prev_ts = None
        for bt in batches:
            if bt.flags & STREAM_BATCH_FLAG_FINAL:
                saw_final = True
            if exp_seq is not None and bt.frame_seq != exp_seq:
                frame_gaps += max(0, bt.frame_seq - exp_seq)
            exp_seq = bt.frame_seq + 1
            pc_samples += bt.sample_count
            pc_payload_bytes += bt.raw_len
            pc_wire_bytes += bt.raw_len + BIN_HEADER_SIZE + BIN_CRC_SIZE
            for ts_us, _vals in bt.samples:
                if prev_ts is not None:
                    dts.append(ts_us - prev_ts)
                prev_ts = ts_us
        dts.sort()
        last_rx_ns = max((bt.received_ns for bt in batches), default=pc_start_ns)
        span_s = max(1e-6, (last_rx_ns - pc_start_ns) / 1e9)
        metrics["saw_final"] = saw_final
        metrics["pc_batches"] = len(batches)
        metrics["pc_samples"] = pc_samples
        metrics["pc_e2e_hz"] = round(pc_samples / span_s, 1)
        metrics["pc_net_KiB_s"] = round(pc_payload_bytes / span_s / 1024.0, 2)
        metrics["pc_wire_KiB_s"] = round(pc_wire_bytes / span_s / 1024.0, 2)
        metrics["frame_gaps"] = frame_gaps
        metrics["dt_p50_p95_p99_us"] = [percentile_int(dts, 0.50), percentile_int(dts, 0.95), percentile_int(dts, 0.99)]
        metrics["_batches"] = batches
    return metrics


def _test_boundary_errors(b: SerialDapBackend, suite: Suite, layout: TargetLayout) -> None:
    rsp_idle_stop = b.stream_ctrl_raw(bytes([STREAM_SUBCMD_STOP]))
    rsp_idle_mem = b.stream_ctrl_raw(struct.pack("<BBBBII", STREAM_SUBCMD_MEM_OP, 0, 4, 0, layout.tick_addr, 0))
    bad_zero_vars = b.stream_ctrl_raw(
        struct.pack("<BBBBIIHHHH", STREAM_SUBCMD_START, 1, 0, 0, 1000, 8_000_000, 1200, 20, 0, 0) + b"\x00\x00\x00\x00"
    )
    var1 = struct.pack("<IBBBB", layout.tick_addr, 4, 0, 0, 0)
    bad_rate0 = b.stream_ctrl_raw(
        struct.pack("<BBBBIIHHHH", STREAM_SUBCMD_START, 1, 0, 1, 0, 8_000_000, 1200, 20, 0, 0) + b"\x00\x00\x00\x00" + var1
    )
    bad_rate_hi = b.stream_ctrl_raw(
        struct.pack("<BBBBIIHHHH", STREAM_SUBCMD_START, 1, 0, 1, 100001, 8_000_000, 1200, 20, 0, 0)
        + b"\x00\x00\x00\x00"
        + var1
    )
    bad_batch_lo = b.stream_ctrl_raw(
        struct.pack("<BBBBIIHHHH", STREAM_SUBCMD_START, 1, 0, 1, 1000, 8_000_000, 16, 20, 0, 0)
        + b"\x00\x00\x00\x00"
        + var1
    )
    bad_batch_hi = b.stream_ctrl_raw(
        struct.pack("<BBBBIIHHHH", STREAM_SUBCMD_START, 1, 0, 1, 1000, 8_000_000, 1500, 20, 0, 0)
        + b"\x00\x00\x00\x00"
        + var1
    )

    b.stream_start([StreamVar(layout.tick_addr, 4)], 1000, swd_clock_hz=8_000_000, flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS)
    try:
        dup_req = encode_stream_start_req([StreamVar(layout.tick_addr, 4)], 1000, swd_clock_hz=8_000_000, flags=STREAM_FLAG_AUTO_ATTACH)
        rsp_dup = b.stream_ctrl_raw(dup_req)
    finally:
        b.stream_stop()

    ok = (
        rsp_idle_stop[1] == STREAM_STATUS_OK
        and rsp_idle_mem[1] != STREAM_STATUS_OK
        and bad_zero_vars[1] == STREAM_STATUS_PARAM_ERR
        and bad_rate0[1] == STREAM_STATUS_PARAM_ERR
        and bad_rate_hi[1] == STREAM_STATUS_PARAM_ERR
        and bad_batch_lo[1] == STREAM_STATUS_PARAM_ERR
        and bad_batch_hi[1] == STREAM_STATUS_PARAM_ERR
        and rsp_dup[1] == STREAM_STATUS_BUSY
    )
    suite.record(
        "Stream control boundary & busy guards",
        ok,
        f"idle_stop={rsp_idle_stop[1]}, idle_mem={rsp_idle_mem[1]}, zero_v={bad_zero_vars[1]}, "
        f"r0={bad_rate0[1]}, rhi={bad_rate_hi[1]}, blo={bad_batch_lo[1]}, bhi={bad_batch_hi[1]}, dup_busy={rsp_dup[1]}",
        phase="stream",
    )


def _test_sle_interval_boost_and_mtu(b: SerialDapBackend, suite: Suite, layout: TargetLayout) -> None:
    st0 = b.query_status()
    intv_before = st0["conn_interval"]
    sr = b.stream_start(
        [StreamVar(layout.tick_addr, 4)],
        1000,
        swd_clock_hz=8_000_000,
        flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
        max_batch_bytes=1452,
    )
    time.sleep(0.35)
    st_during = b.query_status()
    b.stream_stop()
    time.sleep(0.25)
    st_after = b.query_status()
    ok = (
        intv_before == 0x0C
        and st_during["conn_interval"] == 0x20
        and st_after["conn_interval"] == 0x0C
        and sr["batch_payload_bytes"] <= (st0["mtu_size"] - 12)
    )
    suite.record(
        "SLE auto stream interval boost (1.50 -> 4.00 -> 1.50 ms) & MTU batch cap",
        ok,
        f"before={intv_before}({st0['conn_interval_ms']}ms), during={st_during['conn_interval']}({st_during['conn_interval_ms']}ms), "
        f"after={st_after['conn_interval']}({st_after['conn_interval_ms']}ms), batch={sr['batch_payload_bytes']}B <= {st0['mtu_size'] - 12}B",
        phase="stream",
    )


def _test_sampling_matrix(
    b: SerialDapBackend,
    suite: Suite,
    layout: TargetLayout,
    *,
    expected_dpidr: int,
    wireless: bool,
    quick: bool,
) -> None:
    tick_var = [StreamVar(layout.tick_addr, 4)]

    def contig(n: int) -> list[StreamVar]:
        return [StreamVar(a, 4) for a in layout.cont_48_addrs[:n]]

    def disc(n: int) -> list[StreamVar]:
        return [StreamVar(a, 4) for a in layout.discrete_48_addrs[:n]]

    dur = 1.2 if quick else (2.5 if wireless else 2.0)

    if wireless:
        m_air = run_stream_case(
            b,
            name="sle_4m_air_ceiling_sink_only",
            variables=contig(16),
            rate_hz=4000,
            duration_s=1.5 if quick else 2.0,
            swd_khz=8000,
            delta_ts=True,
            synthetic=True,
            host_sink_only=True,
            max_batch_bytes=1452,
            wireless=True,
        )
        ok_air = m_air["sle_rx_KiB_s"] >= 200.0 and m_air["sle_rx_seq_gaps"] == 0 and m_air["batches_dropped_tx"] == 0
        suite.record(
            "SLE 4M PHY air ceiling (host_sink_only, synthetic 16u32 @ 4kHz, 1452B)",
            ok_air,
            f"tgt={m_air['tgt_eff_hz']}Hz, SLE_RX={m_air['sle_rx_KiB_s']}KiB/s "
            f"({m_air['sle_rx_frames']}/{m_air['batches_sent']}), sg={m_air['sle_rx_seq_gaps']}, "
            f"tx_drop={m_air['batches_dropped_tx']}, stop={m_air['stop_ms']}ms",
            m_air,
            phase="stream",
        )
        cases = [
            ("sle_synth_16u32_2550Hz_1200B", contig(16), 2550, dur, 8000, True, True, 1200, 20),
            ("sle_synth_16u32_2600Hz_1452B", contig(16), 2600, dur, 8000, True, True, 1452, 20),
            ("sle_1u32_16kHz_8M", tick_var, 16000, dur, 8000, True, False, 1200, 20),
            ("sle_1u32_25kHz_8M", tick_var, 25000, dur, 8000, True, False, 1200, 20),
            ("sle_1u32_32kHz_12M", tick_var, 32000, dur, 12000, True, False, 1200, 20),
            ("sle_4u32_contig_9500Hz_8M", contig(4), 9500, dur, 8000, True, False, 1200, 20),
            ("sle_4u32_disc_9000Hz_8M", disc(4), 9000, dur, 8000, True, False, 1200, 20),
            ("sle_8u32_contig_5000Hz_8M", contig(8), 5000, dur, 8000, True, False, 1200, 20),
            ("sle_8u32_disc_4800Hz_8M", disc(8), 4800, dur, 8000, True, False, 1200, 20),
            ("sle_16u32_contig_2550Hz_1452B_8M", contig(16), 2550, dur, 8000, True, False, 1452, 20),
            ("sle_16u32_disc_2500Hz_1200B_8M", disc(16), 2500, dur, 8000, True, False, 1200, 20),
            ("sle_48u32_contig_850Hz_1452B_8M", contig(48), 850, dur, 8000, True, False, 1452, 20),
            ("sle_48u32_disc_850Hz_1452B_8M", disc(48), 850, dur, 8000, True, False, 1452, 20),
            ("sle_48u32_disc_850Hz_1452B_12M", disc(48), 850, dur, 12000, True, False, 1452, 20),
        ]
    else:
        cases = [
            ("synth_16u32_2500Hz_1200B", contig(16), 2500, dur, 8000, True, True, 1200, 20),
            ("synth_16u32_2600Hz_1452B", contig(16), 2600, dur, 8000, True, True, 1452, 20),
            ("real_1u32_1kHz_8M", tick_var, 1000, min(1.5, dur), 8000, True, False, 1200, 20),
            ("real_1u32_16kHz_absTs_8M", tick_var, 16000, dur, 8000, False, False, 1200, 20),
            ("real_1u32_16kHz_deltaTs_8M", tick_var, 16000, dur, 8000, True, False, 1200, 20),
            ("real_1u32_25kHz_8M", tick_var, 25000, dur, 8000, True, False, 1200, 20),
            ("real_1u32_32kHz_12M", tick_var, 32000, dur, 12000, True, False, 1200, 20),
            ("real_4u32_contig_9500Hz_8M", contig(4), 9500, dur, 8000, True, False, 1200, 20),
            ("real_4u32_disc_9000Hz_8M", disc(4), 9000, dur, 8000, True, False, 1200, 20),
            ("real_8u32_contig_5000Hz_8M", contig(8), 5000, dur, 8000, True, False, 1200, 20),
            ("real_8u32_disc_4800Hz_8M", disc(8), 4800, dur, 8000, True, False, 1200, 20),
            ("real_16u32_contig_2500Hz_1452B_8M", contig(16), 2500, dur, 8000, True, False, 1452, 20),
            ("real_16u32_disc_2400Hz_1200B_8M", disc(16), 2400, dur, 8000, True, False, 1200, 20),
            ("real_48u32_contig_850Hz_1452B_8M", contig(48), 850, dur, 8000, True, False, 1452, 20),
            ("real_48u32_disc_850Hz_1452B_8M", disc(48), 850, dur, 8000, True, False, 1452, 20),
            ("real_48u32_disc_850Hz_1452B_12M", disc(48), 850, dur, 12000, True, False, 1452, 20),
            ("real_1u32_100Hz_64B_5ms_8M", tick_var, 100, 1.0, 8000, True, False, 64, 5),
        ]

    if quick:
        # Keep representative subset spanning synthetic, 1u32 25k/32k, 16u32, 48u32
        keep = {0, 1, 3, 4, 9, 11, 13}
        cases = [c for i, c in enumerate(cases) if i in keep]

    for cname, vs, hz, case_dur, khz, dts, synth, bsz, fl in cases:
        m = run_stream_case(
            b,
            name=cname,
            variables=vs,
            rate_hz=hz,
            duration_s=case_dur,
            swd_khz=khz,
            delta_ts=dts,
            synthetic=synth,
            max_batch_bytes=bsz,
            max_flush_ms=fl,
            wireless=wireless,
        )
        batches = m.pop("_batches")
        data_ok = True
        data_note = ""
        if not synth and vs == tick_var and m["pc_samples"] > 10 and layout.tick_is_ms:
            ticks = [vals[0] for bt in batches for (_ts, vals) in bt.samples]
            delta_tick = (ticks[-1] - ticks[0]) & 0xFFFFFFFF
            mono_bad = sum(1 for i in range(1, len(ticks)) if ((ticks[i] - ticks[i - 1]) & 0xFFFFFFFF) > 500)
            data_ok = delta_tick >= int(case_dur * 600) and mono_bad == 0
            data_note = f", {layout.tick_name}+{delta_tick} mono_bad={mono_bad}"

        passed = (
            m["pc_samples"] > 0
            and m["pc_samples"] == m["tgt_samples"]
            and m["swd_errors"] == 0
            and m["batches_dropped_tx"] == 0
            and (not wireless or m["sle_rx_seq_gaps"] == 0)
            and m["uart_tx_drops"] == 0
            and m["frame_gaps"] == 0
            and m["pc_crc_errors"] == 0
            and data_ok
        )
        suite.record(
            f"Stream {cname}",
            passed,
            f"tgt={m['tgt_eff_hz']}Hz pc={m['pc_e2e_hz']}Hz net={m['pc_net_KiB_s']}KiB/s "
            + (f"sle={m['sle_rx_KiB_s']}KiB/s " if wireless else "")
            + f"swd={m['swd_us_min_avg_max']}us ovr={m['overruns']} "
            f"err(tx={m['batches_dropped_tx']},sg={m['sle_rx_seq_gaps']},ud={m['uart_tx_drops']},"
            f"gap={m['frame_gaps']},crc={m['pc_crc_errors']},swd={m['swd_errors']}) stop={m['stop_ms']}ms{data_note}",
            m,
            phase="stream",
        )

    # Mixed width (1B+1B+2B same-word coalescing + tick + peripheral + DP DPIDR)
    mixed_vars = [
        StreamVar(layout.subwidth_base_addr, 1),
        StreamVar(layout.subwidth_base_addr + 1, 1),
        StreamVar(layout.subwidth_base_addr + 2, 2),
        StreamVar(layout.tick_addr, 4),
        StreamVar(layout.periph_read_addr, 4),
        StreamVar(0x00, 4, is_dp_reg=True),
    ]
    m = run_stream_case(
        b,
        name="sle_mixed_2kHz" if wireless else "mixed_1B_2B_4B_periph_dp_2kHz",
        variables=mixed_vars,
        rate_hz=2000,
        duration_s=1.5,
        swd_khz=8000,
        wireless=wireless,
    )
    batches = m.pop("_batches")
    dp_bad = sum(1 for bt in batches for _ts, vals in bt.samples if vals[5] != expected_dpidr)
    ok_mix = (
        m["pc_samples"] > 1000
        and m["pc_samples"] == m["tgt_samples"]
        and m["swd_errors"] == 0
        and m["batches_dropped_tx"] == 0
        and (not wireless or m["sle_rx_seq_gaps"] == 0)
        and m["uart_tx_drops"] == 0
        and m["frame_gaps"] == 0
        and m["pc_crc_errors"] == 0
        and dp_bad == 0
    )
    suite.record(
        f"{'SLE ' if wireless else ''}Mixed-width coalesced SRAM (1B/1B/2B) + {layout.tick_name} + periph + DPIDR @ 2kHz",
        ok_mix,
        f"samples={m['pc_samples']}/{m['tgt_samples']}, dp_bad={dp_bad}, swd_err={m['swd_errors']}, crc={m['pc_crc_errors']}",
        m,
        phase="stream",
    )


def _test_cycling_mem_op_keepalive_endurance(
    b: SerialDapBackend,
    suite: Suite,
    layout: TargetLayout,
    *,
    expected_dpidr: int,
    wireless: bool,
    endurance_s: float,
    quick: bool,
) -> None:
    prefix = "SLE " if wireless else ""
    n_25k = 5 if quick else (15 if wireless else 20)
    n_48v = 4 if quick else 10

    # 1. Rapid high-rate start/stop cycling + immediate DAP DPIDR check
    ok_25k = 0
    max_s25 = 0.0
    for _ in range(n_25k):
        b.stream_start(
            [StreamVar(layout.tick_addr, 4)],
            25000,
            swd_clock_hz=8_000_000,
            flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
        )
        time.sleep(0.15 if wireless else 0.12)
        t0 = time.perf_counter()
        st = b.stream_stop()
        max_s25 = max(max_s25, (time.perf_counter() - t0) * 1000.0)
        swd_connect(b, 8000)
        dp = b.exchange(DPIDR_READ)
        swd_disconnect(b)
        if st["samples_captured"] > 500 and len(dp) == 7 and int.from_bytes(dp[3:], "little") == expected_dpidr:
            ok_25k += 1

    ok_48 = 0
    max_s48 = 0.0
    vars48 = [StreamVar(a, 4) for a in layout.cont_48_addrs]
    for _ in range(n_48v):
        b.stream_start(
            vars48,
            850,
            swd_clock_hz=8_000_000,
            flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
            max_batch_bytes=1452,
        )
        time.sleep(0.18 if wireless else 0.15)
        t0 = time.perf_counter()
        st = b.stream_stop()
        max_s48 = max(max_s48, (time.perf_counter() - t0) * 1000.0)
        swd_connect(b, 8000)
        dp = b.exchange(DPIDR_READ)
        swd_disconnect(b)
        if st["samples_captured"] > 50 and len(dp) == 7 and int.from_bytes(dp[3:], "little") == expected_dpidr:
            ok_48 += 1

    suite.record(
        f"{prefix}Rapid high-rate stream start/stop cycling ({n_25k}x 25kHz + {n_48v}x 48u32) + immediate DAP",
        ok_25k == n_25k and ok_48 == n_48v,
        f"25kHz={ok_25k}/{n_25k} (max_stop={max_s25:.1f}ms), 48u32={ok_48}/{n_48v} (max_stop={max_s48:.1f}ms)",
        phase="stream",
    )

    # 2. Wired KEEP_CONNECTED ownership retention & release
    if not wireless:
        b.stream_start(
            [StreamVar(layout.tick_addr, 4)],
            1000,
            swd_clock_hz=8_000_000,
            flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS | STREAM_FLAG_KEEP_CONNECTED,
        )
        time.sleep(0.1)
        b.stream_stop()
        st_keep = b.query_status()
        dp_keep = b.exchange(DPIDR_READ)
        b.exchange(b"\x03")
        st_after_disc = b.query_status()

        b.stream_start(
            [StreamVar(layout.tick_addr, 4)],
            1000,
            swd_clock_hz=8_000_000,
            flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
        )
        time.sleep(0.1)
        b.stream_stop()
        st_release = b.query_status()
        ok_keep = (
            st_keep["swd_owner"] == "UART"
            and len(dp_keep) == 7
            and int.from_bytes(dp_keep[3:], "little") == expected_dpidr
            and st_after_disc["swd_owner"] == "NONE"
            and st_release["swd_owner"] == "NONE"
        )
        suite.record(
            "STREAM_FLAG_KEEP_CONNECTED ownership retention & release",
            ok_keep,
            f"keep_owner={st_keep['swd_owner']}, after_disc={st_after_disc['swd_owner']}, normal_owner={st_release['swd_owner']}",
            phase="stream",
        )

    # 3. Inline MEM_OP during live stream + 1B/2B/4B + MPU fault recovery
    n_wr4 = 20 if quick else (50 if wireless else 100)
    rate_mo = 4000 if wireless else 5000
    watch = [StreamVar(layout.tick_addr, 4), StreamVar(layout.inline_write_addr, 4)]
    if layout.echo_changes_addr is not None:
        watch.append(StreamVar(layout.echo_changes_addr, 4))
    watch.extend(StreamVar(a, 4) for a in layout.cont_48_addrs[: (8 - len(watch))])

    b.stream_host_ctrl(BIN_HOST_CTRL_RESET_STATS)
    sr = b.stream_start(
        watch,
        rate_mo,
        swd_clock_hz=8_000_000,
        flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
    )
    sid = sr["session_id"]
    orig_val = None
    wr_ok = 0
    sub_ok = 0
    fault_ok = 0
    post_fault_ok = 0
    post_batches = 0
    ch_first = None
    ch_last = None
    try:
        orig_val = b.stream_mem_read(layout.inline_write_addr, size=4)["value"]
        for i in range(n_wr4):
            v = (0x51EF0000 + i * 29) & 0xFFFFFFFF
            w = b.stream_mem_write(layout.inline_write_addr, v, size=4)
            r = b.stream_mem_read(layout.inline_write_addr, size=4)
            if w["status"] == STREAM_STATUS_OK and r["status"] == STREAM_STATUS_OK and r["value"] == v:
                wr_ok += 1
            while True:
                bt = b.read_stream_batch(timeout_s=0.0)
                if bt is None:
                    break
                if bt.session_id == sid and bt.samples and layout.echo_changes_addr is not None:
                    if ch_first is None:
                        ch_first = bt.samples[0][1][2]
                    ch_last = bt.samples[-1][1][2]

        b.stream_mem_write(layout.inline_write_addr, 0x11223344, size=4)
        w1 = b.stream_mem_write(layout.inline_write_addr, 0xCC, size=1)
        r1 = b.stream_mem_read(layout.inline_write_addr, size=1)
        w2 = b.stream_mem_write(layout.inline_write_addr + 2, 0xFACE, size=2)
        r2 = b.stream_mem_read(layout.inline_write_addr + 2, size=2)
        r4 = b.stream_mem_read(layout.inline_write_addr, size=4)
        if (
            w1["status"] == 0
            and r1["status"] == 0
            and r1["value"] == 0xCC
            and w2["status"] == 0
            and r2["status"] == 0
            and r2["value"] == 0xFACE
            and r4["status"] == 0
            and r4["value"] == 0xFACE33CC
        ):
            sub_ok = 1

        for _ in range(10):
            rf = b.stream_mem_read(layout.mpu_forbidden_addr, size=4)
            if rf["status"] != STREAM_STATUS_OK:
                fault_ok += 1
            rg = b.stream_mem_read(layout.tick_addr, size=4)
            if rg["status"] == STREAM_STATUS_OK:
                post_fault_ok += 1
            while b.read_stream_batch(timeout_s=0.0) is not None:
                pass

        t_end = time.monotonic() + 0.35
        while time.monotonic() < t_end:
            bt = b.read_stream_batch(timeout_s=0.05)
            if bt is not None and bt.session_id == sid:
                post_batches += 1
                if bt.samples and layout.echo_changes_addr is not None:
                    ch_last = bt.samples[-1][1][2]
    finally:
        if orig_val is not None:
            try:
                b.stream_mem_write(layout.inline_write_addr, orig_val, size=4)
            except Exception:
                pass
        tgt = b.stream_stop()

    rx_st = b.stream_rx_stats
    hst = b.stream_host_ctrl(BIN_HOST_CTRL_GET_STATS)
    ch_delta = ((ch_last - ch_first) & 0xFFFFFFFF) if (ch_first is not None and ch_last is not None) else 0
    echo_ok = (ch_delta > 0) if layout.echo_changes_addr is not None else True
    ok_mo = (
        wr_ok == n_wr4
        and sub_ok == 1
        and fault_ok == 10
        and post_fault_ok == 10
        and post_batches >= 5
        and tgt["swd_errors"] == 0
        and tgt["batches_dropped_tx"] == 0
        and (not wireless or hst["sle_rx_seq_gaps"] == 0)
        and hst["uart_tx_drops"] == 0
        and rx_st["crc_errors"] == 0
        and echo_ok
    )
    suite.record(
        f"{prefix}Inline MEM_OP during {rate_mo // 1000}kHz stream ({n_wr4}x R/W, 1B/2B/4B, 10x MPU fault recovery)",
        ok_mo,
        f"wr4={wr_ok}/{n_wr4}, sub={sub_ok}, mpu={fault_ok}/10, post_ok={post_fault_ok}/10, "
        f"post_bt={post_batches}, swd_err={tgt['swd_errors']}, sg={hst['sle_rx_seq_gaps']}, crc={rx_st['crc_errors']}"
        + (f", echo+{ch_delta}" if layout.echo_changes_addr else ""),
        phase="stream",
    )

    # 4. Keepalive auto-stop
    vars4 = [StreamVar(a, 4) for a in layout.cont_48_addrs[:4]]
    sr_ka = b.stream_start(
        vars4,
        1000,
        swd_clock_hz=8_000_000,
        flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
        keepalive_ms=1000,
    )
    sid_ka = sr_ka["session_id"]
    stayed = True
    t_end = time.monotonic() + 1.5
    next_ka = time.monotonic() + 0.35
    while time.monotonic() < t_end:
        b.read_stream_batch(timeout_s=0.05)
        if time.monotonic() >= next_ka:
            if not b.stream_target_stats()["running"]:
                stayed = False
            next_ka = time.monotonic() + 0.35

    saw_final = False
    t_sil = time.monotonic() + (1.8 if wireless else 1.6)
    while time.monotonic() < t_sil:
        bt = b.read_stream_batch(timeout_s=0.05)
        if bt is not None and bt.session_id == sid_ka and (bt.flags & STREAM_BATCH_FLAG_FINAL):
            saw_final = True
            if not wireless:
                break
    st_after = b.stream_target_stats()
    ping_after = b.query_status()
    b.stream_stop()
    ok_ka = stayed and (not st_after["running"]) and (wireless or ping_after["swd_owner"] == "NONE")
    suite.record(
        f"{prefix}Keepalive (1000ms): stays active w/ STATS, auto-stops on silence",
        ok_ka,
        f"stayed_active={stayed}, saw_final={saw_final}, running_after={st_after['running']}, owner_after={ping_after['swd_owner']}",
        phase="stream",
    )

    # 5. Sustained endurance stream
    if endurance_s <= 0:
        return
    vars16 = [StreamVar(layout.tick_addr, 4)] + [StreamVar(a, 4) for a in layout.cont_48_addrs[:15]]
    b.stream_host_ctrl(BIN_HOST_CTRL_RESET_STATS)
    t0_ns = time.perf_counter_ns()
    sr = b.stream_start(
        vars16,
        2000,
        swd_clock_hz=8_000_000,
        flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
        max_batch_bytes=1200,
        max_flush_ms=20,
    )
    sid = sr["session_id"]
    orig_u32 = b.stream_mem_read(layout.inline_write_addr, size=4)["value"]

    batches = 0
    samples = 0
    payload_bytes = 0
    frame_gaps = 0
    exp_seq = None
    mem_ok = 0
    mem_tot = 0
    stats_ok = 0
    tk_first = None
    tk_last = None
    prev_tk = None
    mono_bad = 0

    dl = time.monotonic() + endurance_s
    next_op = time.monotonic() + 1.0
    try:
        while time.monotonic() < dl:
            bt = b.read_stream_batch(timeout_s=0.05)
            if bt is not None and bt.session_id == sid:
                batches += 1
                if exp_seq is not None and bt.frame_seq != exp_seq:
                    frame_gaps += max(0, bt.frame_seq - exp_seq)
                exp_seq = bt.frame_seq + 1
                samples += bt.sample_count
                payload_bytes += bt.raw_len
                for _ts, vals in bt.samples:
                    tk = vals[0]
                    if tk_first is None:
                        tk_first = tk
                    if layout.tick_is_ms and prev_tk is not None and ((tk - prev_tk) & 0xFFFFFFFF) > 500:
                        mono_bad += 1
                    prev_tk = tk
                    tk_last = tk
            if time.monotonic() >= next_op:
                if b.stream_target_stats()["running"]:
                    stats_ok += 1
                mem_tot += 1
                v = (0x51EE0000 + mem_tot) & 0xFFFFFFFF
                w = b.stream_mem_write(layout.inline_write_addr, v, size=4)
                r = b.stream_mem_read(layout.inline_write_addr, size=4)
                if w["status"] == 0 and r["status"] == 0 and r["value"] == v:
                    mem_ok += 1
                next_op += 1.0
    finally:
        try:
            b.stream_mem_write(layout.inline_write_addr, orig_u32, size=4)
        except Exception:
            pass
        t_stop = time.perf_counter()
        tgt = b.stream_stop()
        stop_ms = (time.perf_counter() - t_stop) * 1000.0

    d_dl = time.monotonic() + 0.35
    while time.monotonic() < d_dl:
        bt = b.read_stream_batch(timeout_s=0.05)
        if bt is None:
            break
        if bt.session_id == sid:
            batches += 1
            if exp_seq is not None and bt.frame_seq != exp_seq:
                frame_gaps += max(0, bt.frame_seq - exp_seq)
            exp_seq = bt.frame_seq + 1
            samples += bt.sample_count
            payload_bytes += bt.raw_len

    elapsed_s = (time.perf_counter_ns() - t0_ns) / 1e9
    hst = b.stream_host_ctrl(BIN_HOST_CTRL_GET_STATS)
    rx1 = b.stream_rx_stats
    crc_errs = rx1["crc_errors"]
    q_drops = rx1["queue_drops"]
    tk_adv = ((tk_last - tk_first) & 0xFFFFFFFF) if (tk_first is not None and tk_last is not None) else 0
    tick_ok = (int(endurance_s * 850) <= tk_adv <= int(endurance_s * 1200)) if layout.tick_is_ms else True
    min_samples = int(endurance_s * 1700)

    metrics = {
        "duration_s": round(elapsed_s, 2),
        "batches": batches,
        "samples": samples,
        "tgt_samples": tgt["samples_captured"],
        "payload_MiB": round(payload_bytes / (1024 * 1024), 3),
        "net_KiB_s": round(payload_bytes / elapsed_s / 1024.0, 2),
        "sle_rx_KiB_s": hst["sle_rx_KiB_per_s"],
        "overruns": tgt["samples_dropped_overrun"],
        "batches_dropped_tx": tgt["batches_dropped_tx"],
        "sle_rx_seq_gaps": hst["sle_rx_seq_gaps"],
        "uart_tx_drops": hst["uart_tx_drops"],
        "frame_gaps": frame_gaps,
        "pc_crc_errors": crc_errs,
        "pc_queue_drops": q_drops,
        "swd_errors": tgt["swd_errors"],
        "mem_ok": f"{mem_ok}/{mem_tot}",
        "stats_ok": stats_ok,
        "tick_adv": tk_adv,
        "mono_bad": mono_bad,
        "stop_ms": round(stop_ms, 1),
    }
    ok_end = (
        samples >= min_samples
        and samples == tgt["samples_captured"]
        and tgt["swd_errors"] == 0
        and tgt["batches_dropped_tx"] == 0
        and (not wireless or hst["sle_rx_seq_gaps"] == 0)
        and hst["uart_tx_drops"] == 0
        and frame_gaps == 0
        and crc_errs == 0
        and q_drops == 0
        and mem_ok == mem_tot
        and mono_bad == 0
        and tick_ok
    )
    suite.record(
        f"{prefix}{int(endurance_s)}s sustained endurance stream (16u32 @ 2kHz + STATS + inline MEM_OP)",
        ok_end,
        f"samples={samples}/{tgt['samples_captured']} ({metrics['payload_MiB']}MiB, {metrics['net_KiB_s']}KiB/s), "
        f"ovr={metrics['overruns']}, err(tx={metrics['batches_dropped_tx']},sg={metrics['sle_rx_seq_gaps']},"
        f"ud={metrics['uart_tx_drops']},gap={frame_gaps},crc={crc_errs},swd={metrics['swd_errors']}), "
        f"mem={metrics['mem_ok']}, stop={metrics['stop_ms']}ms",
        metrics,
        phase="stream",
    )


def run_stream_suite(
    port: str,
    suite: Suite,
    layout: TargetLayout,
    *,
    wireless: bool,
    high_baud: int = 2_000_000,
    sle_interval: int = 0,
    endurance_s: float = 30.0,
    quick: bool = False,
) -> None:
    """Run autonomous streaming stress suite in wired or dual-board SLE mode."""
    with closing(
        SerialDapBackend(
            port,
            wireless=wireless,
            high_baud=high_baud,
            sle_interval=sle_interval if wireless else 0,
            link_wait_s=8.0,
        )
    ) as b:
        expected_dpidr = detect_expected_dpidr(b, layout.expected_dpidr, khz=8000)
        if wireless:
            if sle_interval == 0:
                _test_sle_interval_boost_and_mtu(b, suite, layout)
        else:
            _test_boundary_errors(b, suite, layout)

        _test_sampling_matrix(b, suite, layout, expected_dpidr=expected_dpidr, wireless=wireless, quick=quick)
        _test_cycling_mem_op_keepalive_endurance(
            b,
            suite,
            layout,
            expected_dpidr=expected_dpidr,
            wireless=wireless,
            endurance_s=endurance_s,
            quick=quick,
        )
