# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Benchmark acceptance checks. Missing evidence never establishes lossless delivery."""

from __future__ import annotations

from .constants import STREAM_STATUS_OK, STREAM_SUBCMD_START, STREAM_SUBCMD_STOP

RATE_TOLERANCE = 0.01


def stream_control(start: dict, stop: dict) -> dict:
    # Transport errors raise before returning a parsed start/stop reply.
    return {
        "start_subcmd": start.get("subcmd"), "start_status": start.get("status"), "start_sid": start.get("session_id"),
        "stop_subcmd": stop.get("subcmd"), "stop_status": stop.get("status"), "stop_sid": stop.get("session_id"),
        "running": stop.get("running"),
    }


def control_confirmed(ctrl: dict) -> bool:
    return bool(ctrl.get("start_subcmd") == STREAM_SUBCMD_START and ctrl.get("stop_subcmd") == STREAM_SUBCMD_STOP
                and ctrl.get("start_status") == ctrl.get("stop_status") == STREAM_STATUS_OK
                and (ctrl.get("start_sid") or 0) > 0 and ctrl["start_sid"] == ctrl.get("stop_sid")
                and ctrl.get("running") is False)


def assess_stream(case: dict) -> dict:
    """Annotate a complete capture or a partial/error record without imputing absent counters."""
    ctrl = case.get("control") or {}
    tgt = case.get("target") or {}
    host = case.get("host_sle") or {}
    uart = case.get("wired_uart") or {}
    pc = case.get("pc_e2e") or {}
    sink = bool(case.get("host_sink_only"))
    sle = sink or "host_sle" in case or case.get("transport") == "sle"
    wired = "wired_uart" in case or case.get("transport") == "wired"
    receiver = host if sink else pc
    frames = receiver.get("sle_rx_frames" if sink else "rx_frames") or 0
    received = receiver.get("rx_samples") or 0
    elapsed = receiver.get("sle_rx_elapsed_us" if sink else "elapsed_s") or 0
    captured = tgt.get("samples_captured") or 0
    control = control_confirmed(ctrl)
    if sle or wired:
        stats = host if sle else uart
        control = (control and stats.get("session_id") == ctrl.get("start_sid")
                   and stats.get("ring_used") == 0 and stats.get("sink_only") is sink)
    has_samples = received > 0
    if sink:
        # Legacy firmware reports bytes and frames only. It can measure throughput,
        # but the sample-count and boundary checks below still cannot pass.
        has_samples = (host.get("sle_rx_bytes") or 0) > 0 and ("rx_samples" not in host or received > 0)
    valid = bool(control and not case.get("error") and captured > 0 and frames > 0 and elapsed > 0 and has_samples)

    # The batch header has 32-bit sequence and sample index fields, unlike the outer SLE tag.
    checks = {
        "samples": captured > 0 and received == captured,
        "frame_bounds": frames > 0 and receiver.get("first_frame_seq") == 0
                        and receiver.get("last_frame_seq") == ((frames - 1) & 0xFFFFFFFF),
        "sample_bounds": receiver.get("first_sample_idx") == 0 and receiver.get("end_sample_idx") == captured,
        "continuity": receiver.get("discontinuities") == 0,
        "batches": tgt.get("batches_built") == tgt.get("batches_sent") == frames,
        "target_errors": tgt.get("batches_dropped_tx") == tgt.get("swd_errors") == 0,
    }
    if sle:
        checks["sle"] = host.get("sle_rx_frames") == frames and host.get("sle_rx_seq_gaps") == 0
    if not sink:
        checks["receiver"] = pc.get("frame_seq_gaps") == pc.get("crc_errors") == pc.get("queue_drops") == 0
        if sle or wired:
            checks["uart"] = stats.get("uart_tx_drops") == 0 and stats.get("uart_tx_frames") == frames

    requested = case.get("requested_rate_hz") or 0
    duration = case.get("duration_s") or 0
    first, last = tgt.get("start_ts_us"), tgt.get("last_ts_us")
    span = (last - first) / 1e6 if first is not None and last is not None and last > first else 0
    hz = (captured - 1) / span if captured > 1 and span > 0 else 0
    # A finite capture contains N-1 intervals for N samples.
    timing_checks = {
        "duration": requested > 0 and duration > 0 and span > 0 and span + 1 / requested >= duration,
        "overrun": tgt.get("samples_dropped_overrun") == 0,
        "rate": requested > 0 and hz > 0 and abs(hz - requested) <= requested * RATE_TOLERANCE,
    }
    timing_failures = [key for key, passed in timing_checks.items() if not passed]
    timing = not timing_failures
    if not control:
        started = (ctrl.get("start_subcmd") == STREAM_SUBCMD_START and ctrl.get("start_status") == STREAM_STATUS_OK
                   and (ctrl.get("start_sid") or 0) > 0)
        stage = "stop" if started else "start"
        if control_confirmed(ctrl):
            stage = "drain"
        case.setdefault("error_stage", stage if ctrl else "capture")
    elif not valid:
        case.setdefault("error_stage", "capture")
    failed = [key for key, passed in checks.items() if not passed]
    delivery = valid and not failed
    case.update(control_ok=control, valid_result=valid, delivery_ok=delivery,
                delivery_failures=failed, timing_ok=timing, timing_failures=timing_failures, rate_tolerance=RATE_TOLERANCE,
                zero_loss=delivery and timing)
    return case


def assess_router_report(report: dict) -> dict:
    for row in report.get("sampling", {}).get("cases", []):
        assess_stream(row)
    if "burnin_45s" in report:
        assess_stream(report["burnin_45s"])
    return report
