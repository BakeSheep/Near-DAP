# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""CMSIS-DAP v2.1.2 edge-case, async abort, Fast-R4 pipeline, and MEM-AP R/W stress suites (wired & SLE)."""

from __future__ import annotations

import os
import struct
import time
from collections import Counter
from contextlib import closing
from typing import Optional

from near_dap.backends import SerialDapBackend
from near_dap.constants import (
    BIN_CMD_DAP_SLE,
    BIN_CMD_EXIT_BIN,
    BIN_CMD_NEW_SESSION,
    BIN_STREAM_MAX_PAYLOAD,
)
from near_dap.protocol import encode_bin_frame, pop_bin_frame
from near_dap.serial_win32 import Win32SerialPort

from .common import (
    CAPTURE_DPIDR,
    DPIDR_READ,
    Suite,
    TargetLayout,
    at_cmd,
    detect_expected_dpidr,
    mem_ap_init,
    mem_read_words,
    mem_write_words_block,
    mem_write_words_single,
    set_sle_interval,
    sha256_short,
    swd_connect,
    swd_disconnect,
    swd_line_reset,
    swd_parity,
)


def _run_dap_edge_cases(
    b: SerialDapBackend,
    suite: Suite,
    *,
    expected_dpidr: int,
    wireless: bool,
) -> None:
    prefix = "SLE " if wireless else ""
    expected_dp_rsp = b"\x05\x01\x01" + struct.pack("<I", expected_dpidr)

    if not wireless:
        infos = {iid: b.exchange(bytes([0x00, iid])) for iid in (1, 2, 3, 4, 9, 0xF0, 0xF1, 0xFE, 0xFF)}
        ts_clk = struct.unpack_from("<I", infos[0xF1], 2)[0] if len(infos[0xF1]) == 6 else 0
        pkt_sz = struct.unpack_from("<H", infos[0xFF], 2)[0] if len(infos[0xFF]) == 4 else 0
        pkt_cnt = infos[0xFE][2] if len(infos[0xFE]) == 3 else 0
        caps = infos[0xF0][2] if len(infos[0xF0]) >= 3 else 0
        ok_info = (
            b"Near-DAP" in infos[1]
            and b"E528H CMSIS-DAP" in infos[2]
            and b"NEARDAP-" in infos[3]
            and b"2.1.2" in infos[4]
            and b"Near-DAP" in infos[9]
            and ts_clk == 1_000_000
            and pkt_sz == 1024
            and pkt_cnt == 6
            and (caps & 0x31) == 0x31
        )
        suite.record(
            "DAP_Info full matrix (Fast-R4, 1MHz ts, 1024B x 6, SWD+Atomic+SWDSeq)",
            ok_info,
            f"ts={ts_clk}, pkt={pkt_sz}x{pkt_cnt}, caps=0x{caps:02X}",
            phase="dap",
        )

    swd_connect(b, 4000 if wireless else 1000)
    try:
        if not wireless:
            bad_clks = {hz: b.exchange(struct.pack("<BI", 0x11, hz)) for hz in (0, 1, 500, 999)}
            good_clks = {
                hz: b.exchange(struct.pack("<BI", 0x11, hz))
                for hz in (1000, 100_000, 500_000, 2_000_000, 4_000_000, 8_000_000, 12_000_000)
            }
            bad_rej = sum(v == b"\x11\xff" for v in bad_clks.values())
            good_ok = sum(v == b"\x11\x00" for v in good_clks.values())
            ok_clk = bad_rej == len(bad_clks) and good_ok == len(good_clks)
            suite.record(
                "DAP_SWJ_Clock 1000 Hz floor guard (FW-H9)",
                ok_clk,
                f"bad_rej={bad_rej}/{len(bad_clks)}, good_ok={good_ok}/{len(good_clks)}",
                phase="dap",
            )

            t0 = time.perf_counter()
            d1 = b.exchange(struct.pack("<BH", 0x09, 100))
            t1 = time.perf_counter()
            d2 = b.exchange(struct.pack("<BH", 0x09, 5000))
            t2 = time.perf_counter()
            d2_ms = (t2 - t1) * 1000.0
            suite.record(
                "DAP_Delay (100us + 5000us non-blocking RTOS yield)",
                d1 == b"\x09\x00" and d2 == b"\x09\x00" and 4.0 <= d2_ms <= 60.0,
                f"100us={(t1 - t0) * 1000:.2f}ms, 5000us={d2_ms:.2f}ms",
                phase="dap",
            )

            swd_connect(b, 4000)
            ts_list = []
            ts_ok = True
            for _ in range(20):
                r = b.exchange(bytes([0x05, 0, 1, 0x82]))
                if len(r) != 11 or r[:3] != b"\x05\x01\x01":
                    ts_ok = False
                    break
                ts, val = struct.unpack_from("<II", r, 3)
                if val != expected_dpidr:
                    ts_ok = False
                    break
                ts_list.append(ts)
            deltas = [(ts_list[i] - ts_list[i - 1]) & 0xFFFFFFFF for i in range(1, len(ts_list))]
            mono = all(0 < d < 500_000 for d in deltas)
            suite.record(
                "DAP_Transfer TIMESTAMP (20x monotonic 1MHz)",
                ts_ok and mono,
                f"count={len(ts_list)}, dt_us min/max={min(deltas) if deltas else 0}/{max(deltas) if deltas else 0}",
                phase="dap",
            )

        # CRIT-01 response capacity guards
        r_255 = b.exchange(bytes([0x05, 0, 255]) + bytes([0x02]) * 255)
        r_ts127 = b.exchange(bytes([0x05, 0, 127]) + bytes([0x82]) * 127)
        r_ts128 = b.exchange(bytes([0x05, 0, 128]) + bytes([0x82]) * 128)
        r_crit01 = b.exchange(bytes([0x05, 0, 255]) + bytes([0xA2]) * 255)
        r_blk255 = b.exchange(struct.pack("<BBHB", 0x06, 0, 255, 0x02))
        r_blk256 = b.exchange(struct.pack("<BBHB", 0x06, 0, 256, 0x02))
        r_exec = b.exchange(bytes([0x7F, 2]) + b"\x00\x09" + DPIDR_READ)
        r_queue = b.exchange(bytes([0x7E, 1, 0x00, 0x02]))
        post_ok = b.exchange(DPIDR_READ) == expected_dp_rsp
        ok_crit = (
            len(r_255) == 1023
            and r_255[:3] == b"\x05\xff\x01"
            and len(r_ts127) == 1019
            and r_ts127[:3] == b"\x05\x7f\x01"
            and r_ts128 == b"\xff"
            and r_crit01 == b"\xff"
            and len(r_blk255) == 1024
            and r_blk255[:4] == struct.pack("<BHB", 0x06, 255, 1)
            and r_blk256 == b"\xff"
            and r_exec[:2] == b"\x7f\x02"
            and r_exec.endswith(expected_dp_rsp)
            and r_queue == b"\xff"
            and post_ok
        )
        suite.record(
            f"{prefix}CRIT-01 guards (255R, 127/128 TS, 255 0xA2, 255/256W), Execute & QueueCommands",
            ok_crit,
            f"255R={len(r_255)}, ts127={len(r_ts127)}, rej128={r_ts128.hex()}, "
            f"crit01={r_crit01.hex()}, blk255={len(r_blk255)}, blk256={r_blk256.hex()}",
            phase="dap",
        )

        if not wireless:
            # FW-M2 MATCH_VALUE mismatch vs hit
            b.exchange(struct.pack("<BBHH", 0x04, 2, 100, 5))
            r_mis = b.exchange(
                bytes([0x05, 0, 2, 0x20]) + struct.pack("<I", 0xFFFFFFFF) + bytes([0x12]) + struct.pack("<I", 0xDEADBEEF)
            )
            r_hit = b.exchange(
                bytes([0x05, 0, 2, 0x20])
                + struct.pack("<I", 0xFFFFFFFF)
                + bytes([0x12])
                + struct.pack("<I", expected_dpidr)
            )
            b.exchange(struct.pack("<BBHH", 0x04, 2, 100, 0))
            ok_match = (len(r_mis) == 3 and (r_mis[2] & 0x10) != 0) and (
                len(r_hit) == 3 and r_hit[1] == 2 and r_hit[2] == 1
            )
            suite.record(
                "FW-M2 DAP_Transfer MATCH_VALUE mismatch & hit",
                ok_match,
                f"mismatch={r_mis.hex()}, hit={r_hit.hex()}",
                phase="dap",
            )

            # ExecuteCommands forbidden subcommands & aggregate oversize guard
            forb_conn = b.exchange(bytes([0x7F, 1, 0x02, 0x01]))
            forb_disc = b.exchange(bytes([0x7F, 1, 0x03]))
            forb_abrt = b.exchange(bytes([0x7F, 1, 0x07]))
            forb_nest = b.exchange(bytes([0x7F, 1, 0x7F, 1, 0x00, 0x02]))
            blk200 = struct.pack("<BBHB", 0x06, 0, 200, 0x02)
            forb_big = b.exchange(bytes([0x7F, 2]) + blk200 + blk200)
            ok_forb = all(x == b"\xff" for x in (forb_conn, forb_disc, forb_abrt, forb_nest, forb_big))
            suite.record(
                "DAP_ExecuteCommands forbidden subcmds & aggregate oversize guard",
                ok_forb,
                f"conn={forb_conn.hex()}, disc={forb_disc.hex()}, abrt={forb_abrt.hex()}, "
                f"nest={forb_nest.hex()}, big={forb_big.hex()}",
                phase="dap",
            )

        # Async BIN_CMD_TRANSFER_ABORT on slow SWD_Sequence (zeroed capture + immediate 8 MHz recovery)
        if b.exchange(struct.pack("<BI", 0x11, 1000)) != b"\x11\x00":
            raise RuntimeError("Failed to set 1 kHz SWD clock for abort test")
        slow_swd_seq = bytes([0x1D, 4, 0x80, 0x80, 0x80, 0x80])
        t0 = time.perf_counter()
        op = b.submit_async(slow_swd_seq)
        time.sleep(0.03)
        b.submit_async(b"\x07")
        r_ab_swd = op.result()
        dt_swd_ms = (time.perf_counter() - t0) * 1000.0
        ok_ab_swd = (
            len(r_ab_swd) == 34 and r_ab_swd[:2] == b"\x1d\xff" and r_ab_swd[2:] == b"\x00" * 32 and dt_swd_ms < 200.0
        )

        ok_ab_extra = True
        extra_detail = ""
        if not wireless:
            slow_exec_seq = bytes([0x7F, 1]) + slow_swd_seq
            t0 = time.perf_counter()
            op2 = b.submit_async(slow_exec_seq)
            time.sleep(0.03)
            b.submit_async(b"\x07")
            r_ab_exec = op2.result()
            dt_exec_ms = (time.perf_counter() - t0) * 1000.0
            ok_ab_exec = (
                len(r_ab_exec) == 36
                and r_ab_exec[:4] == b"\x7f\x01\x1d\xff"
                and r_ab_exec[4:] == b"\x00" * 32
                and dt_exec_ms < 200.0
            )
            slow_swj = bytes([0x12, 0]) + b"\xff" * 32
            t0 = time.perf_counter()
            op3 = b.submit_async(slow_swj)
            time.sleep(0.03)
            b.submit_async(b"\x07")
            r_ab_swj = op3.result()
            dt_swj_ms = (time.perf_counter() - t0) * 1000.0
            ok_ab_swj = r_ab_swj in (b"\x12\x00", b"\x12\xff") and dt_swj_ms < 200.0
            ok_ab_extra = ok_ab_exec and ok_ab_swj
            extra_detail = f", exec={ok_ab_exec}({dt_exec_ms:.1f}ms), swj={ok_ab_swj}({dt_swj_ms:.1f}ms)"

        swd_connect(b, 8000)
        post_ab = b.exchange(DPIDR_READ) == expected_dp_rsp
        suite.record(
            f"{prefix}Async BIN_CMD_TRANSFER_ABORT on slow SWD_Sequence (zeroed capture + recovery)",
            ok_ab_swd and ok_ab_extra and post_ab,
            f"swd={ok_ab_swd}({dt_swd_ms:.1f}ms, hdr={r_ab_swd[:4].hex()}){extra_detail}, post_8M={post_ab}",
            phase="dap",
        )
    finally:
        swd_disconnect(b)


