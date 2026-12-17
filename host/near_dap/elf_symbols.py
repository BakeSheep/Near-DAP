# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Pure-Python ELF32 inspector for Cortex-M benchmark target auto-configuration."""

from __future__ import annotations

import dataclasses
import hashlib
import pathlib
import struct
from typing import Optional, Sequence

ELF_MAGIC = b"\x7fELF"
ELFCLASS32 = 1
ELFDATA2LSB = 1
PT_LOAD = 1
SHT_SYMTAB = 2
SHF_ALLOC = 0x2
STT_NOTYPE = 0
STT_OBJECT = 1

FLASH_START = 0x08000000
FLASH_END = 0x10000000
DTCM_START = 0x20000000
DTCM_END = 0x20020000
AXI_SRAM_START = 0x24000000
AXI_SRAM_END = 0x24080000
D2_SRAM_START = 0x30000000
D2_SRAM_END = 0x30048000
DWT_CYCCNT_ADDR = 0xE0001004


@dataclasses.dataclass(frozen=True)
class ElfSymbol:
    name: str
    addr: int
    size: int
    sym_type: int


@dataclasses.dataclass(frozen=True)
class TargetProfile:
    elf_path: str
    elf_name: str
    elf_size: int
    elf_sha256: str
    flash_base: int
    flash_size: int
    flash_sha256: str
    flash_segments: tuple[tuple[int, int], ...]
    single_var_name: str
    single_var_addr: int
    cont_48_name: str
    cont_48_addrs: tuple[int, ...]
    scattered_48_addrs: tuple[int, ...]
    scattered_symbol_count: int
    scratch_ram_base: int
    scratch_ram_size: int
    inline_write_addr: int

    def to_metadata(self) -> dict:
        return {
            "elf_name": self.elf_name,
            "elf_size": self.elf_size,
            "elf_sha256": self.elf_sha256,
            "flash_base": f"0x{self.flash_base:08X}",
            "flash_size": self.flash_size,
            "flash_sha256": self.flash_sha256,
            "flash_segments": [
                {"addr": f"0x{addr:08X}", "size": size} for addr, size in self.flash_segments
            ],
            "single_var": {"name": self.single_var_name, "addr": f"0x{self.single_var_addr:08X}"},
            "cont_48": {
                "name": self.cont_48_name,
                "base": f"0x{self.cont_48_addrs[0]:08X}",
                "end": f"0x{self.cont_48_addrs[-1]:08X}",
                "count": len(self.cont_48_addrs),
            },
            "scattered_48": {
                "first": f"0x{self.scattered_48_addrs[0]:08X}",
                "last": f"0x{self.scattered_48_addrs[-1]:08X}",
                "count": len(self.scattered_48_addrs),
                "from_elf_symbols": self.scattered_symbol_count,
            },
            "scratch_ram": {
                "base": f"0x{self.scratch_ram_base:08X}",
                "size": self.scratch_ram_size,
            },
            "inline_write_addr": f"0x{self.inline_write_addr:08X}",
        }


def _read_cstr(blob: bytes, offset: int) -> str:
    if offset < 0 or offset >= len(blob):
        return ""
    end = blob.find(b"\x00", offset)
    if end < 0:
        end = len(blob)
    return blob[offset:end].decode("utf-8", errors="replace")


def _is_sram_addr(addr: int) -> bool:
    return (
        DTCM_START <= addr < DTCM_END
        or AXI_SRAM_START <= addr < AXI_SRAM_END
        or D2_SRAM_START <= addr < D2_SRAM_END
    )


def _align_up(val: int, align: int) -> int:
    return (val + align - 1) & ~(align - 1)


def _pick_1k_page_aligned_run(start: int, size: int, count: int = 48) -> Optional[int]:
    """Find a 4-byte aligned base inside [start, start + size) fitting count*4 bytes in one 1 KiB DAP page."""
    need = count * 4
    cur = _align_up(start, 4)
    limit = start + size
    while cur + need <= limit:
        page_end = (cur & ~0x3FF) + 0x400
        if cur + need <= page_end:
            return cur
        cur = page_end
    return None


