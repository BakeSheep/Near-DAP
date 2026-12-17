#!/usr/bin/env node
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Near-DAP Contributors
//
// Optional EmberProbe end-to-end benchmark helper.
// Dynamically loads `NearDapSamplingSession` and `withNearDapFlashEndpoint` from a
// local EmberProbe checkout without modifying EmberProbe source code.

"use strict";

const fs = require("fs");
const crypto = require("crypto");
const path = require("path");
const { spawn } = require("child_process");

function parseArgs(argv) {
    const out = {};
    for (let i = 2; i < argv.length; i++) {
        const arg = argv[i];
        if (arg.startsWith("--")) {
            const key = arg.slice(2);
            const next = argv[i + 1];
            if (!next || next.startsWith("--")) {
                out[key] = true;
            } else {
                out[key] = next;
                i++;
            }
        }
    }
    return out;
}

function sleep(ms) {
    return new Promise((resolve) => setTimeout(resolve, ms));
}

function runOpenOcd(openocdBin, host, port, minTimeoutMs, elfPath, swdKhz, targetCfg) {
    return new Promise((resolve, reject) => {
        const elfPosix = elfPath.replace(/\\/g, "/");
        const args = [
            "-c",
            "adapter driver cmsis-dap",
            "-c",
            "cmsis-dap backend tcp",
            "-c",
            `cmsis-dap tcp host ${host}`,
            "-c",
            `cmsis-dap tcp port ${port}`
        ];
        if (minTimeoutMs > 0) {
            args.push("-c", `cmsis-dap tcp min_timeout ${minTimeoutMs}`);
        }
        args.push(
            "-c",
            "transport select swd",
            "-f",
            targetCfg,
            "-c",
            "reset_config none",
            "-c",
            `adapter speed ${swdKhz}`,
            "-c",
            `program {${elfPosix}} verify reset exit`
        );
        const started = process.hrtime.bigint();
        const child = spawn(openocdBin, args, { stdio: ["ignore", "pipe", "pipe"] });
        child.once("error", reject);
        let output = "";
        child.stdout.on("data", (d) => {
            output += d.toString("utf8");
        });
        child.stderr.on("data", (d) => {
            output += d.toString("utf8");
        });
        child.on("close", (code) => {
            const elapsedS = Number(process.hrtime.bigint() - started) / 1e9;
            const progOk = output.includes("** Programming Finished **");
            const verOk = output.includes("** Verified OK **") || /verified\s+\d+\s+bytes/.test(output);
            resolve({
                ok: code === 0 && progOk && verOk,
                returncode: code,
                total_s: Number(elapsedS.toFixed(3)),
                programming_finished: progOk,
                verified_ok: verOk,
                error_tail: code === 0 ? undefined : output.trim().split(/\r?\n/).slice(-6)
            });
        });
    });
}

