# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Targeted dual-board SLE hardware regression suite for Bug SLE-1, SLE-2, and SLE-3."""

from __future__ import annotations

import time
from contextlib import closing

from near_dap.backends import SerialDapBackend
from near_dap.constants import (
    BIN_HOST_CTRL_GET_STATS,
    BIN_HOST_CTRL_RESET_STATS,
    STREAM_FLAG_AUTO_ATTACH,
    STREAM_FLAG_DELTA_TS,
    STREAM_FLAG_SYNTHETIC,
)
from near_dap.protocol import StreamVar

from .common import Suite, TargetLayout


def run_sle_regression_suite(
    port: str,
    suite: Suite,
    layout: TargetLayout,
    *,
    high_baud: int = 2_000_000,
    cycles_explicit: int = 50,
    cycles_with_dap: int = 50,
    cycles_zero_pause: int = 30,
    quick: bool = False,
) -> None:
    """Run targeted SLE-1/SLE-2/SLE-3 regression probes on dual-board SLE hardware.

    Probes:
      1. PROBE A (Bug SLE-2): Force SLE TX ACB credit exhaustion (792 KiB/s synthetic @ 4.00 ms)
         and verify Target does not busy-spin (`sle_credit_waits/s < 5000`) and drops 0 batches.
      2. PROBE B (Bug SLE-1/2/3): 6x back-to-back 25 kHz cycling under default `sle_interval=0`,
         asserting zero mid-stream `32->12` downgrades and zero timeouts.
      3. Back-to-back A/B stress (`exact-fault`): explicit `SET_INTV(0x20/0x0C)`, `sle_interval=0`
         with interleaved SLE `DAP_Info`, and `sle_interval=0` with `0 ms` pause.
      4. Cross-rate mixed sweep (`drop66`): 5 representative rates across `(intv=0, pause=0s)`,
         `(intv=0, pause=0.35s)`, and `(intv=0x20, pause=0s)` verifying `12->32->12` transitions
         and exact zero-drop delivery (`built == sent == sle_rx == pc_bt`, `drop=0, cw=0, crc=0`).
    """
    v1 = [StreamVar(layout.tick_addr, 4)]
    v16 = [StreamVar(a, 4) for a in layout.cont_48_addrs[:16]]

    if quick:
        cycles_explicit = min(cycles_explicit, 10)
        cycles_with_dap = min(cycles_with_dap, 10)
        cycles_zero_pause = min(cycles_zero_pause, 10)

    # 1. PROBE A (Bug SLE-2): SLE TX ACB credit exhaustion
    with closing(SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=0x20, link_wait_s=8.0)) as b:
        b.stream_host_ctrl(BIN_HOST_CTRL_RESET_STATS)
        b.stream_start(
            v16,
            12000,
            swd_clock_hz=8_000_000,
            flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS | STREAM_FLAG_SYNTHETIC,
            max_batch_bytes=1452,
        )
        t0 = time.monotonic()
        time.sleep(0.5)
        dt = max(1e-3, time.monotonic() - t0)
        tgt = b.stream_stop()
        b.drain_stream_batches()
        hst = b.stream_host_ctrl(BIN_HOST_CTRL_GET_STATS)
        cw = tgt["sle_credit_waits"]
        cw_rate = cw / dt
        ok_a = tgt["batches_sent"] > 50 and tgt["batches_dropped_tx"] == 0 and cw_rate < 5000.0
        suite.record(
            "SLE-2 regression PROBE A: TX ACB credit exhaustion (792 KiB/s @ 4.00ms, no busy-spin)",
            ok_a,
            f"built={tgt['batches_built']}, sent={tgt['batches_sent']}, drop={tgt['batches_dropped_tx']}, "
            f"cw={cw} ({cw_rate:.0f}/s), sle_rx={hst['sle_rx_frames']}, uart_drop={hst['uart_tx_drops']}",
            {
                "duration_s": round(dt, 2),
                "batches_built": tgt["batches_built"],
                "batches_sent": tgt["batches_sent"],
                "batches_dropped_tx": tgt["batches_dropped_tx"],
                "sle_credit_waits": cw,
                "cw_per_s": round(cw_rate, 1),
            },
            phase="sle-reg",
        )

    time.sleep(0.3)

    # 2. PROBE B (Bug SLE-1/2/3): 6x rapid 25 kHz cycling under default sle_interval=0
    with closing(SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=0, link_wait_s=8.0)) as b:
        ok_cyc = 0
        intv_downgrades = 0
        fail_detail = "none"
        for i in range(6):
            st_pre = b.query_status()
            try:
                b.stream_start(
                    v1,
                    25000,
                    swd_clock_hz=8_000_000,
                    flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
                    max_batch_bytes=1200,
                )
                time.sleep(0.15)
                st_mid = b.query_status()
                if st_pre["conn_interval"] == 32 and st_mid["conn_interval"] == 12:
                    intv_downgrades += 1
                if st_mid["conn_interval"] != 32:
                    intv_downgrades += 1
                b.stream_stop()
                b.drain_stream_batches()
                ok_cyc += 1
            except Exception as exc:
                fail_detail = f"cyc {i + 1}: {type(exc).__name__}: {exc}"
                break
        suite.record(
            "SLE-1/2/3 regression PROBE B: 6x back-to-back 25kHz cycling (sle_interval=0)",
            ok_cyc == 6 and intv_downgrades == 0,
            f"ok={ok_cyc}/6, intv_anomalies={intv_downgrades}, err={fail_detail}",
            phase="sle-reg",
        )

    # 3. High-repetition back-to-back A/B stress (exact-fault)
    time.sleep(0.2)
    with closing(SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=0x0C, link_wait_s=8.0)) as b:
        ok_exp = 0
        exp_err = ""
        for i in range(cycles_explicit):
            r1, s1 = b.set_conn_interval(0x20)
            try:
                b.stream_start(
                    v1,
                    25000,
                    swd_clock_hz=8_000_000,
                    flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
                    max_batch_bytes=1200,
                )
            except Exception as exc:
                exp_err = f"iter {i + 1}: {exc}"
                break
            time.sleep(0.06)
            b.stream_stop()
            b.drain_stream_batches()
            r2, s2 = b.set_conn_interval(0x0C)
            if r1 and r2 and s1["conn_interval"] == 32 and s2["conn_interval"] == 12:
                ok_exp += 1
        suite.record(
            f"SLE-1 regression: {cycles_explicit}x explicit SET_INTV(0x20/0x0C) stream cycling (0ms pause)",
            ok_exp == cycles_explicit,
            f"ok={ok_exp}/{cycles_explicit}" + (f", err={exp_err}" if exp_err else ""),
            phase="sle-reg",
        )

    time.sleep(0.2)
    with closing(SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=0, link_wait_s=8.0)) as b:
        ok_dap = 0
        dap_err = ""
        for i in range(cycles_with_dap):
            try:
                b.stream_start(
                    v1,
                    25000,
                    swd_clock_hz=8_000_000,
                    flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
                    max_batch_bytes=1200,
                )
            except Exception as exc:
                dap_err = f"iter {i + 1}: {exc}"
                break
            time.sleep(0.06)
            b.stream_stop()
            b.drain_stream_batches()
            info = b.exchange(b"\x00\x02")
            if b"E528H" in info:
                ok_dap += 1
        suite.record(
            f"SLE-1/3 regression: {cycles_with_dap}x sle_interval=0 cycling w/ interleaved SLE DAP_Info",
            ok_dap == cycles_with_dap,
            f"ok={ok_dap}/{cycles_with_dap}" + (f", err={dap_err}" if dap_err else ""),
            phase="sle-reg",
        )

    time.sleep(0.2)
    with closing(SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=0, link_wait_s=8.0)) as b:
        ok_zero = 0
        zero_err = ""
        for i in range(cycles_zero_pause):
            try:
                b.stream_start(
                    v1,
                    25000,
                    swd_clock_hz=8_000_000,
                    flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
                    max_batch_bytes=1200,
                )
            except Exception as exc:
                zero_err = f"iter {i + 1}: {exc}"
                break
            time.sleep(0.06)
            b.stream_stop()
            b.drain_stream_batches()
            ok_zero += 1
        suite.record(
            f"SLE-1/3 regression: {cycles_zero_pause}x sle_interval=0 cycling w/ 0ms pause",
            ok_zero == cycles_zero_pause,
            f"ok={ok_zero}/{cycles_zero_pause}" + (f", err={zero_err}" if zero_err else ""),
            phase="sle-reg",
        )

    # 4. Mixed-rate sweep across (intv=0, pause=0s), (intv=0, pause=0.35s), (intv=0x20, pause=0s)
    sweep_cases = [
        ("synth_2550_1200", v16, 2550, 1200, True),
        ("synth_2600_1452", v16, 2600, 1452, True),
        ("real_16k_1200", v1, 16000, 1200, False),
        ("real_25k_1200", v1, 25000, 1200, False),
        ("real_16u32_2550_1452", v16, 2550, 1452, False),
    ]
    if quick:
        sweep_cases = sweep_cases[:3]

    for sle_intv, pause_s in ((0, 0.0), (0, 0.35), (0x20, 0.0)):
        time.sleep(0.2)
        block_ok = 0
        details = []
        with closing(
            SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=sle_intv, link_wait_s=8.0)
        ) as b:
            for idx, (label, vs, hz, bsz, synth) in enumerate(sweep_cases):
                if pause_s > 0 and idx > 0:
                    time.sleep(pause_s)
                st0 = b.query_status()
                b.stream_host_ctrl(BIN_HOST_CTRL_RESET_STATS)
                flags = STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS | (STREAM_FLAG_SYNTHETIC if synth else 0)
                sr = b.stream_start(vs, hz, swd_clock_hz=8_000_000, flags=flags, max_batch_bytes=bsz)
                time.sleep(0.25)
                st_mid = b.query_status()
                batches = 0
                dl = time.monotonic() + (0.65 if quick else 1.25)
                while time.monotonic() < dl:
                    bt = b.read_stream_batch(timeout_s=0.05)
                    if bt is not None and bt.session_id == sr["session_id"]:
                        batches += 1
                tgt = b.stream_stop()
                while b.read_stream_batch(timeout_s=0.05) is not None:
                    batches += 1
                hst = b.stream_host_ctrl(BIN_HOST_CTRL_GET_STATS)
                st1 = b.query_status()
                crc = b.stream_rx_stats["crc_errors"]
                exp_intv = (12, 32, 12) if sle_intv == 0 else (32, 32, 32)
                got_intv = (st0["conn_interval"], st_mid["conn_interval"], st1["conn_interval"])
                item_ok = (
                    got_intv == exp_intv
                    and tgt["batches_built"] > 0
                    and tgt["batches_built"] == tgt["batches_sent"] == hst["sle_rx_frames"] == batches
                    and tgt["batches_dropped_tx"] == 0
                    and tgt["sle_credit_waits"] == 0
                    and crc == 0
                )
                if item_ok:
                    block_ok += 1
                details.append(
                    f"{label}({got_intv[0]}->{got_intv[1]}->{got_intv[2]}, "
                    f"{batches}/{tgt['batches_built']}, d={tgt['batches_dropped_tx']}, cw={tgt['sle_credit_waits']}, crc={crc})"
                )
        suite.record(
            f"SLE-1/2/3 mixed-rate sweep (sle_interval={sle_intv}, pause={pause_s}s)",
            block_ok == len(sweep_cases),
            f"ok={block_ok}/{len(sweep_cases)}; " + "; ".join(details),
            phase="sle-reg",
        )
