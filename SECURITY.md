# Security Policy

## Scope & Threat Model

Near-DAP is a **hardware debugging probe** intended for use on **local loopback interfaces and trusted private development networks**. Please keep the following design boundaries in mind before exposing any debug interface:

1. **USB/IP Server (`near-dap` / `tools/dap_usbip.py`)**
   - Binds to `127.0.0.1:3240` by default.
   - The USB/IP protocol carries **no authentication or encryption**. **Do not** pass `--usbip-host 0.0.0.0` on an untrusted network — any host that can reach port `3240` can attach the virtual CMSIS-DAP probe and gain full SWD read/write/halt control over the connected target MCU.
2. **Wi-Fi CMSIS-DAP TCP Mode (`AT+E5WIFI=...[,SAVE]`)**
   - Uses **plaintext TCP** on port `4441` (and optional LAN UDP discovery replies on UDP `4441`) without client authentication. Any host with network access to TCP 4441 can read, change, halt or flash the target. This also applies after upgrading a previously restricted board. Keep this port off public and untrusted networks. An explicitly open AP is supported. When a password is supplied, the STA sets `strengthen_verify = 1` and verifies the negotiated security mode before starting DHCP, disconnecting with `AUTH_FAIL` if an AP attempts to downgrade to `OPEN`, `WEP`, or legacy `WPA1`. UDP discovery also responds to any reachable client.
   - AT and PowerShell provisioning default to **RAM only**. EmberProbe sends `,SAVE` automatically for headless reconnection. Passing the opt-in `,SAVE` parameter (or `-Save` in `tools/configure_wifi_dap.ps1`) stores the SSID and passphrase/PSK in WS63 NV Key `0x5281` so the probe can auto-reconnect headless on boot. `AT+E5WIFI` (or reconfiguring without `,SAVE`) unconditionally overwrites NV Key `0x5281` with zeros (retaining the saved-status flag if NV erase fails) and clears the application's in-RAM key immediately; the worker also clears its temporary copy right after `wifi_sta_connect()`. The vendor SDK retains an association configuration in RAM after station shutdown—power-cycle the probe to clear volatile copies, including the SDK's.
   - Use only on a trusted LAN, or tunnel through an authenticated SSH jump host.
3. **SLE (NearLink) Wireless Mode**
   - The SSAP transport property requires link-layer encryption (`SSAP_PERMISSION_ENCRYPTION_NEED`), using SLE Just Works pairing by default; restored bonds explicitly re-enable link encryption before accepting DAP traffic. Transient MTU/service-discovery errors disconnect and back off without wiping stored bonds; pinned peers also preserve bonds until explicitly cleared via `AT+E5PEER=UNPAIR` / `--unpair`.
   - In shared labs, set both boards to `SLE` and configure each with `AT+E5PEER=<OTHER_MAC>`. A board with `AT+E5PEER=ANY` has no MAC pin. Use `AT+E5PEER=UNPAIR` to clear bonding keys when reassigning boards.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for unpatched security vulnerabilities.

Instead, report vulnerabilities privately via **GitHub Security Advisories** ("Report a vulnerability" under the repository's **Security** tab), including:
- Affected component (firmware, Python USB/IP bridge, PowerShell scripts, etc.)
- Steps to reproduce or proof-of-concept
- Potential impact and any suggested mitigation

We aim to acknowledge reports within 7 days and coordinate a fix before public disclosure.
