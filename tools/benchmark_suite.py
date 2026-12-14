#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""CLI shim for the Near-DAP two-step unified batch benchmark suite."""

from __future__ import annotations

import pathlib
import sys

_HOST_DIR = pathlib.Path(__file__).resolve().parent.parent / "host"
if str(_HOST_DIR) not in sys.path:
    sys.path.insert(0, str(_HOST_DIR))

from near_dap.suite_benchmark import main  # noqa: E402

if __name__ == "__main__":
    raise SystemExit(main())