def _run_sle_midflight_session_retirement(port: str, suite: Suite, *, high_baud: int) -> None:
    time.sleep(0.2)
    sp = Win32SerialPort(port, 115200)
    try:
        sp.flush_input()
        lines = at_cmd(sp, f"AT+E5BIN={high_baud}", timeout_s=2.0)
        if not any(f"+E5BIN:OK,{high_baud}," in ln for ln in lines):
            suite.record(
                "SLE mid-flight NEW_SESSION retirement",
                False,
                f"Failed to enter {high_baud} binary mode",
                phase="dap",
            )
            return
        time.sleep(0.06)
        sp.set_baudrate(high_baud)
        sp.flush_input()
        time.sleep(0.04)
        buf = bytearray()

        def recv_frame(to: float = 1.0) -> Optional[tuple[int, int, int, bytes]]:
            dl = time.monotonic() + to
            while time.monotonic() < dl:
                d = sp.read_some(8192)
                if d:
                    buf.extend(d)
                r = pop_bin_frame(buf, max_payload=BIN_STREAM_MAX_PAYLOAD)
                if r:
                    return r
                if not d:
                    time.sleep(0.002)
            return None

        n1 = os.urandom(8)
        sp.write(encode_bin_frame(BIN_CMD_NEW_SESSION, 0, n1))
        r_n1 = recv_frame(1.5)
        if not r_n1 or r_n1[3] != n1:
            suite.record("SLE mid-flight NEW_SESSION retirement", False, f"Initial NEW_SESSION failed: {r_n1}", phase="dap")
            return
        delay20 = struct.pack("<BH", 0x09, 20000)
        for s in range(1, 7):
            sp.write(encode_bin_frame(BIN_CMD_DAP_SLE, s, delay20))
        time.sleep(0.005)
        n2 = os.urandom(8)
        sp.write(encode_bin_frame(BIN_CMD_NEW_SESSION, 0, n2))
        got_n2 = False
        leaked_after_n2 = []
        dl = time.monotonic() + 1.5
        while time.monotonic() < dl:
            fr = recv_frame(0.12)
            if fr is None:
                if got_n2:
                    break
                continue
            if fr[0] == BIN_CMD_NEW_SESSION and fr[3] == n2:
                got_n2 = True
                sp.write(encode_bin_frame(BIN_CMD_DAP_SLE, 1, b"\x00\x02"))
                continue
            if got_n2:
                if fr[0] == BIN_CMD_DAP_SLE and fr[2] == 1 and b"E528H" in fr[3]:
                    pass
                else:
                    leaked_after_n2.append((fr[0], fr[1], fr[2], fr[3].hex()))
        sp.write(encode_bin_frame(BIN_CMD_EXIT_BIN, 2, b""))
        recv_frame(0.8)
        time.sleep(0.1)
        sp.set_baudrate(115200)
        suite.record(
            "SLE mid-flight NEW_SESSION retirement (zero stale reply leakage across sessions)",
            got_n2 and len(leaked_after_n2) == 0,
            f"got_n2={got_n2}, leaked_after_n2={leaked_after_n2}",
            phase="dap",
        )
    finally:
        sp.close()


