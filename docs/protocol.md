# Near-DAP Wire & Control Protocol Specification

This document summarizes the control and transport protocols implemented by the E528H-WS63 unified Near-DAP firmware (`source/e528h_dap/`) and host bridge (`host/near_dap/`).

---

## 1. UART AT Control Commands (115200 8N1)

| Command | Description |
| --- | --- |
| `AT+E5ROLE?` | Query role & SLE link state: `+E5ROLE:<BOOT>,<ACTIVE>,<LINK>,<LOCAL_MAC>,<PEER_MAC>` (`<LINK>` is `INIT`, `IDLE`, `ADV`, `SCAN`, `CONNECTING`, `CONN`, or `READY`) |
| `AT+E5ROLE=AUTO\|HOST\|TARGET[,SAVE]` | Switch runtime role; append `,SAVE` (or use `AUTO_SAVE` / `HOST_SAVE` / `TARGET_SAVE` aliases) to persist to WS63 NV Key `0x5280` |
| `AT+E5ROLE=UNPAIR` | Clear all SLE bonding keys and restart the active role. Returns `ERROR` when SLE is unavailable or the SDK fails to remove the records. |
| `AT+E5PEER?` | Query peer MAC filter (`+E5PEER:ANY` or `+E5PEER:<12HEX>`) |
| `AT+E5PEER=ANY\|<12HEX>[,SAVE]` | Pin SLE peer MAC in both roles: `HOST` only connects to `<12HEX>`, while `TARGET` advertises the pinned-peer hint and rejects incoming connections from other hosts. Rejects all-zero, multicast/broadcast, and local self-MAC values; optional `,SAVE` persists to NV. |
| `AT+E5SCAN?` | List nearby Near-DAP targets seen during recent `HOST` scanning, sorted by priority (`pinned-to-us > unpinned > pinned-to-other`) then RSSI (`+E5SCAN:<MAC>,<RSSI>,<ANY\|PINNED_MAC>,<AGE_MS>` or `+E5SCAN:NONE`). |
| `AT+E5SCAN[=<MS>]` | Run an active multi-target SLE discovery scan without auto-connecting (`200..3000 ms`, default `1200 ms`, `1` = default), then restore the previous role and print sorted `+E5SCAN:` entries. Returns `ERROR` while an SLE stream or target session is active. |
| `AT+E5ID[=<MS>]` | Flash the onboard WS2812 LED fast-pulsing white to locate the physical board (`0..10000 ms`, default `3000 ms`; `0` cancels). |
| `AT+E5VER?` | Query firmware version, capabilities, link RSSI, Wi-Fi summary, and build commit: `+E5VER:<FW_VER>,<PROTO_VER>,<PKT_SIZE>,<MAX_STREAM_VARS>,<SWD_OWNER>,<SLE_RSSI>,<FEATURES_HEX>,<WIFI_STATE>,<WIFI_RSSI>,<GIT_SHA>` (e.g. `+E5VER:0.3.1,2,1024,48,NONE,-26,03FF,OFF,0,50c7c49`). |
| `AT+E5BIN[=<BAUD>]` | Upgrade UART0 to echo-free binary framing (`115200`, `460800`, `921600`, `1500000`, `2000000`; default `2000000` if omitted; accepts at most one argument and rejects extra comma-separated parameters) |
| `AT+E5BIN?` | Query UART mode, baud rate, and max DAP packet size: `+E5BIN:<AT\|BIN>,<BAUD>,<PKT_SIZE>` |
| `AT+E5WIFI=<SSID_HEX>,<KEY_HEX>,<IPV4>[,SAVE]` | Connect to 2.4 GHz WPA2-PSK Wi-Fi and start TCP DAP server on port `4441` allowing only `<IPV4>`. RAM-only by default; append `,SAVE` to persist into WS63 NV Key `0x5281` for auto-reconnect on boot. |
| `AT+E5WIFI?` | Query Wi-Fi DAP state: line 1 `+E5WIFI:<OFF\|JOINING\|DHCP\|READY\|RETRY\|UNAVAILABLE>,<IPV4>,<PORT>`, followed by line 2 `+E5WIFIINFO:<REASON>,<RSSI>,<CHANNEL>,<PEER_IPV4>,<CLIENT_CONNECTED>,<DENIED_COUNT>,<SAVED>` where `<REASON>` is `NONE`, `AP_NOT_FOUND`, `AUTH_FAIL`, `ASSOC_FAIL`, `DHCP_TIMEOUT`, `LINK_LOST`, or `PEER_DENIED`. |
| `AT+E5WIFI` | Stop the Wi-Fi DAP server, disconnect STA, wipe any NV-saved Wi-Fi config (`0x5281`), and clear Near-DAP's configured key. See [SECURITY.md](../SECURITY.md) for SDK and worker copies. |
| `AT+E5DAP=<TAG4><HEX>` | Execute a legacy 64B CMSIS-DAP command over local wired SWD |
| `AT+E5SLE=<TAG4><HEX>` | Forward a legacy 64B CMSIS-DAP command over SLE (`AUTO` mode promotes to `HOST`) |

