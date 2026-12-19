// SPDX-License-Identifier: GPL-3.0-or-later

import assert from "node:assert/strict";
import {test} from "node:test";
import {crc16Xmodem, flashFirmware, parseFirmware} from "../web/flash.mjs";

const encoder = new TextEncoder();
const loaderName = "root_loaderboot_sign.bin";
const appName = "ws63-liteos-app-sign.bin";
const bootBaud = 115200;
const highestBaud = 2_000_000;

function buildFwpkg(entries) {
    const headerEnd = 12 + entries.length * 52;
    const bodySize = entries.reduce((sum, [, size]) => sum + size + 16, 0);
    const buffer = new ArrayBuffer(headerEnd + bodySize);
    const view = new DataView(buffer);
    view.setUint32(0, 0xefbeaddf, true);
    view.setUint16(6, entries.length, true);
    view.setUint32(8, buffer.byteLength, true);
    let offset = headerEnd;
    for (const [index, [name, size, address, span, type]] of entries.entries()) {
        const entry = 12 + index * 52;
        new Uint8Array(buffer, entry, 32).set(encoder.encode(name));
        for (const [field, value] of [offset, size, address, span, type].entries()) {
            view.setUint32(entry + 32 + field * 4, value, true);
        }
        const image = new Uint8Array(buffer, offset, size);
        for (let byte = 0; byte < size; byte++) image[byte] = (byte * 17 + index) & 0xff;
        offset += size + 16;
    }
    view.setUint16(4, crc16Xmodem(new Uint8Array(buffer, 6, headerEnd - 6)), true);
    return buffer;
}

function makePackage(appSize = 260 * 1024 + 33) {
    return buildFwpkg([
        [loaderName, 1550, 0, 0x200000, 0],
        [appName, appSize, 0x230000, appSize, 1],
    ]);
}

function makeFullPackage(appSize = 16 * 1024 + 77) {
    return buildFwpkg([
        [loaderName, 1550, 0, 0x200000, 0],
        ["root_params_sign.bin", 1920, 0x200000, 1920, 1],
        ["ssb_sign.bin", 21696, 0x202000, 21696, 1],
        ["flashboot_sign.bin", 4096 + 64, 0x220000, 4096 + 64, 1],
        ["flashboot_backup_sign.bin", 4096 + 64, 0x210000, 4096 + 64, 1],
        ["ws63_all_nv.bin", 8192, 0x5fc000, 0x4000, 1],
        [appName, appSize, 0x230000, appSize, 1],
    ]);
}

function bootReply(success = true, rom = false) {
    if (rom) return Buffer.from("efbeadde0c00e11e5a009522", "hex"); // Captured from E528H-WS63.
    const reply = Buffer.from("efbeadde0c00e11e5aa50000", "hex");
    if (!success) reply.set([0xa5, 0x5a], 8);
    reply.writeUInt16LE(crc16Xmodem(reply.subarray(0, 10)), 10);
    return reply;
}

class MockBoard {
    constructor(firmware, {
        rejectWrite = false,
        silent = false,
        earlyCommit = false,
        runningNearDap = false,
        maxVerifiedBaud = highestBaud,
        unavailableBaud,
        resetOnReopen = false,
        rejectBaudChanges = false,
        support8kYmodem = true,
    } = {}) {
        this.firmware = firmware;
        this.flashImages = firmware.images ?? [firmware.app];
        this.currentPartIndex = 0;
        this.activeImage = null;
        this.flashedPartitions = [];
        this.rejectWrite = rejectWrite;
        this.silent = silent;
        this.earlyCommit = earlyCommit;
        this.runningNearDap = runningNearDap;
        this.maxVerifiedBaud = maxVerifiedBaud;
        this.unavailableBaud = unavailableBaud;
        this.resetOnReopen = resetOnReopen;
        this.rejectBaudChanges = rejectBaudChanges;
        this.support8kYmodem = support8kYmodem;
        this.state = "handshake";
        this.deviceBaud = bootBaud;
        this.opens = [];
        this.switches = [];
        this.downloadRates = [];
        this.appBlockSizes = [];
        this.loaderUploads = 0;
        this.handshakes = 0;
        this.downloads = 0;
        this.restarts = 0;
        this.softwareResets = 0;
        this.roleQueries = 0;
        this.signalsReleased = false;
        this.imageOffset = 0;
        this.expectedSeq = 1;
        this.retriedData = false;
        this.retriedEot = false;
    }

