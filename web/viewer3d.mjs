// SPDX-License-Identifier: GPL-3.0-or-later

const VERT_SRC = `#version 300 es
precision highp float;

layout(location = 0) in vec3 aPosNorm;
layout(location = 1) in vec3 aNormal;

uniform vec3 uMin;
uniform vec3 uSpan;
uniform mat4 uViewProj;

out vec3 vWorldPos;
out vec3 vNormal;

void main() {
    vec3 pos = uMin + aPosNorm * uSpan;
    vWorldPos = pos;
    vNormal = aNormal;
    gl_Position = uViewProj * vec4(pos, 1.0);
}
`;

const FRAG_SRC = `#version 300 es
precision highp float;

in vec3 vWorldPos;
in vec3 vNormal;

uniform vec3 uCamPos;
uniform vec3 uBaseColor;
uniform float uMetal;
uniform float uRough;
uniform int uRole;
uniform vec2 uPcbSize;
uniform vec2 uPcbCenter;
uniform vec3 uLedPos;
uniform vec3 uLedColor;
uniform float uLedLevel;
uniform sampler2D uPcbTop;
uniform sampler2D uPcbBottom;

out vec4 fragColor;

const float PI = 3.14159265;

vec3 srgbToLinear(vec3 c) {
    return pow(max(c, vec3(0.0)), vec3(2.2));
}

// Procedural Cycles-inspired warm porcelain studio softbox environment
vec3 evalStudioEnv(vec3 dir, float rough) {
    vec3 d = normalize(dir);
    // Studio base dome: warm architectural porcelain sky -> soft stone floor
    float hemi = d.y * 0.5 + 0.5;
    vec3 env = mix(vec3(0.58, 0.56, 0.52), vec3(0.96, 0.95, 0.92), smoothstep(0.0, 1.0, hemi));

    // Top-left key softbox
    vec3 keyDir = normalize(vec3(-0.46, 0.52, 0.72));
    float keySpec = pow(max(dot(d, keyDir), 0.0), mix(36.0, 3.0, rough));
    env += vec3(1.15, 1.12, 1.06) * keySpec * mix(1.25, 0.35, rough);

    // Right cool fill softbox
    vec3 fillDir = normalize(vec3(0.75, 0.12, 0.64));
    float fillSpec = pow(max(dot(d, fillDir), 0.0), mix(20.0, 2.5, rough));
    env += vec3(0.62, 0.68, 0.76) * fillSpec * mix(0.85, 0.25, rough);

    // Upper rim light & back studio softbox (illuminates back silkscreen cleanly)
    vec3 backDir = normalize(vec3(-0.35, 0.30, -0.88));
    float backSpec = pow(max(dot(d, backDir), 0.0), mix(24.0, 3.0, rough));
    env += vec3(0.92, 0.91, 0.89) * backSpec * mix(0.95, 0.30, rough);

    vec3 lowFront = normalize(vec3(0.15, -0.78, 0.58));
    float lowSpec = pow(max(dot(d, lowFront), 0.0), mix(16.0, 2.5, rough));
    env += vec3(0.55, 0.53, 0.49) * lowSpec * mix(0.70, 0.20, rough);

    return env;
}

vec3 cookTorrance(vec3 N, vec3 V, vec3 L, vec3 lightCol, vec3 albedo, float metal, float rough) {
    vec3 H = normalize(V + L);
    float NdotL = max(dot(N, L), 0.0);
    if (NdotL <= 0.0) return vec3(0.0);
    float NdotV = max(dot(N, V), 0.001);
    float NdotH = max(dot(N, H), 0.0);
    float VdotH = max(dot(V, H), 0.0);

    float a = max(rough * rough, 0.03);
    float a2 = a * a;
    float denom = NdotH * NdotH * (a2 - 1.0) + 1.0;
    float D = a2 / (PI * denom * denom);

    float k = (rough + 1.0);
    k = (k * k) * 0.125;
    float Gv = NdotV / (NdotV * (1.0 - k) + k);
    float Gl = NdotL / (NdotL * (1.0 - k) + k);
    float G = Gv * Gl;

    vec3 F0 = mix(vec3(0.04), albedo, metal);
    vec3 F = F0 + (1.0 - F0) * pow(1.0 - VdotH, 5.0);

    vec3 spec = (D * G * F) / max(4.0 * NdotV * NdotL, 0.001);
    vec3 kD = (1.0 - F) * (1.0 - metal);
    return (kD * albedo / PI + spec) * lightCol * NdotL;
}

vec3 acesToneMap(vec3 x) {
    const float a = 2.51;
    const float b = 0.03;
    const float c = 2.43;
    const float d = 0.59;
    const float e = 0.14;
    return clamp((x * (a * x + b)) / (x * (c * x + d) + e), 0.0, 1.0);
}

void main() {
    vec3 N = normalize(vNormal);
    if (!gl_FrontFacing) N = -N;
    vec3 V = normalize(uCamPos - vWorldPos);

    vec3 albedo = uBaseColor;
    float metal = uMetal;
    float rough = clamp(uRough, 0.08, 0.96);

    if (uRole == 3) {
        vec2 p = vWorldPos.xy - uPcbCenter;
        vec2 uv = vec2(p.x / uPcbSize.x + 0.5, 0.5 - p.y / uPcbSize.y);
        vec3 tex = texture(uPcbTop, clamp(uv, 0.001, 0.999)).rgb;
        albedo = srgbToLinear(tex) * 0.92;
        // Silkscreen is matte white, solder mask has subtle satin sheen
        float luma = dot(tex, vec3(0.299, 0.587, 0.114));
        rough = mix(0.44, 0.62, smoothstep(0.25, 0.75, luma));
    } else if (uRole == 4) {
        vec2 p = vWorldPos.xy - uPcbCenter;
        vec2 uv = vec2(0.5 - p.x / uPcbSize.x, 0.5 - p.y / uPcbSize.y);
        vec3 tex = texture(uPcbBottom, clamp(uv, 0.001, 0.999)).rgb;
        albedo = srgbToLinear(tex) * 0.92;
        float luma = dot(tex, vec3(0.299, 0.587, 0.114));
        rough = mix(0.44, 0.62, smoothstep(0.25, 0.75, luma));
    }

    // Studio 4-light rig (key, fill, upper rim, rear fill)
    vec3 color = vec3(0.0);
    color += cookTorrance(N, V, normalize(vec3(-0.45, -0.25, 0.85)), vec3(2.35, 2.30, 2.22), albedo, metal, rough);
    color += cookTorrance(N, V, normalize(vec3(0.72, 0.10, 0.68)),   vec3(1.15, 1.20, 1.30), albedo, metal, rough);
    color += cookTorrance(N, V, normalize(vec3(0.18, 0.76, 0.62)),   vec3(1.10, 1.12, 1.16), albedo, metal, rough);
    color += cookTorrance(N, V, normalize(vec3(-0.32, 0.28, -0.90)), vec3(2.05, 2.02, 1.98), albedo, metal, rough);
    color += cookTorrance(N, V, normalize(vec3(0.42, -0.58, -0.69)), vec3(1.25, 1.24, 1.20), albedo, metal, rough);

    // Image-based studio environment reflection + diffuse ambient
    vec3 R = reflect(-V, N);
    vec3 F0 = mix(vec3(0.04), albedo, metal);
    float NdotV = max(dot(N, V), 0.0);
    vec3 F = F0 + (max(vec3(1.0 - rough), F0) - F0) * pow(1.0 - NdotV, 5.0);
    vec3 envSpec = evalStudioEnv(R, rough) * F * mix(1.05, 0.45, rough);
    vec3 envDiff = evalStudioEnv(N, 0.95) * albedo * (1.0 - metal) * 0.34;
    color += envDiff + envSpec;

    // Live WS2812B dynamic point light bounce on surrounding shield, USB-C, and PCB
    if (uLedLevel > 0.005) {
        vec3 toLed = uLedPos - vWorldPos;
        float dist2 = dot(toLed, toLed);
        if (dist2 < 240.0) {
            float dist = sqrt(dist2);
            vec3 L = toLed / max(dist, 0.01);
            float atten = 1.0 / (1.0 + 0.045 * dist2);
            color += cookTorrance(N, V, L, uLedColor * (uLedLevel * 18.0 * atten), albedo, metal, rough);
        }
    }

    // WS2812B LED diffuser lens & ceramic body self-emission
    if (uRole == 1 && uLedLevel > 0.005) {
        float r = length(vWorldPos.xy - uLedPos.xy);
        float core = exp(-r * r * 0.55);
        vec3 emitCol = mix(uLedColor, mix(uLedColor, vec3(1.0), 0.45), core * 0.72);
        color = mix(color, emitCol * (0.95 + core * 1.15), clamp(uLedLevel * 0.92, 0.0, 0.95));
    } else if (uRole == 2 && uLedLevel > 0.005) {
        color += uLedColor * (uLedLevel * 0.42);
    }

    color = acesToneMap(color * 0.92);
    color = pow(color, vec3(1.0 / 2.2));
    fragColor = vec4(color, 1.0);
}
`;

