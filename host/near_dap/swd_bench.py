# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Unified SWD, memory I/O, autonomous streaming, inline write, reset recovery, and burn-in benchmarks."""

from __future__ import annotations

import hashlib
import math
import struct
import time
from typing import Any, Callable, Optional, Sequence

from .backends import DapBackend, SerialDapBackend, WifiTcpDapBackend
from .benchmark import benchmark as run_basic_dap_bench
from .constants import (
    BIN_STREAM_DEFAULT_BATCH_BYTES,
    BIN_STREAM_MAX_PAYLOAD,
    FW_FEAT_ATOMIC_CMD,
    STREAM_FLAG_AUTO_ATTACH,
    STREAM_FLAG_DELTA_TS,
    STREAM_STATUS_OK,
)
from .elf_symbols import TargetProfile
from .protocol import StreamVar
from .stream_benchmark import measure_baseline_polling, run_stream_case

# Cortex-M debug & reset registers
DHCSR_ADDR = 0xE000EDF0
DHCSR_DBGKEY_HALT = 0xA05F0003
DHCSR_DBGKEY_RUN = 0xA05F0001
DHCSR_S_HALT = 1 << 17

AIRCR_ADDR = 0xE000ED0C
AIRCR_VECTKEY_SYSRESETREQ = 0x05FA0004
CPUID_ADDR = 0xE000ED00

# ADIv5 MEM-AP constants (Cortex-M / STM32H7 SW-DP v2 safe)
DEFAULT_SWD_IDLE_CYCLES = 2
CSW_DEFAULT_32_OFF = 0x23000002
CSW_DEFAULT_32_SINGLE = 0x23000012

# CMSIS-DAP transfer request codes
DP_IDCODE_RD = 0x02
DP_CTRL_STAT_WR = 0x04
DP_CTRL_STAT_RD = 0x06
DP_SELECT_WR = 0x08
AP_CSW_WR = 0x01
AP_CSW_RD = 0x03
AP_TAR_WR = 0x05
AP_DRW_WR = 0x0D
AP_DRW_RD = 0x0F


def percentile(sorted_values: Sequence[float], pct: float) -> float:
    if not sorted_values:
        return 0.0
    idx = max(0, min(len(sorted_values) - 1, math.ceil(len(sorted_values) * pct) - 1))
    return float(sorted_values[idx])


def _prng_words(count: int, seed: int = 0x5A3C9617) -> list[int]:
    """Deterministic xorshift32 word stream for repeatable SRAM R/W verification."""
    x = seed & 0xFFFFFFFF
    out: list[int] = []
    for _ in range(count):
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= (x >> 17) & 0xFFFFFFFF
        x ^= (x << 5) & 0xFFFFFFFF
        out.append(x)
    return out


