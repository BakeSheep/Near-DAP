// SPDX-License-Identifier: GPL-3.0-or-later
// WS63 framing follows the FBB SDK LoaderBoot and ws63flash protocol.
// https://github.com/goodspeed34/ws63flash

const PACKAGE_MAGIC = 0xefbeaddf;
const HEADER_SIZE = 12;
const ENTRY_SIZE = 52;
const ENTRY_PADDING = 16;
const LOADER_SIZE_LIMIT = 0x200000;
const APP_ADDRESS = 0x230000;
const APP_PARTITION_SIZE = 0x240000;
const ERASE_SECTOR = 0x1000;
const ERASE_BLOCK = 0x2000;
const FULL_PARTITION_SPECS = new Map([
    ["root_params_sign.bin", {label: "根密钥参数", address: 0x200000, maxSize: 0x2000, eraseFullSpan: false}],
    ["ssb_sign.bin", {label: "安全启动引导 (SSB)", address: 0x202000, maxSize: 0x6000, eraseFullSpan: false}],
    ["flashboot_backup_sign.bin", {label: "FlashBoot 备份", address: 0x210000, maxSize: 0x10000, eraseFullSpan: false}],
    ["flashboot_sign.bin", {label: "FlashBoot", address: 0x220000, maxSize: 0x10000, eraseFullSpan: false}],
    ["ws63-liteos-app-sign.bin", {label: "Near-DAP 应用", address: APP_ADDRESS, maxSize: APP_PARTITION_SIZE, eraseFullSpan: false}],
    ["ws63_all_nv.bin", {label: "出厂 NV 配置", address: 0x5fc000, maxSize: 0x4000, eraseFullSpan: true}],
]);
const FULL_FLASH_PARTITIONS_SIZE = [...FULL_PARTITION_SPECS.values()].reduce((sum, spec) => sum + spec.maxSize, 0);
export const FIRMWARE_NAME = "e528h-near-dap.fwpkg";
export const FIRMWARE_FULL_NAME = "e528h-near-dap-all.fwpkg";
export const MAX_PACKAGE_SIZE = HEADER_SIZE + (1 + FULL_PARTITION_SPECS.size) * (ENTRY_SIZE + ENTRY_PADDING)
    + LOADER_SIZE_LIMIT + FULL_FLASH_PARTITIONS_SIZE;

const BOOT_BAUD_RATE = 115200;
const APP_BAUD_RATES = [2_000_000, 1_500_000, 921_600, 460_800, 230_400];
const BOOT_HANDSHAKE_INTERVAL = 12;
const RESET_SIGNALS_IDLE = {dataTerminalReady: false, requestToSend: false};
const FRAME_MAGIC = 0xdeadbeef;
const BOOT_ACK_PREFIX = [0xef, 0xbe, 0xad, 0xde, 12, 0, 0xe1, 0x1e];
const BOOT_SUCCESS = 0x5a;
const BOOT_FAILURE = 0xa5;
const SOH = 0x01;
const STX = 0x02;
const STX_8K = 0x0c;
const EOT = 0x04;
const ACK = 0x06;
const NAK = 0x15;
const CAN = 0x18;
const CRC_REQUEST = 0x43;
const YMODEM_BLOCK_SIZE = 1024;
const YMODEM_APP_BLOCK_SIZE = 8192;
const encoder = new TextEncoder();
const decoder = new TextDecoder();
const NEAR_DAP_ROLE_REPLY = /^\+E5ROLE:[A-Z]+,[A-Z]+,[A-Z]+,[0-9A-F]{12},[0-9A-F]{12}$/;

export function crc16Xmodem(bytes) {
    let crc = 0;
    for (const byte of bytes) {
        crc ^= byte << 8;
        for (let bit = 0; bit < 8; bit++) {
            crc = ((crc << 1) ^ (crc & 0x8000 ? 0x1021 : 0)) & 0xffff;
        }
    }
    return crc;
}

