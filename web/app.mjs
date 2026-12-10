// SPDX-License-Identifier: GPL-3.0-or-later

import {FIRMWARE_NAME, MAX_PACKAGE_SIZE, flashFirmware, parseFirmware} from "./flash.mjs?v=3";
import {LocalSerialPort, discoverLocalSerial} from "./local-serial.mjs?v=3";

const releaseButton = document.getElementById("release-button");
const releaseDescription = document.getElementById("release-description");
const localButton = document.getElementById("local-button");
const localFile = document.getElementById("local-file");
const localPortSelect = document.getElementById("local-port");
const localPortLabel = document.getElementById("local-port-label");
const flashButton = document.getElementById("flash-button");
const flashButtonLabel = document.getElementById("flash-button-label");
const cancelButton = document.getElementById("cancel-button");
const progressGroup = document.getElementById("progress-group");
const progressLabel = document.getElementById("progress-label");
const progress = document.getElementById("progress");
const progressValue = document.getElementById("progress-value");
const baudPill = document.getElementById("baud-pill");
const status = document.getElementById("status");
const statusTitle = document.getElementById("status-title");
const statusDetail = document.getElementById("status-detail");
const idleGuide = document.getElementById("idle-guide");
const previewRstBtn = document.getElementById("preview-rst-btn");
const resetLink = document.getElementById("reset-link");
const transportPill = document.getElementById("transport-pill");
const transportText = document.getElementById("transport-text");
const manifest = document.getElementById("firmware-manifest");
const selectedName = document.getElementById("selected-name");
const manifestBadge = document.getElementById("manifest-badge");
const manifestLoader = document.getElementById("manifest-loader");
const manifestApp = document.getElementById("manifest-app");
const manifestAddr = document.getElementById("manifest-addr");
const dropOverlay = document.getElementById("drop-overlay");

// Hardware Stage elements
const stageCanvas = document.getElementById("stage-canvas");
const stageReadout = document.getElementById("stage-readout");
const viewTabs = Array.from(document.querySelectorAll(".view-tab"));
const viewLayers = {
    hero: document.getElementById("layer-hero"),
    front: document.getElementById("layer-front"),
    back: document.getElementById("layer-back"),
    spin: document.getElementById("layer-spin"),
};
const heroRig = document.getElementById("hero-rig");
const enterSpinHint = document.getElementById("enter-spin-hint");
const turntableStage = document.getElementById("turntable-stage");
const orbitCanvas = document.getElementById("orbit-canvas");
const orbitCtx = orbitCanvas.getContext("2d");
const turntableAngle = document.getElementById("turntable-angle");
const resetOrbitBtn = document.getElementById("reset-orbit-btn");
const autoSpinBtn = document.getElementById("auto-spin-btn");
const ledModeButtons = Array.from(document.querySelectorAll(".led-pill"));
const ledRhythmButtons = Array.from(document.querySelectorAll(".rhythm-btn"));
const ledStatusCaption = document.getElementById("led-status-caption");
const pinChips = Array.from(document.querySelectorAll(".pin-chip"));
const jumpPinoutBtn = document.getElementById("jump-pinout");
const pipeSteps = Array.from(document.querySelectorAll(".pipe-step"));

const browserSerial = window.isSecureContext && Boolean(navigator.serial?.requestPort);
const reducedMotion = window.matchMedia("(prefers-reduced-motion: reduce)").matches;

const flashStatuses = {
    "auto-reset": ["正在连接开发板", "已检测到 Near-DAP，正在尝试软件复位。"],
    loader: ["正在加载 LoaderBoot", "通过 115.2 kbps 串口写入引导程序，请保持 USB 连接。"],
    baud: ["正在探测高速波特率", "尝试切换至最高 2.0 Mbps 传输速率。"],
    "baud-retry": ["正在降档适配波特率", "重新协商稳定速率后继续写入。"],
    prepare: ["正在擦除应用分区", "准备写入 0x230000 应用分区，请勿断开 USB。"],
    "prepare-after-reset": ["正在以基础速率准备分区", "重开串口触发复位，已自动重载 LoaderBoot。"],
    app: ["正在写入 Near-DAP 固件", "高速 YMODEM 传输中，请保持 USB 连接。"],
    verify: ["正在校验并提交写入", "等待 WS63 确认 Flash CRC 并重启。"],
};

