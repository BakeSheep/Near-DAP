# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Unified CLI runner for Near-DAP wired and dual-board SLE HIL stress test suites."""

from __future__ import annotations

import argparse
import datetime
import json
import pathlib
import time
from contextlib import closing
from typing import Optional, Sequence

from near_dap.backends import SerialDapBackend
from near_dap.serial_win32 import Win32SerialPort

from .bridge_openocd_gdb_suite import run_bridge_suite, run_openocd_and_gdb_suite
from .common import (
    DEFAULT_MPU_FORBIDDEN_ADDR,
    Suite,
    TargetLayout,
    at_cmd,
    ensure_at_mode,
    mem_ap_init,
    mem_read_words,
    resolve_target_layout,
    swd_connect,
    swd_disconnect,
    swd_read_dpidr,
)
from .dap_swd_suite import run_dap_swd_suite
from .protocol_suite import run_sle_link_suite, run_wired_protocol_suite
from .sle_regression_suite import run_sle_regression_suite
from .stream_suite import run_stream_suite

WIRED_PHASES: tuple[str, ...] = ("protocol", "dap", "stream", "bridge", "openocd", "gdb", "verify")
SLE_PHASES: tuple[str, ...] = ("link", "dap", "sle-reg", "stream", "bridge", "openocd", "gdb", "verify")


def resolve_phases(mode: str, requested: Sequence[str], *, has_elf: bool) -> list[str]:
    """Expand and validate the ordered list of stress phases for a mode."""
    allowed = SLE_PHASES if mode == "sle" else WIRED_PHASES
    tokens: list[str] = []
    for item in requested:
        for part in item.split(","):
            tok = part.strip().lower()
            if tok:
                tokens.append(tok)
    if not tokens or "all" in tokens:
        phases = list(allowed)
        if not has_elf:
            phases = [p for p in phases if p not in ("openocd", "gdb")]
        return phases
    unknown = [tok for tok in tokens if tok not in allowed]
    if unknown:
        raise ValueError(f"Unknown phase(s) for mode={mode}: {', '.join(unknown)} (allowed: {', '.join(allowed)})")
    ordered: list[str] = []
    for tok in tokens:
        if tok not in ordered:
            ordered.append(tok)
    return ordered


def run_verify_phase(
    port: str,
    suite: Suite,
    layout: TargetLayout,
    *,
    wireless: bool,
    high_baud: int = 2_000_000,
) -> None:
    """Verify board returns cleanly to 115200 AT mode and target MCU remains alive over SWD."""
    sp = Win32SerialPort(port, 115200)
    try:
        at_ok = ensure_at_mode(sp)
        ver = at_cmd(sp, "AT+E5VER?") if at_ok else []
        stat = at_cmd(sp, "AT+E5STAT?") if at_ok else []
        peer = at_cmd(sp, "AT+E5PEER?") if at_ok else []
        ver_line = next((ln for ln in ver if ln.startswith("+E5VER:")), "")
        stat_line = next((ln for ln in stat if ln.startswith("+E5STAT:")), "")
        peer_line = next((ln for ln in peer if ln.startswith("+E5PEER:")), "")
    finally:
        sp.close()

    time.sleep(0.15)
    with closing(
        SerialDapBackend(
            port,
            wireless=wireless,
            high_baud=high_baud,
            sle_interval=0x0C if wireless else 0,
            link_wait_s=8.0,
        )
    ) as b:
        swd_connect(b, 4000)
        try:
            dpidr = swd_read_dpidr(b)
            mem_ap_init(b, dpidr)
            t1 = mem_read_words(b, layout.tick_addr, 1)[0]
            time.sleep(0.25)
            t2 = mem_read_words(b, layout.tick_addr, 1)[0]
        finally:
            swd_disconnect(b)

    tick_delta = (t2 - t1) & 0xFFFFFFFF
    tick_ok = (150 <= tick_delta <= 400) if layout.tick_is_ms else (tick_delta > 0)
    dp_ok = dpidr == layout.expected_dpidr if layout.expected_dpidr is not None else dpidr not in (0, 0xFFFFFFFF)
    suite.record(
        f"{'SLE ' if wireless else ''}Final board AT/NV & live target MCU health check",
        at_ok and bool(ver_line) and bool(stat_line) and dp_ok and tick_ok,
        f"{stat_line}, {peer_line}, DPIDR=0x{dpidr:08X}, {layout.tick_name}_250ms=+{tick_delta}",
        {
            "ver": ver_line,
            "status": stat_line,
            "peer": peer_line,
            "dpidr": f"0x{dpidr:08X}",
            "tick_delta_250ms": tick_delta,
        },
        phase="verify",
    )


