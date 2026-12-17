# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""P0 regression tests. Use a synthetic ELF, in-memory SWD and injected replies only."""

import copy
import hashlib
import json
import struct
import subprocess
import tempfile
import threading
import unittest
from contextlib import ExitStack, nullcontext
from dataclasses import replace
from pathlib import Path
from unittest.mock import Mock, patch

from test_benchmark_suite import BenchMockBackend, _build_synthetic_elf32

from near_dap import openocd_bench, suite_benchmark as suite
from near_dap.backends import SerialDapBackend, WifiTcpDapBackend
from near_dap.elf_symbols import AXI_SRAM_START, resolve_target_profile
from near_dap.protocol import StreamBatch, StreamVar, parse_stream_host_stats
from near_dap.stream_benchmark import run_stream_case
from near_dap.stream_checks import assess_stream
from near_dap.swd_bench import SwdHelper, readback_matches, run_flash_readback, run_memory_io_bench


class FlashEvidenceTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.elf = self.root / "test.elf"
        self.image = bytes(range(256)) * 10 + b"end"
        _build_synthetic_elf32(self.elf, flash_payload=self.image)
        self.profile = resolve_target_profile(self.elf)
        self.backend = BenchMockBackend(flash_base=self.profile.flash_base, flash_bytes=self.image,
                                        tick_addr=self.profile.single_var_addr)
        self.addCleanup(self.backend.close)
        self.backend._write_word_unlocked = Mock(wraps=self.backend._write_word_unlocked)

    def run_suite(self, sections, **kw):
        return suite.run_serial_mode_suite(
            mode="sle", port="mock", profile=self.profile, sections=sections, swd_khz=8000, quick=True,
            has_nreset=False, peer=None, openocd_bin="fake", target_cfg="mock", emberprobe_dir=self.root,
            evidence_dir=self.root, backend_factory=lambda: self.backend, **kw,
        )

    def test_read_only_repeats_manifest_header_page_boundary_and_last_byte(self):
        result = self.run_suite({"flash_readback"}, readback_block_bytes=384)
        pre = result["flash_readback"]
        self.assertTrue(pre["verified"])
        self.assertEqual(len(set(item["manifest"] for item in pre["attempts"])), 3)
        for item in pre["attempts"]:
            self.assertTrue(readback_matches(item, self.profile))
            self.assertFalse(readback_matches(dict(item, base="0x00000000"), self.profile))
            self.assertEqual(Path(item["raw_file"]).read_bytes(), self.image)
            self.assertFalse(item["halted"])
            self.assertFalse(item["atomic"])
            self.assertEqual(item["peak_pending"], 1)
            blocks = json.loads(Path(item["manifest"]).read_text())["blocks"]
            self.assertEqual(sum(b["actual_bytes"] for b in blocks), len(self.image))
            for b in blocks:
                off = b["offset"]
                self.assertLessEqual((off % 1024) + b["length"], 1024)
                self.assertEqual(b["sha256"], hashlib.sha256(self.image[off:off+b["length"]]).hexdigest().upper())
                self.assertEqual(b["tar"]["header"], "050101")
                self.assertTrue(b["transfer"]["header_ok"])
        self.backend._write_word_unlocked.assert_not_called()
        self.assertEqual(self.backend._reset_count, 0)

    def test_non_atomic_pending_includes_tar_and_waits_before_read(self):
        helper = SwdHelper(self.backend)
        helper.connect()
        self.addCleanup(helper.disconnect)
        pending = peak = 0
        requests = []

        def submit(request):
            nonlocal pending, peak
            requests.append(request[0])
            pending += 1
            peak = max(peak, pending)
            reply = self.backend.exchange(request)

            def result():
                nonlocal pending
                pending -= 1
                return reply

            return Mock(result=result)

        self.backend.submit_async = submit
        for depth in (1, 2, 6):
            peak = 0
            words = helper.read_memory_words(self.profile.flash_base, 512, pipeline=depth, block_bytes=512)
            self.assertEqual(struct.pack("<512I", *words), self.image[:2048])
            self.assertEqual((peak, pending), (depth, 0))
        self.backend.submit_async = Mock(return_value=Mock(result=lambda: b"\x05\x00\x03"))
        with self.assertRaisesRegex(RuntimeError, "TAR"):
            helper.read_memory_words(self.profile.flash_base, 1, pipeline=1)
        self.backend.submit_async.assert_called_once()

    def test_first_difference_blocks_every_write_including_nested_flash(self):
        base = self.profile.flash_base
        self.backend._mem[base + 1024] ^= 0x0100
        with patch.object(suite, "run_serial_openocd_flash_matrix") as program, \
              patch.object(suite, "_run_emberprobe_bench") as ember, \
              patch.object(suite, "run_memory_io_bench") as memory:
            result = self.run_suite({"flash", "memory_io", "emberprobe"})
            self.assertIn("mismatch", result["failure"])
            self.assertTrue(result["flash"]["skipped"])
            self.assertTrue(result["emberprobe"]["skipped"])
            self.assertEqual(len(result["flash_readback"]["attempts"]), 1)
            attempt = result["flash_readback"]["attempts"][0]
            self.assertEqual(attempt["first_difference"]["offset"], 1025)
            self.assertEqual(attempt["first_difference"]["address"], f"0x{base+1025:08X}")
            self.assertNotIn("KiB_per_s", attempt)
            raw = Path(attempt["raw_file"]).read_bytes()
            self.assertEqual(len(raw), len(self.image))
            self.assertNotEqual(raw, self.image)
            self.assertIn("error", run_memory_io_bench(self.backend, self.profile, flash_readback=attempt))
            program.assert_not_called()
            ember.assert_not_called()
            memory.assert_not_called()
            self.backend._write_word_unlocked.assert_not_called()

    def test_short_read_timeout_and_status_preserve_first_blocks(self):
        original = self.backend.exchange
        for kind, status, length in (("short", "short_read", 1020), ("timeout", "read_error", 512),
                                     ("bad_ack", "read_error", 512)):
            with self.subTest(kind=kind):
                def inject(req):
                    if req[0] == 6 and self.backend._tar == self.profile.flash_base + 512:
                        if kind == "timeout":
                            raise TimeoutError("interrupted")
                        if kind == "bad_ack":
                            return b"\x06\x00\x00\x03"
                        return original(req)[:-4]
                    return original(req)

                with patch.object(self.backend, "exchange", side_effect=inject):
                    result = self.run_suite({"flash", "emberprobe"})
                attempt = result["flash_readback"]["attempts"][0]
                self.assertEqual(attempt["status"], status)
                self.assertTrue(result["flash"]["skipped"])
                self.assertEqual(Path(attempt["raw_file"]).read_bytes(), self.image[:length])
                self.assertTrue(json.loads(Path(attempt["manifest"]).read_text())["blocks"][-1]["error"])
        self.backend._write_word_unlocked.assert_not_called()

    def test_bad_second_read_stops_without_overwriting_first(self):
        original = self.backend.exchange
        starts = 0

        def drift(req):
            nonlocal starts
            if req[0] == 6 and self.backend._tar == self.profile.flash_base:
                starts += 1
                if starts == 2:
                    self.backend._mem[self.profile.flash_base] ^= 1
            return original(req)

        with patch.object(self.backend, "exchange", side_effect=drift):
            result = self.run_suite({"flash_readback"})
        first, second = result["flash_readback"]["attempts"]
        self.assertEqual(Path(first["raw_file"]).read_bytes(), self.image)
        self.assertEqual(second["status"], "mismatch")
        self.assertFalse(result["flash_readback"]["verified"])

    def test_cli_diagnostic_preserves_normal_report_and_failure_exit_code(self):
        for command, mode in (("step1-sle", "sle"), ("step2-single", "wired")):
            for fail in (False, True):
                with self.subTest(command=command, fail=fail):
                    self.backend._mem[self.profile.flash_base] = int.from_bytes(self.image[:4], "little") ^ int(fail)
                    existing = self.root / (command + ".json")
                    existing.write_text("previous")
                    with patch.object(suite, "SerialDapBackend", return_value=self.backend), \
                          patch.object(suite, "find_openocd") as discover, \
                          patch.object(suite, "provision_wifi_via_serial") as wifi:
                        rc = suite.main([command, "--port", "mock", "--elf", str(self.elf),
                                         "--only", ("wired," if mode == "wired" else "") + "flash_readback",
                                         "--out-dir", str(self.root)])
                    self.assertEqual(rc, int(fail))
                    self.assertEqual(existing.read_text(), "previous")
                    path = self.root / "readback" / existing.name
                    report = json.loads(path.read_text(encoding="utf-8"))
                    self.assertEqual(set(report["modes"]), {mode})
                    self.assertEqual(report["modes"][mode]["flash_readback"]["verified"], not fail)
                    self.assertIn("manifest.json", path.with_suffix(".md").read_text(encoding="utf-8"))
                    discover.assert_not_called()
                    wifi.assert_not_called()
        self.backend._write_word_unlocked.assert_not_called()

    def test_filter_and_helper_default_never_reenable_programming(self):
        with patch.object(suite, "_run_emberprobe_bench", return_value={}) as helper:
            for only, skip in (("emberprobe", None), ("flash,emberprobe", "flash")):
                self.run_suite(suite._parse_section_filter(only, skip))
                self.assertTrue(helper.call_args.kwargs["skip_flash"])
        with self.assertRaises(ValueError):
            suite._parse_section_filter(None, "flahs")

        def inspect_cfg(args, **kwargs):
            cfg = json.loads(Path(args[-1]).read_text())
            self.assertTrue(cfg["skip_flash"])
            self.assertFalse(cfg["openocd_bin"])
            return subprocess.CompletedProcess(args, 0, '{"checked":true}', "")

        with patch.object(suite.shutil, "which", return_value="node"), patch.object(suite.subprocess, "run", inspect_cfg):
            res = suite._run_emberprobe_bench(emberprobe_dir=self.root, mode="wired", profile=self.profile,
                                              swd_khz=8000, quick=True, openocd_bin="fake", target_cfg="fake")
            self.assertTrue(res["checked"])

    def test_verified_memory_permits_mock_programming_but_not_after_corruption(self):
        with patch.object(suite, "run_serial_openocd_flash_matrix",
                          return_value={"cases": [{"ok": True}]}) as program:
            result = self.run_suite({"memory_io", "flash"})
            self.assertNotIn("failure", result)
            self.assertTrue(result["memory_io"]["halted_for_sram"])
            self.assertFalse(self.backend._halted)
            program.assert_called_once()
            program.reset_mock()
            original = self.backend._read_word_unlocked

            def fault(addr):
                return original(addr) ^ int(addr == self.profile.scratch_ram_base)

            with patch.object(self.backend, "_read_word_unlocked", side_effect=fault):
                result = self.run_suite({"memory_io", "flash"})
            self.assertIn("failure", result)
            self.assertEqual(result["memory_io"]["sram_read_64k"]["verify_errors"], 1)
            self.assertEqual(result["memory_io"]["rw_integrity"]["word_errors"], 4)
            program.assert_not_called()

    def test_sram_read_exception_resumes_core_and_blocks_programming(self):
        original = SwdHelper.read_memory_words

        def fail_sram(helper, base, *args, **kwargs):
            if base == self.profile.scratch_ram_base:
                raise TimeoutError("SRAM read interrupted")
            return original(helper, base, *args, **kwargs)

        with patch.object(SwdHelper, "read_memory_words", fail_sram), \
                patch.object(suite, "run_serial_openocd_flash_matrix") as program:
            result = self.run_suite({"memory_io", "flash"})
            self.assertIn("SRAM read interrupted", result["memory_io"]["error"])
            self.assertFalse(self.backend._halted)
            self.assertEqual(self.backend._reset_count, 0)
            program.assert_not_called()

    def test_invalid_range_halt_and_incomplete_memory_block_writes(self):
        with patch.object(suite, "run_serial_openocd_flash_matrix") as program, \
              patch.object(suite, "_run_emberprobe_bench") as ember:
            for addr in (self.profile.flash_base, AXI_SRAM_START, AXI_SRAM_START + 1):
                with patch.object(self, "profile", replace(self.profile, scratch_ram_base=addr)):
                    self.assertIn("failure", self.run_suite({"memory_io", "flash"}))
                with patch.object(self, "profile", replace(self.profile, inline_write_addr=addr)):
                    self.assertIn("failure", self.run_suite({"inline_mem_op", "flash"}))
            with patch.object(SwdHelper, "halt_core", return_value=False):
                result = self.run_suite({"memory_io", "flash", "emberprobe"})
                self.assertIn("did not halt", result["memory_io"]["error"])
            with patch.object(suite, "run_memory_io_bench", return_value={}):
                self.assertIn("failure", self.run_suite({"memory_io", "flash", "emberprobe"}))
            self.assertIn("failure", self.run_suite({"flash"}, readback_repeat=0))
            self.backend._packet_count = 1
            self.assertIn("failure", self.run_suite({"flash"}, readback_pipeline=6))
            program.assert_not_called()
            ember.assert_not_called()
        self.backend._write_word_unlocked.assert_not_called()

    def test_openocd_failure_or_changed_elf_prevents_followup(self):
        runner = Mock(return_value=subprocess.CompletedProcess([], 1, "", "failure"))
        opts = dict(tcp_host="localhost", tcp_port=0, swd_khz=8000, subprocess_runner=runner)
        self.assertFalse(openocd_bench.run_openocd_flash_case("mock", self.profile, **opts)["ok"])
        runner.assert_called_once()
        runner.reset_mock()

        def change_elf(*args, **kwargs):
            self.elf.write_bytes(self.elf.read_bytes() + b"changed")
            return subprocess.CompletedProcess([], 0, "** Programming Finished **\n** Verified OK **", "")

        runner.side_effect = change_elf
        with self.assertRaises(ValueError):
            openocd_bench.run_openocd_flash_case("mock", self.profile, **opts)
        runner.assert_called_once()
        read = run_flash_readback(self.backend, self.profile, evidence_dir=self.root)
        self.assertEqual(read["status"], "not_run")
        self.assertFalse(readback_matches(read, self.profile))
        with patch.object(suite, "_run_emberprobe_bench") as helper:
            self.assertIn("failure", self.run_suite({"flash", "emberprobe"}))
            helper.assert_not_called()

    def test_router_paths_are_blocked_before_worker_or_remote_programmer(self):
        self.backend._mem[self.profile.flash_base] ^= 1
        with ExitStack() as stack:
            stack.enter_context(patch.object(suite, "find_openocd", return_value="mock"))
            stack.enter_context(patch.object(suite, "_discover_emberprobe_dir", return_value=self.root))
            stack.enter_context(patch.object(suite, "probe_router_runtime", return_value={"selected_runtime": "python3"}))
            stack.enter_context(patch.object(suite, "open_ssh_tunnel", return_value=nullcontext(("localhost", 1))))
            stack.enter_context(patch.object(suite, "WifiTcpDapBackend", return_value=self.backend))
            blocked = [stack.enter_context(patch.object(suite, name)) for name in
                       ("run_router_wifi_worker", "run_wifi_openocd_flash_matrix", "_run_emberprobe_bench")]
            rc = suite.main(["step2-single", "--elf", str(self.elf), "--out-dir", str(self.root),
                             "--wifi-probe-ip", "192.0.2.1", "--router-host", "offline",
                             "--only", "wifi,memory_io,flash,emberprobe", "--skip", "flash_readback"])
            self.assertEqual(rc, 1)
            wifi = json.loads((self.root / "step2-single.json").read_text(encoding="utf-8"))["modes"]["wifi"]
            self.assertIn("mismatch", wifi["failure"])
            for func in blocked:
                func.assert_not_called()

    def test_emberprobe_cannot_be_enabled_without_proof(self):
        opts = dict(emberprobe_dir=self.root, mode="sle", profile=self.profile, swd_khz=8000, quick=True,
                    openocd_bin="mock", target_cfg="mock", skip_flash=False)
        pre = self.run_suite({"flash_readback"})["flash_readback"]
        with patch.object(suite.subprocess, "run") as runner:
            for proof in (None, dict(pre, verified=False), dict(pre, attempts=pre["attempts"][:1])):
                self.assertIn("error", suite._run_emberprobe_bench(**opts, preflight=proof))
            runner.assert_not_called()

    def test_segment_failure_keeps_first_pass_and_separate_packet_counts(self):
        replies = []

        def runner(cmd, **kwargs):
            if not replies:
                replies.append(3)
                return subprocess.CompletedProcess(cmd, 0, "** Programming Finished **\n** Verified OK **", "")
            replies.append(1)
            return subprocess.CompletedProcess(cmd, 1, "", "segmented verify failed")

        case = openocd_bench.run_openocd_flash_case(
            "fake", self.profile, tcp_host="localhost", tcp_port=0, swd_khz=8000,
            subprocess_runner=runner, packet_count_trace=replies,
        )
        self.assertTrue(case["program_verify_ok"])
        self.assertFalse(case["segments_ok"])
        self.assertFalse(case["ok"])
        self.assertEqual(case["packet_count_replies"], [3])
        self.assertEqual(case["segments_packet_count_replies"], [1])
        self.assertIsNone(case["effective_KiB_per_s"])

    def test_wrong_interval_no_openocd_or_emberprobe(self):
        self.backend.last_status = {"conn_interval": 32}
        self.backend.set_conn_interval = Mock(return_value=(True, {"conn_interval": 32}))
        with patch.object(openocd_bench, "_serve_local_tcp_bridge") as bridge, \
              patch.object(suite, "_run_emberprobe_bench") as helper:
            report = self.run_suite({"flash", "emberprobe"})
            self.assertIn("failure", report)
            case, = report["flash"]["cases"]
            self.assertEqual((case["requested_slots"], case["actual_slots"]), (12, 32))
            bridge.assert_not_called()
            helper.assert_not_called()


