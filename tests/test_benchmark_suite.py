# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Offline unit tests for the two-step unified Near-DAP benchmark suite."""

from __future__ import annotations

import base64
import collections
import hashlib
import pathlib
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch
from typing import Callable, Deque, Optional, Sequence

_REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
_HOST_DIR = _REPO_ROOT / "host"
if str(_HOST_DIR) not in sys.path:
    sys.path.insert(0, str(_HOST_DIR))

from near_dap.backends import DapBackend  # noqa: E402
from near_dap.constants import (  # noqa: E402
    STREAM_BATCH_FLAG_DELTA_TS,
    STREAM_BATCH_FLAG_FINAL,
    STREAM_PROTO_VERSION,
    STREAM_STATUS_OK,
    STREAM_SUBCMD_MEM_OP,
    STREAM_SUBCMD_START,
    STREAM_SUBCMD_STATS,
    STREAM_SUBCMD_STOP,
)
from near_dap.elf_symbols import (  # noqa: E402
    AXI_SRAM_START,
    DTCM_START,
    DWT_CYCCNT_ADDR,
    FLASH_START,
    resolve_target_profile,
)
from near_dap.openocd_bench import (  # noqa: E402
    measure_tcp_dap_info_rtt,
    parse_openocd_output,
    run_openocd_flash_case,
)
from near_dap.protocol import (  # noqa: E402
    StreamBatch,
    StreamVar,
    encode_stream_mem_op_req,
    encode_stream_start_req,
    parse_stream_batch,
    parse_stream_mem_op_rsp,
    parse_stream_start_rsp,
    parse_stream_target_stats,
)
from near_dap.suite_benchmark import (  # noqa: E402
    _encode_lua_kv_b64,
    build_parser,
    encode_wifi_credential_hex,
    merge_step_reports,
    probe_router_runtime,
    render_markdown_report,
    provision_wifi_via_serial,
    resolve_router_client_ip,
    run_serial_mode_suite,
)
from near_dap.swd_bench import (  # noqa: E402
    AIRCR_ADDR,
    CPUID_ADDR,
    DHCSR_ADDR,
    SwdHelper,
    run_burnin_bench,
    run_inline_mem_op_bench,
    run_link_and_clock_bench,
    run_memory_io_bench,
    run_reset_recovery_bench,
    run_sampling_matrix,
)
from near_dap.tcp_bridge import OpenOcdTcpBridge  # noqa: E402
from near_dap.wifi_router_worker import run_wifi_suite  # noqa: E402


