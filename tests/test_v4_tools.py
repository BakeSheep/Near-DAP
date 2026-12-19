# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Exercise the v4 PowerShell commands against an in-memory serial port."""

from __future__ import annotations

import shutil
import subprocess
import unittest
from pathlib import Path


@unittest.skipUnless(shutil.which("pwsh"), "PowerShell 7 unavailable")
class PowerShellV4Tests(unittest.TestCase):
    def test_board_management_and_wifi_save(self):
        script = Path(__file__).with_name("v4_serial_tools.ps1")
        subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(script)], check=True, timeout=20)