For `DAP_Transfer` and `DAP_TransferBlock`, the tagged `+E5DAP:<TAG4><HEX>` line carries the result. The AT command can acknowledge submission with `OK` before that line arrives. A tagged request carrying `07` cancels an active transfer and produces no `+E5DAP` line of its own.

---

## 2. High-Speed Binary UART Protocol (`AT+E5BIN`)

After replying `+E5BIN:OK,<BAUD>,1024` and `OK`, UART0 switches to the requested baud rate using framed binary messages so stray SDK log lines can be skipped cleanly:

```text
+--------+------+--------+-------+-------+--------------------+--------+
| Magic  | Type | Flags/ |  Seq  |  Len  |      Payload       | CRC-16 |
| 0xA55A |  u8  | Status | u16le | u16le |   0..1024 bytes    | u16le  |
+--------+------+--------+-------+-------+--------------------+--------+
  2 B      1 B     1 B      2 B     2 B        Len B              2 B
```

- **CRC**: `CRC-16/CCITT-FALSE` (poly `0x1021`, init `0xFFFF`), computed over `Type..Payload` (excluding `Magic` and `CRC`).
- Request flag bit 0 on `DAP_WIRED` and `DAP_SLE` identifies the native Near-DAP backend for the fast activity indicator. Use zero for standard CMSIS-DAP clients. Older firmware ignores request flags. For replies this byte encodes the response status.
- **Command Types (`Type`)**:
  - `0x01` `PING` — returns 53-byte status payload (29-byte v2 base + 6-byte pinned peer MAC + 8-byte v0.2 capability/RSSI block + 2-byte Wi-Fi state/RSSI + 8-byte build Git SHA; older 29/35/43-byte firmware remains compatible).
  - `0x02` `DAP_WIRED` — executes local SWD CMSIS-DAP command (up to 1024 B).
  - `0x03` `DAP_SLE` — executes SLE-forwarded CMSIS-DAP command (up to 1024 B, up to 6 in-flight).
  - `0x04` `SET_ROLE` — `[mode (0=AUTO,1=HOST,2=TARGET,3=UNPAIR), persist]`. A BUSY response while leaving DMA mode does not consume the sequence. Retry with the same sequence after a short delay.
  - `0x05` `EXIT_BIN` — replies OK, drains TX, and restores UART0 to 115200 AT mode.
  - `0x06` `SET_PEER` — `[pinned (0/1), persist (0/1), optional 6-byte MAC]`.
  - `0x07` `SET_INTV` — `[interval_slots (u16le)]` in `0.125 ms` units (`2..0x0C80`).
  - `0x08` `STREAM_CTRL_SLE` — forwards an autonomous sampling control sub-command over SLE (`0x5343xxxx`) to Target.
  - `0x09` `STREAM_CTRL_WIRED` — executes an autonomous sampling control sub-command locally on the USB-attached WS63.
  - `0x0A` `STREAM_DATA` — asynchronous unidirectional stream batch pushed from WS63 to PC (payload `24..1452 B`, default `~1200 B`).
  - `0x0B` `STREAM_HOST_CTRL` — queries/resets Host WS63 SLE RX + UART TX stream counters (`op=0/2`), toggles Host-only SLE sink benchmark mode (`op=1, sink_only=0/1`), configures SLE adaptive/fixed rate policy (`op=3, mode(0=AUTO/1=FIXED), tier(0..3)`), or toggles explicit Flash adaptive-rate freeze (`op=4, frozen=0/1`; cleared automatically on session exit or disconnect).
    - The first 48 bytes of the reply retain the original counter layout, with offset `28..31` reporting `sle_rx_sid_rejected` (`u32le`, frames dropped by the Host SID filter; `0` on older firmware). Host-only mode can append ASCII `IDX1` at offset 48 and six little-endian `uint32` fields at offsets 52 through 72. These are the first and last frame sequences, first sample index, exclusive end sample index, received sample count and discontinuity count. The sequence is the 32-bit batch field. The 16-bit outer tag only checks its low bits. A legacy 48-byte reply cannot establish Host-only sample continuity.
  - `0x0C` `NEW_SESSION` sends an 8-byte nonce plus an optional 9th `flags` byte and echoes the 8-byte nonce. A new nonce retires the previous session and clears its reply cache and in-flight requests. Retrying the same nonce acknowledges the same session.
    - On reattach to a binary TARGET, establish a plain session, confirm `SET_ROLE(HOST)`, then request supported Host RX DMA with a **fresh** nonce. Only retries of the same session use the same nonce. Before changing RX mode the firmware waits up to 150 ms for regular and stream TX queues to drain. A timeout returns BUSY.
    - Bit 0 (`BIN_SESSION_FLAG_WIRED`) declares a USB-wired session and pauses the `TARGET` SLE radio until session exit or role switch.
    - Bit 1 (`BIN_SESSION_FLAG_SLE_RX_DMA`) requests UART RX DMA on a 2 Mbps SLE Host advertising feature bit 9. Wired mode takes precedence. Legacy sessions, local SWD activity and active Wi-Fi keep IRQ reception. Wait for the nonce echo before sending more data, then check feature bit 10 in a fresh PING to distinguish DMA from IRQ fallback. While DMA is active, wired DAP commands other than DAP_Info and wired stream control return BUSY. Start a new wired session before using local SWD.
  - `0x0D` `TRANSFER_ABORT` — sends a one-byte route (`0x02` wired or `0x03` SLE) with sequence `0`. The original transfer carries the result.
  - `0x0E` `SCAN` — `[]` or `[0]` reads the sorted SLE target scan cache; `[1]` or `[1, duration_ms(u16le)]` runs an active discovery scan (`200..3000 ms`, default `1200 ms`, returns `BUSY` if an SLE stream/session is active). Response: `[count(u8), active(u8), count * 18B entries]` where each entry is `[mac(6B), rssi(i8), peer_pinned(u8), pinned_mac(6B), age_ms(u32le)]`.
  - `0x0F` `IDENTIFY` — `[]` (default `3000 ms`) or `[duration_ms(u16le)]` (`0..10000 ms`; `0` cancels) flashes the WS2812 LED fast white to locate the board.
  - `0x10` `REBOOT` — accepts an empty or 1-byte payload (`len <= 1`; rejects `len > 1` with `PARAM_ERR`), retires the binary session, replies `OK`, drains UART TX, and performs a clean chip reboot.