const waitingStages = new Set(["reset", "auto-reset", "baud", "baud-retry"]);
const manualResetHintDelay = 3000;
const defaultReadout = "25.4 × 45.1 mm · WS63";

const ledDescriptions = {
    sle: {name: "星闪 SLE", detail: "4M PHY 无线链路"},
    uart: {name: "有线 SWD", detail: "USB 2M 本地直连"},
    wifi: {name: "Wi-Fi DAP", detail: "2.4 GHz TCP :4441"},
};
const rhythmDescriptions = {
    steady: "柔光缓呼吸",
    slow: "1 Hz · CMSIS-DAP 呼吸",
    fast: "4 Hz · 高速流呼吸",
};

const ORBIT_PITCHES = [-72, -48, -24, 0, 24, 48, 72];
const ORBIT_YAW_STEPS = 24;
const ORBIT_COLS = 6;
const ORBIT_CELL = 380;
const ORBIT_DEFAULT_YAW = 2;
const ORBIT_DEFAULT_PITCH = 2;

let release;
let selection;
let busy = false;
let cancelWait;
let localSerial;
let currentView = "hero";
let userLedMode = "sle";
let userLedRhythm = "steady";
let hardwareLedOverride = null;
let previewRst = false;
let focusPin = "";

// 2D Spherical Orbit state (Yaw 0..23 x Pitch 0..6)
const orbitRings = new Array(ORBIT_PITCHES.length).fill(null);
let orbitPreloading = false;
let orbitYaw = ORBIT_DEFAULT_YAW;
let orbitPitch = ORBIT_DEFAULT_PITCH;
let autoSpinTimer = null;
let dragDepth = 0;