const LED_RGB = {
    ready: [0.06, 0.78, 0.24],
    uart:  [0.04, 0.84, 0.96],
    sle:   [0.06, 0.36, 1.00],
    wifi:  [1.00, 0.44, 0.04],
    error: [1.00, 0.10, 0.08],
    off:   [0.0,  0.0,  0.0],
};

function mat4Perspective(fovRad, aspect, near, far) {
    const f = 1.0 / Math.tan(fovRad * 0.5);
    const nf = 1.0 / (near - far);
    return new Float32Array([
        f / aspect, 0, 0, 0,
        0, f, 0, 0,
        0, 0, (far + near) * nf, -1,
        0, 0, (2 * far * near) * nf, 0,
    ]);
}

function mat4LookAt(eye, target, up) {
    let zx = eye[0] - target[0];
    let zy = eye[1] - target[1];
    let zz = eye[2] - target[2];
    const zl = Math.hypot(zx, zy, zz) || 1;
    zx /= zl; zy /= zl; zz /= zl;

    let xx = up[1] * zz - up[2] * zy;
    let xy = up[2] * zx - up[0] * zz;
    let xz = up[0] * zy - up[1] * zx;
    const xl = Math.hypot(xx, xy, xz) || 1;
    xx /= xl; xy /= xl; xz /= xl;

    const yx = zy * xz - zz * xy;
    const yy = zz * xx - zx * xz;
    const yz = zx * xy - zy * xx;

    return new Float32Array([
        xx, yx, zx, 0,
        xy, yy, zy, 0,
        xz, yz, zz, 0,
        -(xx * eye[0] + xy * eye[1] + xz * eye[2]),
        -(yx * eye[0] + yy * eye[1] + yz * eye[2]),
        -(zx * eye[0] + zy * eye[1] + zz * eye[2]),
        1,
    ]);
}