- **Response status** is `0x00` OK, `0x01` SLE link unavailable, `0x02` parameter error or failed management action, `0x03` CRC/ordering NACK, `0x04` unknown command, or `0x05` busy.
- **UART Self-Recovery**: If UART0 is in high-speed binary mode (`>115200` baud) and receives `4+` UART framing/break errors after at least `250 ms` without valid binary frames (for example, when a tool opens the port at 115200 AT after a crashed bridge), or receives ASCII `AT+E5` / `AT+RST` while quiet (`>=250 ms` since the last valid binary frame), firmware cleanly retires the binary session and falls back to `115200` AT mode automatically.
- **Ordering and reliability** use Go-Back-N sequence tracking (`1..65535`), an 8-slot reply cache scoped to each session, and resynchronization after a 50 ms truncated-frame timeout. Hosts start a new session before submitting requests. `EXIT_BIN` and `REBOOT` reject stale or zero sequence numbers with an ordering NACK. Idle forward resynchronization is allowed. A `BUSY` response permits retrying the same sequence. A host attaching to version 1 firmware cycles through AT mode to clear its previous binary cache.
- The Windows client waits for 40 ms of receive inactivity before expiring a partial frame. It scans the remaining bytes for complete CRC-verified replies. A direct v2 wired DAP request can recover a damaged response once within its original deadline by resending the identical request and sequence for a cache hit. Device NACKs stay visible to direct callers. The pipelined client retains its existing retry budget. Unsolicited stream samples have no replay cache.

### 53-Byte Status Payload (`<BBHIBBBBBHH` + 6B local MAC + 6B peer MAC + 6B pinned MAC + 8B v0.2 extension + 2B Wi-Fi summary + 8B build Git SHA)

| Offset | Type | Field |
| --- | --- | --- |
| 0 | `u8` | Protocol version (`2` with `NEW_SESSION` and `TRANSFER_ABORT`) |
| 1 | `u8` | Flags: bit0 `sle_enabled`, bit1 `connected`, bit2 `host_ready`, bit3 `peer_pinned`, bit4 `advertising`, bit5 `scanning`, bit6 `pipelined`, bit7 `stream_supported` |
| 2 | `u16le` | `DAP_PACKET_SIZE` (`1024`; older firmware may report `512`) |
| 4 | `u32le` | Current UART baud rate |
| 8 | `u8` | Saved boot mode (`0=AUTO`, `1=HOST`, `2=TARGET`) |
| 9 | `u8` | Active role (`0=TARGET`, `1=HOST`) |
| 10 | `u8` | Link state (`0=INIT`, `1=IDLE`, `2=ADV`, `3=SCAN`, `4=CONN`, `5=READY`, `6=CONNECTING`) |
| 11 | `u8` | TX PHY (`0=1M`, `1=2M`, `2=4M`) |
| 12 | `u8` | MCS index |
| 13 | `u16le` | SLE connection interval (`× 0.125 ms`) |
| 15 | `u16le` | Negotiated SSAP MTU |
| 17 | `6B` | Local SLE MAC address |
| 23 | `6B` | Connected peer SLE MAC address |
| 29 | `6B` | Optional (35B+ payload): pinned peer SLE MAC address (`000000000000` when unpinned) |
| 35 | `3×u8` | Optional (43B payload): semantic firmware version (`major`, `minor`, `patch`) |
| 38 | `u8` | Optional (43B payload): max onboard streaming variables (`48`) |
| 39 | `u8` | Optional (43B payload): current SWD port owner (`0=NONE`, `1=UART`, `2=SLE`, `3=WIFI`) |
| 40 | `i8` | Optional (43B payload): live SLE link RSSI in dBm (`0` when disconnected/unknown) |
| 41 | `u16le` | Optional (43B+ payload): feature bitmask (`bit0=nRESET`, `bit1=TIMESTAMP_CLOCK`, `bit2=ExecuteCommands`, `bit3=STREAM_MEM_OP`, `bit4=WIFI_SAVE_DISC`, `bit5=BIN_SELF_RECOVERY`, `bit6=WIRED_SESSION_PAUSE`, `bit7=HIGH_RATE_STOP_SAFE`, `bit8=STREAM_MEM_BATCH`, `bit9=SLE_RX_DMA`, `bit10=SLE_RX_DMA_ACTIVE`) |
| 43 | `u8` | Optional (45B+ payload): Wi-Fi state (`0=OFF`, `1=JOINING`, `2=DHCP`, `3=READY`, `4=RETRY`, `5=UNAVAILABLE`) |
| 44 | `i8` | Optional (45B+ payload): live/cached Wi-Fi AP RSSI in dBm (`0` when disconnected/unavailable) |
| 45 | `8B` | Optional (53B payload): NUL-padded ASCII build Git short SHA (e.g. `1b1e152`, or `unknown`) |

