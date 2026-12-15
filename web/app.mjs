// SPDX-License-Identifier: GPL-3.0-or-later

import {FIRMWARE_FULL_NAME, FIRMWARE_NAME, MAX_PACKAGE_SIZE, flashFirmware, parseFirmware} from "./flash.mjs?v=5";
import {LocalSerialPort, discoverLocalSerial} from "./local-serial.mjs?v=3";
import {Board3DViewer} from "./viewer3d.mjs?v=1";

// Firmware Mode & Release Panel elements
const modeTabRelease = document.getElementById("mode-tab-release");
const modeTabLocal = document.getElementById("mode-tab-local");
const panelRelease = document.getElementById("panel-release");
const panelLocal = document.getElementById("panel-local");
const releaseModeBadge = document.getElementById("release-mode-badge");
const releaseCard = document.getElementById("release-card");
const releaseTitle = document.getElementById("release-title");
const releaseDescription = document.getElementById("release-description");
const releaseDetailLink = document.getElementById("release-detail-link");
const changelogDate = document.getElementById("changelog-date");
const changelogBody = document.getElementById("changelog-body");
const releaseVariantSwitch = document.getElementById("release-variant-switch");
const variantFullBtn = document.getElementById("variant-full");
const variantUpgradeBtn = document.getElementById("variant-upgrade");
const releaseButton = document.getElementById("release-button");
const releaseButtonLabel = document.getElementById("release-button-label");
const switchLocalBtn = document.getElementById("switch-local-btn");
const localButton = document.getElementById("local-button");
const localFile = document.getElementById("local-file");

// Flasher Console elements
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
const manifestAppLabel = document.getElementById("manifest-app-label");
const manifestApp = document.getElementById("manifest-app");
const manifestAddrLabel = document.getElementById("manifest-addr-label");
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
const orbitStatus = document.getElementById("orbit-status");
const turntableAngle = document.getElementById("turntable-angle");
const resetOrbitBtn = document.getElementById("reset-orbit-btn");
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
    "prepare-after-reset": [
        "已自动回退 115.2 kbps 准备分区",
        "Windows 浏览器重开串口触发了 CH330N 复位。如需 2 Mbps 极速烧录，请使用本机串口桥 serve_web_flasher.py。",
    ],
    app: ["正在写入 Near-DAP 固件", "高速 YMODEM 传输中，请保持 USB 连接。"],
    verify: ["正在校验并提交写入", "等待 WS63 确认 Flash CRC 并重启。"],
};

const waitingStages = new Set(["reset", "auto-reset", "baud", "baud-retry"]);
const manualResetHintDelay = 3000;
const defaultReadout = "25.4 × 45.1 mm · WS63";

const ledDescriptions = {
    ready: {name: "空闲就绪", detail: "柔和绿 · 无异常待机"},
    uart: {name: "有线 SWD", detail: "青色 · USB 2M 本地访问"},
    sle: {name: "星闪 SLE", detail: "蓝色 · 4M PHY 无线访问"},
    wifi: {name: "Wi-Fi DAP", detail: "琥珀色 · TCP :4441 访问"},
    error: {name: "故障告警", detail: "红色 · SWD / Wi-Fi / 串口异常"},
};
const rhythmDescriptions = {
    solid: "常亮（零关中断）",
    wait: "无线连接 / 配对呼吸",
};

let release;
let selection;
let selectedVariant = "upgrade";
let busy = false;
let cancelWait;
let localSerial;
let fwMode = "release";
let userPickedFwMode = false;
let currentView = "hero";
let userLedMode = "ready";
let userLedRhythm = "solid";
let hardwareLedOverride = null;
let previewRst = false;
let focusPin = "";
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

function formatDate(iso) {
    if (typeof iso !== "string") return "";
    const parsed = new Date(iso);
    if (Number.isNaN(parsed.getTime())) return "";
    const y = parsed.getFullYear();
    const m = String(parsed.getMonth() + 1).padStart(2, "0");
    const d = String(parsed.getDate()).padStart(2, "0");
    return `${y}-${m}-${d}`;
}

/* ==========================================================================
   SAFE RELEASE CHANGELOG RENDERER (Pure DOM nodes, zero innerHTML)
   ========================================================================== */

