
"use strict";

const SCREEN_W = 160;
const SCREEN_H = 144;
const SAMPLE_RATE = 44100;
const FRAME_RATE = 16777216 / 280896;
const FRAME_TIME = 1000 / FRAME_RATE;
const AUDIO_CHUNK = 1024;

const KEY = {
    KeyX:       0x10,  // A
    KeyS:       0x10,  // A (Windows frontend alias)
    KeyZ:       0x20,  // B
    KeyA:       0x20,  // B (Windows frontend alias)
    Enter:      0x80,  // Start
    Backspace:  0x40,  // Select
    ShiftRight: 0x40,
    ArrowRight: 0x01,
    ArrowLeft:  0x02,
    ArrowUp:    0x04,
    ArrowDown:  0x08
};

const $ = id => document.getElementById(id);

const canvas = $("screen");
const gl = canvas.getContext("webgl2", {
    alpha: false,
    antialias: false,
    depth: false,
    stencil: false,
    preserveDrawingBuffer: false,
    powerPreference: "high-performance"
});

if (!gl) {
    alert("WebGL2 is required to run this emulator.");
    throw new Error("WebGL2 unavailable");
}

let loaded = false;
let paused = false;
let muted = false;
let turbo = false;
let scale = 3;
let keys = 0;
let fpsFrames = 0;
let fpsTime = 0;
let lastTime = 0;
let accumulator = 0;
let audioContext = null;
let audioNode = null;
let audioReady = false;

// ------------------------------------------------------------
// WebGL2
// ------------------------------------------------------------

function compileShader(type, source) {
    const shader = gl.createShader(type);
    gl.shaderSource(shader, source);
    gl.compileShader(shader);

    if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
        throw new Error(gl.getShaderInfoLog(shader));
    }

    return shader;
}

const vertexSource = `#version 300 es
in vec2 position;
in vec2 texcoord;
out vec2 uv;

void main() {
    gl_Position = vec4(position, 0.0, 1.0);
    uv = texcoord;
}`;

const fragmentSource = `#version 300 es
precision highp float;

uniform sampler2D framebuffer;
in vec2 uv;
out vec4 color;

void main() {
    vec4 c = texture(framebuffer, uv);

    color = vec4(c.bgr, 1.0);
}`;

const program = gl.createProgram();
gl.attachShader(program, compileShader(gl.VERTEX_SHADER, vertexSource));
gl.attachShader(program, compileShader(gl.FRAGMENT_SHADER, fragmentSource));
gl.linkProgram(program);

if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
    throw new Error(gl.getProgramInfoLog(program));
}

gl.useProgram(program);

const vertices = new Float32Array([
    -1, -1, 0, 1,
     1, -1, 1, 1,
    -1,  1, 0, 0,
     1,  1, 1, 0
]);

const buffer = gl.createBuffer();
gl.bindBuffer(gl.ARRAY_BUFFER, buffer);
gl.bufferData(gl.ARRAY_BUFFER, vertices, gl.STATIC_DRAW);

const stride = 4 * Float32Array.BYTES_PER_ELEMENT;
const pos = gl.getAttribLocation(program, "position");
const tex = gl.getAttribLocation(program, "texcoord");

gl.enableVertexAttribArray(pos);
gl.vertexAttribPointer(pos, 2, gl.FLOAT, false, stride, 0);
gl.enableVertexAttribArray(tex);
gl.vertexAttribPointer(tex, 2, gl.FLOAT, false, stride, 8);

const texture = gl.createTexture();
gl.bindTexture(gl.TEXTURE_2D, texture);
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
gl.texImage2D(
    gl.TEXTURE_2D, 0, gl.RGBA8,
    SCREEN_W, SCREEN_H, 0,
    gl.RGBA, gl.UNSIGNED_BYTE, null
);

gl.uniform1i(gl.getUniformLocation(program, "framebuffer"), 0);

function renderFrame() {
    if (!loaded) return;

    const ptr = Module._frontend_screen_ptr();
    const pixels = HEAPU8.subarray(
        ptr,
        ptr + SCREEN_W * SCREEN_H * 4
    );

    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);

    gl.texSubImage2D(
        gl.TEXTURE_2D, 0, 0, 0,
        SCREEN_W, SCREEN_H,
        gl.RGBA, gl.UNSIGNED_BYTE, pixels
    );

    gl.viewport(0, 0, canvas.width, canvas.height);
    gl.clearColor(0, 0, 0, 1);
    gl.clear(gl.COLOR_BUFFER_BIT);
    gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
}

// ------------------------------------------------------------
// Scaling
// ------------------------------------------------------------