async function runSamplingCase(NearDapSamplingSession, sessionOpts, name, layout, addrs, warmupMs, measureMs) {
    // Session.stop() can swallow a transport STOP exception. Observe the actual
    // replies through the injected factory, without changing the extension.
    const control = [];
    const transportFactory = (opts) => {
        const transport = sessionOpts.transportFactory(opts);
        for (const method of ["streamStart", "streamStop"]) {
            const send = transport[method].bind(transport);
            transport[method] = async (...args) => {
                const event = { method };
                control.push(event);
                try {
                    const reply = await send(...args);
                    const { subcmd, status, sessionId, running } = reply;
                    Object.assign(event, { subcmd, status, sessionId, running });
                    if (method === "streamStop") {
                        event.samplesCaptured = reply.samplesCaptured;
                        event.samplesDroppedOverrun = reply.samplesDroppedOverrun;
                        event.batchesSent = reply.batchesSent;
                        event.batchesDroppedTx = reply.batchesDroppedTx;
                        event.swdErrors = reply.swdErrors;
                    }
                    return reply;
                } catch (error) {
                    event.error = String(error.message || error);
                    throw error;
                }
            };
        }
        return transport;
    };
    let totalFrames = 0;
    let totalBatches = 0;
    let measureStarted = 0;
    let measuring = false;

    const graphItems = addrs.map((addr, idx) => ({
        name: `v_${idx}`,
        address: addr,
        size: 4,
        type: "uint32_t"
    }));

    const session = new NearDapSamplingSession({ ...sessionOpts, transportFactory }, {
        onSampleFrames(frames) {
            if (!measuring) return;
            if (Array.isArray(frames) && frames.length) {
                totalBatches++;
                totalFrames += frames.length;
            }
        },
        onSample() {
            if (!measuring) return;
            totalBatches++;
            totalFrames += 1;
        }
    });

    session.setSamplingPlan({
        graphItems,
        sidebarItems: [],
        graphIntervalMs: 1,
        unlimited: true
    });
    session.setSamplingEnabled(true);

    const result = { name, layout, var_count: addrs.length, control, valid_result: false };
    let stage = "start";
    try {
        if ((await session.start()) === false) throw new Error("Session start failed");
        await sleep(warmupMs);
        stage = "measure";
        measureStarted = process.hrtime.bigint();
        measuring = true;
        await sleep(measureMs);
        measuring = false;
        const elapsedS = Number(process.hrtime.bigint() - measureStarted) / 1e9;
        const st = session.stats();
        const hz = totalFrames / elapsedS;
        const stats = st.nearDapStreamStats;
        Object.assign(result, {
            planned_target_hz: st.consumers?.graphTargetHz ?? null,
            measured_hz: Number(hz.toFixed(2)),
            total_points_per_s: Number((hz * addrs.length).toFixed(2)),
            bytes_per_s: st.bytesPerSecond == null ? null : Math.round(st.bytesPerSecond),
            elapsed_s: elapsedS,
            rx_samples: totalFrames,
            callback_count: totalBatches,
            rx_frames: stats?.rxFrames ?? null,
            crc_errors: stats?.crcErrors ?? null,
            seq_gaps: stats?.seqGaps ?? null,
            overruns: stats?.overruns ?? null,
            swd_errors: stats?.swdErrors ?? null
        });
        if (!(totalFrames > 0 && elapsedS > 0)) throw new Error("No samples in measurement window");
    } catch (error) {
        result.error_stage = stage;
        result.error = String(error.message || error);
    } finally {
        measuring = false;
        try {
            if ((await session.stop()) === false) throw new Error("Session close failed");
        } catch (error) {
            result.close_error = String(error.message || error);
        }
    }
    const [start, stop] = control;
    result.control_ok = control.length === 2 && start.method === "streamStart" && start.subcmd === 1 &&
        start.status === 0 && start.sessionId > 0 && stop.method === "streamStop" && stop.subcmd === 2 &&
        stop.status === 0 && stop.running === false && stop.sessionId === start.sessionId;
    if (!result.error && (!result.control_ok || result.close_error)) {
        result.error_stage = result.close_error ? "close" : "control";
        result.error = result.close_error || "Missing, interrupted or unconfirmed START/STOP";
    }
    if (!result.error && !(stop.samplesCaptured > 0)) {
        result.error_stage = "measure";
        result.error = "Missing or empty target capture";
    }
    result.close_ok = !result.close_error;
    result.valid_result = !result.error;
    return result;
}