function mat4Mul(a, b) {
    const out = new Float32Array(16);
    for (let col = 0; col < 4; col++) {
        const b0 = b[col * 4], b1 = b[col * 4 + 1], b2 = b[col * 4 + 2], b3 = b[col * 4 + 3];
        out[col * 4]     = a[0] * b0 + a[4] * b1 + a[8]  * b2 + a[12] * b3;
        out[col * 4 + 1] = a[1] * b0 + a[5] * b1 + a[9]  * b2 + a[13] * b3;
        out[col * 4 + 2] = a[2] * b0 + a[6] * b1 + a[10] * b2 + a[14] * b3;
        out[col * 4 + 3] = a[3] * b0 + a[7] * b1 + a[11] * b2 + a[15] * b3;
    }
    return out;
}

async function gunzipBuffer(response) {
    if (typeof DecompressionStream === "function" && response.body) {
        const decompressed = response.body.pipeThrough(new DecompressionStream("gzip"));
        return new Response(decompressed).arrayBuffer();
    }
    throw new Error("当前浏览器不支持流式解压 3D 模型。");
}

function compileShader(gl, type, src) {
    const shader = gl.createShader(type);
    gl.shaderSource(shader, src);
    gl.compileShader(shader);
    if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
        const log = gl.getShaderInfoLog(shader);
        gl.deleteShader(shader);
        throw new Error(`Shader error: ${log}`);
    }
    return shader;
}

function createProgram(gl, vsSrc, fsSrc) {
    const vs = compileShader(gl, gl.VERTEX_SHADER, vsSrc);
    const fs = compileShader(gl, gl.FRAGMENT_SHADER, fsSrc);
    const prog = gl.createProgram();
    gl.attachShader(prog, vs);
    gl.attachShader(prog, fs);
    gl.linkProgram(prog);
    gl.deleteShader(vs);
    gl.deleteShader(fs);
    if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {
        throw new Error(`Program link error: ${gl.getProgramInfoLog(prog)}`);
    }
    return prog;
}

