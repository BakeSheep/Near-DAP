# Security Policy

## Scope & Threat Model

Near-DAP is a **hardware debugging probe** intended for use on **local loopback interfaces and trusted private development networks**. Please keep the following design boundaries in mind before exposing any debug interface:

1. **USB/IP Server (`near-dap` / `tools/dap_usbip.py`)**
   - Binds to `127.0.0.1:3240` by default.
   - The USB/IP protocol carries **no authentication or encryption**. **Do not** pass `--usbip-host 0.0.0.0` on an untrusted network — any host that can reach port `3240` can attach the virtual CMSIS-DAP probe and gain full SWD read/write/halt control over the connected target MCU.
2. **Wi-Fi CMSIS-DAP TCP Mode (`AT+E5WIFI=...`)**
   - Uses **plaintext TCP** on port `4441` protected by a single-client IPv4 allowlist (`-ClientIPv4`) over a 2.4 GHz WPA2-PSK LAN.
   - Near-DAP keeps its Wi-Fi credentials in RAM. `AT+E5WIFI` clears the application's saved key immediately, and its worker clears its temporary copy when the active configuration finishes. The vendor SDK retains an association configuration in RAM after station shutdown. Power-cycle the probe to clear volatile copies, including the SDK's.
   - Use only on a trusted LAN, or tunnel through an authenticated SSH jump host.
3. **SLE (NearLink) Wireless Mode**
   - The SSAP transport property requires link-layer encryption (`SSAP_PERMISSION_ENCRYPTION_NEED`), using SLE Just Works pairing by default; restored bonds explicitly re-enable link encryption before accepting DAP traffic.
   - By default (`AT+E5PEER=ANY`), a `HOST` board automatically connects to the first available unpinned Near-DAP `TARGET` advertising the service UUID. In shared labs or offices with three or more probes, configure **mutual pinning** on both boards (`AT+E5PEER=<TARGET_MAC>,SAVE` on `HOST` and `AT+E5PEER=<HOST_MAC>,SAVE` on `TARGET`, or `--peer` / `-Peer` with `-PeerSave`), and rotate pairings via `AT+E5ROLE=UNPAIR` (or `--unpair`) when reassigning boards.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for unpatched security vulnerabilities.

Instead, report vulnerabilities privately via **GitHub Security Advisories** ("Report a vulnerability" under the repository's **Security** tab), including:
- Affected component (firmware, Python USB/IP bridge, PowerShell scripts, etc.)
- Steps to reproduce or proof-of-concept
- Potential impact and any suggested mitigation

We aim to acknowledge reports within 7 days and coordinate a fix before public disclosure.