function resizeScreen() {
    const viewport = $("viewport");
    const cw = viewport.clientWidth;
    const ch = viewport.clientHeight;

    let w, h;

    if (scale === 0) {
        // Stretch to fill the entire viewport.
        w = cw;
        h = ch;
    } else {
        const targetW = SCREEN_W * scale;
        const targetH = SCREEN_H * scale;

        w = targetW;
        h = targetH;

        if (w > cw || h > ch) {
            const fit = Math.min(cw / SCREEN_W, ch / SCREEN_H);

            w = SCREEN_W * fit;
            h = SCREEN_H * fit;
        }
    }

    canvas.style.width = `${w}px`;
    canvas.style.height = `${h}px`;

    // Maintain native GBC framebuffer resolution.
    canvas.width = SCREEN_W;
    canvas.height = SCREEN_H;

    renderFrame();
}

window.addEventListener("resize", resizeScreen);
resizeScreen();

function toggleFullscreen() {
    const app = $("app");

    if (!document.fullscreenElement) {
        app.requestFullscreen().then(() => {
            resizeScreen();
        }).catch(error => {
            console.error("Fullscreen failed:", error);
        });
    } else {
        document.exitFullscreen();
    }
}

document.addEventListener("fullscreenchange", resizeScreen);

// ------------------------------------------------------------
// Input
// ------------------------------------------------------------

function normalizeKeys(k) {
    if ((k & KEY.ArrowLeft) && (k & KEY.ArrowRight))
        k &= ~(KEY.ArrowLeft | KEY.ArrowRight);

    if ((k & KEY.ArrowUp) && (k & KEY.ArrowDown))
        k &= ~(KEY.ArrowUp | KEY.ArrowDown);

    return k;
}

function pollKeyboard() {
    let result = 0;

    for (const [code, bit] of Object.entries(KEY)) {
        if (heldKeys.has(code)) result |= bit;
    }

    return result;
}

const heldKeys = new Set();

window.addEventListener("keydown", e => {
    if (audioContext && audioContext.state !== "running") {
        audioContext.resume();
    }
    
    const code = e.code;

    if (KEY[code] !== undefined) {
        heldKeys.add(code);
        e.preventDefault();
    }

    if (e.repeat) return;

    if (e.ctrlKey && code === "KeyO") {
        e.preventDefault();
        openROM();
    } else if (e.ctrlKey && code === "KeyR") {
        e.preventDefault();
        reset();
    } else if (code === "KeyP") {
        togglePause();
    } else if (code === "KeyM") {
        toggleMute();
    } else if (code === "KeyF") {
        turbo = true;
        Module._frontend_set_turbo(1);
    } else if (code === "Escape") {
        unloadROM();
    }
});

window.addEventListener("keyup", e => {
    heldKeys.delete(e.code);

    if (e.code === "KeyF") {
        turbo = false;
        Module._frontend_set_turbo(0);
    }
});

window.addEventListener("blur", () => {
    heldKeys.clear();
    keys = 0;
    Module._frontend_set_keys(0);

    turbo = false;
    Module._frontend_set_turbo(0);
});

document.addEventListener("visibilitychange", () => {
    if (document.hidden) {
        heldKeys.clear();
        Module._frontend_set_keys(0);
        accumulator = 0;
    } else {
        lastTime = 0;
    }
});

function pollGamepad() {
    const pads = navigator.getGamepads ? navigator.getGamepads() : [];

    for (const pad of pads) {
        if (!pad || !pad.connected) continue;

        const axes = pad.axes || [];
        const buttons = pad.buttons || [];

        // D-pad axes.
        if (axes[0] < -0.5) keys |= KEY.ArrowLeft;
        if (axes[0] > 0.5) keys |= KEY.ArrowRight;
        if (axes[1] < -0.5) keys |= KEY.ArrowUp;
        if (axes[1] > 0.5) keys |= KEY.ArrowDown;

        // Standard gamepad mapping.
        if (buttons[0]?.pressed) keys |= KEY.KeyX;
        if (buttons[1]?.pressed) keys |= KEY.KeyZ;
        if (buttons[4]?.pressed) keys |= KEY.KeyA;
        if (buttons[5]?.pressed) keys |= KEY.KeyS;
        if (buttons[8]?.pressed) keys |= KEY.Backspace;
        if (buttons[9]?.pressed) keys |= KEY.Enter;
        if (buttons[12]?.pressed) keys |= KEY.ArrowUp;
        if (buttons[13]?.pressed) keys |= KEY.ArrowDown;
        if (buttons[14]?.pressed) keys |= KEY.ArrowLeft;
        if (buttons[15]?.pressed) keys |= KEY.ArrowRight;
    }
}