function formatBytes(bytes) {
    if (bytes >= 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(2)} MiB`;
    return `${(bytes / 1024).toFixed(1)} KiB`;
}

function formatBaud(rate) {
    if (!rate) return "";
    if (rate >= 1_000_000) return `${(rate / 1_000_000).toFixed(rate % 1_000_000 === 0 ? 1 : 2)} Mbps`;
    return `${(rate / 1000).toFixed(1)} kbps`;
}

/* ==========================================================================
   HARDWARE STAGE: VIEWS, LED SIMULATOR, PARALLAX, 360° TURNTABLE, PIN FOCUS
   ========================================================================== */

function applyLedVisual() {
    const active = hardwareLedOverride ?? {mode: userLedMode, rhythm: userLedRhythm};
    stageCanvas.dataset.led = active.mode;
    stageCanvas.dataset.rhythm = active.rhythm;

    if (hardwareLedOverride) {
        ledStatusCaption.textContent = hardwareLedOverride.caption;
    } else {
        const modeInfo = ledDescriptions[userLedMode];
        ledStatusCaption.textContent = `${modeInfo.name} · ${modeInfo.detail} · ${rhythmDescriptions[userLedRhythm]}`;
    }

    for (const btn of ledModeButtons) {
        btn.setAttribute("aria-pressed", String(btn.dataset.ledMode === userLedMode));
    }
    for (const btn of ledRhythmButtons) {
        btn.setAttribute("aria-pressed", String(btn.dataset.ledRhythm === userLedRhythm));
    }
}

function setLedOverride(override) {
    hardwareLedOverride = override;
    applyLedVisual();
}

function loadOrbitRing(pitchIdx) {
    if (orbitRings[pitchIdx]) return;
    const img = new Image();
    img.decoding = "async";
    img.onload = () => {
        if (currentView === "spin") drawOrbitFrame();
    };
    img.src = `./images/orbit-${pitchIdx}.webp`;
    orbitRings[pitchIdx] = img;
}

function ensureOrbitLoaded() {
    if (orbitPreloading) return;
    orbitPreloading = true;
    // Load the active elevation ring first, then expand outward so vertical drag is instant.
    const order = [orbitPitch];
    for (let d = 1; d < ORBIT_PITCHES.length; d++) {
        if (orbitPitch - d >= 0) order.push(orbitPitch - d);
        if (orbitPitch + d < ORBIT_PITCHES.length) order.push(orbitPitch + d);
    }
    for (const idx of order) loadOrbitRing(idx);
}

function findLoadedRing(preferred) {
    const exact = orbitRings[preferred];
    if (exact?.complete && exact.naturalWidth > 0) return exact;
    for (let d = 1; d < ORBIT_PITCHES.length; d++) {
        const down = orbitRings[preferred - d];
        if (down?.complete && down.naturalWidth > 0) return down;
        const up = orbitRings[preferred + d];
        if (up?.complete && up.naturalWidth > 0) return up;
    }
    return null;
}

function drawOrbitFrame() {
    const yawDeg = (orbitYaw * (360 / ORBIT_YAW_STEPS)) % 360;
    const pitchDeg = ORBIT_PITCHES[orbitPitch];
    const sign = pitchDeg > 0 ? "+" : "";
    turntableAngle.textContent = `${String(Math.round(yawDeg)).padStart(3, "0")}° · ${sign}${pitchDeg}°`;
    const img = findLoadedRing(orbitPitch);
    if (!img || !orbitCtx) return;
    const sx = (orbitYaw % ORBIT_COLS) * ORBIT_CELL;
    const sy = Math.floor(orbitYaw / ORBIT_COLS) * ORBIT_CELL;
    orbitCtx.clearRect(0, 0, orbitCanvas.width, orbitCanvas.height);
    orbitCtx.imageSmoothingEnabled = true;
    orbitCtx.imageSmoothingQuality = "high";
    orbitCtx.drawImage(img, sx, sy, ORBIT_CELL, ORBIT_CELL, 0, 0, orbitCanvas.width, orbitCanvas.height);
}

function setOrbitAngles(yaw, pitch) {
    orbitYaw = ((Math.round(yaw) % ORBIT_YAW_STEPS) + ORBIT_YAW_STEPS) % ORBIT_YAW_STEPS;
    orbitPitch = Math.max(0, Math.min(ORBIT_PITCHES.length - 1, Math.round(pitch)));
    drawOrbitFrame();
}

function stopAutoSpin() {
    if (autoSpinTimer) {
        clearInterval(autoSpinTimer);
        autoSpinTimer = null;
    }
    autoSpinBtn.setAttribute("aria-pressed", "false");
    autoSpinBtn.textContent = "自动旋转";
}

function toggleAutoSpin() {
    if (autoSpinTimer) {
        stopAutoSpin();
        return;
    }
    ensureOrbitLoaded();
    autoSpinBtn.setAttribute("aria-pressed", "true");
    autoSpinBtn.textContent = "暂停旋转";
    autoSpinTimer = setInterval(() => setOrbitAngles(orbitYaw + 1, orbitPitch), 120);
}

function setView(view) {
    if (!viewLayers[view]) return;
    if (view !== "spin") stopAutoSpin();
    if (view === "spin") {
        ensureOrbitLoaded();
        drawOrbitFrame();
    }
    currentView = view;
    stageCanvas.dataset.view = view;
    for (const [key, layer] of Object.entries(viewLayers)) {
        layer.hidden = key !== view;
    }
    for (const tab of viewTabs) {
        tab.setAttribute("aria-selected", String(tab.dataset.view === view));
    }
    if (view !== "front") clearFocusPin();
}

function setFocusPin(pin) {
    focusPin = pin;
    if (pin) {
        stageCanvas.dataset.focusPin = pin;
    } else {
        delete stageCanvas.dataset.focusPin;
    }
    for (const chip of pinChips) {
        chip.setAttribute("aria-pressed", String(chip.dataset.inspectPin === pin));
    }
}

function clearFocusPin() {
    setFocusPin("");
}

// View tabs
for (const tab of viewTabs) {
    tab.addEventListener("click", () => setView(tab.dataset.view));
}

enterSpinHint.addEventListener("click", () => {
    setView("spin");
});

function syncResetVisual() {
    const active = status.dataset.state === "reset" || previewRst;
    stageCanvas.dataset.reset = String(active);
    previewRstBtn.setAttribute("aria-pressed", String(previewRst));
}

previewRstBtn.addEventListener("click", () => {
    previewRst = !previewRst;
    if (previewRst && (currentView === "back" || currentView === "spin")) setView("hero");
    syncResetVisual();
});

previewRstBtn.addEventListener("mouseenter", () => {
    if (status.dataset.state !== "reset") stageCanvas.dataset.reset = "true";
});

previewRstBtn.addEventListener("mouseleave", () => {
    syncResetVisual();
});

// LED Mode Inspector buttons
for (const btn of ledModeButtons) {
    btn.addEventListener("click", () => {
        userLedMode = btn.dataset.ledMode;
        if (!busy) hardwareLedOverride = null;
        if (currentView === "back" || currentView === "spin") setView("hero");
        applyLedVisual();
    });
}

for (const btn of ledRhythmButtons) {
    btn.addEventListener("click", () => {
        userLedRhythm = btn.dataset.ledRhythm;
        if (!busy) hardwareLedOverride = null;
        if (currentView === "back" || currentView === "spin") setView("hero");
        applyLedVisual();
    });
}

// Pinout quick inspection chips
for (const chip of pinChips) {
    chip.addEventListener("click", () => {
        const pin = chip.dataset.inspectPin;
        const nextPin = currentView === "front" && focusPin === pin ? "" : pin;
        setView("front");
        setFocusPin(nextPin);
    });
    chip.addEventListener("mouseenter", () => {
        if (currentView === "front") setFocusPin(chip.dataset.inspectPin);
    });
    chip.addEventListener("mouseleave", () => {
        if (currentView === "front" && !chip.matches("[aria-pressed='true']")) {
            // Keep click-selected pin or clear hover focus
            const pressed = pinChips.find((c) => c.getAttribute("aria-pressed") === "true");
            setFocusPin(pressed ? pressed.dataset.inspectPin : "");
        }
    });
}

jumpPinoutBtn.addEventListener("click", () => {
    setView("front");
    clearFocusPin();
    document.getElementById("board-guide").scrollIntoView({behavior: reducedMotion ? "auto" : "smooth", block: "nearest"});
});

// Subtle 3D tilt parallax + seamless drag in any direction into 360° 3D orbit
let heroDrag = null;
heroRig.addEventListener("pointerdown", (event) => {
    if (event.button !== 0 && event.pointerType === "mouse") return;
    heroDrag = {x: event.clientX, y: event.clientY, pointerId: event.pointerId};
    ensureOrbitLoaded();
});

heroRig.addEventListener("pointermove", (event) => {
    if (heroDrag && event.pointerId === heroDrag.pointerId) {
        const dx = event.clientX - heroDrag.x;
        const dy = event.clientY - heroDrag.y;
        if (Math.hypot(dx, dy) > 18) {
            const startX = event.clientX;
            const startY = event.clientY;
            heroDrag = null;
            setView("spin");
            startOrbitDrag(startX, startY, event.pointerId);
            return;
        }
    }
    if (reducedMotion || event.pointerType !== "mouse") return;
    const rect = heroRig.getBoundingClientRect();
    const nx = ((event.clientX - rect.left) / rect.width - 0.5) * 2;
    const ny = ((event.clientY - rect.top) / rect.height - 0.5) * 2;
    heroRig.style.setProperty("--rx", `${(-ny * 5.2).toFixed(2)}deg`);
    heroRig.style.setProperty("--ry", `${(nx * 6.2).toFixed(2)}deg`);
    heroRig.style.setProperty("--sx", `${(-nx * 10).toFixed(1)}px`);
    heroRig.style.setProperty("--sy", `${(18 - ny * 8).toFixed(1)}px`);
});

function resetHeroTilt() {
    heroDrag = null;
    heroRig.style.setProperty("--rx", "0deg");
    heroRig.style.setProperty("--ry", "0deg");
    heroRig.style.setProperty("--sx", "0px");
    heroRig.style.setProperty("--sy", "18px");
}

heroRig.addEventListener("pointerup", () => { heroDrag = null; });
heroRig.addEventListener("pointercancel", resetHeroTilt);
heroRig.addEventListener("pointerleave", resetHeroTilt);

// 2D Spherical 3D Orbit pointer & keyboard interaction (Yaw + Pitch)
let orbitDrag = null;
function startOrbitDrag(clientX, clientY, pointerId) {
    stopAutoSpin();
    orbitDrag = {startX: clientX, startY: clientY, startYaw: orbitYaw, startPitch: orbitPitch, pointerId};
    try {
        turntableStage.setPointerCapture(pointerId);
    } catch {
        // Synthetic or cross-element pointer capture is optional.
    }
}

turntableStage.addEventListener("pointerdown", (event) => {
    if (event.target.closest("button")) return;
    if (event.button !== 0 && event.pointerType === "mouse") return;
    startOrbitDrag(event.clientX, event.clientY, event.pointerId);
});

turntableStage.addEventListener("pointermove", (event) => {
    if (!orbitDrag || event.pointerId !== orbitDrag.pointerId) return;
    // Dragging right rotates board right (camera yaw decreases); dragging down tilts top toward viewer (pitch increases).
    const deltaYaw = -Math.round((event.clientX - orbitDrag.startX) / 16);
    const deltaPitch = Math.round((event.clientY - orbitDrag.startY) / 34);
    setOrbitAngles(orbitDrag.startYaw + deltaYaw, orbitDrag.startPitch + deltaPitch);
});

function endOrbitDrag(event) {
    if (!orbitDrag || event.pointerId !== orbitDrag.pointerId) return;
    orbitDrag = null;
}

turntableStage.addEventListener("pointerup", endOrbitDrag);
turntableStage.addEventListener("pointercancel", endOrbitDrag);
turntableStage.addEventListener("keydown", (event) => {
    if (event.key === "ArrowRight") {
        event.preventDefault();
        stopAutoSpin();
        setOrbitAngles(orbitYaw - 1, orbitPitch);
    } else if (event.key === "ArrowLeft") {
        event.preventDefault();
        stopAutoSpin();
        setOrbitAngles(orbitYaw + 1, orbitPitch);
    } else if (event.key === "ArrowUp") {
        event.preventDefault();
        stopAutoSpin();
        setOrbitAngles(orbitYaw, orbitPitch - 1);
    } else if (event.key === "ArrowDown") {
        event.preventDefault();
        stopAutoSpin();
        setOrbitAngles(orbitYaw, orbitPitch + 1);
    } else if (event.key === "Home") {
        event.preventDefault();
        stopAutoSpin();
        setOrbitAngles(ORBIT_DEFAULT_YAW, ORBIT_DEFAULT_PITCH);
    }
});

resetOrbitBtn.addEventListener("click", () => {
    stopAutoSpin();
    setOrbitAngles(ORBIT_DEFAULT_YAW, ORBIT_DEFAULT_PITCH);
});

autoSpinBtn.addEventListener("click", toggleAutoSpin);

/* ==========================================================================
   PIPELINE, STATUS, AND PROGRESS UI
   ========================================================================== */

const pipelineOrder = ["connect", "loader", "baud", "app", "verify"];

function stageToPipeIndex(stage) {
    switch (stage) {
        case "reset":
        case "auto-reset":
            return 0;
        case "loader":
            return 1;
        case "baud":
        case "baud-retry":
        case "prepare":
        case "prepare-after-reset":
            return 2;
        case "app":
            return 3;
        case "verify":
            return 4;
        default:
            return -1;
    }
}

function setPipelineState(activeStage, mode = "active") {
    if (activeStage === "idle") {
        for (const el of pipeSteps) delete el.dataset.state;
        return;
    }
    if (activeStage === "done") {
        for (const el of pipeSteps) el.dataset.state = "done";
        return;
    }
    const idx = stageToPipeIndex(activeStage);
    pipeSteps.forEach((el, i) => {
        if (idx < 0) {
            delete el.dataset.state;
        } else if (i < idx) {
            el.dataset.state = "done";
        } else if (i === idx) {
            el.dataset.state = mode;
        } else {
            delete el.dataset.state;
        }
    });
}

function setBaudBadge(rate) {
    if (!rate) {
        baudPill.hidden = true;
        return;
    }
    const label = formatBaud(rate);
    baudPill.textContent = label;
    baudPill.hidden = false;
}

function showStatus(state, title = "", detail = "") {
    if (status.dataset.state === state && statusTitle.textContent === title
        && (statusDetail.hidden ? "" : statusDetail.textContent) === detail) return;
    status.dataset.state = state;
    status.hidden = !title;
    idleGuide.hidden = Boolean(title) || !progressGroup.hidden;
    statusTitle.textContent = title;
    statusDetail.textContent = detail;
    statusDetail.hidden = !detail;
    resetLink.hidden = state !== "reset";
    if (state === "reset") previewRst = false;
    syncResetVisual();

    if (state === "reset") {
        if (currentView === "back" || currentView === "spin") setView("hero");
        stageReadout.textContent = "等待按下板载 RST";
    } else if (state === "done") {
        stageReadout.textContent = "固件烧录完成 · 就绪";
    } else if (!busy) {
        stageReadout.textContent = defaultReadout;
    }
}

function setProgress(percent, label) {
    if (label) progressLabel.textContent = label;
    if (progress.value === percent) return;
    progress.value = percent;
    progressValue.textContent = `${percent}%`;
}

function updateButtons() {
    releaseButton.disabled = busy || !release;
    localButton.disabled = busy;
    localPortSelect.disabled = busy;
    flashButton.disabled = busy || !selection || !(localSerial ? localPortSelect.value : browserSerial);
    releaseButton.setAttribute("aria-pressed", String(selection?.source === "release"));
    localButton.setAttribute("aria-pressed", String(selection?.source === "local"));
}

/* ==========================================================================
   SERIAL CAPABILITY & RELEASE METADATA
   ========================================================================== */

async function setupSerial() {
    localSerial = await discoverLocalSerial();
    if (localSerial) {
        if (localSerial.ports.length > 1) localPortSelect.add(new Option("请选择串口", ""));
        for (const port of localSerial.ports) localPortSelect.add(new Option(port, port));
        localPortLabel.hidden = false;
        flashButtonLabel.textContent = "开始烧录";
        transportPill.dataset.mode = "local";
        transportText.textContent = localSerial.ports.length === 1
            ? `本机串口桥 · ${localSerial.ports[0]}`
            : `本机串口桥 · ${localSerial.ports.length} 个串口`;
    } else if (browserSerial) {
        transportPill.dataset.mode = "webserial";
        transportText.textContent = "Web Serial 就绪";
    } else {
        transportPill.dataset.mode = "unsupported";
        transportText.textContent = "串口不可用";
        const note = document.getElementById("browser-note");
        note.textContent = window.isSecureContext
            ? "当前浏览器不支持 Web Serial 串口访问。请使用桌面版 Chrome 或 Edge 打开本页。"
            : "请通过 HTTPS 或本机 localhost 安全地址打开烧录工具。";
        note.hidden = false;
    }
    updateButtons();
}

async function readReleaseInfo() {
    try {
        const response = await fetch("./release.json", {cache: "no-store", signal: AbortSignal.timeout(6000)});
        if (!response.ok) throw new Error("Release metadata unavailable");
        const {repository, firmware} = await response.json();
        if (typeof repository === "string" && /^[\w.-]+\/[\w.-]+$/.test(repository)) {
            const repoLink = document.getElementById("repository-link");
            const releasesLink = document.getElementById("releases-link");
            repoLink.href = `https://github.com/${repository}`;
            releasesLink.href = `${repoLink.href}/releases`;
            repoLink.hidden = false;
            releasesLink.hidden = false;
        }
        if (typeof firmware?.tag === "string" && /^[a-f\d]{64}$/.test(firmware.sha256)) {
            release = firmware;
            releaseDescription.textContent = `${release.tag} · SHA-256`;
            releaseButton.hidden = false;
        }
    } catch {
        // Local file selection remains available even without release metadata.
    }
    updateButtons();
}

