# Near-DAP Wire & Control Protocol Specification

This document summarizes the control and transport protocols implemented by the E528H-WS63 unified Near-DAP firmware (`source/e528h_dap/`) and host bridge (`host/near_dap/`).

---

## 1. UART AT Control Commands (115200 8N1)

| Command | Description |
| --- | --- |
| `AT+E5ROLE?` | Query role & SLE link state: `+E5ROLE:<BOOT>,<ACTIVE>,<LINK>,<LOCAL_MAC>,<PEER_MAC>` |
| `AT+E5ROLE=AUTO\|HOST\|TARGET[,SAVE]` | Switch runtime role; append `,SAVE` to persist to WS63 NV Key `0x5280` |
| `AT+E5ROLE=UNPAIR` | Clear all SLE bonding keys and restart the active role |
| `AT+E5PEER?` | Query peer MAC filter (`+E5PEER:ANY` or `+E5PEER:<12HEX>`) |
| `AT+E5PEER=ANY\|<12HEX>[,SAVE]` | Restrict `HOST` auto-connect to a specific target MAC; optional `,SAVE` persists to NV |
| `AT+E5BIN[=<BAUD>]` | Upgrade UART0 to echo-free binary framing (`115200`, `460800`, `921600`, `1500000`, `2000000`; default `2000000` if omitted) |
| `AT+E5BIN?` | Query UART mode, baud rate, and max DAP packet size: `+E5BIN:<AT\|BIN>,<BAUD>,<PKT_SIZE>` |
| `AT+E5WIFI=<SSID_HEX>,<KEY_HEX>,<IPV4>` | Connect to 2.4 GHz WPA2-PSK Wi-Fi and start TCP DAP server on port `4441` allowing only `<IPV4>` (RAM-only) |
| `AT+E5WIFI?` | Query Wi-Fi DAP state: `+E5WIFI:<OFF\|JOINING\|DHCP\|READY\|RETRY\|UNAVAILABLE>,<IPV4>,<PORT>` |
| `AT+E5WIFI` | Stop Wi-Fi DAP server, disconnect STA, and zero credentials in RAM |
| `AT+E5DAP=<TAG4><HEX>` | Execute a legacy 64B CMSIS-DAP command over local wired SWD |
| `AT+E5SLE=<TAG4><HEX>` | Forward a legacy 64B CMSIS-DAP command over SLE (`AUTO` mode promotes to `HOST`) |

---

## 2. High-Speed Binary UART Protocol (`AT+E5BIN`)

After replying `+E5BIN:OK,<BAUD>,512` and `OK`, UART0 switches to the requested baud rate using framed binary messages so stray SDK log lines can be skipped cleanly:

```text
+--------+------+--------+-------+-------+--------------------+--------+
| Magic  | Type | Flags/ |  Seq  |  Len  |      Payload       | CRC-16 |
| 0xA55A |  u8  | Status | u16le | u16le |   0..512 bytes     | u16le  |
+--------+------+--------+-------+-------+--------------------+--------+
  2 B      1 B     1 B      2 B     2 B        Len B              2 B
```

- **CRC**: `CRC-16/CCITT-FALSE` (poly `0x1021`, init `0xFFFF`), computed over `Type..Payload` (excluding `Magic` and `CRC`).
- **Command Types (`Type`)**:
  - `0x01` `PING` — returns 29-byte status payload.
  - `0x02` `DAP_WIRED` — executes local SWD CMSIS-DAP command (up to 512 B).
  - `0x03` `DAP_SLE` — executes SLE-forwarded CMSIS-DAP command (up to 512 B, up to 6 in-flight).
  - `0x04` `SET_ROLE` — `[mode (0=AUTO,1=HOST,2=TARGET,3=UNPAIR), persist]`.
  - `0x05` `EXIT_BIN` — replies OK, drains TX, and restores UART0 to 115200 AT mode.
  - `0x06` `SET_PEER` — `[pinned (0/1), persist (0/1), optional 6-byte MAC]`.
  - `0x07` `SET_INTV` — `[interval_slots (u16le)]` in `0.125 ms` units (`2..0x0C80`).