// ------------------------------------------------------------
// AudioWorklet
// ------------------------------------------------------------

async function initAudio() {
    if (audioContext) {
        await audioContext.resume();
        return;
    }

    audioContext = new AudioContext({
        sampleRate: SAMPLE_RATE,
        latencyHint: "interactive"
    });

    await audioContext.audioWorklet.addModule("audio-worklet.js");

    audioNode = new AudioWorkletNode(audioContext, "gbc-audio", {
        numberOfInputs: 0,
        numberOfOutputs: 1,
        outputChannelCount: [2]
    });

    audioNode.port.postMessage({
        type: "mute",
        value: muted
    });

    audioNode.connect(audioContext.destination);
    await audioContext.resume();

    audioReady = true;
    $("audio-status").textContent = "Audio: active";
}

function pumpAudio() {
    if (!loaded || paused || turbo || !audioReady) return;

    const available = Module._frontend_audio_available();
    if (available < AUDIO_CHUNK) return;

    const count = Module._frontend_audio_read(AUDIO_CHUNK);
    if (count <= 0) return;

    const ptr = Module._frontend_audio_ptr();
    const samples = HEAP16.subarray(
        ptr >> 1,
        (ptr >> 1) + count * 2
    );

    // The worklet owns its transferred copy.
    const pcm = new Float32Array(count * 2);

    for (let i = 0; i < pcm.length; i++) {
        pcm[i] = samples[i] / 32768.0;
    }

    audioNode.port.postMessage({
        type: "pcm",
        samples: pcm
    }, [pcm.buffer]);
}

// ------------------------------------------------------------
// ROM loading
// ------------------------------------------------------------

function openROM() {
    $("rom-input").click();
}

async function loadROM(file) {
    if (!file) return;

    const name = file.name.toLowerCase();

    if (!/\.(gb|gbc|bin)$/.test(name)) {
        alert("Please select a GBC ROM.");
        return;
    }

    // TODO
    /*
    if (file.size < 0xC0 || file.size > 0x2000000) {
        alert("That doesn't look like a GBC ROM.");
        return;
    }
    */

    try {
        const data = new Uint8Array(await file.arrayBuffer());

        if (loaded) unloadROM();

        const ptr = Module._malloc(data.length);
        if (!ptr) throw new Error("Out of WASM memory");

        try {
            HEAPU8.set(data, ptr);

            const ok = Module._frontend_load_rom(ptr, data.length);

            if (!ok) throw new Error("Failed to load ROM");
        } finally {
            Module._free(ptr);
        }

        loaded = true;
        paused = false;
        turbo = false;
        accumulator = 0;

        $("drop-hint").style.display = "none";
        $("game-title").textContent =
            Module.UTF8ToString(Module._frontend_title_ptr()) || file.name;

        $("pause-status").textContent = "";
        $("fps").textContent = "0.0 FPS";

        await initAudio();

        renderFrame();
        canvas.focus();
    } catch (error) {
        alert(error.message || "Unable to load ROM.");
        console.error(error);
    }
}

$("rom-input").addEventListener("change", e => {
    loadROM(e.target.files[0]);
    e.target.value = "";
});

const viewport = $("viewport");

viewport.addEventListener("dragover", e => {
    e.preventDefault();
    viewport.style.outline = "2px dashed #888";
});

viewport.addEventListener("dragleave", () => {
    viewport.style.outline = "";
});

viewport.addEventListener("drop", e => {
    e.preventDefault();
    viewport.style.outline = "";

    const file = e.dataTransfer.files[0];
    loadROM(file);
});

// ------------------------------------------------------------
// Emulator commands
// ------------------------------------------------------------

function togglePause() {
    if (!loaded) return;

    paused = !paused;
    Module._frontend_set_paused(paused ? 1 : 0);

    $("pause-status").textContent = paused ? "[paused]" : "";
    accumulator = 0;
}

function reset() {
    if (!loaded) return;

    Module._frontend_reset();
    accumulator = 0;
    renderFrame();
}

function toggleMute() {
    muted = !muted;

    if (audioNode) {
        audioNode.port.postMessage({
            type: "mute",
            value: muted
        });
    }

    $("audio-status").textContent = muted ? "Audio: muted" : "Audio: active";
}

function unloadROM() {
    if (!loaded) return;

    Module._frontend_unload();

    loaded = false;
    paused = false;
    turbo = false;
    keys = 0;
    accumulator = 0;

    $("game-title").textContent = "No ROM loaded";
    $("pause-status").textContent = "";
    $("fps").textContent = "0.0 FPS";
    $("drop-hint").style.display = "";

    if (audioNode) {
        audioNode.port.postMessage({ type: "clear" });
    }

    gl.clearColor(0, 0, 0, 1);
    gl.clear(gl.COLOR_BUFFER_BIT);
}