def parse_elf32(elf_path: str | pathlib.Path) -> tuple[bytes, int, int, tuple[tuple[int, int], ...], list[ElfSymbol], list[tuple[int, int]]]:
    """Parse an ARM ELF32 little-endian file.

    Returns ``(flash_image, flash_base, elf_size, flash_segments, symbols, alloc_ram_ranges)``.
    """
    path = pathlib.Path(elf_path)
    raw = path.read_bytes()
    if len(raw) < 52 or raw[:4] != ELF_MAGIC:
        raise ValueError(f"Not an ELF file: {path}")
    if raw[4] != ELFCLASS32 or raw[5] != ELFDATA2LSB:
        raise ValueError(f"Only 32-bit little-endian ELF is supported: {path}")

    (
        _e_type,
        _e_machine,
        _e_version,
        _e_entry,
        e_phoff,
        e_shoff,
        _e_flags,
        _e_ehsize,
        e_phentsize,
        e_phnum,
        e_shentsize,
        e_shnum,
        _e_shstrndx,
    ) = struct.unpack_from("<HHIIIIIHHHHHH", raw, 16)

    flash_chunks: list[tuple[int, bytes]] = []
    alloc_ram_ranges: list[tuple[int, int]] = []

    if e_phoff and e_phnum and e_phentsize >= 32:
        for idx in range(e_phnum):
            off = e_phoff + idx * e_phentsize
            if off + 32 > len(raw):
                break
            p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, _p_flags, _p_align = struct.unpack_from(
                "<IIIIIIII", raw, off
            )
            if p_type != PT_LOAD:
                continue
            load_addr = p_paddr if p_paddr else p_vaddr
            if p_filesz > 0 and FLASH_START <= load_addr < FLASH_END:
                if p_offset + p_filesz > len(raw):
                    raise ValueError(f"Truncated PT_LOAD segment {idx} in {path}")
                flash_chunks.append((load_addr, raw[p_offset : p_offset + p_filesz]))
            if p_memsz > 0 and _is_sram_addr(p_vaddr):
                alloc_ram_ranges.append((p_vaddr, p_vaddr + p_memsz))

    sections: list[tuple[int, int, int, int, int, int, int]] = []
    if e_shoff and e_shnum and e_shentsize >= 40:
        for idx in range(e_shnum):
            off = e_shoff + idx * e_shentsize
            if off + 40 > len(raw):
                break
            sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, _sh_info, _sh_align, sh_entsize = (
                struct.unpack_from("<IIIIIIIIII", raw, off)
            )
            sections.append((sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link))
            if (sh_flags & SHF_ALLOC) and sh_size > 0 and _is_sram_addr(sh_addr):
                alloc_ram_ranges.append((sh_addr, sh_addr + sh_size))
            _ = sh_entsize

    symbols: list[ElfSymbol] = []
    for _sh_name, sh_type, _sh_flags, _sh_addr, sh_offset, sh_size, sh_link in sections:
        if sh_type != SHT_SYMTAB or sh_link >= len(sections):
            continue
        str_off = sections[sh_link][4]
        str_sz = sections[sh_link][5]
        strtab = raw[str_off : str_off + str_sz]
        count = sh_size // 16
        for i in range(count):
            entry_off = sh_offset + i * 16
            if entry_off + 16 > len(raw):
                break
            st_name, st_value, st_size, st_info, _st_other, st_shndx = struct.unpack_from("<IIIBBH", raw, entry_off)
            if st_shndx == 0:
                continue
            sym_type = st_info & 0x0F
            if sym_type not in (STT_OBJECT, STT_NOTYPE):
                continue
            name = _read_cstr(strtab, st_name)
            if not name or name.startswith("$"):
                continue
            symbols.append(ElfSymbol(name=name, addr=st_value, size=st_size, sym_type=sym_type))

    flash_chunks.sort(key=lambda item: item[0])
    if flash_chunks:
        flash_base = flash_chunks[0][0]
        flash_end = max(addr + len(data) for addr, data in flash_chunks)
        image = bytearray(b"\xff" * (flash_end - flash_base))
        flash_segments = tuple((addr, len(data)) for addr, data in flash_chunks)
        for addr, data in flash_chunks:
            rel = addr - flash_base
            image[rel : rel + len(data)] = data
        flash_image = bytes(image)
    else:
        flash_base = FLASH_START
        flash_image = b""
        flash_segments = ()

    return flash_image, flash_base, len(raw), flash_segments, symbols, alloc_ram_ranges


