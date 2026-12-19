# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.4.0] - 2026-12-20

### Breaking Changes
- **Protocol v4 & EmberProbe compatibility**: **EmberProbe no longer supports legacy Near-DAP firmware (`v0.3.x` and earlier)** and requires upgrading probes to `v0.4.0` (for dual-board SLE, upgrade both boards together).
- **Unified 4-mode control plane (`proto=4`)**: Replaced legacy `AT+E5ROLE` and binary `SET_ROLE` (`0x04`, now retired) with explicit `IDLE` / `WIRED` / `SLE` / `WIFI` modes via `AT+E5MODE`, `BIN_CMD_SET_MODE` (`0x12`), and atomic status snapshots (`AT+E5STAT?` + 58-byte binary status payload). Blank/newly flashed boards boot into `IDLE` by default; switch both boards to `SLE` before dual-board wireless debugging.
- **Open LAN Wi-Fi TCP access**: Removed the legacy single-client IPv4 allowlist on TCP/UDP port `4441` (all LAN hosts can access the probe when Wi-Fi mode is active; see `SECURITY.md`).

### Added
- **Symmetric role-free SLE (`E528H_FEAT_SYMMETRIC_SLE`)**: Eliminated Host/Target role configuration—both boards run identical SSAP Server+Client firmware with MAC-based tie-breaking and bidirectional CMSIS-DAP / streaming transport over a persistent link, backed by NV Key `0x5280` v2 (with automatic migration from v1 records) and unified `AT+E5PEER=UNPAIR`.
- **Wi-Fi mDNS & LAN discovery (`transport/wifi_mdns.c`)**: Added RFC 6762 mDNS advertising/answering (`_neardap._tcp.local` / `neardap-<mac6>.local`), staggered UDP `4441` LAN discovery announcements, direct TCP `STATUS_REQ` (`Type=6`) cross-subnet probing, explicit `OPEN`/`OWE` AP support, and `>= 2.5 s` idle single-client handover.
- **Onboard `BOOT` button failsafe (`services/boot_button.c`)**: Long-pressing `BOOT` (`GPIO_03`) for `1.5 s` stops active SWD/streaming/binary sessions, powers down active radios, persists `IDLE` mode, and flashes white to confirm.
- **Session profiles & fault-isolated streaming**: Added `NEW_SESSION` profile selection (`FLASH` / `DEBUG_RTT` / `STREAM`) with firmware-reported `recommended_pipeline`, `STREAM_FLAG_AUTO_MAX_RATE`, per-slot `STREAM_FLAG_ISOLATE_FAULT` (with `faulted_var_mask` trailer), and extended 96-byte `STG2` stream diagnostics.
- **Expanded v4 test coverage**: Added host C unit tests (`test_boot_button`, `test_status_payload`, `test_wifi_mdns`), PowerShell/Python v4 tool tests (`test_v4_tools.py`, `v4_serial_tools.ps1`), and updated HIL stress suites.

### Changed
- **Mode-colored WS2812 status LEDs**: Updated steady indicator colors to match the 4-mode model (`IDLE` green, `WIRED` cyan, `SLE` blue, `WIFI` amber; brighter on active SWD/streaming, red on fault).
- **Host tooling, Web Flasher & docs**: Updated `near-dap` (`0.4.0`) backends/CLI/benchmark tools, PowerShell helper scripts, Web Flasher (`AT+E5STAT?` detection), `README.md`, `SECURITY.md`, `docs/protocol.md`, and `docs/firmware-architecture.md` for Near-DAP v4.

## [0.3.1] - 2026-12-17