export function parseFirmware(buffer) {
    const view = new DataView(buffer);
    if (view.byteLength < HEADER_SIZE || view.getUint32(0, true) !== PACKAGE_MAGIC) {
        throw new Error("请选择 WS63 的 .fwpkg 固件包。");
    }
    const count = view.getUint16(6, true);
    const fullCount = 1 + FULL_PARTITION_SPECS.size;
    if (count !== 2 && count !== fullCount) {
        throw new Error("请选择 Near-DAP 的 _load_only 或 _all 固件包。");
    }
    const headerEnd = HEADER_SIZE + ENTRY_SIZE * count;
    if (view.byteLength < headerEnd || view.byteLength > MAX_PACKAGE_SIZE
        || view.getUint32(8, true) !== view.byteLength) {
        throw new Error("固件包长度无效，请重新下载或构建。");
    }
    if (crc16Xmodem(new Uint8Array(buffer, 6, headerEnd - 6)) !== view.getUint16(4, true)) {
        throw new Error("固件包头 CRC 校验失败，请重新下载或构建。");
    }

    let nextOffset = headerEnd;
    const images = [];
    for (let index = 0; index < count; index++) {
        const entry = HEADER_SIZE + index * ENTRY_SIZE;
        const nameBytes = new Uint8Array(buffer, entry, 32);
        const terminator = nameBytes.indexOf(0);
        const name = terminator < 1 ? "" : decoder.decode(nameBytes.subarray(0, terminator));
        const offset = view.getUint32(entry + 32, true);
        const size = view.getUint32(entry + 36, true);
        const address = view.getUint32(entry + 40, true);
        const span = view.getUint32(entry + 44, true);
        const type = view.getUint32(entry + 48, true);
        if (offset !== nextOffset || size === 0 || size > span
            || offset + size + ENTRY_PADDING > view.byteLength) {
            throw new Error("固件镜像表无效，请重新下载或构建。");
        }
        images.push({name, type, address, span, bytes: new Uint8Array(buffer, offset, size)});
        nextOffset = offset + size + ENTRY_PADDING;
    }
    if (nextOffset !== view.byteLength) {
        throw new Error("固件镜像表无效，请重新下载或构建。");
    }

    const [loader, ...rest] = images;
    if (loader.type !== 0 || loader.name !== "root_loaderboot_sign.bin"
        || loader.address !== 0 || loader.span !== LOADER_SIZE_LIMIT) {
        throw new Error("镜像布局与 Near-DAP 的 WS63 固件包不符。");
    }

    if (count === 2) {
        const [app] = rest;
        if (app.type !== 1 || app.name !== "ws63-liteos-app-sign.bin"
            || app.address !== APP_ADDRESS || app.span > APP_PARTITION_SIZE) {
            throw new Error("镜像布局与 Near-DAP 的 WS63 固件包不符。");
        }
        const eraseSize = Math.ceil(app.bytes.length / ERASE_BLOCK) * ERASE_BLOCK;
        const appImage = {...app, label: FULL_PARTITION_SPECS.get(app.name).label, eraseSize};
        return {kind: "upgrade", loader, app: appImage, images: [appImage]};
    }

    const seen = new Set();
    const nonAppImages = [];
    let appImage = null;
    for (const image of rest) {
        if (image.type !== 1 || seen.has(image.name)) {
            throw new Error("镜像布局与 Near-DAP 的 WS63 完整固件包不符。");
        }
        const spec = FULL_PARTITION_SPECS.get(image.name);
        if (!spec || image.address !== spec.address || image.span > spec.maxSize) {
            throw new Error("镜像布局与 Near-DAP 的 WS63 完整固件包不符。");
        }
        const align = image.name === "ws63-liteos-app-sign.bin" ? ERASE_BLOCK : ERASE_SECTOR;
        const eraseSpan = spec.eraseFullSpan ? Math.max(image.bytes.length, image.span) : image.bytes.length;
        const eraseSize = Math.ceil(eraseSpan / align) * align;
        if (eraseSize > spec.maxSize) {
            throw new Error("镜像布局与 Near-DAP 的 WS63 完整固件包不符。");
        }
        seen.add(image.name);
        const normalized = {...image, label: spec.label, eraseSize};
        if (image.name === "ws63-liteos-app-sign.bin") {
            appImage = normalized;
        } else {
            nonAppImages.push(normalized);
        }
    }
    if (seen.size !== FULL_PARTITION_SPECS.size || !appImage) {
        throw new Error("镜像布局与 Near-DAP 的 WS63 完整固件包不符。");
    }
    return {kind: "full", loader, app: appImage, images: [...nonAppImages, appImage]};
}

