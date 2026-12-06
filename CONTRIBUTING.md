# Contributing to Near-DAP

Thank you for your interest in contributing to Near-DAP!

## Licensing

By submitting a contribution to this repository, you agree that your contribution is licensed under the **GNU General Public License v3.0 or later** (`GPL-3.0-or-later`) with the **WS63 SDK Linking Exception** (see [`LICENSE`](LICENSE) and [`LICENSE-EXCEPTION`](LICENSE-EXCEPTION)).

- Do **not** commit proprietary vendor binaries, prebuilt `.fwpkg` firmware packages, or personal environment paths/credentials.
- If modifying third-party code under `source/e528h_dap/cmsis_dap/`, retain Arm's original copyright and Apache-2.0 header and update the modification notice (per Apache-2.0 Section 4(b)) and [`NOTICE`](NOTICE).

## Development Setup

### Host Tooling (Python)

Near-DAP's host tooling uses **Python 3.8+ standard library only** (zero third-party runtime dependencies).

Run the automated protocol test suite from the repository root:

```powershell
python -m unittest discover -s tests -v
```

Optional: install in editable mode so the `near-dap` CLI is on your `PATH`:

```powershell
pip install -e .
```

### Firmware Build (WS63)

1. Clone the upstream WS63 FBB SDK (`https://gitcode.com/HiSpark/fbb_ws63`, verified commit noted in [`README.md`](README.md)).
2. Set `FBB_SDK_DIR` to `<fbb_ws63>/src` and `HISPARK_TOOL_PATH` to your HiSpark Studio Tools directory (or ensure `ninja` and `riscv32` GCC are on `PATH`).
3. Run `.\build.ps1`.

## Coding Conventions

- **Line endings & encoding**: UTF-8 (no BOM), `LF` line endings (`.editorconfig` / `.gitattributes`).
- **C firmware**: Follow `.clang-format`; add `SPDX-License-Identifier` headers to new files.
- **Python**: PEP 8, type annotations (`from __future__ import annotations`), standard library only; check with `ruff check host tests tools` if installed.
- **PowerShell**: Use `$ErrorActionPreference = 'Stop'`, strict parameter validation, and zero hardcoded personal paths.

## Pull Request Checklist

- [ ] Tests pass (`python -m unittest discover -s tests -v`).
- [ ] No personal paths, IPs, SSH aliases, COM-specific assumptions, or compiled artifacts committed.
- [ ] Documentation (`README.md`, `README_zh.md`, `docs/`) updated for user-facing changes.
- [ ] New files include GPLv3 SPDX license headers.