/* ==========================================================================
   FIRMWARE SELECTION & DRAG-AND-DROP
   ========================================================================== */

async function chooseFirmware(source, name, readBytes) {
    if (busy) return;
    busy = true;
    selection = undefined;
    manifest.hidden = true;
    progressGroup.hidden = true;
    setBaudBadge(0);
    setPipelineState("idle");
    setProgress(0, "烧录进度");
    showStatus("active", "正在读取并校验固件");
    updateButtons();
    try {
        const buffer = await readBytes();
        const firmware = parseFirmware(buffer);
        selection = {firmware, source};
        selectedName.textContent = name;
        manifestBadge.textContent = source === "release" ? "SHA-256 · CRC-16 ✓" : "CRC-16 ✓";
        manifestLoader.textContent = formatBytes(firmware.loader.bytes.length);
        manifestApp.textContent = formatBytes(firmware.app.bytes.length);
        manifestAddr.textContent = `0x${firmware.app.address.toString(16).toUpperCase()}`;
        manifest.hidden = false;
        showStatus("idle");
    } catch (error) {
        showStatus("error", "无法读取固件", error.message);
    } finally {
        busy = false;
        updateButtons();
    }
}

function handleLocalFile(file) {
    if (!file || busy) return;
    chooseFirmware("local", file.name, async () => {
        if (file.size > MAX_PACKAGE_SIZE) throw new Error("文件大小超出 WS63 应用包限制。");
        return file.arrayBuffer();
    });
}