function commandFrame(command, payload) {
    const bytes = new Uint8Array(10 + payload.length);
    const view = new DataView(bytes.buffer);
    view.setUint32(0, FRAME_MAGIC, true);
    view.setUint16(4, bytes.length, true);
    bytes[6] = command;
    bytes[7] = ((command & 15) << 4) | (command >> 4);
    bytes.set(payload, 8);
    view.setUint16(bytes.length - 2, crc16Xmodem(bytes.subarray(0, -2)), true);
    return bytes;
}

function uartCommand(command, baudRate) {
    const payload = new Uint8Array(8);
    const view = new DataView(payload.buffer);
    view.setUint32(0, baudRate, true);
    view.setUint32(4, 0x0108, true); // 8N1
    return commandFrame(command, payload);
}

class SerialTimeout extends Error {}
class BootRejected extends Error {}

function beforeDeadline(promise, deadline, signal, message) {
    signal.throwIfAborted();
    return new Promise((resolve, reject) => {
        const timer = setTimeout(() => finish(reject, new SerialTimeout(message)),
            Math.max(0, deadline - performance.now()));
        const abort = () => finish(reject, signal.reason);
        function finish(settle, value) {
            clearTimeout(timer);
            signal.removeEventListener("abort", abort);
            settle(value);
        }
        signal.addEventListener("abort", abort, {once: true});
        promise.then((value) => finish(resolve, value), (error) => finish(reject, error));
    });
}

class SerialLink {
    constructor(port, signal) {
        this.port = port;
        this.signal = signal;
        this.opened = false;
        this.reply = new Uint8Array(12);
    }

    async reopen(baudRate) {
        await this.close();
        this.signal.throwIfAborted();
        await this.port.open({baudRate, bufferSize: 16384, flowControl: "none"});
        this.opened = true;
        // Chromium on Windows asserts DTR and RTS each time it opens the port.
        await this.port.setSignals(RESET_SIGNALS_IDLE);
        this.reader = this.port.readable.getReader();
        this.writer = this.port.writable.getWriter();
        this.chunk = new Uint8Array();
        this.offset = 0;
        this.pendingRead = null;
        this.receivedBytes = 0;
        this.badReplyChecksums = 0;
        this.replyOffset = 0;
    }

    async changeBaudRate(baudRate) {
        if (typeof this.port.setBaudRate === "function") {
            // Wait past LoaderBoot's 5 ms post-ACK settle window before switching host UART.
            await new Promise((resolve) => setTimeout(resolve, 12));
            await this.port.setBaudRate(baudRate);
            this.chunk = new Uint8Array();
            this.offset = 0;
            this.replyOffset = 0;
            return false;
        }
        await this.reopen(baudRate);
        return true;
    }

    async close() {
        if (!this.opened) return;
        if (this.reader) {
            await this.reader.cancel().catch(() => {});
            this.reader.releaseLock();
            this.reader = null;
        }
        this.writer?.releaseLock();
        this.writer = null;
        try {
            await this.port.close();
        } finally {
            this.opened = false;
        }
    }

    async pulseReset() {
        this.signal.throwIfAborted();
        await this.port.setSignals({dataTerminalReady: true, requestToSend: true});
        await new Promise((resolve) => setTimeout(resolve, 40));
        await this.port.setSignals(RESET_SIGNALS_IDLE);
    }

    async readByte(deadline, message) {
        this.signal.throwIfAborted();
        while (this.offset >= this.chunk.length) {
            // Keep one read pending across handshake retries and retain surplus bytes.
            this.pendingRead ??= this.reader.read();
            const {done, value} = await beforeDeadline(this.pendingRead, deadline, this.signal, message);
            this.pendingRead = null;
            if (done) throw new Error("串口已断开。");
            this.chunk = value;
            this.receivedBytes += value.length;
            this.offset = 0;
        }
        return this.chunk[this.offset++];
    }

    async write(bytes) {
        this.signal.throwIfAborted();
        await beforeDeadline(this.writer.write(bytes), performance.now() + 5000, this.signal,
            "串口写入超时。");
    }