### CMSIS-DAP Capabilities & Hardware Pins

- An interrupted `DAP_SWD_Sequence` returns `DAP_ERROR` and zeroes all capture bytes while preserving the response length, including inside `ExecuteCommands`.
- **Fast-R4 timing**: The board reports `Near-DAP 2 Fast-R4` through `DAP_Info(0x09)`. Standard transfers use Fast timing for clock requests of 8 MHz or higher. Turbo is disabled. Read bits include four extra NOPs before the GPIO sample, including raw SWD sequences. Requested clocks do not measure the physical SWCLK frequency.
- **Packet size**: Binary UART, SLE and TCP can carry 1024-byte CMSIS-DAP packets. Use the negotiated `DAP_Info(PacketSize)` for the connected transport. The virtual USB/IP v2 bridge limits this value to the bulk endpoint size (up to 512 bytes). HID uses 64-byte reports and one in-flight command.
- **SWD Pins**: `SWDIO = RX1 (GPIO_16)`, `SWCLK = IO12 (GPIO_12)`, optional 4th-wire open-drain `nRESET = IO13 (GPIO_13)` (pulled up internally while connected so 3-wire users leave `IO13` unconnected with zero impact; released high-Z with pull disabled on `DAP_Disconnect`).
- **Timestamps, Delays, Clock Floor & Retries**: `TIMESTAMP_CLOCK = 1 MHz` (`uapi_tcxo_get_us()`), non-blocking `DAP_Delay` (`>=2 ms` yields RTOS CPU), `DAP_SWJ_Clock` minimum floor `1000 Hz` (`< 1000 Hz` returns `DAP_ERROR`), abortable slow `SWJ_Sequence` / `SWD_Sequence`, and time-budgeted SWD `WAIT` (`80 ms`) / `MATCH` (`100 ms`) retries allowing up to `8000` counts for Flash programming while remaining immediately abortable via `DAP_TransferAbort`.
- **Atomic Batches & Busy Connect**: Advertises `DAP_ATOMIC_COMMANDS` for `ID_DAP_ExecuteCommands (0x7F)` only (non-nested, excluding `Connect`/`Disconnect`/`TransferAbort`; `ID_DAP_QueueCommands (0x7E)` is not supported and returns `ID_DAP_Invalid`). `DAP_Connect` returns `[0x02, 0x00]` (`DAP_PORT_DISABLED`) when a higher-priority session holds the SWD port.

---

## 3. SLE (NearLink) Wireless Transport