def _allocate_scratch_ram(
    alloc_ram_ranges: Sequence[tuple[int, int]],
    scratch_size: int = 65536,
) -> tuple[int, int]:
    """Allocate a safe (scratch_base, inline_write_addr) pair in unused AXI SRAM or D2 SRAM."""
    candidates = [
        (AXI_SRAM_START, AXI_SRAM_END),
        (D2_SRAM_START, D2_SRAM_END),
    ]
    for region_start, region_end in candidates:
        used_end = region_start
        for rng_start, rng_end in alloc_ram_ranges:
            if rng_end > region_start and rng_start < region_end:
                used_end = max(used_end, min(rng_end, region_end))
        # Leave 4 KiB safety margin above highest allocated section and reserve top 4 KiB for inline_write_addr.
        safe_low = _align_up(used_end + 4096, 1024)
        inline_addr = region_end - 16
        scratch_limit = (region_end - 4096) & ~0x3FF
        if scratch_limit - safe_low >= scratch_size:
            scratch_base = (scratch_limit - scratch_size) & ~0x3FF
            return scratch_base, inline_addr
    # Fallback: upper AXI SRAM when ELF does not declare SRAM sections
    return 0x24060000, 0x2407FFF0


def validate_scratch_ram(profile: TargetProfile, *sizes: int) -> None:
    """Reject unaligned, non-RAM or ELF-occupied scratch ranges before any write."""
    if not sizes or any(n <= 0 or n % 4 or n > profile.scratch_ram_size for n in sizes):
        raise ValueError("Invalid SRAM test size or alignment")
    validate_ram_write(profile, profile.scratch_ram_base, max(sizes))


def validate_ram_write(profile: TargetProfile, start: int, size: int) -> None:
    if start % 4 or size <= 0 or size % 4:
        raise ValueError("Invalid SRAM write size or alignment")
    end = start + size
    banks = ((DTCM_START, DTCM_END), (AXI_SRAM_START, AXI_SRAM_END), (D2_SRAM_START, D2_SRAM_END))
    if not any(lo <= start < end <= hi for lo, hi in banks):
        raise ValueError("Scratch range is outside target SRAM")
    *_, allocated = parse_elf32(profile.elf_path)
    if any(start < hi and end > lo for lo, hi in allocated):
        raise ValueError("Scratch range overlaps allocated ELF memory")


