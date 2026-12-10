#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""CLI wrapper for ``near_dap.stream_benchmark``."""

from __future__ import annotations

import pathlib
import sys

_HOST_DIR = str(pathlib.Path(__file__).resolve().parent.parent / "host")
if _HOST_DIR not in sys.path:
    sys.path.insert(0, _HOST_DIR)

from near_dap.stream_benchmark import *  # noqa: E402, F403
from near_dap.stream_benchmark import main  # noqa: E402

if __name__ == "__main__":
    raise SystemExit(main())