def _parse_int_auto(value: str) -> int:
    return int(value, 0)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="stress_hil.py",
        description="Near-DAP wired and dual-board SLE hardware-in-the-loop full stress test suite.",
    )
    parser.add_argument("--port", required=True, help="Serial port of the Near-DAP board (e.g. COMx or /dev/ttyUSB0).")
    parser.add_argument(
        "--mode",
        choices=("wired", "sle"),
        default="wired",
        help="Transport topology: 'wired' (single board connected to target SWD) or 'sle' (dual-board Host->Target).",
    )
    parser.add_argument(
        "--phases",
        nargs="+",
        default=["all"],
        help=(
            "Phases to run (comma or space separated, or 'all'). "
            f"wired: {', '.join(WIRED_PHASES)}; sle: {', '.join(SLE_PHASES)}."
        ),
    )
    parser.add_argument("--elf", default=None, help="Target ARM ELF32 firmware image for symbol discovery, OpenOCD, and GDB.")
    parser.add_argument("--baud", type=int, default=2_000_000, help="High-speed binary UART baud rate (default: 2000000).")
    parser.add_argument(
        "--sle-interval",
        type=_parse_int_auto,
        default=0,
        help="SLE connection interval slots for streaming phase (0 = firmware auto-boost 0x0C->0x20->0x0C, 0x20 = fixed 4.00ms).",
    )
    parser.add_argument("--dpidr", type=_parse_int_auto, default=None, help="Expected target SWD DPIDR (auto-detected if omitted).")
    parser.add_argument(
        "--mpu-fault-addr",
        type=_parse_int_auto,
        default=DEFAULT_MPU_FORBIDDEN_ADDR,
        help="Unmapped/MPU-faulting address for inline MEM_OP fault recovery test (default: 0x60000000).",
    )
    parser.add_argument("--openocd", default=None, help="Explicit path to OpenOCD binary with cmsis-dap TCP backend.")
    parser.add_argument("--openocd-scripts", default=None, help="Explicit OpenOCD scripts directory (-s).")
    parser.add_argument("--target-cfg", default="target/stm32h7x.cfg", help="OpenOCD target config (default: target/stm32h7x.cfg).")
    parser.add_argument("--cpu-target", default="stm32h7x.cpu0", help="OpenOCD CPU target name for -rtos FreeRTOS.")
    parser.add_argument("--gdb", default=None, help="Explicit path to arm-none-eabi-gdb binary.")
    parser.add_argument("--gdb-hbreak", default=None, help="Override symbol name used for GDB hardware breakpoint stress.")
    parser.add_argument("--endurance-s", type=float, default=30.0, help="Sustained endurance stream duration in seconds (default: 30; 0 to skip).")
    parser.add_argument("--skip-reboot", action="store_true", help="Skip BIN_CMD_REBOOT in wired protocol phase.")
    parser.add_argument("--skip-flash", action="store_true", help="Skip destructive OpenOCD Flash programming runs (still runs verify/dump).")
    parser.add_argument("--quick", action="store_true", help="Run shorter iteration counts and 5s endurance for fast smoke regression.")
    parser.add_argument("--output-json", default=None, help="Write structured JSON test results to this path.")
    parser.add_argument("--output-md", default=None, help="Write Markdown summary report to this path.")
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    layout = resolve_target_layout(
        args.elf,
        expected_dpidr=args.dpidr,
        mpu_forbidden_addr=args.mpu_fault_addr,
        gdb_hbreak_symbol=args.gdb_hbreak,
    )
    try:
        phases = resolve_phases(args.mode, args.phases, has_elf=layout.elf_path is not None)
    except ValueError as exc:
        parser.error(str(exc))

    wireless = args.mode == "sle"
    endurance_s = min(args.endurance_s, 5.0) if (args.quick and args.endurance_s > 0) else args.endurance_s

    suite = Suite()
    started_at = datetime.datetime.now(datetime.timezone.utc).isoformat()
    t_start = time.perf_counter()

    print(
        f"=== Near-DAP HIL Stress Suite | mode={args.mode} port={args.port} baud={args.baud} "
        f"phases={','.join(phases)} quick={args.quick} ===",
        flush=True,
    )

    openocd_ran = False
    for phase in phases:
        if phase == "protocol":
            run_wired_protocol_suite(
                args.port,
                suite,
                layout,
                high_baud=args.baud,
                skip_reboot=args.skip_reboot,
            )
        elif phase == "link":
            run_sle_link_suite(
                args.port,
                suite,
                layout,
                high_baud=args.baud,
                reconnect_cycles=2 if args.quick else 5,
                session_cycles=4 if args.quick else 10,
            )
        elif phase == "dap":
            run_dap_swd_suite(
                args.port,
                suite,
                layout,
                wireless=wireless,
                high_baud=args.baud,
                quick=args.quick,
            )
        elif phase == "sle-reg":
            run_sle_regression_suite(
                args.port,
                suite,
                layout,
                high_baud=args.baud,
                quick=args.quick,
            )
        elif phase == "stream":
            run_stream_suite(
                args.port,
                suite,
                layout,
                wireless=wireless,
                high_baud=args.baud,
                sle_interval=args.sle_interval,
                endurance_s=endurance_s,
                quick=args.quick,
            )
        elif phase == "bridge":
            run_bridge_suite(
                args.port,
                suite,
                layout,
                wireless=wireless,
                high_baud=args.baud,
                quick=args.quick,
            )
        elif phase in ("openocd", "gdb") and not openocd_ran:
            openocd_ran = True
            run_openocd_and_gdb_suite(
                args.port,
                suite,
                layout,
                wireless=wireless,
                run_openocd_phase="openocd" in phases,
                run_gdb_phase="gdb" in phases,
                high_baud=args.baud,
                openocd_path=args.openocd,
                openocd_scripts=args.openocd_scripts,
                gdb_path=args.gdb,
                target_cfg=args.target_cfg,
                cpu_target_name=args.cpu_target,
                skip_flash=args.skip_flash,
                quick=args.quick,
            )
        elif phase == "verify":
            run_verify_phase(
                args.port,
                suite,
                layout,
                wireless=wireless,
                high_baud=args.baud,
            )

    elapsed_s = round(time.perf_counter() - t_start, 2)
    metadata = {
        "started_at_utc": started_at,
        "elapsed_s": elapsed_s,
        "mode": args.mode,
        "port": args.port,
        "baud": args.baud,
        "sle_interval": args.sle_interval,
        "phases": phases,
        "quick": args.quick,
        "elf": layout.elf_path.name if layout.elf_path else None,
    }

    if args.output_json:
        out_json = pathlib.Path(args.output_json)
        out_json.parent.mkdir(parents=True, exist_ok=True)
        out_json.write_text(json.dumps(suite.to_dict(metadata), indent=2, ensure_ascii=False), encoding="utf-8")

    if args.output_md:
        out_md = pathlib.Path(args.output_md)
        out_md.parent.mkdir(parents=True, exist_ok=True)
        title = f"Near-DAP {'SLE' if wireless else 'Wired'} HIL Stress Report"
        out_md.write_text(suite.to_markdown(title, metadata), encoding="utf-8")

    print(
        f"\n=== HIL STRESS SUMMARY ({args.mode}): {suite.passed_count}/{suite.total_count} passed in {elapsed_s:.1f}s ===",
        flush=True,
    )
    return 0 if suite.all_passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