def complete_capture():
    return {
        "name": "1u32_zero_loss", "transport": "tcp", "requested_rate_hz": 1000, "duration_s": 0.1,
        "control": {"start_subcmd": 1, "start_status": 0, "start_sid": 7,
                    "stop_subcmd": 2, "stop_status": 0, "stop_sid": 7, "running": False},
        "target": {"samples_captured": 100, "start_ts_us": 1000, "last_ts_us": 100000,
                   "batches_built": 2, "batches_sent": 2, "samples_dropped_overrun": 0,
                   "swd_errors": 0, "batches_dropped_tx": 0},
        "pc_e2e": {"rx_frames": 2, "rx_samples": 100, "elapsed_s": .1,
                   "frame_seq_gaps": 0, "crc_errors": 0, "queue_drops": 0, "discontinuities": 0,
                   "first_frame_seq": 0, "last_frame_seq": 1, "first_sample_idx": 0, "end_sample_idx": 100},
    }


class StreamAcceptanceTests(unittest.TestCase):
    def test_full_batches_need_no_final_and_reordering_fails(self):
        for sequence, lossless in (((0, 1), True), ((1,), False), ((0,), False),
                                   ((1, 0), False), ((0, 0, 1), False), ((), False)):
            with self.subTest(sequence=sequence):
                backend = Mock(wireless=False, stream_rx_stats={"crc_errors": 0, "queue_drops": 0})
                backend.stream_start.return_value = dict(subcmd=1, session_id=7, status=0, actual_rate_hz=1000,
                    timer_clock_hz=1000000, timer_load_ticks=1000, record_bytes=8,
                    samples_per_batch=50, batch_payload_bytes=424, dpidr=1)
                backend.stream_stop.return_value = dict(complete_capture()["target"], subcmd=2, session_id=7,
                                                        running=False, status=0)
                batches = [
                    StreamBatch(1, 0, 7, i, 50*i, 0, 50, 8, 1, 424,
                                [(1000*j, (j,)) for j in range(50)], (i+1)*50000000)
                    for i in sequence
                ]
                backend.read_stream_batch.side_effect = batches + [None]
                # Complete batches arrive during the explicit post-STOP drain.
                with patch("near_dap.stream_benchmark.time.perf_counter_ns", return_value=0), \
                      patch("near_dap.stream_benchmark.time.monotonic", side_effect=[0, .2, .2] + [.2]*5):
                    res = run_stream_case(backend, name="test", variables=[StreamVar(0)],
                                          sample_rate_hz=1000, duration_s=.1)
                self.assertEqual(res["zero_loss"], lossless)
                self.assertEqual(res["valid_result"], bool(sequence))
                backend.stream_stop.assert_called_once()

    def test_empty_partial_or_failed_control_cannot_certify(self):
        self.assertFalse(assess_stream({})["zero_loss"])
        for group, changes in (
            ("control", {"start_status": 1, "start_sid": 0, "stop_status": 5, "stop_subcmd": 3,
                         "running": True, "stop_sid": 8}),
            ("target", {"samples_captured": 0, "batches_built": 1, "batches_sent": 1,
                        "batches_dropped_tx": 1, "swd_errors": 1}),
            ("pc_e2e", {"rx_frames": 0, "rx_samples": 0, "elapsed_s": 0, "first_frame_seq": 1,
                        "last_frame_seq": 2, "first_sample_idx": 1, "end_sample_idx": 99,
                        "discontinuities": 1, "frame_seq_gaps": 1, "crc_errors": 1, "queue_drops": 1}),
        ):
            for field, value in changes.items():
                for missing in (True, False):
                    with self.subTest(group=group, field=field, missing=missing):
                        row = complete_capture()
                        if missing:
                            del row[group][field]
                        else:
                            row[group][field] = value
                        assess_stream(row)
                        if group == "control":
                            self.assertFalse(row["control_ok"])
                        self.assertFalse(row["delivery_ok"])
                        self.assertFalse(row["zero_loss"])

    def test_overruns_duration_and_rate_are_independent_of_delivery(self):
        self.assertTrue(assess_stream(complete_capture())["zero_loss"])
        for key, value, reason in (("samples_dropped_overrun", 4681, "overrun"),
                                   ("last_ts_us", 110000, "rate"), ("last_ts_us", 0, "duration")):
            row = complete_capture()
            row["target"][key] = value
            assess_stream(row)
            self.assertTrue(row["valid_result"])
            self.assertTrue(row["delivery_ok"])
            self.assertFalse(row["timing_ok"])
            self.assertIn(reason, row["timing_failures"])
            self.assertFalse(row["zero_loss"])
        row = dict(complete_capture(), duration_s=.11)
        self.assertEqual(assess_stream(row)["timing_failures"], ["duration"])

    def test_host_only_extension_or_missing_statistics(self):
        legacy = struct.pack("<BBH7IQQ", 1, 0, 7, 2, 1000, 0, 0, 0, 500, 0, 100, 20000)
        extended = legacy + b"IDX1" + struct.pack("<6I", 0, 1, 0, 100, 100, 0)
        row = dict(complete_capture(), host_sink_only=True, transport="sle")
        del row["pc_e2e"]
        row["host_sle"] = parse_stream_host_stats(legacy)
        self.assertTrue(assess_stream(row)["valid_result"])
        self.assertFalse(row["zero_loss"])
        row["host_sle"] = parse_stream_host_stats(extended)
        self.assertTrue(assess_stream(row)["zero_loss"])
        for key in ("sle_rx_frames", "sle_rx_bytes", "rx_samples", "sle_rx_elapsed_us"):
            empty = assess_stream(dict(row, host_sle=dict(row["host_sle"], **{key: 0})))
            self.assertFalse(empty["zero_loss"])
            self.assertFalse(empty["valid_result"])
        for field in ("sle_rx_seq_gaps", "discontinuities", "ring_used", "session_id"):
            self.assertFalse(assess_stream(dict(row, host_sle=dict(row["host_sle"], **{field: 1})))["zero_loss"])

    def test_uart_and_airlink_are_checked_when_applicable(self):
        stats = dict(sink_only=False, session_id=7, ring_used=0, uart_tx_frames=2, uart_tx_drops=0,
                     sle_rx_frames=2, sle_rx_seq_gaps=0)
        for key in ("wired_uart", "host_sle"):
            row = dict(complete_capture(), **{key: stats})
            self.assertTrue(assess_stream(row)["zero_loss"])
            for field in ("uart_tx_frames", "uart_tx_drops", "session_id", "ring_used"):
                row[key] = dict(stats, **{field: 1})
                self.assertFalse(assess_stream(row)["zero_loss"])

    def test_restore_host_forwarding_even_on_stop_timeout(self):
        backend = Mock(wireless=True)
        backend.stream_start.return_value = {"session_id": 7, "status": 0, "subcmd": 1}
        backend.stream_stop.side_effect = TimeoutError("no reply")
        with self.assertRaisesRegex(RuntimeError, "STOP failed for SID 7"):
            run_stream_case(backend, name="sink", variables=[StreamVar(0)], sample_rate_hz=1000,
                            duration_s=0, host_sink_only=True)
        self.assertTrue(backend.stream_host_ctrl.call_args_list[0].kwargs["sink_only"])
        self.assertFalse(backend.stream_host_ctrl.call_args_list[-1].kwargs["sink_only"])

    def test_raw_and_typed_stop_keep_unconfirmed_session_active(self):
        for cls in (SerialDapBackend, WifiTcpDapBackend):
            for typed in (True, False):
                backend = object.__new__(cls)
                backend._packet_size = 1024
                backend._stream_ctrl_lock = threading.Lock()
                backend._stream_active = True
                backend._active_stream_sid = 7
                for subcmd, status, running, sid in ((2, 5, 0, 7), (2, 0, 1, 7), (2, 0, 0, 1),
                                                    (3, 0, 0, 7), (2, 0, 0, 7)):
                    rsp = struct.pack("<BBBBH58x", subcmd, status, running, 1, sid)
                    backend._stream_ctrl_exchange = Mock(return_value=rsp)
                    if typed:
                        backend.stream_stop()
                    else:
                        backend.stream_ctrl_raw(b"\x02")
                    self.assertEqual(backend._stream_active, (subcmd, status, running, sid) != (2, 0, 0, 7))

    def test_per_case_report_keeps_errors_and_legacy_evidence_unknown(self):
        valid = assess_stream(complete_capture())
        failure = {"name": "1u32_peak", "error": "STOP_TIMEOUT", "error_stage": "stop",
                   "valid_result": False, "control_ok": False, "zero_loss": False}
        old = {"name": "old_burnin", "zero_loss": True, "target": {"samples_dropped_overrun": 4681}}
        report = {"modes": {"sle": {"sampling": {"cases": [valid, failure]}, "burnin_45s": old}}}
        original = copy.deepcopy(report)
        md = suite.render_markdown_report(report)
        self.assertIn("1u32_zero_loss", md)
        self.assertIn("1u32_peak", md)
        self.assertIn("STOP_TIMEOUT", md)
        self.assertIn("无损 1/2", md)
        line = next(line for line in md.splitlines() if "old_burnin" in line)
        self.assertIn("未知", line)
        self.assertNotIn("PASS", line)
        self.assertEqual(report, original)

    def test_p21_sle_pipeline_limit_rssi_boundaries_and_dapp_telemetry(self):
        from near_dap.backends import MockDapBackend
        from near_dap.tcp_bridge import OpenOcdTcpBridge, sle_pipeline_limit
        from near_dap.constants import FW_FEAT_SLE_RX_DMA_ACTIVE, TCP_REQ_TYPE, TCP_RSP_TYPE, TCP_SIGNATURE
        from near_dap.protocol import recv_exact
        import socket
        import time

        base_status = dict(
            host_ready=True, pipelined=True, baudrate=2000000, tx_phy="4M", mcs=10,
            conn_interval=12, packet_size=1024, features=FW_FEAT_SLE_RX_DMA_ACTIVE,
        )
        backend = MockDapBackend("NEARDAP-P21", packet_size=1024, packet_count=6)
        backend.wireless = True

        # Exact -74 / -75 / -76 / unknown(0, None) boundary tests
        for rssi, expected in ((-74, 3), (-75, 3), (0, 3), (None, 3), (-76, 1), (-88, 1)):
            backend.query_status = Mock(return_value=dict(base_status, sle_rssi=rssi))
            self.assertEqual(sle_pipeline_limit(backend), expected, f"rssi={rssi}")

        # Test-only bypass_rssi_gate isolates ONLY -75 dBm while still requiring 1.5ms + 4M + DMA + 1024B
        backend.query_status = Mock(return_value=dict(base_status, sle_rssi=-85))
        self.assertEqual(sle_pipeline_limit(backend, bypass_rssi_gate=True), 3)
        self.assertEqual(sle_pipeline_limit(backend, bypass_rssi_gate=True, max_window=2), 2)
        self.assertEqual(sle_pipeline_limit(backend, bypass_rssi_gate=True, max_window=1), 1)
        backend.query_status = Mock(return_value=dict(base_status, sle_rssi=-85, conn_interval=32))
        self.assertEqual(sle_pipeline_limit(backend, bypass_rssi_gate=True), 1)

        # DAPP v1 negotiation telemetry vs legacy client staying at 1
        backend.query_status = Mock(return_value=dict(base_status, sle_rssi=-85))
        telemetry: list[dict] = []
        bridge = OpenOcdTcpBridge(
            "127.0.0.1", 0, backend,
            bypass_rssi_gate=True, negotiated_limit=2, connection_telemetry=telemetry,
        )
        t = threading.Thread(target=bridge.serve_forever, daemon=True)
        t.start()
        try:
            def xchg(sock: socket.socket, req: bytes) -> bytes:
                sock.sendall(struct.pack("<IHBB", TCP_SIGNATURE, len(req), TCP_REQ_TYPE, 0) + req)
                hdr = recv_exact(sock, 8)
                assert hdr is not None
                _, ln, ptype, _ = struct.unpack("<IHBB", hdr)
                assert ptype == TCP_RSP_TYPE
                rsp = recv_exact(sock, ln)
                assert rsp is not None
                return rsp

            # 1) DAPP v1 client echoes padding -> gets negotiated window 2
            with socket.create_connection(("127.0.0.1", bridge.bound_port), timeout=2.0) as c:
                sz = xchg(c, b"\x00\xff")
                self.assertEqual(sz, b"\x00\x02\x00\x04DAPP\x01")
                cnt = xchg(c, b"\x00\xfeDAPP\x01")
                self.assertEqual(cnt, b"\x00\x01\x02")
            deadline = time.monotonic() + 1.0
            while bridge._client_state != "idle" and time.monotonic() < deadline:
                time.sleep(0.005)
            # 2) Legacy client does not echo padding -> stays at window 1
            with socket.create_connection(("127.0.0.1", bridge.bound_port), timeout=2.0) as c:
                sz = xchg(c, b"\x00\xff")
                self.assertEqual(sz, b"\x00\x02\x00\x04DAPP\x01")
                cnt = xchg(c, b"\x00\xfe")
                self.assertEqual(cnt, b"\x00\x01\x01")
        finally:
            bridge.stop()
            t.join(timeout=2.0)

        self.assertEqual(len(telemetry), 2)
        self.assertTrue(telemetry[0]["client_acked_dapp_v1"])
        self.assertEqual(telemetry[0]["offered_limit"], 2)
        self.assertEqual(telemetry[0]["final_packet_count"], 2)
        self.assertGreaterEqual(telemetry[0]["peak_inflight"], 1)
        self.assertFalse(telemetry[1]["client_acked_dapp_v1"])
        self.assertEqual(telemetry[1]["final_packet_count"], 1)

    def test_p21_openocd_flash_case_distinct_exec_ids_and_independent_readback(self):
        from types import SimpleNamespace
        from near_dap.openocd_bench import run_openocd_flash_case
        with tempfile.TemporaryDirectory() as td:
            elf_path = Path(td) / "fw.elf"
            elf_path.write_bytes(b"ELF-TEST-BYTES")
            elf_sha = hashlib.sha256(elf_path.read_bytes()).hexdigest().upper()
            profile = SimpleNamespace(
                elf_path=str(elf_path),
                elf_sha256=elf_sha,
                flash_base=0x08000000,
                flash_size=1024,
                flash_sha256="A" * 64,
            )
            fake_out = Mock(
                returncode=0,
                stdout="** Programming Finished **\n** Verified OK **\n"
                       "NEARDAP_SEG init_ms=10 erase_ms=20 write_ms=30 verify_ms=40 reset_ms=5 total_ms=105\n",
                stderr="",
            )
            rb_calls = []

            def fail_second_rb():
                rb_calls.append(1)
                return {"ok": len(rb_calls) == 1, "sha256": "A" * 64}

            res = run_openocd_flash_case(
                "openocd", profile, tcp_host="127.0.0.1", tcp_port=1234, swd_khz=8000,
                include_segmented=True, subprocess_runner=Mock(return_value=fake_out),
                verify_readback_fn=fail_second_rb,
            )
            self.assertNotEqual(res["execution_id"], res["segments_execution_id"])
            self.assertTrue(res["program_verify_ok"])
            self.assertTrue(res["independent_readback"]["ok"])
            self.assertFalse(res["segments_ok"])
            self.assertFalse(res["ok"])
            self.assertEqual(len(rb_calls), 2)

    def test_p22_stg1_and_host_sid_rejected_parsing_and_sustained_sweep(self):
        from near_dap.protocol import parse_stream_host_stats, parse_stream_target_stats
        from near_dap.stream_benchmark import run_sustained_zero_loss_sweep

        # 1) Legacy 64 B target stats parse without STG1, while 88 B STG1 exposes stage drops & credit wait us
        legacy_tgt = struct.pack("<BBBBHBB10I2Q", 2, 0, 0, 1, 9, 0xFF, 0, 100, 0, 10, 8, 6, 0, 5, 15, 10, 4, 1000, 2000)
        p_leg = parse_stream_target_stats(legacy_tgt)
        self.assertEqual(p_leg["batches_dropped_tx"], 6)
        self.assertNotIn("batches_dropped_ring", p_leg)

        stg1_tgt = legacy_tgt + b"STG1" + struct.pack("<5I", 1, 2, 3, 2850, 8)
        p_ext = parse_stream_target_stats(stg1_tgt)
        self.assertEqual(p_ext["batches_dropped_ring"], 1)
        self.assertEqual(p_ext["batches_dropped_tx_submit"], 2)
        self.assertEqual(p_ext["batches_dropped_preempt"], 3)
        self.assertEqual(p_ext["sle_credit_wait_us"], 2850)
        self.assertEqual(p_ext["sle_tx_submit_ok"], 8)

        # 2) Host stats expose sle_rx_sid_rejected at offset 28 without altering 48 B prefix
        host_raw = struct.pack("<BBH7I2Q", 0, 0, 9, 50, 25000, 0, 50, 0, 500, 13, 1000, 2000)
        p_host = parse_stream_host_stats(host_raw)
        self.assertEqual(p_host["sle_rx_sid_rejected"], 13)

        # 3) Sustainable zero-loss sweep binary-refines between highest pass & first fail, and certifies 3x verify
        def fake_runner(_backend, *, name, variables, sample_rate_hz, duration_s, **_kw):
            limit = 10000 if len(variables) == 1 else 2500
            return {
                "name": name,
                "requested_rate_hz": sample_rate_hz,
                "duration_s": duration_s,
                "zero_loss": sample_rate_hz <= limit,
            }

        sweep = run_sustained_zero_loss_sweep(
            Mock(wireless=True),
            single_var=[StreamVar(0x20000000, 4)],
            cont8_vars=[StreamVar(0x20000000 + 4 * i, 4) for i in range(8)],
            probe_duration_s=1.0,
            verify_repeats=3,
            verify_duration_s=2.0,
            refine_steps=3,
            runner=fake_runner,
        )
        p1 = sweep["profiles"]["1u32"]
        p8 = sweep["profiles"]["8u32_cont"]
        self.assertEqual(p1["verified_max_zero_loss_hz"], 10000)
        self.assertEqual(p1["adjacent_fail_hz"], 10500)
        self.assertEqual(len(p1["verification_runs"]), 3)
        self.assertEqual(p8["verified_max_zero_loss_hz"], 2500)
        self.assertEqual(len(p8["verification_runs"]), 3)

    def test_benchmark_paths_are_not_hardcoded_or_leaked(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ep_dir = root / "ep"
            (ep_dir / "src").mkdir(parents=True)
            (ep_dir / "src" / "nearDapSession.js").write_text("", encoding="utf-8")
            (ep_dir / "src" / "nearDapFlash.js").write_text("", encoding="utf-8")

            with patch.dict("os.environ", {}, clear=False):
                import os
                os.environ.pop("EMBERPROBE_DIR", None)
                self.assertIsNone(suite._discover_emberprobe_dir(None))
            with patch.dict("os.environ", {"EMBERPROBE_DIR": str(ep_dir)}, clear=False):
                self.assertEqual(suite._discover_emberprobe_dir(None), ep_dir.resolve())
            self.assertEqual(suite._discover_emberprobe_dir(str(ep_dir)), ep_dir.resolve())

            ev_manifest = root / "evidence" / "sle" / "readback-abc" / "manifest.json"
            rendered = suite.render_markdown_report(
                {
                    "generated_at": "2026-12-17",
                    "target": {"elf_name": "app.elf", "flash_size": 16, "flash_sha256": "A" * 64},
                    "modes": {
                        "sle": {
                            "flash_readback": {
                                "required": 1,
                                "verified": True,
                                "attempts": [
                                    {
                                        "status": "match",
                                        "actual_bytes": 16,
                                        "bytes": 16,
                                        "requested_pipeline": 1,
                                        "peak_pending": 1,
                                        "atomic": True,
                                        "KiB_per_s": 32.0,
                                        "actual_sha256": "A" * 64,
                                        "expected_sha256": "A" * 64,
                                        "manifest": str(ev_manifest),
                                    }
                                ],
                            }
                        }
                    },
                },
                report_dir=root,
            )
            self.assertIn("`evidence/sle/readback-abc/manifest.json`", rendered)
            self.assertNotIn(str(root), rendered)
