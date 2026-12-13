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

_ITCM_CAPACITY = 0x4000  # 16 KiB on WS63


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
    tcm_free = (0x150000 - tcm_end) if tcm_end else max(0, _ITCM_CAPACITY - tcm_used)

    forbidden_hits: list[str] = []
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
    if result["map"]["forbidden_symbol_hits"]:
        print(f"Forbidden symbols present: {result['map']['forbidden_symbol_hits']}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
