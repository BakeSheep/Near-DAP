# SPDX-License-Identifier: GPL-3.0-or-later
"""Regression checks for the WS63 production linker-map gate."""

import pathlib
import tempfile
import unittest

from firmware.check_firmware_artifacts import check_budget, parse_map


class FirmwareArtifactTests(unittest.TestCase):
    def metrics(self, free=1880, size=1506, extra="", obj="SW_DP.c.obj"):
        end = 0x150000 - free
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "firmware.map"
            path.write_text(
                " 0x14d040 __tcm_text_begin__ = .\n"
                f" {end:#x} __tcm_text_end__ = .\n"
                f" {end - 0x14D040:#x} __tcm_text_size__ = .\n"
                " .patch.text.on.itcm\n"
                f" 0x14d040 {size:#x} _fbb_project_main/libmain.a({obj})\n"
                f"{extra}\n",
                encoding="utf-8",
            )
            return parse_map(path, ["disabled_test"])

    def test_exact_budget_and_each_limit(self):
        self.assertEqual(check_budget(self.metrics()), [])
        self.assertTrue(check_budget(self.metrics(free=1879)))
        self.assertTrue(check_budget(self.metrics(size=1507)))
        self.assertTrue(check_budget(self.metrics(obj="other.c.obj")))

    def test_forbidden_symbols(self):
        for symbol in ("fake_clock_reset", "fake_osal_reset", "e528h_mock_serial_reset", "disabled_test"):
            with self.subTest(symbol=symbol):
                self.assertTrue(check_budget(self.metrics(extra=symbol)))

    def test_missing_linker_symbols_fail_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "empty.map"
            path.touch()
            with self.assertRaises(ValueError):
                parse_map(path, [])