function loadTexture(gl, url) {
    const tex = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, tex);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([18, 21, 20, 255]));
    const img = new Image();
    img.decoding = "async";
    const ready = new Promise((resolve) => {
        img.onload = () => {
            gl.bindTexture(gl.TEXTURE_2D, tex);
            gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
            gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, img);
            gl.generateMipmap(gl.TEXTURE_2D);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
            const aniso = gl.getExtension("EXT_texture_filter_anisotropic");
            if (aniso) {
                const maxA = gl.getParameter(aniso.MAX_TEXTURE_MAX_ANISOTROPY_EXT);
                gl.texParameterf(gl.TEXTURE_2D, aniso.TEXTURE_MAX_ANISOTROPY_EXT, Math.min(8, maxA));
            }
            resolve(true);
        };
        img.onerror = () => resolve(false);
    });
    img.src = url;
    return {tex, ready};
}

export class Board3DViewer {
    constructor(canvas, {onAngleChange, onStatus} = {}) {
        this.canvas = canvas;
        this.onAngleChange = onAngleChange ?? (() => {});
        this.onStatus = onStatus ?? (() => {});

        this.defaultYaw = 28;
        this.defaultPitch = -24;
        this.defaultDist = 102;

        this.yaw = this.defaultYaw;
        this.pitch = this.defaultPitch;
        this.dist = this.defaultDist;
        this.targetYaw = this.defaultYaw;
        this.targetPitch = this.defaultPitch;
        this.targetDist = this.defaultDist;
        this.velYaw = 0;
        this.velPitch = 0;

        this.ledMode = "ready";
        this.ledRhythm = "solid";
        this.active = false;
        this.dragging = false;
        this.loaded = false;
        this.loading = null;
        this.rafId = 0;
        this.lastTime = 0;
        this.lastReported = "";

        this.gl = null;
        this.batches = [];
        this.manifest = null;
    }

    initGL() {
        if (this.gl) return true;
        const gl = this.canvas.getContext("webgl2", {
            alpha: true,
            antialias: true,
            powerPreference: "high-performance",
            premultipliedAlpha: true,
        });
        if (!gl) {
            this.onStatus("当前浏览器不支持 WebGL2 实时渲染。");
            return false;
        }
        this.gl = gl;
        this.program = createProgram(gl, VERT_SRC, FRAG_SRC);
        this.u = {
            min: gl.getUniformLocation(this.program, "uMin"),
            span: gl.getUniformLocation(this.program, "uSpan"),
            viewProj: gl.getUniformLocation(this.program, "uViewProj"),
            camPos: gl.getUniformLocation(this.program, "uCamPos"),
            baseColor: gl.getUniformLocation(this.program, "uBaseColor"),
            metal: gl.getUniformLocation(this.program, "uMetal"),
            rough: gl.getUniformLocation(this.program, "uRough"),
            role: gl.getUniformLocation(this.program, "uRole"),
            pcbSize: gl.getUniformLocation(this.program, "uPcbSize"),
            pcbCenter: gl.getUniformLocation(this.program, "uPcbCenter"),
            ledPos: gl.getUniformLocation(this.program, "uLedPos"),
            ledColor: gl.getUniformLocation(this.program, "uLedColor"),
            ledLevel: gl.getUniformLocation(this.program, "uLedLevel"),
            pcbTop: gl.getUniformLocation(this.program, "uPcbTop"),
            pcbBottom: gl.getUniformLocation(this.program, "uPcbBottom"),
        };
        gl.enable(gl.DEPTH_TEST);
        gl.depthFunc(gl.LEQUAL);
        gl.clearColor(0, 0, 0, 0);
        return true;
    }

