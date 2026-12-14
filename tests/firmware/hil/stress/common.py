# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Shared helpers, target ELF layout auto-discovery, and SWD/AT utilities for HIL stress tests."""

from __future__ import annotations

import dataclasses
import hashlib
import math
import pathlib
import shutil
import socket
import struct
import time
from typing import Any, Optional, Sequence

from near_dap.backends import SerialDapBackend
from near_dap.constants import (
    BIN_CMD_EXIT_BIN,
    BIN_CMD_SET_INTV,
    BIN_STATUS_OK,
    BIN_STREAM_MAX_PAYLOAD,
)
from near_dap.elf_symbols import (
    FLASH_START,
    PT_LOAD,
    SHT_SYMTAB,
    TargetProfile,
    parse_elf32,
    resolve_target_profile,
)
from near_dap.protocol import encode_bin_frame, parse_bin_status, pop_bin_frame
from near_dap.serial_win32 import Win32SerialPort

RESET_SEQ = b"\xff" * 7 + b"\x00"
SELECT_SWD = b"\xff" * 7 + b"\x9e\xe7" + RESET_SEQ
CAPTURE_DPIDR = bytes.fromhex("1d 03 08 a5 a6 08 00")
DPIDR_READ = b"\x05\x00\x01\x02"

DEFAULT_MPU_FORBIDDEN_ADDR = 0x60000000
DEFAULT_CPUID_ADDR = 0xE000ED00
DEFAULT_FLASH_DUMP_LEN = 0x20000


class Suite:
    """Collect pass/fail records and structured metrics across stress phases."""

    def __init__(self, phase_label: str = "") -> None:
        self.phase_label = phase_label
        self.results: list[dict[str, Any]] = []

    def record(
        self,
        name: str,
        passed: bool,
        detail: str = "",
        metrics: Optional[dict[str, Any]] = None,
        *,
        phase: Optional[str] = None,
    ) -> None:
        entry: dict[str, Any] = {
            "name": name,
            "passed": bool(passed),
            "detail": detail,
        }
        tag_phase = phase if phase is not None else self.phase_label
        if tag_phase:
            entry["phase"] = tag_phase
        if metrics is not None:
            entry["metrics"] = metrics
        self.results.append(entry)
        tag = "PASS" if passed else "FAIL"
        prefix = f"[{tag_phase}] " if tag_phase else ""
        print(f"[{tag}] {prefix}{name}: {detail}", flush=True)

    @property
    def passed_count(self) -> int:
        return sum(1 for r in self.results if r["passed"])

    @property
    def total_count(self) -> int:
        return len(self.results)

    @property
    def all_passed(self) -> bool:
        return self.total_count > 0 and self.passed_count == self.total_count

    def to_dict(self, metadata: Optional[dict[str, Any]] = None) -> dict[str, Any]:
        payload: dict[str, Any] = {
            "passed": self.passed_count,
            "total": self.total_count,
            "all_passed": self.all_passed,
            "results": self.results,
        }
        if metadata:
            payload["metadata"] = metadata
        return payload

    def to_markdown(self, title: str, metadata: Optional[dict[str, Any]] = None) -> str:
        lines = [f"# {title}", ""]
        if metadata:
            for key, val in metadata.items():
                lines.append(f"- **{key}**: `{val}`")
            lines.append("")
        lines.append(f"**Summary**: `{self.passed_count}/{self.total_count}` passed")
        lines.append("")
        lines.append("| # | Phase | Test | Result | Detail |")
        lines.append("| :-: | :--- | :--- | :---: | :--- |")
        for idx, item in enumerate(self.results, 1):
            phase = item.get("phase", "-")
            status = "PASS" if item["passed"] else "FAIL"
            detail = str(item.get("detail", "")).replace("|", "\\|").replace("\n", " ")
            name = str(item["name"]).replace("|", "\\|")
            lines.append(f"| {idx} | {phase} | {name} | **{status}** | `{detail}` |")
        lines.append("")
        return "\n".join(lines)


