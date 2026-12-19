# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Wired AT/binary protocol stress and SLE link lifecycle / reconnect stress suites."""

from __future__ import annotations

import os
import struct
import time
from contextlib import closing
from typing import Optional

from near_dap.backends import SerialDapBackend
from near_dap.constants import (
    BIN_CMD_DAP_SLE,
    BIN_CMD_DAP_WIRED,
    BIN_CMD_EXIT_BIN,
    BIN_CMD_IDENTIFY,
    BIN_CMD_NEW_SESSION,
    BIN_CMD_PING,
    BIN_CMD_REBOOT,
    BIN_CMD_SCAN,
    BIN_CMD_SET_INTV,
    BIN_CMD_SET_PEER,
    BIN_CMD_SET_MODE,
    BIN_CMD_STREAM_HOST_CTRL,
    BIN_HOST_CTRL_GET_STATS,
    BIN_HOST_CTRL_RESET_STATS,
    BIN_SESSION_FLAG_WIRED,
    BIN_STATUS_BUSY,
    BIN_STATUS_CRC_ERR,
    BIN_STATUS_OK,
    BIN_STATUS_PARAM_ERR,
    BIN_STATUS_SLE_LINK,
    BIN_STATUS_UNKNOWN_CMD,
)
from near_dap.protocol import encode_bin_frame, parse_at_stat_line, parse_bin_status
from near_dap.serial_win32 import Win32SerialPort

from .common import (
    DPIDR_READ,
    Suite,
    TargetLayout,
    at_cmd,
    at_wait_prefix,
    bin_recv_one,
    bin_txrx,
    detect_expected_dpidr,
    ensure_at_mode,
    enter_binary,
    exit_binary,
    set_sle_interval,
    swd_connect,
    swd_disconnect,
)


def _board_status(lines: list[str]) -> dict:
    return next((st for ln in lines if (st := parse_at_stat_line(ln))), {})


def _parse_peer_line(lines: list[str]) -> str:
    for ln in lines:
        if ln.startswith("+E5PEER:"):
            return ln[len("+E5PEER:") :].strip()
    return ""


def _swd_read_dpidr_bin(sp: Win32SerialPort, buf: bytearray, seq_start: int, khz: int = 1000) -> tuple[Optional[int], int]:
    seq = seq_start
    cmds = [
        b"\x02\x01",
        struct.pack("<BI", 0x11, khz * 1000),
        b"\x13\x00",
        bytes([0x12, 56]) + b"\xff" * 7,
        bytes([0x12, 16]) + b"\x9e\xe7",
        bytes([0x12, 64]) + b"\xff" * 7 + b"\x00",
        DPIDR_READ,
        b"\x03",
    ]
    dpidr: Optional[int] = None
    for i, c in enumerate(cmds):
        rsp = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, seq, c, timeout_s=1.5)
        seq = 1 if seq == 0xFFFF else seq + 1
        if rsp is None or rsp[1] != BIN_STATUS_OK:
            return None, seq
        if i == 6:
            p = rsp[3]
            if len(p) == 7 and p[:3] == b"\x05\x01\x01":
                dpidr = int.from_bytes(p[3:], "little")
    return dpidr, seq