def _run_wired_pipeline_and_mem_ap(
    b: SerialDapBackend,
    suite: Suite,
    layout: TargetLayout,
    *,
    expected_dpidr: int,
    quick: bool,
) -> None:
    expected_word = struct.pack("<I", expected_dpidr)
    expected_dp_rsp = b"\x05\x01\x01" + expected_word
    freqs = (2000, 8000, 12000) if quick else (500, 2000, 4000, 8000, 12000)

    for khz in freqs:
        m: dict = {}
        n_att = 5 if quick else 20
        att_ok = 0
        for _ in range(n_att):
            swd_connect(b, khz)
            if b.exchange(DPIDR_READ) == expected_dp_rsp:
                att_ok += 1
            swd_disconnect(b)
        m["attach"] = {"ok": att_ok, "total": n_att}

        swd_connect(b, khz)
        try:
            n_raw = 50 if quick else 200
            raw_counts: Counter = Counter()
            for _ in range(n_raw):
                r = b.exchange(CAPTURE_DPIDR)
                if len(r) == 7 and r[:2] == b"\x1d\x00":
                    bits = int.from_bytes(r[2:], "little")
                    ack = (bits >> 1) & 7
                    word = (bits >> 4) & 0xFFFFFFFF
                    par = (bits >> 36) & 1
                    if ack == 1 and word == expected_dpidr and par == swd_parity(word):
                        raw_counts["OK"] += 1
                    else:
                        raw_counts[f"err_ack{ack}_p{par}"] += 1
                        swd_line_reset(b)
                else:
                    raw_counts["bad_rsp"] += 1
                    swd_line_reset(b)
            m["raw"] = dict(raw_counts)

            n_single = 300 if quick else (3000 if khz == 8000 else 1000)
            single_ok = 0
            t0 = time.perf_counter()
            for _ in range(n_single):
                if b.exchange(DPIDR_READ) == expected_dp_rsp:
                    single_ok += 1
                else:
                    swd_line_reset(b)
            m["single"] = {"ok": single_ok, "total": n_single, "rps": round(n_single / (time.perf_counter() - t0), 1)}

            n_blk = 15 if quick else 40
            for words in (16, 128, 255):
                req = struct.pack("<BBHB", 0x06, 0, words, 0x02)
                exp_rsp = struct.pack("<BHB", 0x06, words, 1) + expected_word * words
                blk_ok = 0
                t0 = time.perf_counter()
                for _ in range(n_blk):
                    if b.exchange(req) == exp_rsp:
                        blk_ok += 1
                    else:
                        swd_line_reset(b)
                kib_s = (blk_ok * words * 4) / (time.perf_counter() - t0) / 1024.0
                m[f"block_{words}w"] = {"ok": blk_ok, "total": n_blk, "KiB_s": round(kib_s, 2)}

            if khz in (4000, 8000, 12000):
                n_pipe = 400 if quick else 2000
                pipe_ok = 0
                t0 = time.perf_counter()
                pending = []
                for _ in range(n_pipe):
                    pending.append(b.submit_async(DPIDR_READ))
                    if len(pending) >= 6:
                        if pending.pop(0).result() == expected_dp_rsp:
                            pipe_ok += 1
                for op in pending:
                    if op.result() == expected_dp_rsp:
                        pipe_ok += 1
                m["pipe6_dpidr"] = {"ok": pipe_ok, "total": n_pipe, "rps": round(n_pipe / (time.perf_counter() - t0), 1)}

                req255 = struct.pack("<BBHB", 0x06, 0, 255, 0x02)
                exp255 = struct.pack("<BHB", 0x06, 255, 1) + expected_word * 255
                n_pblk = 40 if quick else 150
                pblk_ok = 0
                t0 = time.perf_counter()
                pending = []
                for _ in range(n_pblk):
                    pending.append(b.submit_async(req255))
                    if len(pending) >= 6:
                        if pending.pop(0).result() == exp255:
                            pblk_ok += 1
                for op in pending:
                    if op.result() == exp255:
                        pblk_ok += 1
                kib_s = (pblk_ok * 255 * 4) / (time.perf_counter() - t0) / 1024.0
                m["pipe6_255w"] = {"ok": pblk_ok, "total": n_pblk, "KiB_s": round(kib_s, 2)}
        finally:
            swd_disconnect(b)

        freq_pass = (
            att_ok == n_att
            and m["raw"].get("OK", 0) == n_raw
            and m["single"]["ok"] == n_single
            and m["block_16w"]["ok"] == n_blk
            and m["block_128w"]["ok"] == n_blk
            and m["block_255w"]["ok"] == n_blk
            and (
                khz not in (4000, 8000, 12000)
                or (
                    m["pipe6_dpidr"]["ok"] == m["pipe6_dpidr"]["total"]
                    and m["pipe6_255w"]["ok"] == m["pipe6_255w"]["total"]
                )
            )
        )
        suite.record(
            f"Fast-R4 SWD integrity & pipeline @ {khz} kHz",
            freq_pass,
            f"att={att_ok}/{n_att}, raw={m['raw'].get('OK', 0)}/{n_raw}, "
            f"1x={m['single']['ok']}/{n_single}({m['single']['rps']}rps), "
            f"255W={m['block_255w']['ok']}/{n_blk}({m['block_255w']['KiB_s']}KiB/s)"
            + (
                f", pipe6_1x={m['pipe6_dpidr']['rps']}rps, pipe6_255W={m['pipe6_255w']['KiB_s']}KiB/s"
                if "pipe6_dpidr" in m
                else ""
            ),
            m,
            phase="dap",
        )

    # MEM-AP live state + 32 KiB Flash SHA-256 + rapid AP writes (idle_cycles=0 floor)
    flash_hashes: dict[int, str] = {}
    flash_speeds: dict[int, float] = {}
    write_results: dict[int, dict] = {}
    orig_write_words: Optional[list[int]] = None
    changes_before = 0
    changes_after = 0

    swd_connect(b, 1000, idle_cycles=2)
    try:
        ap_idr = mem_ap_init(b, expected_dpidr)
        lab_stage = mem_read_words(b, layout.lab_status_addr, 2) if layout.lab_status_addr else None
        t1 = mem_read_words(b, layout.tick_addr, 1)[0]
        time.sleep(0.10)
        t2 = mem_read_words(b, layout.tick_addr, 1)[0]
        orig_write_words = mem_read_words(b, layout.mem_write_addr, 10)
        if layout.echo_changes_addr is not None:
            changes_before = mem_read_words(b, layout.echo_changes_addr, 1)[0]
    finally:
        swd_disconnect(b)

    tick_delta = (t2 - t1) & 0xFFFFFFFF
    tick_ok = (70 <= tick_delta <= 160) if layout.tick_is_ms else (tick_delta > 0)
    lab_ok = (lab_stage[0] == 0xC0DE) if lab_stage is not None else True
    suite.record(
        f"MEM-AP live state (AP_IDR, {layout.tick_name} running)",
        ap_idr != 0 and tick_ok and lab_ok,
        f"AP_IDR=0x{ap_idr:08X}, {layout.tick_name}_delta_100ms={tick_delta}"
        + (f", init_stage=0x{lab_stage[0]:X}" if lab_stage is not None else ""),
        phase="dap",
    )

    n_wr_iters = 25 if quick else 100
    wr_freqs = (1000, 4000, 8000, 12000)
    try:
        for khz in wr_freqs:
            swd_connect(b, khz, idle_cycles=0)
            try:
                mem_ap_init(b, expected_dpidr)
                t0 = time.perf_counter()
                words = mem_read_words(b, layout.flash_base, 8192)
                dt_s = time.perf_counter() - t0
                flash_hashes[khz] = sha256_short(struct.pack(f"<{len(words)}I", *words))
                flash_speeds[khz] = round(32.0 / dt_s, 2)

                blk_ok = 0
                sgl_ok = 0
                err_detail = ""
                for i in range(n_wr_iters):
                    pat = [(0xA5000000 ^ (khz << 8) ^ (i * 0x101 + j)) & 0xFFFFFFFF for j in range(10)]
                    pat[0] = 1
                    pat[1] = i & 3
                    try:
                        mem_write_words_block(b, layout.mem_write_addr, pat)
                        if mem_read_words(b, layout.mem_write_addr, 10) == pat:
                            blk_ok += 1
                        elif not err_detail:
                            err_detail = f"blk mismatch @ {i}"
                    except Exception as exc:
                        if not err_detail:
                            err_detail = f"blk exc @ {i}: {exc}"
                        swd_line_reset(b)
                        mem_ap_init(b, expected_dpidr)

                for i in range(n_wr_iters):
                    pat = [(0x5A000000 ^ (khz << 8) ^ (i * 0x203 + j)) & 0xFFFFFFFF for j in range(10)]
                    pat[0] = 1
                    pat[1] = (i + 1) & 3
                    try:
                        mem_write_words_single(b, layout.mem_write_addr, pat)
                        if mem_read_words(b, layout.mem_write_addr, 10) == pat:
                            sgl_ok += 1
                        elif not err_detail:
                            err_detail = f"sgl mismatch @ {i}"
                    except Exception as exc:
                        if not err_detail:
                            err_detail = f"sgl exc @ {i}: {exc}"
                        swd_line_reset(b)
                        mem_ap_init(b, expected_dpidr)

                write_results[khz] = {"blk": blk_ok, "sgl": sgl_ok, "each": n_wr_iters, "err": err_detail}
            finally:
                swd_disconnect(b)
    finally:
        if orig_write_words is not None:
            swd_connect(b, 4000, idle_cycles=2)
            try:
                mem_ap_init(b, expected_dpidr)
                mem_write_words_block(b, layout.mem_write_addr, orig_write_words)
                if layout.echo_changes_addr is not None:
                    changes_after = mem_read_words(b, layout.echo_changes_addr, 1)[0]
            finally:
                swd_disconnect(b)

    suite.record(
        "32 KiB Flash MEM-AP read SHA-256 consistency (1/4/8/12 MHz)",
        len(set(flash_hashes.values())) == 1 and len(flash_hashes) == len(wr_freqs),
        f"sha256={next(iter(flash_hashes.values()))}, KiB/s={flash_speeds}",
        {"hashes": flash_hashes, "KiB_s": flash_speeds},
        phase="dap",
    )
    all_wr_ok = all(v["blk"] == n_wr_iters and v["sgl"] == n_wr_iters for v in write_results.values())
    echo_delta = (changes_after - changes_before) & 0xFFFFFFFF
    echo_ok = (echo_delta > 0) if layout.echo_changes_addr is not None else True
    suite.record(
        f"{n_wr_iters * 80}x rapid AP writes w/ idle_cycles=0 floor (1/4/8/12 MHz, block+single)",
        all_wr_ok and echo_ok,
        f"results={write_results}" + (f", echo_changes+{echo_delta}" if layout.echo_changes_addr else ""),
        {"write_results": write_results, "echo_delta": echo_delta},
        phase="dap",
    )