    async open(options) {
        assert.equal(options.flowControl, "none");
        this.opens.push(options.baudRate);
        if (options.baudRate === this.unavailableBaud) {
            throw new DOMException("Unsupported host baud rate", "NetworkError");
        }
        if (this.opens.length > 1 && this.resetOnReopen) this.resetToRom();
        this.hostBaud = options.baudRate;
        this.signalsReleased = false;
        this.closed = false;
        this.readable = new ReadableStream({start: (controller) => { this.rx = controller; }});
        this.writable = new WritableStream({write: (bytes) => this.receive(Buffer.from(bytes))});
        if (this.hostBaud !== bootBaud && this.hostBaud === this.deviceBaud) {
            // The switch's late success ACK cannot stand in for the version probe.
            this.reply(bootReply());
        }
    }

    async setSignals(options) {
        if (options.requestToSend) {
            assert.deepEqual(options, {dataTerminalReady: true, requestToSend: true});
            this.signalsReleased = false;
            this.resetToRom();
            return;
        }
        assert.deepEqual(options, {dataTerminalReady: false, requestToSend: false});
        this.signalsReleased = true;
    }

    resetToRom() {
        this.state = "handshake";
        this.deviceBaud = bootBaud;
    }

    async close() {
        assert.equal(this.readable.locked, false);
        assert.equal(this.writable.locked, false);
        this.closed = true;
    }

    reply(...parts) {
        this.rx.enqueue(Buffer.concat(parts.map((part) => Buffer.from(part))));
    }

    receive(frame) {
        assert.equal(this.signalsReleased, true, "release the reset lines before sending serial commands");
        if (this.hostBaud !== this.deviceBaud) return;
        // Handshake retries can arrive after the ROM has already replied.
        if (frame.length === 18 && frame[6] === 0xf0 && this.state === "loader") return;
        if (this.state === "handshake") {
            const command = frame.toString("ascii");
            if (command === "\r\nAT+E5STAT?\r\n") {
                this.roleQueries++;
                if (this.runningNearDap && this.roleQueries > 1) {
                    this.reply("\r\n+E5ST");
                    this.reply("AT:IDLE,000000000001,0.3.1,dev,OFF,NONE,ANY,0,OFF,0.0.0.0,0,0,NONE,FFFF,NONE\r\nOK\r\n");
                } else if (!this.silent) {
                    this.reply("ERROR\r\n");
                }
                return;
            }
            if (command === "AT+RST\r\n") {
                assert.equal(this.runningNearDap, true);
                this.softwareResets++;
                return;
            }
            if (this.handshakes === 0) assert.equal(this.softwareResets, Number(this.runningNearDap));
            assert.equal(frame.toString("hex"), "efbeadde1200f00f00c2010008010000e064");
            this.handshakes++;
            if (this.silent) return;
            const reply = bootReply(true, true);
            if (this.handshakes === 1) {
                const corrupt = Buffer.from(reply);
                corrupt[10] ^= 1;
                this.reply("boot log\r\n", corrupt, reply.subarray(0, 7));
            } else {
                this.reply(this.handshakes === 2 ? reply.subarray(7) : reply, [0x43]);
                this.state = "loader";
                this.transfer = "metadata";
            }
            return;
        }
        if (this.state === "download" || this.state === "restart") {
            assert.equal(frame.readUInt32LE(0), 0xdeadbeef);
            assert.equal(frame.readUInt16LE(4), frame.length);
            assert.equal(frame.readUInt16LE(frame.length - 2), crc16Xmodem(frame.subarray(0, -2)));
            if (this.state === "download") {
                if (frame[6] === 0xf0) {
                    this.reply(bootReply(false));
                    return;
                }
                if (frame[6] === 0x5a) {
                    assert.equal(frame.length, 18);
                    assert.equal(frame.readUInt32LE(12), 0x0108);
                    this.switches.push(frame.readUInt32LE(8));
                    if (this.rejectBaudChanges) {
                        this.reply(bootReply(false));
                    } else {
                        this.reply(bootReply(true, true));
                        this.deviceBaud = frame.readUInt32LE(8);
                    }
                    return;
                }
                if (frame[6] === 0x69) {
                    assert.equal(frame.length, 10);
                    if (this.hostBaud <= this.maxVerifiedBaud) this.reply(bootReply(false));
                    return;
                }
                assert.deepEqual(Array.from(frame.subarray(6, 8)), [0xd2, 0x2d]);
                assert.ok(this.hostBaud <= this.maxVerifiedBaud, "Flash erase must follow baud verification");
                const target = this.flashImages[this.currentPartIndex];
                assert.ok(target, "unexpected extra download command");
                const expectedErase = target.eraseSize ?? Math.ceil(target.bytes.length / 8192) * 8192;
                assert.equal(frame.readUInt32LE(8), target.address);
                assert.equal(frame.readUInt32LE(12), target.bytes.length);
                assert.equal(frame.readUInt32LE(16), expectedErase);
                assert.deepEqual(Array.from(frame.subarray(20, 22)), [0, 0xff]);
                this.downloads++;
                this.downloadRates.push(this.hostBaud);
                this.activeImage = target;
                this.flashedPartitions.push({
                    name: target.name,
                    address: target.address,
                    size: target.bytes.length,
                    eraseSize: expectedErase,
                });
                this.reply("Ready for download\r\n", bootReply(), [0x43]);
                this.state = "app";
                this.transfer = "metadata";
            } else {
                assert.deepEqual(Array.from(frame.subarray(6, 10)), [0x87, 0x78, 0, 0]);
                this.restarts++;
                this.reply(bootReply());
                this.state = "done";
            }
            return;
        }
        this.receiveImage(frame);
    }