    async readReply(timeout, phase, {allowFinishRequest = false, romOnly = false, loaderProbe = false} = {}) {
        const deadline = performance.now() + timeout;
        const message = `${phase}超时，未收到 WS63 应答。`;
        while (performance.now() < deadline) {
            const byte = await this.readByte(deadline, message);
            if (allowFinishRequest && this.replyOffset === 0 && byte === CRC_REQUEST) return false;
            if (this.replyOffset < BOOT_ACK_PREFIX.length
                && byte !== BOOT_ACK_PREFIX[this.replyOffset]) {
                this.replyOffset = byte === BOOT_ACK_PREFIX[0] ? 1 : 0;
                continue;
            }
            this.reply[this.replyOffset++] = byte;
            if (this.replyOffset < this.reply.length) continue;
            this.replyOffset = 0;
            const expectedCrc = this.reply[10] | (this.reply[11] << 8);
            if (crc16Xmodem(this.reply.subarray(0, 10)) !== expectedCrc) {
                this.badReplyChecksums++;
                continue;
            }
            const status = this.reply[8];
            const isLoaderReply = this.reply[9] === (status ^ 0xff);
            if (romOnly && (isLoaderReply || status !== BOOT_SUCCESS)) continue;
            if (loaderProbe && !isLoaderReply) continue;
            if (status === BOOT_SUCCESS) return true;
            if (status === BOOT_FAILURE) {
                // LoaderBoot can acknowledge a version query as unsupported.
                if (loaderProbe) return true;
                throw new BootRejected(`WS63 拒绝了${phase}请求。`);
            }
        }
        throw new SerialTimeout(message);
    }

    async probeLoader(timeout) {
        // Discard the completion ACK from the baud-rate switch before probing.
        const quietUntil = performance.now() + 40;
        try {
            while (performance.now() < quietUntil) {
                await this.readByte(quietUntil, "等待串口接收缓冲区清空。");
            }
        } catch (error) {
            if (!(error instanceof SerialTimeout)) throw error;
        }
        this.replyOffset = 0;
        await this.write(commandFrame(0x69, new Uint8Array())); // Read version.
        await this.readReply(timeout, "验证 LoaderBoot 串口", {loaderProbe: true});
    }

    async ymodemReply(expected, timeout, phase) {
        const deadline = performance.now() + timeout;
        const message = `${phase}超时，未收到 YMODEM 应答。`;
        while (performance.now() < deadline) {
            const byte = await this.readByte(deadline, message);
            if (byte === CAN) throw new Error(`WS63 终止了${phase}。`);
            if (expected.includes(byte)) return byte;
        }
        throw new SerialTimeout(message);
    }
}

async function isRunningNearDap(link) {
    // The application may still be booting after releasing the reset lines.
    const query = encoder.encode("\r\nAT+E5ROLE?\r\n");
    let line = "";
    for (let attempt = 0; attempt < 3; attempt++) {
        await link.write(query);
        const deadline = performance.now() + 300;
        try {
            while (performance.now() < deadline) {
                const byte = await link.readByte(deadline, "等待 Near-DAP 响应超时。");
                if (byte === 0x0d || byte === 0x0a) {
                    if (NEAR_DAP_ROLE_REPLY.test(line)) return true;
                    line = "";
                } else if (line.length < 96) {
                    line += String.fromCharCode(byte);
                }
            }
        } catch (error) {
            if (!(error instanceof SerialTimeout)) throw error;
        }
    }
    return false;
}

async function pollBootRom(link, timeout, options) {
    const handshake = uartCommand(0xf0, BOOT_BAUD_RATE);
    const deadline = performance.now() + timeout;
    while (performance.now() < deadline) {
        await link.write(handshake);
        try {
            await link.readReply(BOOT_HANDSHAKE_INTERVAL, "串口握手", options);
            return true;
        } catch (error) {
            if (!(error instanceof SerialTimeout)) throw error;
            // The boot ROM listens briefly after each hardware reset.
        }
    }
    return false;
}

async function enterBootRom(link, softwareReset) {
    const initialBytes = link.receivedBytes;
    if (softwareReset) await link.write(encoder.encode("AT+RST\r\n"));
    if (await pollBootRom(link, 30_000)) return;
    if (link.badReplyChecksums) {
        throw new SerialTimeout("收到了 WS63 应答，但校验失败。请检查 USB 数据线，重新连接后再试。");
    }
    if (link.receivedBytes > initialBytes) {
        throw new SerialTimeout("串口有数据回传，但未收到 WS63 下载应答。请重试，保持本页在前台并按一下板载 RST。");
    }
    throw new SerialTimeout("串口没有板端回传。请确认选中开发板的 USB-SERIAL 串口，再重试并按一下板载 RST。");
}

