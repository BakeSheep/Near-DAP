# Security Policy

## Scope & Threat Model

Near-DAP is a **hardware debugging probe** intended for use on **local loopback interfaces and trusted private development networks**. Please keep the following design boundaries in mind before exposing any debug interface:

1. **USB/IP Server (`near-dap` / `tools/dap_usbip.py`)**
   - Binds to `127.0.0.1:3240` by default.
   - The USB/IP protocol carries **no authentication or encryption**. **Do not** pass `--usbip-host 0.0.0.0` on an untrusted network — any host that can reach port `3240` can attach the virtual CMSIS-DAP probe and gain full SWD read/write/halt control over the connected target MCU.
2. **Wi-Fi CMSIS-DAP TCP Mode (`AT+E5WIFI=...[,SAVE]`)**
   - Uses **plaintext TCP** on port `4441` (and optional LAN UDP discovery replies on UDP `4441`) protected by a single-client IPv4 allowlist (`-ClientIPv4`) over a 2.4 GHz WPA2/WPA3-Personal LAN. The STA sets `strengthen_verify = 1` and verifies the negotiated security mode before starting DHCP, disconnecting with `AUTH_FAIL` if an AP attempts to downgrade to `OPEN`, `WEP`, or legacy `WPA1`. Probes silently ignore UDP discovery datagrams from any IP address other than the allowlisted client.
   - By default, Near-DAP keeps its Wi-Fi credentials in **RAM only**. Passing the opt-in `,SAVE` parameter (or `-Save` in `tools/configure_wifi_dap.ps1`) stores the SSID, passphrase/PSK, and allowlisted IPv4 in WS63 NV Key `0x5281` so the probe can auto-reconnect headless on boot. `AT+E5WIFI` (or reconfiguring without `,SAVE`) unconditionally overwrites NV Key `0x5281` with zeros (retaining the saved-status flag if NV erase fails) and clears the application's in-RAM key immediately; the worker also clears its temporary copy right after `wifi_sta_connect()`. The vendor SDK retains an association configuration in RAM after station shutdown—power-cycle the probe to clear volatile copies, including the SDK's.
   - Use only on a trusted LAN, or tunnel through an authenticated SSH jump host.
3. **SLE (NearLink) Wireless Mode**
   - The SSAP transport property requires link-layer encryption (`SSAP_PERMISSION_ENCRYPTION_NEED`), using SLE Just Works pairing by default; restored bonds explicitly re-enable link encryption before accepting DAP traffic. Transient MTU/service-discovery errors disconnect and back off without wiping stored bonds; pinned peers also preserve bonds until explicitly cleared via `AT+E5ROLE=UNPAIR` / `--unpair`.
   - By default (`AT+E5PEER=ANY`), a `HOST` board prioritizes any target explicitly pinned to its local MAC, or otherwise waits `250 ms` to pick the strongest-RSSI unpinned Near-DAP `TARGET`. In shared labs or offices with three or more probes, configure **mutual pinning** on both boards (`AT+E5PEER=<TARGET_MAC>,SAVE` on `HOST` and `AT+E5PEER=<HOST_MAC>,SAVE` on `TARGET`, or `--peer` / `-Peer` with `-PeerSave`), and rotate pairings via `AT+E5ROLE=UNPAIR` (or `--unpair`) when reassigning boards.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for unpatched security vulnerabilities.

Instead, report vulnerabilities privately via **GitHub Security Advisories** ("Report a vulnerability" under the repository's **Security** tab), including:
- Affected component (firmware, Python USB/IP bridge, PowerShell scripts, etc.)
- Steps to reproduce or proof-of-concept
- Potential impact and any suggested mitigation

We aim to acknowledge reports within 7 days and coordinate a fix before public disclosure.