def _run_sle_pipeline_and_mem_ap(
    b: SerialDapBackend,
    suite: Suite,
    layout: TargetLayout,
    *,
    expected_dpidr: int,
    quick: bool,
) -> None:
    expected_word = struct.pack("<I", expected_dpidr)
    expected_dp_rsp = b"\x05\x01\x01" + expected_word
    n_sync = 40 if quick else 100
    n_pipe = 200 if quick else 600
    n_blk = 30 if quick else 80

    for khz, slots in ((4000, 0x0C), (8000, 0x0C), (8000, 0x20), (12000, 0x20)):
        set_sle_interval(b, slots)
        swd_connect(b, khz)
        try:
            t0 = time.perf_counter()
            s_ok = sum(1 for _ in range(n_sync) if b.exchange(DPIDR_READ) == expected_dp_rsp)
            s_rps = n_sync / (time.perf_counter() - t0)

            t0 = time.perf_counter()
            p_ok = 0
            pending = []
            for _ in range(n_pipe):
                pending.append(b.submit_async(DPIDR_READ))
                if len(pending) >= 6:
                    if pending.pop(0).result() == expected_dp_rsp:
                        p_ok += 1
            for op in pending:
                if op.result() == expected_dp_rsp:
                    p_ok += 1
            p_rps = n_pipe / (time.perf_counter() - t0)

            req255 = struct.pack("<BBHB", 0x06, 0, 255, 0x02)
            exp255 = struct.pack("<BHB", 0x06, 255, 1) + expected_word * 255
            t0 = time.perf_counter()
            b_ok = 0
            pending = []
            for _ in range(n_blk):
                pending.append(b.submit_async(req255))
                if len(pending) >= 6:
                    if pending.pop(0).result() == exp255:
                        b_ok += 1
            for op in pending:
                if op.result() == exp255:
                    b_ok += 1
            b_kib = (b_ok * 255 * 4) / (time.perf_counter() - t0) / 1024.0
        finally:
            swd_disconnect(b)

        suite.record(
            f"SLE Fast-R4 DPIDR + 6-deep pipeline @ {khz}kHz / {slots * 0.125:.2f}ms",
            s_ok == n_sync and p_ok == n_pipe and b_ok == n_blk,
            f"sync={s_ok}/{n_sync}({s_rps:.1f}rps), pipe6_1x={p_ok}/{n_pipe}({p_rps:.1f}rps), "
            f"pipe6_255W={b_ok}/{n_blk}({b_kib:.2f}KiB/s)",
            {"sync_rps": round(s_rps, 1), "pipe6_rps": round(p_rps, 1), "pipe6_255w_KiB_s": round(b_kib, 2)},
            phase="dap",
        )

    flash_hashes: dict[str, str] = {}
    flash_speeds: dict[str, float] = {}
    wr_summary: dict[str, dict] = {}
    orig_words: Optional[list[int]] = None
    ch0 = 0
    ch1 = 0
    set_sle_interval(b, 0x0C)
    swd_connect(b, 4000)
    try:
        ap_idr = mem_ap_init(b, expected_dpidr)
        orig_words = mem_read_words(b, layout.mem_write_addr, 10)
        if layout.echo_changes_addr is not None:
            ch0 = mem_read_words(b, layout.echo_changes_addr, 1)[0]
    finally:
        swd_disconnect(b)

    n_wr = 20 if quick else 50
    try:
        for khz, slots in ((4000, 0x0C), (8000, 0x20), (8000, 0x0C), (12000, 0x20)):
            label = f"{khz}k_{slots * 0.125:.2f}ms"
            set_sle_interval(b, slots)
            swd_connect(b, khz, idle_cycles=0)
            try:
                mem_ap_init(b, expected_dpidr)
                t0 = time.perf_counter()
                fw = mem_read_words(b, layout.flash_base, 8192)
                dt = time.perf_counter() - t0
                flash_hashes[label] = sha256_short(struct.pack(f"<{len(fw)}I", *fw))
                flash_speeds[label] = round(32.0 / dt, 2)

                ok_w = 0
                first_err = ""
                for i in range(n_wr):
                    pat = [(0x51E00000 ^ (khz << 4) ^ (i * 0x101 + j)) & 0xFFFFFFFF for j in range(10)]
                    pat[0] = 1
                    pat[1] = i & 3
                    try:
                        mem_write_words_block(b, layout.mem_write_addr, pat)
                        if mem_read_words(b, layout.mem_write_addr, 10) == pat:
                            ok_w += 1
                        elif not first_err:
                            first_err = f"mismatch@{i}"
                    except Exception as exc:
                        if not first_err:
                            first_err = f"exc@{i}: {exc}"
                        swd_connect(b, khz, idle_cycles=0)
                        mem_ap_init(b, expected_dpidr)
                wr_summary[label] = {"ok": ok_w, "total": n_wr, "err": first_err}
            finally:
                swd_disconnect(b)
    finally:
        if orig_words is not None:
            set_sle_interval(b, 0x0C)
            swd_connect(b, 4000, idle_cycles=2)
            try:
                mem_ap_init(b, expected_dpidr)
                mem_write_words_block(b, layout.mem_write_addr, orig_words)
                if layout.echo_changes_addr is not None:
                    ch1 = mem_read_words(b, layout.echo_changes_addr, 1)[0]
            finally:
                swd_disconnect(b)

    suite.record(
        "SLE 32 KiB Flash MEM-AP read SHA-256 consistency (4M/8M/12M x 1.5/4.0ms)",
        len(set(flash_hashes.values())) == 1 and len(flash_hashes) == 4,
        f"AP_IDR=0x{ap_idr:08X}, sha={next(iter(flash_hashes.values()))}, KiB/s={flash_speeds}",
        {"hashes": flash_hashes, "KiB_s": flash_speeds},
        phase="dap",
    )
    all_wr = all(v["ok"] == n_wr for v in wr_summary.values())
    echo_delta = (ch1 - ch0) & 0xFFFFFFFF
    echo_ok = (echo_delta > 0) if layout.echo_changes_addr is not None else True
    suite.record(
        f"SLE {n_wr * 40}x rapid AP writes w/ idle_cycles=0 (incl. 8MHz+1.5ms & 12MHz+4ms)",
        all_wr and echo_ok,
        f"results={wr_summary}" + (f", echo_changes+{echo_delta}" if layout.echo_changes_addr else ""),
        {"wr_summary": wr_summary, "echo_delta": echo_delta},
        phase="dap",
    )


