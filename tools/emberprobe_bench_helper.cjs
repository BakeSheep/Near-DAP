#!/usr/bin/env node
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Near-DAP Contributors
//
// Optional EmberProbe end-to-end benchmark helper.
// Dynamically loads `NearDapSamplingSession` and `withNearDapFlashEndpoint` from an
// EmberProbe worktree (`feat/near-dap-streaming`) without modifying EmberProbe source code.

"use strict";

const fs = require("fs");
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
    return new Promise((resolve) => {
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

    const session = new NearDapSamplingSession(sessionOpts, {
        onSampleFrames(frames) {
            if (!measuring) return;
            totalBatches++;
            totalFrames += Array.isArray(frames) ? frames.length : 1;
        },
        onSample() {
            if (!measuring) return;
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

    try {
        await session.start();
        await sleep(warmupMs);
        totalFrames = 0;
        totalBatches = 0;
        measureStarted = Date.now();
        measuring = true;
        await sleep(measureMs);
        measuring = false;
        const elapsedS = Math.max(0.001, (Date.now() - measureStarted) / 1000);
        const st = session.stats();
        const hz = totalFrames > 0 ? totalFrames / elapsedS : Number(st.actualHz || 0);
        return {
            name,
            layout,
            var_count: addrs.length,
            planned_target_hz: st.consumers?.graphTargetHz || 0,
            measured_hz: Number(hz.toFixed(2)),
            total_points_per_s: Number((hz * addrs.length).toFixed(2)),
            bytes_per_s: Math.round(Number(st.bytesPerSecond || 0)),
            rx_frames: st.nearDapStreamStats?.rxFrames || totalBatches,
            crc_errors: st.nearDapStreamStats?.crcErrors || 0,
            seq_gaps: st.nearDapStreamStats?.seqGaps || 0,
            overruns: st.nearDapStreamStats?.overruns || 0,
            swd_errors: st.nearDapStreamStats?.swdErrors || 0
        };
    } finally {
        try {
            await session.stop();
        } catch {
            // ignore teardown noise
        }
    }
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
    const { withNearDapFlashEndpoint } = require(path.join(epDir, "src", "nearDapFlash.js"));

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
                error: err && err.message ? err.message : String(err)
            });
        }
    }

    if (cfg.openocd_bin && cfg.elf_path && !cfg.skip_flash) {
        try {
            const flashOpts =
                mode === "wifi"
                    ? { mode: "wifi", wifiHost: cfg.wifi_host, wifiPort: Number(cfg.wifi_port || 4441) }
                    : { mode, port: cfg.port, peer: cfg.peer || "" };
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
                            : 0
                };
            });
        } catch (err) {
            result.flash = { ok: false, error: err && err.message ? err.message : String(err) };
        }
    }

    process.stdout.write(JSON.stringify(result, null, 2) + "\n");
}

main().catch((err) => {
    console.error(err && err.stack ? err.stack : String(err));
    process.exit(1);
});
