#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Linux dual-UART SLE bench. Only synthetic streams, no MCU memory operations."""

import argparse
import json
import pathlib
import struct
import sys
import time
from concurrent.futures import ThreadPoolExecutor, wait
from contextlib import ExitStack, closing
from datetime import datetime

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "host"))
from near_dap.backends import SerialDapBackend  # noqa: E402
from near_dap.constants import BIN_STREAM_MAX_PAYLOAD  # noqa: E402
from near_dap.protocol import StreamVar, parse_at_stat_line  # noqa: E402
from near_dap.stream_benchmark import run_stream_case  # noqa: E402


# Only the opt-in lab image exposes this read-only BIN query.
BIN_RF_POWER = 0x11
POWER_DBM = (-6, -2, 2, 6, 10, 14, 16, 20)


def verify_power(value, request, original=None):
    level, dbm, limit, boot = map(int, value.split(","))
    if not 0 <= level <= boot <= limit < len(POWER_DBM) or POWER_DBM[level] != dbm:
        raise RuntimeError(f"Invalid power tuple: {value}")
    if (request == "DEFAULT" and level != boot) or (request != "DEFAULT" and str(dbm) != request):
        raise RuntimeError(f"Power readback mismatch for {request}: {value}")
    if original and original.split(",")[2:] != value.split(",")[2:]:
        raise RuntimeError("Power ceiling or boot level changed")


class Uart:
    def __init__(self, port):
        import serial

        self.io = serial.Serial(None, 115200, timeout=0.04, write_timeout=2, exclusive=True)
        self.io.port = port
        self.io.rts = self.io.dtr = False
        self.io.open()
        self.trace = None

    def set_baudrate(self, baud):
        self.io.baudrate = baud

    def flush_input(self):
        self.io.reset_input_buffer()

    def write(self, data):
        if self.io.write(data) != len(data):
            raise IOError("Short UART write")

    def cancel_io(self):
        self.io.cancel_read()

    def read_some(self, limit):
        block = self.io.read(min(limit, max(1, self.io.in_waiting)))
        trace = self.trace
        if trace is not None:
            trace.extend(block)
        return block

    def readline(self, timeout_s):
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            line = self.io.readline().decode("ascii", "replace").strip()
            if line:
                return line
        return None

    def at(self, command, timeout=1.2):
        self.flush_input()
        self.write(("\r\nAT+" + command + "\r\n").encode("ascii"))
        key = "+" + command.split("=")[0].rstrip("?") + ":"
        deadline = time.monotonic() + timeout
        value = None
        while time.monotonic() < deadline:
            line = self.readline(0.1)
            if not line:
                continue
            if line.startswith(key):
                value = line[len(key) :]
            if line == "OK":
                return value or ""
            if line.startswith("ERROR"):
                raise RuntimeError(f"{self.io.port} rejected {command}")
        raise TimeoutError(f"{self.io.port} no response to {command}")

    def close(self):
        # The ExitStack owns both ports through BIN teardown and AT restoration.
        pass


def read_board(slot, mac):
    status = parse_at_stat_line("+E5STAT:" + slot.at("E5STAT?"))
    if not status or status["local_mac"] != mac or status["board_mode"] != "SLE":
        raise RuntimeError(f"Expected SLE board {mac}, got {status}")
    if status["swd_owner"] != "NONE":
        raise RuntimeError("SWD already in use")
    if status["link_state"] not in ("IDLE", "ADV"):
        raise RuntimeError(f"Board busy: {status}")
    return status