    receiveImage(frame) {
        const image = this.state === "loader" ? this.firmware.loader : this.activeImage;
        assert.ok(image, "unexpected serial write");
        if (this.transfer === "end") {
            assert.deepEqual(Array.from(frame), [0x04]);
            if (this.state === "loader" && !this.retriedEot) {
                this.retriedEot = true;
                this.reply([0x15]);
            } else if (this.state === "app" && this.earlyCommit) {
                this.reply([0x06], bootReply());
                if (this.currentPartIndex + 1 < this.flashImages.length) {
                    this.currentPartIndex++;
                    this.state = "download";
                } else {
                    this.state = "restart";
                }
            } else {
                this.reply(this.state === "loader" ? [0x06] : [0x06, 0x06, 0x43]);
                this.transfer = "finish";
            }
            return;
        }
        const payload = frame.subarray(3, -2);
        assert.equal(frame.readUInt16BE(frame.length - 2), crc16Xmodem(payload));
        assert.equal(frame[1] ^ frame[2], 0xff);
        if (this.transfer === "data") {
            const is8k = frame[0] === 0x0c;
            if (is8k && (!this.support8kYmodem || this.state !== "app")) {
                this.reply([0x15]);
                return;
            }
            const blockSize = is8k ? 8192 : 1024;
            assert.equal(frame[0], is8k ? 0x0c : 0x02);
            assert.equal(frame[1], this.expectedSeq);
            assert.equal(payload.length, blockSize);
            if (this.state === "app") this.appBlockSizes.push(blockSize);
            const expected = image.bytes.subarray(this.imageOffset, this.imageOffset + blockSize);
            assert.deepEqual(payload.subarray(0, expected.length), Buffer.from(expected));
            if (this.state === "app" && !this.retriedData && this.imageOffset > 0) {
                this.retriedData = true;
                this.reply([0x15]);
                return;
            }
            this.imageOffset += expected.length;
            this.expectedSeq = (this.expectedSeq + 1) & 0xff;
            this.reply([0x06]);
            if (this.imageOffset === image.bytes.length) this.transfer = "end";
            return;
        }
        assert.equal(frame[0], 0x01);
        assert.equal(frame[1], 0);
        assert.equal(payload.length, 128);
        if (this.transfer === "metadata") {
            const expected = `${image.name}\0${image.bytes.length}\0`;
            assert.equal(payload.subarray(0, expected.length).toString(), expected);
            this.reply(this.state === "loader" ? [0x06] : [0x06, 0x43]);
            this.imageOffset = 0;
            this.expectedSeq = 1;
            this.transfer = "data";
        } else {
            assert.ok(payload.every((byte) => byte === 0));
            const accepted = this.state !== "app" || !this.rejectWrite;
            this.reply([0x06], "transfer done\r\n", bootReply(accepted));
            if (this.state === "loader") {
                this.loaderUploads++;
                this.state = "download";
            } else if (this.currentPartIndex + 1 < this.flashImages.length) {
                this.currentPartIndex++;
                this.state = "download";
            } else {
                this.state = "restart";
            }
        }
    }
}

