# Near-DAP · Wireless NearLink (SLE) & Wi-Fi CMSIS-DAP Probe for E528H-WS63

**English** | [简体中文](README_zh.md)

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![CMSIS-DAP](https://img.shields.io/badge/CMSIS--DAP-v2.1.2-brightgreen.svg)](source/e528h_dap/cmsis_dap/LICENSE)
[![Python](https://img.shields.io/badge/Python-3.8%2B%20stdlib%20only-informational.svg)](pyproject.toml)

**Near-DAP** turns one or two **E528H-WS63** boards into a wireless (**NearLink / SLE**, **Wi-Fi**) or **wired** **CMSIS-DAP** SWD debug probe. We recommend using **[EmberProbe](https://bakesheep.github.io/EmberProbe-MCU-Flash-Debug/en/)** (VS Code extension) as your host debugger for flashing, stepping, and live variable waveforms; it also works out of the box with Keil MDK, OpenOCD, pyOCD, and probe-rs.

---

## Choose Your Setup

| Mode | Hardware Needed | Best For | Supported OS |
| --- | --- | --- | --- |
| **Dual-Board NearLink (Recommended)** | 2 × E528H-WS63 (1 on PC + 1 on target) | Router-free, low-latency wireless debugging right out of the box | Windows 10/11 |
| **Single-Board Wi-Fi** | 1 × E528H-WS63 (on target, 2.4 GHz Wi-Fi) | Long-range / across-the-room debugging, or Linux / macOS | Windows / Linux / macOS |
| **Single-Board Wired** | 1 × E528H-WS63 (connected to PC and target) | Direct single-cable debugging without wireless | Windows 10/11 |

```mermaid
flowchart LR
    IDE["Recommended Host: EmberProbe (VS Code)\nAlso compatible with Keil / OpenOCD / pyOCD / probe-rs"]
    PC["Host E528H-WS63\n(USB-C to PC)"]
    TGT["Target E528H-WS63\n(Wired to Target MCU)"]
    MCU["Target MCU\n(SWD)"]

    IDE -->|"Dual-Board NearLink"| PC
    PC <-->|"NearLink Wireless (No Router Needed)"| TGT
    IDE -.->|"Single-Board Wi-Fi"| TGT
    IDE -.->|"Single-Board Wired"| TGT
    TGT <-->|"SWCLK / SWDIO / GND"| MCU
```

---

## Highlights

- **One Unified Firmware**: Flash the exact same firmware to every E528H-WS63 board. Plugging one into your PC automatically pairs it with the board on your target—no separate host/target images.
- **Ready for EmberProbe**: Enumerates natively in Windows as a standard USB `CMSIS-DAP` probe—pair it with **EmberProbe** for auto-detection, one-click flashing, breakpoint debugging, and live variable waveform charts.
- **Fast Wireless Debugging & Sampling**: Smooth flash programming and step debugging, compatible with both graphical IDEs and CLI tools.
- **Browser-Based Flashing**: Flash the firmware directly in desktop Chrome or Edge, or use the official HiSpark BurnTool.
- **Zero Extra Python Dependencies**: Host scripts run on PowerShell and Python 3.8+ standard library alone—no `pip install` needed.

---

## Measured Performance (NearLink / SLE Mode)

Measured on hardware with an STM32H750 target (105,764 B Flash, dual-board NearLink PHY=4M / MCS=10 / 2 Mbps UART):

- 100×+ Faster Than Legacy Polling: Standard CMSIS-DAP host polling over wireless RTT caps around 245–247 Hz. Using Near-DAP's onboard hardware-timer autonomous streaming reaches 25.8 kHz end-to-end on a single u32 variable (26.7 kHz target-side at 32 kHz; 21.1–21.4 kHz in EmberProbe's default 25 kHz mode), with 256.3 KiB/s raw SLE 4M air-link capacity (~167–170 KiB/s sustained E2E over the 2 Mbps host UART).
- 1–48 Concurrent u32 Hardware Streaming (8 / 12 MHz SWD):

| u32 Channels | Contiguous E2E Rate | Discrete E2E Rate | Payload / Total Points/s | Notes |
|---:|---|---|---|---|
| 1 | 25,815 Hz *(26.7 kHz target)* | same as contiguous | 154.4 KiB/s · 25.8k pts/s | Zero-drop verified 13,987 Hz @ 16 kHz; EmberProbe default 25k 21.4 kHz |
| 4 | 9,331 Hz *(zero-drop 8,683 Hz)* | 9,084 Hz *(zero-drop 8,559 Hz)* | 167.4 KiB/s · 37.3k pts/s | Clean start/stop near the 2 Mbps UART saturation ceiling |
| 8 | 4,987 Hz | 4,913 Hz | 169.0 KiB/s · 39.9k pts/s | Full zero-drop 3.5 s run at 12 MHz SWD |
| 16 | 2,596 Hz *(1452 B batch)* | 2,516 Hz | 170.2 KiB/s · 41.5k pts/s | Both contiguous and discrete saturate 2 Mbps UART with zero drops |
| 48 | 864.2 Hz *(1452 B batch)* | 864.8 Hz *(1452 B batch)* | 166.7 KiB/s · 41.5k pts/s | Full 48-slot hardware streaming, 0 overrun & zero drops on both layouts |

- Wireless OpenOCD Flash & Verify (105,764 B / 103.3 KiB ELF, full erase + program + verify + reset flow):
  - Near-dap/host (8 MHz SWD, 4.00 ms SLE): 8.05–8.07 s end-to-end (12.8 KiB/s).
  - EmberProbe (8 MHz SWD, 4.00 ms SLE): 8.77–8.98 s end-to-end (11.5–11.8 KiB/s; Flash write stage 4.61 s / ~22.4 KiB/s, verify stage 0.55 s / ~187 KiB/s; standalone verify_image completes in 2.28–2.55 s end-to-end at up to 433.4 KiB/s verify speed).

> Full 1–48 channel benchmark tables and OpenOCD stage breakdowns: [SLE Benchmark Report (2026-12-10)](docs/sle-benchmark-2026-12-10.md).

---

## Step 1: Flash the Near-DAP Firmware

Start by flashing the unified Near-DAP firmware onto your E528H-WS63 board(s). For Dual-Board NearLink mode, flash the **same** firmware to both boards.

**Which firmware package should I use?**
- **Brand-new board / factory AT firmware / blank Flash**: Use the full package `e528h-near-dap-all.fwpkg` (flashes bootloader, application, and default NV settings).
- **Upgrading an existing Near-DAP board**: Use the upgrade package `e528h-near-dap.fwpkg` (updates the application only while keeping saved NearLink pairings and Wi-Fi credentials).

### Option A: Web Flasher (Recommended)

Works in desktop **Chrome** or **Edge** for both brand-new factory boards and existing Near-DAP upgrades:

1. Open this repository's **GitHub Pages** site (or start it locally as shown below).
2. In the Release panel, choose **First-Time Full Package** (required for brand-new / factory boards) or **Upgrade App Only (Keep Settings)**, or drag and drop a local `.fwpkg` file onto the page.
3. Connect one board at a time via USB-C, click the flash button, and select its USB serial port.
4. If prompted to enter download mode, keep the tab in the foreground and press the **`RST`** button on the board (existing Near-DAP boards attempt a software reset automatically).

> **Faster flashing on Windows**: Run the local flasher from the repository root and open [http://127.0.0.1:8000/](http://127.0.0.1:8000/) for faster transfers and more reliable port switching:
> ```powershell
> python .\tools\serve_web_flasher.py
> ```

### Option B: HiSpark BurnTool

If you prefer the vendor desktop tool, download `.fwpkg` from **Releases**:

1. Open **HiSpark BurnTool** (included with HiSpark Studio Tools), select chip **`WS63`**, and connect one board at a time to verify its COM port.
2. Enable `Auto burn` and `Auto disconnect`, set baud rate to `115200`, and set `Force Read Time` to `10 ms`.
3. Select `e528h-near-dap-all.fwpkg` (first-time flash) or `e528h-near-dap.fwpkg` (app upgrade), click `Connect`, press `RST` on the board, and wait for `All images burn successfully`.
4. **Close BurnTool** when done so the COM port is released.

---

## Step 2: How to Use

### 1. Hardware Wiring

Connect 3 wires between the target-side **E528H-WS63** and your target MCU:

| Target E528H-WS63 | Target MCU (SWD, 3.3 V) |
| --- | --- |
| `IO12` | `SWCLK` |
| `RX1` | `SWDIO` |
| `GND` | `GND` |

> With the USB-C port at the bottom, these 3 pins are the 5th through 7th holes from the top on the right edge (`GND` is right above `IO12`).

![E528H-WS63 front view highlighting GND, SWCLK (IO12), and SWDIO (RX1) on the right edge](docs/images/e528h-ws63-swd-pinout.png)

**Wiring Notes:**
- **Leave `TX1` unconnected**: Do not attach wires or external voltage to `TX1` (directly below `RX1`), as external voltage can backfeed the board when powered off.
- **Separate power**: Power the E528H-WS63 and target MCU separately using **3.3 V** SWD logic levels.
- **Optional hardware reset**: Standard 3-wire SWD does not require a reset line. If your target needs hardware reset, you may optionally wire `IO13` to target `nRESET`.

---

### 2. Start the Probe (Pick One Mode)

Run the commands below in PowerShell from the repository root, replacing `COMx` with your board's actual COM port (visible in Windows Device Manager).

#### Mode 1: Dual-Board NearLink Wireless (Recommended)

1. **One-time driver setup**: Windows requires the Microsoft-signed [`usbip-win2`](https://github.com/vadimgrn/usbip-win2/releases) driver:
   ```powershell
   winget install vadimgrn.usbip-win2
   ```
2. **Plug in the PC-side board and start the probe** (connect the second E528H-WS63 to your PC via USB-C):
   ```powershell
   .\tools\start_virtual_dap.ps1 -Port COMx
   ```
   This automatically pairs with your target-side board over NearLink and registers **`Near-DAP CMSIS-DAP`** as a standard USB debug probe in Windows. Press **`Ctrl+C`** when finished to cleanly detach the virtual probe.

#### Mode 2: Single-Board Wired

If you only have one board right next to your PC, install the one-time driver above and run with `-Wired`:

```powershell
.\tools\start_virtual_dap.ps1 -Port COMx -Wired
```

#### Mode 3: Single-Board Wi-Fi

1. **Provision Wi-Fi via USB-C**: Temporarily connect the target-side E528H-WS63 to your PC and run the setup script (replace `<your-pc-lan-ip>` with your PC's IPv4 address; you will be prompted for your 2.4 GHz Wi-Fi SSID and password):
   ```powershell
   $probe = .\tools\configure_wifi_dap.ps1 -Port COMx -ClientIPv4 <your-pc-lan-ip>
   $probe
   ```
   > For security, the probe only accepts connections from the specified PC IPv4 address. Wi-Fi credentials are forgotten on power loss by default; add `-Save` if you want the board to reconnect automatically after reboot.
2. **Unplug the PC USB cable and expose the virtual probe**: Once it prints `State: READY` with an IP address, unplug the USB cable from your PC (keep the target board powered) and run on Windows:
   ```powershell
   .\tools\start_virtual_dap.ps1 -WifiHost $probe.IPv4
   ```
   > If running in a new terminal, replace `$probe.IPv4` with the probe's IP address (for example, `192.168.1.50`). On Linux / macOS, you can skip this step and connect directly over Wi-Fi TCP in your host tool below.
3. **Useful Wi-Fi management commands**:
   ```powershell
   # Check Wi-Fi status and current IP address
   .\tools\configure_wifi_dap.ps1 -Port COMx -Action Status

   # Find ready probes on your local network (e.g. after a reboot with -Save)
   .\tools\configure_wifi_dap.ps1 -Action Discover

   # Stop Wi-Fi mode and wipe saved credentials
   .\tools\configure_wifi_dap.ps1 -Port COMx -Action Stop
   ```

---

### 3. Connect Your Host Debugger (EmberProbe Recommended)

We recommend **[EmberProbe](https://bakesheep.github.io/EmberProbe-MCU-Flash-Debug/en/)** as the host debugger for Near-DAP. EmberProbe is a free, open-source VS Code extension ([VS Code Marketplace](https://marketplace.visualstudio.com/items?itemName=BakeSheep.emberprobe) · [GitHub](https://github.com/BakeSheep/EmberProbe-MCU-Flash-Debug)) with bundled OpenOCD, offering **one-click configuration, ELF flashing, breakpoint debugging, live variable watch & waveform charts, live variable writes, and peripheral register inspection**.

#### Using EmberProbe (Recommended)

1. Install **EmberProbe** (`BakeSheep.emberprobe`) from the VS Code Marketplace and open your MCU project workspace.
2. With your Near-DAP probe running from the previous step, expand **MCU Configuration** in the EmberProbe sidebar and click **Auto-detect Configuration**:
   - EmberProbe automatically detects your `*.elf` firmware, target MCU, and the **`Near-DAP CMSIS-DAP`** probe.
   - If multiple debug probes are attached, select `Near-DAP CMSIS-DAP` under **Connected probe**.
3. **Direct Wi-Fi TCP (without running `start_virtual_dap.ps1`)**: Under **Manual Setup → Select Debugger**, use [tools/e528h-cmsis-dap-tcp.cfg](tools/e528h-cmsis-dap-tcp.cfg) after updating its `cmsis-dap tcp host` line to your probe's IP address.
4. Click the sidebar actions to **flash firmware**, **start debugging**, or open **Live Watch / waveform charts**.

#### Other Compatible Debuggers (Optional)

Because Near-DAP presents a standard `CMSIS-DAP` interface, it also works with:
- **Keil MDK / pyOCD / probe-rs**: Select `CMSIS-DAP` (`Near-DAP CMSIS-DAP`) in your debugger settings.
- **OpenOCD CLI**:
  - Virtual USB mode (NearLink / Wired / Wi-Fi bridge):
    ```powershell
    openocd -f .\tools\e528h-cmsis-dap-usb.cfg -f target/stm32h7x.cfg
    ```
  - Direct Wi-Fi TCP mode (OpenOCD builds with `cmsis-dap tcp`, replacing `<probe-ip>` with your probe's IP):
    ```powershell
    openocd -f .\tools\e528h-cmsis-dap-tcp.cfg -c "cmsis-dap tcp host <probe-ip>" -f target/stm32h7x.cfg
    ```

---

## Status LED Guide

The centered RGB LED indicates the active mode and link state:

| LED Color | Meaning |
| --- | --- |
| **Green** | **Wired** mode active |
| **Blue** | **NearLink (SLE)** wireless mode (very slow breathing = waiting for peer; double-pulse = connecting; gentle breathing = ready) |
| **Amber** | **Wi-Fi** mode (medium breathing = connecting / getting IP; gentle breathing = ready) |
| **Red double-pulse** | Wi-Fi connection error, or an unauthorized IP tried to connect |
| **Fast white pulse** | Board identification flash (to locate a specific physical board) |

**Blink Rhythm:**
- **Gentle breathing**: Connected and idle.
- **Slow blink (~1 Hz)**: Normal CMSIS-DAP flashing or debugging.
- **Fast blink / steady bright**: High-speed variable streaming.

---

## Multiple Boards & Tips

### Which physical board is `COMx`?

Make a board flash bright white for 3 seconds to locate it on your desk:

```powershell
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Identify
```

### Preventing cross-connections with 3+ boards nearby

By default, a PC-side board connects to the strongest nearby idle board. In shared labs with multiple Near-DAP kits, bind your host board (`COMx`) and target board (`COMy`) to each other:

```powershell
# 1. Read each board's MAC address (shown as `local=...`; you can also list nearby targets with -RoleAction Scan)
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Status
.\tools\dap_bridge.ps1 -Port COMy -RoleAction Status

# 2. Mutually bind both boards (saved across reboots)
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerSet -Peer <TARGET_MAC> -PeerSave
.\tools\dap_bridge.ps1 -Port COMy -RoleAction PeerSet -Peer <HOST_MAC> -PeerSave
```

To clear bindings or reset pairings later:

```powershell
.\tools\dap_bridge.ps1 -Port COMx -RoleAction PeerAnySave
.\tools\dap_bridge.ps1 -Port COMx -RoleAction Unpair
```

---

## FAQ

- **`usbip attach` fails when starting the virtual probe?**
  Make sure `usbip-win2` is installed. Some Windows setups require running `start_virtual_dap.ps1` from an **Administrator** PowerShell terminal.
- **An older IDE or tool doesn't detect `CMSIS-DAP`?**
  For legacy tools that only support CMSIS-DAP v1 (HID), add `-Protocol hid`:
  ```powershell
  .\tools\start_virtual_dap.ps1 -Port COMx -Protocol hid
  ```
- **Serial port access denied or busy?**
  Close HiSpark BurnTool, serial monitors, or any other program holding the same `COM` port.
- **Can wired, NearLink, and Wi-Fi interfere with each other on the same board?**
  No. The board arbitrates access automatically (**Wired > NearLink > Wi-Fi**); simply plugging USB-C for power does not take over SWD. Reconnect your host debugger after switching modes.

---

## Building from Source (Optional)

To compile the firmware packages yourself:

1. Obtain the [WS63 FBB SDK](https://gitcode.com/HiSpark/fbb_ws63) (verified commit: `aef5aca168ea0c067729dc66277c740827dd04c9`) and **HiSpark Studio Tools**.
2. Place `fbb_ws63` beside this repository (or pass `-SdkDir`) and run from the repository root:
   ```powershell
   .\build.ps1
   ```
3. Output firmware packages: `build\unified\e528h-near-dap-all.fwpkg` (full package) and `build\unified\e528h-near-dap.fwpkg` (app upgrade only).

---

## Further Reading

- [SLE Performance Benchmarks (2026-12-10)](docs/sle-benchmark-2026-12-10.md) — 1–48 channel NearLink sampling and OpenOCD flashing benchmark archive
- [Security Policy](SECURITY.md) — Threat model and guidance for trusted LAN / loopback use
- [Wire & Control Protocol Spec](docs/protocol.md) — AT commands, framing, and transport internals for developers
- [Contributing & Testing Guide](CONTRIBUTING.md)

---

## License & Third-Party Notices

- **Near-DAP** is licensed under **GNU General Public License v3.0 or later** ([`LICENSE`](LICENSE)) with the **WS63 SDK Linking Exception** ([`LICENSE-EXCEPTION`](LICENSE-EXCEPTION)).
- **Arm CMSIS-DAP** files under [`source/e528h_dap/cmsis_dap/`](source/e528h_dap/cmsis_dap/) are licensed under **Apache License 2.0** ([`LICENSE`](source/e528h_dap/cmsis_dap/LICENSE)); see [`NOTICE`](NOTICE) for modification details.
- Check [`NOTICE`](NOTICE) and upstream SDK license terms before redistributing compiled `.fwpkg` images.