def capture(args, out):
    with ExitStack() as stack:
        host = Uart(args.host)
        stack.callback(host.io.close)
        target = Uart(args.target)
        stack.callback(target.io.close)
        time.sleep(1.4)
        for name, slot, mac, dbm in (
            ("target", target, args.target_mac, args.target_power),
            ("host", host, args.host_mac, args.host_power),
        ):
            status = read_board(slot, mac)
            info = out[name] = {
                "port": slot.io.port,
                "status": status,
                "version": slot.at("E5VER?"),
                "peer": slot.at("E5PEER?"),
                "requested": dbm,
            }
            if info["version"].split(",")[4] != "NONE":
                raise RuntimeError("SWD already in use")
        if out["host"]["peer"] != args.target_mac or out["target"]["peer"] not in ("ANY", args.host_mac):
            raise RuntimeError("Use an explicitly paired Host and its matching Target")

        def restore():
            for slot in (target, host):
                slot.set_baudrate(115200)
                slot.io.dtr = slot.io.rts = True
            time.sleep(0.12)
            for slot in (target, host):
                slot.io.rts = slot.io.dtr = False
            time.sleep(1.45)
            for name, slot in (("target", target), ("host", host)):
                info = out[name]
                if info["requested"] is not None:
                    info["restored"] = slot.at("E5PWR?")
                    verify_power(info["restored"], "DEFAULT", info.get("before"))
                    if slot.at("E5PEER?") != info["peer"]:
                        raise RuntimeError(f"{name} did not return to boot power and original pairing")

        if args.host_power is not None or args.target_power is not None:
            stack.callback(restore)
        for name, slot in (("target", target), ("host", host)):
            info = out[name]
            dbm = info["requested"]
            if dbm is not None:
                info["before"] = slot.at("E5PWR?")
                verify_power(info["before"], "DEFAULT")
                slot.at("E5PWR=" + dbm)
                info["applied"] = slot.at("E5PWR?")
                verify_power(info["applied"], dbm, info["before"])
            print(name, info, flush=True)
        if args.trace_uart:
            trace_file = stack.enter_context(args.out.with_suffix(".uart").open("xb"))
            host.trace = bytearray()
            stack.callback(trace_file.write, host.trace)
            out["trace"] = trace_file.name
        start = time.monotonic()
        with closing(
            SerialDapBackend(
                args.host, wireless=True, port_factory=lambda *a, **kw: host, high_baud=args.baud, link_wait_s=10
            )
        ) as backend:
            out["connect_s"] = round(time.monotonic() - start, 3)
            out["baud"] = host.io.baudrate
            if out["baud"] != args.baud:
                raise RuntimeError(f"Unexpected UART rate: {out['baud']}")
            if not backend.binary_mode or backend.last_status["peer_mac"] != args.target_mac:
                raise RuntimeError("Unexpected binary peer")

            def sample(phase):
                st = backend.query_status()
                if not st or not st["host_ready"] or st["peer_mac"] != args.target_mac:
                    raise RuntimeError("Peer lost")
                target_ver = target.at("E5VER?").split(",")
                if target_ver[4] != "NONE":
                    raise RuntimeError("SWD owner changed during synthetic test")
                row = {
                    "phase": phase,
                    "t": round(time.monotonic() - start, 3),
                    "host_rx": st["sle_rssi"],
                    "target_rx": int(target_ver[5]),
                    "phy": st["tx_phy"],
                    "mcs": st["mcs"],
                    "interval": st["conn_interval"],
                    "features": st.get("features"),
                }
                out["link"].append(row)
                print(row, flush=True)

            for _ in range(args.polls):
                time.sleep(1.1)
                sample("idle")
            cases = [("steady", 400, False), ("air", 4000, True)]
            if args.sustained:
                cases.append(("sustained", args.sustained, True))
            for case, rate, sink in cases:
                duration = args.air_seconds if case == "air" and args.air_seconds else args.seconds
                params = dict(
                    name=case,
                    variables=[StreamVar(0x20000000 + 4 * i) for i in range(16)],
                    sample_rate_hz=rate,
                    delta_ts=True,
                    synthetic=True,
                    duration_s=duration,
                    host_sink_only=sink,
                    max_batch_bytes=BIN_STREAM_MAX_PAYLOAD,
                )
                out["incomplete_case"] = {"name": case, "requested_rate_hz": rate, "duration_s": duration}
                if sink and duration >= 10:
                    # Poll only during long Host-sink tests, leaving START and STOP undisturbed.
                    with ThreadPoolExecutor(max_workers=1) as worker:
                        end = time.monotonic() + duration
                        future = worker.submit(run_stream_case, backend, **params)
                        while end - time.monotonic() > 7 and not wait([future], timeout=5).done:
                            sample(case + "_active")
                        result = future.result()
                else:
                    result = run_stream_case(backend, **params)
                out["captures"][case] = result
                print(
                    case,
                    result["valid_result"],
                    result["zero_loss"],
                    result["host_sle"]["sle_rx_KiB_per_s"],
                    result["target"]["samples_dropped_overrun"],
                    result["delivery_failures"],
                    flush=True,
                )
                if not result["control_ok"]:
                    raise RuntimeError("Unconfirmed stream stop")
                sample(case)
                del out["incomplete_case"]
            if args.host_power is not None:
                reply = backend._bin_command_active(BIN_RF_POWER)
                if not reply or reply[0] != 0 or len(reply[1]) != 4:
                    raise RuntimeError(f"Host RF power query failed: {reply}")
                out["host"]["after"] = ",".join(map(str, struct.unpack("<BbBB", reply[1])))
                backend.query_status()
            if args.target_power is not None:
                out["target"]["after"] = target.at("E5PWR?")
            for name in ("host", "target"):
                info = out[name]
                if info.get("after") != info.get("applied"):
                    raise RuntimeError(f"{name} power changed during test")
        out["closed"] = True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    for name in ("host", "target"):
        ap.add_argument("--" + name, required=True)
        ap.add_argument("--" + name + "-mac", required=True)
        ap.add_argument("--" + name + "-power", choices=["DEFAULT", *map(str, POWER_DBM)])
    ap.add_argument("--baud", type=int, choices=[921600, 1500000, 2000000], default=2000000)
    ap.add_argument("--sustained", type=int, help="Extra Host-sink test at this sample rate")
    ap.add_argument("--seconds", type=float, default=3)
    ap.add_argument("--air-seconds", type=float, help="Override duration of the 4000 Hz stress run")
    ap.add_argument("--trace-uart", action="store_true", help="Save Host BIN input beside the JSON as a .uart file")
    ap.add_argument("--polls", type=int, default=4)
    ap.add_argument("--out", type=pathlib.Path, required=True)
    args = ap.parse_args()
    if (
        not 0 < args.seconds <= 3600
        or args.polls < 1
        or (args.sustained is not None and not 1 <= args.sustained <= 4000)
    ):
        ap.error("Invalid duration, idle sample count or sustained rate")
    if args.air_seconds is not None and not 0 < args.air_seconds <= 3600:
        ap.error("Invalid air stress duration")
    args.out.parent.mkdir(parents=True, exist_ok=True)
    data = {"start": datetime.now().astimezone().isoformat(), "link": [], "captures": {}}
    with args.out.open("x", encoding="utf-8") as f:
        try:
            capture(args, data)
        except Exception as exc:
            data["error"] = str(exc)
            raise
        finally:
            json.dump(data, f, indent=2)
            f.write("\n")


if __name__ == "__main__":
    main()
