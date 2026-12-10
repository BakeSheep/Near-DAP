// SPDX-License-Identifier: GPL-3.0-or-later

export async function discoverLocalSerial() {
    if (window.location.hostname !== "127.0.0.1") return;
    try {
        const response = await fetch("./serial/config", {
            cache: "no-store",
            signal: AbortSignal.timeout(2000),
        });
        if (!response.ok) return;
        const config = await response.json();
        if (typeof config.key === "string" && Array.isArray(config.ports) && config.ports.length
            && config.ports.every((port) => typeof port === "string" && /^COM[1-9]\d*$/.test(port))) {
            return config;
        }
    } catch {
        // The static flasher also works without the local server.
    }
}

export class LocalSerialPort {
    constructor(name, key) {
        this.name = name;
        this.key = key;
    }

    async request(action, body, signal = AbortSignal.timeout(4000)) {
        const headers = {"X-Near-DAP-Key": this.key};
        if (this.session) headers["X-Near-DAP-Session"] = this.session;
        const response = await fetch(`./serial/${action}`, {
            method: "POST",
            headers,
            body,
            signal,
        });
        if (!response.ok) {
            const result = await response.json().catch(() => ({}));
            throw new Error(result.error || `本机串口服务请求失败（HTTP ${response.status}）。`);
        }
        return response;
    }

    async open({baudRate}) {
        const response = await this.request("open", JSON.stringify({port: this.name, baudRate}));
        this.session = (await response.json()).session;
        const readAbort = new AbortController();
        this.readAbort = readAbort;
        this.readable = new ReadableStream({
            pull: async (controller) => {
                while (!readAbort.signal.aborted) {
                    const reply = await this.request("read", undefined, readAbort.signal);
                    const bytes = new Uint8Array(await reply.arrayBuffer());
                    if (readAbort.signal.aborted) return;
                    if (bytes.length) {
                        controller.enqueue(bytes);
                        return;
                    }
                }
            },
            cancel: () => readAbort.abort(),
        }, {highWaterMark: 0});
        this.writable = new WritableStream({
            write: (bytes) => this.request("write", bytes),
        });
    }

    async close() {
        this.readAbort.abort();
        try {
            await this.request("close");
        } finally {
            this.session = undefined;
        }
    }

    async setSignals({dataTerminalReady, requestToSend}) {
        await this.request("signals", JSON.stringify({dtr: dataTerminalReady, rts: requestToSend}));
    }

    async setBaudRate(baudRate) {
        await this.request("baud", JSON.stringify({baudRate}));
    }
}
