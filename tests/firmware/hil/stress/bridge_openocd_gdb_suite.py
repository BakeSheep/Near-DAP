# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Host bridges (USB/IP v2 & HID, OpenOcdTcpBridge), OpenOCD Flash/Dump/Verify, and GDB debug stress suites."""

from __future__ import annotations

import pathlib
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import closing
from typing import Any, Optional

import near_dap
from near_dap.backends import SerialDapBackend, WifiTcpDapBackend
from near_dap.benchmark import benchmark as dap_benchmark
from near_dap.benchmark import tcp_exchange, tcp_exchange_batch
from near_dap.constants import (
    DEFAULT_PID,
    DEFAULT_VID,
    OP_REP_DEVLIST,
    OP_REP_IMPORT,
    OP_REQ_DEVLIST,
    OP_REQ_IMPORT,
    STREAM_FLAG_AUTO_ATTACH,
    STREAM_FLAG_DELTA_TS,
    STREAM_STATUS_OK,
    USBIP_CMD_SUBMIT,
    USBIP_CMD_UNLINK,
    USBIP_DIR_IN,
    USBIP_DIR_OUT,
    USBIP_RET_SUBMIT,
    USBIP_RET_UNLINK,
    USBIP_VERSION,
)
from near_dap.descriptors import VirtualCmsisDapDescriptors
from near_dap.openocd_bench import find_openocd
from near_dap.protocol import StreamVar, recv_exact
from near_dap.tcp_bridge import OpenOcdTcpBridge
from near_dap.usbip_server import UsbipServer

from .common import (
    DPIDR_READ,
    SELECT_SWD,
    Suite,
    TargetLayout,
    build_elf_flash_image,
    detect_expected_dpidr,
    find_gdb,
    free_tcp_port,
    sha256_short,
)

_WRITE_RE = re.compile(r"wrote\s+(\d+)\s+bytes.*?in\s+([\d.]+)s\s+\(([\d.]+)\s+KiB/s\)", re.I)
_VERIFY_RE = re.compile(r"verified\s+(\d+)\s+bytes\s+in\s+([\d.]+)s\s+\(([\d.]+)\s+KiB/s\)", re.I)
_DUMP_RE = re.compile(r"dumped\s+(\d+)\s+bytes\s+in\s+([\d.]+)s\s+\(([\d.]+)\s+KiB/s\)", re.I)


def parse_openocd_flash_metrics(output: str) -> dict[str, Any]:
    """Parse OpenOCD write/verify/dump throughput lines and status banners."""
    m_wr = _WRITE_RE.search(output)
    m_vf = _VERIFY_RE.search(output)
    m_dm = _DUMP_RE.search(output)
    return {
        "programming_finished": "** Programming Finished **" in output,
        "verified_ok": "** Verified OK **" in output or bool(m_vf),
        "write_bytes": int(m_wr.group(1)) if m_wr else None,
        "write_s": float(m_wr.group(2)) if m_wr else None,
        "write_KiB_s": float(m_wr.group(3)) if m_wr else None,
        "verify_bytes": int(m_vf.group(1)) if m_vf else None,
        "verify_s": float(m_vf.group(2)) if m_vf else None,
        "verify_KiB_s": float(m_vf.group(3)) if m_vf else None,
        "dump_bytes": int(m_dm.group(1)) if m_dm else None,
        "dump_s": float(m_dm.group(2)) if m_dm else None,
        "dump_KiB_s": float(m_dm.group(3)) if m_dm else None,
    }


def build_gdb_batch_script(
    gdb_port: int,
    layout: TargetLayout,
    *,
    hbreak_hits: int = 20,
    stepi_count: int = 50,
    halt_resume_cycles: int = 20,
) -> str:
    """Build a deterministic GDB batch script adapting to lab/FreeRTOS or generic Cortex-M targets."""
    py_exe = sys.executable.replace("\\", "/")
    lines = [
        "set pagination off",
        "set confirm off",
        "set mem inaccessible-by-default off",
        f"target extended-remote 127.0.0.1:{gdb_port}",
        "echo ===THREADS===\\n",
        "info threads",
        "echo ===SYMBOLS===\\n",
    ]
    if layout.has_lab_symbols:
        lines.extend(
            [
                'printf "INIT_STAGE=0x%x\\n", g_labStatus.init_stage',
                'printf "INIT_ERR=%u\\n", g_labStatus.init_error',
                'printf "UWTICK_0=%u\\n", uwTick',
            ]
        )
    else:
        lines.append(f'printf "TICK_MEM=0x%x\\n", *(unsigned int *)0x{layout.tick_addr:08x}')

    if layout.gdb_hbreak_symbol:
        lines.append("echo ===HBREAK===\\n")
        lines.append(f"hbreak {layout.gdb_hbreak_symbol}")
        for i in range(hbreak_hits):
            lines.append("continue")
            lines.append(f'printf "BP_HIT_{i} PC=0x%x\\n", $pc')
        lines.append("bt 5")
        lines.append("delete breakpoints")

    lines.append("echo ===STEPI===\\n")
    lines.append('printf "PC_BEFORE_STEP=0x%x\\n", $pc')
    for _ in range(stepi_count):
        lines.append("stepi")
    lines.append('printf "PC_AFTER_STEP=0x%x\\n", $pc')

    lines.append("echo ===MEMWRITE===\\n")
    if layout.has_lab_symbols:
        lines.extend(
            [
                'printf "BURN_BEFORE=%u\\n", g_labStatus.burn_cycles',
                "set g_labControl.cpu_burn_percent = 30",
                'printf "BURN_SET=%u\\n", g_labControl.cpu_burn_percent',
                "monitor resume",
                f'shell "{py_exe}" -c "import time; time.sleep(0.35)"',
                "monitor halt",
                "flushregs",
                'printf "BURN_AFTER=%u\\n", g_labStatus.burn_cycles',
                "set g_labControl.cpu_burn_percent = 0",
                'printf "BURN_RESTORED=%u\\n", g_labControl.cpu_burn_percent',
            ]
        )
    else:
        addr = layout.inline_write_addr
        lines.extend(
            [
                f"set $orig_word = *(unsigned int *)0x{addr:08x}",
                f"set *(unsigned int *)0x{addr:08x} = 0x5A5ACAFE",
                f'printf "MEM_READBACK=0x%x\\n", *(unsigned int *)0x{addr:08x}',
                f"set *(unsigned int *)0x{addr:08x} = $orig_word",
                f'printf "MEM_RESTORED=%u\\n", (*(unsigned int *)0x{addr:08x} == $orig_word)',
            ]
        )

    lines.append("echo ===HALTRESUME===\\n")
    for _ in range(halt_resume_cycles):
        lines.append("monitor resume")
        lines.append("monitor halt")
    lines.append("echo ===HALTRESUME_DONE===\\n")
    lines.append("monitor reset run")
    lines.append("detach")
    lines.append("quit")
    return "\n".join(lines) + "\n"


