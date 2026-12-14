# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Two-step unified Near-DAP benchmark suite orchestrator and 3-mode report merger.

Step 1 (`step1-sle`): Dual-board SLE wireless full benchmark.
Step 2 (`step2-single`): Single-board Wired + Router-local Wi-Fi full benchmark,
followed by automatic merge with Step 1 into a unified 3-mode report.
"""

from __future__ import annotations

import argparse
import base64
import datetime as dt
import getpass
import ipaddress
import json
import os
import pathlib
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from typing import Any, Optional, Sequence

from .backends import SerialDapBackend
from .constants import DEFAULT_HIGH_BAUD, DEFAULT_SLE_INTERVAL, DEFAULT_WIRED_HIGH_BAUD
from .elf_symbols import TargetProfile, resolve_target_profile
from .openocd_bench import (
    find_openocd,
    open_ssh_tunnel,
    run_serial_openocd_flash_matrix,
    run_wifi_openocd_flash_matrix,
)
from .serial_win32 import Win32SerialPort
from .swd_bench import (
    query_backend_env,
    run_burnin_bench,
    run_inline_mem_op_bench,
    run_link_and_clock_bench,
    run_memory_io_bench,
    run_reset_recovery_bench,
    run_sampling_matrix,
)

SCHEMA_VERSION = 1
ALL_SECTIONS = ("link", "memory_io", "flash", "sampling", "inline_mem_op", "recovery", "burnin_45s", "emberprobe")
ROUTER_SECTIONS = ("link", "memory_io", "sampling", "inline_mem_op", "recovery", "burnin_45s")

_REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
_ROUTER_PY_WORKER = pathlib.Path(__file__).resolve().with_name("wifi_router_worker.py")
_ROUTER_LUA_WORKER = _REPO_ROOT / "tools" / "benchmark_router_suite.lua"
_EMBERPROBE_HELPER = _REPO_ROOT / "tools" / "emberprobe_bench_helper.cjs"


def _log(msg: str) -> None:
    print(f"[near-dap-suite] {msg}", file=sys.stderr, flush=True)


def _now_iso() -> str:
    return dt.datetime.now().astimezone().isoformat(timespec="seconds")


def _parse_section_filter(only: Optional[str], skip: Optional[str]) -> set[str]:
    selected = set(ALL_SECTIONS)
    if only:
        req = {tok.strip() for tok in only.split(",") if tok.strip()}
        unknown = req - set(ALL_SECTIONS) - {"wired", "wifi"}
        if unknown:
            raise ValueError(f"Unknown --only section(s): {', '.join(sorted(unknown))}")
        sub = req & set(ALL_SECTIONS)
        if sub:
            selected = sub
    if skip:
        rem = {tok.strip() for tok in skip.split(",") if tok.strip()}
        selected -= rem
    return selected


def _discover_emberprobe_dir(explicit: Optional[str]) -> Optional[pathlib.Path]:
    candidates: list[pathlib.Path] = []
    if explicit:
        candidates.append(pathlib.Path(explicit))
    else:
        parent = _REPO_ROOT.parent.parent
        candidates.extend(
            [
                parent / "EmberProbe" / ".emberprobe" / "worktrees" / "near-dap-streaming",
                parent / "EmberProbe",
            ]
        )
    for cand in candidates:
        if (cand / "src" / "nearDapSession.js").is_file() and (cand / "src" / "nearDapFlash.js").is_file():
            return cand.resolve()
    return None


def _run_emberprobe_bench(
    *,
    emberprobe_dir: pathlib.Path,
    mode: str,
    profile: TargetProfile,
    swd_khz: int,
    quick: bool,
    openocd_bin: Optional[str],
    target_cfg: str,
    port: Optional[str] = None,
    peer: Optional[str] = None,
    wifi_host: Optional[str] = None,
    wifi_port: int = 4441,
    skip_flash: bool = False,
) -> dict:
    node_bin = shutil.which("node") or shutil.which("node.exe")
    if not node_bin:
        return {"skipped": True, "reason": "node not found in PATH"}
    if not _EMBERPROBE_HELPER.is_file():
        return {"skipped": True, "reason": f"Helper missing: {_EMBERPROBE_HELPER}"}

    cfg = {
        "mode": mode,
        "port": port or "",
        "peer": peer or "",
        "wifi_host": wifi_host or "",
        "wifi_port": wifi_port,
        "swd_khz": swd_khz,
        "quick": quick,
        "elf_path": profile.elf_path,
        "flash_size": profile.flash_size,
        "openocd_bin": openocd_bin or "",
        "target_cfg": target_cfg,
        "skip_flash": skip_flash,
        "single_var_addr": profile.single_var_addr,
        "cont_48_addrs": list(profile.cont_48_addrs),
        "scattered_48_addrs": list(profile.scattered_48_addrs),
    }
    with tempfile.NamedTemporaryFile("w", suffix=".json", encoding="utf-8", delete=False) as tf:
        json.dump(cfg, tf)
        cfg_path = pathlib.Path(tf.name)
    try:
        proc = subprocess.run(
            [node_bin, str(_EMBERPROBE_HELPER), "--emberprobe-dir", str(emberprobe_dir), "--config-file", str(cfg_path)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=240,
            check=False,
        )
        if proc.returncode != 0:
            return {
                "error": f"EmberProbe helper exited with {proc.returncode}",
                "stderr_tail": (proc.stderr or "").strip().splitlines()[-8:],
            }
        return json.loads(proc.stdout)
    except Exception as exc:
        return {"error": str(exc)}
    finally:
        try:
            cfg_path.unlink()
        except OSError:
            pass


# ---------------------------------------------------------------------------
# Serial AT Wi-Fi provisioning (RAM-only, password never persisted/logged)
# ---------------------------------------------------------------------------
def _send_at_wifi_cmd(serial_port: Win32SerialPort, cmd: str, timeout_s: float = 2.0) -> dict:
    serial_port.write((cmd + "\r\n").encode("ascii"))
    status: dict = {}
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        line = serial_port.readline(min(0.25, max(0.05, deadline - time.monotonic())))
        if line is None:
            continue
        text = line.strip()
        m_st = re.match(r"^\+E5WIFI:([A-Z]+),([0-9.]+),([0-9]+)$", text)
        if m_st:
            status.update({"state": m_st.group(1), "ipv4": m_st.group(2), "port": int(m_st.group(3))})
            continue
        m_info = re.match(
            r"^\+E5WIFIINFO:([A-Z_]+),(-?[0-9]+),([0-9]+),([0-9.]+),([01]),([0-9]+),([01])$",
            text,
        )
        if m_info:
            status.update(
                {
                    "reason": m_info.group(1),
                    "rssi": int(m_info.group(2)),
                    "channel": int(m_info.group(3)),
                    "peer_ipv4": m_info.group(4),
                    "client_connected": m_info.group(5) == "1",
                    "denied_count": int(m_info.group(6)),
                    "saved": m_info.group(7) == "1",
                }
            )
            continue
        if text == "OK":
            status["ok"] = True
            return status
        if text.startswith("ERROR"):
            raise RuntimeError(f"Board rejected Wi-Fi AT command: {text}")
    raise TimeoutError("Timed out waiting for AT+E5WIFI response")


def encode_wifi_credential_hex(
    *,
    text: Optional[str],
    hex_str: Optional[str],
    min_bytes: int,
    max_bytes: int,
    label: str,
) -> str:
    """Return validated uppercase UTF-8 hex for AT+E5WIFI (supports pre-encoded hex to bypass console codepages)."""
    if hex_str:
        cleaned = hex_str.strip()
        try:
            raw = bytes.fromhex(cleaned)
        except ValueError as exc:
            raise ValueError(f"{label} hex must contain valid hexadecimal bytes") from exc
        if len(cleaned) != len(raw) * 2:
            raise ValueError(f"{label} hex must not contain spaces or odd nibbles")
    elif text is not None:
        raw = text.encode("utf-8")
    else:
        raise ValueError(f"Missing {label}")
    if b"\x00" in raw:
        raise ValueError(f"{label} must not contain NUL bytes")
    if not (min_bytes <= len(raw) <= max_bytes):
        raise ValueError(f"{label} must be {min_bytes}..{max_bytes} UTF-8 bytes (got {len(raw)})")
    return raw.hex().upper()


def provision_wifi_via_serial(
    port: str,
    ssid: Optional[str],
    password: Optional[str],
    client_ipv4: str,
    *,
    ssid_hex: Optional[str] = None,
    password_hex: Optional[str] = None,
    timeout_s: float = 35.0,
) -> dict:
    """Configure RAM-only Wi-Fi STA on E528H-WS63 allowlisting `client_ipv4` and time until READY."""
    ssid_hex_upper = encode_wifi_credential_hex(
        text=ssid, hex_str=ssid_hex, min_bytes=1, max_bytes=32, label="Wi-Fi SSID"
    )
    key_hex_upper = encode_wifi_credential_hex(
        text=password, hex_str=password_hex, min_bytes=8, max_bytes=64, label="Wi-Fi password"
    )

    serial_port = Win32SerialPort(port, 115200)
    try:
        # Wake AT parser (board may just have exited binary mode)
        time.sleep(0.2)
        try:
            _send_at_wifi_cmd(serial_port, "AT+E5WIFI?", timeout_s=1.0)
        except TimeoutError:
            time.sleep(0.2)
            _send_at_wifi_cmd(serial_port, "AT+E5WIFI?", timeout_s=2.0)

        t0 = time.perf_counter_ns()
        cmd = f"AT+E5WIFI={ssid_hex_upper},{key_hex_upper},{client_ipv4}"
        _send_at_wifi_cmd(serial_port, cmd, timeout_s=3.0)

        deadline = time.monotonic() + timeout_s
        last_status: dict = {}
        while time.monotonic() < deadline:
            last_status = _send_at_wifi_cmd(serial_port, "AT+E5WIFI?", timeout_s=2.0)
            state = last_status.get("state")
            if state == "READY" and last_status.get("ipv4") not in (None, "", "0.0.0.0"):
                ready_s = (time.perf_counter_ns() - t0) / 1e9
                last_status["provision_ready_s"] = round(ready_s, 3)
                return last_status
            if state == "UNAVAILABLE":
                raise RuntimeError("Wi-Fi DAP unavailable on probe firmware")
            if state == "RETRY" and last_status.get("reason") in ("AP_NOT_FOUND", "AUTH_FAIL"):
                raise RuntimeError(f"Wi-Fi join failed: reason={last_status.get('reason')}")
            time.sleep(0.25)
        raise TimeoutError(f"Wi-Fi did not become READY within {timeout_s}s (last={last_status})")
    finally:
        serial_port.close()


def stop_wifi_via_serial(port: str) -> None:
    """Stop temporary Wi-Fi DAP mode and clear RAM credentials on the board."""
    serial_port = Win32SerialPort(port, 115200)
    try:
        time.sleep(0.15)
        _send_at_wifi_cmd(serial_port, "AT+E5WIFI", timeout_s=2.0)
    except Exception:
        pass
    finally:
        serial_port.close()


# ---------------------------------------------------------------------------
# Router SSH runtime detection & execution
# ---------------------------------------------------------------------------
def probe_router_runtime(
    router_host: str,
    router_user: str,
    *,
    ssh_port: int = 22,
    ssh_bin: str = "ssh",
    subprocess_runner=subprocess.run,
) -> dict:
    """Inspect python3 (>=3.8), lua+nixio, and openocd availability on the router via SSH."""
    probe_cmd = (
        'echo "PY=$(command -v python3 || true)"; '
        'if command -v python3 >/dev/null 2>&1; then '
        'python3 -c "import sys; print(\'PYVER=%d.%d\' % sys.version_info[:2])" 2>/dev/null || true; fi; '
        'echo "LUA=$(command -v lua || true)"; '
        'if command -v lua >/dev/null 2>&1; then '
        'lua -e "require(\'nixio\'); print(\'NIXIO=1\')" 2>/dev/null || true; fi; '
        'echo "OPENOCD=$(command -v openocd || true)"'
    )
    proc = subprocess_runner(
        [ssh_bin, "-p", str(ssh_port), "-o", "BatchMode=yes", "-o", "ConnectTimeout=6", f"{router_user}@{router_host}", probe_cmd],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=12,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"SSH probe to {router_user}@{router_host} failed (rc={proc.returncode}): {proc.stderr.strip()}")
    kv: dict[str, str] = {}
    for line in (proc.stdout or "").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            kv[k.strip()] = v.strip()

    py_ok = False
    py_ver = kv.get("PYVER", "")
    if kv.get("PY") and py_ver:
        parts = py_ver.split(".")
        if len(parts) == 2 and parts[0].isdigit() and parts[1].isdigit():
            py_ok = (int(parts[0]), int(parts[1])) >= (3, 8)
    lua_ok = bool(kv.get("LUA")) and kv.get("NIXIO") == "1"
    return {
        "python3": py_ok,
        "python3_version": py_ver or None,
        "lua_nixio": lua_ok,
        "openocd": bool(kv.get("OPENOCD")),
        "selected_runtime": "python3" if py_ok else ("lua_nixio" if lua_ok else None),
    }


def _is_ipv4(val: str) -> bool:
    try:
        ipaddress.IPv4Address(val)
        return True
    except ValueError:
        return False


def resolve_router_client_ip(
    router_host: str,
    explicit_client_ip: Optional[str] = None,
    *,
    ssh_port: int = 22,
    ssh_bin: str = "ssh",
    subprocess_runner=subprocess.run,
) -> str:
    """Resolve an IPv4 allowlist address from an IP, explicit flag, or `ssh -G` config HostName."""
    if explicit_client_ip:
        if not _is_ipv4(explicit_client_ip):
            raise ValueError(f"--router-client-ip must be an IPv4 address, got: {explicit_client_ip}")
        return explicit_client_ip
    if _is_ipv4(router_host):
        return router_host
    try:
        proc = subprocess_runner(
            [ssh_bin, "-G", "-p", str(ssh_port), router_host],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=5,
            check=False,
        )
        if proc.returncode == 0:
            for line in (proc.stdout or "").splitlines():
                if line.lower().startswith("hostname "):
                    cand = line.split(None, 1)[1].strip()
                    if _is_ipv4(cand):
                        return cand
    except Exception:
        pass
    try:
        resolved = socket.gethostbyname(router_host)
        if _is_ipv4(resolved):
            return resolved
    except OSError:
        pass
    raise ValueError(
        f"Cannot derive router IPv4 for AT+E5WIFI allowlist from --router-host '{router_host}'; pass --router-client-ip <IPv4>"
    )


def _encode_lua_kv_b64(cfg: dict) -> str:
    lines = [
        f"probe_ip={cfg['probe_ip']}",
        f"probe_port={cfg.get('probe_port', 4441)}",
        f"swd_khz={cfg.get('swd_khz', 8000)}",
        f"quick={'1' if cfg.get('quick') else '0'}",
        f"has_nreset={'1' if cfg.get('has_nreset') else '0'}",
        f"sections={','.join(cfg.get('sections', ROUTER_SECTIONS))}",
        f"single_var_addr={cfg['single_var_addr']}",
        f"cont_48_addrs={','.join(str(a) for a in cfg['cont_48_addrs'])}",
        f"scattered_48_addrs={','.join(str(a) for a in cfg['scattered_48_addrs'])}",
        f"scratch_ram_base={cfg['scratch_ram_base']}",
        f"scratch_ram_size={cfg.get('scratch_ram_size', 65536)}",
        f"inline_write_addr={cfg['inline_write_addr']}",
        f"flash_base={cfg.get('flash_base', 0x08000000)}",
        f"flash_size={cfg.get('flash_size', 0)}",
        f"flash_sha256={cfg.get('flash_sha256', '')}",
    ]
    return base64.b64encode("\n".join(lines).encode("utf-8")).decode("ascii")


def run_router_wifi_worker(
    *,
    router_host: str,
    router_user: str,
    ssh_port: int,
    runtime: str,
    worker_cfg: dict,
    ssh_bin: str = "ssh",
    subprocess_runner=subprocess.run,
) -> dict:
    """Stream the Python or Lua worker over SSH stdin and execute directly on the router."""
    if runtime == "python3":
        script_bytes = _ROUTER_PY_WORKER.read_bytes()
        cfg_b64 = base64.b64encode(json.dumps(worker_cfg).encode("utf-8")).decode("ascii")
        remote_cmd = f"python3 - --config-b64 {cfg_b64}"
    elif runtime == "lua_nixio":
        script_bytes = _ROUTER_LUA_WORKER.read_bytes()
        cfg_b64 = _encode_lua_kv_b64(worker_cfg)
        remote_cmd = f"lua - --config-b64 {cfg_b64}"
    else:
        raise RuntimeError(f"Unsupported router runtime: {runtime}")

    timeout_s = 180 if worker_cfg.get("quick") else 420
    proc = subprocess_runner(
        [ssh_bin, "-p", str(ssh_port), "-o", "BatchMode=yes", f"{router_user}@{router_host}", remote_cmd],
        input=script_bytes,
        capture_output=True,
        timeout=timeout_s,
        check=False,
    )
    stdout_text = (proc.stdout or b"").decode("utf-8", errors="replace").strip()
    stderr_text = (proc.stderr or b"").decode("utf-8", errors="replace").strip()
    if proc.returncode != 0:
        raise RuntimeError(f"Router {runtime} worker failed (rc={proc.returncode}): {stderr_text or stdout_text[-300:]}")
    return json.loads(stdout_text)


# ---------------------------------------------------------------------------
# Serial mode (SLE / Wired) execution
# ---------------------------------------------------------------------------
def run_serial_mode_suite(
    *,
    mode: str,
    port: str,
    profile: TargetProfile,
    sections: set[str],
    swd_khz: int,
    quick: bool,
    has_nreset: bool,
    peer: Optional[str],
    openocd_bin: Optional[str],
    target_cfg: str,
    emberprobe_dir: Optional[pathlib.Path],
    backend_factory=None,
) -> dict:
    """Execute the unified benchmark suite for SLE or Wired mode."""
    wireless = mode == "sle"
    high_baud = DEFAULT_HIGH_BAUD if wireless else DEFAULT_WIRED_HIGH_BAUD
    create_backend = backend_factory or (
        lambda: SerialDapBackend(
            port,
            wireless=wireless,
            high_baud=high_baud,
            sle_interval=DEFAULT_SLE_INTERVAL,
            peer=peer if wireless else None,
            verbose=False,
        )
    )

    rtt_samples = 100 if quick else 300
    rtt_warmup = 10 if quick else 20
    sweep_rounds = 10 if quick else 20
    rw_rounds = 4 if quick else 16
    stream_dur = 1.5 if quick else 3.5
    baseline_samples = 80 if quick else 200
    mem_op_iters = 15 if quick else 50
    reset_cycles = 3 if quick else 10
    burnin_dur = 10.0 if quick else 45.0

    report: dict = {
        "mode": mode,
        "scope": "dual_board_sle" if wireless else "single_board_wired",
        "started_at": _now_iso(),
        "swd_khz": swd_khz,
        "quick": quick,
    }

    backend = create_backend()
    try:
        report["env"] = query_backend_env(backend, mode=mode)

        if "link" in sections:
            _log(f"[{mode}] running link RTT (w=1/6) & SWD clock sweep...")
            try:
                report["link"] = run_link_and_clock_bench(
                    backend,
                    swd_khz=swd_khz,
                    samples=rtt_samples,
                    warmup=rtt_warmup,
                    sweep_rounds=sweep_rounds,
                )
            except Exception as exc:
                report["link"] = {"error": str(exc)}

        if "memory_io" in sections:
            _log(f"[{mode}] running 64 KiB SRAM W/R, {rw_rounds}x16 KiB integrity & Flash readback SHA-256...")
            try:
                report["memory_io"] = run_memory_io_bench(
                    backend,
                    profile,
                    swd_khz=swd_khz,
                    sram_bytes=profile.scratch_ram_size,
                    rw_rounds=rw_rounds,
                )
            except Exception as exc:
                report["memory_io"] = {"error": str(exc)}

        if "flash" in sections:
            if openocd_bin:
                _log(f"[{mode}] running OpenOCD flash matrix...")
                try:
                    report["flash"] = run_serial_openocd_flash_matrix(
                        backend,
                        profile,
                        mode=mode,
                        openocd_bin=openocd_bin,
                        target_cfg=target_cfg,
                        quick=quick,
                    )
                except Exception as exc:
                    report["flash"] = {"error": str(exc)}
            else:
                report["flash"] = {"skipped": True, "reason": "openocd not found"}

        if "sampling" in sections:
            _log(f"[{mode}] running polling baseline + 1/4/8/16/48-var autonomous streaming matrix...")
            try:
                report["sampling"] = run_sampling_matrix(
                    backend,
                    profile,
                    mode=mode,
                    swd_khz=swd_khz,
                    duration_s=stream_dur,
                    baseline_samples=baseline_samples,
                    progress_cb=_log,
                )
            except Exception as exc:
                report["sampling"] = {"error": str(exc)}

        if "inline_mem_op" in sections:
            _log(f"[{mode}] running inline MEM_OP write+readback during live streaming...")
            try:
                report["inline_mem_op"] = run_inline_mem_op_bench(
                    backend,
                    profile,
                    swd_khz=swd_khz,
                    iterations=mem_op_iters,
                )
            except Exception as exc:
                report["inline_mem_op"] = {"error": str(exc)}

        if "recovery" in sections:
            _log(f"[{mode}] running {reset_cycles}x target reset AUTO_ATTACH recovery...")
            try:
                report["recovery"] = run_reset_recovery_bench(
                    backend,
                    profile,
                    swd_khz=swd_khz,
                    cycles=reset_cycles,
                    has_nreset=has_nreset,
                )
            except Exception as exc:
                report["recovery"] = {"error": str(exc)}

        if "burnin_45s" in sections:
            _log(f"[{mode}] running {int(burnin_dur)}s sustained streaming burn-in...")
            try:
                report["burnin_45s"] = run_burnin_bench(
                    backend,
                    profile,
                    mode=mode,
                    swd_khz=swd_khz,
                    duration_s=burnin_dur,
                )
            except Exception as exc:
                report["burnin_45s"] = {"error": str(exc)}
    finally:
        backend.close()

    # Run optional EmberProbe end-to-end after releasing the serial port
    if "emberprobe" in sections and emberprobe_dir is not None:
        _log(f"[{mode}] running EmberProbe end-to-end Unlimited sampling & flash...")
        time.sleep(0.25)
        report["emberprobe"] = _run_emberprobe_bench(
            emberprobe_dir=emberprobe_dir,
            mode=mode,
            profile=profile,
            swd_khz=swd_khz,
            quick=quick,
            openocd_bin=openocd_bin,
            target_cfg=target_cfg,
            port=port,
            peer=peer if wireless else None,
        )
    elif "emberprobe" in sections:
        report["emberprobe"] = {"skipped": True, "reason": "EmberProbe near-dap-streaming worktree not found"}

    report["finished_at"] = _now_iso()
    return report


# ---------------------------------------------------------------------------
# Unified Report Merging & Markdown Rendering
# ---------------------------------------------------------------------------
def merge_step_reports(step1: Optional[dict], step2: Optional[dict]) -> dict:
    """Merge step1-sle and step2-single JSON reports into one canonical 3-mode report."""
    modes: dict[str, dict] = {}
    target_meta: dict = {}
    if step1:
        target_meta = step1.get("target", target_meta)
        if "sle" in step1.get("modes", {}):
            modes["sle"] = step1["modes"]["sle"]
    if step2:
        target_meta = step2.get("target", target_meta)
        for m in ("wired", "wifi"):
            if m in step2.get("modes", {}):
                modes[m] = step2["modes"][m]
    return {
        "schema_version": SCHEMA_VERSION,
        "generated_at": _now_iso(),
        "target": target_meta,
        "modes": modes,
    }


def _fmt(val: Any, suffix: str = "") -> str:
    if val is None or val == "":
        return "—"
    if isinstance(val, bool):
        return "PASS" if val else "FAIL"
    return f"{val}{suffix}"


def _find_case(mode_data: dict, name: str) -> Optional[dict]:
    for c in mode_data.get("sampling", {}).get("cases", []):
        if c.get("name") == name:
            return c
    return None


def _best_case_by_var_layout(mode_data: dict, var_count: int, layout: str) -> Optional[dict]:
    cands = [
        c
        for c in mode_data.get("sampling", {}).get("cases", [])
        if c.get("var_count") == var_count and c.get("layout") == layout and "pc_e2e" in c
    ]
    if not cands:
        return None
    return max(cands, key=lambda c: float(c["pc_e2e"].get("effective_sample_rate_hz", 0.0)))


def render_markdown_report(combined: dict) -> str:
    """Render a clean unified 3-mode Markdown report for review and video data fill-in."""
    modes = combined.get("modes", {})
    mode_order = [m for m in ("wired", "sle", "wifi") if m in modes]
    mode_labels = {"wired": "USB 有线", "sle": "双板星闪 SLE", "wifi": "单板 Wi-Fi (板卡↔路由器)"}
    target = combined.get("target", {})

    lines: list[str] = [
        "# Near-DAP 统一基准测试报告",
        "",
        f"- **生成时间**：{combined.get('generated_at', '')}",
        f"- **目标固件**：`{target.get('elf_name', 'N/A')}`（Flash 负荷 `{target.get('flash_size', 0):,} B`，SHA-256 `{str(target.get('flash_sha256', ''))[:16]}...`）",
        f"- **采样变量配置**：单路 `{target.get('single_var', {}).get('name', '?')}` (`{target.get('single_var', {}).get('addr', '?')}`)，"
        f"连续 48 路 `{target.get('cont_48', {}).get('name', '?')}` (`{target.get('cont_48', {}).get('base', '?')}`)，"
        f"离散 48 路（来自 ELF 符号 `{target.get('scattered_48', {}).get('from_elf_symbols', 0)}/48`）",
        f"- **覆盖模式**：{' / '.join(mode_labels[m] for m in mode_order) if mode_order else '无'}",
        "",
    ]

    if not mode_order:
        return "\n".join(lines)

    hdr = "| 指标 | " + " | ".join(mode_labels[m] for m in mode_order) + " |"
    sep = "| --- | " + " | ".join("---:" for _ in mode_order) + " |"

    # 1. Link & Clock Sweep
    lines.extend(["## 1. 链路交互延迟、流水线与最高稳定 SWD 时钟", "", hdr, sep])

    def _row(title: str, fn) -> None:
        lines.append("| " + title + " | " + " | ".join(str(fn(modes[m])) for m in mode_order) + " |")

    _row("DAP_Info RTT w=1 (P50 / P95)", lambda d: _fmt(d.get("link", {}).get("window1", {}).get("info_rtt", {}).get("p50_ms"), " ms") + " / " + _fmt(d.get("link", {}).get("window1", {}).get("info_rtt", {}).get("p95_ms"), " ms"))
    _row("DPIDR RTT w=1 (P50 / 速率)", lambda d: _fmt(d.get("link", {}).get("window1", {}).get("dpidr_rtt", {}).get("p50_ms"), " ms") + " / " + _fmt(d.get("link", {}).get("window1", {}).get("dpidr_rtt", {}).get("requests_per_s"), " req/s"))
    _row("DPIDR 6 级流水速率 (w=6)", lambda d: _fmt(d.get("link", {}).get("window6", {}).get("dpidr_rtt", {}).get("requests_per_s"), " req/s"))
    _row("满包块读吞吐 w=1 / w=6", lambda d: _fmt(d.get("link", {}).get("window1", {}).get("dpidr_block", {}).get("swd_KiB_per_s"), " KiB/s") + " / " + _fmt(d.get("link", {}).get("window6", {}).get("dpidr_block", {}).get("swd_KiB_per_s"), " KiB/s"))
    _row("扫频最高全通过 SWD 时钟", lambda d: _fmt(d.get("link", {}).get("clock_sweep", {}).get("highest_stable_khz"), " kHz"))
    _row("信号强度 RSSI", lambda d: _fmt(d.get("env", {}).get("status", {}).get("sle_rssi") or d.get("env", {}).get("iw_station", {}).get("signal_dbm") or d.get("env", {}).get("udp_discovery", {}).get("rssi"), " dBm"))
    lines.append("")

    # 2. SRAM & Flash Raw I/O
    lines.extend(["## 2. SRAM 读写、16×16 KiB 完整性与 Flash 读回校验", "", hdr, sep])
    _row("64 KiB SRAM 写入吞吐 / 差错", lambda d: _fmt(d.get("memory_io", {}).get("sram_write_64k", {}).get("KiB_per_s"), " KiB/s") + " / " + _fmt(d.get("memory_io", {}).get("sram_write_64k", {}).get("verify_errors")))
    _row("64 KiB SRAM 读取吞吐 / 差错", lambda d: _fmt(d.get("memory_io", {}).get("sram_read_64k", {}).get("KiB_per_s"), " KiB/s") + " / " + _fmt(d.get("memory_io", {}).get("sram_read_64k", {}).get("verify_errors")))
    _row("16×16 KiB 连续读写差错 / 综合吞吐", lambda d: _fmt(d.get("memory_io", {}).get("rw_integrity", {}).get("word_errors")) + " 错 / " + _fmt(d.get("memory_io", {}).get("rw_integrity", {}).get("combined_KiB_per_s"), " KiB/s"))
    _row("Flash 镜像读回速度 / SHA-256", lambda d: _fmt(d.get("memory_io", {}).get("flash_readback", {}).get("KiB_per_s"), " KiB/s") + " / " + _fmt(d.get("memory_io", {}).get("flash_readback", {}).get("sha256_match")))
    lines.append("")

    # 3. OpenOCD Flash
    lines.extend(["## 3. OpenOCD 固件烧录全流程与分段耗时", "", "| 模式 | 档位 / 口径 | 结果 | 总耗时 (s) | 有效均速 (KiB/s) | init / erase / write / verify (s) | 备注 |", "| --- | --- | :---: | ---: | ---: | --- | --- |"])
    for m in mode_order:
        fl = modes[m].get("flash", {})
        calib = fl.get("ssh_tunnel_calibration", {})
        tunnel_note = ""
        if fl.get("via_ssh_tunnel") and calib.get("estimated_ssh_tunnel_overhead_pct") is not None:
            tunnel_note = f"SSH 隧道 RTT 占比 ≈ {calib['estimated_ssh_tunnel_overhead_pct']}% (+{calib['estimated_ssh_tunnel_overhead_ms']} ms)"
        for c in fl.get("cases", []):
            segs = c.get("segments")
            seg_str = f"{segs['init_reset_s']} / {segs['erase_s']} / {segs['write_s']} / {segs['verify_s']}" if segs else "—"
            note = tunnel_note or (f"SLE {c['sle_interval_ms']} ms" if "sle_interval_ms" in c else "")
            lines.append(
                f"| {mode_labels[m]} | {c.get('label', c.get('swd_khz'))} | {_fmt(c.get('ok'))} | "
                f"{_fmt(c.get('total_s'))} | {_fmt(c.get('effective_KiB_per_s'))} | {seg_str} | {note} |"
            )
    lines.append("")

    # 4. SWD Real-Time Sampling Matrix
    lines.extend(["## 4. SWD 实时采样性能（轮询基线 vs 1~48 路板载自主流）", "", hdr, sep])
    _row("传统轮询基线 (pipe6 单 u32)", lambda d: _fmt(max(d.get("sampling", {}).get("baseline_polling", {}).get("pipe6_tar_drw", {}).get("rate_hz", 0), d.get("sampling", {}).get("baseline_polling", {}).get("pipe6_drw_only", {}).get("rate_hz", 0)), " Hz"))
    for label, vcnt, layout in (
        ("1 路峰值 (Hz / 提速倍数)", 1, "single"),
        ("4 路连续 (每路 Hz / 净 KiB/s)", 4, "continuous"),
        ("4 路离散 (每路 Hz / 净 KiB/s)", 4, "scattered"),
        ("8 路连续 (每路 Hz / 净 KiB/s)", 8, "continuous"),
        ("8 路离散 (每路 Hz / 净 KiB/s)", 8, "scattered"),
        ("16 路连续 (每路 Hz / 总点 kS/s)", 16, "continuous"),
        ("16 路离散 (每路 Hz / 总点 kS/s)", 16, "scattered"),
        ("48 路连续 (每路 Hz / 总点 kS/s)", 48, "continuous"),
        ("48 路离散 (每路 Hz / 总点 kS/s)", 48, "scattered"),
    ):

        def _cell(d, vc=vcnt, lay=layout):
            c = _best_case_by_var_layout(d, vc, lay)
            if not c:
                return "—"
            hz = c["pc_e2e"]["effective_sample_rate_hz"]
            if vc == 1:
                sp = c.get("speedup_vs_polling_x")
                return f"{hz:,.1f} Hz" + (f" ({sp}×)" if sp else "")
            if vc in (4, 8):
                return f"{hz:,.1f} Hz / {c['pc_e2e']['payload_KiB_per_s']} KiB/s"
            return f"{hz:,.1f} Hz / {c['total_points_per_s'] / 1000.0:.2f} kS/s"

        _row(label, _cell)

    def _synth_cell(d):
        parts = []
        for c in d.get("sampling", {}).get("cases", []):
            if str(c.get("layout", "")).startswith("synthetic"):
                if "host_sle" in c and c.get("host_sink_only"):
                    parts.append(f"空口 {c['host_sle'].get('sle_rx_KiB_per_s')} KiB/s")
                elif "pc_e2e" in c:
                    parts.append(f"E2E {c['pc_e2e'].get('payload_KiB_per_s')} KiB/s")
        return " · ".join(parts) if parts else "—"

    _row("纯链路合成极限 (synthetic)", _synth_cell)
    lines.append("")

    # 5. Inline MEM_OP, Reset Recovery & 45s Burn-in
    lines.extend(["## 5. 在线改参不停流、目标复位自恢复与 45 s 高负载烤机", "", hdr, sep])
    _row("在线写参 MEM_OP 写 / 读 P50", lambda d: _fmt(d.get("inline_mem_op", {}).get("write_p50_ms"), " ms") + " / " + _fmt(d.get("inline_mem_op", {}).get("read_p50_ms"), " ms"))
    _row("在线写参一致率 / 期间丢帧", lambda d: f"{d.get('inline_mem_op', {}).get('verify_ok', '—')}/{d.get('inline_mem_op', {}).get('iterations', '—')} · gaps={d.get('inline_mem_op', {}).get('stream_seq_gaps', '—')}")
    _row("目标复位自恢复 (成功 / 均耗时)", lambda d: f"{d.get('recovery', {}).get('recovered', '—')}/{d.get('recovery', {}).get('cycles', '—')} · {_fmt(d.get('recovery', {}).get('avg_recovery_ms'), ' ms')}")
    _row("长时烤机数据量 / 零丢包", lambda d: _fmt(d.get("burnin_45s", {}).get("payload_MiB"), " MiB") + " / " + _fmt(d.get("burnin_45s", {}).get("zero_loss")))
    if "wifi" in modes and "wifi_lifecycle" in modes["wifi"]:
        wl = modes["wifi"]["wifi_lifecycle"]
        lines.append("")
        lines.append(
            f"> **Wi-Fi 生命周期实测**：串口配网至 `READY` 耗时 `{_fmt(wl.get('provision_ready_s'), ' s')}`，"
            f"路由器侧 UDP 局域网发现 RTT `{_fmt(modes['wifi'].get('env', {}).get('udp_discovery', {}).get('rtt_ms'), ' ms')}`。"
        )
    lines.append("")

    # 6. EmberProbe E2E (if present)
    ep_modes = [m for m in mode_order if isinstance(modes[m].get("emberprobe"), dict) and modes[m]["emberprobe"].get("sampling_unlimited")]
    if ep_modes:
        lines.extend(["## 6. EmberProbe 端到端实测（Unlimited 采样与烧录）", "", "| 模式 | 场景 | 计划频率 (Hz) | 实测频率 (Hz) | 总点率 (kS/s) | CRC错 / 缺口 |", "| --- | --- | ---: | ---: | ---: | --- |"])
        for m in ep_modes:
            ep = modes[m]["emberprobe"]
            for c in ep.get("sampling_unlimited", []):
                if "error" in c:
                    lines.append(f"| {mode_labels[m]} | {c.get('name')} | — | ERR | — | {c['error']} |")
                else:
                    lines.append(
                        f"| {mode_labels[m]} | {c.get('name')} | {c.get('planned_target_hz')} | "
                        f"{c.get('measured_hz')} | {round(c.get('total_points_per_s', 0) / 1000.0, 2)} | "
                        f"{c.get('crc_errors', 0)} / {c.get('seq_gaps', 0)} |"
                    )
            fl = ep.get("flash")
            if isinstance(fl, dict) and fl.get("total_s") is not None:
                lines.append(
                    f"| {mode_labels[m]} | EmberProbe Flash | — | {fl['total_s']} s | {fl.get('effective_KiB_per_s', 0)} KiB/s | {_fmt(fl.get('ok'))} |"
                )
        lines.append("")

    return "\n".join(lines) + "\n"


def _write_outputs(out_dir: pathlib.Path, stem: str, data: dict) -> tuple[pathlib.Path, pathlib.Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    json_path = out_dir / f"{stem}.json"
    md_path = out_dir / f"{stem}.md"
    json_path.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    md_path.write_text(render_markdown_report(data), encoding="utf-8")
    return json_path, md_path


# ---------------------------------------------------------------------------
# Subcommand handlers: step1-sle, step2-single, merge
# ---------------------------------------------------------------------------
def _build_profile_from_args(args: argparse.Namespace) -> TargetProfile:
    return resolve_target_profile(
        args.elf,
        single_var_addr=args.single_var_addr,
        cont_base_addr=args.cont_base_addr,
        scratch_ram_base=args.scratch_ram_base,
        inline_write_addr=args.inline_write_addr,
    )


def cmd_step1_sle(args: argparse.Namespace) -> int:
    profile = _build_profile_from_args(args)
    sections = _parse_section_filter(args.only, args.skip)
    if args.skip_emberprobe:
        sections.discard("emberprobe")
    openocd_bin = find_openocd(args.openocd)
    ep_dir = None if args.skip_emberprobe else _discover_emberprobe_dir(args.emberprobe_dir)
    _log(f"Step 1 (SLE) target={profile.elf_name} ({profile.flash_size} B), single={profile.single_var_name}@0x{profile.single_var_addr:08X}")

    sle_data = run_serial_mode_suite(
        mode="sle",
        port=args.port,
        profile=profile,
        sections=sections,
        swd_khz=args.swd_khz,
        quick=args.quick,
        has_nreset=args.has_nreset,
        peer=args.peer,
        openocd_bin=openocd_bin,
        target_cfg=args.target_cfg,
        emberprobe_dir=ep_dir,
    )
    payload = {
        "schema_version": SCHEMA_VERSION,
        "step": "step1-sle",
        "generated_at": _now_iso(),
        "target": profile.to_metadata(),
        "modes": {"sle": sle_data},
    }
    out_dir = pathlib.Path(args.out_dir)
    jpath, mpath = _write_outputs(out_dir, "step1-sle", payload)
    _log(f"Step 1 complete -> {jpath} & {mpath}")
    return 0


def cmd_step2_single(args: argparse.Namespace) -> int:
    profile = _build_profile_from_args(args)
    sections = _parse_section_filter(args.only, args.skip)
    if args.skip_emberprobe:
        sections.discard("emberprobe")
    only_tokens = {tok.strip() for tok in (args.only or "").split(",") if tok.strip()}
    run_wired = "wifi" not in only_tokens or "wired" in only_tokens
    run_wifi = "wired" not in only_tokens or "wifi" in only_tokens
    openocd_bin = find_openocd(args.openocd)
    ep_dir = None if args.skip_emberprobe else _discover_emberprobe_dir(args.emberprobe_dir)

    if run_wired and not args.port:
        raise ValueError("--port is required when running the wired phase")
    if run_wifi and not args.wifi_probe_ip and not args.port:
        raise ValueError("--port is required to provision Wi-Fi unless --wifi-probe-ip is specified")

    modes_out: dict[str, dict] = {}
    _log(f"Step 2 (Single-board Wired + Router-local Wi-Fi) target={profile.elf_name} ({profile.flash_size} B)")

    # Phase 2A: Wired
    if run_wired:
        modes_out["wired"] = run_serial_mode_suite(
            mode="wired",
            port=args.port,
            profile=profile,
            sections=sections,
            swd_khz=args.swd_khz,
            quick=args.quick,
            has_nreset=args.has_nreset,
            peer=None,
            openocd_bin=openocd_bin,
            target_cfg=args.target_cfg,
            emberprobe_dir=ep_dir,
        )

    # Phase 2B: Wi-Fi (Board <-> Router scope via SSH on router_host)
    if run_wifi:
        if not args.router_host:
            raise ValueError("--router-host is required when running the Wi-Fi benchmark phase (or pass --skip wifi)")
        provisioned_here = False
        wifi_lifecycle: dict = {}
        probe_ip = args.wifi_probe_ip
        probe_port = args.wifi_probe_port
        try:
            if not probe_ip:
                client_ipv4 = resolve_router_client_ip(
                    args.router_host,
                    getattr(args, "router_client_ip", None),
                    ssh_port=args.ssh_port,
                )
                ssid_hex = getattr(args, "wifi_ssid_hex", None) or os.environ.get("NEARDAP_WIFI_SSID_HEX")
                ssid = (
                    None
                    if ssid_hex
                    else (args.wifi_ssid or os.environ.get("NEARDAP_WIFI_SSID") or input("2.4 GHz Wi-Fi SSID: ").strip())
                )
                password_hex = getattr(args, "wifi_password_hex", None) or os.environ.get("NEARDAP_WIFI_PASSWORD_HEX")
                password = (
                    None
                    if password_hex
                    else (os.environ.get("NEARDAP_WIFI_PASSWORD") or getpass.getpass("2.4 GHz Wi-Fi Password: "))
                )
                _log(f"[wifi] provisioning board on {args.port} with ClientIPv4={client_ipv4} (RAM-only)...")
                prov = provision_wifi_via_serial(
                    args.port,
                    ssid,
                    password,
                    client_ipv4,
                    ssid_hex=ssid_hex,
                    password_hex=password_hex,
                )
                provisioned_here = True
                probe_ip = prov["ipv4"]
                probe_port = int(prov.get("port", 4441))
                wifi_lifecycle = {
                    "provision_ready_s": prov.get("provision_ready_s"),
                    "probe_ip": probe_ip,
                    "probe_port": probe_port,
                    "initial_rssi": prov.get("rssi"),
                    "channel": prov.get("channel"),
                    "allowlisted_client": client_ipv4,
                }
                _log(f"[wifi] READY at {probe_ip}:{probe_port} in {prov.get('provision_ready_s')}s")

            _log(f"[wifi] probing router runtime on {args.router_user}@{args.router_host}...")
            rt_info = probe_router_runtime(args.router_host, args.router_user, ssh_port=args.ssh_port)
            chosen_rt = rt_info["selected_runtime"] if args.router_runtime == "auto" else args.router_runtime
            if not chosen_rt:
                raise RuntimeError("Router has neither python3 >= 3.8 nor lua + nixio available over SSH")
            _log(f"[wifi] running board<->router worker via {chosen_rt} on {args.router_host}...")

            router_sec = [s for s in ROUTER_SECTIONS if s in sections]
            worker_cfg = {
                "probe_ip": probe_ip,
                "probe_port": probe_port,
                "swd_khz": args.swd_khz,
                "quick": args.quick,
                "has_nreset": args.has_nreset,
                "sections": router_sec,
                "single_var_addr": profile.single_var_addr,
                "cont_48_addrs": list(profile.cont_48_addrs),
                "scattered_48_addrs": list(profile.scattered_48_addrs),
                "scratch_ram_base": profile.scratch_ram_base,
                "scratch_ram_size": profile.scratch_ram_size,
                "inline_write_addr": profile.inline_write_addr,
                "flash_base": profile.flash_base,
                "flash_size": profile.flash_size,
                "flash_sha256": profile.flash_sha256,
            }
            wifi_report = run_router_wifi_worker(
                router_host=args.router_host,
                router_user=args.router_user,
                ssh_port=args.ssh_port,
                runtime=chosen_rt,
                worker_cfg=worker_cfg,
            )
            wifi_report["router_runtime_probe"] = rt_info
            if wifi_lifecycle:
                wifi_report["wifi_lifecycle"] = wifi_lifecycle

            if "flash" in sections:
                _log("[wifi] running OpenOCD flash benchmark...")
                router_info_p50 = (
                    wifi_report.get("link", {}).get("window1", {}).get("info_rtt", {}).get("p50_ms")
                )
                wifi_report["flash"] = run_wifi_openocd_flash_matrix(
                    profile,
                    probe_ip=probe_ip,
                    probe_port=probe_port,
                    router_host=args.router_host,
                    router_user=args.router_user,
                    ssh_port=args.ssh_port,
                    router_has_openocd=bool(rt_info.get("openocd")),
                    local_openocd_bin=openocd_bin,
                    router_local_info_p50_ms=router_info_p50,
                    target_cfg=args.target_cfg,
                    quick=args.quick,
                )

            if "emberprobe" in sections and ep_dir is not None:
                _log("[wifi] running EmberProbe end-to-end Wi-Fi benchmark via SSH tunnel...")
                with open_ssh_tunnel(args.router_host, args.router_user, probe_ip, probe_port, ssh_port=args.ssh_port) as (fh, fp):
                    ep_res = _run_emberprobe_bench(
                        emberprobe_dir=ep_dir,
                        mode="wifi",
                        profile=profile,
                        swd_khz=args.swd_khz,
                        quick=args.quick,
                        openocd_bin=openocd_bin,
                        target_cfg=args.target_cfg,
                        wifi_host=fh,
                        wifi_port=fp,
                    )
                    ep_res["via_ssh_tunnel"] = True
                    wifi_report["emberprobe"] = ep_res

            modes_out["wifi"] = wifi_report
        finally:
            if provisioned_here and not args.keep_wifi:
                _log(f"[wifi] stopping temporary RAM-only Wi-Fi mode on {args.port}...")
                stop_wifi_via_serial(args.port)

    out_dir = pathlib.Path(args.out_dir)
    step2_existing = out_dir / "step2-single.json"
    if (not run_wired or not run_wifi) and step2_existing.is_file():
        try:
            prev_modes = json.loads(step2_existing.read_text(encoding="utf-8")).get("modes", {})
            for keep_mode in ("wired", "wifi"):
                if keep_mode not in modes_out and isinstance(prev_modes.get(keep_mode), dict):
                    modes_out[keep_mode] = prev_modes[keep_mode]
        except Exception:
            pass

    payload = {
        "schema_version": SCHEMA_VERSION,
        "step": "step2-single",
        "generated_at": _now_iso(),
        "target": profile.to_metadata(),
        "modes": modes_out,
    }
    jpath, mpath = _write_outputs(out_dir, "step2-single", payload)
    _log(f"Step 2 complete -> {jpath} & {mpath}")

    # Auto-merge with Step 1 if present in the same output directory
    step1_path = out_dir / "step1-sle.json"
    if step1_path.is_file():
        step1_data = json.loads(step1_path.read_text(encoding="utf-8"))
        merged = merge_step_reports(step1_data, payload)
        cj, cm = _write_outputs(out_dir, "combined-report", merged)
        _log(f"Auto-merged 3-mode report -> {cj} & {cm}")
    return 0


def cmd_merge(args: argparse.Namespace) -> int:
    step1 = json.loads(pathlib.Path(args.step1).read_text(encoding="utf-8")) if args.step1 and pathlib.Path(args.step1).is_file() else None
    step2 = json.loads(pathlib.Path(args.step2).read_text(encoding="utf-8")) if args.step2 and pathlib.Path(args.step2).is_file() else None
    if step1 is None and step2 is None:
        raise FileNotFoundError("Provide at least one existing JSON report (--step1 and/or --step2)")
    merged = merge_step_reports(step1, step2)
    cj, cm = _write_outputs(pathlib.Path(args.out_dir), "combined-report", merged)
    _log(f"Merged 3-mode report -> {cj} & {cm}")
    return 0


def _add_common_args(p: argparse.ArgumentParser, *, port_required: bool = True) -> None:
    p.add_argument("--port", required=port_required, default=None, help="USB serial port of the E528H board (e.g. COMx)")
    p.add_argument("--elf", required=True, help="Path to target firmware ELF (e.g. path/to/target.elf)")
    p.add_argument("--out-dir", default="build/benchmarks/latest", help="Output directory for JSON/Markdown reports")
    p.add_argument("--swd-khz", type=int, default=8000, help="Primary SWD clock in kHz (default: 8000)")
    p.add_argument("--target-cfg", default="target/stm32h7x.cfg", help="OpenOCD target cfg (default: target/stm32h7x.cfg)")
    p.add_argument("--openocd", default=None, help="Explicit OpenOCD executable path (auto-detected from PATH if omitted)")
    p.add_argument("--emberprobe-dir", default=None, help="Path to EmberProbe near-dap-streaming worktree")
    p.add_argument("--skip-emberprobe", action="store_true", help="Skip optional EmberProbe end-to-end tests")
    p.add_argument("--has-nreset", action="store_true", help="Use IO13 hardware nRESET pin instead of AIRCR SYSRESETREQ")
    p.add_argument("--quick", action="store_true", help="Short smoke-test durations (1.5s streams, 3x reset, 10s burn-in)")
    p.add_argument("--only", default=None, help="Comma-separated sections to run (link,memory_io,flash,sampling,inline_mem_op,recovery,burnin_45s,emberprobe,wired,wifi)")
    p.add_argument("--skip", default=None, help="Comma-separated sections to skip")
    p.add_argument("--single-var-addr", type=lambda v: int(v, 0), default=None, help="Override 1-var live address")
    p.add_argument("--cont-base-addr", type=lambda v: int(v, 0), default=None, help="Override 48-var continuous base address")
    p.add_argument("--scratch-ram-base", type=lambda v: int(v, 0), default=None, help="Override 64 KiB scratch SRAM address")
    p.add_argument("--inline-write-addr", type=lambda v: int(v, 0), default=None, help="Override inline MEM_OP u32 address")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Near-DAP two-step unified batch benchmark suite")
    sub = parser.add_subparsers(dest="command", required=True)

    p1 = sub.add_parser("step1-sle", help="Step 1: Dual-board SLE wireless full benchmark")
    _add_common_args(p1)
    p1.add_argument("--peer", default=None, help="Optional pinned target SLE MAC (12 hex chars)")
    p1.set_defaults(func=cmd_step1_sle)

    p2 = sub.add_parser("step2-single", help="Step 2: Single-board Wired + Router-local Wi-Fi full benchmark")
    _add_common_args(p2, port_required=False)
    p2.add_argument(
        "--router-host",
        default=None,
        help="Router SSH host/alias or IP for board<->router Wi-Fi scope (required unless --skip wifi)",
    )
    p2.add_argument("--router-client-ip", default=None, help="Explicit router LAN IPv4 for AT+E5WIFI allowlist (auto-resolved from `ssh -G` when --router-host is an SSH alias)")
    p2.add_argument("--router-user", default="root", help="SSH username for router (default: root)")
    p2.add_argument("--ssh-port", type=int, default=22, help="Router SSH port (default: 22)")
    p2.add_argument("--router-runtime", choices=("auto", "python3", "lua_nixio"), default="auto", help="Router script runtime (default: auto)")
    p2.add_argument("--wifi-ssid", default=None, help="2.4 GHz Wi-Fi SSID (or set NEARDAP_WIFI_SSID)")
    p2.add_argument("--wifi-ssid-hex", default=None, help="UTF-8 hex-encoded 2.4 GHz Wi-Fi SSID (or set NEARDAP_WIFI_SSID_HEX; avoids Windows console encoding issues)")
    p2.add_argument("--wifi-password-hex", default=None, help="UTF-8 hex-encoded 2.4 GHz Wi-Fi password (or set NEARDAP_WIFI_PASSWORD_HEX)")
    p2.add_argument("--wifi-probe-ip", default=None, help="Skip USB Wi-Fi provisioning and connect directly to existing probe IP")
    p2.add_argument("--wifi-probe-port", type=int, default=4441, help="Wi-Fi probe TCP port (default: 4441)")
    p2.add_argument("--keep-wifi", action="store_true", help="Keep board Wi-Fi active after Step 2 completes")
    p2.set_defaults(func=cmd_step2_single)

    pm = sub.add_parser("merge", help="Merge Step 1 (SLE) and Step 2 (Wired + Wi-Fi) reports into a 3-mode summary")
    pm.add_argument("--step1", default="build/benchmarks/latest/step1-sle.json", help="Path to step1-sle.json")
    pm.add_argument("--step2", default="build/benchmarks/latest/step2-single.json", help="Path to step2-single.json")
    pm.add_argument("--out-dir", default="build/benchmarks/latest", help="Output directory for combined report")
    pm.set_defaults(func=cmd_merge)

    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