def run_wired_protocol_suite(
    port: str,
    suite: Suite,
    layout: TargetLayout,
    *,
    high_baud: int = 2_000_000,
    skip_reboot: bool = False,
) -> None:
    """Run wired AT control plane, multi-baud binary framing, self-recovery, and reboot stress."""
    sp = Win32SerialPort(port, 115200)
    orig_mode = None
    orig_peer = "ANY"
    local_mac = ""
    try:
        if not ensure_at_mode(sp):
            suite.record("Initial AT sync", False, f"{port} did not respond to AT+E5VER?", phase="protocol")
            return

        # 1. Core AT query commands (dynamic snapshot of current board NV settings)
        ver = at_cmd(sp, "AT+E5VER?")
        stat = at_cmd(sp, "AT+E5STAT?")
        peer = at_cmd(sp, "AT+E5PEER?")
        binq = at_cmd(sp, "AT+E5BIN?")
        wifi = at_cmd(sp, "AT+E5WIFI?")
        scanq = at_cmd(sp, "AT+E5SCAN?")
        status = _board_status(stat)
        if not status or not _parse_peer_line(peer) or (status["board_mode"] == "WIFI" and not status["wifi_saved"]):
            suite.record("Initial v4 status", False, "Cannot safely restore board configuration", phase="protocol")
            return
        orig_mode = status["board_mode"]
        local_mac = status["local_mac"]
        orig_peer = _parse_peer_line(peer)
        ver_str = next((ln for ln in ver if ln.startswith("+E5VER:")), "")
        ok_queries = (
            bool(ver_str)
            and bool(local_mac)
            and len(local_mac) == 12
            and bool(orig_peer)
            and any("+E5BIN:AT,115200," in ln for ln in binq)
            and any("+E5WIFI:" in ln for ln in wifi)
            and any("+E5SCAN:" in ln for ln in scanq)
        )
        suite.record(
            "AT queries (VER/STAT/PEER/BIN/WIFI/SCAN)",
            ok_queries,
            f"{ver_str}, mode={orig_mode}, local={local_mac}, peer={orig_peer}",
            phase="protocol",
        )

        # 2. AT+E5ID valid & invalid
        id_ok = "OK" in at_cmd(sp, "AT+E5ID=200")
        id_cancel = "OK" in at_cmd(sp, "AT+E5ID=0")
        id_bad1 = "ERROR" in at_cmd(sp, "AT+E5ID=10001")
        id_bad2 = "ERROR" in at_cmd(sp, "AT+E5ID=-1")
        suite.record(
            "AT+E5ID trigger/cancel/bounds",
            id_ok and id_cancel and id_bad1 and id_bad2,
            f"ok={id_ok}, cancel={id_cancel}, bad1={id_bad1}, bad2={id_bad2}",
            phase="protocol",
        )

        # 3. AT+E5SCAN active & bounds
        t0 = time.monotonic()
        sc_ok_lines = at_cmd(sp, "AT+E5SCAN=250", timeout_s=3.0)
        sc_ms = (time.monotonic() - t0) * 1000.0
        sc_bad1 = "ERROR" in at_cmd(sp, "AT+E5SCAN=199")
        sc_bad2 = "ERROR" in at_cmd(sp, "AT+E5SCAN=3001")
        time.sleep(0.15)
        stat_after = at_cmd(sp, "AT+E5STAT?")
        restored = _board_status(stat_after).get("board_mode") == orig_mode
        suite.record(
            "AT+E5SCAN active & bounds & mode restore",
            ("OK" in sc_ok_lines) and sc_bad1 and sc_bad2 and restored,
            f"scan_250ms={sc_ms:.0f}ms, bad1={sc_bad1}, bad2={sc_bad2}, restored={restored}",
            phase="protocol",
        )

        # 4. Mode changes persist, so verify the initial mode after restoring it.
        r1 = at_cmd(sp, "AT+E5MODE=SLE")
        r2 = at_cmd(sp, "AT+E5MODE=WIRED")
        r3 = at_cmd(sp, f"AT+E5MODE={orig_mode}")
        r_bad = at_cmd(sp, "AT+E5MODE=BOGUS")
        rq = at_cmd(sp, "AT+E5STAT?")
        suite.record(
            "AT+E5MODE SLE/WIRED/restore and invalid mode",
            "+E5MODE:SLE" in r1 and "+E5MODE:WIRED" in r2 and "OK" in r3 and "ERROR" in r_bad
            and _board_status(rq).get("board_mode") == orig_mode,
            f"final={rq[-2] if len(rq) >= 2 else rq}",
            phase="protocol",
        )

        # 5. Check persistent peer selection and reject invalid MACs.
        p_any = at_cmd(sp, "AT+E5PEER=ANY")
        p_z = at_cmd(sp, "AT+E5PEER=000000000000")
        p_mc = at_cmd(sp, "AT+E5PEER=010000000000")
        p_bc = at_cmd(sp, "AT+E5PEER=FFFFFFFFFFFF")
        p_self = at_cmd(sp, f"AT+E5PEER={local_mac}") if len(local_mac) == 12 else ["ERROR"]
        p_rest = at_cmd(sp, f"AT+E5PEER={orig_peer}")
        p_q = at_cmd(sp, "AT+E5PEER?")
        ok_peer = (
            any("+E5PEER:ANY" in ln for ln in p_any)
            and ("ERROR" in p_z)
            and ("ERROR" in p_mc)
            and ("ERROR" in p_bc)
            and ("ERROR" in p_self)
            and any(f"+E5PEER:{orig_peer}" in ln for ln in p_rest)
            and any(f"+E5PEER:{orig_peer}" in ln for ln in p_q)
        )
        suite.record(
            "AT+E5PEER switch & invalid MAC rejection",
            ok_peer,
            f"zero={'ERROR' in p_z}, mcast={'ERROR' in p_mc}, bcast={'ERROR' in p_bc}, self={'ERROR' in p_self}",
            phase="protocol",
        )

        # 6. AT+E5BIN parameter rejection
        b_extra = at_cmd(sp, f"AT+E5BIN={high_baud},1")
        b_bad = at_cmd(sp, "AT+E5BIN=123456")
        b_txt = at_cmd(sp, "AT+E5BIN=abc")
        suite.record(
            "AT+E5BIN rejects extra/invalid params",
            ("ERROR" in b_extra) and ("ERROR" in b_bad) and ("ERROR" in b_txt),
            f"extra={'ERROR' in b_extra}, bad_baud={'ERROR' in b_bad}, text={'ERROR' in b_txt}",
            phase="protocol",
        )

        # 7. Legacy AT+E5DAP SWD read + 14W block + 16W oversize guard + Abort
        def at_dap(tag: str, payload: bytes, wait_async: bool = True) -> Optional[bytes]:
            lines = at_cmd(sp, f"AT+E5DAP={tag}{payload.hex().upper()}", timeout_s=1.5)
            for ln in lines:
                if ln.startswith(f"+E5DAP:{tag}"):
                    return bytes.fromhex(ln[len(f"+E5DAP:{tag}") :])
            if "OK" in lines and wait_async:
                line = at_wait_prefix(sp, f"+E5DAP:{tag}", timeout_s=1.5)
                if line:
                    return bytes.fromhex(line[len(f"+E5DAP:{tag}") :])
            return None

        r_info = at_dap("0001", b"\x00\x02")
        r_conn = at_dap("0002", b"\x02\x01")
        r_clk = at_dap("0003", struct.pack("<BI", 0x11, 1_000_000))
        r_cfg = at_dap("0004", b"\x13\x00")
        at_dap("0005", bytes([0x12, 56]) + b"\xff" * 7)
        at_dap("0006", bytes([0x12, 16]) + b"\x9e\xe7")
        at_dap("0007", bytes([0x12, 64]) + b"\xff" * 7 + b"\x00")
        detected_dpidr = layout.expected_dpidr
        dp_ok = 0
        for i in range(20):
            r_dp = at_dap(f"{0x10 + i:04X}", DPIDR_READ)
            if r_dp and len(r_dp) == 7 and r_dp[:3] == b"\x05\x01\x01":
                val = int.from_bytes(r_dp[3:], "little")
                if detected_dpidr is None and val not in (0, 0xFFFFFFFF):
                    detected_dpidr = val
                if val == detected_dpidr:
                    dp_ok += 1
        r_blk14 = at_dap("0030", struct.pack("<BBHB", 0x06, 0, 14, 0x02))
        blk14_ok = (
            r_blk14 is not None
            and len(r_blk14) == 60
            and r_blk14[:4] == struct.pack("<BHB", 0x06, 14, 1)
            and all(v == detected_dpidr for (v,) in struct.iter_unpack("<I", r_blk14[4:]))
        )
        lines_blk16 = at_cmd(sp, f"AT+E5DAP=0031{struct.pack('<BBHB', 0x06, 0, 16, 0x02).hex().upper()}", timeout_s=1.5)
        async_err = at_wait_prefix(sp, "ERROR", timeout_s=1.0) if "OK" in lines_blk16 else None
        blk16_rej = ("ERROR" in lines_blk16) or (async_err == "ERROR")
        abort_lines = at_cmd(sp, "AT+E5DAP=003207", timeout_s=1.0)
        abort_ok = "OK" in abort_lines and not any(ln.startswith("+E5DAP:0032") for ln in abort_lines)
        r_disc = at_dap("0033", b"\x03")
        suite.record(
            "Legacy AT+E5DAP SWD 20x DPIDR + 14W block + 16W oversize guard + Abort",
            (r_info is not None and b"E528H CMSIS-DAP" in r_info)
            and r_conn == b"\x02\x01"
            and r_clk == b"\x11\x00"
            and r_cfg == b"\x13\x00"
            and dp_ok == 20
            and blk14_ok
            and blk16_rej
            and abort_ok
            and r_disc == b"\x03\x00",
            f"dpidr={dp_ok}/20 (0x{detected_dpidr or 0:08X}), blk14={blk14_ok}, blk16_rej={blk16_rej}, abort={abort_ok}",
            phase="protocol",
        )

        # 8. Multi-baud binary sweep
        bauds = [115200, 460800, 921600, 1500000, high_baud]
        bauds = list(dict.fromkeys(bauds))
        baud_results = {}
        all_baud_ok = True
        for baud in bauds:
            ok_enter, buf = enter_binary(sp, baud)
            if not ok_enter:
                baud_results[baud] = "enter_fail"
                all_baud_ok = False
                ensure_at_mode(sp)
                continue
            nonce = os.urandom(8)
            ns = bin_txrx(sp, buf, BIN_CMD_NEW_SESSION, 0, nonce + bytes([BIN_SESSION_FLAG_WIRED]))
            pg = bin_txrx(sp, buf, BIN_CMD_PING, 0, b"")
            st = parse_bin_status(pg[3]) if pg and pg[1] == BIN_STATUS_OK else None
            dpidr, next_seq = _swd_read_dpidr_bin(sp, buf, 1, khz=2000)
            ok_exit = exit_binary(sp, buf, next_seq)
            passed = (
                ns is not None
                and ns[1] == BIN_STATUS_OK
                and ns[3] == nonce
                and st is not None
                and st["baudrate"] == baud
                and not st["advertising"]
                and dpidr == detected_dpidr
                and ok_exit
            )
            baud_results[baud] = f"ok={passed}, dpidr={hex(dpidr) if dpidr else None}, adv={st['advertising'] if st else None}"
            if not passed:
                all_baud_ok = False
                ensure_at_mode(sp)
        suite.record(
            "Multi-baud binary sweep (115k..2M) + WIRED SLE pause + DPIDR + EXIT_BIN",
            all_baud_ok,
            str(baud_results),
            phase="protocol",
        )

        # 9. Rapid 20x binary enter/exit cycles
        cycles = 20
        passed_cycles = 0
        latencies_ms = []
        for c in range(cycles):
            t0 = time.perf_counter()
            ok_enter, buf = enter_binary(sp, high_baud)
            if not ok_enter:
                ensure_at_mode(sp)
                break
            nonce = struct.pack("<Q", 0xCAFE0000 + c)
            ns = bin_txrx(sp, buf, BIN_CMD_NEW_SESSION, 0, nonce + bytes([BIN_SESSION_FLAG_WIRED]))
            pg = bin_txrx(sp, buf, BIN_CMD_PING, 0, b"")
            info = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, 1, b"\x00\x09")
            ok_exit = exit_binary(sp, buf, 2)
            latencies_ms.append(round((time.perf_counter() - t0) * 1000.0, 1))
            if (
                ns
                and ns[1] == BIN_STATUS_OK
                and ns[3] == nonce
                and pg
                and pg[1] == BIN_STATUS_OK
                and info
                and info[1] == BIN_STATUS_OK
                and b"Near-DAP" in info[3]
                and ok_exit
            ):
                passed_cycles += 1
            else:
                ensure_at_mode(sp)
        time.sleep(0.15)
        stat_lines = at_cmd(sp, "AT+E5STAT?")
        adv_restored = _board_status(stat_lines).get("board_mode") == orig_mode
        suite.record(
            f"Rapid {cycles}x binary enter/session/exit cycles @ {high_baud} baud",
            passed_cycles == cycles and adv_restored,
            f"passed={passed_cycles}/{cycles}, avg_ms={sum(latencies_ms)/max(1, len(latencies_ms)):.1f}, mode_restored={adv_restored}",
            {"latencies_ms": latencies_ms},
            phase="protocol",
        )

        # 10. Binary protocol edge cases
        _run_binary_edge_cases(sp, suite, high_baud=high_baud, local_mac=local_mac)

        # 11. 3x UART binary crash self-recovery (2 Mbps -> 115200 AT + SWD release)
        recovered = 0
        times_ms = []
        owners_after = []
        for _ in range(3):
            ok_enter, buf = enter_binary(sp, high_baud)
            if not ok_enter:
                ensure_at_mode(sp)
                continue
            bin_txrx(sp, buf, BIN_CMD_NEW_SESSION, 0, os.urandom(8) + bytes([BIN_SESSION_FLAG_WIRED]))
            bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, 1, b"\x02\x01")
            pg = bin_txrx(sp, buf, BIN_CMD_PING, 0, b"")
            owner_before = parse_bin_status(pg[3])["swd_owner"] if pg and pg[1] == BIN_STATUS_OK else "?"

            sp.set_baudrate(115200)
            sp.flush_input()
            time.sleep(0.32)
            t0 = time.perf_counter()
            got_at = False
            ver_line = ""
            for _ in range(15):
                lines = at_cmd(sp, "AT+E5VER?", timeout_s=0.35)
                for ln in lines:
                    if ln.startswith("+E5VER:"):
                        ver_line = ln
                        got_at = True
                        break
                if got_at:
                    break
                time.sleep(0.08)
            times_ms.append(round((time.perf_counter() - t0) * 1000.0, 1))
            owner_after = ver_line.split(",")[4] if ver_line and len(ver_line.split(",")) > 4 else "?"
            owners_after.append(f"{owner_before}->{owner_after}")
            if got_at and owner_before == "UART" and owner_after == "NONE":
                recovered += 1
            else:
                ensure_at_mode(sp)
            time.sleep(0.15)
        suite.record(
            "3x UART binary self-recovery (2Mbps crash -> 115200 AT + SWD release)",
            recovered == 3,
            f"recovered={recovered}/3, times_ms={times_ms}, swd_owner={owners_after}",
            {"times_ms": times_ms, "swd_owner": owners_after},
            phase="protocol",
        )

        # 12. Clean BIN_CMD_REBOOT + NV preservation
        if not skip_reboot:
            ok_enter, buf = enter_binary(sp, high_baud)
            if not ok_enter:
                suite.record("BIN_CMD_REBOOT", False, "Failed to enter binary mode", phase="protocol")
            else:
                bin_txrx(sp, buf, BIN_CMD_NEW_SESSION, 0, os.urandom(8) + bytes([BIN_SESSION_FLAG_WIRED]))
                t0 = time.perf_counter()
                rsp = bin_txrx(sp, buf, BIN_CMD_REBOOT, 1, b"", timeout_s=1.5)
                ok_ack = rsp is not None and rsp[1] == BIN_STATUS_OK
                sp.set_baudrate(115200)
                sp.flush_input()
                time.sleep(1.5)
                up = False
                boot_ms = 0.0
                ver_line = ""
                for _ in range(25):
                    lines = at_cmd(sp, "AT+E5VER?", timeout_s=0.4)
                    for ln in lines:
                        if ln.startswith("+E5VER:"):
                            ver_line = ln
                            up = True
                            boot_ms = (time.perf_counter() - t0) * 1000.0
                            break
                    if up:
                        break
                    time.sleep(0.2)
                stat_lines = at_cmd(sp, "AT+E5STAT?") if up else []
                peer_lines = at_cmd(sp, "AT+E5PEER?") if up else []
                nv_intact = (
                    any(f"+E5STAT:{orig_mode}," in ln and local_mac in ln for ln in stat_lines)
                    and any(f"+E5PEER:{orig_peer}" in ln for ln in peer_lines)
                )
                ok_re, buf2 = enter_binary(sp, high_baud) if up else (False, bytearray())
                post_dpidr = None
                if ok_re:
                    bin_txrx(sp, buf2, BIN_CMD_NEW_SESSION, 0, os.urandom(8) + bytes([BIN_SESSION_FLAG_WIRED]))
                    post_dpidr, nseq = _swd_read_dpidr_bin(sp, buf2, 1, khz=2000)
                    exit_binary(sp, buf2, nseq)
                suite.record(
                    "BIN_CMD_REBOOT clean reset, NV preservation & post-reboot SWD check",
                    ok_ack and up and nv_intact and post_dpidr == detected_dpidr,
                    f"ack={ok_ack}, up={up} ({boot_ms:.0f}ms), nv_intact={nv_intact}, "
                    f"post_dpidr={hex(post_dpidr) if post_dpidr else None}",
                    phase="protocol",
                )
    finally:
        try:
            if orig_mode and ensure_at_mode(sp):
                current = _board_status(at_cmd(sp, "AT+E5STAT?"))
                if current.get("local_mac") == local_mac:
                    if (current.get("pinned_mac") or "ANY") != orig_peer:
                        at_cmd(sp, f"AT+E5PEER={orig_peer}")
                    if current["board_mode"] != orig_mode:
                        at_cmd(sp, f"AT+E5MODE={orig_mode}")
        finally:
            sp.close()