def parse_gdb_batch_output(
    output: str,
    layout: TargetLayout,
    *,
    expected_hbreak_hits: int = 20,
) -> tuple[bool, dict[str, Any]]:
    """Parse GDB batch transcript and evaluate pass criteria."""
    bp_hits = len(re.findall(r"BP_HIT_\d+\s+PC=0x[0-9a-fA-F]+", output))
    m_pc0 = re.search(r"PC_BEFORE_STEP=0x([0-9a-fA-F]+)", output)
    m_pc1 = re.search(r"PC_AFTER_STEP=0x([0-9a-fA-F]+)", output)
    hr_done = "===HALTRESUME_DONE===" in output
    thread_lines = [ln for ln in output.splitlines() if re.match(r"^\s*\*?\s+\d+\s+Thread\s+", ln)]

    metrics: dict[str, Any] = {
        "threads": len(thread_lines),
        "bp_hits": bp_hits,
        "pc_before": f"0x{m_pc0.group(1)}" if m_pc0 else None,
        "pc_after": f"0x{m_pc1.group(1)}" if m_pc1 else None,
        "hr_done": hr_done,
    }
    step_ok = m_pc0 is not None and m_pc1 is not None and m_pc0.group(1) != m_pc1.group(1)
    bp_ok = (bp_hits == expected_hbreak_hits) if layout.gdb_hbreak_symbol else True
    rtos_ok = (len(thread_lines) >= 2) if layout.has_freertos else True

    if layout.has_lab_symbols:
        m_init = re.search(r"INIT_STAGE=0x([0-9a-fA-F]+)", output)
        m_b0 = re.search(r"BURN_BEFORE=(\d+)", output)
        m_b1 = re.search(r"BURN_AFTER=(\d+)", output)
        m_br = re.search(r"BURN_RESTORED=(\d+)", output)
        burn_delta = (int(m_b1.group(1)) - int(m_b0.group(1))) if (m_b0 and m_b1) else 0
        metrics["init_stage"] = f"0x{m_init.group(1)}" if m_init else None
        metrics["burn_delta"] = burn_delta
        mem_ok = (
            m_init is not None
            and int(m_init.group(1), 16) == 0xC0DE
            and burn_delta > 0
            and m_br is not None
            and m_br.group(1) == "0"
        )
    else:
        m_rb = re.search(r"MEM_READBACK=0x([0-9a-fA-F]+)", output)
        m_rs = re.search(r"MEM_RESTORED=(\d+)", output)
        metrics["mem_readback"] = f"0x{m_rb.group(1)}" if m_rb else None
        mem_ok = (
            m_rb is not None
            and int(m_rb.group(1), 16) == 0x5A5ACAFE
            and m_rs is not None
            and m_rs.group(1) == "1"
        )

    passed = step_ok and bp_ok and rtos_ok and mem_ok and hr_done
    return passed, metrics


def _usbip_submit_raw(
    sock: socket.socket,
    seqnum: int,
    direction: int,
    ep: int,
    buf_len: int,
    setup: bytes = b"\x00" * 8,
    out_data: bytes = b"",
) -> None:
    hdr = struct.pack(
        ">IIIIIIIiii8s",
        USBIP_CMD_SUBMIT,
        seqnum,
        0x00010001,
        direction,
        ep,
        0,
        buf_len,
        0,
        0,
        0,
        setup,
    )
    sock.sendall(hdr + out_data)


def _usbip_recv_ret(sock: socket.socket, *, is_in: bool = False) -> tuple[int, int, int, int, bytes]:
    hdr = recv_exact(sock, 48)
    if hdr is None:
        raise EOFError("USB/IP peer closed")
    cmd, seq, _devid, _direction, _ep, status, actual_len, _sf, _np, _ec = struct.unpack_from(">IIIIIiiiii", hdr, 0)
    data = b""
    if cmd == USBIP_RET_SUBMIT and is_in and actual_len > 0:
        d = recv_exact(sock, actual_len)
        if d is None:
            raise EOFError("USB/IP short IN payload")
        data = d
    return cmd, seq, status, actual_len, data