function ymodemBlock(sequence, payload, blockSize) {
    const bytes = new Uint8Array(blockSize + 5);
    bytes[0] = blockSize === 128 ? SOH : blockSize === YMODEM_APP_BLOCK_SIZE ? STX_8K : STX;
    bytes[1] = sequence & 0xff;
    bytes[2] = bytes[1] ^ 0xff;
    bytes.set(payload, 3);
    const crc = crc16Xmodem(bytes.subarray(3, -2));
    bytes[bytes.length - 2] = crc >> 8;
    bytes[bytes.length - 1] = crc & 0xff;
    return bytes;
}

async function sendYmodemPacket(link, packet, phase, maxAttempts = 5) {
    for (let attempt = 0; attempt < maxAttempts; attempt++) {
        await link.write(packet);
        try {
            if (await link.ymodemReply([ACK, NAK], 2500, phase) === ACK) return;
        } catch (error) {
            if (!(error instanceof SerialTimeout)) throw error;
        }
    }
    throw new Error(`${phase}未能确认，请重试。`);
}

async function sendImage(link, image, onBytes, preferredBlockSize = YMODEM_BLOCK_SIZE) {
    await link.ymodemReply([CRC_REQUEST], 10_000, `等待 ${image.name} 接收准备`);
    const metadata = encoder.encode(`${image.name}\0${image.bytes.length}`);
    await sendYmodemPacket(link, ymodemBlock(0, metadata, 128), "发送镜像信息");

    let blockSize = preferredBlockSize;
    let sequence = 1;
    let offset = 0;
    while (offset < image.bytes.length) {
        const end = Math.min(offset + blockSize, image.bytes.length);
        const block = ymodemBlock(sequence, image.bytes.subarray(offset, end), blockSize);
        if (offset === 0 && blockSize > YMODEM_BLOCK_SIZE) {
            await link.write(block);
            try {
                const reply = await link.ymodemReply([ACK, NAK], 2500, `传输 ${image.name}`);
                if (reply === ACK) {
                    offset = end;
                    sequence = (sequence + 1) & 0xff;
                    onBytes(end);
                    continue;
                }
            } catch (error) {
                if (!(error instanceof SerialTimeout)) throw error;
            }
            // Fall back cleanly to standard 1 KiB YMODEM if a receiver only supports STX.
            blockSize = YMODEM_BLOCK_SIZE;
            continue;
        }
        await sendYmodemPacket(link, block, `传输 ${image.name}`);
        offset = end;
        sequence = (sequence + 1) & 0xff;
        onBytes(end);
    }
    await sendYmodemPacket(link, Uint8Array.of(EOT), "结束镜像传输");
}

async function confirmImage(link, timeout, phase) {
    // Some WS63 receivers omit the final 'C' or immediately return a boot reply.
    try {
        if (await link.readReply(300, phase, {allowFinishRequest: true})) return;
    } catch (error) {
        if (!(error instanceof SerialTimeout)) throw error;
    }
    await link.write(ymodemBlock(0, new Uint8Array(), 128));
    // The framed reply confirms the loader started or the write was committed.
    await link.readReply(timeout, phase);
}

async function uploadLoader(link, loader, report) {
    report("loader");
    await sendImage(link, loader, (sent) => report("loader", sent));
    await confirmImage(link, 8000, "启动 LoaderBoot");
}

async function startLoader(link, loader, report) {
    const softwareReset = await isRunningNearDap(link);
    report(softwareReset ? "auto-reset" : "reset");
    await enterBootRom(link, softwareReset);
    await uploadLoader(link, loader, report);
}

async function restoreLoader(link, loader, report) {
    await link.reopen(BOOT_BAUD_RATE);
    if (await pollBootRom(link, 220, {romOnly: true})) {
        // Reopening the port itself reset the board. Its loader was in RAM.
        await uploadLoader(link, loader, report);
        return true;
    }
    try {
        await link.probeLoader(220);
    } catch (error) {
        if (!(error instanceof SerialTimeout)) throw error;
        report("reset");
        await link.pulseReset();
        if (await pollBootRom(link, 220, {romOnly: true})) {
            await uploadLoader(link, loader, report);
        } else {
            await startLoader(link, loader, report);
        }
    }
    return false;
}

