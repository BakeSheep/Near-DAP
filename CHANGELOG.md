# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added
- GNU GPLv3 (`LICENSE`), WS63 SDK Linking Exception (`LICENSE-EXCEPTION`), `NOTICE`, `SECURITY.md`, `CONTRIBUTING.md`, GitHub Issue/PR templates, and GitHub Actions CI workflow.
- Modular Python host package under `host/near_dap/` with `pyproject.toml` (`near-dap` and `near-dap-bench` CLI entry points), keeping backwards-compatible wrappers in `tools/`.
- Bilingual documentation (`README.md` in English, `README_zh.md` in Chinese) and `docs/protocol.md`.
- Security and concurrency hardening: bounded USB/IP `buf_len` validation, non-loopback bind warning, mutual exclusion between OpenOCD TCP bridge clients and USB/IP sessions, and graceful shutdown wait in `tools/start_virtual_dap.ps1`.

### Changed
- Adopted Fast-R4 for SWD reads. The firmware disables Turbo, adds four NOPs before sampling SWDIO and uses DS0 on SWCLK. The Wi-Fi host recognizes both the original and Fast-R4 firmware identifiers for transfer aborts.
- Expanded CMSIS-DAP transport packets to 1024 bytes on binary UART, SLE and TCP. USB/IP v2 retains its 512-byte bulk limit and HID retains 64-byte reports.
- Added circular UART RX DMA with interrupt fallback and an opt-in TCP bridge pipeline depth.
- Switched default USB VID/PID to the official `pid.codes` test range (`0x1209:0x0001`) pending dedicated PID registration upon public release.
- Moved prebuilt `.fwpkg` firmware distribution out of Git history to GitHub/Gitee Releases.
- Added Apache-2.0 Section 4(b) modification notices to modified Arm CMSIS-DAP files (`DAP.h`, `SW_DP.c`) and SPDX headers across project sources.
- Desensitized documentation, scripts, and test fixtures (removed personal paths, private LAN topology, and obsolete logs).

## [0.1.0] - 2026-12-04

### Added
- Unified E528H-WS63 Near-DAP firmware supporting automatic `HOST`/`TARGET` SLE role detection, NV role/peer MAC persistence (`0x5280`), wired SWD, SLE wireless SWD (`4M PHY`, `1.50 ms` interval, `1500B MTU/DLE`), and Wi-Fi 2.4 GHz CMSIS-DAP TCP with HMAC/DMAC low-latency TX controls.
- High-speed binary UART framed protocol (`CRC-16/CCITT`, 6-slot pipelining, idempotent retry cache, Go-Back-N ordering, auto-fallback to 115200 AT).
- Zero-dependency Windows USB/IP v1.1.1 virtual CMSIS-DAP v2 (WinUSB HS 512B + MS OS 2.0/1.0) and v1 (HID 64B) bridge with concurrent OpenOCD TCP bridge and Wi-Fi TCP pipelined backend.
- Automated protocol tests and Wi-Fi/serial/router benchmark tools.