@dataclasses.dataclass(frozen=True)
class TargetLayout:
    """Resolved target MCU memory layout and optional RTOS/lab symbols for stress tests."""

    elf_path: Optional[pathlib.Path]
    profile: Optional[TargetProfile]
    flash_base: int
    flash_dump_len: int
    tick_addr: int
    tick_name: str
    tick_is_ms: bool
    cont_48_addrs: tuple[int, ...]
    discrete_48_addrs: tuple[int, ...]
    mem_write_addr: int
    inline_write_addr: int
    subwidth_base_addr: int
    periph_read_addr: int
    mpu_forbidden_addr: int
    lab_status_addr: Optional[int] = None
    echo_changes_addr: Optional[int] = None
    has_freertos: bool = False
    has_lab_symbols: bool = False
    gdb_hbreak_symbol: Optional[str] = None
    expected_dpidr: Optional[int] = None


def _read_cstr(blob: bytes, offset: int) -> str:
    if offset < 0 or offset >= len(blob):
        return ""
    end = blob.find(b"\x00", offset)
    if end < 0:
        end = len(blob)
    return blob[offset:end].decode("utf-8", errors="replace")


def list_elf_symbols(elf_path: pathlib.Path) -> dict[str, tuple[int, int, int]]:
    """Return ``{name: (addr, size, sym_type)}`` for all defined symbols (objects and functions) in an ELF32."""
    raw = elf_path.read_bytes()
    if len(raw) < 52 or raw[:4] != b"\x7fELF" or raw[4] != 1 or raw[5] != 1:
        raise ValueError(f"Not a 32-bit little-endian ELF: {elf_path}")
    (
        _e_type,
        _e_machine,
        _e_version,
        _e_entry,
        _e_phoff,
        e_shoff,
        _e_flags,
        _e_ehsize,
        _e_phentsize,
        _e_phnum,
        e_shentsize,
        e_shnum,
        _e_shstrndx,
    ) = struct.unpack_from("<HHIIIIIHHHHHH", raw, 16)
    sections: list[tuple[int, int, int, int]] = []
    if e_shoff and e_shnum and e_shentsize >= 40:
        for idx in range(e_shnum):
            off = e_shoff + idx * e_shentsize
            if off + 40 > len(raw):
                break
            _name, sh_type, _flags, _addr, sh_offset, sh_size, sh_link = struct.unpack_from("<IIIIIII", raw, off)
            sections.append((sh_type, sh_offset, sh_size, sh_link))
    out: dict[str, tuple[int, int, int]] = {}
    for sh_type, sh_offset, sh_size, sh_link in sections:
        if sh_type != SHT_SYMTAB or sh_link >= len(sections):
            continue
        str_off = sections[sh_link][1]
        str_sz = sections[sh_link][2]
        strtab = raw[str_off : str_off + str_sz]
        for i in range(sh_size // 16):
            eoff = sh_offset + i * 16
            if eoff + 16 > len(raw):
                break
            st_name, st_value, st_size, st_info, _st_other, st_shndx = struct.unpack_from("<IIIBBH", raw, eoff)
            if st_shndx == 0:
                continue
            name = _read_cstr(strtab, st_name)
            if not name or name.startswith("$"):
                continue
            out[name] = (st_value, st_size, st_info & 0x0F)
    return out


def build_elf_flash_image(
    elf_path: pathlib.Path,
    *,
    flash_base: int = FLASH_START,
    image_size: Optional[int] = None,
) -> tuple[bytes, list[tuple[int, int]]]:
    """Build an erased (0xFF-filled) Flash reference image directly from ELF32 PT_LOAD segments."""
    raw = elf_path.read_bytes()
    if len(raw) < 52 or raw[:4] != b"\x7fELF" or raw[4] != 1 or raw[5] != 1:
        raise ValueError(f"Not a 32-bit little-endian ELF: {elf_path}")
    e_phoff, _e_shoff, _e_flags, _ehsz, e_phentsize, e_phnum = struct.unpack_from("<IIIHHH", raw, 28)
    segs: list[tuple[int, bytes]] = []
    max_end = flash_base
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 32 > len(raw):
            break
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, _p_memsz, _p_flags, _p_align = struct.unpack_from(
            "<IIIIIIII", raw, off
        )
        load_addr = p_paddr if p_paddr else p_vaddr
        if p_type == PT_LOAD and p_filesz > 0 and flash_base <= load_addr < flash_base + 0x01000000:
            segs.append((load_addr, raw[p_offset : p_offset + p_filesz]))
            max_end = max(max_end, load_addr + p_filesz)
    if not segs:
        raise ValueError(f"No PT_LOAD Flash segments found in {elf_path}")
    span = max_end - flash_base
    total_len = image_size if image_size is not None else max(DEFAULT_FLASH_DUMP_LEN, ((span + 0xFFFF) & ~0xFFFF))
    img = bytearray(b"\xff" * total_len)
    ranges: list[tuple[int, int]] = []
    for addr, payload in sorted(segs, key=lambda item: item[0]):
        rel = addr - flash_base
        end = min(total_len, rel + len(payload))
        if rel < total_len:
            img[rel:end] = payload[: end - rel]
            ranges.append((addr, len(payload)))
    return bytes(img), ranges


def resolve_target_layout(
    elf_path: Optional[str | pathlib.Path] = None,
    *,
    expected_dpidr: Optional[int] = None,
    mpu_forbidden_addr: int = DEFAULT_MPU_FORBIDDEN_ADDR,
    gdb_hbreak_symbol: Optional[str] = None,
) -> TargetLayout:
    """Resolve target RAM/Flash/symbol layout from an optional ELF32 image with generic Cortex-M fallbacks."""
    if elf_path is None:
        base_ram = 0x24060000
        return TargetLayout(
            elf_path=None,
            profile=None,
            flash_base=FLASH_START,
            flash_dump_len=DEFAULT_FLASH_DUMP_LEN,
            tick_addr=0xE0001004,
            tick_name="DWT->CYCCNT",
            tick_is_ms=False,
            cont_48_addrs=tuple(base_ram + 4 * i for i in range(48)),
            discrete_48_addrs=tuple(base_ram + 0x1000 + 64 * i for i in range(48)),
            mem_write_addr=base_ram + 0x4000,
            inline_write_addr=base_ram + 0x4100,
            subwidth_base_addr=base_ram + 0x4200,
            periph_read_addr=DEFAULT_CPUID_ADDR,
            mpu_forbidden_addr=mpu_forbidden_addr,
            expected_dpidr=expected_dpidr,
            gdb_hbreak_symbol=gdb_hbreak_symbol,
        )

    path = pathlib.Path(elf_path).resolve()
    profile = resolve_target_profile(path)
    all_syms = list_elf_symbols(path)
    _flash_img, flash_base, _elf_sz, _segs, _obj_syms, _ram = parse_elf32(path)

    tick_is_ms = profile.single_var_name in ("uwTick", "g_tick", "xTickCount")
    flash_dump_len = max(DEFAULT_FLASH_DUMP_LEN, ((profile.flash_size + 0xFFFF) & ~0xFFFF))

    # Optional probe-lab symbols (auto-enabled when present in target ELF)
    lab_status = all_syms.get("g_labStatus")
    lab_control = all_syms.get("g_labControl")
    stress_write = all_syms.get("g_stressWrite")
    stress_write_u32 = all_syms.get("g_stressWriteU32")
    stress_echo = all_syms.get("g_stressEcho")
    stress_bytes = all_syms.get("g_stressBytes")

    mem_write_addr = stress_write[0] if (stress_write is not None and stress_write[1] >= 40) else profile.scratch_ram_base
    if stress_write_u32 is not None and stress_write_u32[1] >= 4:
        inline_write_addr = stress_write_u32[0]
    else:
        inline_write_addr = profile.inline_write_addr

    subwidth_base_addr = (
        stress_bytes[0] if (stress_bytes is not None and stress_bytes[1] >= 4) else (mem_write_addr + 0x80)
    )

    # g_stressEcho.changes lives at offset +0x10 in the 20-byte lab echo struct when present
    echo_changes_addr: Optional[int] = None
    if stress_echo is not None and stress_echo[1] >= 20 and (stress_write is not None or stress_write_u32 is not None):
        echo_changes_addr = stress_echo[0] + 0x10

    has_freertos = any(name in all_syms for name in ("pxCurrentTCB", "xTaskGetSchedulerState", "vTaskStartScheduler"))
    has_lab_symbols = (
        lab_status is not None
        and lab_control is not None
        and "AppRtos_OnTim7Elapsed" in all_syms
    )

    chosen_hbreak = gdb_hbreak_symbol
    if chosen_hbreak is None:
        for cand in ("AppRtos_OnTim7Elapsed", "HAL_IncTick", "SysTick_Handler"):
            if cand in all_syms:
                chosen_hbreak = cand
                break

    return TargetLayout(
        elf_path=path,
        profile=profile,
        flash_base=flash_base,
        flash_dump_len=flash_dump_len,
        tick_addr=profile.single_var_addr,
        tick_name=profile.single_var_name,
        tick_is_ms=tick_is_ms,
        cont_48_addrs=profile.cont_48_addrs,
        discrete_48_addrs=profile.scattered_48_addrs,
        mem_write_addr=mem_write_addr,
        inline_write_addr=inline_write_addr,
        subwidth_base_addr=subwidth_base_addr,
        periph_read_addr=DEFAULT_CPUID_ADDR,
        mpu_forbidden_addr=mpu_forbidden_addr,
        lab_status_addr=lab_status[0] if lab_status is not None else None,
        echo_changes_addr=echo_changes_addr,
        has_freertos=has_freertos,
        has_lab_symbols=has_lab_symbols,
        gdb_hbreak_symbol=chosen_hbreak,
        expected_dpidr=expected_dpidr,
    )


def find_gdb(explicit_path: Optional[str] = None) -> Optional[str]:
    if explicit_path:
        p = pathlib.Path(explicit_path)
        if p.is_file():
            return str(p)
        raise FileNotFoundError(f"GDB binary not found at: {explicit_path}")
    for cand in ("arm-none-eabi-gdb", "arm-none-eabi-gdb.exe", "gdb-multiarch"):
        found = shutil.which(cand)
        if found:
            return found
    return None


def free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def percentile_int(sorted_vals: Sequence[int], p: float) -> int:
    if not sorted_vals:
        return 0
    idx = max(0, min(len(sorted_vals) - 1, math.ceil(len(sorted_vals) * p) - 1))
    return int(sorted_vals[idx])


def swd_parity(word: int) -> int:
    return bin(word & 0xFFFFFFFF).count("1") & 1


def swd_connect(b: SerialDapBackend, khz: int, idle_cycles: int = 2) -> None:
    r = b.exchange(b"\x02\x01")
    if r != b"\x02\x01":
        raise RuntimeError(f"DAP_Connect(SWD) failed: {r.hex()}")
    if b.exchange(struct.pack("<BI", 0x11, khz * 1000)) != b"\x11\x00":
        raise RuntimeError(f"DAP_SWJ_Clock({khz}kHz) failed")
    if b.exchange(b"\x13\x00") != b"\x13\x00":
        raise RuntimeError("DAP_SWD_Configure failed")
    if b.exchange(struct.pack("<BBHH", 0x04, idle_cycles, 100, 0)) != b"\x04\x00":
        raise RuntimeError("DAP_TransferConfigure failed")
    if b.exchange(bytes([0x12, len(SELECT_SWD) * 8]) + SELECT_SWD) != b"\x12\x00":
        raise RuntimeError("DAP_SWJ_Sequence(SELECT_SWD) failed")


def swd_line_reset(b: SerialDapBackend) -> None:
    b.exchange(bytes([0x12, len(RESET_SEQ) * 8]) + RESET_SEQ)


def swd_disconnect(b: SerialDapBackend) -> None:
    b.exchange(b"\x03")


def swd_read_dpidr(b: SerialDapBackend) -> int:
    rsp = b.exchange(DPIDR_READ)
    if len(rsp) != 7 or rsp[:3] != b"\x05\x01\x01":
        raise RuntimeError(f"DPIDR read failed: {rsp.hex()}")
    val = int.from_bytes(rsp[3:], "little")
    if val in (0, 0xFFFFFFFF):
        raise RuntimeError(f"Invalid DPIDR value: 0x{val:08X}")
    return val


def detect_expected_dpidr(b: SerialDapBackend, configured: Optional[int], khz: int = 2000) -> int:
    if configured is not None:
        return configured
    swd_connect(b, khz)
    try:
        return swd_read_dpidr(b)
    finally:
        swd_disconnect(b)


def mem_ap_init(b: SerialDapBackend, expected_dpidr: Optional[int] = None) -> int:
    dpidr = swd_read_dpidr(b)
    if expected_dpidr is not None and dpidr != expected_dpidr:
        raise RuntimeError(f"DPIDR mismatch: got 0x{dpidr:08X}, expected 0x{expected_dpidr:08X}")
    if b.exchange(struct.pack("<BBI", 0x08, 0, 0x1E)) != b"\x08\x00":
        raise RuntimeError("DAP_WriteABORT failed")
    r = b.exchange(bytes([0x05, 0, 2, 0x04]) + struct.pack("<I", 0x50000000) + bytes([0x06]))
    if len(r) != 7 or r[2] != 1:
        raise RuntimeError(f"CTRL/STAT powerup failed: {r.hex()}")
    for _ in range(20):
        st_r = b.exchange(bytes([0x05, 0, 1, 0x06]))
        if len(st_r) == 7 and st_r[2] == 1:
            if (int.from_bytes(st_r[3:], "little") & 0xA0000000) == 0xA0000000:
                break
        time.sleep(0.005)
    r_idr = b.exchange(bytes([0x05, 0, 2, 0x08]) + struct.pack("<I", 0x000000F0) + bytes([0x0F]))
    if len(r_idr) != 7 or r_idr[2] != 1:
        raise RuntimeError(f"AP IDR read failed: {r_idr.hex()}")
    ap_idr = int.from_bytes(r_idr[3:], "little")
    r_sel = b.exchange(bytes([0x05, 0, 1, 0x08]) + struct.pack("<I", 0x00000000))
    if len(r_sel) < 3 or r_sel[2] != 1:
        raise RuntimeError(f"SELECT bank 0 failed: {r_sel.hex()}")
    return ap_idr


def mem_read_words(b: SerialDapBackend, addr: int, count: int) -> list[int]:
    """Read 32-bit words via MEM-AP DAP_TransferBlock while respecting 1 KiB TAR boundaries."""
    out: list[int] = []
    cur = addr
    rem = count
    r_csw = b.exchange(bytes([0x05, 0, 1, 0x01]) + struct.pack("<I", 0x23000012))
    if len(r_csw) < 3 or r_csw[2] != 1:
        raise RuntimeError(f"CSW write failed: {r_csw.hex()}")
    while rem > 0:
        words_to_1k = (0x400 - (cur & 0x3FF)) // 4
        chunk = min(rem, 255, max(1, words_to_1k))
        r_tar = b.exchange(bytes([0x05, 0, 1, 0x05]) + struct.pack("<I", cur))
        if len(r_tar) < 3 or r_tar[2] != 1:
            raise RuntimeError(f"TAR write @ {cur:#x} failed: {r_tar.hex()}")
        rsp = b.exchange(struct.pack("<BBHB", 0x06, 0, chunk, 0x0F))
        if len(rsp) != 4 + 4 * chunk or rsp[0] != 0x06 or rsp[3] != 1:
            raise RuntimeError(f"TransferBlock read @ {cur:#x} ({chunk}W) failed: {rsp[:16].hex()}")
        got = struct.unpack_from("<H", rsp, 1)[0]
        if got != chunk:
            raise RuntimeError(f"Short read @ {cur:#x}: {got}/{chunk}")
        out.extend(v for (v,) in struct.iter_unpack("<I", rsp[4:]))
        cur += chunk * 4
        rem -= chunk
    return out


def mem_write_words_block(b: SerialDapBackend, addr: int, words: Sequence[int]) -> None:
    """Write 32-bit words via DAP_TransferBlock, splitting cleanly at 1 KiB TAR boundaries."""
    r_csw = b.exchange(bytes([0x05, 0, 1, 0x01]) + struct.pack("<I", 0x23000012))
    if len(r_csw) < 3 or r_csw[2] != 1:
        raise RuntimeError(f"CSW write failed: {r_csw.hex()}")
    cur = addr
    idx = 0
    while idx < len(words):
        words_to_1k = (0x400 - (cur & 0x3FF)) // 4
        chunk = min(len(words) - idx, 254, max(1, words_to_1k))
        r_tar = b.exchange(bytes([0x05, 0, 1, 0x05]) + struct.pack("<I", cur))
        if len(r_tar) < 3 or r_tar[2] != 1:
            raise RuntimeError(f"TAR write @ {cur:#x} failed: {r_tar.hex()}")
        seg = words[idx : idx + chunk]
        req = struct.pack("<BBHB", 0x06, 0, chunk, 0x0D) + struct.pack(f"<{chunk}I", *seg)
        rsp = b.exchange(req)
        if len(rsp) != 4 or rsp[0] != 0x06 or rsp[3] != 1 or struct.unpack_from("<H", rsp, 1)[0] != chunk:
            raise RuntimeError(f"TransferBlock write @ {cur:#x} failed: {rsp.hex()}")
        cur += chunk * 4
        idx += chunk


def mem_write_words_single(b: SerialDapBackend, addr: int, words: Sequence[int]) -> None:
    """Write 32-bit words via single DAP_Transfer, splitting cleanly at 1 KiB TAR boundaries."""
    cur = addr
    idx = 0
    while idx < len(words):
        words_to_1k = (0x400 - (cur & 0x3FF)) // 4
        chunk = min(len(words) - idx, 64, max(1, words_to_1k))
        seg = words[idx : idx + chunk]
        parts = [
            bytes([0x05, 0, 2 + chunk, 0x01]),
            struct.pack("<I", 0x23000012),
            bytes([0x05]),
            struct.pack("<I", cur),
        ]
        for w in seg:
            parts.append(bytes([0x0D]) + struct.pack("<I", w))
        rsp = b.exchange(b"".join(parts))
        if len(rsp) < 3 or rsp[0] != 0x05 or rsp[1] != 2 + chunk or rsp[2] != 1:
            raise RuntimeError(f"DAP_Transfer write @ {cur:#x} failed: {rsp.hex()}")
        cur += chunk * 4
        idx += chunk


def set_sle_interval(b: SerialDapBackend, slots: int) -> dict[str, Any]:
    res = b._bin_command_active(BIN_CMD_SET_INTV, struct.pack("<H", slots), timeout_s=3.0)
    if not res or res[0] != BIN_STATUS_OK:
        raise RuntimeError(f"SET_INTV(0x{slots:02X}) failed: {res}")
    return parse_bin_status(res[1])


def at_drain(sp: Win32SerialPort, wait_s: float = 0.05) -> str:
    end = time.monotonic() + wait_s
    chunks = []
    while time.monotonic() < end:
        d = sp.read_some(4096)
        if d:
            chunks.append(d)
        else:
            time.sleep(0.005)
    return b"".join(chunks).decode("latin1", "replace")


def at_cmd(sp: Win32SerialPort, cmd: str, timeout_s: float = 2.0) -> list[str]:
    at_drain(sp, 0.02)
    sp.write((cmd + "\r\n").encode("ascii"))
    lines: list[str] = []
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        line = sp.readline(min(0.15, max(0.01, deadline - time.monotonic())))
        if line is None:
            continue
        s = line.strip()
        if not s:
            continue
        lines.append(s)
        if s in ("OK", "ERROR"):
            break
    return lines


def at_wait_prefix(sp: Win32SerialPort, prefix: str, timeout_s: float = 2.0) -> Optional[str]:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        line = sp.readline(min(0.1, max(0.01, deadline - time.monotonic())))
        if line is None:
            continue
        s = line.strip()
        if s.startswith(prefix):
            return s
    return None


def ensure_at_mode(sp: Win32SerialPort) -> bool:
    sp.set_baudrate(115200)
    sp.flush_input()
    for _ in range(6):
        lines = at_cmd(sp, "AT+E5VER?", timeout_s=0.6)
        if any(ln.startswith("+E5VER:") for ln in lines) and "OK" in lines:
            return True
        time.sleep(0.35)
    return False


def bin_recv_one(
    sp: Win32SerialPort,
    buf: bytearray,
    *,
    expect_type: Optional[int] = None,
    expect_seq: Optional[int] = None,
    timeout_s: float = 1.5,
) -> Optional[tuple[int, int, int, bytes]]:
    deadline = time.monotonic() + timeout_s
    last_data = time.monotonic()
    while time.monotonic() < deadline:
        chunk = sp.read_some(16384)
        if chunk:
            buf.extend(chunk)
            last_data = time.monotonic()
        expired = (not chunk) and bool(buf) and (time.monotonic() - last_data >= 0.040)
        while True:
            parsed = pop_bin_frame(buf, max_payload=BIN_STREAM_MAX_PAYLOAD, expired=expired)
            if parsed is None:
                break
            r_type, _r_status, r_seq, _r_payload = parsed
            if (expect_type is None or r_type == expect_type) and (expect_seq is None or r_seq == expect_seq):
                return parsed
        if not chunk:
            time.sleep(0.002)
    return None


def bin_txrx(
    sp: Win32SerialPort,
    buf: bytearray,
    msg_type: int,
    seq: int,
    payload: bytes = b"",
    *,
    flags: int = 0,
    timeout_s: float = 1.5,
) -> Optional[tuple[int, int, int, bytes]]:
    frame = encode_bin_frame(msg_type, seq, payload, flags=flags)
    sp.write(frame)
    return bin_recv_one(sp, buf, expect_type=msg_type, expect_seq=seq, timeout_s=timeout_s)


def enter_binary(sp: Win32SerialPort, baud: int) -> tuple[bool, bytearray]:
    lines = at_cmd(sp, f"AT+E5BIN={baud}", timeout_s=1.5)
    ok = any(ln.startswith(f"+E5BIN:OK,{baud},") for ln in lines) and "OK" in lines
    if not ok:
        return False, bytearray()
    time.sleep(0.05)
    sp.set_baudrate(baud)
    sp.flush_input()
    time.sleep(0.03)
    return True, bytearray()


def exit_binary(sp: Win32SerialPort, buf: bytearray, seq: int) -> bool:
    rsp = bin_txrx(sp, buf, BIN_CMD_EXIT_BIN, seq, b"", timeout_s=1.5)
    ok = rsp is not None and rsp[1] == BIN_STATUS_OK
    time.sleep(0.08)
    sp.set_baudrate(115200)
    sp.flush_input()
    time.sleep(0.05)
    at_lines = at_cmd(sp, "AT+E5BIN?", timeout_s=1.5)
    return ok and any("+E5BIN:AT,115200," in ln for ln in at_lines)


def sha256_short(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()[:16]
