# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Offline unit tests for the Near-DAP HIL stress test suite modules and CLI."""

from __future__ import annotations

import pathlib
import struct
import subprocess
import sys
import tempfile
import unittest

_REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
_HOST_DIR = _REPO_ROOT / "host"
_HIL_DIR = _REPO_ROOT / "tests" / "firmware" / "hil"

for _p in (str(_HOST_DIR), str(_HIL_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

from stress.bridge_openocd_gdb_suite import (  # noqa: E402
    build_gdb_batch_script,
    parse_gdb_batch_output,
    parse_openocd_flash_metrics,
)
from stress.common import (  # noqa: E402
    Suite,
    build_elf_flash_image,
    percentile_int,
    resolve_target_layout,
    swd_parity,
)
from stress.runner import SLE_PHASES, WIRED_PHASES, build_parser, resolve_phases  # noqa: E402


def _write_synthetic_elf32(
    path: pathlib.Path,
    *,
    flash_payload: bytes,
    symbols: list[tuple[str, int, int, int]],
) -> None:
    """Write a minimal valid ARM ELF32 little-endian image with PT_LOAD Flash + RAM + .symtab/.strtab."""
    ehdr_size = 52
    ph_size = 32
    sh_size = 40
    phoff = ehdr_size
    phnum = 2
    flash_off = phoff + phnum * ph_size

    strtab = bytearray(b"\x00")
    sym_entries = [b"\x00" * 16]
    for name, addr, size, st_type in symbols:
        name_off = len(strtab)
        strtab.extend(name.encode("ascii") + b"\x00")
        sym_entries.append(struct.pack("<IIIBBH", name_off, addr, size, (1 << 4) | (st_type & 0x0F), 0, 1))
    symtab = b"".join(sym_entries)

    sym_off = flash_off + len(flash_payload)
    str_off = sym_off + len(symtab)
    shoff = str_off + len(strtab)

    ehdr = struct.pack(
        "<16sHHIIIIIHHHHHH",
        b"\x7fELF\x01\x01\x01" + b"\x00" * 9,
        2,
        40,
        1,
        0x08000000,
        phoff,
        shoff,
        0,
        ehdr_size,
        ph_size,
        phnum,
        sh_size,
        4,
        0,
    )
    ph_flash = struct.pack("<IIIIIIII", 1, flash_off, 0x08000000, 0x08000000, len(flash_payload), len(flash_payload), 5, 4)
    ph_ram = struct.pack("<IIIIIIII", 1, 0, 0x20000000, 0x20000000, 0, 0x4000, 6, 4)

    sh_null = b"\x00" * sh_size
    sh_ram = struct.pack("<IIIIIIIIII", 0, 8, 0x3, 0x20000000, 0, 0x4000, 0, 0, 4, 0)
    sh_symtab = struct.pack("<IIIIIIIIII", 0, 2, 0, 0, sym_off, len(symtab), 3, 1, 4, 16)
    sh_strtab = struct.pack("<IIIIIIIIII", 0, 3, 0, 0, str_off, len(strtab), 0, 0, 1, 0)

    path.write_bytes(ehdr + ph_flash + ph_ram + flash_payload + symtab + bytes(strtab) + sh_null + sh_ram + sh_symtab + sh_strtab)


class HilStressUnitTests(unittest.TestCase):
    def test_cli_help_runs_cleanly_without_hardware(self) -> None:
        script = _HIL_DIR / "stress_hil.py"
        proc = subprocess.run(
            [sys.executable, str(script), "--help"],
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("--mode", proc.stdout)
        self.assertIn("--phases", proc.stdout)
        self.assertIn("--sle-interval", proc.stdout)

    def test_resolve_phases_and_parser_defaults(self) -> None:
        self.assertEqual(resolve_phases("wired", ["all"], has_elf=True), list(WIRED_PHASES))
        self.assertEqual(
            resolve_phases("wired", ["all"], has_elf=False),
            [p for p in WIRED_PHASES if p not in ("openocd", "gdb")],
        )
        self.assertEqual(resolve_phases("sle", ["all"], has_elf=True), list(SLE_PHASES))
        self.assertEqual(resolve_phases("sle", ["sle-reg,verify", "dap", "verify"], has_elf=False), ["sle-reg", "verify", "dap"])
        with self.assertRaises(ValueError):
            resolve_phases("wired", ["sle-reg"], has_elf=False)

        parser = build_parser()
        args = parser.parse_args(["--port", "COM9", "--mode", "sle", "--sle-interval", "0x20", "--dpidr", "0x6BA02477"])
        self.assertEqual(args.port, "COM9")
        self.assertEqual(args.mode, "sle")
        self.assertEqual(args.sle_interval, 0x20)
        self.assertEqual(args.dpidr, 0x6BA02477)

    def test_target_layout_generic_and_lab_elf_resolution(self) -> None:
        generic_no_elf = resolve_target_layout(None)
        self.assertEqual(len(generic_no_elf.cont_48_addrs), 48)
        self.assertEqual(len(generic_no_elf.discrete_48_addrs), 48)
        self.assertFalse(generic_no_elf.has_freertos)
        self.assertFalse(generic_no_elf.has_lab_symbols)

        with tempfile.TemporaryDirectory() as tmp:
            elf_path = pathlib.Path(tmp) / "lab.elf"
            payload = bytes(range(256)) * 4
            _write_synthetic_elf32(
                elf_path,
                flash_payload=payload,
                symbols=[
                    ("uwTick", 0x2000274C, 4, 1),
                    ("g_stressFrames", 0x20001400, 512, 1),
                    ("g_stressWrite", 0x200007F4, 40, 1),
                    ("g_stressWriteU32", 0x2000081C, 4, 1),
                    ("g_stressEcho", 0x20002710, 20, 1),
                    ("g_stressBytes", 0x20001FFC, 4, 1),
                    ("g_labStatus", 0x20000900, 32, 1),
                    ("g_labControl", 0x20000940, 16, 1),
                    ("pxCurrentTCB", 0x20000A00, 4, 1),
                    ("AppRtos_OnTim7Elapsed", 0x08000101, 32, 2),
                ],
            )
            layout = resolve_target_layout(elf_path)
            self.assertEqual(layout.tick_addr, 0x2000274C)
            self.assertTrue(layout.tick_is_ms)
            self.assertEqual(layout.mem_write_addr, 0x200007F4)
            self.assertEqual(layout.inline_write_addr, 0x2000081C)
            self.assertEqual(layout.echo_changes_addr, 0x20002720)
            self.assertEqual(layout.subwidth_base_addr, 0x20001FFC)
            self.assertTrue(layout.has_freertos)
            self.assertTrue(layout.has_lab_symbols)
            self.assertEqual(layout.gdb_hbreak_symbol, "AppRtos_OnTim7Elapsed")

            img, segs = build_elf_flash_image(elf_path, image_size=4096)
            self.assertEqual(len(img), 4096)
            self.assertEqual(img[: len(payload)], payload)
            self.assertEqual(img[len(payload) :], b"\xff" * (4096 - len(payload)))
            self.assertEqual(segs, [(0x08000000, len(payload))])

    def test_openocd_and_gdb_parsers_and_suite_formatting(self) -> None:
        oocd_out = (
            "wrote 131072 bytes from file target.elf in 3.200s (40.000 KiB/s)\n"
            "** Programming Finished **\n"
            "verified 105764 bytes in 1.950s (52.967 KiB/s)\n"
            "** Verified OK **\n"
            "dumped 131072 bytes in 2.810s (45.552 KiB/s)\n"
        )
        m = parse_openocd_flash_metrics(oocd_out)
        self.assertTrue(m["programming_finished"])
        self.assertTrue(m["verified_ok"])
        self.assertAlmostEqual(m["write_KiB_s"], 40.0)
        self.assertAlmostEqual(m["verify_KiB_s"], 52.967)
        self.assertAlmostEqual(m["dump_KiB_s"], 45.552)

        generic_layout = resolve_target_layout(None, gdb_hbreak_symbol="SysTick_Handler")
        script = build_gdb_batch_script(3333, generic_layout, hbreak_hits=3, stepi_count=4, halt_resume_cycles=2)
        self.assertIn("target extended-remote 127.0.0.1:3333", script)
        self.assertIn("hbreak SysTick_Handler", script)
        self.assertIn("MEM_READBACK=0x%x", script)

        fake_gdb_out = (
            "  1 Thread 1 (main)\n"
            "BP_HIT_0 PC=0x8001000\n"
            "BP_HIT_1 PC=0x8001000\n"
            "BP_HIT_2 PC=0x8001000\n"
            "PC_BEFORE_STEP=0x8001000\n"
            "PC_AFTER_STEP=0x8001010\n"
            "MEM_READBACK=0x5a5acafe\n"
            "MEM_RESTORED=1\n"
            "===HALTRESUME_DONE===\n"
        )
        ok, gm = parse_gdb_batch_output(fake_gdb_out, generic_layout, expected_hbreak_hits=3)
        self.assertTrue(ok, gm)
        self.assertEqual(gm["bp_hits"], 3)

        self.assertEqual(swd_parity(0x6BA02477), 1)
        self.assertEqual(percentile_int([10, 20, 30, 40], 0.50), 20)

        suite = Suite()
        suite.record("sample_pass", True, "ok", {"v": 1}, phase="verify")
        self.assertTrue(suite.all_passed)
        md = suite.to_markdown("Test Report", {"mode": "sle"})
        self.assertIn("| 1 | verify | sample_pass | **PASS** | `ok` |", md)


if __name__ == "__main__":
    unittest.main()
