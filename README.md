# Near-DAP · Wireless NearLink (SLE) & Wi-Fi CMSIS-DAP Probe for E528H-WS63

**English** | [简体中文](README_zh.md)

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![CMSIS-DAP](https://img.shields.io/badge/CMSIS--DAP-v2.1.2-brightgreen.svg)](source/e528h_dap/cmsis_dap/LICENSE)
[![Python](https://img.shields.io/badge/Python-3.8%2B%20stdlib%20only-informational.svg)](pyproject.toml)

**Near-DAP** turns one or two **E528H-WS63** boards (running a **single unified firmware**) into a high-speed wireless **NearLink (SLE)**, **Wi-Fi**, or **wired** **CMSIS-DAP v2/v1** SWD debug probe — enumerated natively as a standard **USB CMSIS-DAP** device on Windows via a zero-dependency Python **USB/IP v1.1.1** server (`usbip-win2`), with simultaneous **OpenOCD TCP** bridge support.

```mermaid
flowchart LR
    IDE["Keil / OpenOCD / pyOCD / probe-rs / EmberProbe"]
    subgraph Host["Host PC (host/near_dap)"]
        USBIP["Virtual USB CMSIS-DAP v2/v1\n(USB/IP 127.0.0.1:3240 + usbip-win2)"]
        TCP["OpenOCD TCP Bridge\n(127.0.0.1:4441)"]
    end
    HBoard["Host E528H-WS63\n(CH330N UART 921600/2M Binary)"]
    TBoard["Target E528H-WS63\n(Unified Firmware)"]
    MCU["Target MCU\n(SWD: SWCLK / SWDIO / GND)"]

    IDE -->|WinUSB Bulk 512B / HID 64B| USBIP
    IDE -->|CMSIS-DAP TCP| TCP
    USBIP -->|USB Serial| HBoard
    TCP -->|USB Serial| HBoard
    HBoard <-->|"SLE 4M PHY / 1.50 ms / 1500B MTU\n(Encrypted SSAP)"| TBoard
    USBIP -.->|"Wi-Fi 2.4 GHz TCP :4441\n(Single-Board Mode)"| TBoard
    TBoard <-->|SWD 3.3V| MCU
```

---

## Highlights

- **Single Unified Firmware, Zero-Config Auto Role**: Flash the same `e528h-near-dap.fwpkg` onto both E528H-WS63 boards. Boards boot as `TARGET` advertising the Near-DAP SLE service; connecting the host bridge automatically promotes the PC-side board to `HOST` and links to the peer. Roles and pinned peer MAC addresses can also be persisted in WS63 NV (`0x5280`).
- **High-Throughput Pipelined Wireless SWD**:
  - Full-duplex Win32 `FILE_FLAG_OVERLAPPED` serial I/O with auto-upgraded binary UART framing (`AT+E5BIN=921600`, `CRC-16/CCITT`, 25 ms truncation resync, 8-slot `(type, seq)` idempotent cache, Go-Back-N ordering, automatic fallback to legacy 115200 AT).
  - SLE wireless link automatically negotiates `MTU 1500`, `DLE 1500`, `4M PHY / MCS 10`, `1.50 ms` (`0x0C`) zero-latency interval, and hardware TX credit flow control.
  - `512 B × 6` pipelined CMSIS-DAP v2 transfers — measured on STM32H750 over SLE up to **627 Hz** variable sampling (**618 Hz** over USB/IP v2), **81.99 KiB/s** 508 B block reads, and **78.41 KiB/s** 504 B block writes.
  - **Onboard Autonomous Hardware-Timer Streaming (SLE, Wi-Fi, & Wired)**: Target WS63 samples up to **32** variables directly from SRAM using dedicated `TIMER_2` (`13–17 µs` per single-variable SWD read) and streams timestamped `1200–1360 B` batches over SLE 4M + 2 Mbps UART, Wi-Fi TCP (`:4441`), or **wired 2 Mbps USB-UART** (`BIN_CMD_STREAM_CTRL_WIRED` and dual-mode `127.0.0.1:4441` TCP bridge), while preserving full OpenOCD compatibility (USB/IP, TCP, and legacy AT).
- **Native USB Enumeration on Windows Without Hardware USB**: Because WS63 has no USB peripheral (Type-C is wired to a CH330N USB-UART bridge), `near-dap` implements a pure-stdlib USB/IP v1.1.1 server exposing **CMSIS-DAP v2 High-Speed 512 B WinUSB** (with Microsoft OS 2.0/1.0 descriptors) or **CMSIS-DAP v1 64 B HID** via the Microsoft-signed [`usbip-win2`](https://github.com/vadimgrn/usbip-win2) driver.
- **Single-Board Wi-Fi DAP Mode**: Connect a single target-side E528H-WS63 to a trusted 2.4 GHz WPA2-PSK LAN (RAM-only credentials, single-client IPv4 allowlist, HMAC/DMAC low-latency TX controls) and attach it either via OpenOCD TCP or as a virtual USB CMSIS-DAP v2 probe (`--wifi-host`).

---

## Platform & Environment Compatibility

| Component | Windows 10/11 | Linux / macOS | Notes |
| --- | :---: | :---: | --- |
| Virtual USB/IP via USB Serial (SLE / Wired) | ✅ | ❌ | Uses Win32 `Kernel32`/`WinMM` overlapped serial + `usbip-win2` |
| Wi-Fi DAP (`--wifi-host`, OpenOCD TCP, `benchmark`) | ✅ | ✅ | Pure Python 3.8+ standard library (Linux `usbip` vhci also supported) |
| Firmware Build (`build.ps1` + `fbb_ws63`) | ✅ | ⚠️ | `build.ps1` targets Windows HiSpark Tools; SDK CMake supports Linux manually |
| Unit Tests (`tests/test_dap_usbip.py`) | ✅ | ✅ | Zero third-party dependencies, runs in < 1 s |

---

## Repository Layout

| Path | Description |
| --- | --- |
| [`source/e528h_dap/`](source/e528h_dap/) | Unified WS63 firmware (AT/binary UART, SLE transport, Wi-Fi TCP DAP, SWD GPIO, Arm CMSIS-DAP v2.1.2) |
| [`CMakeLists.txt`](CMakeLists.txt), [`main/CMakeLists.txt`](main/CMakeLists.txt), [`fbb-project.toml`](fbb-project.toml), [`build.ps1`](build.ps1) | Out-of-tree WS63 FBB project definition and Windows build script |
| [`host/near_dap/`](host/near_dap/) | Modular zero-dependency Python host package (USB/IP server, OpenOCD TCP bridge, serial/Wi-Fi backends, benchmark) |
| [`tools/`](tools/) | Backwards-compatible CLI shims (`dap_usbip.py`, `benchmark_dap.py`), PowerShell launchers, OpenOCD `.cfg` files, OpenWrt Lua benchmark |
| [`tests/`](tests/) | Automated protocol, descriptor, security, and concurrency unit tests |
| [`docs/`](docs/) | [Wire & AT protocol spec](docs/protocol.md) and [Wi-Fi latency analysis](docs/wifi-latency-analysis.md) |
| [`pyproject.toml`](pyproject.toml) | Python package metadata (`near-dap` and `near-dap-bench` CLI entry points) |

---

## Hardware Wiring (Target E528H-WS63 ↔ MCU)

| Target E528H-WS63 | Target MCU (SWD, 3.3 V) |
| --- | --- |
| `IO12` (`GPIO12`) | `SWCLK` |
| `RX1` (`GPIO16`) | `SWDIO` |
| `GND` | `GND` |

With USB-C at the bottom, the highlighted pins are the fifth through seventh holes from the top on the right edge. `GND` sits directly above `IO12`.

![E528H-WS63 front view with GND, IO12 for SWCLK, and RX1 for SWDIO marked on the right edge](docs/images/e528h-ws63-swd-pinout.png)

Leave `TX1`, the hole directly below `RX1`, unconnected. The Near-DAP application puts `TX1` in high-impedance input mode and disables UART1 logging on the header. An externally driven voltage can still backfeed the board while it is powered off.

> Power the target E528H-WS63 and target MCU separately (3.3 V logic levels). This 3-pin hookup does not connect `NRST` (`reset_config none`).

---

## Firmware Installation

Prebuilt firmware packages (`e528h-near-dap.fwpkg` + `SHA256SUMS.txt`) are published on the repository's **Releases** page rather than tracked in Git. You can also [build from source](#building-from-source) (`build/unified/e528h-near-dap.fwpkg`).

Flash the **same** `e528h-near-dap.fwpkg` onto both E528H-WS63 boards using **HiSpark BurnTool** (included with HiSpark Studio Tools):
1. Select chip `WS63` and connect one board at a time to identify its COM port.
2. Enable `Auto burn` and `Auto disconnect`, set baud rate `115200` and `Force Read Time` to `10 ms`.
3. Click `Connect`, press `RST` on the E528H board, and wait for `All images burn successfully`.
4. Close BurnTool before starting the host bridge so the COM port is released.

### Web Flasher (GitHub Pages)

Open this repository's GitHub Pages site in desktop Chrome or Edge. Select the release firmware or a local `e528h-near-dap.fwpkg` and choose the board's USB serial port. The page tries a software reset when it identifies a running Near-DAP firmware. Keep the page in the foreground and press `RST` when prompted to enter download mode. The web flasher supports E528H-WS63 boards with compatible boot partitions. A blank or fully erased board needs the matching full firmware package installed with the official tool first.

The flasher connects and loads LoaderBoot at `115200` baud. It then tests rates starting at `2000000` and steps down if the board fails to respond. If reopening the port resets the board, the flasher reloads LoaderBoot and finishes at `115200`. The progress view shows the baud rate in use.

To deploy, select **GitHub Actions** in the repository's **Settings → Pages**, then run **Deploy Near-DAP Web Flasher** from the default branch. The workflow verifies `e528h-near-dap.fwpkg` against `SHA256SUMS.txt` from the latest stable Release and serves the verified package alongside the page. Publishing a stable Release triggers a refresh. Local file selection remains available when the release assets are missing.

On Windows, the local flasher can change baud rates on the open COM port and avoid the automatic reset that some USB serial adapters trigger when the browser reopens the port. Run the command from the repository root, use your board's COM port, and open the [local flasher](http://127.0.0.1:8000/).

```powershell
python .\tools\serve_web_flasher.py --serial-port COM17
```

---

## Usage

SWD priority on the same board is **wired > SLE > Wi-Fi**. A higher-priority session takes over after the current SWD command finishes or the lower-priority stream stops. Reconnect the debugger or restart sampling when returning to a preempted session. The board identifies wired mode from local SWD traffic on the serial port.

The onboard WS2812 is green for wired, blue for SLE, and amber for Wi-Fi. It stays steady while idle, blinks at about 1 Hz for regular CMSIS-DAP activity, and blinks at about 4 Hz for native EmberProbe requests carrying the backend flag and for autonomous streaming.

### Mode 1: Virtual USB CMSIS-DAP on Windows (Recommended)

1. **Install `usbip-win2` once** (Microsoft-signed driver; no Secure Boot changes needed):
   ```powershell
   winget install vadimgrn.usbip-win2
   ```
   Or download an installer from [vadimgrn/usbip-win2 Releases](https://github.com/vadimgrn/usbip-win2/releases).

2. **Start and attach the virtual probe** (replace `COMx` with your PC-side E528H port):
   ```powershell
   .\tools\start_virtual_dap.ps1 -Port COMx
   ```
   This automatically promotes the local board to `HOST`, upgrades UART to `921600` binary mode, starts USB/IP (`127.0.0.1:3240`) + OpenOCD TCP (`127.0.0.1:4441`), and attaches `busid 1-1` via `usbip.exe`.

3. **Connect any standard debugger** (Keil MDK, OpenOCD, pyOCD, probe-rs, EmberProbe):
   ```powershell
   openocd -f .\tools\e528h-cmsis-dap-usb.cfg -f target/stm32h7x.cfg
   ```

Useful flags:
- Legacy CMSIS-DAP v1 (64 B HID): `.\tools\start_virtual_dap.ps1 -Port COMx -Protocol hid`
- Single-board wired SWD (2 Mbps default, serving both OpenOCD USB/IP + TCP and autonomous streaming on `127.0.0.1:4441`): `.\tools\start_virtual_dap.ps1 -Port COMx -Wired`
- Wired autonomous streaming benchmark: `python .\tools\benchmark_stream.py --port COMx --wired` (or via running local bridge: `python .\tools\benchmark_stream.py --tcp-host 127.0.0.1 --tcp-port 4441`)
- Custom baud / SLE interval / peer pinning (`0x0C` = `1.50 ms`, `0x10` = `2.00 ms`, `-HighBaud 0` for legacy 115200 AT):
  ```powershell
  .\tools\start_virtual_dap.ps1 -Port COMx -HighBaud 921600 -SleInterval 0x0C -Peer <TARGET_MAC> -PeerSave
  ```
- Press `Ctrl+C` to detach the virtual USB device, restore 115200 AT mode, and release target SWD pins.

> **USB VID/PID Note**: Until a dedicated `pid.codes` Product ID is assigned after public release, Near-DAP defaults to the official `pid.codes` test range **`VID=0x1209 / PID=0x0001`** (configurable via `--vid` / `--pid`). Do not ship commercial hardware using test PIDs.

---

### Mode 2: Single-Board Wi-Fi DAP (USB/IP v2 or OpenOCD TCP)

Connect the target-side E528H-WS63 to your PC via USB to provision volatile 2.4 GHz WPA2-PSK credentials (see [SECURITY.md](SECURITY.md) regarding plaintext TCP on trusted LANs):

```powershell
# Replace COMx and <pc-lan-ipv4> with your serial port and client IPv4
$probe = .\tools\configure_wifi_dap.ps1 -Port COMx -ClientIPv4 <pc-lan-ipv4>
$probe
```

Once `READY`, choose either option:
- **Enumerate as a Windows USB CMSIS-DAP v2 probe (with 6-deep TCP pipelining)**:
  ```powershell
  .\tools\start_virtual_dap.ps1 -WifiHost $probe.IPv4
  ```
- **Connect directly with an OpenOCD build that supports `cmsis-dap tcp`**:
  ```powershell
  openocd -f .\tools\e528h-cmsis-dap-tcp.cfg -c "cmsis-dap tcp host $($probe.IPv4)" -f target/stm32h7x.cfg
  ```

Query status or stop Wi-Fi DAP. The stop command clears Near-DAP's configured key. See [SECURITY.md](SECURITY.md) for the lifetime of other RAM copies.

```powershell
.\tools\configure_wifi_dap.ps1 -Port COMx -Action Status
.\tools\configure_wifi_dap.ps1 -Port COMx -Action Stop
```

Run throughput benchmarks (single request or 6-request pipelined batches):

```powershell
python .\tools\benchmark_dap.py --host $probe.IPv4 --swd-khz 1000 --samples 200
python .\tools\benchmark_dap.py --host $probe.IPv4 --swd-khz 1000 --samples 200 --window 6
```

If tunnelling via SSH through an OpenWrt router, use a non-interactive remote session (`ssh -T -L 127.0.0.1:4442:<probe-ip>:4441 <router-host> 'cat >/dev/null'`) to avoid the ~30 ms inter-packet delay observed with `ssh -N` on Windows. See [docs/wifi-latency-analysis.md](docs/wifi-latency-analysis.md).

---

### Mode 3: Role Management & Legacy OpenOCD TCP Bridge

With three or more boards nearby, read each board's `LOCAL_MAC` with `-RoleAction Status` (`AT+E5ROLE?`), then configure **mutual peer pinning**: pin the host to `<TARGET_MAC>` (`-Peer <TARGET_MAC> -PeerSave` or `AT+E5PEER=<TARGET_MAC>,SAVE`) and pin the target to `<HOST_MAC>` (`-RoleAction PeerSet -Peer <HOST_MAC> -PeerSave`). A pinned target advertises its allowed host and rejects incoming connections from other hosts. You can also list recently discovered targets with `-RoleAction Scan` (`AT+E5SCAN?`).

```powershell
# Query current role, link state, and MAC addresses
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Status

# Persist role in NV (0x5280) or restore AUTO
.\tools\dap_bridge.ps1 -Port COMx -RoleAction HostSave
.\tools\dap_bridge.ps1 -Port COMy -RoleAction TargetSave
.\tools\dap_bridge.ps1 -Port COMx -RoleAction AutoSave

# Mutual peer pinning for 3+ board environments (HOST <-> TARGET)
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerSet -Peer <TARGET_MAC> -PeerSave
.\tools\dap_bridge.ps1 -Port COMy -RoleAction PeerSet -Peer <HOST_MAC> -PeerSave
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerStatus
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerAnySave

# List nearby Near-DAP targets seen by a HOST board
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Scan

# Clear SLE pairings
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Unpair

# Standalone legacy 115200 AT TCP bridge & target DPIDR check
.\tools\dap_bridge.ps1 -Port COMx -Wireless -CheckTarget -SpeedKHz 100
.\tools\dap_bridge.ps1 -Port COMx -Wireless
```

For full AT and binary frame specifications, see [docs/protocol.md](docs/protocol.md).

---

## Building from Source

### Prerequisites
- **WS63 FBB SDK** with out-of-tree project support: [`https://gitcode.com/HiSpark/fbb_ws63`](https://gitcode.com/HiSpark/fbb_ws63)
  - Verified SDK commit: `aef5aca168ea0c067729dc66277c740827dd04c9` (2026-11-24)
  - Note: [`source/e528h_dap/e528h_dap_wifi.c`](source/e528h_dap/e528h_dap_wifi.c) uses `_Static_assert`-checked WS63 HMAC/DMAC low-latency TX hooks (`hwifi_set_amsdu_tx_active`, `hmac_register_netbuf_hook`) and [`e528h_dap_sle.c`](source/e528h_dap/e528h_dap_sle.c) queries `gle_tx_acb_data_num_get`. Pin to the verified SDK commit if upstream internal ABIs change.
- **HiSpark Studio Tools** (RISC-V GCC + Ninja + Python) or equivalent `riscv32` toolchain + CMake + Ninja on `PATH`.

### Build Command

Place `fbb_ws63` beside this repo (or set `$env:FBB_SDK_DIR` / `-SdkDir`), set `$env:HISPARK_TOOL_PATH` if HiSpark Tools are installed in a custom location, and run:

```powershell
.\build.ps1
# Or with explicit paths:
.\build.ps1 -SdkDir C:\path\to\fbb_ws63\src -HiSparkToolPath C:\path\to\HiSparkStudioTools
```

Output firmware: `build\unified\e528h-near-dap.fwpkg`.

---

## Testing & Optional Package Install

Run the offline protocol, descriptor, security, and concurrency test suite (no hardware required):

```powershell
python -m unittest discover -s tests -v
```

Optionally install the host package in editable mode to expose `near-dap` and `near-dap-bench` CLI commands:

```powershell
pip install --no-build-isolation --no-deps -e .
near-dap --mock --verbose
```

---

## Security

Near-DAP is intended for local loopback and trusted private development networks. See [SECURITY.md](SECURITY.md) for the threat model and private vulnerability reporting instructions.

---

## License & Third-Party Notices

- **Near-DAP** is licensed under the **GNU General Public License v3.0 or later** ([`LICENSE`](LICENSE)), with the **WS63 SDK Linking Exception** under GPLv3 Section 7 ([`LICENSE-EXCEPTION`](LICENSE-EXCEPTION)).
- **Arm CMSIS-DAP v2.1.2** under [`source/e528h_dap/cmsis_dap/`](source/e528h_dap/cmsis_dap/) is Copyright © 2013–2022 ARM Limited and licensed under **Apache License 2.0** ([`source/e528h_dap/cmsis_dap/LICENSE`](source/e528h_dap/cmsis_dap/LICENSE)), with local WS63 modifications documented in file headers and [`NOTICE`](NOTICE).
- Compiled `.fwpkg` images linked against `fbb_ws63` include third-party and vendor libraries governed by the upstream SDK's `LICENSE` and `LICENSE.OpenSource`; see [`NOTICE`](NOTICE) before redistributing binaries.
