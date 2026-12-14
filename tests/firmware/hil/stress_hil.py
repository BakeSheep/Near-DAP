#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""CLI entrypoint for the Near-DAP wired and dual-board SLE HIL stress test suite."""

from __future__ import annotations

import pathlib
import sys

_HIL_DIR = pathlib.Path(__file__).resolve().parent
_REPO_ROOT = _HIL_DIR.parents[2]
_HOST_DIR = _REPO_ROOT / "host"

for _p in (str(_HOST_DIR), str(_HIL_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

from stress.runner import main  # noqa: E402

if __name__ == "__main__":
    raise SystemExit(main())