releaseButton.addEventListener("click", () => {
    chooseFirmware("release", FIRMWARE_NAME, async () => {
        const response = await fetch(`./firmware/${FIRMWARE_NAME}?sha256=${release.sha256}`, {
            cache: "no-store",
            signal: AbortSignal.timeout(20_000),
        });
        if (!response.ok) throw new Error("发布版下载失败。请稍后重试，或选择本地固件。");
        const buffer = await response.arrayBuffer();
        if (buffer.byteLength > MAX_PACKAGE_SIZE) throw new Error("发布版固件大小超出 WS63 应用包限制。");
        const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", buffer));
        const hex = Array.from(digest, (byte) => byte.toString(16).padStart(2, "0")).join("");
        if (hex !== release.sha256) throw new Error("发布版 SHA-256 校验失败，请稍后重试。");
        return buffer;
    });
});

localButton.addEventListener("click", () => localFile.click());
localFile.addEventListener("change", () => {
    const [file] = localFile.files;
    localFile.value = "";
    handleLocalFile(file);
});

// Full-page drag-and-drop support for .fwpkg files
window.addEventListener("dragenter", (event) => {
    if (busy || !event.dataTransfer?.types?.includes("Files")) return;
    event.preventDefault();
    dragDepth++;
    dropOverlay.hidden = false;
});