class SwdHelper:
    """High-level Cortex-M SWD helper built on top of any Near-DAP DapBackend."""

    def __init__(self, backend: DapBackend, *, memory_ap: int = 0, idle_cycles: int = DEFAULT_SWD_IDLE_CYCLES) -> None:
        self.backend = backend
        self.memory_ap = memory_ap & 0xFF
        self.idle_cycles = idle_cycles & 0xFF
        self.dpidr = 0
        self.connected = False
        self._csw_single = CSW_DEFAULT_32_SINGLE
        self._csw_off = CSW_DEFAULT_32_OFF
        self._atomic_memory = False

    def _expect_ok(self, req: bytes, expected_prefix: bytes, label: str) -> bytes:
        rsp = self.backend.exchange(req)
        if not rsp.startswith(expected_prefix):
            raise RuntimeError(f"{label} failed: got {rsp[:16].hex(' ')}")
        return rsp

    def connect(self, swd_khz: int = 8000) -> int:
        self._atomic_memory = False
        if (isinstance(self.backend, SerialDapBackend) and self.backend.wireless
                and self.backend.binary_mode and self.backend.packet_size >= 1024
                and ((self.backend.last_status or {}).get("features") or 0) & FW_FEAT_ATOMIC_CMD):
            # The radio peer may be older than the USB host. Check its DAP
            # capabilities before sending any writes; never replay failed writes.
            caps = self.backend.exchange(b"\x00\xf0")
            self._atomic_memory = len(caps) >= 3 and caps[0] == 0 and caps[1] >= 1 and bool(caps[2] & 0x10)
        self._expect_ok(bytes((0x02, 0x01)), b"\x02\x01", "DAP_Connect(SWD)")
        self._expect_ok(struct.pack("<BI", 0x11, int(swd_khz) * 1000), b"\x11\x00", "DAP_SWJ_Clock")
        self._expect_ok(bytes((0x13, 0x00)), b"\x13\x00", "DAP_SWD_Configure")
        self._expect_ok(
            struct.pack("<BBHH", 0x04, self.idle_cycles, 80, 0),
            b"\x04\x00",
            "DAP_TransferConfigure",
        )
        for seq in (b"\xff" * 7, b"\x9e\xe7", b"\xff" * 7 + b"\x00"):
            self._expect_ok(bytes((0x12, len(seq) * 8)) + seq, b"\x12\x00", "DAP_SWJ_Sequence")

        rsp = self.backend.exchange(bytes((0x05, 0x00, 0x01, DP_IDCODE_RD)))
        if len(rsp) < 7 or rsp[0] != 0x05 or rsp[1] != 1 or rsp[2] != 1:
            raise RuntimeError(f"SWD DPIDR read failed at {swd_khz} kHz: {rsp.hex(' ')}")
        self.dpidr = struct.unpack_from("<I", rsp, 3)[0]
        if self.dpidr in (0, 0xFFFFFFFF):
            raise RuntimeError(f"Invalid SWD DPIDR 0x{self.dpidr:08X}")

        self.backend.exchange(bytes((0x08, 0x00, 0x1E, 0x00, 0x00, 0x00)))
        for _ in range(10):
            pwr = self.backend.exchange(
                bytes((0x05, 0x00, 0x02, DP_CTRL_STAT_WR)) + struct.pack("<I", 0x50000000) + bytes((DP_CTRL_STAT_RD,))
            )
            if len(pwr) >= 7 and pwr[2] == 1:
                ctrl_stat = struct.unpack_from("<I", pwr, 3)[0]
                if (ctrl_stat & 0xA0000000) == 0xA0000000:
                    break
            time.sleep(0.005)

        select_val = (self.memory_ap << 24) & 0xFF000000
        self.backend.exchange(bytes((0x05, 0x00, 0x01, DP_SELECT_WR)) + struct.pack("<I", select_val))
        # Read AP_CSW once to preserve target MasterType/Prot bits when available
        csw_rsp = self.backend.exchange(bytes((0x05, 0x00, 0x01, AP_CSW_RD)))
        if len(csw_rsp) >= 7 and csw_rsp[2] == 1:
            raw_csw = struct.unpack_from("<I", csw_rsp, 3)[0]
            if raw_csw != 0:
                base = raw_csw & ~0x00000037
                self._csw_off = base | 0x00000002
                self._csw_single = base | 0x00000012
        self._expect_ok(
            bytes((0x05, 0x00, 0x01, AP_CSW_WR)) + struct.pack("<I", self._csw_single),
            b"\x05\x01\x01",
            "AP_CSW(Single)",
        )
        self.connected = True
        return self.dpidr

    def disconnect(self) -> None:
        self._atomic_memory = False
        if self.connected:
            try:
                self.backend.exchange(bytes((0x03,)))
            except Exception:
                pass
            self.connected = False

    def read_word(self, addr: int) -> int:
        req = bytes((0x05, 0x00, 0x02, AP_TAR_WR)) + struct.pack("<I", addr & 0xFFFFFFFF) + bytes((AP_DRW_RD,))
        rsp = self.backend.exchange(req)
        if len(rsp) < 7 or rsp[0] != 0x05 or rsp[1] != 2 or rsp[2] != 1:
            raise RuntimeError(f"SWD read_word(0x{addr:08X}) failed: {rsp.hex(' ')}")
        return struct.unpack_from("<I", rsp, 3)[0]

    def write_word(self, addr: int, value: int) -> None:
        req = (
            bytes((0x05, 0x00, 0x02, AP_TAR_WR))
            + struct.pack("<I", addr & 0xFFFFFFFF)
            + bytes((AP_DRW_WR,))
            + struct.pack("<I", value & 0xFFFFFFFF)
        )
        rsp = self.backend.exchange(req)
        if len(rsp) < 3 or rsp[0] != 0x05 or rsp[1] != 2 or rsp[2] != 1:
            raise RuntimeError(f"SWD write_word(0x{addr:08X}) failed: {rsp.hex(' ')}")

    def read_cpuid(self) -> int:
        return self.read_word(CPUID_ADDR)

    def halt_core(self, timeout_s: float = 0.5) -> bool:
        self.write_word(DHCSR_ADDR, DHCSR_DBGKEY_HALT)
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if self.read_word(DHCSR_ADDR) & DHCSR_S_HALT:
                return True
            time.sleep(0.005)
        return False

    def resume_core(self) -> None:
        self.write_word(DHCSR_ADDR, DHCSR_DBGKEY_RUN)

    def soft_reset_run(self) -> None:
        self.write_word(DHCSR_ADDR, DHCSR_DBGKEY_RUN)
        try:
            self.write_word(AIRCR_ADDR, AIRCR_VECTKEY_SYSRESETREQ)
        except Exception:
            # Target may disconnect/ACK-drop mid-reset
            pass

    def hard_reset_pulse(self, low_ms: int = 20) -> None:
        self.backend.exchange(struct.pack("<BBBI", 0x10, 0x00, 0x80, 0))
        time.sleep(max(1, low_ms) / 1000.0)
        self.backend.exchange(struct.pack("<BBBI", 0x10, 0x80, 0x80, 0))

    def _plan_page_chunks(self, base_addr: int, total_words: int, max_words: int) -> list[tuple[int, int]]:
        if base_addr & 3:
            raise ValueError("SWD word transfers require a 4-byte aligned address")
        chunks: list[tuple[int, int]] = []
        addr = base_addr & 0xFFFFFFFF
        rem = total_words
        while rem > 0:
            page_rem_words = (((addr & ~0x3FF) + 0x400) - addr) // 4
            n = min(rem, max_words, page_rem_words)
            chunks.append((addr, n))
            addr = (addr + n * 4) & 0xFFFFFFFF
            rem -= n
        return chunks

    def _atomic_memory_words(self, base_addr: int, total_words: int, words: Optional[Sequence[int]],
                             pipeline: Optional[int]) -> list[int]:
        # Two independent 512-byte transfers per 1 KiB TAR page. Each
        # ExecuteCommands packet sets its own address before TransferBlock.
        read = words is None
        depth = max(1, min(pipeline if pipeline is not None else 6, self.backend.packet_count, 6))
        pending: list[tuple[int, Any]] = []
        result: list[int] = []

        def drain() -> None:
            count, op = pending.pop(0)
            rsp = op.result()
            expected = b"\x7f\x02\x05\x01\x01\x06" + struct.pack("<HB", count, 1)
            if not rsp.startswith(expected) or len(rsp) != 9 + (4 * count if read else 0):
                raise RuntimeError(f"SWD ExecuteCommands TAR/TransferBlock failed: {rsp[:12].hex(' ')}")
            if read:
                result.extend(struct.unpack_from(f"<{count}I", rsp, 9))

        offset = 0
        for addr, count in self._plan_page_chunks(base_addr, total_words, 128):
            if len(pending) >= depth:
                drain()
            req = struct.pack("<6BIBBHB", 0x7F, 2, 0x05, 0, 1, AP_TAR_WR, addr, 0x06, 0, count,
                              AP_DRW_RD if read else AP_DRW_WR)
            if words is not None:
                req += struct.pack(f"<{count}I", *words[offset:offset + count])
            pending.append((count, self.backend.submit_async(req)))
            offset += count
        while pending:
            drain()
        return result

    def write_memory_words(self, base_addr: int, words: Sequence[int], *, pipeline: Optional[int] = None) -> None:
        if self._atomic_memory:
            self._atomic_memory_words(base_addr, len(words), words, pipeline)
            return
        pkt_size = max(64, self.backend.packet_size)
        max_words = max(1, (pkt_size - 5) // 4)
        chunks = self._plan_page_chunks(base_addr, len(words), max_words)
        depth = max(1, min(pipeline if pipeline is not None else self.backend.packet_count, 6))
        inflight: list[tuple[str, int, Any]] = []
        word_offset = 0

        def _drain_one() -> None:
            kind, expected_count, op = inflight.pop(0)
            rsp = op.result()
            if kind == "tar":
                if len(rsp) < 3 or rsp[0] != 0x05 or rsp[2] != 1:
                    raise RuntimeError(f"SWD TAR write failed: {rsp[:12].hex(' ')}")
            else:
                if len(rsp) < 4 or rsp[0] != 0x06 or rsp[3] != 1:
                    raise RuntimeError(f"SWD TransferBlock write failed: {rsp[:12].hex(' ')}")
                got_cnt = struct.unpack_from("<H", rsp, 1)[0]
                if got_cnt != expected_count:
                    raise RuntimeError(f"SWD TransferBlock short write: {got_cnt} != {expected_count}")

        for addr, count in chunks:
            tar_req = bytes((0x05, 0x00, 0x01, AP_TAR_WR)) + struct.pack("<I", addr)
            blk_payload = struct.pack(f"<{count}I", *words[word_offset : word_offset + count])
            blk_req = struct.pack("<BBHB", 0x06, 0, count, AP_DRW_WR) + blk_payload
            word_offset += count
            while len(inflight) + 2 > depth and inflight:
                _drain_one()
            inflight.append(("tar", 1, self.backend.submit_async(tar_req)))
            inflight.append(("blk", count, self.backend.submit_async(blk_req)))

        while inflight:
            _drain_one()

    def read_memory_words(self, base_addr: int, total_words: int, *, pipeline: Optional[int] = None) -> list[int]:
        if self._atomic_memory:
            return self._atomic_memory_words(base_addr, total_words, None, pipeline)
        pkt_size = max(64, self.backend.packet_size)
        max_words = max(1, (pkt_size - 4) // 4)
        chunks = self._plan_page_chunks(base_addr, total_words, max_words)
        depth = max(1, min(pipeline if pipeline is not None else self.backend.packet_count, 6))
        inflight: list[tuple[str, int, Any]] = []
        result: list[int] = []

        def _drain_one() -> None:
            kind, expected_count, op = inflight.pop(0)
            rsp = op.result()
            if kind == "tar":
                if len(rsp) < 3 or rsp[0] != 0x05 or rsp[2] != 1:
                    raise RuntimeError(f"SWD TAR write failed: {rsp[:12].hex(' ')}")
            else:
                if len(rsp) < 4 + expected_count * 4 or rsp[0] != 0x06 or rsp[3] != 1:
                    raise RuntimeError(f"SWD TransferBlock read failed: {rsp[:12].hex(' ')}")
                got_cnt = struct.unpack_from("<H", rsp, 1)[0]
                if got_cnt != expected_count:
                    raise RuntimeError(f"SWD TransferBlock short read: {got_cnt} != {expected_count}")
                result.extend(struct.unpack_from(f"<{expected_count}I", rsp, 4))

        for addr, count in chunks:
            tar_req = bytes((0x05, 0x00, 0x01, AP_TAR_WR)) + struct.pack("<I", addr)
            blk_req = struct.pack("<BBHB", 0x06, 0, count, AP_DRW_RD)
            while len(inflight) + 2 > depth and inflight:
                _drain_one()
            inflight.append(("tar", 1, self.backend.submit_async(tar_req)))
            inflight.append(("blk", count, self.backend.submit_async(blk_req)))

        while inflight:
            _drain_one()
        return result


def _exchange_batch_backend(backend: DapBackend, request: bytes, count: int) -> list[bytes]:
    ops = [backend.submit_async(request) for _ in range(count)]
    return [op.result() for op in ops]


def run_link_and_clock_bench(
    backend: DapBackend,
    *,
    swd_khz: int = 8000,
    samples: int = 300,
    warmup: int = 20,
    sweep_khz: Sequence[int] = (500, 2000, 4000, 8000, 12000),
    sweep_rounds: int = 20,
) -> dict:
    """Measure window=1 & window=6 CMSIS-DAP RTT/throughput plus multi-clock SWD stability sweep."""

    class _Args:
        def __init__(self, w: int) -> None:
            self.samples = samples
            self.warmup = warmup
            self.swd_khz = swd_khz
            self.window = w
            self.transport_only = False

    w1 = run_basic_dap_bench(backend.exchange, _Args(1))
    w6_depth = max(1, min(6, backend.packet_count))
    w6 = run_basic_dap_bench(
        backend.exchange,
        _Args(w6_depth),
        exchange_batch=lambda req, cnt: _exchange_batch_backend(backend, req, cnt),
    )

    sweep_results: list[dict] = []
    highest_stable_khz = 0
    pkt_words = max(1, (backend.packet_size - 4) // 4)
    for freq_khz in sweep_khz:
        helper = SwdHelper(backend)
        entry: dict = {"swd_khz": freq_khz}
        try:
            dpidr = helper.connect(freq_khz)
            expected_reg = struct.pack("<I", dpidr)
            std_ok = 0
            std_total = sweep_rounds
            for _ in range(std_total):
                rsp = backend.exchange(bytes((0x05, 0x00, 0x01, DP_IDCODE_RD)))
                if len(rsp) >= 7 and rsp[2] == 1 and rsp[3:7] == expected_reg:
                    std_ok += 1

            blk16_ok = 0
            blk16_req = struct.pack("<BBHB", 0x06, 0, 16, DP_IDCODE_RD)
            blk16_exp = struct.pack("<BHB", 0x06, 16, 1) + expected_reg * 16
            for _ in range(sweep_rounds):
                if backend.exchange(blk16_req) == blk16_exp:
                    blk16_ok += 1

            blk128_words = min(128, pkt_words)
            blk128_ok = 0
            blk128_req = struct.pack("<BBHB", 0x06, 0, blk128_words, DP_IDCODE_RD)
            blk128_exp = struct.pack("<BHB", 0x06, blk128_words, 1) + expected_reg * blk128_words
            for _ in range(sweep_rounds):
                if backend.exchange(blk128_req) == blk128_exp:
                    blk128_ok += 1

            full_req = struct.pack("<BBHB", 0x06, 0, pkt_words, DP_IDCODE_RD)
            full_exp = struct.pack("<BHB", 0x06, pkt_words, 1) + expected_reg * pkt_words
            full_ok = 0
            t0 = time.perf_counter_ns()
            for _ in range(sweep_rounds):
                if backend.exchange(full_req) == full_exp:
                    full_ok += 1
            elapsed_s = max(1e-9, (time.perf_counter_ns() - t0) / 1e9)
            full_kib_s = round((full_ok * pkt_words * 4) / elapsed_s / 1024.0, 2)

            passed = (
                std_ok == std_total
                and blk16_ok == sweep_rounds
                and blk128_ok == sweep_rounds
                and full_ok == sweep_rounds
            )
            entry.update(
                {
                    "dpidr": f"0x{dpidr:08X}",
                    "std_pass": f"{std_ok}/{std_total}",
                    "blk16_pass": f"{blk16_ok}/{sweep_rounds}",
                    "blk128_pass": f"{blk128_ok}/{sweep_rounds}",
                    "full_block_words": pkt_words,
                    "full_block_pass": f"{full_ok}/{sweep_rounds}",
                    "full_block_KiB_per_s": full_kib_s,
                    "passed": passed,
                }
            )
            if passed:
                highest_stable_khz = max(highest_stable_khz, freq_khz)
        except Exception as exc:
            entry.update({"passed": False, "error": str(exc)})
        finally:
            helper.disconnect()
        sweep_results.append(entry)

    return {
        "window1": w1,
        "window6": w6,
        "clock_sweep": {
            "highest_stable_khz": highest_stable_khz,
            "tiers": sweep_results,
        },
    }


def run_memory_io_bench(
    backend: DapBackend,
    profile: TargetProfile,
    *,
    swd_khz: int = 8000,
    sram_bytes: int = 65536,
    rw_rounds: int = 16,
    rw_chunk_bytes: int = 16384,
) -> dict:
    """Measure 64 KiB SRAM W/R, 16x16 KiB integrity, and full Flash readback + SHA-256 verification."""
    helper = SwdHelper(backend)
    dpidr = helper.connect(swd_khz)
    cpuid = 0
    try:
        cpuid = helper.read_cpuid()
        halted = helper.halt_core()

        # 1. 64 KiB SRAM Write & Read
        word_count = sram_bytes // 4
        pattern = _prng_words(word_count, seed=0x13579BDF)

        t0 = time.perf_counter_ns()
        helper.write_memory_words(profile.scratch_ram_base, pattern)
        wr_s = max(1e-9, (time.perf_counter_ns() - t0) / 1e9)

        t1 = time.perf_counter_ns()
        readback = helper.read_memory_words(profile.scratch_ram_base, word_count)
        rd_s = max(1e-9, (time.perf_counter_ns() - t1) / 1e9)

        sram_mismatches = sum(1 for a, b in zip(pattern, readback) if a != b)

        # 2. 16 x 16 KiB R/W Integrity
        chunk_words = rw_chunk_bytes // 4
        rw_errors = 0
        t2 = time.perf_counter_ns()
        for r in range(rw_rounds):
            chunk_pat = _prng_words(chunk_words, seed=0x2468ACE1 + r * 0x9E3779B9)
            helper.write_memory_words(profile.scratch_ram_base, chunk_pat)
            chunk_got = helper.read_memory_words(profile.scratch_ram_base, chunk_words)
            rw_errors += sum(1 for a, b in zip(chunk_pat, chunk_got) if a != b)
        rw_s = max(1e-9, (time.perf_counter_ns() - t2) / 1e9)
        rw_total_bytes = rw_rounds * rw_chunk_bytes * 2  # write + read

        # 3. Flash Readback + SHA-256 Restore Verification
        flash_size = profile.flash_size
        flash_res: dict
        if flash_size > 0:
            flash_words = (flash_size + 3) // 4
            t3 = time.perf_counter_ns()
            raw_words = helper.read_memory_words(profile.flash_base, flash_words)
            fl_s = max(1e-9, (time.perf_counter_ns() - t3) / 1e9)
            raw_bytes = struct.pack(f"<{len(raw_words)}I", *raw_words)[:flash_size]
            got_sha256 = hashlib.sha256(raw_bytes).hexdigest().upper()
            flash_res = {
                "base": f"0x{profile.flash_base:08X}",
                "bytes": flash_size,
                "elapsed_s": round(fl_s, 4),
                "KiB_per_s": round(flash_size / fl_s / 1024.0, 2),
                "expected_sha256": profile.flash_sha256,
                "actual_sha256": got_sha256,
                "sha256_match": bool(profile.flash_sha256) and got_sha256 == profile.flash_sha256,
            }
        else:
            flash_res = {"skipped": True, "reason": "ELF contains no Flash PT_LOAD segments"}

        # Reset MCU so firmware resumes cleanly for live sampling
        helper.soft_reset_run()
        time.sleep(0.15)

        return {
            "swd_khz": swd_khz,
            "dpidr": f"0x{dpidr:08X}",
            "cpuid": f"0x{cpuid:08X}",
            "halted_for_sram": halted,
            "sram_write_64k": {
                "addr": f"0x{profile.scratch_ram_base:08X}",
                "bytes": sram_bytes,
                "elapsed_s": round(wr_s, 4),
                "KiB_per_s": round(sram_bytes / wr_s / 1024.0, 2),
                "verify_errors": sram_mismatches,
            },
            "sram_read_64k": {
                "addr": f"0x{profile.scratch_ram_base:08X}",
                "bytes": sram_bytes,
                "elapsed_s": round(rd_s, 4),
                "KiB_per_s": round(sram_bytes / rd_s / 1024.0, 2),
                "verify_errors": sram_mismatches,
            },
            "rw_integrity": {
                "rounds": rw_rounds,
                "chunk_bytes": rw_chunk_bytes,
                "total_rw_bytes": rw_total_bytes,
                "elapsed_s": round(rw_s, 4),
                "combined_KiB_per_s": round(rw_total_bytes / rw_s / 1024.0, 2),
                "word_errors": rw_errors,
            },
            "flash_readback": flash_res,
        }
    finally:
        helper.disconnect()


def build_sampling_plan(mode: str, profile: TargetProfile) -> list[dict]:
    """Build curated 1/4/8/16/48-var continuous & scattered + synthetic streaming matrix for each mode."""
    v1 = [StreamVar(addr=profile.single_var_addr, size=4)]
    v_cont = lambda n: [StreamVar(addr=a, size=4) for a in profile.cont_48_addrs[:n]]  # noqa: E731
    v_scat = lambda n: [StreamVar(addr=a, size=4) for a in profile.scattered_48_addrs[:n]]  # noqa: E731

    if mode == "wifi":
        batch = 1360
        return [
            {"name": "1u32_steady", "vars": v1, "layout": "single", "rate_hz": 25000, "batch": batch},
            {"name": "1u32_peak", "vars": v1, "layout": "single", "rate_hz": 30000, "batch": batch},
            {"name": "4u32_cont", "vars": v_cont(4), "layout": "continuous", "rate_hz": 12500, "batch": batch},
            {"name": "4u32_scat", "vars": v_scat(4), "layout": "scattered", "rate_hz": 7800, "batch": batch},
            {"name": "8u32_cont", "vars": v_cont(8), "layout": "continuous", "rate_hz": 8500, "batch": batch},
            {"name": "8u32_scat", "vars": v_scat(8), "layout": "scattered", "rate_hz": 4200, "batch": batch},
            {"name": "16u32_cont", "vars": v_cont(16), "layout": "continuous", "rate_hz": 4500, "batch": batch},
            {"name": "16u32_scat", "vars": v_scat(16), "layout": "scattered", "rate_hz": 2150, "batch": batch},
            {"name": "48u32_cont", "vars": v_cont(48), "layout": "continuous", "rate_hz": 1400, "batch": batch},
            {"name": "48u32_scat", "vars": v_scat(48), "layout": "scattered", "rate_hz": 700, "batch": batch},
            {
                "name": "synthetic_wifi_tcp_limit",
                "vars": v_cont(32),
                "layout": "synthetic",
                "rate_hz": 10000,
                "batch": batch,
                "synthetic": True,
            },
        ]

    # SLE and Wired share the 2 Mbps UART end-to-end ceiling (~168-172 KiB/s)
    batch = BIN_STREAM_DEFAULT_BATCH_BYTES
    big_batch = BIN_STREAM_MAX_PAYLOAD
    plan = [
        {"name": "1u32_zero_loss", "vars": v1, "layout": "single", "rate_hz": 16000, "batch": batch},
        {"name": "1u32_peak", "vars": v1, "layout": "single", "rate_hz": 32000, "batch": batch},
        {"name": "4u32_cont_steady", "vars": v_cont(4), "layout": "continuous", "rate_hz": 9500, "batch": batch},
        {"name": "4u32_cont_peak", "vars": v_cont(4), "layout": "continuous", "rate_hz": 10800, "batch": batch},
        {"name": "4u32_scat_steady", "vars": v_scat(4), "layout": "scattered", "rate_hz": 9500, "batch": batch},
        {"name": "4u32_scat_peak", "vars": v_scat(4), "layout": "scattered", "rate_hz": 10500, "batch": batch},
        {"name": "8u32_cont", "vars": v_cont(8), "layout": "continuous", "rate_hz": 5300, "batch": batch},
        {"name": "8u32_scat", "vars": v_scat(8), "layout": "scattered", "rate_hz": 5200, "batch": batch},
        {"name": "16u32_cont", "vars": v_cont(16), "layout": "continuous", "rate_hz": 2550, "batch": batch},
        {"name": "16u32_cont_1452B", "vars": v_cont(16), "layout": "continuous", "rate_hz": 2620, "batch": big_batch},
        {"name": "16u32_scat", "vars": v_scat(16), "layout": "scattered", "rate_hz": 2550, "batch": batch},
        {"name": "48u32_cont", "vars": v_cont(48), "layout": "continuous", "rate_hz": 870, "batch": big_batch},
        {"name": "48u32_scat", "vars": v_scat(48), "layout": "scattered", "rate_hz": 870, "batch": big_batch},
    ]
    if mode == "sle":
        plan.append(
            {
                "name": "synthetic_sle_air_limit",
                "vars": v_cont(16),
                "layout": "synthetic_air",
                "rate_hz": 4000,
                "batch": big_batch,
                "synthetic": True,
                "host_sink_only": True,
            }
        )
        plan.append(
            {
                "name": "synthetic_sle_uart_e2e_limit",
                "vars": v_cont(16),
                "layout": "synthetic_e2e",
                "rate_hz": 2650,
                "batch": big_batch,
                "synthetic": True,
            }
        )
    else:
        plan.append(
            {
                "name": "synthetic_wired_uart_limit",
                "vars": v_cont(16),
                "layout": "synthetic_e2e",
                "rate_hz": 2700,
                "batch": big_batch,
                "synthetic": True,
            }
        )
    return plan


def _annotate_stream_case(case: dict, layout: str, baseline_pipe6_hz: float) -> dict:
    e2e = case.get("pc_e2e")
    var_count = int(case.get("var_count", 1))
    tgt = case.get("target", {})
    host_sle = case.get("host_sle", {})
    wired_uart = case.get("wired_uart", {})
    case["layout"] = layout
    if e2e:
        e2e_hz = float(e2e.get("effective_sample_rate_hz", 0.0))
        case["total_points_per_s"] = round(e2e_hz * var_count, 2)
        if var_count == 1 and baseline_pipe6_hz > 0:
            case["speedup_vs_polling_x"] = round(e2e_hz / baseline_pipe6_hz, 2)
        zero_loss = (
            tgt.get("batches_dropped_tx", 0) == 0
            and tgt.get("swd_errors", 0) == 0
            and host_sle.get("sle_rx_seq_gaps", 0) == 0
            and host_sle.get("uart_tx_drops", 0) == 0
            and wired_uart.get("uart_tx_drops", 0) == 0
            and e2e.get("frame_seq_gaps", 0) == 0
            and e2e.get("crc_errors", 0) == 0
            and e2e.get("queue_drops", 0) == 0
        )
        case["zero_loss"] = zero_loss
    else:
        case["zero_loss"] = (
            tgt.get("batches_dropped_tx", 0) == 0
            and host_sle.get("sle_rx_seq_gaps", 0) == 0
        )
    return case


def run_sampling_matrix(
    backend: DapBackend,
    profile: TargetProfile,
    *,
    mode: str,
    swd_khz: int = 8000,
    duration_s: float = 3.5,
    baseline_samples: int = 200,
    progress_cb: Optional[Callable[[str], None]] = None,
) -> dict:
    """Run traditional polling baseline + full 1/4/8/16/48-var autonomous streaming matrix + synthetic ceiling."""
    if progress_cb:
        progress_cb(f"[{mode}] baseline polling (1x {profile.single_var_name})...")
    baseline = measure_baseline_polling(
        backend,
        addr=profile.single_var_addr,
        swd_khz=swd_khz,
        samples=baseline_samples,
    )
    pipe6_hz = max(
        float(baseline.get("pipe6_tar_drw", {}).get("rate_hz", 0.0)),
        float(baseline.get("pipe6_drw_only", {}).get("rate_hz", 0.0)),
    )

    plan = build_sampling_plan(mode, profile)
    cases: list[dict] = []
    for item in plan:
        if progress_cb:
            progress_cb(f"[{mode}] stream {item['name']} ({len(item['vars'])} vars @ {item['rate_hz']} Hz)...")
        is_sink_only = bool(item.get("host_sink_only", False))
        case_dur = min(duration_s, 2.0) if is_sink_only else duration_s
        try:
            res = run_stream_case(
                backend,
                name=item["name"],
                variables=item["vars"],
                sample_rate_hz=item["rate_hz"],
                duration_s=case_dur,
                swd_khz=swd_khz,
                delta_ts=True,
                synthetic=bool(item.get("synthetic", False)),
                host_sink_only=is_sink_only,
                max_batch_bytes=int(item["batch"]),
            )
            cases.append(_annotate_stream_case(res, item["layout"], pipe6_hz))
        except Exception as exc:
            cases.append(
                {
                    "name": item["name"],
                    "layout": item["layout"],
                    "var_count": len(item["vars"]),
                    "requested_rate_hz": item["rate_hz"],
                    "error": str(exc),
                }
            )
    return {
        "swd_khz": swd_khz,
        "duration_s": duration_s,
        "baseline_polling": baseline,
        "cases": cases,
    }


def run_inline_mem_op_bench(
    backend: DapBackend,
    profile: TargetProfile,
    *,
    swd_khz: int = 8000,
    stream_rate_hz: int = 2000,
    iterations: int = 50,
    max_batch_bytes: int = BIN_STREAM_DEFAULT_BATCH_BYTES,
) -> dict:
    """Measure live STREAM_SUBCMD_MEM_OP write + readback latency and stream continuity without stopping."""
    stream_vars = [StreamVar(addr=a, size=4) for a in profile.cont_48_addrs[:4]]
    start_rsp = backend.stream_start(
        stream_vars,
        stream_rate_hz,
        swd_clock_hz=swd_khz * 1000,
        flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
        max_batch_bytes=max_batch_bytes,
    )
    session_id = start_rsp["session_id"]
    write_ms: list[float] = []
    read_ms: list[float] = []
    verify_ok = 0
    errors: list[str] = []
    batches = []

    def _drain_available() -> None:
        while True:
            b = backend.read_stream_batch(timeout_s=0.0)
            if b is None:
                break
            if b.session_id == session_id:
                batches.append(b)

    try:
        time.sleep(0.15)
        _drain_available()
        for idx in range(iterations):
            val = (0xA5000000 | ((idx * 0x10203 + 0x55AA) & 0x00FFFFFF)) & 0xFFFFFFFF
            tw0 = time.perf_counter_ns()
            wr = backend.stream_mem_write(profile.inline_write_addr, val, size=4)
            write_ms.append((time.perf_counter_ns() - tw0) / 1e6)

            tr0 = time.perf_counter_ns()
            rd = backend.stream_mem_read(profile.inline_write_addr, size=4)
            read_ms.append((time.perf_counter_ns() - tr0) / 1e6)

            if wr["status"] == STREAM_STATUS_OK and rd["status"] == STREAM_STATUS_OK and rd["value"] == val:
                verify_ok += 1
            else:
                errors.append(
                    f"iter={idx} wr_status={wr['status']} rd_status={rd['status']} "
                    f"expect=0x{val:08X} got=0x{rd['value']:08X}"
                )
            _drain_available()
            time.sleep(0.01)
    finally:
        target_stats = backend.stream_stop()

    drain_until = time.monotonic() + 0.25
    while time.monotonic() < drain_until:
        b = backend.read_stream_batch(timeout_s=0.04)
        if b is None:
            break
        if b.session_id == session_id:
            batches.append(b)

    seq_gaps = 0
    expected_seq: Optional[int] = None
    dts: list[int] = []
    prev_ts: Optional[int] = None
    total_samples = 0
    for b in batches:
        if expected_seq is not None and b.frame_seq != expected_seq:
            seq_gaps += max(0, b.frame_seq - expected_seq)
        expected_seq = b.frame_seq + 1
        total_samples += b.sample_count
        for ts_us, _vals in b.samples:
            if prev_ts is not None:
                dts.append(ts_us - prev_ts)
            prev_ts = ts_us

    write_ms.sort()
    read_ms.sort()
    dts.sort()
    return {
        "addr": f"0x{profile.inline_write_addr:08X}",
        "stream_rate_hz": stream_rate_hz,
        "iterations": iterations,
        "verify_ok": verify_ok,
        "verify_pass_rate": round(verify_ok / max(1, iterations), 4),
        "write_p50_ms": round(percentile(write_ms, 0.50), 3),
        "write_p95_ms": round(percentile(write_ms, 0.95), 3),
        "write_p99_ms": round(percentile(write_ms, 0.99), 3),
        "read_p50_ms": round(percentile(read_ms, 0.50), 3),
        "read_p95_ms": round(percentile(read_ms, 0.95), 3),
        "read_p99_ms": round(percentile(read_ms, 0.99), 3),
        "stream_rx_frames": len(batches),
        "stream_rx_samples": total_samples,
        "stream_seq_gaps": seq_gaps,
        "stream_swd_errors": target_stats.get("swd_errors", 0),
        "stream_dt_us_p50": int(percentile(dts, 0.50)),
        "stream_dt_us_p95": int(percentile(dts, 0.95)),
        "stream_dt_us_max": int(dts[-1]) if dts else 0,
        "errors": errors[:5],
    }


def run_reset_recovery_bench(
    backend: DapBackend,
    profile: TargetProfile,
    *,
    swd_khz: int = 8000,
    cycles: int = 10,
    has_nreset: bool = False,
    stream_rate_hz: int = 1000,
    per_cycle_timeout_s: float = 4.0,
    max_batch_bytes: int = BIN_STREAM_DEFAULT_BATCH_BYTES,
) -> dict:
    """Trigger N target resets during active AUTO_ATTACH streaming and time autonomous recovery."""
    trigger_mode = "nreset_pin" if has_nreset else "aircr_sysresetreq"
    stream_vars = [StreamVar(addr=profile.single_var_addr, size=4)]
    recovery_ms_list: list[float] = []
    recovered = 0
    details: list[dict] = []

    start_rsp = backend.stream_start(
        stream_vars,
        stream_rate_hz,
        swd_clock_hz=swd_khz * 1000,
        flags=STREAM_FLAG_AUTO_ATTACH | STREAM_FLAG_DELTA_TS,
        max_batch_bytes=max_batch_bytes,
    )
    session_id = start_rsp["session_id"]

    def _latest_sample_val(wait_s: float = 0.6) -> Optional[int]:
        deadline = time.monotonic() + wait_s
        last_val: Optional[int] = None
        while time.monotonic() < deadline:
            b = backend.read_stream_batch(timeout_s=min(0.1, max(0.01, deadline - time.monotonic())))
            if b is not None and b.session_id == session_id and b.samples:
                last_val = b.samples[-1][1][0]
                if last_val is not None:
                    return last_val
        return last_val

    try:
        # Warm up so uwTick has clearly advanced before first reset
        time.sleep(0.25)
        for idx in range(cycles):
            pre_val = _latest_sample_val(0.8)
            if pre_val is None:
                details.append({"cycle": idx + 1, "ok": False, "reason": "no_pre_reset_samples"})
                continue

            # Drain stale queued batches before triggering reset
            while backend.read_stream_batch(timeout_s=0.0) is not None:
                pass

            t_trigger = time.perf_counter_ns()
            try:
                if has_nreset:
                    backend.exchange(struct.pack("<BBBI", 0x10, 0x00, 0x80, 0))
                    time.sleep(0.02)
                    backend.exchange(struct.pack("<BBBI", 0x10, 0x80, 0x80, 0))
                else:
                    backend.stream_mem_write(AIRCR_ADDR, AIRCR_VECTKEY_SYSRESETREQ, size=4)
            except Exception:
                # Reset may interrupt the response itself; AUTO_ATTACH still recovers the stream
                pass

            deadline = time.monotonic() + per_cycle_timeout_s
            saw_reset = False
            saw_running_after = False
            first_post_val: Optional[int] = None
            recovered_ms: Optional[float] = None
            while time.monotonic() < deadline:
                b = backend.read_stream_batch(timeout_s=0.05)
                if b is None or b.session_id != session_id or not b.samples:
                    continue
                for _ts, vals in b.samples:
                    cur = vals[0]
                    if not saw_reset:
                        # Reset confirmed if counter dropped below pre_val or wrapped near zero
                        if cur < pre_val or (pre_val == 0 and cur > 0):
                            saw_reset = True
                            first_post_val = cur
                    elif first_post_val is not None and cur > first_post_val:
                        saw_running_after = True
                        recovered_ms = (time.perf_counter_ns() - t_trigger) / 1e6
                        break
                if saw_running_after:
                    break

            if saw_running_after and recovered_ms is not None:
                recovered += 1
                recovery_ms_list.append(recovered_ms)
                details.append(
                    {
                        "cycle": idx + 1,
                        "ok": True,
                        "pre_val": pre_val,
                        "post_val": first_post_val,
                        "recovery_ms": round(recovered_ms, 2),
                    }
                )
            else:
                details.append(
                    {
                        "cycle": idx + 1,
                        "ok": False,
                        "pre_val": pre_val,
                        "saw_reset": saw_reset,
                        "reason": "timeout_waiting_post_reset_increment",
                    }
                )
            # Let uwTick advance a bit so the next reset drop is unambiguous
            time.sleep(0.25)
    finally:
        target_stats = backend.stream_stop()

    recovery_ms_list.sort()
    avg_ms = sum(recovery_ms_list) / len(recovery_ms_list) if recovery_ms_list else 0.0
    return {
        "trigger_mode": trigger_mode,
        "cycles": cycles,
        "recovered": recovered,
        "success_rate": round(recovered / max(1, cycles), 4),
        "avg_recovery_ms": round(avg_ms, 2),
        "p50_recovery_ms": round(percentile(recovery_ms_list, 0.50), 2),
        "p95_recovery_ms": round(percentile(recovery_ms_list, 0.95), 2),
        "max_recovery_ms": round(recovery_ms_list[-1], 2) if recovery_ms_list else 0.0,
        "target_swd_errors": target_stats.get("swd_errors", 0),
        "details": details,
    }


def run_burnin_bench(
    backend: DapBackend,
    profile: TargetProfile,
    *,
    mode: str,
    swd_khz: int = 8000,
    duration_s: float = 45.0,
) -> dict:
    """Run sustained high-load multi-channel streaming burn-in and verify zero corruption."""
    var_count = 8
    rate_hz = 6500 if mode == "wifi" else 5000
    batch = 1360 if mode == "wifi" else BIN_STREAM_DEFAULT_BATCH_BYTES
    variables = [StreamVar(addr=a, size=4) for a in profile.cont_48_addrs[:var_count]]
    res = run_stream_case(
        backend,
        name=f"burnin_{int(duration_s)}s_{var_count}u32",
        variables=variables,
        sample_rate_hz=rate_hz,
        duration_s=duration_s,
        swd_khz=swd_khz,
        delta_ts=True,
        max_batch_bytes=batch,
    )
    e2e = res.get("pc_e2e", {})
    payload_bytes = int(e2e.get("rx_payload_bytes", 0))
    res["duration_s"] = duration_s
    res["payload_MiB"] = round(payload_bytes / (1024.0 * 1024.0), 3)
    return _annotate_stream_case(res, "burnin", 0.0)


def query_backend_env(backend: DapBackend, *, mode: str) -> dict:
    """Collect firmware/link telemetry snapshot for report metadata."""
    info: dict = {
        "mode": mode,
        "packet_size": backend.packet_size,
        "packet_count": backend.packet_count,
        "supports_stream": backend.supports_stream,
    }
    if isinstance(backend, SerialDapBackend):
        status = backend.query_status() or backend.last_status
        if status:
            info["status"] = status
    elif isinstance(backend, WifiTcpDapBackend):
        info["wifi_endpoint"] = f"{backend.host}:{backend.port}"
    return info