test("reads a Near-DAP app package and rejects a damaged header", () => {
    assert.equal(crc16Xmodem(encoder.encode("123456789")), 0x31c3);
    const buffer = makePackage();
    const {loader, app} = parseFirmware(buffer);
    assert.equal(loader.name, loaderName);
    assert.equal(app.name, appName);
    assert.equal(app.bytes.length, 260 * 1024 + 33);
    new DataView(buffer).setUint8(4, 0);
    assert.throws(() => parseFirmware(buffer), /CRC/);
});

test("rejects unrelated Flash writes, eFuse entries, and invalid packages before opening a port", () => {
    const buffer = makePackage();
    const view = new DataView(buffer);
    view.setUint32(12 + 52 + 40, 0x220000, true);
    view.setUint16(4, crc16Xmodem(new Uint8Array(buffer, 6, 110)), true);
    assert.throws(() => parseFirmware(buffer), /镜像布局/);

    const badCount = buildFwpkg([
        [loaderName, 1550, 0, 0x200000, 0],
        ["root_params_sign.bin", 1920, 0x200000, 1920, 1],
        [appName, 4096, 0x230000, 4096, 1],
    ]);
    assert.throws(() => parseFirmware(badCount), /_load_only 或 _all/);

    const efuseBuffer = buildFwpkg([
        [loaderName, 1550, 0, 0x200000, 0],
        ["root_params_sign.bin", 1920, 0x200000, 1920, 1],
        ["ssb_sign.bin", 21696, 0x202000, 21696, 1],
        ["flashboot_sign.bin", 4096, 0x220000, 4096, 1],
        ["flashboot_backup_sign.bin", 4096, 0x210000, 4096, 1],
        ["efuse.bin", 256, 0x0, 256, 3],
        [appName, 4096, 0x230000, 4096, 1],
    ]);
    assert.throws(() => parseFirmware(efuseBuffer), /完整固件包不符/);

    const fullBadAddr = makeFullPackage();
    const fullView = new DataView(fullBadAddr);
    fullView.setUint32(12 + 52 * 2 + 40, 0x208000, true);
    fullView.setUint16(4, crc16Xmodem(new Uint8Array(fullBadAddr, 6, 12 + 52 * 7 - 6)), true);
    assert.throws(() => parseFirmware(fullBadAddr), /完整固件包不符/);
});

test("parses and flashes a full 7-image package sequentially across all Flash partitions", async () => {
    const firmware = parseFirmware(makeFullPackage());
    assert.equal(firmware.kind, "full");
    assert.equal(firmware.images.length, 6);
    assert.equal(firmware.images.at(-1).name, appName);

    const board = new MockBoard(firmware);
    const partNames = [];
    let progress = 0;
    const result = await flashFirmware(board, firmware, {
        onProgress(stage, current, _rate, _detailStage, partInfo) {
            assert.ok(current >= progress && current < 1);
            progress = current;
            if (partInfo && stage === "prepare") partNames.push(partInfo.name);
        },
    });
    assert.deepEqual(result, {needsReset: false, baudRate: highestBaud, reopenReset: false});
    assert.equal(board.downloads, 6);
    assert.equal(board.restarts, 1);
    assert.equal(board.closed, true);
    assert.deepEqual(partNames, [
        "root_params_sign.bin",
        "ssb_sign.bin",
        "flashboot_sign.bin",
        "flashboot_backup_sign.bin",
        "ws63_all_nv.bin",
        appName,
    ]);
    assert.deepEqual(board.flashedPartitions, [
        {name: "root_params_sign.bin", address: 0x200000, size: 1920, eraseSize: 0x1000},
        {name: "ssb_sign.bin", address: 0x202000, size: 21696, eraseSize: 0x6000},
        {name: "flashboot_sign.bin", address: 0x220000, size: 4160, eraseSize: 0x2000},
        {name: "flashboot_backup_sign.bin", address: 0x210000, size: 4160, eraseSize: 0x2000},
        {name: "ws63_all_nv.bin", address: 0x5fc000, size: 8192, eraseSize: 0x4000},
        {name: appName, address: 0x230000, size: 16 * 1024 + 77, eraseSize: 24576},
    ]);

    const resetBoard = new MockBoard(firmware, {resetOnReopen: true});
    const fallbackDetailStages = new Set();
    let flashProgress = 0;
    const fallbackResult = await flashFirmware(resetBoard, firmware, {
        onProgress(stage, current, _rate, detailStage) {
            if (detailStage) fallbackDetailStages.add(detailStage);
            if (stage === "prepare" || stage === "app" || stage === "verify") {
                assert.ok(current >= flashProgress && current < 1);
                flashProgress = current;
            }
        },
    });
    assert.deepEqual(fallbackResult, {needsReset: false, baudRate: bootBaud, reopenReset: true});
    assert.equal(resetBoard.downloads, 6);
    assert.deepEqual([...fallbackDetailStages], ["baud", "baud-retry", "prepare-after-reset"]);
});

