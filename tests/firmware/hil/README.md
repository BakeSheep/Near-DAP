# Near-DAP Hardware-in-the-Loop (HIL) Stress Tests

This directory holds opt-in hardware-in-the-loop (HIL) validation scripts that exercise real E528H-WS63 Near-DAP boards and an attached Cortex-M target MCU (such as STM32H750). These scripts are **not** run by `python -m unittest discover -s tests` because they require live hardware.

## Scripts

- `stress_hil.py` (implementation in `stress/`): unified wired and dual-board SLE full stress suite.
- `takeover.py`: wired preemption / takeover latency benchmark against an active SLE or Wi-Fi stream.

## Prerequisites

- Python 3.8+ (stdlib only, no third-party packages required).
- For `openocd` and `gdb` phases:
  - An OpenOCD binary supporting `cmsis-dap backend tcp` (auto-discovered from `PATH` or EmberProbe's bundled xPack OpenOCD, or specify `--openocd PATH`).
  - `arm-none-eabi-gdb` on `PATH` (or specify `--gdb PATH`).
  - A target ARM ELF32 firmware image via `--elf path/to/target.elf`.
- Target symbols (`uwTick`, contiguous/discrete RAM arrays, scratch/inline-write RAM, optional FreeRTOS/probe-lab symbols) are auto-resolved from `--elf` via `near_dap.elf_symbols`. When `--elf` is omitted, `openocd` and `gdb` are skipped automatically and SWD/protocol/streaming tests use generic Cortex-M defaults.

## Wired Full Stress (`--mode wired`)

Connect a single Near-DAP board (`--port`) directly to the target MCU SWD header:

```bash
# Full wired suite (AT/binary protocol, CMSIS-DAP/Fast-R4/MEM-AP, streaming + 30s endurance, USB/IP + TCP bridge, OpenOCD Flash, GDB)
python tests/firmware/hil/stress_hil.py \
  --mode wired \
  --port COMx \
  --elf path/to/target.elf \
  --output-json build/hil_wired_results.json \
  --output-md build/hil_wired_report.md
```

Available wired phases (`--phases`):
- `protocol`: AT control plane, multi-baud binary sweep (`115200..2000000`), 20x enter/exit cycling, `NEW_SESSION` 8-slot cache & nonce rotation, `seq=0`/out-of-order/CRC/noise/truncated-frame recovery, 3x 2 Mbps crash self-recovery, and `BIN_CMD_REBOOT` NV preservation (pass `--skip-reboot` to skip reset).
- `dap`: `DAP_Info`, `DAP_SWJ_Clock` 1000 Hz floor, `DAP_Delay`, monotonic `TIMESTAMP`, `CRIT-01` capacity guards, `FW-M2` `MATCH_VALUE`, `ExecuteCommands`/`QueueCommands`, async `BIN_CMD_TRANSFER_ABORT`, Fast-R4 + 6-deep pipeline (`500 kHz..12 MHz`), and 32 KiB Flash SHA-256 + 8,000x AP writes (`idle_cycles=0` floor).
- `stream`: stream control boundary/busy guards, synthetic + 1/4/8/16/48-variable contiguous/discrete matrix, mixed-width coalescing (`1B/1B/2B + 4B + periph + DPIDR`), rapid cycling + `KEEP_CONNECTED`, inline `MEM_OP` + MPU fault recovery, 1000 ms keepalive auto-stop, and sustained endurance (`--endurance-s 30`).
- `bridge`: `UsbipServer` v2 (512 B Bulk + 4-deep pipeline + `UNLINK` + shared `OpenOcdTcpBridge` contention/handover), `OpenOcdTcpBridge` `w=1`/`w=6` benchmark + TCP streaming (`Types 3/4/5`) + inline `MEM_OP`, and `UsbipServer` v1 (HID 64 B).
- `openocd`: pre-flash `verify_image`, byte-exact `dump_image` vs ELF `PT_LOAD` image, and repeated `program verify reset exit` stress (`4/8/12 MHz`; pass `--skip-flash` for read-only runs).
- `gdb`: persistent OpenOCD (`-rtos FreeRTOS` when RTOS symbols are present) + `arm-none-eabi-gdb` batch debug stress (threads, 20x `hbreak`, 50x `stepi`, live RAM write/restore, 20x `halt`/`resume`).
- `verify`: final 115200 AT/NV sanity + live target SWD `DPIDR` & tick check.

## Dual-Board SLE Full Stress (`--mode sle`)

Connect the Host Near-DAP board to `--port`, with the paired Target Near-DAP board wired to the target MCU SWD header:

```bash
# Full dual-board SLE suite (runs streaming under default sle_interval=0 auto-boost)
python tests/firmware/hil/stress_hil.py \
  --mode sle \
  --port COMx \
  --elf path/to/target.elf \
  --output-json build/hil_sle_results.json \
  --output-md build/hil_sle_report.md
```

Available SLE phases (`--phases`):
- `link`: SLE link negotiation (`PHY/MCS/MTU/RSSI`), remote Target `DAP_Info`, dynamic interval switching (`0x0C/0x10/0x20/0x40/0x0C`), legacy `AT+E5SLE`, 5x full radio teardown -> encrypted NV-bond reconnect (`CRIT-03`), and 10x binary session cycling.
- `dap`: SLE `CRIT-01` guards, async `BIN_CMD_TRANSFER_ABORT`, mid-flight `NEW_SESSION` retirement (zero stale reply leakage), SLE Fast-R4 + 6-deep pipeline, and SLE 32 KiB Flash SHA-256 + 2,000x AP writes (`idle_cycles=0`).
- `sle-reg`: targeted regression suite for **Bug SLE-1 / SLE-2 / SLE-3**:
  - `PROBE A`: SLE TX ACB credit exhaustion (`792 KiB/s` synthetic @ `4.00 ms`) confirming no busy-spin (`sle_credit_waits/s < 5000`, `0` drops).
  - `PROBE B`: 6x back-to-back 25 kHz cycling under default `sle_interval=0` (`0` mid-stream `32->12` downgrades).
  - High-repetition back-to-back A/B cycling (`50x` explicit `SET_INTV`, `50x` `sle_interval=0` w/ interleaved `DAP_Info`, `30x` `sle_interval=0` `0 ms` pause).
  - Mixed-rate sweep across `(intv=0, pause=0s)`, `(intv=0, pause=0.35s)`, and `(intv=0x20, pause=0s)`.
- `stream`: SLE auto-boost (`1.50 -> 4.00 -> 1.50 ms`) & MTU batch cap, 4M PHY `host_sink_only` ceiling, 14-case synthetic & real 1–48 variable matrix, mixed-width stream, rapid cycling, inline `MEM_OP` + MPU recovery, Host-monitored 1000 ms keepalive auto-stop, and 30 s sustained endurance.
- `bridge`, `openocd`, `gdb`, `verify`: SLE wireless equivalents of the bridge, OpenOCD Flash (`4M/1.5ms`, `8M/4.0ms`, `8M/1.5ms`, `12M/4.0ms`), GDB FreeRTOS, and final board health phases.

## Fast Smoke Examples

```bash
# Fast SLE-1/2/3 regression + health check (~35 s)
python tests/firmware/hil/stress_hil.py --mode sle --port COMx --elf path/to/target.elf --phases sle-reg verify --quick

# Non-destructive OpenOCD verify/dump + bridge smoke
python tests/firmware/hil/stress_hil.py --mode sle --port COMx --elf path/to/target.elf --phases bridge openocd verify --skip-flash --quick
```