async function main() {
    const args = parseArgs(process.argv);
    if (!args["emberprobe-dir"] || !args["config-file"]) {
        console.error("Usage: node emberprobe_bench_helper.cjs --emberprobe-dir <dir> --config-file <json>");
        process.exit(2);
    }

    const epDir = path.resolve(args["emberprobe-dir"]);
    const cfg = JSON.parse(fs.readFileSync(args["config-file"], "utf8"));
    const { NearDapSamplingSession } = require(path.join(epDir, "src", "nearDapSession.js"));

    const mode = cfg.mode || "sle";
    const swdKhz = Number(cfg.swd_khz || 8000);
    const quick = Boolean(cfg.quick);
    const warmupMs = quick ? 500 : 800;
    const measureMs = quick ? 1500 : 3500;
    const sessionOpts =
        mode === "wifi"
            ? {
                  mode: "wifi",
                  wifi: true,
                  wireless: false,
                  wifiHost: cfg.wifi_host,
                  wifiPort: Number(cfg.wifi_port || 4441),
                  clockHz: swdKhz * 1000,
                  unlimitedFrequencyHz: 25000
              }
            : {
                  mode,
                  port: cfg.port,
                  wireless: mode === "sle",
                  peer: cfg.peer || "",
                  clockHz: swdKhz * 1000,
                  sleInterval: mode === "sle" ? 0x20 : undefined,
                  unlimitedFrequencyHz: 25000
              };

    sessionOpts.transportFactory = (opts) => {
        const Transport = opts.mode === "wifi"
            ? require(path.join(epDir, "src", "nearDapWifiTransport.js")).NearDapWifiTransport
            : require(path.join(epDir, "src", "nearDapTransport.js")).NearDapTransport;
        return new Transport(opts);
    };
    const result = {
        mode,
        emberprobe_dir: path.basename(epDir),
        swd_khz: swdKhz,
        sampling_unlimited: [],
        flash: null
    };

    const singleAddr = Number(cfg.single_var_addr);
    const cont48 = (cfg.cont_48_addrs || []).map(Number);
    const scat48 = (cfg.scattered_48_addrs || []).map(Number);

    const onlyFlash = Boolean(args["only-flash"] || cfg.only_flash);
    const matrix = [
        ["1u32", "single", [singleAddr]],
        ["4u32_cont", "continuous", cont48.slice(0, 4)],
        ["4u32_scat", "scattered", scat48.slice(0, 4)],
        ["8u32_cont", "continuous", cont48.slice(0, 8)],
        ["8u32_scat", "scattered", scat48.slice(0, 8)],
        ["16u32_cont", "continuous", cont48.slice(0, 16)],
        ["16u32_scat", "scattered", scat48.slice(0, 16)],
        ["48u32_cont", "continuous", cont48.slice(0, 48)],
        ["48u32_scat", "scattered", scat48.slice(0, 48)]
    ];

    if (!onlyFlash) {
        for (const [name, layout, addrs] of matrix) {
            try {
                const entry = await runSamplingCase(
                    NearDapSamplingSession,
                    sessionOpts,
                    name,
                    layout,
                    addrs,
                    warmupMs,
                    measureMs
                );
                result.sampling_unlimited.push(entry);
            } catch (err) {
                result.sampling_unlimited.push({
                    name,
                    layout,
                    var_count: addrs.length,
                    valid_result: false,
                    error_stage: "setup",
                    error: err && err.message ? err.message : String(err)
                });
            }
        }
    }

    if (cfg.openocd_bin && cfg.elf_path && cfg.skip_flash === false) {
        try {
            const elfHash = crypto.createHash("sha256").update(fs.readFileSync(cfg.elf_path)).digest("hex").toUpperCase();
            if (!cfg.flash_size || elfHash !== cfg.elf_sha256 ||
                !cfg.readback_sha256 || cfg.readback_sha256 !== cfg.flash_sha256) {
                throw new Error("Missing readback evidence or changed ELF");
            }
            if (!onlyFlash && result.sampling_unlimited.some((item) => item.close_error || !item.control_ok)) {
                throw new Error("Flash blocked after unconfirmed sampling session");
            }
            const { withNearDapFlashEndpoint } = require(path.join(epDir, "src", "nearDapFlash.js"));
            const flashIntervalRaw = args["flash-interval"] ?? cfg.flash_interval;
            const flashWindowRaw = args["flash-window"] ?? cfg.flash_window;
            const fixedTierRaw = args["fixed-rate-tier"] ?? cfg.fixed_rate_tier;
            const flashOpts =
                mode === "wifi"
                    ? { mode: "wifi", wifiHost: cfg.wifi_host, wifiPort: Number(cfg.wifi_port || 4441) }
                    : {
                          mode,
                          port: cfg.port,
                          peer: cfg.peer || "",
                          forceSleInterval: flashIntervalRaw !== undefined ? Number(flashIntervalRaw) : undefined,
                          negotiatedLimit: flashWindowRaw !== undefined ? Number(flashWindowRaw) : undefined,
                          bypassRssiPipelineGate: Boolean(args["bypass-rssi-gate"] || cfg.bypass_rssi_gate),
                          fixedRateTier: fixedTierRaw !== undefined ? Number(fixedTierRaw) : undefined,
                          freezeAdaptiveRate: cfg.freeze_adaptive_rate !== false
                      };
            result.flash = await withNearDapFlashEndpoint(flashOpts, async (ep) => {
                const res = await runOpenOcd(
                    cfg.openocd_bin,
                    ep.host,
                    ep.port,
                    ep.minTimeoutMs || 1,
                    cfg.elf_path,
                    swdKhz,
                    cfg.target_cfg || "target/stm32h7x.cfg"
                );
                return {
                    ...res,
                    flash_bytes: Number(cfg.flash_size || 0),
                    effective_KiB_per_s:
                        res.ok && cfg.flash_size > 0
                            ? Number((cfg.flash_size / Math.max(0.001, res.total_s) / 1024).toFixed(2))
                            : 0,
                    requested_interval: ep.requestedInterval ?? null,
                    actual_interval: ep.status?.connInterval ?? null,
                    rssi_at_open: ep.status?.sleRssi ?? null,
                    tx_phy: ep.status?.txPhy ?? null,
                    mcs: ep.status?.mcs ?? null,
                    rate_frozen: ep.rateFrozen ?? false,
                    bypass_rssi_gate: ep.bypassRssiPipelineGate ?? false,
                    bridge_telemetry: typeof ep.getBridgeTelemetry === "function" ? ep.getBridgeTelemetry() : null
                };
            });
        } catch (err) {
            result.flash = { ok: false, error: err && err.message ? err.message : String(err) };
        }
    }

    process.stdout.write(JSON.stringify(result, null, 2) + "\n");
}

module.exports = { runSamplingCase };

if (require.main === module) main().catch((err) => {
    console.error(err && err.stack ? err.stack : String(err));
    process.exit(1);
});