def _build_synthetic_elf32(
    path: pathlib.Path,
    *,
    flash_payload: bytes,
    include_symbols: bool = True,
) -> None:
    """Build a minimal valid ARM ELF32 little-endian image with PT_LOAD + .symtab + .strtab."""
    ehdr_size = 52
    ph_size = 32
    sh_size = 40

    # Place Flash payload right after 2 program headers (Flash + RAM)
    phoff = ehdr_size
    phnum = 2
    flash_off = phoff + phnum * ph_size

    # Construct string table and symbol table
    strtab = bytearray(b"\x00")
    sym_entries = bytearray(16)  # STN_UNDEF

    def _add_sym(name: str, addr: int, size: int, stype: int = 1, shndx: int = 2) -> None:
        name_off = len(strtab)
        strtab.extend(name.encode("ascii") + b"\x00")
        sym_entries.extend(struct.pack("<IIIBBH", name_off, addr, size, (1 << 4) | stype, 0, shndx))

    if include_symbols:
        _add_sym("uwTick", DTCM_START + 0x274C, 4)
        _add_sym("g_stressFrames", DTCM_START + 0x1500, 256)
        for i in range(52):
            base = DTCM_START + 0x3000 + i * 64 if i < 26 else AXI_SRAM_START + 0x0400 + (i - 26) * 64
            _add_sym(f"g_var_{i:02d}", base, 4)

    shstrtab = b"\x00.text\x00.bss\x00.symtab\x00.strtab\x00.shstrtab\x00"

    sym_off = flash_off + len(flash_payload)
    str_off = sym_off + len(sym_entries)
    shstr_off = str_off + len(strtab)
    shoff = shstr_off + len(shstrtab)

    ehdr = struct.pack(
        "<16sHHIIIIIHHHHHH",
        b"\x7fELF\x01\x01\x01" + b"\x00" * 9,
        2,  # ET_EXEC
        40,  # EM_ARM
        1,
        FLASH_START,
        phoff,
        shoff,
        0,
        ehdr_size,
        ph_size,
        phnum,
        sh_size,
        6,  # sections: NULL, .text, .bss, .symtab, .strtab, .shstrtab
        5,  # shstrndx
    )

    ph_flash = struct.pack(
        "<IIIIIIII", 1, flash_off, FLASH_START, FLASH_START, len(flash_payload), len(flash_payload), 5, 4
    )
    ph_ram = struct.pack("<IIIIIIII", 1, 0, AXI_SRAM_START, AXI_SRAM_START, 0, 0x10000, 6, 4)

    sh_null = struct.pack("<IIIIIIIIII", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    sh_text = struct.pack("<IIIIIIIIII", 1, 1, 0x6, FLASH_START, flash_off, len(flash_payload), 0, 0, 4, 0)
    sh_bss = struct.pack("<IIIIIIIIII", 7, 8, 0x3, AXI_SRAM_START, 0, 0x10000, 0, 0, 4, 0)
    sh_symtab = struct.pack("<IIIIIIIIII", 12, 2, 0, 0, sym_off, len(sym_entries), 4, 1, 4, 16)
    sh_strtab = struct.pack("<IIIIIIIIII", 20, 3, 0, 0, str_off, len(strtab), 0, 0, 1, 0)
    sh_shstr = struct.pack("<IIIIIIIIII", 28, 3, 0, 0, shstr_off, len(shstrtab), 0, 0, 1, 0)

    blob = ehdr + ph_flash + ph_ram + flash_payload + sym_entries + strtab + shstrtab
    blob += sh_null + sh_text + sh_bss + sh_symtab + sh_strtab + sh_shstr
    path.write_bytes(blob)


class BenchMockBackend(DapBackend):
    """Full-protocol in-memory Cortex-M + Near-DAP streaming simulator for offline suite tests."""

    def __init__(
        self,
        *,
        flash_base: int,
        flash_bytes: bytes,
        tick_addr: int,
        fail_clock_ge_hz: int = 12_000_000,
    ) -> None:
        super().__init__()
        self.wireless = False
        self._packet_size = 1024
        self._packet_count = 6
        self._swd_clock_hz = 8_000_000
        self._fail_clock_ge_hz = fail_clock_ge_hz
        self._dpidr = 0x6BA02477
        self._tar = 0
        self._csw = 0x23000012
        self._halted = False
        self._tick_addr = tick_addr
        self._tick_val = 100
        self._reset_count = 0
        self._nreset_pulses = 0
        self._mem: dict[int, int] = {CPUID_ADDR: 0x411FC271}

        padded = flash_bytes + b"\xff" * ((4 - (len(flash_bytes) % 4)) % 4)
        for off in range(0, len(padded), 4):
            self._mem[flash_base + off] = struct.unpack_from("<I", padded, off)[0]

        self._lock = threading.Lock()
        self._stream_callback: Optional[Callable[[int, bytes, int], None]] = None
        self._stream_cond = threading.Condition()
        self._stream_q: Deque[tuple[int, bytes, int]] = collections.deque()
        self._stream_active = False
        self._stream_stop = threading.Event()
        self._stream_thread: Optional[threading.Thread] = None
        self._stream_sid = 0
        self._stream_vars: list[tuple[int, int]] = []
        self._stream_captured = 0
        self._stream_batches = 0
        self._stream_start_ts = 0
        self._stream_last_ts = 0
        self._stream_delta_ts = True
        self._recovering_until = 0.0

    @property
    def packet_size(self) -> int:
        return self._packet_size

    @property
    def packet_count(self) -> int:
        return self._packet_count

    @property
    def supports_stream(self) -> bool:
        return True

    @property
    def stream_rx_stats(self) -> dict:
        return {"crc_errors": 0, "queue_drops": 0, "rx_frames": self._stream_batches, "rx_bytes": 0}

    def set_stream_callback(self, callback: Optional[Callable[[int, bytes, int], None]]) -> None:
        self._stream_callback = callback

    def _trigger_reset(self) -> None:
        self._reset_count += 1
        self._tick_val = 0
        self._halted = False
        self._recovering_until = time.monotonic() + 0.03

    def _read_word_unlocked(self, addr: int) -> int:
        if addr == DHCSR_ADDR:
            return (1 << 17) if self._halted else 0
        if addr == self._tick_addr:
            if not self._halted:
                self._tick_val = (self._tick_val + 1) & 0xFFFFFFFF
            return self._tick_val
        return self._mem.get(addr & 0xFFFFFFFF, 0)

    def _write_word_unlocked(self, addr: int, val: int) -> None:
        addr &= 0xFFFFFFFF
        val &= 0xFFFFFFFF
        if addr == DHCSR_ADDR:
            if (val >> 16) == 0xA05F:
                self._halted = bool(val & 0x2)
            return
        if addr == AIRCR_ADDR and (val >> 16) == 0x05FA and (val & 0x4):
            self._trigger_reset()
            return
        self._mem[addr] = val

    def exchange(self, request: bytes) -> bytes:
        with self._lock:
            cmd = request[0]
            if cmd == 0x00:  # DAP_Info
                sub = request[1]
                if sub == 0x02:
                    name = b"Near-DAP Mock\x00"
                    return bytes((0x00, len(name))) + name
                if sub == 0x09:
                    fw = b"Near-DAP 2 Fast-R4\x00"
                    return bytes((0x00, len(fw))) + fw
                if sub == 0xFE:
                    return bytes((0x00, 1, self._packet_count))
                if sub == 0xFF:
                    return struct.pack("<BBH", 0x00, 2, self._packet_size)
                return bytes((0x00, 0))
            if cmd == 0x02:
                return bytes((0x02, request[1] if len(request) > 1 else 1))
            if cmd == 0x03:
                return bytes((0x03, 0x00))
            if cmd in (0x04, 0x08, 0x12, 0x13):
                return bytes((cmd, 0x00))
            if cmd == 0x10:  # DAP_SWJ_Pins
                if len(request) >= 3 and (request[2] & 0x80) and (request[1] & 0x80) == 0:
                    self._nreset_pulses += 1
                    self._trigger_reset()
                return bytes((0x10, 0x80))
            if cmd == 0x11:  # DAP_SWJ_Clock
                self._swd_clock_hz = struct.unpack_from("<I", request, 1)[0]
                return bytes((0x11, 0x00))
            if cmd == 0x05:  # DAP_Transfer
                if self._swd_clock_hz >= self._fail_clock_ge_hz:
                    return bytes((0x05, 0x00, 0x03))
                cnt = request[2]
                off = 3
                out_words: list[int] = []
                for _ in range(cnt):
                    req = request[off]
                    off += 1
                    is_ap = bool(req & 0x01)
                    is_rd = bool(req & 0x02)
                    reg = req & 0x0C
                    if is_rd:
                        if not is_ap and reg == 0x00:
                            out_words.append(self._dpidr)
                        elif not is_ap and reg == 0x04:
                            out_words.append(0xF0000000)
                        elif is_ap and reg == 0x00:
                            out_words.append(self._csw)
                        elif is_ap and reg == 0x0C:
                            out_words.append(self._read_word_unlocked(self._tar))
                            if self._csw & 0x10:
                                self._tar = (self._tar + 4) & 0xFFFFFFFF
                        else:
                            out_words.append(0)
                    else:
                        val = struct.unpack_from("<I", request, off)[0]
                        off += 4
                        if is_ap and reg == 0x00:
                            self._csw = val
                        elif is_ap and reg == 0x04:
                            self._tar = val
                        elif is_ap and reg == 0x0C:
                            self._write_word_unlocked(self._tar, val)
                            if self._csw & 0x10:
                                self._tar = (self._tar + 4) & 0xFFFFFFFF
                return bytes((0x05, cnt, 0x01)) + b"".join(struct.pack("<I", w) for w in out_words)
            if cmd == 0x06:  # DAP_TransferBlock
                if self._swd_clock_hz >= self._fail_clock_ge_hz:
                    return struct.pack("<BHB", 0x06, 0, 0x03)
                cnt = struct.unpack_from("<H", request, 2)[0]
                req = request[4]
                is_ap = bool(req & 0x01)
                is_rd = bool(req & 0x02)
                if is_rd:
                    words: list[int] = []
                    for _ in range(cnt):
                        if not is_ap:
                            words.append(self._dpidr)
                        else:
                            words.append(self._read_word_unlocked(self._tar))
                            self._tar = (self._tar + 4) & 0xFFFFFFFF
                    return struct.pack("<BHB", 0x06, cnt, 1) + struct.pack(f"<{cnt}I", *words)
                words_in = struct.unpack_from(f"<{cnt}I", request, 5)
                for w in words_in:
                    self._write_word_unlocked(self._tar, w)
                    self._tar = (self._tar + 4) & 0xFFFFFFFF
                return struct.pack("<BHB", 0x06, cnt, 1)
            return bytes((cmd, 0xFF))

    def _emit_batch(self, frame_seq: int, first_idx: int, sample_count: int, is_final: bool) -> None:
        with self._lock:
            now_us = int(time.monotonic() * 1_000_000)
            if self._stream_start_ts == 0:
                self._stream_start_ts = now_us
            var_count = len(self._stream_vars)
            rec_bytes = (2 if self._stream_delta_ts else 4) + 4 * var_count
            flags = (STREAM_BATCH_FLAG_DELTA_TS if self._stream_delta_ts else 0) | (
                STREAM_BATCH_FLAG_FINAL if is_final else 0
            )
            body = bytearray(
                struct.pack(
                    "<BBHIIQHBB",
                    STREAM_PROTO_VERSION,
                    flags,
                    self._stream_sid,
                    frame_seq,
                    first_idx,
                    now_us,
                    sample_count,
                    rec_bytes,
                    var_count,
                )
            )
            step_us = 250
            for i in range(sample_count):
                ts_field = (0 if i == 0 else step_us) if self._stream_delta_ts else ((now_us + i * step_us) & 0xFFFFFFFF)
                vals = [self._read_word_unlocked(addr) for addr, _sz in self._stream_vars]
                if self._stream_delta_ts:
                    body.extend(struct.pack(f"<H{var_count}I", ts_field, *vals))
                else:
                    body.extend(struct.pack(f"<I{var_count}I", ts_field, *vals))
            self._stream_captured += sample_count
            self._stream_batches += 1
            self._stream_last_ts = now_us + sample_count * step_us
            payload = bytes(body)

        rx_ns = time.perf_counter_ns()
        if self._stream_callback is not None:
            self._stream_callback(frame_seq & 0xFFFF, payload, rx_ns)
        else:
            with self._stream_cond:
                self._stream_q.append((frame_seq & 0xFFFF, payload, rx_ns))
                self._stream_cond.notify()

    def _stats_rsp(self, subcmd: int) -> bytes:
        with self._lock:
            return struct.pack(
                "<BBBBHBBIIIIIIIIIIQQ",
                subcmd,
                STREAM_STATUS_OK,
                1 if self._stream_active else 0,
                len(self._stream_vars),
                self._stream_sid,
                0xFF,
                0,
                self._stream_captured,
                0,
                self._stream_batches,
                self._stream_batches,
                0,
                0,
                8,
                22,
                12,
                0,
                self._stream_start_ts,
                self._stream_last_ts,
            )

    def stream_ctrl_raw(self, payload: bytes, timeout_s: float = 2.0) -> bytes:
        sub = payload[0]
        if sub == STREAM_SUBCMD_START:
            self.stop_stream_if_active()
            flags, vcnt = payload[2], payload[3]
            rate_hz = struct.unpack_from("<I", payload, 4)[0]
            batch_bytes = struct.unpack_from("<H", payload, 12)[0]
            self._stream_delta_ts = bool(flags & 1)
            self._stream_vars = []
            off = 24
            for _ in range(vcnt):
                addr = struct.unpack_from("<I", payload, off)[0]
                sz = payload[off + 4]
                self._stream_vars.append((addr, sz))
                off += 8
            self._stream_sid = (self._stream_sid + 1) & 0xFFFF or 1
            self._stream_captured = 0
            self._stream_batches = 0
            self._stream_start_ts = 0
            self._stream_last_ts = 0
            with self._stream_cond:
                self._stream_q.clear()
            self._stream_stop.clear()
            self._stream_active = True
            rec_bytes = (2 if self._stream_delta_ts else 4) + 4 * vcnt
            per_batch = max(1, min(32, (batch_bytes - 24) // rec_bytes))

            def _worker() -> None:
                seq = 0
                idx = 0
                while not self._stream_stop.is_set():
                    if time.monotonic() < self._recovering_until:
                        time.sleep(0.01)
                        continue
                    self._emit_batch(seq, idx, per_batch, False)
                    seq += 1
                    idx += per_batch
                    time.sleep(0.01)

            self._stream_thread = threading.Thread(target=_worker, daemon=True)
            self._stream_thread.start()
            return struct.pack(
                "<BBBBHHHHIIIII",
                STREAM_SUBCMD_START,
                STREAM_STATUS_OK,
                rec_bytes,
                0,
                per_batch,
                24 + per_batch * rec_bytes,
                self._stream_sid,
                0,
                self._dpidr,
                40_000_000,
                max(1, 40_000_000 // max(1, rate_hz)),
                rate_hz * 1000,
                self._csw,
            )

        if sub == STREAM_SUBCMD_STOP:
            self.stop_stream_if_active()
            return self._stats_rsp(STREAM_SUBCMD_STOP)

        if sub == STREAM_SUBCMD_STATS:
            return self._stats_rsp(STREAM_SUBCMD_STATS)

        if sub == STREAM_SUBCMD_MEM_OP:
            _, op, size, _ap, addr, val = struct.unpack_from("<BBBBII", payload, 0)
            with self._lock:
                if op == 1:
                    self._write_word_unlocked(addr, val)
                    out_val = val
                else:
                    out_val = self._read_word_unlocked(addr)
            return struct.pack("<BBBBII", STREAM_SUBCMD_MEM_OP, STREAM_STATUS_OK, size, 1, addr, out_val)

        return bytes((sub, 1))

    def stop_stream_if_active(self) -> None:
        self._stream_stop.set()
        if self._stream_thread is not None:
            self._stream_thread.join(timeout=1.0)
            self._stream_thread = None
        self._stream_active = False

    def stream_start(self, variables: Sequence[StreamVar], sample_rate_hz: int, **kwargs) -> dict:
        req = encode_stream_start_req(variables, sample_rate_hz, **kwargs)
        rsp = self.stream_ctrl_raw(req)
        return parse_stream_start_rsp(rsp)

    def stream_stop(self) -> dict:
        return parse_stream_target_stats(self.stream_ctrl_raw(bytes((STREAM_SUBCMD_STOP,))))

    def stream_mem_write(self, addr: int, value: int, *, size: int = 4, ap_index: int = 0) -> dict:
        req = encode_stream_mem_op_req(addr, op=1, size=size, value=value, ap_index=ap_index)
        return parse_stream_mem_op_rsp(self.stream_ctrl_raw(req))

    def stream_mem_read(self, addr: int, *, size: int = 4, ap_index: int = 0) -> dict:
        req = encode_stream_mem_op_req(addr, op=0, size=size, ap_index=ap_index)
        return parse_stream_mem_op_rsp(self.stream_ctrl_raw(req))

    def read_stream_batch(self, timeout_s: float = 0.5, var_sizes: Optional[Sequence[int]] = None) -> Optional[StreamBatch]:
        deadline = time.monotonic() + timeout_s
        with self._stream_cond:
            while not self._stream_q:
                rem = deadline - time.monotonic()
                if rem <= 0:
                    return None
                self._stream_cond.wait(timeout=rem)
            _seq, payload, rx_ns = self._stream_q.popleft()
        return parse_stream_batch(payload, var_sizes=var_sizes, received_ns=rx_ns)

    def close(self) -> None:
        self.stop_stream_if_active()


class BenchmarkSuiteOfflineTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp_dir = pathlib.Path(self._tmp.name)
        self.flash_bytes = bytes((i * 73 + 19) & 0xFF for i in range(4096))
        self.elf_path = self.tmp_dir / "H750_RTOS_CPP_Test.elf"
        _build_synthetic_elf32(self.elf_path, flash_payload=self.flash_bytes, include_symbols=True)
        self.profile = resolve_target_profile(self.elf_path)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_sle_combined_memory_pages_and_errors(self) -> None:
        class CombinedBackend(BenchMockBackend):
            truncate = False

            def exchange(self, request: bytes) -> bytes:
                if request[:2] != b"\x7f\x02":
                    return super().exchange(request)
                self_test.assertEqual(request[2:6], b"\x05\x00\x01\x05")
                addr = struct.unpack_from("<I", request, 6)[0]
                size = struct.unpack_from("<H", request, 12)[0] * 4
                self_test.assertLessEqual((addr & 1023) + size, 1024)
                self_test.assertLessEqual(size, 512)
                addresses.append(addr)
                rsp = request[:2] + super().exchange(request[2:10]) + super().exchange(request[10:])
                return rsp[:-1] if self.truncate else rsp

        self_test = self
        addresses: list[int] = []
        backend = CombinedBackend(flash_base=FLASH_START, flash_bytes=self.flash_bytes, tick_addr=AXI_SRAM_START)
        helper = SwdHelper(backend)
        helper._atomic_memory = True
        base = AXI_SRAM_START + 1024
        words = list(range(16384))
        helper.write_memory_words(base, words)
        self.assertEqual(addresses, list(range(base, base + 65536, 512)))
        self.assertEqual(helper.read_memory_words(base, len(words)), words)
        addresses.clear()
        self.assertEqual(helper.read_memory_words(base + 1020, 130), words[255:385])
        self.assertEqual(addresses, [base + 1020, base + 1024, base + 1536])
        with self.assertRaises(ValueError):
            helper.read_memory_words(base + 1, 1)
        backend.truncate = True
        with self.assertRaises(RuntimeError):
            helper.read_memory_words(base, 1)
        with self.assertRaises(RuntimeError):
            helper.write_memory_words(base, [1])

    def test_elf_profile_resolution_and_fallback(self) -> None:
        p = self.profile
        self.assertEqual(p.flash_base, FLASH_START)
        self.assertEqual(p.flash_size, len(self.flash_bytes))
        self.assertEqual(p.flash_sha256, hashlib.sha256(self.flash_bytes).hexdigest().upper())
        self.assertEqual(p.single_var_name, "uwTick")
        self.assertEqual(p.single_var_addr, DTCM_START + 0x274C)
        self.assertEqual(p.cont_48_name, "g_stressFrames")
        self.assertEqual(len(p.cont_48_addrs), 48)
        # All 48 continuous words must stay within one 1 KiB DAP page
        self.assertEqual(p.cont_48_addrs[0] & ~0x3FF, p.cont_48_addrs[-1] & ~0x3FF)
        self.assertEqual(len(p.scattered_48_addrs), 48)
        self.assertEqual(p.scattered_symbol_count, 48)
        for a, b in zip(p.scattered_48_addrs, p.scattered_48_addrs[1:]):
            self.assertGreaterEqual(b - a, 36)
        # Scratch SRAM and inline write must stay cleanly above .bss (AXI_SRAM_START + 0x10000)
        self.assertGreaterEqual(p.scratch_ram_base, AXI_SRAM_START + 0x10000)
        self.assertNotEqual(p.inline_write_addr, p.scratch_ram_base)

        bare_elf = self.tmp_dir / "bare.elf"
        _build_synthetic_elf32(bare_elf, flash_payload=self.flash_bytes, include_symbols=False)
        bare = resolve_target_profile(bare_elf)
        self.assertEqual(bare.single_var_addr, DWT_CYCCNT_ADDR)
        self.assertEqual(len(bare.scattered_48_addrs), 48)

    def test_swd_memory_sampling_inline_recovery_and_burnin(self) -> None:
        mock = BenchMockBackend(
            flash_base=self.profile.flash_base,
            flash_bytes=self.flash_bytes,
            tick_addr=self.profile.single_var_addr,
        )
        try:
            link = run_link_and_clock_bench(mock, swd_khz=8000, samples=12, warmup=2, sweep_rounds=3)
            self.assertEqual(link["clock_sweep"]["highest_stable_khz"], 8000)
            self.assertGreater(link["window6"]["dpidr_block"]["swd_KiB_per_s"], 0)

            mem = run_memory_io_bench(mock, self.profile, swd_khz=8000, sram_bytes=4096, rw_rounds=2, rw_chunk_bytes=1024)
            self.assertEqual(mem["sram_write_64k"]["verify_errors"], 0)
            self.assertEqual(mem["sram_read_64k"]["verify_errors"], 0)
            self.assertEqual(mem["rw_integrity"]["word_errors"], 0)
            self.assertTrue(mem["flash_readback"]["sha256_match"])

            samp = run_sampling_matrix(mock, self.profile, mode="wired", swd_khz=8000, duration_s=0.12, baseline_samples=12)
            self.assertGreater(len(samp["cases"]), 10)
            self.assertIn("speedup_vs_polling_x", samp["cases"][0])

            inl = run_inline_mem_op_bench(mock, self.profile, swd_khz=8000, iterations=6)
            self.assertEqual(inl["verify_ok"], 6)
            self.assertEqual(inl["stream_seq_gaps"], 0)
            self.assertGreater(inl["stream_rx_samples"], 0)

            rec_soft = run_reset_recovery_bench(mock, self.profile, swd_khz=8000, cycles=2, has_nreset=False)
            self.assertEqual(rec_soft["trigger_mode"], "aircr_sysresetreq")
            self.assertEqual(rec_soft["recovered"], 2)

            rec_hard = run_reset_recovery_bench(mock, self.profile, swd_khz=8000, cycles=2, has_nreset=True)
            self.assertEqual(rec_hard["trigger_mode"], "nreset_pin")
            self.assertEqual(rec_hard["recovered"], 2)
            self.assertEqual(mock._nreset_pulses, 2)

            burn = run_burnin_bench(mock, self.profile, mode="wired", swd_khz=8000, duration_s=0.15)
            # This fixture delivers every frame, but runs below the requested 5000 Hz.
            self.assertTrue(burn["delivery_ok"])
            self.assertFalse(burn["timing_ok"])
            self.assertFalse(burn["zero_loss"])
            self.assertGreater(burn["pc_e2e"]["rx_samples"], 0)
        finally:
            mock.close()

    def test_router_wifi_worker_over_real_tcp_bridge(self) -> None:
        mock = BenchMockBackend(
            flash_base=self.profile.flash_base,
            flash_bytes=self.flash_bytes,
            tick_addr=self.profile.single_var_addr,
        )
        bridge = OpenOcdTcpBridge("127.0.0.1", 0, mock, verbose=False, max_packet_count=6)
        t = threading.Thread(target=bridge.serve_forever, daemon=True)
        t.start()
        try:
            rtt = measure_tcp_dap_info_rtt("127.0.0.1", bridge.bound_port, samples=8)
            self.assertGreaterEqual(rtt["p50_ms"], 0.0)

            cfg = {
                "probe_ip": "127.0.0.1",
                "probe_port": bridge.bound_port,
                "swd_khz": 8000,
                "quick": True,
                "has_nreset": False,
                "rtt_samples": 12,
                "rtt_warmup": 2,
                "sweep_rounds": 3,
                "baseline_samples": 12,
                "stream_duration_s": 0.08,
                "mem_op_iters": 6,
                "reset_cycles": 2,
                "burnin_duration_s": 0.12,
                "sections": ["link", "memory_io", "sampling", "inline_mem_op", "recovery", "burnin_45s"],
                "single_var_addr": self.profile.single_var_addr,
                "cont_48_addrs": list(self.profile.cont_48_addrs),
                "scattered_48_addrs": list(self.profile.scattered_48_addrs),
                "scratch_ram_base": self.profile.scratch_ram_base,
                "scratch_ram_size": 4096,
                "inline_write_addr": self.profile.inline_write_addr,
                "flash_base": self.profile.flash_base,
                "flash_size": self.profile.flash_size,
                "flash_sha256": self.profile.flash_sha256,
            }
            res = run_wifi_suite(cfg)
            self.assertEqual(res["scope"], "board_to_router")
            self.assertEqual(res["link"]["clock_sweep"]["highest_stable_khz"], 8000)
            self.assertEqual(res["memory_io"]["sram_write_64k"]["verify_errors"], 0)
            self.assertTrue(res["memory_io"]["flash_readback"]["sha256_match"])
            self.assertGreater(len(res["sampling"]["cases"]), 8)
            self.assertEqual(res["inline_mem_op"]["verify_ok"], 6)
            self.assertEqual(res["recovery"]["recovered"], 2)
            # This fixture delivers every frame, but runs below the requested 6500 Hz.
            self.assertTrue(res["burnin_45s"]["delivery_ok"])
            self.assertFalse(res["burnin_45s"]["timing_ok"])
            self.assertFalse(res["burnin_45s"]["zero_loss"])
        finally:
            bridge.stop()
            t.join(timeout=2.0)
            mock.close()

    def test_openocd_output_parsing_and_router_probe(self) -> None:
        sample_out = (
            "wrote 105764 bytes from file app.elf in 4.608s (22.415 KiB/s)\n"
            "** Programming Finished **\n"
            "verified 105764 bytes in 0.552s (187.105 KiB/s)\n"
            "** Verified OK **\n"
            "NEARDAP_SEG init_ms=2301 erase_ms=939 write_ms=4608 verify_ms=552 reset_ms=120 total_ms=8520\n"
        )
        parsed = parse_openocd_output(sample_out)
        self.assertTrue(parsed["programming_finished"])
        self.assertTrue(parsed["verified_ok"])
        self.assertEqual(parsed["segments"]["write_s"], 4.608)

        def _fake_run(cmd, **_kwargs):
            return subprocess.CompletedProcess(cmd, 0, stdout=sample_out, stderr="")

        res = run_openocd_flash_case(
            "openocd",
            self.profile,
            tcp_host="127.0.0.1",
            tcp_port=4441,
            swd_khz=8000,
            include_segmented=True,
            subprocess_runner=_fake_run,
        )
        self.assertTrue(res["ok"])
        self.assertEqual(res["segments"]["erase_s"], 0.939)
        self.assertGreater(res["segments"]["verify_KiB_per_s"], 0)

        def _fake_ssh_lua(cmd, **_kwargs):
            return subprocess.CompletedProcess(cmd, 0, stdout="PY=\nLUA=/usr/bin/lua\nNIXIO=1\nOPENOCD=\n", stderr="")

        rt = probe_router_runtime("192.0.2.1", "root", subprocess_runner=_fake_ssh_lua)
        self.assertEqual(rt["selected_runtime"], "lua_nixio")
        self.assertFalse(rt["openocd"])

        kv_b64 = _encode_lua_kv_b64(
            {
                "probe_ip": "192.0.2.2",
                "single_var_addr": self.profile.single_var_addr,
                "cont_48_addrs": list(self.profile.cont_48_addrs),
                "scattered_48_addrs": list(self.profile.scattered_48_addrs),
                "scratch_ram_base": self.profile.scratch_ram_base,
                "inline_write_addr": self.profile.inline_write_addr,
            }
        )
        decoded = base64.b64decode(kv_b64).decode("utf-8")
        self.assertIn("probe_ip=192.0.2.2", decoded)

    def test_suite_orchestration_and_three_mode_merge_report(self) -> None:
        def _make_mock():
            return BenchMockBackend(
                flash_base=self.profile.flash_base,
                flash_bytes=self.flash_bytes,
                tick_addr=self.profile.single_var_addr,
            )

        sle_mode = run_serial_mode_suite(
            mode="sle",
            port="COM99",
            profile=self.profile,
            sections={"link", "memory_io", "inline_mem_op"},
            swd_khz=8000,
            quick=True,
            has_nreset=False,
            peer=None,
            openocd_bin=None,
            target_cfg="target/stm32h7x.cfg",
            emberprobe_dir=None,
            backend_factory=_make_mock,
        )
        wired_mode = run_serial_mode_suite(
            mode="wired",
            port="COM99",
            profile=self.profile,
            sections={"link", "memory_io"},
            swd_khz=8000,
            quick=True,
            has_nreset=False,
            peer=None,
            openocd_bin=None,
            target_cfg="target/stm32h7x.cfg",
            emberprobe_dir=None,
            backend_factory=_make_mock,
        )

        self.assertNotIn("failure", sle_mode)
        self.assertNotIn("failure", wired_mode)
        self.assertEqual(sle_mode["inline_mem_op"]["verify_ok"], 15)
        step1 = {"target": self.profile.to_metadata(), "modes": {"sle": sle_mode}}
        step2 = {
            "target": self.profile.to_metadata(),
            "modes": {
                "wired": wired_mode,
                "wifi": {
                    "mode": "wifi",
                    "scope": "board_to_router",
                    "env": {"udp_discovery": {"rtt_ms": 1.2, "rssi": -28}},
                    "wifi_lifecycle": {"provision_ready_s": 3.4},
                    "link": wired_mode["link"],
                    "memory_io": wired_mode["memory_io"],
                    "flash": {
                        "via_ssh_tunnel": True,
                        "ssh_tunnel_calibration": {
                            "estimated_ssh_tunnel_overhead_ms": 0.45,
                            "estimated_ssh_tunnel_overhead_pct": 1.5,
                        },
                        "cases": [{"label": "8MHz_via_ssh_tunnel", "ok": True, "total_s": 6.5, "effective_KiB_per_s": 15.9}],
                    },
                },
            },
        }
        merged = merge_step_reports(step1, step2)
        self.assertEqual(set(merged["modes"].keys()), {"sle", "wired", "wifi"})
        md = render_markdown_report(merged)
        self.assertIn("USB 有线", md)
        self.assertIn("双板星闪 SLE", md)
        self.assertIn("单板 Wi-Fi (板卡↔路由器)", md)
        self.assertIn("SSH 隧道 RTT 占比", md)
        self.assertIn("H750_RTOS_CPP_Test.elf", md)

    def test_wifi_provisioning_without_client_ip(self) -> None:
        with patch("near_dap.suite_benchmark.Win32SerialPort"), patch("near_dap.suite_benchmark.time.sleep"), \
                patch("near_dap.suite_benchmark._send_at_wifi_cmd") as send:
            send.return_value = {"state": "READY", "ipv4": "192.168.1.189"}
            for client in (None, "192.0.2.3"):
                send.reset_mock()
                provision_wifi_via_serial("COM1", "Lab", "test-only", client_ipv4=client)
                self.assertEqual(send.call_args_list[1].args[1], "AT+E5WIFI=4C6162,746573742D6F6E6C79")

    def test_wifi_utf8_hex_and_router_client_ip_separation(self) -> None:
        utf8_ssid = "测试热点-2.4G"
        expected_hex = utf8_ssid.encode("utf-8").hex().upper()
        self.assertEqual(
            encode_wifi_credential_hex(text=utf8_ssid, hex_str=None, min_bytes=1, max_bytes=32, label="Wi-Fi SSID"),
            expected_hex,
        )
        self.assertEqual(
            encode_wifi_credential_hex(
                text=None, hex_str=expected_hex.lower(), min_bytes=1, max_bytes=32, label="Wi-Fi SSID"
            ),
            expected_hex,
        )
        with self.assertRaises(ValueError):
            encode_wifi_credential_hex(text=None, hex_str="00AA", min_bytes=1, max_bytes=32, label="Wi-Fi SSID")
        with self.assertRaises(ValueError):
            encode_wifi_credential_hex(text="short", hex_str=None, min_bytes=8, max_bytes=64, label="Wi-Fi password")

        self.assertEqual(resolve_router_client_ip("router-alias", "192.168.1.1"), "192.168.1.1")
        self.assertEqual(resolve_router_client_ip("192.168.50.1", "192.168.1.1"), "192.168.1.1")
        args = build_parser().parse_args(
            [
                "step2-single",
                "--elf",
                "dummy.elf",
                "--router-host",
                "192.168.50.1",
                "--router-client-ip",
                "192.168.1.1",
                "--wifi-ssid-hex",
                expected_hex,
            ]
        )
        self.assertEqual(args.router_host, "192.168.50.1")
        self.assertEqual(args.router_client_ip, "192.168.1.1")
        self.assertEqual(args.wifi_ssid_hex, expected_hex)


if __name__ == "__main__":
    unittest.main()