def _usbip_submit(
    sock: socket.socket,
    seqnum: int,
    direction: int,
    ep: int,
    buf_len: int,
    setup: bytes = b"\x00" * 8,
    out_data: bytes = b"",
) -> tuple[int, int, bytes]:
    _usbip_submit_raw(sock, seqnum, direction, ep, buf_len, setup, out_data)
    cmd, seq, status, actual_len, data = _usbip_recv_ret(sock, is_in=(direction == USBIP_DIR_IN))
    if cmd != USBIP_RET_SUBMIT or seq != seqnum:
        raise RuntimeError(f"Unexpected USB/IP ret: cmd={cmd}, seq={seq} (exp {seqnum})")
    return status, actual_len, data


def run_bridge_suite(
    port: str,
    suite: Suite,
    layout: TargetLayout,
    *,
    wireless: bool,
    high_baud: int = 2_000_000,
    quick: bool = False,
) -> None:
    """Run USB/IP v2 (Bulk 512B), USB/IP v1 (HID 64B), and OpenOcdTcpBridge DAP + TCP stream stress."""
    prefix = "SLE " if wireless else ""
    with closing(
        SerialDapBackend(
            port,
            wireless=wireless,
            high_baud=high_baud,
            sle_interval=0x0C if wireless else 0,
            link_wait_s=8.0,
        )
    ) as backend:
        expected_dpidr = detect_expected_dpidr(backend, layout.expected_dpidr, khz=8000)
        expected_dp_rsp = b"\x05\x01\x01" + struct.pack("<I", expected_dpidr)

        desc_v2 = VirtualCmsisDapDescriptors(
            protocol="v2",
            vid=DEFAULT_VID,
            pid=DEFAULT_PID,
            serial_number=backend.get_serial_number(),
            busid="1-1",
            max_packet_size=backend.packet_size,
        )
        usbip_srv = UsbipServer("127.0.0.1", 0, desc_v2, backend)
        tcp_srv = OpenOcdTcpBridge("127.0.0.1", 0, backend, max_packet_count=6)
        t_usb = threading.Thread(target=usbip_srv.serve_forever, daemon=True)
        t_tcp = threading.Thread(target=tcp_srv.serve_forever, daemon=True)
        t_usb.start()
        t_tcp.start()
        time.sleep(0.05)

        try:
            # 1. USB/IP v2 (512B Bulk) + 4-deep pipeline + UNLINK + TCP contention/handover
            with socket.create_connection(("127.0.0.1", usbip_srv.bound_port), timeout=3.0) as s:
                s.sendall(struct.pack(">HHI", USBIP_VERSION, OP_REQ_DEVLIST, 0))
                rep_hdr = recv_exact(s, 12)
                if rep_hdr is None:
                    raise EOFError("OP_REP_DEVLIST short header")
                ver, code, status, ndev = struct.unpack(">HHII", rep_hdr)
                if recv_exact(s, 316) is None:
                    raise EOFError("OP_REP_DEVLIST short body")
                devlist_ok = (ver, code, status, ndev) == (USBIP_VERSION, OP_REP_DEVLIST, 0, 1)

            n_pipe_batches = 15 if quick else (30 if wireless else 50)
            n_pipe_total = n_pipe_batches * 4
            n_blk127 = 10 if quick else (20 if wireless else 30)

            with socket.create_connection(("127.0.0.1", usbip_srv.bound_port), timeout=5.0) as usb:
                usb.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                usb.sendall(struct.pack(">HHI32s", USBIP_VERSION, OP_REQ_IMPORT, 0, b"1-1"))
                imp = recv_exact(usb, 8 + 312)
                if imp is None or struct.unpack_from(">HHI", imp, 0) != (USBIP_VERSION, OP_REP_IMPORT, 0):
                    raise RuntimeError("OP_REP_IMPORT failed")

                seq = 1
                st_dev, ln_dev, _ = _usbip_submit(
                    usb, seq, USBIP_DIR_IN, 0, 18, struct.pack("<BBHHH", 0x80, 0x06, 0x0100, 0, 18)
                )
                seq += 1
                st_ms, ln_ms, _ = _usbip_submit(
                    usb, seq, USBIP_DIR_IN, 0, 256, struct.pack("<BBHHH", 0xC0, 0x20, 0x0000, 0x0007, 256)
                )
                seq += 1
                enum_ok = st_dev == 0 and ln_dev == 18 and st_ms == 0 and ln_ms > 20

                def usb_dap(req: bytes) -> bytes:
                    nonlocal seq
                    st1, _, _ = _usbip_submit(usb, seq, USBIP_DIR_OUT, 1, len(req), out_data=req)
                    seq += 1
                    st2, _, rsp = _usbip_submit(usb, seq, USBIP_DIR_IN, 1, 512)
                    seq += 1
                    if st1 != 0 or st2 != 0:
                        raise RuntimeError(f"USB/IP bulk err: {st1}/{st2}")
                    return rsp

                psz_ok = usb_dap(b"\x00\xff") == struct.pack("<BBH", 0x00, 2, 512)
                if usb_dap(b"\x02\x01") != b"\x02\x01":
                    raise RuntimeError("USB/IP DAP_Connect failed")
                usb_dap(struct.pack("<BI", 0x11, 8_000_000))
                usb_dap(b"\x13\x00")
                usb_dap(bytes([0x12, len(SELECT_SWD) * 8]) + SELECT_SWD)

                pipe_ok = 0
                t0 = time.perf_counter()
                for _ in range(n_pipe_batches):
                    for _ in range(4):
                        _usbip_submit_raw(usb, seq, USBIP_DIR_OUT, 1, len(DPIDR_READ), out_data=DPIDR_READ)
                        seq += 1
                    in_seqs = []
                    for _ in range(4):
                        _usbip_submit_raw(usb, seq, USBIP_DIR_IN, 1, 512)
                        in_seqs.append(seq)
                        seq += 1
                    got_in = 0
                    for _ in range(8):
                        hdr = recv_exact(usb, 48)
                        if hdr is None:
                            raise EOFError("USB/IP pipelined EOF")
                        cmd, rseq, _d, _dir, _ep, st, al, _sf, _np, _ec = struct.unpack_from(">IIIIIiiiii", hdr, 0)
                        data = recv_exact(usb, al) if (cmd == USBIP_RET_SUBMIT and rseq in in_seqs and al > 0) else b""
                        if rseq in in_seqs:
                            got_in += 1
                            if st == 0 and data == expected_dp_rsp:
                                pipe_ok += 1
                    if got_in != 4:
                        raise RuntimeError(f"Expected 4 IN completions, got {got_in}")
                pipe_rps = n_pipe_total / (time.perf_counter() - t0)

                req127 = struct.pack("<BBHB", 0x06, 0, 127, 0x02)
                exp127 = struct.pack("<BHB", 0x06, 127, 1) + struct.pack("<I", expected_dpidr) * 127
                blk_ok = sum(1 for _ in range(n_blk127) if usb_dap(req127) == exp127)

                pending_seq = seq
                _usbip_submit_raw(usb, pending_seq, USBIP_DIR_IN, 1, 512)
                seq += 1
                unlink_seq = seq
                seq += 1
                usb.sendall(
                    struct.pack(">IIIIII24s", USBIP_CMD_UNLINK, unlink_seq, 0x00010001, 0, 0, pending_seq, b"\x00" * 24)
                )
                ret = _usbip_recv_ret(usb)
                unlink_ok = ret[0] == USBIP_RET_UNLINK and ret[1] == unlink_seq and ret[2] == near_dap.ERR_ECONNRESET

                tcp_peer = WifiTcpDapBackend("127.0.0.1", port=tcp_srv.bound_port, pipeline_depth=1)
                try:
                    peer_info = tcp_peer.exchange(b"\x00\x02")
                    peer_conn = tcp_peer.exchange(b"\x02\x01")
                    usb_still_ok = usb_dap(DPIDR_READ) == expected_dp_rsp
                finally:
                    tcp_peer.close()
                contention_ok = (b"E528H" in peer_info) and (peer_conn == b"\x02\x00") and usb_still_ok
                usb_dap(b"\x03")

            time.sleep(0.05)
            tcp_takeover = WifiTcpDapBackend("127.0.0.1", port=tcp_srv.bound_port, pipeline_depth=6)
            try:
                ok_t = tcp_takeover.exchange(b"\x02\x01") == b"\x02\x01"
                tcp_takeover.exchange(struct.pack("<BI", 0x11, 8_000_000))
                tcp_takeover.exchange(b"\x13\x00")
                tcp_takeover.exchange(bytes([0x12, len(SELECT_SWD) * 8]) + SELECT_SWD)
                takeover_ok = ok_t and tcp_takeover.exchange(DPIDR_READ) == expected_dp_rsp
                tcp_takeover.exchange(b"\x03")
            finally:
                tcp_takeover.close()

            suite.record(
                f"{prefix}USB/IP v2 (512B Bulk) + 4-deep pipeline + UNLINK + TCP contention/handover",
                devlist_ok
                and enum_ok
                and psz_ok
                and pipe_ok == n_pipe_total
                and blk_ok == n_blk127
                and unlink_ok
                and contention_ok
                and takeover_ok,
                f"devlist={devlist_ok}, enum={enum_ok}, psz512={psz_ok}, pipe4={pipe_ok}/{n_pipe_total}({pipe_rps:.1f}rps), "
                f"blk127={blk_ok}/{n_blk127}, unlink={unlink_ok}, contention={contention_ok}, takeover={takeover_ok}",
                phase="bridge",
            )

            # 2. OpenOcdTcpBridge DAP benchmark (w=1 vs w=6)
            class _Args:
                samples = 40 if quick else (80 if wireless else 120)
                warmup = 8
                swd_khz = 8000
                transport_only = False
                window = 1

            with socket.create_connection(("127.0.0.1", tcp_srv.bound_port), timeout=5.0) as s1:
                s1.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                _Args.window = 1
                res_w1 = dap_benchmark(
                    lambda req: tcp_exchange(s1, req), _Args, lambda req, c: tcp_exchange_batch(s1, req, c)
                )
            with socket.create_connection(("127.0.0.1", tcp_srv.bound_port), timeout=5.0) as s6:
                s6.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                _Args.window = 6
                res_w6 = dap_benchmark(
                    lambda req: tcp_exchange(s6, req), _Args, lambda req, c: tcp_exchange_batch(s6, req, c)
                )
            exp_hex = f"0x{expected_dpidr:08X}"
            suite.record(
                f"{prefix}OpenOcdTcpBridge 8MHz DAP benchmark (w=1 vs w=6 pipelined)",
                res_w1["dpidr"] == exp_hex and res_w6["dpidr"] == exp_hex,
                f"w1_255W={res_w1['dpidr_block']['swd_KiB_per_s']}KiB/s (p50={res_w1['dpidr_block']['p50_ms']}ms), "
                f"w6_255W={res_w6['dpidr_block']['swd_KiB_per_s']}KiB/s (rps_1x={res_w6['dpidr_rtt']['requests_per_s']})",
                {"w1": res_w1, "w6": res_w6},
                phase="bridge",
            )

            # 3. OpenOcdTcpBridge TCP autonomous streaming (Types 3/4/5) + inline MEM_OP
            if wireless:
                backend.set_conn_interval(0x20)
            tcp_strm = WifiTcpDapBackend("127.0.0.1", port=tcp_srv.bound_port, pipeline_depth=6)
            try:
                vars16 = [StreamVar(layout.tick_addr, 4)] + [StreamVar(a, 4) for a in layout.cont_48_addrs[:15]]
                t0_ns = time.perf_counter_ns()
                sr = tcp_strm.stream_start(
                    vars16,
                    2000,
                    swd_clock_hz=8_000_000,
                    flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
                    max_batch_bytes=1200,
                )
                sid = sr["session_id"]
                orig_w = tcp_strm.stream_mem_read(layout.inline_write_addr, size=4)["value"]
                batches = []
                mem_ok = 0
                dur_s = 1.5 if quick else 2.5
                dl = time.monotonic() + dur_s
                next_m = time.monotonic() + 0.1
                m_cnt = 0
                max_m = 8 if quick else 15
                try:
                    while time.monotonic() < dl:
                        bt = tcp_strm.read_stream_batch(timeout_s=0.05)
                        if bt is not None and bt.session_id == sid:
                            batches.append(bt)
                        if time.monotonic() >= next_m and m_cnt < max_m:
                            m_cnt += 1
                            v = 0x7CB00000 + m_cnt
                            w = tcp_strm.stream_mem_write(layout.inline_write_addr, v, size=4)
                            r = tcp_strm.stream_mem_read(layout.inline_write_addr, size=4)
                            if w["status"] == STREAM_STATUS_OK and r["status"] == STREAM_STATUS_OK and r["value"] == v:
                                mem_ok += 1
                            next_m += 0.12
                finally:
                    try:
                        tcp_strm.stream_mem_write(layout.inline_write_addr, orig_w, size=4)
                    except Exception:
                        pass
                    tgt = tcp_strm.stream_stop()
                d_dl = time.monotonic() + 0.30
                while time.monotonic() < d_dl:
                    bt = tcp_strm.read_stream_batch(timeout_s=0.05)
                    if bt is None:
                        break
                    if bt.session_id == sid:
                        batches.append(bt)
                span_s = max(1e-6, (time.perf_counter_ns() - t0_ns) / 1e9)
                pc_samples = sum(bt.sample_count for bt in batches)
                pc_bytes = sum(bt.raw_len for bt in batches)
                gaps = 0
                exp_s = None
                for bt in batches:
                    if exp_s is not None and bt.frame_seq != exp_s:
                        gaps += max(0, bt.frame_seq - exp_s)
                    exp_s = bt.frame_seq + 1
                ok_ts = (
                    pc_samples == tgt["samples_captured"]
                    and pc_samples > int(dur_s * 1200)
                    and gaps == 0
                    and tgt["swd_errors"] == 0
                    and tgt["batches_dropped_tx"] == 0
                    and mem_ok == m_cnt
                )
                suite.record(
                    f"{prefix}OpenOcdTcpBridge TCP streaming (Types 3/4/5, 16u32 @ 2kHz) + {m_cnt}x inline MEM_OP",
                    ok_ts,
                    f"samples={pc_samples}/{tgt['samples_captured']}, net={pc_bytes / span_s / 1024:.2f}KiB/s, "
                    f"gaps={gaps}, swd_err={tgt['swd_errors']}, mem_op={mem_ok}/{m_cnt}",
                    phase="bridge",
                )
            finally:
                tcp_strm.close()
                if wireless:
                    backend.set_conn_interval(0x0C)
        finally:
            usbip_srv.stop()
            tcp_srv.stop()
            t_usb.join(timeout=2.0)
            t_tcp.join(timeout=2.0)

        # 4. USB/IP v1 (HID 64B) loopback
        desc_hid = VirtualCmsisDapDescriptors(
            protocol="hid",
            vid=DEFAULT_VID,
            pid=DEFAULT_PID,
            serial_number=backend.get_serial_number(),
            busid="1-1",
            max_packet_size=64,
        )
        hid_srv = UsbipServer("127.0.0.1", 0, desc_hid, backend)
        t_hid = threading.Thread(target=hid_srv.serve_forever, daemon=True)
        t_hid.start()
        time.sleep(0.05)
        n_hid = 15 if quick else (30 if wireless else 50)
        try:
            with socket.create_connection(("127.0.0.1", hid_srv.bound_port), timeout=5.0) as usb:
                usb.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                usb.sendall(struct.pack(">HHI32s", USBIP_VERSION, OP_REQ_IMPORT, 0, b"1-1"))
                imp = recv_exact(usb, 8 + 312)
                if imp is None or struct.unpack_from(">HHI", imp, 0) != (USBIP_VERSION, OP_REP_IMPORT, 0):
                    raise RuntimeError("HID OP_REP_IMPORT failed")
                seq = 1
                st_hr, ln_hr, _ = _usbip_submit(
                    usb, seq, USBIP_DIR_IN, 0, 64, struct.pack("<BBHHH", 0x81, 0x06, 0x2200, 0, 64)
                )
                seq += 1

                def hid_dap(req: bytes) -> bytes:
                    nonlocal seq
                    pkt = req + b"\x00" * (64 - len(req))
                    st1, _, _ = _usbip_submit(usb, seq, USBIP_DIR_OUT, 1, 64, out_data=pkt)
                    seq += 1
                    st2, ln2, rsp = _usbip_submit(usb, seq, USBIP_DIR_IN, 1, 64)
                    seq += 1
                    if st1 != 0 or st2 != 0 or ln2 != 64:
                        raise RuntimeError(f"HID bulk err: {st1}/{st2}/{ln2}")
                    return rsp

                r_psz = hid_dap(b"\x00\xff")[:4]
                hid_dap(b"\x02\x01")
                hid_dap(struct.pack("<BI", 0x11, 4_000_000))
                hid_dap(b"\x13\x00")
                hid_dap(bytes([0x12, len(SELECT_SWD) * 8]) + SELECT_SWD)
                hid_dp_ok = sum(1 for _ in range(n_hid) if hid_dap(DPIDR_READ)[:7] == expected_dp_rsp)
                hid_dap(b"\x03")
            suite.record(
                f"{prefix}USB/IP v1 (HID 64B) enumeration + {n_hid}x DPIDR exchange",
                st_hr == 0 and ln_hr > 10 and r_psz == struct.pack("<BBH", 0, 2, 64) and hid_dp_ok == n_hid,
                f"hid_report_len={ln_hr}, psz64={r_psz.hex()}, dpidr={hid_dp_ok}/{n_hid}",
                phase="bridge",
            )
        finally:
            hid_srv.stop()
            t_hid.join(timeout=2.0)