test("flashes through Web Serial streams with split replies and YMODEM retries", async () => {
    const firmware = parseFirmware(makePackage());
    const board = new MockBoard(firmware);
    const stages = new Set();
    const detailStages = new Set();
    let progress = 0;
    const result = await flashFirmware(board, firmware, {onProgress(stage, current, _rate, detailStage) {
        assert.ok(current >= progress && current < 1);
        progress = current;
        stages.add(stage);
        if (detailStage) detailStages.add(detailStage);
    }});
    assert.deepEqual(result, {needsReset: false, baudRate: highestBaud, reopenReset: false});
    assert.deepEqual(board.opens, [bootBaud, highestBaud]);
    assert.deepEqual(board.switches, [highestBaud]);
    assert.deepEqual(board.downloadRates, [highestBaud]);
    assert.equal(board.handshakes, 2);
    assert.equal(board.downloads, 1);
    assert.equal(board.restarts, 1);
    assert.equal(board.softwareResets, 0);
    assert.equal(board.retriedData, true);
    assert.equal(board.retriedEot, true);
    assert.equal(board.closed, true);
    assert.ok(board.appBlockSizes.every((size) => size === 8192));
    assert.deepEqual([...stages], ["reset", "loader", "prepare", "app", "verify"]);
    assert.deepEqual([...detailStages], ["baud"]);
});

test("falls back to 1 KiB YMODEM when a receiver rejects 8 KiB blocks", async () => {
    const firmware = parseFirmware(makePackage(3500));
    const board = new MockBoard(firmware, {support8kYmodem: false});
    assert.deepEqual(await flashFirmware(board, firmware),
        {needsReset: false, baudRate: highestBaud, reopenReset: false});
    assert.ok(board.appBlockSizes.length >= 4 && board.appBlockSizes.every((size) => size === 1024));
    assert.equal(board.closed, true);
});

test("requests a software reset after a running Near-DAP identifies itself", async () => {
    const firmware = parseFirmware(makePackage(1950));
    const board = new MockBoard(firmware, {runningNearDap: true});
    const stages = new Set();
    assert.deepEqual(await flashFirmware(board, firmware, {onProgress: (stage) => stages.add(stage)}),
        {needsReset: false, baudRate: highestBaud, reopenReset: false});
    assert.equal([...stages][0], "auto-reset");
    assert.equal(board.softwareResets, 1);
    assert.equal(board.roleQueries, 2);
    assert.equal(board.closed, true);
});

test("uses the same serial handle for high-speed writes with a native baud change", async () => {
    const firmware = parseFirmware(makePackage(1950));
    const board = new MockBoard(firmware, {resetOnReopen: true});
    board.setBaudRate = async (rate) => {
        assert.equal(board.closed, false);
        board.hostBaud = rate;
    };
    assert.deepEqual(await flashFirmware(board, firmware),
        {needsReset: false, baudRate: highestBaud, reopenReset: false});
    assert.deepEqual(board.opens, [bootBaud]);
    assert.deepEqual(board.switches, [highestBaud]);
    assert.deepEqual(board.downloadRates, [highestBaud]);
    assert.equal(board.loaderUploads, 1);
    assert.equal(board.restarts, 1);
    assert.equal(board.closed, true);
});

