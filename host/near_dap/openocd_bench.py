# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""OpenOCD full & segmented flash benchmark runner with SSH tunnel calibration."""

from __future__ import annotations

import contextlib
import math
import os
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
from typing import Iterator, Optional

from .backends import DapBackend, SerialDapBackend
from .constants import DEFAULT_SLE_INTERVAL, FW_FEAT_SLE_RX_DMA_ACTIVE
from .elf_symbols import TargetProfile
from .tcp_bridge import OpenOcdTcpBridge

_SEG_RE = re.compile(
    r"NEARDAP_SEG\s+init_ms=(\d+)\s+erase_ms=(\d+)\s+write_ms=(\d+)\s+verify_ms=(\d+)\s+reset_ms=(\d+)\s+total_ms=(\d+)"
)
_WROTE_RE = re.compile(r"wrote\s+(\d+)\s+bytes\s+from\s+file\s+.*?\s+in\s+([0-9.]+)s\s+\(([0-9.]+)\s+KiB/s\)")
_VERIFIED_RE = re.compile(r"verified\s+(\d+)\s+bytes\s+in\s+([0-9.]+)s\s+\(([0-9.]+)\s+KiB/s\)")


def _supports_cmsis_dap_tcp(openocd_bin: str) -> bool:
    try:
        proc = subprocess.run(
            [openocd_bin, "-c", "adapter driver cmsis-dap", "-c", "cmsis-dap backend tcp", "-c", "exit"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=5,
            check=False,
        )
        return proc.returncode == 0
    except Exception:
        return False


def _iter_emberprobe_openocd_candidates() -> list[pathlib.Path]:
    out: list[pathlib.Path] = []
    roots: list[pathlib.Path] = []
    appdata = os.environ.get("APPDATA")
    if appdata:
        roots.append(pathlib.Path(appdata) / "Code" / "User" / "globalStorage" / "bakesheep.emberprobe" / "emberprobe")
    home = pathlib.Path.home()
    roots.append(home / ".config" / "Code" / "User" / "globalStorage" / "bakesheep.emberprobe" / "emberprobe")
    roots.append(home / ".vscode" / "extensions")
    exe_name = "openocd.exe" if sys.platform == "win32" else "openocd"
    for root in roots:
        if not root.is_dir():
            continue
        for match in sorted(root.glob(f"openocd-*/bin/{exe_name}"), reverse=True):
            if match.is_file():
                out.append(match)
    return out


def find_openocd(explicit_path: Optional[str] = None) -> Optional[str]:
    if explicit_path:
        p = pathlib.Path(explicit_path)
        if p.is_file():
            return str(p)
        raise FileNotFoundError(f"OpenOCD binary not found at: {explicit_path}")
    path_hit: Optional[str] = None
    for candidate in ("openocd", "openocd.exe"):
        found = shutil.which(candidate)
        if found:
            path_hit = found
            break
    if path_hit and _supports_cmsis_dap_tcp(path_hit):
        return path_hit
    for cand in _iter_emberprobe_openocd_candidates():
        if _supports_cmsis_dap_tcp(str(cand)):
            return str(cand)
    return path_hit


def _pick_free_local_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _wait_tcp_listening(host: str, port: int, timeout_s: float = 8.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            with socket.create_connection((host, port), timeout=0.3):
                return
        except OSError:
            time.sleep(0.1)
    raise TimeoutError(f"Timed out waiting for TCP forward {host}:{port}")


def parse_openocd_output(output: str) -> dict:
    """Extract programming/verification success flags and NEARDAP_SEG timings from OpenOCD output."""
    parsed: dict = {
        "programming_finished": "** Programming Finished **" in output,
        "verified_ok": "** Verified OK **" in output or bool(_VERIFIED_RE.search(output)),
        "speed_fallback": "speed_fallback" in output.lower(),
    }
    m_wrote = _WROTE_RE.search(output)
    if m_wrote:
        parsed["openocd_wrote_bytes"] = int(m_wrote.group(1))
        parsed["openocd_write_s"] = float(m_wrote.group(2))
        parsed["openocd_write_KiB_per_s"] = float(m_wrote.group(3))
    m_ver = _VERIFIED_RE.search(output)
    if m_ver:
        parsed["openocd_verified_bytes"] = int(m_ver.group(1))
        parsed["openocd_verify_s"] = float(m_ver.group(2))
        parsed["openocd_verify_KiB_per_s"] = float(m_ver.group(3))
    m_seg = _SEG_RE.search(output)
    if m_seg:
        init_ms, erase_ms, write_ms, verify_ms, reset_ms, total_ms = (int(g) for g in m_seg.groups())
        parsed["segments"] = {
            "init_reset_s": round(init_ms / 1000.0, 3),
            "erase_s": round(erase_ms / 1000.0, 3),
            "write_s": round(write_ms / 1000.0, 3),
            "verify_s": round(verify_ms / 1000.0, 3),
            "reset_run_s": round(reset_ms / 1000.0, 3),
            "total_s": round(total_ms / 1000.0, 3),
        }
    return parsed


def _build_openocd_base_args(
    openocd_bin: str,
    *,
    tcp_host: str,
    tcp_port: int,
    target_cfg: str,
    swd_khz: int,
    is_windows: bool,
) -> list[str]:
    args = [
        openocd_bin,
        "-c",
        "adapter driver cmsis-dap",
        "-c",
        "cmsis-dap backend tcp",
        "-c",
        f"cmsis-dap tcp host {tcp_host}",
        "-c",
        f"cmsis-dap tcp port {tcp_port}",
    ]
    if is_windows:
        args.extend(["-c", "cmsis-dap tcp min_timeout 1"])
    args.extend(
        [
            "-c",
            "transport select swd",
            "-f",
            target_cfg,
            "-c",
            "reset_config none",
            "-c",
            f"adapter speed {swd_khz}",
        ]
    )
    return args


def run_openocd_flash_case(
    openocd_bin: str,
    profile: TargetProfile,
    *,
    tcp_host: str,
    tcp_port: int,
    swd_khz: int,
    target_cfg: str = "target/stm32h7x.cfg",
    include_segmented: bool = True,
    timeout_s: float = 90.0,
    subprocess_runner=subprocess.run,
) -> dict:
    """Run one OpenOCD full program+verify+reset pass and optional segmented timing pass."""
    elf_posix = pathlib.Path(profile.elf_path).as_posix()
    is_win = sys.platform == "win32"

    # 1. End-to-end `program ... verify reset exit`
    cmd_full = _build_openocd_base_args(
        openocd_bin,
        tcp_host=tcp_host,
        tcp_port=tcp_port,
        target_cfg=target_cfg,
        swd_khz=swd_khz,
        is_windows=is_win,
    ) + ["-c", f"program {{{elf_posix}}} verify reset exit"]

    t0 = time.perf_counter_ns()
    proc = subprocess_runner(
        cmd_full,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout_s,
        check=False,
    )
    elapsed_s = max(1e-9, (time.perf_counter_ns() - t0) / 1e9)
    combined = (proc.stdout or "") + "\n" + (proc.stderr or "")
    parsed = parse_openocd_output(combined)
    ok = proc.returncode == 0 and parsed["programming_finished"] and parsed["verified_ok"]

    result: dict = {
        "swd_khz": swd_khz,
        "flash_bytes": profile.flash_size,
        "ok": ok,
        "returncode": proc.returncode,
        "total_s": round(elapsed_s, 3),
        "effective_KiB_per_s": round(profile.flash_size / elapsed_s / 1024.0, 2) if ok and profile.flash_size else 0.0,
        "programming_finished": parsed["programming_finished"],
        "verified_ok": parsed["verified_ok"],
        "speed_fallback": parsed["speed_fallback"],
    }
    if "openocd_write_KiB_per_s" in parsed:
        result["openocd_write_KiB_per_s"] = parsed["openocd_write_KiB_per_s"]
    if "openocd_verify_KiB_per_s" in parsed:
        result["openocd_verify_KiB_per_s"] = parsed["openocd_verify_KiB_per_s"]
    if not ok:
        tail = [line.strip() for line in combined.splitlines() if line.strip()][-8:]
        result["error_tail"] = tail

    # 2. Segmented breakdown (init / erase / write / verify / reset)
    if ok and include_segmented and profile.flash_size > 0:
        tcl = (
            "set t0 [ms]; init; reset init; set t1 [ms]; "
            f"flash erase_address pad 0x{profile.flash_base:08X} {profile.flash_size}; set t2 [ms]; "
            f"flash write_image {{{elf_posix}}}; set t3 [ms]; "
            f"verify_image {{{elf_posix}}}; set t4 [ms]; "
            "reset run; set t5 [ms]; "
            'echo "NEARDAP_SEG init_ms=[expr {$t1 - $t0}] erase_ms=[expr {$t2 - $t1}] '
            'write_ms=[expr {$t3 - $t2}] verify_ms=[expr {$t4 - $t3}] '
            'reset_ms=[expr {$t5 - $t4}] total_ms=[expr {$t5 - $t0}]"; '
            "shutdown"
        )
        cmd_seg = _build_openocd_base_args(
            openocd_bin,
            tcp_host=tcp_host,
            tcp_port=tcp_port,
            target_cfg=target_cfg,
            swd_khz=swd_khz,
            is_windows=is_win,
        ) + ["-c", tcl]
        seg_proc = subprocess_runner(
            cmd_seg,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout_s,
            check=False,
        )
        seg_out = (seg_proc.stdout or "") + "\n" + (seg_proc.stderr or "")
        seg_parsed = parse_openocd_output(seg_out)
        if seg_proc.returncode == 0 and "segments" in seg_parsed:
            segs = seg_parsed["segments"]
            if segs["write_s"] > 0:
                segs["write_KiB_per_s"] = round(profile.flash_size / segs["write_s"] / 1024.0, 2)
            if segs["verify_s"] > 0:
                segs["verify_KiB_per_s"] = round(profile.flash_size / segs["verify_s"] / 1024.0, 2)
            result["segments"] = segs
        else:
            result["segments_error"] = [line.strip() for line in seg_out.splitlines() if line.strip()][-5:]

    return result


@contextlib.contextmanager
def _serve_local_tcp_bridge(backend: DapBackend) -> Iterator[tuple[str, int]]:
    bridge = OpenOcdTcpBridge("127.0.0.1", 0, backend, verbose=False)
    thread = threading.Thread(target=bridge.serve_forever, name="near-dap-bench-tcp", daemon=True)
    thread.start()
    try:
        yield "127.0.0.1", bridge.bound_port
    finally:
        bridge.stop()
        thread.join(timeout=2.0)


def run_serial_openocd_flash_matrix(
    backend: SerialDapBackend,
    profile: TargetProfile,
    *,
    mode: str,
    openocd_bin: str,
    target_cfg: str = "target/stm32h7x.cfg",
    quick: bool = False,
) -> dict:
    """Run OpenOCD flash benchmark matrix over a local TCP bridge for SLE or Wired modes."""
    cases: list[dict] = []
    if mode == "sle":
        profiles = [(4000, 0x0C, "4MHz_1.5ms"), (8000, 0x20, "8MHz_4.0ms")]
        if ((backend.last_status or {}).get("features") or 0) & FW_FEAT_SLE_RX_DMA_ACTIVE:
            profiles.insert(1, (8000, 0x0C, "8MHz_1.5ms"))
        orig_intv = backend.last_status["conn_interval"] if backend.last_status else DEFAULT_SLE_INTERVAL
        try:
            for swd_khz, intv_slots, label in profiles:
                backend.set_conn_interval(intv_slots)
                with _serve_local_tcp_bridge(backend) as (host, port):
                    res = run_openocd_flash_case(
                        openocd_bin,
                        profile,
                        tcp_host=host,
                        tcp_port=port,
                        swd_khz=swd_khz,
                        target_cfg=target_cfg,
                        include_segmented=not quick,
                    )
                    res["label"] = label
                    res["sle_interval_ms"] = round(intv_slots * 0.125, 3)
                    cases.append(res)
        finally:
            try:
                backend.set_conn_interval(orig_intv)
            except Exception:
                pass
    else:
        clocks = (1000, 4000, 8000) if not quick else (4000, 8000)
        for swd_khz in clocks:
            with _serve_local_tcp_bridge(backend) as (host, port):
                res = run_openocd_flash_case(
                    openocd_bin,
                    profile,
                    tcp_host=host,
                    tcp_port=port,
                    swd_khz=swd_khz,
                    target_cfg=target_cfg,
                    include_segmented=(not quick and swd_khz == 8000),
                )
                res["label"] = f"{swd_khz // 1000}MHz"
                cases.append(res)
    return {"mode": mode, "openocd": openocd_bin, "target_cfg": target_cfg, "cases": cases}


def measure_tcp_dap_info_rtt(host: str, port: int, samples: int = 40) -> dict:
    """Measure DAP_Info TCP RTT (used to quantify SSH tunnel overhead vs router-local RTT)."""
    hdr_struct = struct.Struct("<IHBB")
    req_payload = b"\x00\x02"
    frame = hdr_struct.pack(0x00504144, len(req_payload), 1, 0) + req_payload
    times_ms: list[float] = []
    with socket.create_connection((host, port), timeout=4.0) as sock:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(4.0)

        def _exact(n: int) -> bytes:
            buf = bytearray()
            while len(buf) < n:
                chunk = sock.recv(n - len(buf))
                if not chunk:
                    raise OSError("TCP closed during RTT probe")
                buf.extend(chunk)
            return bytes(buf)

        for _ in range(5):
            sock.sendall(frame)
            hdr = _exact(8)
            _, ln, _, _ = hdr_struct.unpack(hdr)
            _exact(ln)

        for _ in range(samples):
            t0 = time.perf_counter_ns()
            sock.sendall(frame)
            hdr = _exact(8)
            _, ln, _, _ = hdr_struct.unpack(hdr)
            _exact(ln)
            times_ms.append((time.perf_counter_ns() - t0) / 1e6)

    times_ms.sort()
    p50 = times_ms[max(0, math.ceil(len(times_ms) * 0.50) - 1)]
    p95 = times_ms[max(0, math.ceil(len(times_ms) * 0.95) - 1)]
    return {"samples": samples, "p50_ms": round(p50, 3), "p95_ms": round(p95, 3)}


@contextlib.contextmanager
def open_ssh_tunnel(
    router_host: str,
    router_user: str,
    probe_ip: str,
    probe_port: int = 4441,
    *,
    ssh_port: int = 22,
    ssh_bin: str = "ssh",
) -> Iterator[tuple[str, int]]:
    """Open a low-latency non-interactive SSH forward (`ssh -T -L ... 'cat >/dev/null'`)."""
    local_port = _pick_free_local_port()
    cmd = [
        ssh_bin,
        "-T",
        "-p",
        str(ssh_port),
        "-o",
        "ExitOnForwardFailure=yes",
        "-o",
        "BatchMode=yes",
        "-o",
        "ServerAliveInterval=15",
        "-L",
        f"127.0.0.1:{local_port}:{probe_ip}:{probe_port}",
        f"{router_user}@{router_host}",
        "cat >/dev/null",
    ]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    try:
        _wait_tcp_listening("127.0.0.1", local_port, timeout_s=8.0)
        yield "127.0.0.1", local_port
    finally:
        try:
            if proc.stdin:
                proc.stdin.close()
        except OSError:
            pass
        proc.terminate()
        try:
            proc.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2.0)


def run_wifi_openocd_flash_matrix(
    profile: TargetProfile,
    *,
    probe_ip: str,
    probe_port: int,
    router_host: str,
    router_user: str,
    ssh_port: int,
    router_has_openocd: bool,
    local_openocd_bin: Optional[str],
    router_local_info_p50_ms: Optional[float] = None,
    target_cfg: str = "target/stm32h7x.cfg",
    quick: bool = False,
) -> dict:
    """Run Wi-Fi OpenOCD flash: directly on router if openocd exists there, else via calibrated SSH tunnel."""
    clocks = (4000, 8000)
    if router_has_openocd:
        remote_elf = "/tmp/neardap_bench_target.elf"
        ssh_target = f"{router_user}@{router_host}"
        elf_bytes = pathlib.Path(profile.elf_path).read_bytes()
        subprocess.run(
            ["ssh", "-p", str(ssh_port), "-o", "BatchMode=yes", ssh_target, f"cat > {remote_elf}"],
            input=elf_bytes,
            check=True,
            timeout=30,
        )
        cases: list[dict] = []
        try:
            for swd_khz in clocks:
                rcmd = (
                    f'openocd -c "adapter driver cmsis-dap" -c "cmsis-dap backend tcp" '
                    f'-c "cmsis-dap tcp host {probe_ip}" -c "cmsis-dap tcp port {probe_port}" '
                    f'-c "transport select swd" -f {target_cfg} -c "reset_config none" '
                    f'-c "adapter speed {swd_khz}" -c "program {{{remote_elf}}} verify reset exit"'
                )
                t0 = time.perf_counter_ns()
                proc = subprocess.run(
                    ["ssh", "-p", str(ssh_port), "-o", "BatchMode=yes", ssh_target, rcmd],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    timeout=90,
                    check=False,
                )
                el = max(1e-9, (time.perf_counter_ns() - t0) / 1e9)
                out = (proc.stdout or "") + "\n" + (proc.stderr or "")
                parsed = parse_openocd_output(out)
                ok = proc.returncode == 0 and parsed["programming_finished"] and parsed["verified_ok"]
                cases.append(
                    {
                        "label": f"{swd_khz // 1000}MHz_router_local",
                        "swd_khz": swd_khz,
                        "flash_bytes": profile.flash_size,
                        "ok": ok,
                        "returncode": proc.returncode,
                        "total_s": round(el, 3),
                        "effective_KiB_per_s": round(profile.flash_size / el / 1024.0, 2) if ok else 0.0,
                        "programming_finished": parsed["programming_finished"],
                        "verified_ok": parsed["verified_ok"],
                    }
                )
        finally:
            subprocess.run(
                ["ssh", "-p", str(ssh_port), "-o", "BatchMode=yes", ssh_target, f"rm -f {remote_elf}"],
                capture_output=True,
                check=False,
                timeout=10,
            )
        return {
            "mode": "wifi",
            "scope": "board_to_router",
            "via_ssh_tunnel": False,
            "cases": cases,
        }

    if not local_openocd_bin:
        return {
            "mode": "wifi",
            "skipped": True,
            "reason": "Neither router nor local PC has OpenOCD available",
            "cases": [],
        }

    cases = []
    tunnel_calib: dict = {}
    with open_ssh_tunnel(router_host, router_user, probe_ip, probe_port, ssh_port=ssh_port) as (fwd_host, fwd_port):
        try:
            tunnel_rtt = measure_tcp_dap_info_rtt(fwd_host, fwd_port, samples=40)
            tunnel_calib["pc_via_ssh_info_rtt"] = tunnel_rtt
            if router_local_info_p50_ms is not None and router_local_info_p50_ms > 0:
                delta_ms = max(0.0, tunnel_rtt["p50_ms"] - router_local_info_p50_ms)
                share_pct = (delta_ms / tunnel_rtt["p50_ms"] * 100.0) if tunnel_rtt["p50_ms"] > 0 else 0.0
                tunnel_calib["router_local_info_p50_ms"] = round(router_local_info_p50_ms, 3)
                tunnel_calib["estimated_ssh_tunnel_overhead_ms"] = round(delta_ms, 3)
                tunnel_calib["estimated_ssh_tunnel_overhead_pct"] = round(share_pct, 2)
        except Exception as exc:
            tunnel_calib["error"] = str(exc)

        for swd_khz in clocks:
            res = run_openocd_flash_case(
                local_openocd_bin,
                profile,
                tcp_host=fwd_host,
                tcp_port=fwd_port,
                swd_khz=swd_khz,
                target_cfg=target_cfg,
                include_segmented=(not quick and swd_khz == 8000),
            )
            res["label"] = f"{swd_khz // 1000}MHz_via_ssh_tunnel"
            cases.append(res)

    return {
        "mode": "wifi",
        "scope": "pc_via_router_ssh_tunnel",
        "via_ssh_tunnel": True,
        "ssh_tunnel_calibration": tunnel_calib,
        "openocd": local_openocd_bin,
        "target_cfg": target_cfg,
        "cases": cases,
    }