def _openocd_scripts_dir(openocd_bin: str, explicit_scripts: Optional[str]) -> Optional[str]:
    if explicit_scripts:
        return explicit_scripts
    p = pathlib.Path(openocd_bin).resolve()
    for cand in (p.parent.parent / "openocd" / "scripts", p.parent.parent / "share" / "openocd" / "scripts"):
        if cand.is_dir():
            return str(cand)
    return None


def _run_openocd_cmd(
    openocd_bin: str,
    scripts_dir: Optional[str],
    tcp_port: int,
    target_cfg: str,
    cmds: list[str],
    *,
    speed_khz: int = 8000,
    timeout_s: float = 90.0,
) -> tuple[int, str, float]:
    args = [openocd_bin]
    if scripts_dir:
        args.extend(["-s", scripts_dir])
    args.extend(
        [
            "-c",
            "adapter driver cmsis-dap",
            "-c",
            "cmsis-dap backend tcp",
            "-c",
            "cmsis-dap tcp host 127.0.0.1",
            "-c",
            f"cmsis-dap tcp port {tcp_port}",
            "-c",
            "cmsis-dap tcp min_timeout 1",
            "-c",
            "transport select swd",
            "-f",
            target_cfg,
            "-c",
            "reset_config none",
            "-c",
            f"adapter speed {speed_khz}",
        ]
    )
    for c in cmds:
        args.extend(["-c", c])
    t0 = time.perf_counter()
    proc = subprocess.run(args, capture_output=True, timeout=timeout_s)
    elapsed = time.perf_counter() - t0
    out = ((proc.stdout or b"") + b"\n" + (proc.stderr or b"")).decode("utf-8", errors="replace")
    return proc.returncode, out, elapsed


