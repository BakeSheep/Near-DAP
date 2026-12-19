# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""No serial device or pyserial installation required."""

import io
import tempfile
import unittest
from contextlib import ExitStack, redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from tools import benchmark_sle_power as power


class TestSlePower(unittest.TestCase):
    def setUp(self):
        self.args = SimpleNamespace(
            host="h",
            target="t",
            host_mac="112233445566",
            target_mac="776655443322",
            host_power="-6",
            target_power="DEFAULT",
            baud=921600,
            polls=1,
            seconds=1,
            sustained=None,
            trace_uart=False,
            air_seconds=None,
        )
        self.out = {"link": [], "captures": {}}
        self.boot = "3,6,3,3"
        self.low = "0,-6,3,3"
        self.ports = {}
        self.peers = {"h": self.args.target_mac, "t": "ANY"}
        self.levels = {"h": self.boot, "t": self.boot}
        self.commands = []
        self.owner = "NONE"
        stack = ExitStack()
        self.addCleanup(stack.close)
        stack.enter_context(redirect_stdout(io.StringIO()))
        stack.enter_context(patch.object(power.time, "sleep", self.sleep))
        stack.enter_context(patch.object(power, "Uart", self.uart))
        self.backend = stack.enter_context(patch.object(power, "SerialDapBackend")).return_value
        self.backend.last_status = {"peer_mac": self.args.target_mac}
        self.backend.query_status.return_value = dict(
            self.backend.last_status, host_ready=True, sle_rssi=-35, tx_phy="4M", mcs=10, conn_interval=12
        )
        self.backend._bin_command_active.return_value = (0, bytes([0, 250, 3, 3]))
        self.run = stack.enter_context(patch.object(power, "run_stream_case"))
        self.run.return_value = dict(
            valid_result=True,
            zero_loss=False,
            host_sle={"sle_rx_KiB_per_s": 180},
            target={"samples_dropped_overrun": 1},
            delivery_failures=[],
            control_ok=True,
        )

    def sleep(self, seconds):
        if self.ports and all(p.io.rts is True and p.io.dtr is True for p in self.ports.values()):
            self.levels.update(h=self.boot, t=self.boot)

    def uart(self, name):
        port = self.ports[name] = Mock()
        port.io.port = name
        port.io.baudrate = self.args.baud
        mac = self.args.host_mac if name == "h" else self.args.target_mac

        def at(cmd):
            self.commands.append((name, cmd))
            if cmd == "E5PWR=-6":
                self.levels[name] = self.low
            if cmd == "E5PWR=DEFAULT":
                self.levels[name] = self.boot
            return {
                "E5STAT?": f"SLE,{mac},0.4.0,50c7c49,ADV,NONE,{self.peers[name]},-47,OFF,0.0.0.0,0,0,{self.owner},C3FF,NONE",
                "E5VER?": f"0.4.0,4,1024,48,{self.owner},-47,C3FF,OFF,0,50c7c49",
                "E5PEER?": self.peers[name],
            }.get(cmd, self.levels[name])

        port.at.side_effect = at
        return port

    def test_reject_inconsistent_power(self):
        for value in ("0,-6,3,3", "3,-6,3,3", "3,6,1,3", "8,6,8,8", "3,6,4,3"):
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                power.verify_power(value, "DEFAULT", self.boot)

    def test_identity_checked_before_any_changes(self):
        self.peers["h"] = "ANY"
        with self.assertRaisesRegex(RuntimeError, "explicitly paired"):
            power.capture(self.args, self.out)
        self.assertFalse(any("=" in cmd for _, cmd in self.commands))
        self.run.assert_not_called()

    def test_hil_never_overwrites_an_unknown_initial_mode(self):
        from firmware.hil.stress import protocol_suite as hil

        suite = Mock()
        with patch.object(hil, "Win32SerialPort"), patch.object(hil, "ensure_at_mode", return_value=True), \
                patch.object(hil, "at_cmd", return_value=["ERROR"]) as at:
            hil.run_wired_protocol_suite("dummy", suite, Mock())
        self.assertFalse(suite.record.call_args.args[1])
        self.assertTrue(all(c.args[1].endswith("?") for c in at.call_args_list))

    def test_hil_restores_v4_mode_and_peer_after_interruption(self):
        from firmware.hil.stress import protocol_suite as hil

        sent = []
        snapshot = "+E5STAT:SLE,112233445566,0.4.0,sha,ADV,NONE,776655443322,0,OFF,0.0.0.0,0,0,NONE,C000,NONE"

        def command(_port, cmd, **kwargs):
            sent.append(cmd)
            if cmd == "AT+E5STAT?":
                return [snapshot if len(sent) < 7 else snapshot.replace("SLE", "IDLE").replace("776655443322", "ANY")]
            if cmd == "AT+E5PEER?":
                return ["+E5PEER:776655443322"]
            if cmd == "AT+E5ID=200":
                raise TimeoutError
            return ["OK"]

        with patch.object(hil, "Win32SerialPort"), patch.object(hil, "ensure_at_mode", return_value=True), \
                patch.object(hil, "at_cmd", side_effect=command), self.assertRaises(TimeoutError):
            hil.run_wired_protocol_suite("dummy", Mock(), Mock())
        self.assertEqual(sent[-2:], ["AT+E5PEER=776655443322", "AT+E5MODE=SLE"])

    def test_v4_status_checks_mode_and_identity(self):
        slot = self.uart("h")
        self.assertEqual(power.read_board(slot, self.args.host_mac)["link_state"], "ADV")
        self.assertEqual(self.commands, [("h", "E5STAT?")])
        with self.assertRaises(RuntimeError):
            power.read_board(slot, self.args.target_mac)
        slot.at.side_effect = None
        slot.at.return_value = "IDLE,112233445566,0.4.0,sha,OFF,NONE,ANY,0,OFF,0.0.0.0,0,0,NONE,C000,NONE"
        with self.assertRaises(RuntimeError):
            power.read_board(slot, self.args.host_mac)

    def test_busy_no_changes(self):
        self.owner = "SLE"
        with self.assertRaisesRegex(RuntimeError, "SWD"):
            power.capture(self.args, self.out)
        self.assertFalse(any("=" in cmd for _, cmd in self.commands))

    def test_signed_readback_synthetic_only_restores(self):
        self.args.sustained = 3000
        power.capture(self.args, self.out)
        self.assertEqual(self.out["host"]["after"], self.low)
        self.assertEqual(self.out["host"]["restored"], self.boot)
        self.assertEqual(self.out["target"]["restored"], self.boot)
        self.assertEqual([c.kwargs["sample_rate_hz"] for c in self.run.call_args_list], [400, 4000, 3000])
        self.assertTrue(all(c.kwargs["synthetic"] for c in self.run.call_args_list))
        self.assertEqual([c.kwargs["host_sink_only"] for c in self.run.call_args_list], [False, True, True])
        self.assertTrue(self.out["closed"])
        for port in self.ports.values():
            port.io.close.assert_called_once()

    def test_long_air_duration_only_overrides_stress(self):
        self.args.air_seconds = 45
        power.capture(self.args, self.out)
        self.assertEqual([c.kwargs["duration_s"] for c in self.run.call_args_list], [1, 45])

    def test_stale_controller_level_invalidates_result(self):
        self.backend._bin_command_active.return_value = (0, bytes([3, 6, 3, 3]))
        with self.assertRaisesRegex(RuntimeError, "power changed"):
            power.capture(self.args, self.out)
        self.assertEqual(self.out["host"]["restored"], self.boot)

    def test_partial_trace_is_saved_on_timeout(self):
        self.args.trace_uart = True

        def timeout(*args, **kwargs):
            self.ports["h"].trace.extend(b"partial")
            raise TimeoutError("START failed")

        self.run.side_effect = timeout
        with tempfile.TemporaryDirectory() as folder:
            self.args.out = Path(folder) / "session.json"
            with self.assertRaisesRegex(TimeoutError, "START failed"):
                power.capture(self.args, self.out)
            self.assertEqual(self.out["incomplete_case"]["name"], "steady")
            self.assertEqual(self.args.out.with_suffix(".uart").read_bytes(), b"partial")
            self.assertEqual(self.out["target"]["restored"], self.boot)

    def test_stop_error_also_restores(self):
        self.run.return_value["control_ok"] = False
        with self.assertRaisesRegex(RuntimeError, "Unconfirmed"):
            power.capture(self.args, self.out)
        self.assertEqual(self.run.call_count, 1)
        self.backend.close.assert_called_once()
        self.assertEqual(self.out["host"]["restored"], self.boot)