window.addEventListener("dragover", (event) => {
    if (busy || !event.dataTransfer?.types?.includes("Files")) return;
    event.preventDefault();
});

window.addEventListener("dragleave", () => {
    dragDepth = Math.max(0, dragDepth - 1);
    if (dragDepth === 0) dropOverlay.hidden = true;
});

window.addEventListener("drop", (event) => {
    dragDepth = 0;
    dropOverlay.hidden = true;
    if (busy || !event.dataTransfer?.files?.length) return;
    event.preventDefault();
    handleLocalFile(event.dataTransfer.files[0]);
});

/* ==========================================================================
   FLASH EXECUTION & LIVE TELEMETRY
   ========================================================================== */

flashButton.addEventListener("click", async () => {
    if (flashButton.disabled) return;
    busy = true;
    progressGroup.hidden = true;
    setBaudBadge(0);
    setProgress(0, "烧录进度");
    setPipelineState("auto-reset", "active");
    if (!localSerial) showStatus("active", "请选择开发板的 USB-SERIAL 串口");
    updateButtons();

    const controller = new AbortController();
    let port;
    let currentStage;
    let resetTimer;

    const showResetPrompt = () => {
        setPipelineState("reset", "reset");
        setLedOverride({mode: "wifi", rhythm: "slow", caption: "等待复位进入下载模式 · 请按板载 RST"});
        showStatus("reset", "请按一下板载 RST", "RST 位于 USB-C 接口左侧（已在左侧板图高光标出）。请保持此页在前台。");
    };

    try {
        port = localSerial
            ? new LocalSerialPort(localPortSelect.value, localSerial.key)
            : await navigator.serial.requestPort();
        showStatus("active", "正在打开串口", "初始化 115.2 kbps 串口并探测板端状态。");
        setBaudBadge(115200);
        setLedOverride({mode: "sle", rhythm: "slow", caption: "串口已打开 · 正在与 WS63 握手"});

        const {needsReset, baudRate} = await flashFirmware(port, selection.firmware, {
            signal: controller.signal,
            onProgress(stage, fraction, rate, detailStage = stage) {
                if (rate) {
                    setBaudBadge(rate);
                    stageReadout.textContent = `${formatBaud(rate)} · 烧录中`;
                }
                if (currentStage !== detailStage) {
                    currentStage = detailStage;
                    clearTimeout(resetTimer);
                    cancelWait = waitingStages.has(detailStage) ? controller : undefined;
                    cancelButton.hidden = !cancelWait;
                    if (detailStage === "reset") {
                        showResetPrompt();
                    } else {
                        const copy = flashStatuses[detailStage] ?? flashStatuses[stage] ?? flashStatuses.loader;
                        setPipelineState(detailStage, "active");
                        showStatus("active", ...copy);
                        if (detailStage === "auto-reset") {
                            setLedOverride({mode: "sle", rhythm: "slow", caption: "正在发送 AT+RST 自动进入下载模式"});
                            resetTimer = setTimeout(showResetPrompt, manualResetHintDelay);
                        } else {
                            const rateText = rate ? ` · ${formatBaud(rate)}` : "";
                            setLedOverride({mode: "sle", rhythm: "fast", caption: `固件写入中${rateText}`});
                        }
                    }
                    progressGroup.hidden = stage === "reset" || stage === "auto-reset";
                }
                const label = stage === "loader"
                    ? "加载 LoaderBoot"
                    : stage === "app"
                        ? `写入应用固件${rate ? ` · ${formatBaud(rate)}` : ""}`
                        : stage === "verify"
                            ? "校验 Flash 写入"
                            : "烧录进度";
                setProgress(Math.floor(fraction * 100), label);
            },
        });

        setProgress(100, `烧录完成${baudRate ? ` · ${formatBaud(baudRate)}` : ""}`);
        if (baudRate) setBaudBadge(baudRate);
        if (needsReset) {
            setPipelineState("verify", "reset");
            setLedOverride({mode: "uart", rhythm: "slow", caption: "烧录完成 · 请按一下 RST 启动新固件"});
            showStatus("reset", "烧录完成，请按一下 RST", "按下 USB-C 接口左侧的 RST 按键即可启动 Near-DAP。");
        } else {
            setPipelineState("done");
            setLedOverride({mode: "uart", rhythm: "steady", caption: "烧录完成 · Near-DAP 已就绪"});
            showStatus("done", "烧录完成", "开发板已自动重启，可以直接开始使用 Near-DAP。");
        }
    } catch (error) {
        if (controller.signal.aborted || (!port && error.name === "NotFoundError")) {
            progressGroup.hidden = true;
            setBaudBadge(0);
            setPipelineState("idle");
            setLedOverride(null);
            showStatus("idle", "已取消烧录");
        } else if (!currentStage) {
            setPipelineState("auto-reset", "error");
            setLedOverride(null);
            showStatus("error", "无法打开串口", "请关闭占用串口的程序，确认开发板连接稳固后重试。");
        } else {
            setPipelineState(currentStage, "error");
            setLedOverride(null);
            showStatus("error", "烧录未完成", error.message);
        }
    } finally {
        clearTimeout(resetTimer);
        cancelWait = undefined;
        cancelButton.hidden = true;
        busy = false;
        updateButtons();
    }
});

cancelButton.addEventListener("click", () => cancelWait?.abort());
localPortSelect.addEventListener("change", updateButtons);

applyLedVisual();
setOrbitAngles(ORBIT_DEFAULT_YAW, ORBIT_DEFAULT_PITCH);
updateButtons();
setupSerial();
readReleaseInfo();