def _run_binary_edge_cases(sp: Win32SerialPort, suite: Suite, *, high_baud: int, local_mac: str) -> None:
    ok_enter, buf = enter_binary(sp, high_baud)
    if not ok_enter:
        suite.record("Binary edge cases setup", False, f"Failed to enter {high_baud} binary mode", phase="protocol")
        return
    try:
        nonce_a = b"\x11\x22\x33\x44\x55\x66\x77\x88"
        r1 = bin_txrx(sp, buf, BIN_CMD_NEW_SESSION, 0, nonce_a + bytes([BIN_SESSION_FLAG_WIRED]))
        r2 = bin_txrx(sp, buf, BIN_CMD_NEW_SESSION, 0, nonce_a + bytes([BIN_SESSION_FLAG_WIRED]))
        replies = {}
        for s in range(1, 9):
            q_id = 0x01 if (s % 2 == 1) else 0x02
            replies[s] = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, s, bytes([0x00, q_id]))
        replay5 = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, 5, bytes([0x00, 0x09]))
        cache_hit_ok = (
            replay5 is not None
            and replay5[1] == BIN_STATUS_OK
            and replies[5] is not None
            and replay5[3] == replies[5][3]
        )
        nonce_b = b"\xAA\xBB\xCC\xDD\xEE\xFF\x01\x02"
        r3 = bin_txrx(sp, buf, BIN_CMD_NEW_SESSION, 0, nonce_b + bytes([BIN_SESSION_FLAG_WIRED]))
        fresh1 = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, 1, bytes([0x00, 0x09]))
        fresh_ok = fresh1 is not None and fresh1[1] == BIN_STATUS_OK and b"Near-DAP" in fresh1[3]
        suite.record(
            "NEW_SESSION idempotency, 8-slot reply cache hit & nonce rotation cache clear",
            bool(r1 and r1[3] == nonce_a)
            and bool(r2 and r2[3] == nonce_a)
            and cache_hit_ok
            and bool(r3 and r3[3] == nonce_b)
            and fresh_ok,
            f"cache_hit={cache_hit_ok}, fresh_after_rotate={fresh_ok}",
            phase="protocol",
        )
        seq = 2

        # Control commands reject seq=0 with ordering NACK (0x03)
        seq0_checks = {}
        for name, cmd, payload in [
            ("IDENTIFY", BIN_CMD_IDENTIFY, struct.pack("<H", 200)),
            ("SCAN", BIN_CMD_SCAN, b"\x00"),
            ("SET_MODE", BIN_CMD_SET_MODE, bytes([0])),
            ("SET_PEER", BIN_CMD_SET_PEER, bytes([0, 0]) + b"\x00" * 6),
            ("SET_INTV", BIN_CMD_SET_INTV, struct.pack("<H", 0x0C)),
            ("HOST_CTRL", BIN_CMD_STREAM_HOST_CTRL, bytes([BIN_HOST_CTRL_GET_STATS])),
            ("EXIT_BIN", BIN_CMD_EXIT_BIN, b""),
            ("REBOOT", BIN_CMD_REBOOT, b""),
        ]:
            rr = bin_txrx(sp, buf, cmd, 0, payload, timeout_s=0.8)
            seq0_checks[name] = rr[1] if rr else None
        suite.record(
            "Control commands reject seq=0 with ordering NACK (0x03)",
            all(st == BIN_STATUS_CRC_ERR for st in seq0_checks.values()),
            str(seq0_checks),
            phase="protocol",
        )

        # Out-of-order seq NACK + clean recovery
        gap_rsp = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, 5, b"\x00\x02", timeout_s=0.6)
        if gap_rsp is None:
            gap_rsp = bin_recv_one(sp, buf, expect_type=BIN_CMD_DAP_WIRED, timeout_s=0.4)
        sp.write(encode_bin_frame(BIN_CMD_DAP_WIRED, 6, b"\x00\x02"))
        ok2 = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, 2, b"\x00\x02", timeout_s=1.0)
        seq = 3
        suite.record(
            "Out-of-order data seq rejected & expected seq recovers cleanly",
            ok2 is not None and ok2[1] == BIN_STATUS_OK and b"E528H" in ok2[3],
            f"gap_rsp={gap_rsp[:3] if gap_rsp else None}, recover_seq2={ok2[1] if ok2 else None}",
            phase="protocol",
        )

        # 50x CRC corruption injection
        crc_nacks = 0
        crc_recovers = 0
        for _ in range(50):
            bad = bytearray(encode_bin_frame(BIN_CMD_DAP_WIRED, seq, b"\x00\x02"))
            bad[-1] ^= 0xFF
            sp.write(bytes(bad))
            nack = bin_recv_one(sp, buf, expect_type=BIN_CMD_DAP_WIRED, expect_seq=seq, timeout_s=0.5)
            if nack is not None and nack[1] == BIN_STATUS_CRC_ERR:
                crc_nacks += 1
            ok_r = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, seq, b"\x00\x02", timeout_s=0.8)
            if ok_r is not None and ok_r[1] == BIN_STATUS_OK:
                crc_recovers += 1
                seq = 1 if seq == 0xFFFF else seq + 1
        suite.record(
            "50x CRC-corrupted frame NACK + immediate valid recovery",
            crc_nacks == 50 and crc_recovers == 50,
            f"nacks={crc_nacks}/50, recovers={crc_recovers}/50",
            phase="protocol",
        )

        # 20x stray noise + false magic resync
        resync_ok = 0
        for _ in range(20):
            noise = b"stray log line\r\n\xA5\x00\xA5\x5A\xFF\x00\x00\x00\xFF\xFFgarbage"
            sp.write(noise + encode_bin_frame(BIN_CMD_DAP_WIRED, seq, b"\x00\x02"))
            rr = bin_recv_one(sp, buf, expect_type=BIN_CMD_DAP_WIRED, expect_seq=seq, timeout_s=0.8)
            if rr is not None and rr[1] == BIN_STATUS_OK and b"E528H" in rr[3]:
                resync_ok += 1
                seq = 1 if seq == 0xFFFF else seq + 1
        suite.record("20x stray ASCII + false magic header resync", resync_ok == 20, f"ok={resync_ok}/20", phase="protocol")

        # 5x truncated frame (>50ms) parser timeout NACK + recovery
        trunc_nack = 0
        trunc_ok = 0
        for _ in range(5):
            full = encode_bin_frame(BIN_CMD_DAP_WIRED, seq, b"\x00\x02" + b"\x00" * 16)
            sp.write(full[:10])
            nack = bin_recv_one(sp, buf, expect_type=BIN_CMD_DAP_WIRED, expect_seq=seq, timeout_s=0.35)
            if nack is not None and nack[1] == BIN_STATUS_CRC_ERR:
                trunc_nack += 1
            rr = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, seq, b"\x00\x02", timeout_s=0.8)
            if rr is not None and rr[1] == BIN_STATUS_OK:
                trunc_ok += 1
                seq = 1 if seq == 0xFFFF else seq + 1
        suite.record(
            "5x truncated frame (>50ms) parser timeout NACK + recovery",
            trunc_nack == 5 and trunc_ok == 5,
            f"nacks={trunc_nack}/5, ok={trunc_ok}/5",
            phase="protocol",
        )

        # Rejected mutations must leave both the mode and expected sequence unchanged.
        before = bin_txrx(sp, buf, BIN_CMD_PING, 0, b"")
        mode = parse_bin_status(before[3])["board_mode"] if before else None
        connect = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, seq, b"\x02\x01")
        seq += 1
        retired = bin_txrx(sp, buf, 0x04, seq, bytes([1]))
        bad_mode = bin_txrx(sp, buf, BIN_CMD_SET_MODE, seq, bytes([3, 0]))
        busy = bin_txrx(sp, buf, BIN_CMD_SET_MODE, seq, bytes([1 if mode == "IDLE" else 0]))
        disconnect = bin_txrx(sp, buf, BIN_CMD_DAP_WIRED, seq, b"\x03")
        seq += 1
        after = bin_txrx(sp, buf, BIN_CMD_PING, 0, b"")
        suite.record(
            "SET_MODE rejects role payloads and preserves an active SWD owner",
            bool(connect and connect[3] == b"\x02\x01" and bad_mode and bad_mode[1] == BIN_STATUS_PARAM_ERR
                 and retired and retired[1] == BIN_STATUS_UNKNOWN_CMD
                 and busy and busy[1] == BIN_STATUS_BUSY and disconnect and disconnect[3] == b"\x03\x00"
                 and after and parse_bin_status(after[3])["board_mode"] == mode),
            f"mode={mode}, invalid={bad_mode and bad_mode[1]}, busy={busy and busy[1]}",
            phase="protocol",
        )

        # Unknown cmd, param bounds, valid control cmds, SLE_LINK error
        unk = bin_txrx(sp, buf, 0x55, seq, b"\x01\x02", timeout_s=0.8)
        bad_reboot = bin_txrx(sp, buf, BIN_CMD_REBOOT, seq, b"\x00\x01", timeout_s=0.8)
        bad_id = bin_txrx(sp, buf, BIN_CMD_IDENTIFY, seq, struct.pack("<H", 10001), timeout_s=0.8)
        bad_scan = bin_txrx(sp, buf, BIN_CMD_SCAN, seq, struct.pack("<BH", 1, 100), timeout_s=0.8)
        bad_hctrl = bin_txrx(sp, buf, BIN_CMD_STREAM_HOST_CTRL, seq, bytes([99]), timeout_s=0.8)
        self_mac_bytes = bytes.fromhex(local_mac) if len(local_mac) == 12 else b"\x00" * 6
        bad_peer = bin_txrx(sp, buf, BIN_CMD_SET_PEER, seq, bytes([1, 0]) + self_mac_bytes, timeout_s=0.8)
        seq += 1
        bad_intv = bin_txrx(sp, buf, BIN_CMD_SET_INTV, seq, struct.pack("<H", 1), timeout_s=0.8)
        seq += 1

        ok_id = bin_txrx(sp, buf, BIN_CMD_IDENTIFY, seq, struct.pack("<H", 150), timeout_s=0.8)
        seq += 1
        ok_id0 = bin_txrx(sp, buf, BIN_CMD_IDENTIFY, seq, struct.pack("<H", 0), timeout_s=0.8)
        seq += 1
        ok_hstats = bin_txrx(sp, buf, BIN_CMD_STREAM_HOST_CTRL, seq, bytes([BIN_HOST_CTRL_GET_STATS]), timeout_s=0.8)
        seq += 1
        ok_hreset = bin_txrx(sp, buf, BIN_CMD_STREAM_HOST_CTRL, seq, bytes([BIN_HOST_CTRL_RESET_STATS]), timeout_s=0.8)
        seq += 1
        ok_scan0 = bin_txrx(sp, buf, BIN_CMD_SCAN, seq, b"\x00", timeout_s=0.8)
        seq += 1
        ok_scan1 = bin_txrx(sp, buf, BIN_CMD_SCAN, seq, struct.pack("<BH", 1, 250), timeout_s=2.0)
        seq += 1
        sle_nolink = bin_txrx(sp, buf, BIN_CMD_DAP_SLE, seq, b"\x00\x02", timeout_s=0.8)
        seq += 1

        passed_ctrl = (
            bool(unk and unk[1] == BIN_STATUS_UNKNOWN_CMD)
            and bool(bad_reboot and bad_reboot[1] == BIN_STATUS_PARAM_ERR)
            and bool(bad_id and bad_id[1] == BIN_STATUS_PARAM_ERR)
            and bool(bad_scan and bad_scan[1] == BIN_STATUS_PARAM_ERR)
            and bool(bad_peer and bad_peer[1] == BIN_STATUS_PARAM_ERR)
            and bool(bad_intv and bad_intv[1] == BIN_STATUS_PARAM_ERR)
            and bool(bad_hctrl and bad_hctrl[1] == BIN_STATUS_PARAM_ERR)
            and bool(ok_id and ok_id[1] == BIN_STATUS_OK)
            and bool(ok_id0 and ok_id0[1] == BIN_STATUS_OK)
            and bool(ok_hstats and ok_hstats[1] == BIN_STATUS_OK and len(ok_hstats[3]) == 48)
            and bool(ok_hreset and ok_hreset[1] == BIN_STATUS_OK)
            and bool(ok_scan0 and ok_scan0[1] == BIN_STATUS_OK)
            and bool(ok_scan1 and ok_scan1[1] == BIN_STATUS_OK)
            and bool(sle_nolink and sle_nolink[1] == BIN_STATUS_SLE_LINK)
        )
        suite.record(
            "Binary unknown cmd, param bounds, IDENTIFY/SCAN/HOST_CTRL, SLE_LINK error",
            passed_ctrl,
            f"unk={unk[1] if unk else None}, bad_reb={bad_reboot[1] if bad_reboot else None}, "
            f"bad_peer={bad_peer[1] if bad_peer else None}, bad_intv={bad_intv[1] if bad_intv else None}, "
            f"scan1={ok_scan1[1] if ok_scan1 else None}, sle_nolink={sle_nolink[1] if sle_nolink else None}",
            phase="protocol",
        )
        if not exit_binary(sp, buf, seq):
            ensure_at_mode(sp)
    except Exception as exc:
        suite.record("Binary edge cases exception", False, repr(exc), phase="protocol")
        ensure_at_mode(sp)


