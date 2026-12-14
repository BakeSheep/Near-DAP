#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Inspect WS63 linker map metrics and verify built Near-DAP .fwpkg packages."""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import subprocess
import sys
from typing import Any

_REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
_DEFAULT_MAP = _REPO_ROOT / "build/unified/output/ws63/acore/ws63-liteos-app/ws63-liteos-app.map"
_DEFAULT_UPGRADE = _REPO_ROOT / "build/unified/e528h-near-dap.fwpkg"
_DEFAULT_FULL = _REPO_ROOT / "build/unified/e528h-near-dap-all.fwpkg"

_ITCM_END = 0x150000
_MIN_TCM_FREE = 1880
_MAX_MAIN_ITCM = 1506
_TEST_SYMBOLS = re.compile(r"\b(?:e528h_mock_serial_|fake_osal_|fake_clock_)\w+")


def parse_map(map_path: pathlib.Path, forbid_symbols: list[str]) -> dict[str, Any]:
    text = map_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()

    def _find_section_size(sec_name: str) -> int:
        pat = re.compile(rf"^{re.escape(sec_name)}\s+0x[0-9a-fA-F]+\s+0x([0-9a-fA-F]+)")
        for line in lines:
            m = pat.match(line)
            if m:
                return int(m.group(1), 16)
        return 0

    def _find_symbol_val(sym: str) -> int:
        pat = re.compile(rf"^\s+0x([0-9a-fA-F]+)\s+{re.escape(sym)}\s*=")
        for line in lines:
            m = pat.match(line)
            if m:
                return int(m.group(1), 16)
        return 0

    main_itcm: dict[str, int] = {}
    main_sram_text: dict[str, int] = {}
    main_sram_rodata: dict[str, int] = {}
    section_re = re.compile(r"^\s+(\.patch\.(?:text|rodata)\.on\.(?:itcm|sram))\s*$")
    detail_re = re.compile(r"^\s+0x[0-9a-fA-F]+\s+0x([0-9a-fA-F]+)\s+.*libmain\.a\(([^)]+)\)")

    pending_sec: str | None = None
    for line in lines:
        m_sec = section_re.match(line)
        if m_sec:
            pending_sec = m_sec.group(1)
            continue
        if pending_sec is not None:
            m_det = detail_re.match(line)
            if m_det:
                size = int(m_det.group(1), 16)
                obj = m_det.group(2)
                if pending_sec == ".patch.text.on.itcm":
                    main_itcm[obj] = main_itcm.get(obj, 0) + size
                elif pending_sec == ".patch.text.on.sram":
                    main_sram_text[obj] = main_sram_text.get(obj, 0) + size
                elif pending_sec == ".patch.rodata.on.sram":
                    main_sram_rodata[obj] = main_sram_rodata.get(obj, 0) + size
            pending_sec = None

    tcm_used = _find_symbol_val("__tcm_text_size__")
    tcm_end = _find_symbol_val("__tcm_text_end__")
    tcm_begin = _find_symbol_val("__tcm_text_begin__")
    if not (0 < tcm_begin < tcm_end and tcm_end - tcm_begin == tcm_used):
        raise ValueError("Missing or inconsistent TCM linker symbols")
    tcm_free = _ITCM_END - tcm_end

    forbidden_hits = sorted(set(_TEST_SYMBOLS.findall(text)))
    for sym in forbid_symbols:
        if re.search(rf"\b{re.escape(sym)}\b", text):
            forbidden_hits.append(sym)

    return {
        "text_bytes": _find_section_size(".text"),
        "data_bytes": _find_section_size(".data"),
        "bss_bytes": _find_section_size(".bss"),
        "tcm_text_used_bytes": tcm_used,
        "tcm_text_free_bytes": tcm_free,
        "main_itcm_bytes": sum(main_itcm.values()),
        "main_itcm_objects": main_itcm,
        "main_sram_text_bytes": sum(main_sram_text.values()),
        "main_sram_text_objects": main_sram_text,
        "main_sram_rodata_bytes": sum(main_sram_rodata.values()),
        "main_sram_rodata_objects": main_sram_rodata,
        "forbidden_symbol_hits": forbidden_hits,
    }


def verify_packages(upgrade_path: pathlib.Path, full_path: pathlib.Path) -> dict[str, Any]:
    node_script = """
import assert from "node:assert/strict";
import {readFileSync} from "node:fs";
import {parseFirmware} from "./web/flash.mjs";
const [upgradePath, fullPath] = process.argv.slice(1);
const out = {};
for (const [label, file, kind, count] of [
  ["upgrade", upgradePath, "upgrade", 1],
  ["full", fullPath, "full", 6],
]) {
  const raw = readFileSync(file);
  const parsed = parseFirmware(raw.buffer.slice(raw.byteOffset, raw.byteOffset + raw.byteLength));
  assert.equal(parsed.kind, kind);
  assert.equal(parsed.images.length, count);
  out[label] = { kind: parsed.kind, partitions: parsed.images.length, bytes: raw.length };
}
console.log(JSON.stringify(out));
"""
    proc = subprocess.run(
        ["node", "--input-type=module", "-e", node_script, str(upgrade_path), str(full_path)],
        cwd=str(_REPO_ROOT),
        capture_output=True,
        text=True,
        check=True,
    )
    parsed = json.loads(proc.stdout.strip())
    parsed["upgrade"]["sha256"] = hashlib.sha256(upgrade_path.read_bytes()).hexdigest()
    parsed["full"]["sha256"] = hashlib.sha256(full_path.read_bytes()).hexdigest()
    return parsed


def check_budget(metrics: dict[str, Any]) -> list[str]:
    errors = []
    if metrics["tcm_text_free_bytes"] < _MIN_TCM_FREE:
        errors.append(f"TCM free space below {_MIN_TCM_FREE} B")
    if metrics["main_itcm_bytes"] > _MAX_MAIN_ITCM:
        errors.append(f"Main ITCM exceeds {_MAX_MAIN_ITCM} B")
    if not metrics["main_itcm_objects"].get("SW_DP.c.obj"):
        errors.append("Missing SW_DP.c.obj in ITCM")
    if metrics["forbidden_symbol_hits"]:
        errors.append(f"Forbidden symbols present: {metrics['forbidden_symbol_hits']}")
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--map", type=pathlib.Path, default=_DEFAULT_MAP)
    parser.add_argument("--upgrade", type=pathlib.Path, default=_DEFAULT_UPGRADE)
    parser.add_argument("--full", type=pathlib.Path, default=_DEFAULT_FULL)
    parser.add_argument("--forbid-symbol", action="append", default=[])
    args = parser.parse_args(argv)

    result = {
        "map": parse_map(args.map, args.forbid_symbol),
        "packages": verify_packages(args.upgrade, args.full),
    }
    print(json.dumps(result, indent=2, sort_keys=True))
    errors = check_budget(result["map"])
    for error in errors:
        print(error, file=sys.stderr)
    return int(bool(errors))


if __name__ == "__main__":
    raise SystemExit(main())