    async load() {
        if (this.loaded) return true;
        if (this.loading) return this.loading;
        if (!this.initGL()) return false;

        this.onStatus("正在加载 3D 模型…");
        this.loading = (async () => {
            try {
                const gl = this.gl;
                const topTex = loadTexture(gl, "./images/pcb-top.webp");
                const botTex = loadTexture(gl, "./images/pcb-bottom.webp");
                this.topTex = topTex.tex;
                this.botTex = botTex.tex;

                const resp = await fetch("./images/e528h-ws63.mesh");
                if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
                const buffer = await gunzipBuffer(resp);
                const view = new DataView(buffer);
                const magic = String.fromCharCode(view.getUint8(0), view.getUint8(1), view.getUint8(2), view.getUint8(3));
                if (magic !== "N3D1") throw new Error("3D 模型格式校验失败。");

                const jsonLen = view.getUint32(4, true);
                const manifestText = new TextDecoder().decode(new Uint8Array(buffer, 8, jsonLen));
                this.manifest = JSON.parse(manifestText);
                this.span = [
                    this.manifest.max[0] - this.manifest.min[0],
                    this.manifest.max[1] - this.manifest.min[1],
                    this.manifest.max[2] - this.manifest.min[2],
                ];

                let offset = 8 + jsonLen;
                for (const b of this.manifest.batches) {
                    const vByteLen = b.verts * 10;
                    const vBytes = new Uint8Array(buffer, offset, vByteLen);
                    offset += vByteLen;

                    const iByteLen = b.tris * (b.u32 ? 12 : 6);
                    const iBytes = new Uint8Array(buffer, offset, iByteLen);
                    offset += iByteLen;

                    const vao = gl.createVertexArray();
                    gl.bindVertexArray(vao);

                    const vbo = gl.createBuffer();
                    gl.bindBuffer(gl.ARRAY_BUFFER, vbo);
                    gl.bufferData(gl.ARRAY_BUFFER, vBytes, gl.STATIC_DRAW);

                    // 3x uint16 normalized [0..1], stride 10 bytes
                    gl.enableVertexAttribArray(0);
                    gl.vertexAttribPointer(0, 3, gl.UNSIGNED_SHORT, true, 10, 0);
                    // 3x int8 normalized [-1..1], offset 6, stride 10 bytes
                    gl.enableVertexAttribArray(1);
                    gl.vertexAttribPointer(1, 3, gl.BYTE, true, 10, 6);

                    const ibo = gl.createBuffer();
                    gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibo);
                    gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, iBytes, gl.STATIC_DRAW);

                    gl.bindVertexArray(null);
                    this.batches.push({
                        vao,
                        count: b.tris * 3,
                        indexType: b.u32 ? gl.UNSIGNED_INT : gl.UNSIGNED_SHORT,
                        color: b.color,
                        metal: b.metal,
                        rough: b.rough,
                        role: b.role,
                    });
                }

                await Promise.all([topTex.ready, botTex.ready]);
                this.loaded = true;
                this.onStatus("");
                this.reportAngles(true);
                return true;
            } catch (err) {
                this.onStatus(`3D 模型加载失败：${err.message}`);
                return false;
            }
        })();
        return this.loading;
    }

    setLed(mode, rhythm) {
        this.ledMode = mode || "off";
        this.ledRhythm = rhythm || "solid";
    }

    setDragging(isDragging) {
        this.dragging = isDragging;
        if (isDragging) {
            this.velYaw = 0;
            this.velPitch = 0;
        }
    }

    rotateBy(deltaYawDeg, deltaPitchDeg) {
        this.targetYaw += deltaYawDeg;
        this.targetPitch = Math.max(-85, Math.min(85, this.targetPitch + deltaPitchDeg));
        this.velYaw = deltaYawDeg * 0.45;
        this.velPitch = deltaPitchDeg * 0.45;
    }

    zoomBy(delta) {
        this.targetDist = Math.max(66, Math.min(165, this.targetDist + delta));
    }

    reset() {
        this.velYaw = 0;
        this.velPitch = 0;
        // Shortest angular wrap back to defaultYaw so reset never spins wildly
        const curMod = ((this.targetYaw % 360) + 360) % 360;
        let diff = this.defaultYaw - curMod;
        if (diff > 180) diff -= 360;
        if (diff < -180) diff += 360;
        this.targetYaw += diff;
        this.targetPitch = this.defaultPitch;
        this.targetDist = this.defaultDist;
    }

    reportAngles(force = false) {
        const y = ((Math.round(this.yaw) % 360) + 360) % 360;
        const p = Math.round(this.pitch);
        const key = `${y},${p}`;
        if (!force && key === this.lastReported) return;
        this.lastReported = key;
        this.onAngleChange(y, p);
    }

    resizeIfNeeded() {
        const dpr = Math.min(window.devicePixelRatio || 1, 2);
        const rect = this.canvas.getBoundingClientRect();
        const w = Math.max(1, Math.round(rect.width * dpr));
        const h = Math.max(1, Math.round(rect.height * dpr));
        if (this.canvas.width !== w || this.canvas.height !== h) {
            this.canvas.width = w;
            this.canvas.height = h;
        }
        return [w, h];
    }

    computeLedLevel(nowMs) {
        if (this.ledMode === "off") return 0;
        if (this.ledRhythm === "solid") {
            return this.ledMode === "ready" ? 0.56 : 0.92;
        }
        const period = 1500;
        const phase = (nowMs % period) / period;
        const wave = Math.pow(0.5 - 0.5 * Math.cos(phase * Math.PI * 2), 1.6);
        return 0.04 + 0.86 * wave;
    }

    renderFrame = (nowMs) => {
        if (!this.active) return;
        this.rafId = requestAnimationFrame(this.renderFrame);

        const dt = this.lastTime ? Math.min(0.05, (nowMs - this.lastTime) / 1000) : 0.016;
        this.lastTime = nowMs;

        // Smooth stepless inertia & spring damping
        if (!this.dragging) {
            const friction = Math.exp(-7.5 * dt);
            this.velYaw *= friction;
            this.velPitch *= friction;
            if (Math.abs(this.velYaw) > 0.01 || Math.abs(this.velPitch) > 0.01) {
                this.targetYaw += this.velYaw * (dt * 60) * 0.35;
                this.targetPitch = Math.max(-85, Math.min(85, this.targetPitch + this.velPitch * (dt * 60) * 0.35));
            }
        }
        const smooth = 1 - Math.exp(-16 * dt);
        this.yaw += (this.targetYaw - this.yaw) * smooth;
        this.pitch += (this.targetPitch - this.pitch) * smooth;
        this.dist += (this.targetDist - this.dist) * smooth;

        this.reportAngles();
        if (!this.loaded || !this.gl) return;

        const gl = this.gl;
        const [w, h] = this.resizeIfNeeded();
        gl.viewport(0, 0, w, h);
        gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);

        const yawRad = (this.yaw * Math.PI) / 180;
        const pitchRad = (this.pitch * Math.PI) / 180;
        const horiz = Math.cos(pitchRad) * this.dist;
        const camPos = [
            Math.sin(yawRad) * horiz,
            Math.sin(pitchRad) * this.dist,
            Math.cos(yawRad) * horiz,
        ];

        const proj = mat4Perspective((27 * Math.PI) / 180, w / h, 4.0, 500.0);
        const view = mat4LookAt(camPos, [0, 0, 0], [0, 1, 0]);
        const viewProj = mat4Mul(proj, view);

        gl.useProgram(this.program);
        gl.uniform3fv(this.u.min, this.manifest.min);
        gl.uniform3fv(this.u.span, this.span);
        gl.uniformMatrix4fv(this.u.viewProj, false, viewProj);
        gl.uniform3fv(this.u.camPos, camPos);
        gl.uniform2f(this.u.pcbSize, this.manifest.pcb.w, this.manifest.pcb.h);
        gl.uniform2f(this.u.pcbCenter, this.manifest.pcb.cx, this.manifest.pcb.cy);
        gl.uniform3fv(this.u.ledPos, this.manifest.led);
        gl.uniform3fv(this.u.ledColor, LED_RGB[this.ledMode] ?? LED_RGB.off);
        gl.uniform1f(this.u.ledLevel, this.computeLedLevel(nowMs));

        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, this.topTex);
        gl.uniform1i(this.u.pcbTop, 0);

        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, this.botTex);
        gl.uniform1i(this.u.pcbBottom, 1);

        for (const batch of this.batches) {
            gl.uniform3fv(this.u.baseColor, batch.color);
            gl.uniform1f(this.u.metal, batch.metal);
            gl.uniform1f(this.u.rough, batch.rough);
            gl.uniform1i(this.u.role, batch.role);
            gl.bindVertexArray(batch.vao);
            gl.drawElements(gl.TRIANGLES, batch.count, batch.indexType, 0);
        }
        gl.bindVertexArray(null);
    };

    start() {
        if (this.active) return;
        this.active = true;
        this.lastTime = 0;
        this.load();
        this.rafId = requestAnimationFrame(this.renderFrame);
    }

    stop() {
        this.active = false;
        if (this.rafId) {
            cancelAnimationFrame(this.rafId);
            this.rafId = 0;
        }
    }
}
