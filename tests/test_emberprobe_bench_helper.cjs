// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Near-DAP Contributors

"use strict";

const { test } = require("node:test");
const assert = require("node:assert/strict");
const { runSamplingCase } = require("../tools/emberprobe_bench_helper.cjs");

async function run({ empty = false, stop = {}, stopThrows = false, closeThrows = false } = {}) {
    const opts = {
        transportFactory: () => ({
            streamStart: async () => ({ subcmd: 1, status: 0, sessionId: 7 }),
            streamStop: async () => {
                if (stopThrows) throw new Error("STOP_TIMEOUT");
                return { subcmd: 2, status: 0, running: false, sessionId: 7, samplesCaptured: 500, ...stop };
            }
        })
    };
    class Session {
        constructor(config, handlers) {
            this.transport = config.transportFactory(config);
            this.handlers = handlers;
        }
        setSamplingPlan() {}
        setSamplingEnabled() {}
        async start() {
            await this.transport.streamStart();
            this.handlers.onSampleFrames([{}]); // warmup must not count
            if (!empty) this.timer = setInterval(() => this.handlers.onSampleFrames([{}, {}]), 1);
        }
        stats() {
            return { consumers: { graphTargetHz: 25000 }, samplesPerSecond: 12345, graphHz: 12345 };
        }
        async stop() {
            clearInterval(this.timer);
            // The extension can catch a STOP exception during cleanup.
            await this.transport.streamStop().catch(() => {});
            if (closeThrows) throw new Error("close failed");
        }
    }
    return runSamplingCase(Session, opts, "case", "single", [1], 2, 12);
}

test("valid result counts callbacks and samples only in the measurement window", async () => {
    const result = await run();
    assert.equal(result.control_ok, true);
    assert.equal(result.valid_result, true);
    assert.ok(result.callback_count > 0);
    assert.equal(result.rx_samples, 2 * result.callback_count);
    assert.equal(result.measured_hz, Number((result.rx_samples / result.elapsed_s).toFixed(2)));
    assert.equal(result.crc_errors, null);
    assert.equal(result.seq_gaps, null);
});

test("empty callback window cannot inherit the previous rate", async () => {
    const result = await run({ empty: true });
    assert.equal(result.control_ok, true);
    assert.equal(result.valid_result, false);
    assert.equal(result.measured_hz, 0);
    assert.equal(result.callback_count, 0);
    assert.equal(result.error_stage, "measure");
});

test("nonempty callbacks require a positive target capture and a matching stopped session", async () => {
    for (const stop of [{ status: 5 }, { sessionId: 8 }, { running: true }, { samplesCaptured: 0 }]) {
        const result = await run({ stop });
        assert.equal(result.valid_result, false);
        assert.equal(result.error_stage, stop.samplesCaptured === 0 ? "measure" : "control");
    }
});

test("STOP errors stay visible even when the session swallows them", async () => {
    const result = await run({ stopThrows: true });
    assert.equal(result.control_ok, false);
    assert.equal(result.valid_result, false);
    assert.equal(result.control[1].error, "STOP_TIMEOUT");
});

test("report close failure separately from measurement failure", async () => {
    const result = await run({ empty: true, closeThrows: true });
    assert.equal(result.valid_result, false);
    assert.equal(result.error_stage, "measure");
    assert.equal(result.close_ok, false);
    assert.equal(result.close_error, "close failed");
});

test("standalone --only-flash skips sampling matrix and forwards isolated flash controls", async () => {
    const fs = require("fs");
    const os = require("os");
    const path = require("path");
    const crypto = require("crypto");
    const { execFileSync } = require("child_process");

    const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "nd-ep-flash-"));
    try {
        const epDir = path.join(tmp, "ep");
        fs.mkdirSync(path.join(epDir, "src"), { recursive: true });
        const elfPath = path.join(tmp, "fw.elf");
        fs.writeFileSync(elfPath, Buffer.from("FAKE_ELF"));
        const elfSha = crypto.createHash("sha256").update("FAKE_ELF").digest("hex").toUpperCase();
        const fakeOcd = path.join(tmp, "fake_ocd.sh");
        fs.writeFileSync(fakeOcd, "#!/bin/sh\necho '** Programming Finished **'\necho '** Verified OK **'\nexit 0\n");
        fs.chmodSync(fakeOcd, 0o755);

        fs.writeFileSync(
            path.join(epDir, "src", "nearDapSession.js"),
            "module.exports = { NearDapSamplingSession: class { constructor() { throw new Error('sampling must be skipped'); } } };\n"
        );
        fs.writeFileSync(
            path.join(epDir, "src", "nearDapFlash.js"),
            [
                "module.exports = {",
                "  async withNearDapFlashEndpoint(opts, task) {",
                "    return task({",
                "      host: '127.0.0.1', port: 1234, minTimeoutMs: 1,",
                "      requestedInterval: opts.forceSleInterval,",
                "      bypassRssiPipelineGate: opts.bypassRssiPipelineGate,",
                "      rateFrozen: opts.freezeAdaptiveRate,",
                "      status: { connInterval: opts.forceSleInterval, sleRssi: -82, txPhy: '4M', mcs: 10 },",
                "      getBridgeTelemetry: () => ({ offeredLimit: opts.negotiatedLimit, finalPacketCount: opts.negotiatedLimit, peakInFlight: 2 })",
                "    });",
                "  }",
                "};"
            ].join("\n")
        );
        const cfgPath = path.join(tmp, "cfg.json");
        fs.writeFileSync(
            cfgPath,
            JSON.stringify({
                mode: "sle",
                port: "/dev/ttyUSB1",
                openocd_bin: fakeOcd,
                elf_path: elfPath,
                elf_sha256: elfSha,
                flash_size: 4096,
                flash_sha256: "ABCD",
                readback_sha256: "ABCD",
                skip_flash: false
            })
        );
        const helperPath = path.resolve(__dirname, "../tools/emberprobe_bench_helper.cjs");
        const stdout = execFileSync(
            process.execPath,
            [
                helperPath,
                "--emberprobe-dir",
                epDir,
                "--config-file",
                cfgPath,
                "--only-flash",
                "--flash-interval",
                "12",
                "--flash-window",
                "2",
                "--bypass-rssi-gate"
            ],
            { encoding: "utf8" }
        );
        const out = JSON.parse(stdout);
        assert.deepEqual(out.sampling_unlimited, []);
        assert.equal(out.flash.ok, true);
        assert.equal(out.flash.requested_interval, 12);
        assert.equal(out.flash.bypass_rssi_gate, true);
        assert.equal(out.flash.bridge_telemetry.finalPacketCount, 2);
    } finally {
        fs.rmSync(tmp, { recursive: true, force: true });
    }
});