function renderChangelog(notes) {
    changelogBody.textContent = "";
    const text = typeof notes === "string" ? notes.trim() : "";
    if (!text) {
        const empty = document.createElement("p");
        empty.className = "changelog-empty";
        empty.textContent = release
            ? "此发行版未附带详细更新日志，可点击右上角「发布页」前往 GitHub 查看。"
            : "当前仓库尚未发布正式 Release。首个正式版本发布后，GitHub Pages 会自动抓取发行版固件包与对应的版本更新日志展示于此。";
        changelogBody.append(empty);
        return;
    }

    let list = null;
    for (const rawLine of text.split(/\r?\n/)) {
        const line = rawLine.trim();
        if (!line) {
            list = null;
            continue;
        }
        const heading = line.match(/^#{1,4}\s+(.+)$/);
        if (heading) {
            list = null;
            const h = document.createElement("h4");
            h.textContent = heading[1];
            changelogBody.append(h);
            continue;
        }
        const bullet = line.match(/^[-*•]\s+(.+)$/);
        if (bullet) {
            if (!list) {
                list = document.createElement("ul");
                changelogBody.append(list);
            }
            const li = document.createElement("li");
            li.textContent = bullet[1];
            list.append(li);
            continue;
        }
        list = null;
        const p = document.createElement("p");
        p.textContent = line;
        changelogBody.append(p);
    }
}

/* ==========================================================================
   FIRMWARE MODE TABS (RELEASE / LOCAL)
   ========================================================================== */

function setFwMode(mode, {byUser = false} = {}) {
    if (mode !== "release" && mode !== "local") return;
    if (byUser) userPickedFwMode = true;
    fwMode = mode;
    modeTabRelease.setAttribute("aria-selected", String(mode === "release"));
    modeTabLocal.setAttribute("aria-selected", String(mode === "local"));
    panelRelease.hidden = mode !== "release";
    panelLocal.hidden = mode !== "local";
}

modeTabRelease.addEventListener("click", () => setFwMode("release", {byUser: true}));
modeTabLocal.addEventListener("click", () => setFwMode("local", {byUser: true}));
switchLocalBtn.addEventListener("click", () => setFwMode("local", {byUser: true}));

/* ==========================================================================
   STEPLESS REAL-TIME WEBGL2 3D VIEWER & STAGE CONTROLS
   ========================================================================== */

const viewer3d = new Board3DViewer(orbitCanvas, {
    onAngleChange(yawDeg, pitchDeg) {
        const sign = pitchDeg > 0 ? "+" : "";
        turntableAngle.textContent = `${String(yawDeg).padStart(3, "0")}° · ${sign}${pitchDeg}°`;
    },
    onStatus(message) {
        orbitStatus.textContent = message;
        orbitStatus.hidden = !message;
    },
});

function applyLedVisual() {
    const active = hardwareLedOverride ?? {mode: userLedMode, rhythm: userLedRhythm};
    stageCanvas.dataset.led = active.mode;
    stageCanvas.dataset.rhythm = active.rhythm;
    viewer3d.setLed(active.mode, active.rhythm);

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

function setView(view) {
    if (!viewLayers[view]) return;
    currentView = view;
    stageCanvas.dataset.view = view;
    for (const [key, layer] of Object.entries(viewLayers)) {
        layer.hidden = key !== view;
    }
    for (const tab of viewTabs) {
        tab.setAttribute("aria-selected", String(tab.dataset.view === view));
    }
    if (view === "spin") {
        viewer3d.start();
    } else {
        viewer3d.stop();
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

for (const tab of viewTabs) {
    tab.addEventListener("click", () => setView(tab.dataset.view));
}

enterSpinHint.addEventListener("click", () => setView("spin"));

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

previewRstBtn.addEventListener("mouseleave", () => syncResetVisual());

// LED Mode Inspector buttons (work live in Hero, Front, AND real-time WebGL2 360°!)
for (const btn of ledModeButtons) {
    btn.addEventListener("click", () => {
        userLedMode = btn.dataset.ledMode;
        if (!busy) hardwareLedOverride = null;
        if (currentView === "back") setView("hero");
        applyLedVisual();
    });
}

for (const btn of ledRhythmButtons) {
    btn.addEventListener("click", () => {
        userLedRhythm = btn.dataset.ledRhythm;
        if (!busy) hardwareLedOverride = null;
        if (currentView === "back") setView("hero");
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

// Subtle 3D tilt parallax on Hero + seamless drag into real-time WebGL2 3D mode
let heroDrag = null;
heroRig.addEventListener("pointerdown", (event) => {
    if (event.button !== 0 && event.pointerType === "mouse") return;
    heroDrag = {x: event.clientX, y: event.clientY, pointerId: event.pointerId};
    viewer3d.load();
});

heroRig.addEventListener("pointermove", (event) => {
    if (heroDrag && event.pointerId === heroDrag.pointerId) {
        if (Math.hypot(event.clientX - heroDrag.x, event.clientY - heroDrag.y) > 16) {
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

// Stepless 3D Orbit pointer, wheel zoom & keyboard interaction
let orbitDrag = null;
function startOrbitDrag(clientX, clientY, pointerId) {
    orbitDrag = {lastX: clientX, lastY: clientY, pointerId};
    viewer3d.setDragging(true);
    try {
        turntableStage.setPointerCapture(pointerId);
    } catch {
        // Optional when transitioning from Hero drag.
    }
}

turntableStage.addEventListener("pointerdown", (event) => {
    if (event.target.closest("button")) return;
    if (event.button !== 0 && event.pointerType === "mouse") return;
    startOrbitDrag(event.clientX, event.clientY, event.pointerId);
});

turntableStage.addEventListener("pointermove", (event) => {
    if (!orbitDrag || event.pointerId !== orbitDrag.pointerId) return;
    const dx = event.clientX - orbitDrag.lastX;
    const dy = event.clientY - orbitDrag.lastY;
    orbitDrag.lastX = event.clientX;
    orbitDrag.lastY = event.clientY;
    // Stepless continuous rotation: dragging right turns board right, dragging down tilts top toward viewer.
    viewer3d.rotateBy(-dx * 0.55, dy * 0.45);
});

function endOrbitDrag(event) {
    if (!orbitDrag || event.pointerId !== orbitDrag.pointerId) return;
    orbitDrag = null;
    viewer3d.setDragging(false);
}

turntableStage.addEventListener("pointerup", endOrbitDrag);
turntableStage.addEventListener("pointercancel", endOrbitDrag);

turntableStage.addEventListener("wheel", (event) => {
    event.preventDefault();
    viewer3d.zoomBy(event.deltaY * 0.06);
}, {passive: false});

turntableStage.addEventListener("keydown", (event) => {
    if (event.key === "ArrowRight") {
        event.preventDefault();
        viewer3d.rotateBy(-6, 0);
    } else if (event.key === "ArrowLeft") {
        event.preventDefault();
        viewer3d.rotateBy(6, 0);
    } else if (event.key === "ArrowUp") {
        event.preventDefault();
        viewer3d.rotateBy(0, -6);
    } else if (event.key === "ArrowDown") {
        event.preventDefault();
        viewer3d.rotateBy(0, 6);
    } else if (event.key === "Home") {
        event.preventDefault();
        viewer3d.reset();
    }
});

resetOrbitBtn.addEventListener("click", () => viewer3d.reset());

/* ==========================================================================
   PIPELINE, STATUS, AND PROGRESS UI
   ========================================================================== */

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

function setBaudBadge(rate, fallback = false) {
    if (!rate) {
        baudPill.hidden = true;
        delete baudPill.dataset.fallback;
        return;
    }
    baudPill.textContent = fallback ? `${formatBaud(rate)} · 复位回退` : formatBaud(rate);
    if (fallback) {
        baudPill.dataset.fallback = "true";
    } else {
        delete baudPill.dataset.fallback;
    }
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

function getReleaseVariants(firmware) {
    if (!firmware || typeof firmware.tag !== "string") return null;
    const variants = {};
    if (/^[a-f\d]{64}$/.test(firmware.variants?.upgrade?.sha256)) {
        variants.upgrade = {
            file: FIRMWARE_NAME,
            size: firmware.variants.upgrade.size,
            sha256: firmware.variants.upgrade.sha256,
        };
    } else if (/^[a-f\d]{64}$/.test(firmware.sha256)) {
        variants.upgrade = {
            file: FIRMWARE_NAME,
            size: firmware.size,
            sha256: firmware.sha256,
        };
    }
    if (/^[a-f\d]{64}$/.test(firmware.variants?.full?.sha256)) {
        variants.full = {
            file: FIRMWARE_FULL_NAME,
            size: firmware.variants.full.size,
            sha256: firmware.variants.full.sha256,
        };
    }
    return Object.keys(variants).length ? variants : null;
}

function updateReleaseDescription() {
    if (!release) return;
    const variant = release.variants?.[selectedVariant];
    const parts = [release.tag];
    if (release.variants?.full) {
        parts.push(selectedVariant === "full" ? "完整固件（新板/出厂固件）" : "仅升级应用（保留配置）");
    }
    if (typeof variant?.size === "number" && variant.size > 0) parts.push(formatBytes(variant.size));
    parts.push("SHA-256 校验");
    releaseDescription.textContent = parts.join(" · ");
}

function setReleaseVariant(variant) {
    if (!release?.variants?.[variant]) return;
    selectedVariant = variant;
    variantFullBtn.setAttribute("aria-checked", String(variant === "full"));
    variantUpgradeBtn.setAttribute("aria-checked", String(variant === "upgrade"));
    if (selection?.source === "release" && selection.variant !== variant) {
        selection = undefined;
        manifest.hidden = true;
        progressGroup.hidden = true;
        setBaudBadge(0);
        setPipelineState("idle");
        showStatus("idle");
    }
    updateReleaseDescription();
    updateButtons();
}

function updateButtons() {
    const activeVariant = release?.variants?.[selectedVariant];
    const releaseLoaded = selection?.source === "release" && selection.variant === selectedVariant;
    const hasBothVariants = Boolean(release?.variants?.full && release?.variants?.upgrade);
    releaseButton.disabled = busy || !activeVariant;
    variantFullBtn.disabled = busy || !release?.variants?.full;
    variantUpgradeBtn.disabled = busy || !release?.variants?.upgrade;
    localButton.disabled = busy;
    localPortSelect.disabled = busy;
    flashButton.disabled = busy || !selection || !(localSerial ? localPortSelect.value : browserSerial);
    releaseButton.setAttribute("aria-pressed", String(releaseLoaded));
    localButton.setAttribute("aria-pressed", String(selection?.source === "local"));
    if (release && activeVariant) {
        if (hasBothVariants) {
            const label = selectedVariant === "full" ? "完整版" : "升级版";
            releaseButtonLabel.textContent = releaseLoaded
                ? `已载入${label} ${release.tag}`
                : `下载${label} ${release.tag}`;
        } else {
            releaseButtonLabel.textContent = releaseLoaded
                ? `已载入 ${release.tag}`
                : `下载并载入 ${release.tag}`;
        }
    } else {
        releaseButtonLabel.textContent = "暂无可下载发行版";
    }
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
        if (!userPickedFwMode && !release) setFwMode("local");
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
        let repoUrl = "";
        if (typeof repository === "string" && /^[\w.-]+\/[\w.-]+$/.test(repository)) {
            repoUrl = `https://github.com/${repository}`;
            const repoLink = document.getElementById("repository-link");
            const releasesLink = document.getElementById("releases-link");
            repoLink.href = repoUrl;
            releasesLink.href = `${repoUrl}/releases`;
            repoLink.hidden = false;
            releasesLink.hidden = false;
        }
        const variants = getReleaseVariants(firmware);
        if (variants) {
            release = {...firmware, variants};
            releaseCard.dataset.available = "true";
            releaseModeBadge.textContent = release.tag;
            releaseModeBadge.dataset.state = "ready";
            releaseTitle.textContent = (typeof release.name === "string" && release.name.trim())
                ? release.name.trim()
                : `Near-DAP ${release.tag}`;
            const hasBothVariants = Boolean(variants.full && variants.upgrade);
            releaseVariantSwitch.hidden = !hasBothVariants;
            setReleaseVariant(variants.full ? "full" : "upgrade");
            const dateStr = formatDate(release.publishedAt);
            changelogDate.textContent = dateStr ? `发布于 ${dateStr}` : release.tag;
            const detailUrl = typeof release.url === "string" && release.url.startsWith("https://github.com/")
                ? release.url
                : (repoUrl ? `${repoUrl}/releases/tag/${encodeURIComponent(release.tag)}` : "");
            if (detailUrl) {
                releaseDetailLink.href = detailUrl;
                releaseDetailLink.hidden = false;
            }
            switchLocalBtn.hidden = true;
            renderChangelog(release.notes);
            if (!userPickedFwMode) setFwMode("release");
        } else {
            renderChangelog("");
        }
    } catch {
        renderChangelog("");
    }
    updateButtons();
}

/* ==========================================================================
   FIRMWARE SELECTION & DRAG-AND-DROP
   ========================================================================== */

async function chooseFirmware(source, name, readBytes, variant = "") {
    if (busy) return;
    busy = true;
    selection = undefined;
    manifest.hidden = true;
    progressGroup.hidden = true;
    setBaudBadge(0);
    setPipelineState("idle");
    setProgress(0, "烧录进度");
    showStatus("active", source === "release" ? "正在下载并校验发行版" : "正在读取并校验固件");
    updateButtons();
    try {
        const buffer = await readBytes();
        const firmware = parseFirmware(buffer);
        selection = {firmware, source, variant};
        selectedName.textContent = name;
        const kindTag = firmware.kind === "full" ? "完整固件" : "应用升级";
        manifestBadge.textContent = source === "release" ? `SHA-256 · ${kindTag} ✓` : `${kindTag} · CRC-16 ✓`;
        manifestLoader.textContent = formatBytes(firmware.loader.bytes.length);
        if (firmware.kind === "full") {
            const flashBytes = firmware.images.reduce((sum, img) => sum + img.bytes.length, 0);
            manifestAppLabel.textContent = "Flash 分区";
            manifestApp.textContent = `${firmware.images.length} 个 · ${formatBytes(flashBytes)}`;
            manifestAddrLabel.textContent = "写入范围";
            manifestAddr.textContent = "引导 + App + NV";
        } else {
            manifestAppLabel.textContent = "App 镜像";
            manifestApp.textContent = formatBytes(firmware.app.bytes.length);
            manifestAddrLabel.textContent = "目标地址";
            manifestAddr.textContent = `0x${firmware.app.address.toString(16).toUpperCase()}`;
        }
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
    setFwMode("local", {byUser: true});
    chooseFirmware("local", file.name, async () => {
        if (file.size > MAX_PACKAGE_SIZE) throw new Error("文件大小超出 WS63 固件包限制。");
        return file.arrayBuffer();
    });
}

variantFullBtn.addEventListener("click", () => {
    if (!busy) setReleaseVariant("full");
});
variantUpgradeBtn.addEventListener("click", () => {
    if (!busy) setReleaseVariant("upgrade");
});

releaseButton.addEventListener("click", () => {
    const variantKey = selectedVariant;
    const variant = release?.variants?.[variantKey];
    if (!release || !variant) return;
    chooseFirmware("release", `${variant.file} (${release.tag})`, async () => {
        const response = await fetch(`./firmware/${variant.file}?sha256=${variant.sha256}`, {
            cache: "no-store",
            signal: AbortSignal.timeout(20_000),
        });
        if (!response.ok) throw new Error("发行版下载失败。请稍后重试，或切换本地烧录。");
        const buffer = await response.arrayBuffer();
        if (buffer.byteLength > MAX_PACKAGE_SIZE) throw new Error("发行版固件大小超出 WS63 固件包限制。");
        const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", buffer));
        const hex = Array.from(digest, (byte) => byte.toString(16).padStart(2, "0")).join("");
        if (hex !== variant.sha256) throw new Error("发行版 SHA-256 校验失败，请稍后重试。");
        return buffer;
    }, variantKey);
});

localButton.addEventListener("click", () => localFile.click());
localFile.addEventListener("change", () => {
    const [file] = localFile.files;
    localFile.value = "";
    handleLocalFile(file);
});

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
    let fellBackAfterReset = false;

    const showResetPrompt = () => {
        setPipelineState("reset", "reset");
        setLedOverride({mode: "wifi", rhythm: "wait", caption: "等待复位进入下载模式 · 请按板载 RST"});
        showStatus("reset", "请按一下板载 RST", "RST 位于 USB-C 接口左侧（已在左侧板图高光标出）。请保持此页在前台。");
    };

    try {
        port = localSerial
            ? new LocalSerialPort(localPortSelect.value, localSerial.key)
            : await navigator.serial.requestPort();
        showStatus("active", "正在打开串口", "初始化 115.2 kbps 串口并探测板端状态。");
        setBaudBadge(115200);
        setLedOverride({mode: "sle", rhythm: "wait", caption: "串口已打开 · 正在与 WS63 握手"});

        const {needsReset, baudRate, reopenReset} = await flashFirmware(port, selection.firmware, {
            signal: controller.signal,
            onProgress(stage, fraction, rate, detailStage = stage, partInfo) {
                if (detailStage === "prepare-after-reset") fellBackAfterReset = true;
                if (rate) {
                    setBaudBadge(rate, fellBackAfterReset);
                    stageReadout.textContent = `${formatBaud(rate)} · 烧录中`;
                }
                const multiPart = Boolean(partInfo && partInfo.total > 1);
                const partPrefix = multiPart ? `[${partInfo.index}/${partInfo.total}] ${partInfo.label}` : "";
                const stageKey = multiPart ? `${detailStage}:${partInfo.index}` : detailStage;
                if (currentStage !== stageKey) {
                    currentStage = stageKey;
                    clearTimeout(resetTimer);
                    cancelWait = waitingStages.has(detailStage) ? controller : undefined;
                    cancelButton.hidden = !cancelWait;
                    if (detailStage === "reset") {
                        showResetPrompt();
                    } else {
                        let copy;
                        if (multiPart && stage === "prepare") {
                            copy = detailStage === "prepare-after-reset"
                                ? [
                                    `已自动回退 115.2 kbps · 准备${partPrefix}`,
                                    "Windows 浏览器重开串口触发了 CH330N 复位。如需 2 Mbps 极速烧录，请使用本机串口桥 serve_web_flasher.py。",
                                ]
                                : [
                                    `正在擦除分区 · ${partPrefix}`,
                                    `准备写入 0x${partInfo.address.toString(16).toUpperCase()}，请勿断开 USB。`,
                                ];
                        } else if (stage === "app" && fellBackAfterReset) {
                            copy = [
                                multiPart ? `正在以 115.2 kbps 写入 · ${partPrefix}` : "正在以 115.2 kbps 写入固件",
                                "Windows 浏览器切速重开串口会触发 CH330N RTS 复位，已自动回退基础速率稳定写入；运行 serve_web_flasher.py 可跑满 2 Mbps。",
                            ];
                        } else if (multiPart && stage === "app") {
                            copy = [`正在写入分区 · ${partPrefix}`, "高速 YMODEM 传输中，请保持 USB 连接。"];
                        } else if (multiPart && stage === "verify") {
                            copy = [`正在校验并提交 · ${partPrefix}`, "等待 WS63 确认分区 Flash CRC。"];
                        } else {
                            copy = flashStatuses[detailStage] ?? flashStatuses[stage] ?? flashStatuses.loader;
                        }
                        setPipelineState(detailStage, "active");
                        showStatus("active", ...copy);
                        if (detailStage === "auto-reset") {
                            setLedOverride({mode: "sle", rhythm: "wait", caption: "正在发送 AT+RST 自动进入下载模式"});
                            resetTimer = setTimeout(showResetPrompt, manualResetHintDelay);
                        } else {
                            const rateText = rate ? ` · ${formatBaud(rate)}` : "";
                            setLedOverride({mode: "uart", rhythm: "solid", caption: `固件写入中${rateText}`});
                        }
                    }
                    progressGroup.hidden = stage === "reset" || stage === "auto-reset";
                }
                const label = stage === "loader"
                    ? "加载 LoaderBoot"
                    : stage === "prepare" && multiPart
                        ? `擦除 ${partPrefix}`
                        : stage === "app"
                            ? `${multiPart ? `写入 ${partPrefix}` : "写入应用固件"}${rate ? ` · ${formatBaud(rate)}` : ""}`
                            : stage === "verify"
                                ? (multiPart ? `校验 ${partPrefix}` : "校验 Flash 写入")
                                : "烧录进度";
                setProgress(Math.floor(fraction * 100), label);
            },
        });

        setProgress(100, `烧录完成${baudRate ? ` · ${formatBaud(baudRate)}` : ""}`);
        if (baudRate) setBaudBadge(baudRate, reopenReset);
        if (needsReset) {
            setPipelineState("verify", "reset");
            setLedOverride({mode: "wifi", rhythm: "wait", caption: "烧录完成 · 请按一下 RST 启动新固件"});
            showStatus("reset", "烧录完成，请按一下 RST", "按下 USB-C 接口左侧的 RST 按键即可启动 Near-DAP。");
        } else {
            setPipelineState("done");
            setLedOverride({mode: "ready", rhythm: "solid", caption: "烧录完成 · Near-DAP 已就绪"});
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
updateButtons();
setupSerial();
readReleaseInfo();