test("falls back past an unsupported host setting and an unverified link before erasing Flash", async () => {
    const firmware = parseFirmware(makePackage(1950));
    const board = new MockBoard(firmware, {maxVerifiedBaud: 921_600, unavailableBaud: highestBaud});
    assert.deepEqual(await flashFirmware(board, firmware),
        {needsReset: false, baudRate: 921_600, reopenReset: false});
    assert.deepEqual(board.switches, [highestBaud, 1_500_000, 921_600]);
    assert.deepEqual(board.downloadRates, [921_600]);
    assert.equal(board.loaderUploads, 3);
    assert.equal(board.closed, true);
});

test("detects a reset caused by reopening and reloads LoaderBoot at the base rate", async () => {
    const firmware = parseFirmware(makePackage(1950));
    const board = new MockBoard(firmware, {resetOnReopen: true});
    const legacyStageLabels = Object.fromEntries(["reset", "auto-reset", "loader", "prepare", "app", "verify"]
        .map((stage) => [stage, [stage]]));
    const detailStages = new Set();
    const result = await flashFirmware(board, firmware, {onProgress(stage, _fraction, _rate, detailStage) {
        // The old UI reads a label directly from its stage table.
        const [label] = legacyStageLabels[stage];
        assert.equal(label, stage);
        if (detailStage) detailStages.add(detailStage);
    }});
    assert.deepEqual(result,
        {needsReset: false, baudRate: bootBaud, reopenReset: true});
    assert.deepEqual([...detailStages], ["baud", "baud-retry", "prepare-after-reset"]);
    assert.deepEqual(board.opens, [bootBaud, highestBaud, bootBaud]);
    assert.deepEqual(board.downloadRates, [bootBaud]);
    assert.equal(board.loaderUploads, 2);
    assert.equal(board.closed, true);
});

test("keeps a compatible loader that declines all baud changes", async () => {
    const firmware = parseFirmware(makePackage(1950));
    const board = new MockBoard(firmware, {rejectBaudChanges: true});
    assert.deepEqual(await flashFirmware(board, firmware),
        {needsReset: false, baudRate: bootBaud, reopenReset: false});
    assert.deepEqual(board.switches, [highestBaud, 1_500_000, 921_600, 460_800, 230_400]);
    assert.deepEqual(board.opens, [bootBaud]);
    assert.deepEqual(board.downloadRates, [bootBaud]);
    assert.equal(board.loaderUploads, 1);
});

test("cancelling a high-speed probe releases the port before erasing Flash", async () => {
    const firmware = parseFirmware(makePackage(1950));
    const board = new MockBoard(firmware, {maxVerifiedBaud: 921_600});
    const controller = new AbortController();
    const result = flashFirmware(board, firmware, {signal: controller.signal, onProgress(_stage, _fraction, _rate, detailStage) {
        if (detailStage === "baud") setTimeout(() => controller.abort(), 60);
    }});
    await assert.rejects(result, {name: "AbortError"});
    assert.deepEqual(board.opens, [bootBaud, highestBaud]);
    assert.deepEqual(board.downloadRates, []);
    assert.equal(board.closed, true);
});

test("reports a rejected Flash write and releases the port without restarting", async () => {
    const firmware = parseFirmware(makePackage(1950));
    const board = new MockBoard(firmware, {rejectWrite: true});
    await assert.rejects(flashFirmware(board, firmware), /拒绝了确认写入/);
    assert.equal(board.restarts, 0);
    assert.equal(board.closed, true);
});

test("accepts an immediate boot reply after EOT without sending a finish block", async () => {
    const firmware = parseFirmware(makePackage(1950));
    const board = new MockBoard(firmware, {earlyCommit: true});
    assert.deepEqual(await flashFirmware(board, firmware),
        {needsReset: false, baudRate: highestBaud, reopenReset: false});
    assert.equal(board.restarts, 1);
    assert.equal(board.closed, true);
});

test("cancels the reset wait without issuing a download command", async () => {
    const firmware = parseFirmware(makePackage(1950));
    const board = new MockBoard(firmware, {silent: true});
    const controller = new AbortController();
    const operation = flashFirmware(board, firmware, {signal: controller.signal, onProgress() {
        setTimeout(() => controller.abort(), 10);
    }});
    await assert.rejects(operation, {name: "AbortError"});
    assert.equal(board.handshakes, 1);
    assert.equal(board.downloads, 0);
    assert.equal(board.closed, true);
});