- **Service UUID**: `D72538B1-0EEF-4CC1-B43F-BD52E5280001`
- **Property UUID**: `D72538B1-0EEF-4CC1-B43F-BD52E5280002` (`WRITE_NO_RSP | NOTIFY`, `ENCRYPTION_NEED`)
- **Board Address & Identity**: Deterministic locally-administered unicast address (`E2:xx:xx:xx:xx:xx`) derived via FNV-1a 64-bit hash of the WS63 eFuse Die-ID. Also exposed as `NEARDAP-<12HEX>` via CMSIS-DAP `DAP_Info(ID_SER_NUM)`.
- **Mutual Peer Pinning & Multi-Board Resilience**:
  - When a `TARGET` is pinned (`AT+E5PEER=<HOST_MAC>[,SAVE]`), it appends an optional manufacturer-specific AD TLV (`0xFF`, length `8`: `0xE5, 0x28, <6B HOST_MAC>`) to its SLE advertisement so other hosts skip it at scan time, and also rejects any unauthorized incoming host connection in `connection_changed()`.
  - In `PEER=ANY` mode, a `HOST` immediately connects to any target explicitly pinned to the host's local MAC; otherwise it runs a short `250 ms` candidate selection window after hearing the first unpinned target and connects to the strongest RSSI board.
  - When a `HOST` initiates a connection, an active connect/handshake watchdog cancels stalled attempts (`1.5 s` connect / `2.0 s` handshake), places failing targets on a short `3 s` backoff in `ANY` mode, and resumes scanning so multi-host races cannot deadlock.
  - Restored NV bonds (`SLE_PAIR_PAIRED`) explicitly trigger `sle_pair_remote_device()` to re-enable link encryption before MTU exchange, and `auth_complete_cb` clears stale/mismatched keys automatically.
  - While single-board Wi-Fi DAP is `READY`, while a wired USB-UART DAP session holds the local SWD port, or throughout an active wired binary session (`BIN_SESSION_FLAG_WIRED` / wired DAP traffic until exit or role switch), `TARGET` SLE radio is paused so nearby unpinned SLE hosts cannot hijack the target board between debug operations.
- **Link Parameters**: Negotiates `MTU 1500`, `DLE 1500`, `4M PHY / MCS 10 / 16:1 pilot` (candidate adaptive tiers: Tier 0 `4M/MCS10/16:1`, Tier 1 `4M/MCS6/4:1`, Tier 2 `2M/MCS6/16:1`, Tier 3 `2M/MCS4/4:1`; idle, interactive, Flash, and `>= -88 dBm` prioritize 4M; downshift requires fresh RSSI + independent non-overload streaming loss; `STREAM_STOP` clears the old window and schedules recovery back to Tier 0; transient 4M failures back off without permanently locking out 4M while explicit capability-unsupported peers pin `min_tier=2`), default `0x0C` (`1.50 ms`) interactive connection interval (serialized single-in-flight parameter controller: boosted to `0x20` / `4.00 ms` while SLE autonomous streaming runs, deferred `150 ms` restore after confirmed clean `STREAM_STOP` cancelled on immediate re-`START` or explicit `SET_INTV`, preserving user-configured interval), `3.0 s` (`0x12C`) supervision timeout, zero slave latency, and periodic RSSI polling (`sle_read_remote_device_rssi`).
- **In-Flight Expiry & Safe Retry**: Binary SLE commands separate non-idempotent/write (`3.5 s`), `STREAM_STOP` (`2.2 s`), and strictly side-effect-free `STATS`/safe-address `< 0x40000000` aligned read (`2.0 s`) in-flight deadlines. Writes, `STREAM_START`, `EXPECT`, mixed batches, and peripheral/MMIO addresses (`>= 0x40000000`) never blindly re-sequence; timed-out `STREAM_STOP` reconciles via `STREAM_STATS` + SID verification before any bounded fresh-seq retry. Cleanly stopped non-dirty sessions (`AUTO_ATTACH` / `SYNTHETIC` / `KEEP_CONNECTED` after confirmed remote `DAP_Disconnect`) exit without restarting the SLE link.
- **Air Frame**:
  - `[tag (u32le), dap_payload (1..1024 B)]` — normal CMSIS-DAP request / reply. The binary UART host assigns its own radio tag so delayed radio replies cannot match reused UART sequence numbers.
    The two high bits of binary DAP tags are `10` for standard clients and `11` for the native backend. SLE targets echo the tag.
  - `[0x53430000 | seq16, ctrl_payload]` — autonomous stream control request / reply.
  - `[0x53440000 | frame_seq16, stream_batch_payload (24..1452 B)]` — unidirectional Target → Host stream batch notification (`~1200 B` default, zero per-frame ACK).

---

## 3.1 Onboard Autonomous Timed Sampling & Unidirectional Streaming

Instead of issuing per-sample round-trips from PC, the host sends one `STREAM_START` control packet (`subcmd=0x01`) specifying the target variable address list (`1..48` entries of `addr`, `size` 1/2/4 B, MEM-AP or DP register), sample rate (`1..100000 Hz`), SWD clock, and batch parameters (`max_batch_bytes` default `1200`, max `1452`, `max_flush_ms` default `20`):