def run_openocd_and_gdb_suite(
    port: str,
    suite: Suite,
    layout: TargetLayout,
    *,
    wireless: bool,
    run_openocd_phase: bool,
    run_gdb_phase: bool,
    high_baud: int = 2_000_000,
    openocd_path: Optional[str] = None,
    openocd_scripts: Optional[str] = None,
    gdb_path: Optional[str] = None,
    target_cfg: str = "target/stm32h7x.cfg",
    cpu_target_name: str = "stm32h7x.cpu0",
    skip_flash: bool = False,
    quick: bool = False,
) -> None:
    """Run OpenOCD verify/dump/flash matrix and GDB (+ optional FreeRTOS) batch debug stress."""
    prefix = "SLE " if wireless else ""
    if layout.elf_path is None:
        suite.record(
            f"{prefix}OpenOCD/GDB setup",
            False,
            "--elf PATH is required for openocd and gdb phases",
            phase="openocd" if run_openocd_phase else "gdb",
        )
        return

    openocd_bin = find_openocd(openocd_path)
    if not openocd_bin:
        suite.record(
            f"{prefix}OpenOCD discovery",
            False,
            "OpenOCD with cmsis-dap TCP backend not found (pass --openocd PATH)",
            phase="openocd" if run_openocd_phase else "gdb",
        )
        return
    scripts_dir = _openocd_scripts_dir(openocd_bin, openocd_scripts)
    gdb_bin = find_gdb(gdb_path) if run_gdb_phase else None
    if run_gdb_phase and not gdb_bin:
        suite.record(
            f"{prefix}GDB discovery",
            False,
            "arm-none-eabi-gdb not found on PATH (pass --gdb PATH)",
            phase="gdb",
        )
        run_gdb_phase = False

    elf_posix = layout.elf_path.as_posix()
    expected_flash, segs = build_elf_flash_image(
        layout.elf_path, flash_base=layout.flash_base, image_size=layout.flash_dump_len
    )
    expected_sha = sha256_short(expected_flash)

    with tempfile.TemporaryDirectory(prefix="neardap_hil_") as tmp_str:
        tmp_dir = pathlib.Path(tmp_str)
        with closing(
            SerialDapBackend(
                port,
                wireless=wireless,
                high_baud=high_baud,
                sle_interval=0x0C if wireless else 0,
                link_wait_s=8.0,
            )
        ) as backend:
            tcp_srv = OpenOcdTcpBridge("127.0.0.1", 0, backend)
            t_tcp = threading.Thread(target=tcp_srv.serve_forever, daemon=True)
            t_tcp.start()
            time.sleep(0.05)

            try:
                if run_openocd_phase:
                    # 1. Pre-flash verify_image
                    rc, out, dt = _run_openocd_cmd(
                        openocd_bin,
                        scripts_dir,
                        tcp_srv.bound_port,
                        target_cfg,
                        ["init", "halt", f"verify_image {elf_posix}", "resume", "exit"],
                        speed_khz=4000,
                    )
                    suite.record(
                        f"{prefix}OpenOCD pre-flash verify_image (4 MHz)",
                        rc == 0 and "verified" in out.lower(),
                        f"rc={rc}, time={dt:.2f}s, flash_sha={expected_sha}, segs={len(segs)}",
                        phase="openocd",
                    )

                    # 2. Byte-exact Flash dump_image vs ELF PT_LOAD image
                    dump_plan = (
                        [("4M_1.5ms", 4000, 0x0C), ("8M_4.0ms", 8000, 0x20)]
                        if wireless
                        else [("4M", 4000, None), ("8M", 8000, None), ("12M", 12000, None)]
                    )
                    if quick:
                        dump_plan = dump_plan[:1]
                    dump_metrics = {}
                    dump_hashes = {}
                    dump_all_ok = True
                    for label, khz, intv in dump_plan:
                        if wireless and intv is not None:
                            backend.set_conn_interval(intv)
                        dpath = tmp_dir / f"dump_{label}.bin"
                        rc, out, dt = _run_openocd_cmd(
                            openocd_bin,
                            scripts_dir,
                            tcp_srv.bound_port,
                            target_cfg,
                            [
                                "init",
                                "halt",
                                f"dump_image {dpath.as_posix()} 0x{layout.flash_base:08x} 0x{layout.flash_dump_len:x}",
                                "resume",
                                "exit",
                            ],
                            speed_khz=khz,
                        )
                        parsed = parse_openocd_flash_metrics(out)
                        if rc == 0 and dpath.exists():
                            raw = dpath.read_bytes()
                            exact = raw == expected_flash
                            dump_hashes[label] = sha256_short(raw)
                            dump_metrics[label] = {
                                "wall_s": round(dt, 2),
                                "KiB_s": parsed["dump_KiB_s"],
                                "exact_match": exact,
                            }
                            if not exact:
                                dump_all_ok = False
                        else:
                            dump_metrics[label] = {"rc": rc, "wall_s": round(dt, 2)}
                            dump_all_ok = False
                    suite.record(
                        f"{prefix}OpenOCD {layout.flash_dump_len // 1024} KiB Flash dump byte-exact vs ELF PT_LOAD",
                        dump_all_ok and set(dump_hashes.values()) == {expected_sha},
                        f"expected={expected_sha}, hashes={dump_hashes}, metrics={dump_metrics}",
                        dump_metrics,
                        phase="openocd",
                    )

                    # 3. Repeated OpenOCD Flash program + verify + reset stress
                    if not skip_flash:
                        if wireless:
                            flash_plan = (
                                [("8M_1.5ms", 8000, 0x0C, 1)]
                                if quick
                                else [
                                    ("4M_1.5ms", 4000, 0x0C, 2),
                                    ("8M_4.0ms", 8000, 0x20, 3),
                                    ("8M_1.5ms", 8000, 0x0C, 2),
                                    ("12M_4.0ms", 12000, 0x20, 1),
                                ]
                            )
                        else:
                            flash_plan = (
                                [("8M", 8000, None, 1)]
                                if quick
                                else [("4M", 4000, None, 2), ("8M", 8000, None, 3), ("12M", 12000, None, 1)]
                            )
                        flash_runs = []
                        need_restore = False
                        for label, khz, intv, count in flash_plan:
                            if wireless and intv is not None:
                                backend.set_conn_interval(intv)
                            for run_idx in range(1, count + 1):
                                rc, out, dt = _run_openocd_cmd(
                                    openocd_bin,
                                    scripts_dir,
                                    tcp_srv.bound_port,
                                    target_cfg,
                                    [f"program {elf_posix} verify reset exit"],
                                    speed_khz=khz,
                                )
                                parsed = parse_openocd_flash_metrics(out)
                                ok_run = rc == 0 and parsed["programming_finished"] and parsed["verified_ok"]
                                if not ok_run:
                                    need_restore = True
                                rec = {
                                    "profile": label,
                                    "khz": khz,
                                    "run": run_idx,
                                    "ok": ok_run,
                                    "wall_s": round(dt, 2),
                                    "write_KiB_s": parsed["write_KiB_s"],
                                    "verify_KiB_s": parsed["verify_KiB_s"],
                                }
                                flash_runs.append(rec)
                                print(
                                    f"  [{prefix}Flash {label} #{run_idx}] ok={ok_run} wall={dt:.2f}s "
                                    f"wr={rec['write_KiB_s']}KiB/s vf={rec['verify_KiB_s']}KiB/s",
                                    flush=True,
                                )
                        if need_restore:
                            if wireless:
                                backend.set_conn_interval(0x20)
                            _run_openocd_cmd(
                                openocd_bin,
                                scripts_dir,
                                tcp_srv.bound_port,
                                target_cfg,
                                [f"program {elf_posix} verify reset exit"],
                                speed_khz=8000,
                            )
                        passed_n = sum(1 for r in flash_runs if r["ok"])
                        walls = [f"{r['profile']}:{r['wall_s']}s" for r in flash_runs]
                        suite.record(
                            f"{prefix}OpenOCD Flash program+verify+reset matrix",
                            passed_n == len(flash_runs),
                            f"ok={passed_n}/{len(flash_runs)}, walls={walls}",
                            {"runs": flash_runs},
                            phase="openocd",
                        )

                if run_gdb_phase and gdb_bin:
                    if wireless:
                        backend.set_conn_interval(0x0C)
                    time.sleep(0.8)
                    gdb_port, tcl_port, telnet_port = free_tcp_port(), free_tcp_port(), free_tcp_port()
                    oocd_log = tmp_dir / "openocd_gdb.log"
                    oocd_args = [openocd_bin]
                    if scripts_dir:
                        oocd_args.extend(["-s", scripts_dir])
                    oocd_args.extend(
                        [
                            "-c",
                            f"gdb_port {gdb_port}",
                            "-c",
                            f"tcl_port {tcl_port}",
                            "-c",
                            f"telnet_port {telnet_port}",
                            "-c",
                            "adapter driver cmsis-dap",
                            "-c",
                            "cmsis-dap backend tcp",
                            "-c",
                            "cmsis-dap tcp host 127.0.0.1",
                            "-c",
                            f"cmsis-dap tcp port {tcp_srv.bound_port}",
                            "-c",
                            "cmsis-dap tcp min_timeout 1",
                            "-c",
                            "transport select swd",
                            "-f",
                            target_cfg,
                            "-c",
                            "reset_config none",
                            "-c",
                            f"adapter speed {4000 if wireless else 8000}",
                        ]
                    )
                    if layout.has_freertos:
                        oocd_args.extend(["-c", f"{cpu_target_name} configure -rtos FreeRTOS"])

                    with oocd_log.open("wb") as log_fh:
                        oocd_proc = subprocess.Popen(oocd_args, stdout=log_fh, stderr=subprocess.STDOUT)
                        try:
                            ready = False
                            dl = time.monotonic() + 15.0
                            while time.monotonic() < dl:
                                if oocd_proc.poll() is not None:
                                    break
                                txt = oocd_log.read_bytes().decode("utf-8", errors="replace")
                                if f"Listening on port {gdb_port} for gdb connections" in txt:
                                    ready = True
                                    break
                                time.sleep(0.1)
                            if not ready:
                                txt = oocd_log.read_bytes().decode("utf-8", errors="replace")
                                suite.record(
                                    f"{prefix}OpenOCD GDB server startup",
                                    False,
                                    f"rc={oocd_proc.poll()}, tail={txt[-400:]}",
                                    phase="gdb",
                                )
                                return

                            n_bp = 5 if quick else 20
                            n_step = 20 if quick else 50
                            n_hr = 8 if quick else 20
                            gdb_script = tmp_dir / "stress.gdb"
                            gdb_script.write_text(
                                build_gdb_batch_script(
                                    gdb_port,
                                    layout,
                                    hbreak_hits=n_bp,
                                    stepi_count=n_step,
                                    halt_resume_cycles=n_hr,
                                ),
                                encoding="utf-8",
                            )
                            t0 = time.perf_counter()
                            gdb_proc = subprocess.run(
                                [gdb_bin, "-q", "-batch", "-x", str(gdb_script), str(layout.elf_path)],
                                capture_output=True,
                                timeout=240.0 if wireless else 120.0,
                            )
                            gdb_dt = time.perf_counter() - t0
                            gout = ((gdb_proc.stdout or b"") + b"\n" + (gdb_proc.stderr or b"")).decode(
                                "utf-8", errors="replace"
                            )
                            parsed_ok, g_metrics = parse_gdb_batch_output(gout, layout, expected_hbreak_hits=n_bp)
                            g_metrics["gdb_time_s"] = round(gdb_dt, 2)
                            suite.record(
                                f"{prefix}GDB + OpenOCD debug stress ({'FreeRTOS, ' if layout.has_freertos else ''}"
                                f"{n_bp}x hbreak, {n_step}x stepi, live write, {n_hr}x halt/resume)",
                                gdb_proc.returncode == 0 and parsed_ok,
                                f"rc={gdb_proc.returncode} ({gdb_dt:.1f}s), threads={g_metrics['threads']}, "
                                f"bp={g_metrics['bp_hits']}/{n_bp}, step={g_metrics['pc_before']}->{g_metrics['pc_after']}, "
                                f"hr={g_metrics['hr_done']}",
                                g_metrics,
                                phase="gdb",
                            )
                        finally:
                            oocd_proc.terminate()
                            try:
                                oocd_proc.wait(timeout=5.0)
                            except subprocess.TimeoutExpired:
                                oocd_proc.kill()
            finally:
                tcp_srv.stop()
                t_tcp.join(timeout=2.0)