### Added
- **Inline stream memory batch op & STICKYERR checks**: Added `STREAM_SUBCMD_MEM_OP` batch support (`E528H_FEAT_STREAM_MEM_BATCH`) with STICKYERR fault verification during active streaming.
- **Negotiated SLE Host RX DMA & DAPP v1 TCP pipelining**: Added Host UART0 RX DMA capability negotiation (`E528H_FEAT_SLE_RX_DMA`) and RSSI-gated DAPP v1 multi-request pipelining (`win=1..3`) in `OpenOcdTcpBridge`, significantly accelerating SLE Flash programming and 64 KiB SRAM transfers.
- **Stream stage diagnostics (`STG1` / `IDX1`) & sustainable sweep**: Extended target/host stream statistics with per-stage drop counters (ring / TX submit / preempt), credit-wait microseconds, and SID-rejected counts, plus automated 3×45 s zero-loss sustainable frequency sweep and independent read-only Flash SHA-256 readback verification (`manifest.json` + raw dump).
- **Opt-in RF lab TX-power tooling (`E528H_RF_LAB=1`)**: Added compile-time opt-in TX-power test commands (`source/e528h_dap/services/rf_lab.c`, `tools/benchmark_sle_power.py`, `docs/sle-rf-lab.md`), excluded from production firmware builds and verified by `check_firmware_artifacts.py`.

### Changed
- **SLE adaptive rate policy & weak-signal resilience**: Hardened `link_policy` to prevent spurious idle/overload downshifts, adopted WS63-compatible Tier 1 (`4M / MCS6 / 4:1` pilot) and Tier 2 (`2M / MCS6 / 16:1`), added explicit Flash adaptive-rate freeze (`STREAM_HOST_CTRL op=4`), and restored `4M / MCS10` cleanly after `STREAM_STOP`.
- **Session teardown, parameter confirmation & retry safety**: Separated clean `AUTO_ATTACH` stream exit from dirty session restarts, serialized SLE interval/PHY update confirmation in `sle_state`, aligned BIN inflight/reply/dedup deadlines with stream drain budgets, restricted blind retries to read-only operations, and hardened Win32 serial RX `OVERLAPPED` waits.
- **Zero-jitter WS2812 LED states**: Refactored onboard RGB status LEDs to direct solid states during SWD/streaming activity to eliminate interrupt-mask jitter, and synced the Web Flasher UI.
- **Benchmark suite hygiene & latest report**: Removed hardcoded EmberProbe worktree paths and absolute local paths from generated benchmark Markdown/JSON outputs (supporting `--emberprobe-dir` / `EMBERPROBE_DIR` and `--openocd` / `OPENOCD_BIN`), added CI personal-path guards, and updated `docs/benchmark-report.md` and `README.md` with the latest USB wired, near-range SLE, and 5 m through-wall SLE measurements.

## [0.3.0] - 2026-12-14

### Added
- **Unified 48-slot autonomous SWD streaming** across USB wired UART, dual-board SLE wireless, and single-board Wi-Fi TCP (`TIMER_2` hardware timer, `delta16` timestamps, contiguous SRAM burst coalescing, inline `STREAM_SUBCMD_MEM_OP` live read/write, target-reset auto-recovery, and configurable keepalive auto-stop).
- **Web Flasher (`web/`)** with Web Serial flashing, full/upgrade `.fwpkg` verification, WebGL2 3D board view, and automated GitHub Pages deployment.
- **Modular firmware architecture (`docs/firmware-architecture.md`)** splitting `board/`, `core/` (unified SWD/session arbiter), `protocol/` (AT, binary framing, CMSIS-DAP request validation), `services/` (identify & service extension contract), `stream/` (read-plan, TX queue, sampler), and `transport/` (link policy, UART0, SLE state, Wi-Fi session).
- **Automated firmware verification**: 14 host C unit test suites under `tests/firmware/` (built and run in CI on Linux with sanitizers and Windows), production linker-map ITCM budget & test-symbol guard (`tests/firmware/check_firmware_artifacts.py`), and opt-in HIL stress suites (`tests/firmware/hil/`).
- **Unified 3-mode benchmark suite** (`tools/benchmark_suite.py` / `near-dap-suite`, `tools/benchmark_router_suite.lua`, `tools/emberprobe_bench_helper.cjs`) and latest 3-mode real-board benchmark report ([`docs/benchmark-report.md`](docs/benchmark-report.md)).
- **Modular Python host package** under `host/near_dap/` with `pyproject.toml` (`near-dap` and `near-dap-suite` CLI entry points), plus open-source governance files (`LICENSE`, `LICENSE-EXCEPTION`, `NOTICE`, `SECURITY.md`, `CONTRIBUTING.md`, GitHub workflows, and issue/PR templates).
- **UX & diagnostics**: WS2812 RGB status/activity LED, `AT+E5ID` / `BIN_CMD_IDENTIFY` board locator, `AT+E5SCAN` / `BIN_CMD_SCAN` active SLE target discovery, `AT+E5VER?` telemetry with embedded build SHA, allowlist-gated Wi-Fi LAN UDP discovery, optional NV-saved Wi-Fi auto-reconnect (`0x5281`), and automatic UART0 115200 AT self-recovery.