def run_dap_swd_suite(
    port: str,
    suite: Suite,
    layout: TargetLayout,
    *,
    wireless: bool,
    high_baud: int = 2_000_000,
    quick: bool = False,
) -> None:
    """Run CMSIS-DAP edge cases, abort, Fast-R4 pipeline, and MEM-AP stress in wired or SLE mode."""
    with closing(
        SerialDapBackend(
            port,
            wireless=wireless,
            high_baud=high_baud,
            sle_interval=0x0C if wireless else 0,
            link_wait_s=8.0,
        )
    ) as b:
        expected_dpidr = detect_expected_dpidr(b, layout.expected_dpidr, khz=4000)
        _run_dap_edge_cases(b, suite, expected_dpidr=expected_dpidr, wireless=wireless)
        if not wireless:
            _run_wired_pipeline_and_mem_ap(b, suite, layout, expected_dpidr=expected_dpidr, quick=quick)

    if wireless:
        _run_sle_midflight_session_retirement(port, suite, high_baud=high_baud)
        with closing(
            SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=0x0C, link_wait_s=8.0)
        ) as b:
            expected_dpidr = detect_expected_dpidr(b, layout.expected_dpidr, khz=4000)
            _run_sle_pipeline_and_mem_ap(b, suite, layout, expected_dpidr=expected_dpidr, quick=quick)