// ------------------------------------------------------------
// Menu handling
// ------------------------------------------------------------

document.querySelectorAll(".menu").forEach(menu => {
    menu.addEventListener("click", e => {
        e.stopPropagation();

        document.querySelectorAll(".menu").forEach(other => {
            if (other !== menu) other.classList.remove("open");
        });

        menu.classList.toggle("open");
    });
});

document.addEventListener("click", () => {
    document.querySelectorAll(".menu").forEach(menu =>
        menu.classList.remove("open")
    );
});

document.querySelectorAll("[data-action]").forEach(button => {
    button.addEventListener("click", e => {
        e.stopPropagation();

        switch (button.dataset.action) {
            case "open": openROM(); break;
            case "unload": unloadROM(); break;
            case "pause": togglePause(); break;
            case "reset": reset(); break;
            case "mute": toggleMute(); break;
        }

        document.querySelectorAll(".menu").forEach(menu =>
            menu.classList.remove("open")
        );
    });
});

document.querySelectorAll("[data-scale]").forEach(button => {
    button.addEventListener("click", () => {
        scale = Number(button.dataset.scale);
        resizeScreen();

        document.querySelectorAll(".menu").forEach(menu =>
            menu.classList.remove("open")
        );
    });
});

// ------------------------------------------------------------
// Save-file import/export
// ------------------------------------------------------------

async function importSave(file) {
    if (!loaded || !file) return;

    const data = new Uint8Array(await file.arrayBuffer());
    const ptr = Module._malloc(data.length);

    if (!ptr) throw new Error("Out of WASM memory");

    try {
        HEAPU8.set(data, ptr);

        if (!Module._frontend_import_save(ptr, data.length)) {
            throw new Error("Save file has an incompatible size.");
        }
    } finally {
        Module._free(ptr);
    }
}

function exportSave() {
    if (!loaded) return;

    Module._frontend_flush_save();

    const ptr = Module._frontend_save_data_ptr();
    const size = Module._frontend_save_size();

    if (!size) {
        alert("This game does not currently have a supported save type.");
        return;
    }

    const bytes = HEAPU8.slice(ptr, ptr + size);
    const blob = new Blob([bytes], {
        type: "application/octet-stream"
    });

    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");

    a.href = url;
    a.download = "game.sav";
    a.click();

    setTimeout(() => URL.revokeObjectURL(url), 1000);
}

// ------------------------------------------------------------
// Main emulation loop
// ------------------------------------------------------------

function frame(timestamp) {
    requestAnimationFrame(frame);

    if (!lastTime) lastTime = timestamp;

    const elapsed = Math.min(timestamp - lastTime, 100);
    lastTime = timestamp;

    if (!loaded) return;

    if (!paused) {
        if (turbo) {
            for (let i = 0; i < 8; i++) {
                keys = 0;
                pollGamepad();

                Module._frontend_set_keys(
                    normalizeKeys(pollKeyboard() | keys)
                );

                Module._frontend_run_frame();
            }
        } else {
            accumulator += elapsed;

            let count = 0;

            while (accumulator >= FRAME_TIME && count < 4) {
                keys = 0;
                pollGamepad();

                Module._frontend_set_keys(
                    normalizeKeys(pollKeyboard() | keys)
                );

                Module._frontend_run_frame();

                accumulator -= FRAME_TIME;
                count++;
                fpsFrames++;
            }

            // Drop excess backlog rather than running indefinitely late.
            if (count === 4 && accumulator >= FRAME_TIME) {
                accumulator = 0;
            }
        }

        renderFrame();
    }

    pumpAudio();

    if (!fpsTime) fpsTime = timestamp;

    if (timestamp - fpsTime >= 1000) {
        const fps = fpsFrames * 1000 / (timestamp - fpsTime);

        $("fps").textContent = `${fps.toFixed(1)} FPS`;

        fpsFrames = 0;
        fpsTime = timestamp;
    }
}

requestAnimationFrame(frame);

// ------------------------------------------------------------
// Emscripten lifecycle
// ------------------------------------------------------------

Module.onRuntimeInitialized = () => {
    Module._frontend_init();
    console.log("GBC WASM frontend initialized");
};

Module.syncSaves = () => {
    if (typeof FS === "undefined") return;

    FS.syncfs(false, error => {
        if (error) console.error("Save synchronization failed:", error);
    });
};

Module.setStatus = status => {
    if (status) console.log(status);
};