- **Response Status (`Flags/Status`)**: `0x00` OK, `0x01` SLE link unavailable, `0x02` param error, `0x03` CRC/ordering NACK, `0x04` unknown command.
- **Ordering & Reliability**: Strict in-order Go-Back-N sequence tracking (`1..65535`, skipping `0`) with an 8-slot `(type, seq)` idempotent reply cache and 25 ms truncated-frame timeout resync.

### 29-Byte Status Payload (`<BBHIBBBBBHH` + 6B local MAC + 6B peer MAC)

| Offset | Type | Field |
| --- | --- | --- |
| 0 | `u8` | Protocol version (`1`) |
| 1 | `u8` | Flags: bit0 `sle_enabled`, bit1 `connected`, bit2 `host_ready`, bit3 `peer_pinned`, bit4 `advertising`, bit5 `scanning`, bit6 `pipelined` |
| 2 | `u16le` | `DAP_PACKET_SIZE` (`512`) |
| 4 | `u32le` | Current UART baud rate |
| 8 | `u8` | Saved boot mode (`0=AUTO`, `1=HOST`, `2=TARGET`) |
| 9 | `u8` | Active role (`0=TARGET`, `1=HOST`) |
| 10 | `u8` | Link state (`0=INIT`, `1=IDLE`, `2=ADV`, `3=SCAN`, `4=CONN`, `5=READY`) |
| 11 | `u8` | TX PHY (`0=1M`, `1=2M`, `2=4M`) |
| 12 | `u8` | MCS index |
| 13 | `u16le` | SLE connection interval (`× 0.125 ms`) |
| 15 | `u16le` | Negotiated SSAP MTU |
| 17 | `6B` | Local SLE MAC address |
| 23 | `6B` | Connected peer SLE MAC address |

---

## 3. SLE (NearLink) Wireless Transport

- **Service UUID**: `D72538B1-0EEF-4CC1-B43F-BD52E5280001`
- **Property UUID**: `D72538B1-0EEF-4CC1-B43F-BD52E5280002` (`WRITE_NO_RSP | NOTIFY`, `ENCRYPTION_NEED`)
- **Board Address**: Deterministic locally-administered unicast address (`E2:xx:xx:xx:xx:xx`) derived via FNV-1a 64-bit hash of the WS63 eFuse Die-ID.
- **Link Parameters**: Negotiates `MTU 1500`, `DLE 1500`, `4M PHY / MCS 10` (fallback `2M PHY / MCS 8`), default `0x0C` (`1.50 ms`) connection interval, and zero slave latency.
- **Air Frame**: `[seq (u32le), dap_payload (1..512 B)]` in a single SSAP write-command / notification.

---

## 4. Wi-Fi CMSIS-DAP TCP Framing

Matches the OpenOCD CMSIS-DAP TCP backend protocol over port `4441`:

```text
+-----------+-------+------+----------+--------------------+
| Signature |  Len  | Type | Reserved |    DAP Payload     |
|  "DAP\0"  | u16le |  u8  |    0     |    1..512 bytes    |
+-----------+-------+------+----------+--------------------+
     4 B       2 B     1 B      1 B           Len B
```

- `Type`: `1` = Request, `2` = Response.
- **Low-Latency Firmware Optimizations**:
  - Disables small-packet TX A-MSDU while Wi-Fi DAP is active (`hwifi_set_amsdu_tx_active(0)`).
  - Registers a lightweight HMAC TX netbuf hook (`WIFI_HMAC_HOOK_TX_BRIDGE_IN`) tagging TCP `sport == 4441` frames to bypass 8-MPDU aggregation holds.
  - Coalesces pipelined TCP requests/responses up to `DAP_PACKET_COUNT` (`6`), while reporting `DAP_Info(PacketCount) = 1` directly on TCP for OpenOCD `peek_socket` compatibility (`near_dap`'s `WifiTcpDapBackend` restores pipeline depth `6` for USB/IP v2 clients).