- **Unified Across SLE, Wi-Fi, and Wired UART**: The exact same hardware-timer SWD sampler runs on the Target WS63 for all three transports:
  - **SLE wireless**: `BIN_CMD_STREAM_CTRL_SLE` (`0x08`) -> SLE `0x5343xxxx` / `0x5344xxxx` -> Host WS63 16-slot SPSC ring -> 2 Mbps binary UART `BIN_CMD_STREAM_DATA` (`0x0A`).
  - **SLE batch limit**. For SLE, both the default and an explicit valid byte limit are capped at the negotiated MTU minus 12 bytes. The START response reports the actual whole-record batch size, including the 24-byte header. UART and Wi-Fi limits are unchanged.
  - **Wired USB-UART**: `BIN_CMD_STREAM_CTRL_WIRED` (`0x09`) -> local Target WS63 `E528H_STREAM_SINK_UART` with 80 ms backpressure waiting across 16+16 ring slots -> 2 Mbps binary UART `BIN_CMD_STREAM_DATA` (`0x0A`). While wired streaming runs, idle SLE advertising/scanning is paused to eliminate radio IRQ jitter, and `STREAM_STOP` drains pending UART stream frames (including `FINAL`) before replying so subsequent OpenOCD commands see a clean, idle UART and SWD bus.
  - **Wi-Fi TCP & Host TCP Bridge**: `TCP_STREAM_CTRL_REQ` (`3`) / `TCP_STREAM_CTRL_RSP` (`4`) / `TCP_STREAM_DATA` (`5`) over TCP port `4441` (directly on the Wi-Fi board or through `near-dap`'s `OpenOcdTcpBridge` on `127.0.0.1:4441` for wired, SLE, or Wi-Fi backends).
- **Hardware Timer**: Target WS63 drives dedicated `TIMER_2` in hardware periodic mode from the board TCXO (`24 MHz` or `40 MHz`, dynamically queried via `timer_porting_clock_value_get()`), eliminating LiteOS 10 ms tick jitter and cumulative drift.
- **Direct SRAM SWD Plan**: Single-variable MEM-AP sampling writes `AP_CSW` (`AddrInc=Off`) and `AP_TAR` once at start, then uses ADIv5 cross-sample read pipelining (`>=500 Hz`, 1 `AP_DRW` transaction per sample, flushed by `DP_RDBUFF` on stop or inline `MEM_OP`) or 2 SWD transactions at low rates. Architectural SRAM variables (`0x20000000..0x3FFFFFFF`) are sorted by aligned 32-bit word address to coalesce same-word sub-fields and maximize `AddrInc=Single` pipelined `AP_DRW` bursts (`L + 2` transactions for `L` words), with uniform `AddrInc=Single` CSW avoiding redundant `AP_CSW` writes between runs; peripheral and DP registers preserve original order and access width.
- **Stream Batch Header (24 bytes, `<BBHIIQHBB`)**:
  - `version (u8=1)`, `flags (u8: bit0=delta16_ts, bit1=final, bit2=overrun, bit3=swd_err, bit4=ring_drop)`, `session_id (u16le)`, `frame_seq (u32le)`, `first_sample_idx (u32le)`, `base_ts_us (u64le)`, `sample_count (u16le)`, `record_bytes (u8)`, `var_count (u8)`.
  - Followed by `sample_count` packed records: `[ts_us_lo32 (u32le) | dt_us (u16le)]` + `[var_0 .. var_{K-1}]`.
- **Inline Tuning (`STREAM_SUBCMD_MEM_OP = 0x04`)**: While a real SWD stream is running, the owning session can send `[0x04, op(0=READ/1=WRITE), size(1/2/4), ap_index, addr(u32le), value(u32le)]` over the stream control channel (`BIN_CMD_STREAM_CTRL_WIRED`, `BIN_CMD_STREAM_CTRL_SLE`, or `TCP_STREAM_CTRL_REQ`). The sampler executes the single SWD read/write in the gap between samples without stopping the stream, checks `DP_CTRL_STAT.STICKYERR` after `DP_RDBUFF`, and replies `[0x04, status, size, ack, addr(u32le), value(u32le)]` (returning `UNAVAILABLE` / `6` if stream worker tasks are uninitialized).
- **Inline Batched Memory Ops (`STREAM_SUBCMD_MEM_OP_BATCH = 0x05`, `E528H_FEAT_STREAM_MEM_BATCH = 1 << 8`)**: While a real SWD stream is running, the owning session can send `[0x05, count(1..64), ap_index, flags(0)]` followed by `count` 10-byte entries `[op(0=READ/1=WRITE/2=EXPECT), size(1/2/4), addr(u32le), value(u32le)]`. The sampler executes the entire sequence in one inter-sample gap (coalescing adjacent same-width `READ` entries within a 1 KiB ADIv5 TAR page using `AddrInc=Single` bursts, checking `DP_CTRL_STAT.STICKYERR` after each read/write/expect, and short-circuiting on `EXPECT` mismatch before any following write) and replies `[0x05, status, completed_count, last_ack]` followed by `completed_count` `u32le` values (`status = 7` / `STREAM_STATUS_VALUE_MISMATCH` on an `EXPECT` mismatch, with the observed value stored at `completed_count - 1`).
- **Target Reset Auto-Recovery, Sub-ms Yield & Stage Diagnostics**: With `STREAM_FLAG_AUTO_ATTACH`, 3+ consecutive SWD errors trigger rate-limited (`10 Hz`) automatic SWD re-attach so the stream resumes after a target reset. Setting `STREAM_FLAG_SKIP_SWD_ERR` (`bit 4`) skips failed samples instead of emitting zero-filled records; `STREAM_STATS` bytes `6..7` expose `last_err_var_idx` (`0xFF` = none) and `last_err_ack`. Cooperative sampler yields use microsecond-precision `TIMER_INDEX_1` waits (`500–800 µs`) instead of `10 ms` LiteOS tick sleeps, and TX-ring backpressure (`>= 12/16` slots) yields only when the sampler has run unyielded (`>= 1 ms`), setting `STREAM_BATCH_FLAG_RING_DROP` (`bit 4`) on the next batch if any batch was dropped.
  - `STREAM_STATS` / `STREAM_STOP` responses preserve the 64-byte legacy prefix and append an optional 24-byte ASCII `STG1` block at offset `64..87`: five little-endian `uint32` counters (`batches_dropped_ring`, `batches_dropped_tx`, `batches_dropped_preempt`, `sle_credit_wait_us`, `sle_tx_submit_ok`).
- SWD ownership follows wired, SLE, then Wi-Fi priority. A higher-priority session can take over after the current SWD command completes or the sampler and its sender release the port. A real `STREAM_START` on the same or a lower-priority transport returns `BUSY` (`3`) while another debugger owns the port. `DAP_Info` remains available. A preempted client reestablishes its context with `DAP_Connect` or starts a new stream. After a normal `STREAM_STOP`, `KEEP_CONNECTED` retains SWD ownership for the starting session until it disconnects, sends `DAP_Disconnect`, or is preempted.
- **Stop, keepalive, and readiness**:
  - `STREAM_START` bytes `18..19` (`u16le`, previously reserved zero) carry an optional `keepalive_ms` timeout (`0` = disabled for backward compatibility; non-zero clamped to `>= 500 ms`). When enabled, any incoming control/DAP traffic (such as periodic `STREAM_STATS` or `BIN_CMD_PING`) refreshes the timer; if the PC crashes silently, wired/Wi-Fi targets stop sampling and release SWD automatically, and an SLE Host sends `STREAM_STOP` to the Target.
  - Stream status `STOP_TIMEOUT` (`5`) means sampling was asked to stop and the workers are still draining; a subsequent `STREAM_STOP` or `STREAM_STATS` can query the result. `UNAVAILABLE` (`6`) means that required sampler resources or worker tasks failed to initialize.
- **Benchmark throughput** uses the PC monotonic interval from the `STREAM_START` request to delivery of the last counted batch. Target sample rates and sample-spacing statistics use board timestamps.

---

## 4. CMSIS-DAP TCP Framing (Wi-Fi Board & Host `OpenOcdTcpBridge`, Port `4441`)

Matches the OpenOCD CMSIS-DAP TCP backend protocol over port `4441`, extended with non-conflicting packet types `3/4/5` for autonomous high-speed streaming:

```text
+-----------+-------+------+----------+--------------------+
| Signature |  Len  | Type | Reserved |      Payload       |
|  "DAP\0"  | u16le |  u8  | / SeqLo8 |   1..1452 bytes    |
+-----------+-------+------+----------+--------------------+
     4 B       2 B     1 B      1 B           Len B
```

- `Type`:
  - `1` = CMSIS-DAP Request (`Len <= 1024`, `Reserved = 0`)
  - `2` = CMSIS-DAP Response (`Len <= 1024`, `Reserved = 0`)
  - `3` = Autonomous Stream Control Request (`Len <= 1024`, `Reserved = 0`)
  - `4` = Autonomous Stream Control Response (`Len <= 1024`, `Reserved = 0`)
  - `5` = Unsolicited Autonomous Stream Data Batch (`Len <= 1452`, byte 7 = `frame_seq & 0xFF`, `1452 + 8 = 1460 B` full TCP MSS)
- **OpenOCD compatibility**: Standard OpenOCD clients only send `Type=1` and never receive `Type=5` frames. Wi-Fi firmware and unnegotiated host TCP connections report `DAP_Info(PacketCount) = 1`. An explicit `max_packet_count` on the Python bridge selects a fixed cap and disables negotiation.
- **Optional SLE pipeline**: At the first PacketSize query on each eligible TCP connection the bridge checks live status with one PING. Missing or failed status keeps the connection at one request. A ready, pipelined 2 Mbps SLE host with 4M PHY, active RX DMA, 1024-byte packets, a `1.50 ms` (`0x0C`) interval, and `sle_rssi >= -75 dBm` (or unknown `0`; test-only `bypass_rssi_gate` isolates the RSSI gate while preserving all other checks) can append `44 41 50 50 01` to the `00 02 00 04` PacketSize reply. This padding is outside the DAP_Info byte count, inside the TCP length. Both Python and EmberProbe bridges record per-connection negotiation telemetry (offered limit, DAPP v1 ack, final `PacketCount`, and peak in-flight requests).
- A new PacketSize query replaces the pending offer. Other commands can intervene. The next PacketCount query consumes it, whether or not the client appends the matching tag to `00 FE`. The bridge strips the echo before forwarding. A match enables up to three requests on this connection, subject to backend and device limits. Old OpenOCD ignores padding and receives one. Use a fixed cap of one for clients requiring exact-length replies. Never replay writes after a transport failure.
- A `Type=1` request with payload `07` cancels the sending client's active DAP transfer. The response to the original transfer reports the completed count. The abort has no `Type=2` response. The host enables this behavior for the exact `DAP_Info(0x09)` strings `Near-DAP 2` and `Near-DAP 2 Fast-R4`. The TCP bridge continues to advertise `Near-DAP 2`.
- The host retires the TCP connection when a stream control reply times out or carries the wrong subcommand. The same connection carries all bytes of a frame. The probe closes the connection when a send fails.
- **Low-Latency Wi-Fi Firmware Optimizations & Resilience**:
  - Disables small-packet TX A-MSDU while Wi-Fi DAP is active (`hwifi_set_amsdu_tx_active(0)`).
  - Registers a lightweight ITCM HMAC TX netbuf hook (`WIFI_HMAC_HOOK_TX_BRIDGE_IN`) tagging interactive TCP `sport == 4441` frames to bypass 8-MPDU aggregation holds, while automatically allowing bulk Wi-Fi autonomous stream batches (`>600 B`) to use 802.11ax DMAC A-MPDU high-throughput aggregation and coalesced zero-copy `lwip_writev` transmission.
  - Coalesces pipelined TCP requests/responses up to `DAP_PACKET_COUNT` (`6`).
  - Tight TCP keepalive (`3 s` idle, `1 s` interval, `3` probes) and `2.5 s` stale-client handover: if the allowlisted IPv4 opens a replacement connection after the previous idle non-streaming client stops sending for `>= 2.5 s`, the probe retires the stale socket and hands off cleanly. Unauthorized peers are closed immediately, counted in `DENIED_COUNT`, and trigger a 4-second solid red LED error alert.
  - **Allowlist-Gated UDP LAN Discovery (Port `4441`)**: When `READY`, the probe listens on UDP `4441` for datagrams starting with `NEARDAP?` from the configured allowlisted IPv4 only, replying `NEARDAP!1,<MAC>,<IPV4>,<PORT>,<RSSI>,<CHANNEL>,<BUSY>\n`. Unauthorized senders receive no response.

## 5. WS2812 RGB Status LED (GPIO 05)

Steady states (`READY`, active SWD/streaming, `ERROR`) snap immediately with a single 24-bit pixel write and perform **zero** 30 µs IRQ-off writes while steady. Smooth gamma-shaped breathing is used only for power-up, idle wireless pairing/connecting, and non-streaming board identify:

| Priority | State | Color & Pattern |
| ---: | --- | --- |
| 1 | Identify (`AT+E5ID` / `BIN_CMD_IDENTIFY`) | Bright fast-pulsing white when idle; automatically downgraded to steady bright white during autonomous streaming to eliminate 30 µs IRQ-off jitter |
| 2 | Boot alive (`300 ms` on power-up) | Soft white fade-in pulse |
| 3 | Error / alert (Wi-Fi `RETRY`, unauthorized peer denied, SWD `NO_ACK`/`WAIT`/parity error, 3+ consecutive stream SWD errors, `STREAM_START` SWD/timer failure, or UART binary fallback) | Steady red (`0x001600` GRB; clears automatically on SWD recovery or timeout) |
| 4 | Active SWD access or autonomous streaming (no protocol-speed distinction; `UART > SLE > Wi-Fi` priority; includes SLE Host forwarding) | Steady bright mode color (`1 s` hold after last DAP command, `2 s` refresh during SLE Host streaming, cleared immediately on `DAP_Disconnect` / stream stop): **Cyan** = Wired USB-UART, **Blue** = SLE, **Warm amber** = Wi-Fi |
| 5 | Idle & ready (Wired binary session, SLE `READY`, Wi-Fi `READY`, or held SWD owner with no errors) | Steady soft **Green** (`0x060000` GRB) |
| 6 | Wireless connecting / waiting for peer (when no transport is ready yet; binary UART falls back to steady **Green** when radios are idle) | **Amber** medium breath (`Wi-Fi JOINING/DHCP`), **Blue** double-pulse (`SLE CONNECTING`), medium **Blue** breath (`SLE SCAN`), dim **Blue** slow breath (`SLE ADV`) |

## 6. USB/IP and TCP Access to a Shared Backend

USB/IP enumeration and `DAP_Info` queries can run alongside another client's session. The first client to submit a stateful DAP command or start streaming holds the shared backend until its frontend connection closes. To switch from USB/IP to the OpenOCD TCP bridge, close the USB/IP session first.

Each USB/IP session can hold 64 pending IN transfers and reserves up to 32 KiB for outstanding DAP replies at the endpoint packet size. Submissions beyond either limit receive `ENOSPC`. Unlinking an IN transfer returns its queue entry. Control IN replies respect both `wLength` and the URB's buffer capacity.