async function chooseAppBaud(link, loader, report) {
    for (const baudRate of APP_BAUD_RATES) {
        report("loader", loader.bytes.length, baudRate, "baud");
        let reopenedAtCandidate = false;
        try {
            await link.write(uartCommand(0x5a, baudRate));
            // LoaderBoot acknowledges at the old baud before it reconfigures UART0.
            await link.readReply(600, "切换波特率");
            reopenedAtCandidate = await link.changeBaudRate(baudRate);
            await link.probeLoader(650);
            return {baudRate, reopenReset: false};
        } catch (error) {
            link.signal.throwIfAborted();
            if (link.port.connected === false) throw error;
            report("loader", loader.bytes.length, baudRate, "baud-retry");
            // A refusal at the old baud leaves LoaderBoot ready for the next request.
            if (error instanceof BootRejected) continue;
        }
        const reopenReset = await restoreLoader(link, loader, report);
        if (reopenedAtCandidate && reopenReset) {
            // Lower high-speed rates would require the same reset-inducing reopen.
            return {baudRate: BOOT_BAUD_RATE, reopenReset: true};
        }
    }
    return {baudRate: BOOT_BAUD_RATE, reopenReset: false};
}

export async function flashFirmware(port, firmware, {
    signal = new AbortController().signal,
    onProgress = () => {},
} = {}) {
    const {loader} = firmware;
    const flashImages = firmware.images ?? [firmware.app];
    const totalBytes = loader.bytes.length + flashImages.reduce((sum, image) => sum + image.bytes.length, 0);
    // A cached page can still handle the original stage names during an update.
    const report = (stage, sent = 0, baudRate, detailStage, partInfo) => {
        onProgress(stage, Math.min(0.99, sent / totalBytes), baudRate, detailStage, partInfo);
    };
    const link = new SerialLink(port, signal);
    try {
        await link.reopen(BOOT_BAUD_RATE);
        await startLoader(link, loader, report);
        const {baudRate, reopenReset} = await chooseAppBaud(link, loader, report);

        let completedBytes = loader.bytes.length;
        for (const [index, image] of flashImages.entries()) {
            const partInfo = {
                index: index + 1,
                total: flashImages.length,
                name: image.name,
                label: image.label || image.name,
                address: image.address,
            };
            const detailStage = index === 0 && reopenReset ? "prepare-after-reset" : undefined;
            report("prepare", completedBytes, baudRate, detailStage, partInfo);
            const payload = new Uint8Array(14);
            const view = new DataView(payload.buffer);
            const eraseSize = image.eraseSize ?? Math.ceil(image.bytes.length / ERASE_BLOCK) * ERASE_BLOCK;
            view.setUint32(0, image.address, true);
            view.setUint32(4, image.bytes.length, true);
            view.setUint32(8, eraseSize, true);
            payload[13] = 0xff;
            await link.write(commandFrame(0xd2, payload));
            await link.readReply(30_000, `准备分区 ${image.name}`);

            report("app", completedBytes, baudRate, undefined, partInfo);
            const blockSize = image.name === "ws63-liteos-app-sign.bin" || image.bytes.length > 2048
                ? YMODEM_APP_BLOCK_SIZE
                : YMODEM_BLOCK_SIZE;
            await sendImage(link, image, (sent) => report("app", completedBytes + sent, baudRate, undefined, partInfo),
                blockSize);
            completedBytes += image.bytes.length;
            report("verify", completedBytes, baudRate, undefined, partInfo);
            await confirmImage(link, 10_000, `确认写入分区 ${image.name}`);
        }

        await link.write(commandFrame(0x87, new Uint8Array(2)));
        try {
            await link.readReply(3000, "复位");
        } catch (error) {
            if (!(error instanceof SerialTimeout)) throw error;
            return {needsReset: true, baudRate, reopenReset};
        }
        return {needsReset: false, baudRate, reopenReset};
    } finally {
        await link.close().catch(() => {});
    }
}