### Changed
- **SWD & CMSIS-DAP reliability**: Adopted **Fast-R4** SWD timing (ITCM fast paths, Turbo disabled, 4-NOP read sample delay), enforced `>= 2` trailing idle cycles on SWD writes for ADIv5 SW-DP v2 targets (e.g., STM32H7), added SWD protocol-error line-reset recovery in the stream sampler, bounded `DAP_SWD_Sequence` aborts without partial captures, and validated all CMSIS-DAP request capacities (`dap_validate`).
- **RTOS task & transport hardening**: Consolidated firmware from 12 to **10 resident RTOS tasks (64 KiB total stack)** to stay well inside LiteOS's 28-TCB budget during concurrent Wi-Fi + SLE operation; switched UART0 RX to IRQ ring and gated UART0 TX DMA off during wired debug/local streaming; hardened Win32 serial DCB configuration and partial-frame timeout recovery.
- **SLE & Wi-Fi transport stability**: Expanded CMSIS-DAP packets to **1024 bytes** on binary UART, SLE, and TCP (USB/IP v2 stays 512 B, HID 64 B); added SLE TX credit yield guard, synchronized stream interval boost/restore (`1.50 ms <-> 4.00 ms`) with `conn_param_updated` reapply, MTU-clamped SLE stream batch limits, and Wi-Fi STA power-management disable (`wifi_sta_set_pm(0)`) alongside low-latency HMAC/DMAC controls.
- **Security & concurrency**: Enforced Wi-Fi WPA2/WPA3 security whitelist (rejecting `OPEN`/`WEP`/`WPA1`), preserved SLE NV bonds across transient errors, bounded USB/IP `buf_len` and queue caps, enforced mutual exclusion between OpenOCD TCP bridge and USB/IP sessions, and serialized SLE reply generation checks against `NEW_SESSION`.
- **Distribution & packaging**: Switched default USB VID/PID to the `pid.codes` test range (`0x1209:0x0001`), moved prebuilt `.fwpkg` release packages to GitHub Releases with `SHA256SUMS.txt`, and documented Apache-2.0 Section 4(b) notices across modified CMSIS-DAP files and `NOTICE`.

### Removed
- Removed superseded single-mode benchmark reports (`docs/sle-benchmark-2026-12-10.md`) and legacy standalone benchmark CLI shims (`tools/benchmark_dap.py`, `tools/benchmark_stream.py`, `tools/benchmark_dap_router.lua`) in favor of the unified 3-mode `benchmark_suite.py` (`near-dap-suite`).

## [0.1.0] - 2026-12-04

### Added
- Unified E528H-WS63 Near-DAP firmware supporting automatic `HOST`/`TARGET` SLE role detection, NV role/peer MAC persistence (`0x5280`), wired SWD, SLE wireless SWD (`4M PHY`, `1.50 ms` interval, `1500B MTU/DLE`), and Wi-Fi 2.4 GHz CMSIS-DAP TCP with HMAC/DMAC low-latency TX controls.
- High-speed binary UART framed protocol (`CRC-16/CCITT`, 6-slot pipelining, idempotent retry cache, Go-Back-N ordering, auto-fallback to 115200 AT).
- Zero-dependency Windows USB/IP v1.1.1 virtual CMSIS-DAP v2 (WinUSB HS 512B + MS OS 2.0/1.0) and v1 (HID 64B) bridge with concurrent OpenOCD TCP bridge and Wi-Fi TCP pipelined backend.
- Automated protocol tests and Wi-Fi/serial/router benchmark tools.