def resolve_target_profile(
    elf_path: str | pathlib.Path,
    *,
    single_var_addr: Optional[int] = None,
    cont_base_addr: Optional[int] = None,
    scratch_ram_base: Optional[int] = None,
    inline_write_addr: Optional[int] = None,
    scratch_ram_size: int = 65536,
) -> TargetProfile:
    """Inspect an ELF32 firmware image and build a complete benchmark TargetProfile."""
    path = pathlib.Path(elf_path).resolve()
    raw_elf = path.read_bytes()
    elf_sha256 = hashlib.sha256(raw_elf).hexdigest().upper()
    flash_image, flash_base, elf_size, flash_segments, symbols, alloc_ram_ranges = parse_elf32(path)
    flash_sha256 = hashlib.sha256(flash_image).hexdigest().upper() if flash_image else ""

    auto_scratch, auto_inline = _allocate_scratch_ram(alloc_ram_ranges, scratch_size=scratch_ram_size)
    chosen_scratch = scratch_ram_base if scratch_ram_base is not None else auto_scratch
    chosen_inline = inline_write_addr if inline_write_addr is not None else auto_inline

    sram_symbols = [
        sym for sym in symbols if _is_sram_addr(sym.addr) and (sym.addr & 3) == 0 and sym.size >= 4
    ]
    by_name = {sym.name: sym for sym in sram_symbols}

    # 1. Single live 32-bit variable (prefer uwTick)
    if single_var_addr is not None:
        chosen_single_name = f"custom@0x{single_var_addr:08X}"
        chosen_single_addr = single_var_addr
    else:
        chosen_single_name = "DWT->CYCCNT"
        chosen_single_addr = DWT_CYCCNT_ADDR
        for candidate_name in ("uwTick", "g_tick", "xTickCount"):
            sym = by_name.get(candidate_name)
            if sym is not None:
                chosen_single_name = sym.name
                chosen_single_addr = sym.addr
                break

    # 2. 48 continuous u32 addresses inside a single 1 KiB DAP page
    if cont_base_addr is not None:
        chosen_cont_name = f"custom@0x{cont_base_addr:08X}"
        chosen_cont_base = cont_base_addr
    else:
        chosen_cont_name = "scratch_cont_48"
        chosen_cont_base = chosen_scratch
        preferred = by_name.get("g_stressFrames")
        if preferred is not None and preferred.size >= 192:
            aligned = _pick_1k_page_aligned_run(preferred.addr, preferred.size, 48)
            if aligned is not None:
                chosen_cont_name = preferred.name
                chosen_cont_base = aligned
        if chosen_cont_name == "scratch_cont_48":
            big_objs = sorted(
                (sym for sym in sram_symbols if sym.sym_type == STT_OBJECT and sym.size >= 192),
                key=lambda s: (-s.size, s.addr),
            )
            for sym in big_objs:
                aligned = _pick_1k_page_aligned_run(sym.addr, sym.size, 48)
                if aligned is not None:
                    chosen_cont_name = sym.name
                    chosen_cont_base = aligned
                    break
    cont_48 = tuple(chosen_cont_base + 4 * i for i in range(48))

    # 3. 48 scattered u32 addresses spaced > 32 bytes apart across DTCM / AXI SRAM
    scattered: list[int] = []
    seen_addrs: set[int] = set()
    ordered_syms = sorted(
        (sym for sym in sram_symbols if sym.addr != chosen_inline),
        key=lambda s: (s.addr, s.name),
    )
    for sym in ordered_syms:
        if sym.addr in seen_addrs:
            continue
        if scattered and sym.addr - scattered[-1] < 36:
            continue
        scattered.append(sym.addr)
        seen_addrs.add(sym.addr)
        if len(scattered) >= 48:
            break
    from_elf_count = len(scattered)
    pad_addr = chosen_scratch + 4096
    while len(scattered) < 48:
        if pad_addr not in seen_addrs and pad_addr != chosen_inline:
            if all(abs(pad_addr - existing) >= 36 for existing in scattered):
                scattered.append(pad_addr)
                seen_addrs.add(pad_addr)
        pad_addr += 64

    return TargetProfile(
        elf_path=str(path),
        elf_name=path.name,
        elf_size=elf_size,
        elf_sha256=elf_sha256,
        flash_base=flash_base,
        flash_size=len(flash_image),
        flash_sha256=flash_sha256,
        flash_segments=flash_segments,
        single_var_name=chosen_single_name,
        single_var_addr=chosen_single_addr,
        cont_48_name=chosen_cont_name,
        cont_48_addrs=cont_48,
        scattered_48_addrs=tuple(scattered),
        scattered_symbol_count=from_elf_count,
        scratch_ram_base=chosen_scratch,
        scratch_ram_size=scratch_ram_size,
        inline_write_addr=chosen_inline,
    )