def run_sle_link_suite(
    port: str,
    suite: Suite,
    layout: TargetLayout,
    *,
    high_baud: int = 2_000_000,
    reconnect_cycles: int = 5,
    session_cycles: int = 10,
) -> None:
    """Run dual-board SLE link negotiation, dynamic interval switching, AT+E5SLE, and NV-bond reconnect stress."""
    peer_mac = ""
    expected_dpidr = layout.expected_dpidr
    expected_dp_rsp = b""

    # 1. SLE link negotiation + remote Target DAP_Info + dynamic interval switching
    with closing(SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=0x0C, link_wait_s=8.0)) as b:
        st = b.query_status()
        peer_mac = st["peer_mac"]
        ser = b.exchange(b"\x00\x03")
        tdev = b.exchange(b"\x00\x09")
        psz = b.exchange(b"\x00\xff")
        pcnt = b.exchange(b"\x00\xfe")
        ok_link = (
            st["link_state"] == "READY"
            and st["host_ready"]
            and bool(st["local_mac"])
            and bool(peer_mac)
            and st["tx_phy"] in ("4M", "2M")
            and st["mtu_size"] >= 1400
            and st["conn_interval"] == 12
            and st["sle_rssi"] < 0
            and f"NEARDAP-{peer_mac}".encode() in ser
            and b"Near-DAP" in tdev
            and psz == struct.pack("<BBH", 0, 2, 1024)
            and pcnt == b"\x00\x01\x06"
        )
        suite.record(
            "SLE link negotiation (PHY, MCS, MTU, 1.50ms) & remote Target DAP_Info",
            ok_link,
            f"state={st['link_state']} {st['local_mac']}<->{peer_mac} PHY={st['tx_phy']} MCS={st['mcs']} "
            f"MTU={st['mtu_size']} intv={st['conn_interval_ms']}ms RSSI={st['sle_rssi']}dBm",
            st,
            phase="link",
        )

        expected_dpidr = detect_expected_dpidr(b, expected_dpidr, khz=4000)
        expected_dp_rsp = b"\x05\x01\x01" + struct.pack("<I", expected_dpidr)

        intv_checks = {}
        swd_connect(b, 4000)
        try:
            for slots in (0x0C, 0x10, 0x20, 0x40, 0x0C):
                st_i = set_sle_interval(b, slots)
                dp = b.exchange(DPIDR_READ)
                intv_checks[f"0x{slots:02X}"] = (st_i["conn_interval"] == slots and dp == expected_dp_rsp)
        finally:
            swd_disconnect(b)
        suite.record(
            "SLE dynamic connection interval switching (1.5/2/4/8/1.5 ms) + DPIDR",
            all(intv_checks.values()),
            str(intv_checks),
            phase="link",
        )

    # 2. Legacy AT+E5SLE check
    time.sleep(0.15)
    sp = Win32SerialPort(port, 115200)
    try:
        sp.flush_input()

        def at_sle(tag: str, payload: bytes) -> Optional[bytes]:
            lines = at_cmd(sp, f"AT+E5SLE={tag}{payload.hex().upper()}", timeout_s=3.0)
            for ln in lines:
                if ln.startswith(f"+E5DAP:{tag}"):
                    return bytes.fromhex(ln[len(f"+E5DAP:{tag}") :])
            if "OK" in lines:
                ln = at_wait_prefix(sp, f"+E5DAP:{tag}", timeout_s=2.5)
                if ln:
                    return bytes.fromhex(ln[len(f"+E5DAP:{tag}") :])
            return None

        r_ser = at_sle("0001", b"\x00\x03")
        r_c = at_sle("0002", b"\x02\x01")
        at_sle("0003", struct.pack("<BI", 0x11, 2_000_000))
        at_sle("0004", b"\x13\x00")
        at_sle("0005", bytes([0x12, 56]) + b"\xff" * 7)
        at_sle("0006", bytes([0x12, 16]) + b"\x9e\xe7")
        at_sle("0007", bytes([0x12, 64]) + b"\xff" * 7 + b"\x00")
        at_dp_ok = sum(1 for i in range(5) if at_sle(f"{0x10 + i:04X}", DPIDR_READ) == expected_dp_rsp)
        r_d = at_sle("0020", b"\x03")
        suite.record(
            "Legacy AT+E5SLE over-the-air SWD (DAP_Info + 5x DPIDR)",
            r_ser is not None and peer_mac.encode() in r_ser and r_c == b"\x02\x01" and at_dp_ok == 5 and r_d == b"\x03\x00",
            f"target_ser_ok={r_ser is not None and peer_mac.encode() in r_ser}, dpidr={at_dp_ok}/5",
            phase="link",
        )
    finally:
        sp.close()

    # 3. Full SLE radio teardown -> encrypted NV-bond reconnect (CRIT-03 / Stage 6A)
    reconn_ok = 0
    reconn_ms = []
    for _ in range(reconnect_cycles):
        time.sleep(0.15)
        sp = Win32SerialPort(port, 115200)
        try:
            sp.flush_input()
            lines = at_cmd(sp, "AT+E5MODE=IDLE", timeout_s=2.0)
            if "+E5MODE:IDLE" not in lines:
                continue
            time.sleep(0.4)
        finally:
            sp.close()
        t0 = time.perf_counter()
        with closing(SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=0x0C, link_wait_s=8.0)) as b:
            reconn_ms.append(round((time.perf_counter() - t0) * 1000.0, 1))
            st = b.query_status()
            swd_connect(b, 4000)
            dp = b.exchange(DPIDR_READ)
            swd_disconnect(b)
            if st["link_state"] == "READY" and st["peer_mac"] == peer_mac and st["mtu_size"] >= 1400 and dp == expected_dp_rsp:
                reconn_ok += 1
    suite.record(
        f"{reconnect_cycles}x Full SLE radio teardown -> encrypted NV-bond reconnect (CRIT-03)",
        reconn_ok == reconnect_cycles,
        f"ok={reconn_ok}/{reconnect_cycles}, reconnect_ms={reconn_ms}",
        {"reconnect_ms": reconn_ms},
        phase="link",
    )

    # 4. Rapid binary session open/DPIDR/close cycles over live SLE link
    sess_ok = 0
    for _ in range(session_cycles):
        with closing(SerialDapBackend(port, wireless=True, high_baud=high_baud, sle_interval=0x0C, link_wait_s=6.0)) as b:
            swd_connect(b, 8000)
            dp = b.exchange(DPIDR_READ)
            swd_disconnect(b)
            if dp == expected_dp_rsp:
                sess_ok += 1
    suite.record(
        f"{session_cycles}x rapid SLE binary session open/DPIDR/close cycles",
        sess_ok == session_cycles,
        f"ok={sess_ok}/{session_cycles}",
        phase="link",
    )
