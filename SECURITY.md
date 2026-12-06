# Security Policy

## Scope & Threat Model

Near-DAP is a **hardware debugging probe** intended for use on **local loopback interfaces and trusted private development networks**. Please keep the following design boundaries in mind before exposing any debug interface:

1. **USB/IP Server (`near-dap` / `tools/dap_usbip.py`)**
   - Binds to `127.0.0.1:3240` by default.
   - The USB/IP protocol carries **no authentication or encryption**. **Do not** pass `--usbip-host 0.0.0.0` on an untrusted network — any host that can reach port `3240` can attach the virtual CMSIS-DAP probe and gain full SWD read/write/halt control over the connected target MCU.
2. **Wi-Fi CMSIS-DAP TCP Mode (`AT+E5WIFI=...`)**
   - Uses **plaintext TCP** on port `4441` protected by a single-client IPv4 allowlist (`-ClientIPv4`) over a 2.4 GHz WPA2-PSK LAN.
   - Wi-Fi credentials are stored **only in volatile RAM** (never persisted to flash) and are cleared on disconnect/stop (`AT+E5WIFI`) or power cycle.
   - Use only on a trusted LAN, or tunnel through an authenticated SSH jump host.
3. **SLE (NearLink) Wireless Mode**
   - The SSAP transport property requires link-layer encryption (`SSAP_PERMISSION_ENCRYPTION_NEED`), using SLE Just Works pairing by default.
   - By default (`AT+E5PEER=ANY`), a `HOST` board automatically connects to the first nearby Near-DAP `TARGET` advertising the service UUID. In shared labs or offices with multiple probes, pin the exact target MAC with `AT+E5PEER=<12HEX>,SAVE` and rotate pairings via `AT+E5ROLE=UNPAIR` when reassigning boards.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for unpatched security vulnerabilities.

Instead, report vulnerabilities privately via **GitHub Security Advisories** ("Report a vulnerability" under the repository's **Security** tab), including:
- Affected component (firmware, Python USB/IP bridge, PowerShell scripts, etc.)
- Steps to reproduce or proof-of-concept
- Potential impact and any suggested mitigation

We aim to acknowledge reports within 7 days and coordinate a fix before public disclosure.
