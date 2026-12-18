(() => {
  "use strict";

  const $ = (id) => document.getElementById(id);
  const canvas = $("canvas");
  const hudBar = $("hud-bar");
  const centerOverlay = $("center-overlay");
  const drawer = $("drawer");
  const authModal = $("auth-modal");

  let authToken = localStorage.getItem("hookshot_auth_token") || "";
  let ws = null;
  let wasmModule = null;
  let wasmRunning = false;
  let inputPtr = 0;
  let audioCtx = null;
  let audioGain = null;
  let audioNode = null;
  let audioMuted = false;
  let pointerLockMode = false;
  let hudHideTimer = null;
  let lastStatus = null;

  window.addEventListener("error", (ev) => {
    const detail = ev.error && ev.error.stack ? ev.error.stack : `${ev.message} (${ev.filename}:${ev.lineno}:${ev.colno})`;
    console.error("[wasm:window:err]", detail);
    if (typeof appendLogLine === "function") appendLogLine(`[wasm:window:err] ${detail}`);
  });
  window.addEventListener("unhandledrejection", (ev) => {
    const reason = ev.reason;
    const detail = reason && reason.stack ? reason.stack : String(reason);
    console.error("[wasm:rejection]", detail);
    if (typeof appendLogLine === "function") appendLogLine(`[wasm:rejection] ${detail}`);
  });

  const touchState = {
    buttons: new Array(17).fill(0),
    axes: [0, 0, 0, 0],
  };

  // W3C KeyboardEvent.code -> Windows VK_* (matches wasm/host/windows.h)
  const CODE_TO_VK = {
    Backspace: 0x08, Tab: 0x09, Enter: 0x0D, NumpadEnter: 0x0D,
    ShiftLeft: 0xA0, ShiftRight: 0xA1, ControlLeft: 0xA2, ControlRight: 0xA3,
    AltLeft: 0xA4, AltRight: 0xA5, Pause: 0x13, CapsLock: 0x14, Escape: 0x1B,
    Space: 0x20, PageUp: 0x21, PageDown: 0x22, End: 0x23, Home: 0x24,
    ArrowLeft: 0x25, ArrowUp: 0x26, ArrowRight: 0x27, ArrowDown: 0x28,
    Insert: 0x2D, Delete: 0x2E,
    Digit0: 0x30, Digit1: 0x31, Digit2: 0x32, Digit3: 0x33, Digit4: 0x34,
    Digit5: 0x35, Digit6: 0x36, Digit7: 0x37, Digit8: 0x38, Digit9: 0x39,
    Semicolon: 0xBA, Equal: 0xBB, Comma: 0xBC, Minus: 0xBD, Period: 0xBE,
    Slash: 0xBF, Backquote: 0xC0, BracketLeft: 0xDB, Backslash: 0xDC,
    BracketRight: 0xDD, Quote: 0xDE,
    Numpad0: 0x60, Numpad1: 0x61, Numpad2: 0x62, Numpad3: 0x63, Numpad4: 0x64,
    Numpad5: 0x65, Numpad6: 0x66, Numpad7: 0x67, Numpad8: 0x68, Numpad9: 0x69,
    NumpadMultiply: 0x6A, NumpadAdd: 0x6B, NumpadSubtract: 0x6D,
    NumpadDecimal: 0x6E, NumpadDivide: 0x6F,
  };
  for (let c = 65; c <= 90; c++) {
    CODE_TO_VK[`Key${String.fromCharCode(c)}`] = c;
  }
  for (let f = 1; f <= 12; f++) {
    CODE_TO_VK[`F${f}`] = 0x6F + f;
  }

  function apiHeaders(extra = {}) {
    const h = { ...extra };
    if (authToken) h["Authorization"] = `Bearer ${authToken}`;
    return h;
  }

  function authUrl(url) {
    if (!authToken) return url;
    const sep = url.includes("?") ? "&" : "?";
    return `${url}${sep}token=${encodeURIComponent(authToken)}`;
  }

  async function apiFetch(url, opts = {}) {
    const res = await fetch(url, {
      credentials: "same-origin",
      ...opts,
      headers: apiHeaders(opts.headers || {}),
    });
    if (res.status === 401) {
      authModal.classList.remove("hidden");
      throw new Error("Unauthorized");
    }
    return res;
  }

  async function ensureAuthSession() {
    if (!authToken) return;
    const res = await apiFetch("/api/auth/login", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ token: authToken }),
    });
    if (!res.ok) {
      authModal.classList.remove("hidden");
      throw new Error("Unauthorized");
    }
  }

  function wsUrl() {
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    const q = authToken ? `?token=${encodeURIComponent(authToken)}` : "";
    return `${proto}//${location.host}/ws${q}`;
  }

  function connectWS() {
    if (ws && (ws.readyState === WebSocket.OPEN || ws.readyState === WebSocket.CONNECTING)) return;
    ws = new WebSocket(wsUrl());
    ws.onopen = () => refreshLogs();
    ws.onmessage = (ev) => {
      let msg;
      try { msg = JSON.parse(ev.data); } catch { return; }
      if (msg.type === "status" && msg.status) updateStatusUI(msg.status);
      else if (msg.type === "build" && msg.build) updateBuildUI(msg.build);
      else if (msg.type === "log" && msg.line) appendLogLine(msg.line);
    };
    ws.onclose = (ev) => {
      ws = null;
      if (ev.code === 1008 || ev.code === 4401) {
        authModal.classList.remove("hidden");
        return;
      }
      setTimeout(connectWS, 2000);
    };
  }

  // ---- Browser Capabilities ----
  async function probeBrowserCaps() {
    const coi = Boolean(window.crossOriginIsolated && typeof SharedArrayBuffer !== "undefined");
    const hasGpu = Boolean(navigator.gpu);
    let gpuAdapterName = "Unavailable";
    if (hasGpu) {
      try {
        const adapter = await navigator.gpu.requestAdapter();
        if (adapter && adapter.info) {
          gpuAdapterName = adapter.info.description || adapter.info.device || adapter.info.vendor || "WebGPU Adapter";
        } else if (adapter) {
          gpuAdapterName = "WebGPU Adapter Ready";
        }
      } catch {
        gpuAdapterName = "Adapter request failed";
      }
    }
    const simd = WebAssembly.validate(new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7b, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x0a, 0x01, 0x08, 0x00, 0x41, 0x00, 0xfd, 0x0f, 0x0b]));
    const mem64 = WebAssembly.validate(new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x05, 0x04, 0x01, 0x04, 0x01, 0x01]));

    const gpuPill = $("pill-webgpu");
    gpuPill.textContent = hasGpu ? `WebGPU: Ready` : "WebGPU: Missing";
    gpuPill.className = `pill ${hasGpu ? "pill-ok" : "pill-bad"}`;

    const coiPill = $("pill-coi");
    coiPill.textContent = coi ? "COOP/COEP: Isolated" : "COOP/COEP: Off";
    coiPill.className = `pill ${coi ? "pill-ok" : "pill-bad"}`;

    renderKV($("browser-caps-list"), [
      ["Cross-Origin Isolated", coi ? "Yes (SharedArrayBuffer OK)" : "No (requires COOP/COEP + HTTPS/localhost)"],
      ["WebGPU", hasGpu ? gpuAdapterName : "Not supported in this browser"],
      ["WASM SIMD", simd ? "Supported" : "Unavailable"],
      ["WASM Memory64", mem64 ? "Supported" : "Unavailable (use wasm32 build)"],
      ["AudioWorklet", typeof AudioWorkletNode !== "undefined" ? "Supported" : "Unavailable"],
    ]);
  }

  // ---- AudioWorklet Setup ----
  async function startAudioWorklet(ringPtr) {
    if (!wasmModule || !ringPtr || typeof AudioWorkletNode === "undefined") return;
    try {
      if (!audioCtx) {
        audioCtx = new AudioContext({ sampleRate: 48000, latencyHint: "interactive" });
        await audioCtx.audioWorklet.addModule("/static/audio-worklet.js");
        audioGain = audioCtx.createGain();
        audioGain.gain.value = audioMuted ? 0 : Number($("vol-slider").value);
        audioGain.connect(audioCtx.destination);
        audioNode = new AudioWorkletNode(audioCtx, "hookshot-audio-processor", {
          numberOfInputs: 0,
          numberOfOutputs: 1,
          outputChannelCount: [2],
        });
        audioNode.connect(audioGain);
      }
      if (audioCtx.state === "suspended") await audioCtx.resume();
      const mem = wasmModule.wasmMemory || (wasmModule.HEAPU8 && { buffer: wasmModule.HEAPU8.buffer });
      if (mem) {
        audioNode.port.postMessage({ type: "init", ringPtr, memory: mem });
      }
    } catch (err) {
      appendLogLine(`[audio] AudioWorklet init failed: ${err}`);
    }
  }

  // ---- Emscripten WASM Module Launcher ----
  async function launchWasm() {
    if (wasmRunning) return;
    if (!lastStatus || !lastStatus.bundle || !lastStatus.bundle.ready) {
      drawer.classList.remove("hidden");
      alert("WASM bundle is not built yet. Open 'Build WASM' in the manager to compile from your dump.");
      return;
    }
    if (!window.crossOriginIsolated) {
      alert("SharedArrayBuffer requires Cross-Origin Isolation (COOP/COEP) over localhost or HTTPS.");
      return;
    }
    if (!navigator.gpu) {
      alert("This browser does not support WebGPU.");
      return;
    }

    wasmRunning = true;
    $("btn-launch-wasm").disabled = true;
    $("btn-overlay-launch").disabled = true;
    $("runtime-progress").textContent = "Loading Emscripten WebAssembly module...";

    try {
      await ensureAuthSession();
      const adapter = await navigator.gpu.requestAdapter();
      if (!adapter) {
        throw new Error("No WebGPU adapter available in this browser");
      }
      const device = await adapter.requestDevice();
      device.addEventListener("uncapturederror", (ev) => {
        appendLogLine(`[wgpu:err] ${ev.error?.message || ev.error || "Uncaptured WebGPU error"}`);
      });
      device.lost.then((info) => {
        appendLogLine(`[wgpu:lost] ${info?.reason || "unknown"}: ${info?.message || ""}`);
      });
      const adapterName = (adapter.info && (adapter.info.description || adapter.info.device || adapter.info.vendor)) || "WebGPU";

      if (typeof window.createHookshotModule !== "function") {
        await loadScript(authUrl("/wasm/hookshot.js"));
      }
      const createModule = window.createHookshotModule;
      if (typeof createModule !== "function") {
        throw new Error("createHookshotModule factory was not exported by /wasm/hookshot.js");
      }

      console.log("[wasm] Launching module", { adapterName, args: [authUrl("/wasm/image.bin"), "--romfs", "/romfs", "--user", "/user"] });
      wasmModule = await createModule({
        canvas,
        authToken,
        preinitializedWebGPUDevice: device,
        webgpuAdapterName: adapterName,
        preRun: [
          (mod) => {
            if (mod.FS && mod.IDBFS) {
              try { mod.FS.mkdir("/user"); } catch {}
              mod.FS.mount(mod.IDBFS, {}, "/user");
              if (typeof mod.addRunDependency === "function" && typeof mod.removeRunDependency === "function") {
                mod.addRunDependency("idbfs-user");
                mod.FS.syncfs(true, () => mod.removeRunDependency("idbfs-user"));
              } else {
                mod.FS.syncfs(true, () => {});
              }
            }
          },
        ],
        arguments: [authUrl("/wasm/image.bin"), "--romfs", "/romfs", "--user", "/user"],
        locateFile: (path) => authUrl(`/wasm/${path}`),
        onAbort: (what) => {
          const stack = new Error("WASM abort").stack || "";
          console.error("[wasm:abort]", what, "\n" + stack);
          appendLogLine(`[wasm:abort] ${what}`);
        },
        print: (txt) => {
          console.log(`[wasm] ${txt}`);
          appendLogLine(`[wasm] ${txt}`);
        },
        printErr: (txt) => {
          console.error(`[wasm:err] ${txt}`);
          appendLogLine(`[wasm:err] ${txt}`);
        },
        onHookshotAudioReady: (ringPtr) => startAudioWorklet(ringPtr),
        onHookshotSaveSync: () => syncSavesToIDBFS(),
      });

      if (typeof wasmModule._hookshot_web_input_ptr === "function") {
        inputPtr = Number(wasmModule._hookshot_web_input_ptr());
      }

      syncCanvasSize();
      centerOverlay.classList.add("hidden");
      $("btn-launch-wasm").textContent = "Running in Browser";
      $("runtime-progress").textContent = "Running";
    } catch (err) {
      wasmRunning = false;
      $("btn-launch-wasm").disabled = false;
      $("btn-overlay-launch").disabled = false;
      const msg = err && err.message ? err.message : String(err);
      $("runtime-progress").textContent = `Launch failed: ${msg}`;
      console.error("[wasm] Launch failed:", msg, err, err && err.stack ? "\n" + err.stack : "");
      appendLogLine(`[wasm] Launch error: ${err && err.stack ? err.stack : msg}`);
    }
  }

  function loadScript(src) {
    return new Promise((resolve, reject) => {
      const s = document.createElement("script");
      s.src = src;
      s.onload = resolve;
      s.onerror = () => reject(new Error(`Failed to load ${src}`));
      document.head.appendChild(s);
    });
  }

  function syncSavesToIDBFS() {
    if (wasmModule && wasmModule.FS && wasmModule.IDBFS) {
      wasmModule.FS.syncfs(false, () => {});
    }
  }

  function syncCanvasSize() {
    const dpr = window.devicePixelRatio || 1;
    const w = Math.max(320, Math.floor(canvas.clientWidth * dpr));
    const h = Math.max(240, Math.floor(canvas.clientHeight * dpr));
    if (canvas.width !== w || canvas.height !== h) {
      canvas.width = w;
      canvas.height = h;
      if (wasmModule && typeof wasmModule._hookshot_web_resize === "function") {
        wasmModule._hookshot_web_resize(w, h);
      }
    }
  }
  window.addEventListener("resize", syncCanvasSize);

  // ---- Direct Shared-Memory Input Injection ----
  function setKeyVK(vk, down) {
    if (!wasmModule || !inputPtr || vk <= 0 || vk >= 256) return;
    wasmModule.HEAPU8[inputPtr + vk] = down ? 1 : 0;
    if (vk === 0xA0 || vk === 0xA1) {
      wasmModule.HEAPU8[inputPtr + 0x10] = (wasmModule.HEAPU8[inputPtr + 0xA0] || wasmModule.HEAPU8[inputPtr + 0xA1]) ? 1 : 0;
    } else if (vk === 0xA2 || vk === 0xA3) {
      wasmModule.HEAPU8[inputPtr + 0x11] = (wasmModule.HEAPU8[inputPtr + 0xA2] || wasmModule.HEAPU8[inputPtr + 0xA3]) ? 1 : 0;
    } else if (vk === 0xA4 || vk === 0xA5) {
      wasmModule.HEAPU8[inputPtr + 0x12] = (wasmModule.HEAPU8[inputPtr + 0xA4] || wasmModule.HEAPU8[inputPtr + 0xA5]) ? 1 : 0;
    }
  }

  function clearAllInputs() {
    if (!wasmModule || !inputPtr) return;
    wasmModule.HEAPU8.fill(0, inputPtr, inputPtr + 256);
    const i32 = inputPtr >> 2;
    wasmModule.HEAP32[i32 + 64] = 0; // mouse_dx
    wasmModule.HEAP32[i32 + 65] = 0; // mouse_dy
    wasmModule.HEAP32[i32 + 70] = 0; // ptr_held
  }

  function isTypingInUI() {
    const el = document.activeElement;
    return el && ["INPUT", "SELECT", "TEXTAREA"].includes(el.tagName);
  }

  function shouldCaptureInput() {
    return wasmRunning && drawer.classList.contains("hidden") && authModal.classList.contains("hidden") && !isTypingInUI();
  }

  window.addEventListener("keydown", (e) => {
    if (!shouldCaptureInput()) return;
    if (["Tab", "Space", "ArrowUp", "ArrowDown", "ArrowLeft", "ArrowRight", "F1", "F11", "F12"].includes(e.code)) {
      e.preventDefault();
    }
    const vk = CODE_TO_VK[e.code];
    if (vk) setKeyVK(vk, true);
  });

  window.addEventListener("keyup", (e) => {
    if (!wasmRunning || isTypingInUI()) return;
    const vk = CODE_TO_VK[e.code];
    if (vk) setKeyVK(vk, false);
  });

  window.addEventListener("blur", clearAllInputs);
  document.addEventListener("visibilitychange", () => { if (document.hidden) clearAllInputs(); });

  canvas.addEventListener("click", () => {
    if (!shouldCaptureInput()) return;
    if (pointerLockMode && document.pointerLockElement !== canvas) {
      canvas.requestPointerLock?.();
    }
  });

  canvas.addEventListener("mousemove", (e) => {
    resetHudIdle();
    if (!shouldCaptureInput() || !wasmModule || !inputPtr) return;
    const i32 = inputPtr >> 2;
    if (document.pointerLockElement === canvas) {
      Atomics.add(wasmModule.HEAP32, i32 + 64, e.movementX || 0);
      Atomics.add(wasmModule.HEAP32, i32 + 65, e.movementY || 0);
      wasmModule.HEAP32[i32 + 66] = 1;
    } else if (!pointerLockMode) {
      const rect = canvas.getBoundingClientRect();
      const px = Math.round(((e.clientX - rect.left) / Math.max(1, rect.width)) * canvas.width);
      const py = Math.round(((e.clientY - rect.top) / Math.max(1, rect.height)) * canvas.height);
      wasmModule.HEAP32[i32 + 66] = 0;
      wasmModule.HEAP32[i32 + 67] = px;
      wasmModule.HEAP32[i32 + 68] = py;
      wasmModule.HEAP32[i32 + 69] = canvas.width;
      wasmModule.HEAP32[i32 + 70] = canvas.height;
      wasmModule.HEAP32[i32 + 73] = 1; // ptr_valid
    }
  });

  function updateMouseButton(button, down) {
    if (!wasmModule || !inputPtr) return;
    const bit = button === 0 ? 1 : button === 2 ? 2 : button === 1 ? 4 : 0;
    if (!bit) return;
    const i32 = inputPtr >> 2;
    if (down) {
      wasmModule.HEAPU32[i32 + 71] |= bit;
      Atomics.or(wasmModule.HEAP32, i32 + 72, bit);
    } else {
      wasmModule.HEAPU32[i32 + 71] &= ~bit;
    }
  }

  canvas.addEventListener("mousedown", (e) => { if (shouldCaptureInput()) updateMouseButton(e.button, true); });
  canvas.addEventListener("mouseup", (e) => { if (wasmRunning) updateMouseButton(e.button, false); });
  canvas.addEventListener("contextmenu", (e) => { if (wasmRunning) e.preventDefault(); });
  canvas.addEventListener("wheel", (e) => {
    if (!shouldCaptureInput() || !wasmModule || !inputPtr) return;
    e.preventDefault();
    const notch = e.deltaY < 0 ? 1 : -1;
    Atomics.add(wasmModule.HEAP32, (inputPtr >> 2) + 74, notch);
  }, { passive: false });

  document.addEventListener("pointerlockchange", () => {
    const locked = document.pointerLockElement === canvas;
    if (wasmModule && inputPtr) {
      wasmModule.HEAP32[(inputPtr >> 2) + 66] = locked ? 1 : 0;
    }
    $("btn-pointer-lock").classList.toggle("active", locked);
    $("btn-pointer-lock").textContent = locked ? "Mouse: Locked (Esc)" : (pointerLockMode ? "Mouse: Camera Lock" : "Mouse: Menu");
  });

  // Gamepad polling -> WebInputState
  function writeGamepadToWasm(buttons, axes) {
    if (!wasmModule || !inputPtr) return;
    const i32 = inputPtr >> 2;
    const bMap = [
      [0, 0x1000], [1, 0x2000], [2, 0x4000], [3, 0x8000],
      [4, 0x0100], [5, 0x0200], [8, 0x0020], [9, 0x0010],
      [10, 0x0040], [11, 0x0080], [12, 0x0001], [13, 0x0002],
      [14, 0x0004], [15, 0x0008],
    ];
    let mask = 0;
    for (const [idx, bit] of bMap) {
      if (buttons[idx]) mask |= bit;
    }
    wasmModule.HEAPU32[i32 + 75] = 1; // pad_connected
    wasmModule.HEAPU32[i32 + 76] = mask;
    wasmModule.HEAP32[i32 + 77] = Math.round(Math.max(0, Math.min(1, buttons[6] || 0)) * 255);
    wasmModule.HEAP32[i32 + 78] = Math.round(Math.max(0, Math.min(1, buttons[7] || 0)) * 255);
    wasmModule.HEAP32[i32 + 79] = Math.round(Math.max(-1, Math.min(1, axes[0] || 0)) * 32767);
    wasmModule.HEAP32[i32 + 80] = Math.round(Math.max(-1, Math.min(1, -(axes[1] || 0))) * 32767);
    wasmModule.HEAP32[i32 + 81] = Math.round(Math.max(-1, Math.min(1, axes[2] || 0)) * 32767);
    wasmModule.HEAP32[i32 + 82] = Math.round(Math.max(-1, Math.min(1, -(axes[3] || 0))) * 32767);
  }

  function pollGamepads() {
    const pads = navigator.getGamepads ? navigator.getGamepads() : [];
    const activePad = Array.from(pads || []).find((p) => p && p.connected);
    const touchOn = !$("touch-overlay").classList.contains("hidden");
    if (activePad) {
      $("pill-pad").textContent = `Pad: ${activePad.id.slice(0, 18)}`;
      $("pill-pad").className = "pill pill-ok";
      const btns = activePad.buttons.map((b, i) => (i === 6 || i === 7 ? b.value : (b.pressed ? 1 : 0)));
      writeGamepadToWasm(btns, activePad.axes || [0, 0, 0, 0]);
    } else if (touchOn) {
      $("pill-pad").textContent = "Pad: Touch";
      $("pill-pad").className = "pill pill-ok";
      writeGamepadToWasm(touchState.buttons, touchState.axes);
    } else {
      $("pill-pad").textContent = "Pad: None";
      $("pill-pad").className = "pill pill-muted";
      if (wasmModule && inputPtr) wasmModule.HEAPU32[(inputPtr >> 2) + 75] = 0;
    }
    requestAnimationFrame(pollGamepads);
  }
  requestAnimationFrame(pollGamepads);

  // Touch gamepad handlers
  document.querySelectorAll("#touch-overlay [data-btn]").forEach((btn) => {
    const idx = Number(btn.getAttribute("data-btn"));
    const setDown = (v) => { touchState.buttons[idx] = v; };
    btn.addEventListener("pointerdown", (e) => { e.preventDefault(); setDown(1); });
    btn.addEventListener("pointerup", () => setDown(0));
    btn.addEventListener("pointercancel", () => setDown(0));
    btn.addEventListener("pointerleave", () => setDown(0));
  });

  const stickZone = $("touch-stick-zone");
  const stickKnob = $("touch-stick-knob");
  let stickPointer = null;
  function updateTouchStick(clientX, clientY) {
    const r = stickZone.getBoundingClientRect();
    const cx = r.left + r.width / 2;
    const cy = r.top + r.height / 2;
    const maxR = r.width * 0.35;
    let dx = clientX - cx;
    let dy = clientY - cy;
    const dist = Math.hypot(dx, dy);
    if (dist > maxR) {
      dx = (dx / dist) * maxR;
      dy = (dy / dist) * maxR;
    }
    stickKnob.style.transform = `translate(${dx}px, ${dy}px)`;
    touchState.axes[0] = dx / maxR;
    touchState.axes[1] = dy / maxR;
  }
  stickZone.addEventListener("pointerdown", (e) => {
    e.preventDefault();
    stickPointer = e.pointerId;
    stickZone.setPointerCapture(e.pointerId);
    updateTouchStick(e.clientX, e.clientY);
  });
  stickZone.addEventListener("pointermove", (e) => { if (e.pointerId === stickPointer) updateTouchStick(e.clientX, e.clientY); });
  function resetTouchStick(e) {
    if (e.pointerId !== stickPointer) return;
    stickPointer = null;
    stickKnob.style.transform = "translate(0px, 0px)";
    touchState.axes[0] = 0;
    touchState.axes[1] = 0;
  }
  stickZone.addEventListener("pointerup", resetTouchStick);
  stickZone.addEventListener("pointercancel", resetTouchStick);

  // ---- Status & UI Updates ----
  function escapeHtml(s) {
    return String(s).replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
  }

  function renderKV(el, pairs) {
    el.innerHTML = pairs.map(([k, v]) => `<dt>${escapeHtml(k)}</dt><dd>${escapeHtml(v ?? "—")}</dd>`).join("");
  }

  function fmtBytes(n) {
    if (n == null) return "Not built";
    if (n < 1024) return `${n} B`;
    if (n < 1048576) return `${(n / 1024).toFixed(1)} KB`;
    return `${(n / 1048576).toFixed(1)} MB`;
  }

  function updateStatusUI(st) {
    lastStatus = st;
    const bundle = st.bundle || {};
    const files = bundle.files || {};
    const pill = $("pill-bundle");
    pill.textContent = bundle.ready ? "WASM: Ready" : "WASM: Not Built";
    pill.className = `pill ${bundle.ready ? "pill-ok" : "pill-muted"}`;

    const meta = bundle.meta || {};
    const sourceLabel = meta.source === "ootw-upload"
      ? `Uploaded (.ootw${meta.bundle_filename ? `: ${meta.bundle_filename}` : ""})`
      : (bundle.ready ? "Server Build" : "—");
    renderKV($("bundle-info-list"), [
      ["Status", bundle.ready ? "Ready to Launch" : "Needs .ootw Upload or Build"],
      ["Source", sourceLabel],
      ["RomFS", bundle.romfs_ready ? "Mounted / Ready" : "Not mounted"],
      ["hookshot.js", fmtBytes(files["hookshot.js"])],
      ["hookshot.wasm", fmtBytes(files["hookshot.wasm"])],
      ["image.bin", fmtBytes(files["image.bin"])],
      ["romfs_index.json", fmtBytes(files["romfs_index.json"])],
      ["Emscripten", st.system ? st.system.emcc : "—"],
      ["Free Disk", st.system ? `${st.system.disk_free_gb} GB` : "—"],
    ]);

    const dump = st.dump;
    renderKV($("dump-info-list"), [
      ["Detected", dump ? `${dump.kind.toUpperCase()}: ${dump.label}` : "None found in /data/dump"],
      ["Path", dump ? dump.path : "/data/dump"],
    ]);

    if (st.build) updateBuildUI(st.build);

    const badges = [
      bundle.ready ? "WASM Bundle Ready" : "Upload .ootw or Build",
      bundle.romfs_ready ? "RomFS Ready" : "RomFS Missing",
      dump ? `Dump: ${dump.label}` : "No Dump Mounted",
      navigator.gpu ? "WebGPU OK" : "No WebGPU",
      window.crossOriginIsolated ? "COOP/COEP OK" : "No COOP/COEP",
    ];
    $("overlay-badges").innerHTML = badges.map((b) => `<span class="pill">${escapeHtml(b)}</span>`).join("");

    const building = st.build && st.build.status === "running";
    $("btn-build-start").disabled = !dump || building;
    $("btn-build-cancel").disabled = !building;
    if ($("btn-ootw-upload") && !ootwUploading) {
      $("btn-ootw-upload").disabled = !selectedOotwFile || building;
    }
    if ($("btn-ootw-import") && !ootwUploading && !ootwImporting) {
      $("btn-ootw-import").disabled = building;
    }
  }

  function updateBuildUI(build) {
    const pct = Math.round((build.progress || 0) * 100);
    $("build-progress-bar").style.width = `${pct}%`;
    let txt = `${build.status.toUpperCase()}`;
    if (build.stage_text) txt += ` — ${build.stage_text}`;
    if (build.status === "running") {
      txt += ` (${pct}%)`;
      if (build.last_file) txt += ` | ${build.last_file}`;
    } else if (build.error) {
      txt += ` — ${build.error}`;
    }
    $("build-status-text").textContent = txt;
  }

  function appendLogLine(line) {
    const pre = $("logs-pre");
    pre.textContent += line + "\n";
    if (pre.textContent.length > 160000) pre.textContent = pre.textContent.slice(-120000);
    pre.scrollTop = pre.scrollHeight;
  }

  async function refreshLogs() {
    try {
      const res = await apiFetch("/api/logs?limit=250");
      const data = await res.json();
      const pre = $("logs-pre");
      pre.textContent = (data.lines || []).join("\n") + (data.lines && data.lines.length ? "\n" : "");
      pre.scrollTop = pre.scrollHeight;
    } catch {}
  }

  // ---- Browser IDBFS Save Manager ----
  async function listBrowserSaves() {
    if (!wasmModule || !wasmModule.FS) {
      $("saves-list-pre").textContent = "Launch the WASM runtime first (or saves are stored in IndexedDB '/user').";
      return;
    }
    const out = [];
    function walk(dir) {
      for (const name of wasmModule.FS.readdir(dir)) {
        if (name === "." || name === "..") continue;
        const p = `${dir}/${name}`;
        const st = wasmModule.FS.stat(p);
        if (wasmModule.FS.isDir(st.mode)) walk(p);
        else out.push({ path: p, size: st.size });
      }
    }
    try { walk("/user"); } catch {}
    $("saves-list-pre").textContent = JSON.stringify(out, null, 2);
  }

  // ---- HUD & Button Wiring ----
  function resetHudIdle() {
    hudBar.classList.remove("hud-idle");
    if (hudHideTimer) clearTimeout(hudHideTimer);
    if (wasmRunning && drawer.classList.contains("hidden")) {
      hudHideTimer = setTimeout(() => hudBar.classList.add("hud-idle"), 3200);
    }
  }
  document.addEventListener("mousemove", resetHudIdle);

  function activateTab(tabName) {
    document.querySelectorAll(".tab").forEach((t) => t.classList.toggle("active", t.dataset.tab === tabName));
    document.querySelectorAll(".tab-panel").forEach((p) => p.classList.toggle("active", p.id === `tab-${tabName}`));
    if (tabName === "logs") refreshLogs();
    if (tabName === "saves") listBrowserSaves();
    if (tabName === "build") refreshLocalOotw();
  }

  $("btn-launch-wasm").onclick = launchWasm;
  $("btn-overlay-launch").onclick = launchWasm;
  $("btn-overlay-upload").onclick = () => {
    drawer.classList.remove("hidden");
    activateTab("build");
  };
  $("btn-overlay-manage").onclick = () => drawer.classList.remove("hidden");
  $("btn-drawer").onclick = () => drawer.classList.toggle("hidden");
  $("btn-drawer-close").onclick = () => drawer.classList.add("hidden");

  $("btn-pointer-lock").onclick = () => {
    pointerLockMode = !pointerLockMode;
    if (!pointerLockMode && document.pointerLockElement === canvas) {
      document.exitPointerLock?.();
    } else if (pointerLockMode && wasmRunning) {
      canvas.requestPointerLock?.();
    }
    $("btn-pointer-lock").textContent = pointerLockMode ? "Mouse: Camera Lock" : "Mouse: Menu";
  };

  $("btn-menu-f1").onclick = () => {
    setKeyVK(0x70, true);
    setTimeout(() => setKeyVK(0x70, false), 60);
  };

  $("btn-mute").onclick = () => {
    audioMuted = !audioMuted;
    $("btn-mute").textContent = audioMuted ? "Muted" : "Audio On";
    if (audioGain) audioGain.gain.value = audioMuted ? 0 : Number($("vol-slider").value);
  };
  $("vol-slider").oninput = (e) => {
    const v = Number(e.target.value);
    if (v > 0 && audioMuted) {
      audioMuted = false;
      $("btn-mute").textContent = "Audio On";
    }
    if (audioGain) audioGain.gain.value = audioMuted ? 0 : v;
  };

  $("btn-touch-pad").onclick = () => $("touch-overlay").classList.toggle("hidden");
  $("btn-fullscreen").onclick = () => {
    if (!document.fullscreenElement) $("stage").requestFullscreen?.().catch(() => {});
    else document.exitFullscreen?.();
  };

  document.querySelectorAll(".tab").forEach((tab) => {
    tab.onclick = () => activateTab(tab.dataset.tab);
  });

  // ---- Precompiled .ootw Zstandard Bundle Chunked Upload & Local Import ----
  const UPLOAD_CHUNK_BYTES = 16 * 1024 * 1024;
  let selectedOotwFile = null;
  let ootwUploading = false;
  let ootwImporting = false;
  let activeUploadId = null;
  let activeChunkXhr = null;
  let uploadCancelled = false;
  const ootwDropzone = $("ootw-dropzone");
  const ootwFileInput = $("ootw-file-input");

  function setOotwFile(file) {
    selectedOotwFile = file || null;
    if (selectedOotwFile) {
      $("ootw-file-meta").textContent = `${selectedOotwFile.name} (${fmtBytes(selectedOotwFile.size)})`;
      $("ootw-status-text").textContent = "Ready for chunked upload and verification";
    } else {
      $("ootw-file-meta").textContent = "No archive selected";
      $("ootw-status-text").textContent = "Waiting for .ootw archive";
    }
    const building = lastStatus && lastStatus.build && lastStatus.build.status === "running";
    $("btn-ootw-upload").disabled = !selectedOotwFile || ootwUploading || ootwImporting || building;
  }

  ootwFileInput.addEventListener("change", (e) => {
    setOotwFile(e.target.files && e.target.files[0]);
  });

  ootwDropzone.addEventListener("dragover", (e) => {
    e.preventDefault();
    ootwDropzone.classList.add("dragover");
  });
  ootwDropzone.addEventListener("dragleave", () => ootwDropzone.classList.remove("dragover"));
  ootwDropzone.addEventListener("drop", (e) => {
    e.preventDefault();
    ootwDropzone.classList.remove("dragover");
    const file = e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files[0];
    if (file) setOotwFile(file);
  });

  function sendUploadChunk(uploadId, offset, blob, onByteProgress) {
    return new Promise((resolve, reject) => {
      const xhr = new XMLHttpRequest();
      activeChunkXhr = xhr;
      xhr.open("PUT", `/api/bundle/upload/${encodeURIComponent(uploadId)}?offset=${offset}`);
      if (authToken) xhr.setRequestHeader("Authorization", `Bearer ${authToken}`);
      xhr.setRequestHeader("Content-Type", "application/octet-stream");
      xhr.setRequestHeader("X-Upload-Offset", String(offset));

      xhr.upload.onprogress = (ev) => {
        if (ev.lengthComputable && onByteProgress) onByteProgress(ev.loaded);
      };
      xhr.onload = () => {
        activeChunkXhr = null;
        if (xhr.status === 401) {
          authModal.classList.remove("hidden");
          const err = new Error("Unauthorized");
          err.fatal = true;
          reject(err);
          return;
        }
        let data = {};
        try { data = JSON.parse(xhr.responseText || "{}"); } catch {}
        if (xhr.status === 409 && typeof data.expected_offset === "number") {
          const err = new Error(data.error || "Chunk offset mismatch");
          err.expectedOffset = data.expected_offset;
          reject(err);
          return;
        }
        if (xhr.status >= 200 && xhr.status < 300 && data.ok) {
          resolve(data);
        } else {
          const err = new Error(data.error || `Chunk upload failed (HTTP ${xhr.status})`);
          if (xhr.status === 400 || xhr.status === 404 || xhr.status === 413) err.fatal = true;
          reject(err);
        }
      };
      xhr.onerror = () => {
        activeChunkXhr = null;
        reject(new Error("Network error uploading chunk"));
      };
      xhr.onabort = () => {
        activeChunkXhr = null;
        const err = new Error("Upload cancelled");
        err.cancelled = true;
        reject(err);
      };
      xhr.send(blob);
    });
  }

  $("btn-ootw-cancel").onclick = async () => {
    if (!ootwUploading) return;
    uploadCancelled = true;
    $("btn-ootw-cancel").disabled = true;
    $("ootw-status-text").textContent = "Cancelling upload...";
    if (activeChunkXhr) activeChunkXhr.abort();
    if (activeUploadId) {
      const idToDelete = activeUploadId;
      activeUploadId = null;
      try { await apiFetch(`/api/bundle/upload/${encodeURIComponent(idToDelete)}`, { method: "DELETE" }); } catch {}
    }
  };

  $("btn-ootw-upload").onclick = async () => {
    if (!selectedOotwFile || ootwUploading || ootwImporting) return;
    ootwUploading = true;
    uploadCancelled = false;
    activeUploadId = null;
    $("btn-ootw-upload").disabled = true;
    $("btn-ootw-import").disabled = true;
    $("btn-ootw-cancel").disabled = false;
    $("ootw-progress-bar").style.width = "0%";
    $("ootw-status-text").textContent = `Initializing chunked upload for ${selectedOotwFile.name}...`;

    try {
      const initRes = await apiFetch("/api/bundle/upload/init", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          filename: selectedOotwFile.name || "bundle.ootw",
          total_size: selectedOotwFile.size,
          chunk_size: UPLOAD_CHUNK_BYTES,
        }),
      });
      const initData = await initRes.json();
      if (!initRes.ok || !initData.ok) {
        throw new Error(initData.error || `Failed to start upload (HTTP ${initRes.status})`);
      }

      activeUploadId = initData.upload_id;
      const chunkSize = initData.chunk_size || UPLOAD_CHUNK_BYTES;
      const totalSize = selectedOotwFile.size;
      const totalChunks = Math.max(1, Math.ceil(totalSize / chunkSize));
      let offset = 0;
      const startedMs = performance.now();

      while (offset < totalSize) {
        if (uploadCancelled) throw new Error("Upload cancelled");
        const end = Math.min(totalSize, offset + chunkSize);
        const blob = selectedOotwFile.slice(offset, end);
        const chunkIdx = Math.floor(offset / chunkSize) + 1;

        let attempts = 0;
        while (true) {
          if (uploadCancelled) throw new Error("Upload cancelled");
          try {
            await sendUploadChunk(activeUploadId, offset, blob, (loadedInChunk) => {
              const totalSent = Math.min(totalSize, offset + loadedInChunk);
              const pct = Math.min(100, Math.round((totalSent / totalSize) * 100));
              const elapsedSec = Math.max(0.25, (performance.now() - startedMs) / 1000);
              const mbps = (totalSent / (1024 * 1024) / elapsedSec).toFixed(1);
              $("ootw-progress-bar").style.width = `${pct}%`;
              $("ootw-status-text").textContent =
                `Uploading chunk ${chunkIdx}/${totalChunks} — ${pct}% (${fmtBytes(totalSent)} / ${fmtBytes(totalSize)}, ${mbps} MB/s)`;
            });
            offset = end;
            break;
          } catch (chunkErr) {
            if (chunkErr.cancelled || uploadCancelled) throw new Error("Upload cancelled");
            if (typeof chunkErr.expectedOffset === "number" && attempts < 3) {
              offset = chunkErr.expectedOffset;
              attempts++;
              break;
            }
            if (chunkErr.fatal || attempts >= 3) throw chunkErr;
            attempts++;
            $("ootw-status-text").textContent =
              `Chunk ${chunkIdx}/${totalChunks} interrupted (${chunkErr.message}); retrying (${attempts}/3)...`;
            await new Promise((r) => setTimeout(r, 800 * attempts));
          }
        }
      }

      $("btn-ootw-cancel").disabled = true;
      $("ootw-progress-bar").style.width = "100%";
      $("ootw-status-text").textContent = "Decompressing .ootw archive and verifying SHA-256 checksums on server...";

      const compRes = await apiFetch(`/api/bundle/upload/${encodeURIComponent(activeUploadId)}/complete`, {
        method: "POST",
      });
      const result = await compRes.json();
      activeUploadId = null;
      if (!compRes.ok || !result.ok) {
        throw new Error(result.error || `Install failed (HTTP ${compRes.status})`);
      }

      const installedCount = result.file_count ?? (result.files ? result.files.length : 0);
      const bundleKind = result.includes_romfs
        ? " (including RomFS)"
        : result.compiled_only
          ? " (compiled code only; existing RomFS/data preserved)"
          : " (existing RomFS preserved)";
      $("ootw-status-text").textContent =
        `Installed ${installedCount} file(s) from .ootw bundle${bundleKind}. Refreshing status...`;
      const res = await apiFetch("/api/status");
      updateStatusUI(await res.json());
      refreshLogs();
    } catch (err) {
      if (activeUploadId) {
        const cleanupId = activeUploadId;
        activeUploadId = null;
        try { await apiFetch(`/api/bundle/upload/${encodeURIComponent(cleanupId)}`, { method: "DELETE" }); } catch {}
      }
      $("ootw-status-text").textContent = uploadCancelled ? "Upload cancelled" : `Upload failed: ${err.message || err}`;
    } finally {
      ootwUploading = false;
      activeChunkXhr = null;
      $("btn-ootw-cancel").disabled = true;
      const building = lastStatus && lastStatus.build && lastStatus.build.status === "running";
      $("btn-ootw-upload").disabled = !selectedOotwFile || ootwImporting || building;
      $("btn-ootw-import").disabled = ootwImporting || building;
    }
  };

  async function refreshLocalOotw() {
    const sel = $("ootw-local-select");
    if (!sel) return;
    try {
      const res = await apiFetch("/api/bundle/local");
      const data = await res.json();
      const files = data.files || [];
      sel.innerHTML = "";
      if (!files.length) {
        const opt = document.createElement("option");
        opt.value = "";
        opt.textContent = `No .ootw found in ${(data.search_dirs || []).join(", ")}`;
        sel.appendChild(opt);
        return;
      }
      const placeholder = document.createElement("option");
      placeholder.value = "";
      placeholder.textContent = `Select detected .ootw (${files.length} found)...`;
      sel.appendChild(placeholder);
      for (const f of files) {
        const opt = document.createElement("option");
        opt.value = f.path;
        opt.textContent = `${f.name} (${fmtBytes(f.size)}) — ${f.path}`;
        sel.appendChild(opt);
      }
    } catch {
      sel.innerHTML = '<option value="">Could not scan server folders</option>';
    }
  }

  $("ootw-local-select").onchange = () => {
    const v = $("ootw-local-select").value;
    if (v) $("ootw-local-path").value = v;
  };
  $("btn-ootw-local-refresh").onclick = refreshLocalOotw;

  $("btn-ootw-import").onclick = async () => {
    if (ootwImporting || ootwUploading) return;
    const rawPath = $("ootw-local-path").value.trim();
    if (!rawPath) {
      $("ootw-import-status").textContent = "Enter a .ootw path on the server or pick a detected bundle.";
      return;
    }
    ootwImporting = true;
    $("btn-ootw-import").disabled = true;
    $("btn-ootw-upload").disabled = true;
    $("ootw-import-status").textContent = `Decompressing and verifying ${rawPath} on server...`;
    try {
      const res = await apiFetch("/api/bundle/import", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ path: rawPath }),
      });
      const result = await res.json();
      if (!res.ok || !result.ok) {
        throw new Error(result.error || `Import failed (HTTP ${res.status})`);
      }
      const installedCount = result.file_count ?? (result.files ? result.files.length : 0);
      const bundleKind = result.includes_romfs
        ? " (including RomFS)"
        : result.compiled_only
          ? " (compiled code only; existing RomFS/data preserved)"
          : " (existing RomFS preserved)";
      $("ootw-import-status").textContent =
        `Imported ${installedCount} file(s)${bundleKind}. Refreshing status...`;
      const stRes = await apiFetch("/api/status");
      updateStatusUI(await stRes.json());
      refreshLogs();
    } catch (err) {
      $("ootw-import-status").textContent = `Import failed: ${err.message || err}`;
    } finally {
      ootwImporting = false;
      const building = lastStatus && lastStatus.build && lastStatus.build.status === "running";
      $("btn-ootw-import").disabled = building;
      $("btn-ootw-upload").disabled = !selectedOotwFile || ootwUploading || building;
    }
  };

  $("btn-check-dump").onclick = async () => {
    $("dump-check-msg").textContent = "Checking dump...";
    const res = await apiFetch("/api/dump/check", { method: "POST" });
    const data = await res.json();
    $("dump-check-msg").textContent = `${data.ok ? "OK" : "ERROR"}: ${data.message}`;
  };

  $("btn-build-start").onclick = async () => {
    const payload = {
      memory_mode: $("build-memory-mode").value,
      language: $("build-lang").value,
    };
    const jobsRaw = $("build-jobs").value.trim();
    if (jobsRaw) payload.jobs = Number(jobsRaw);
    const res = await apiFetch("/api/build/start", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload),
    });
    const data = await res.json();
    if (!data.started) alert(data.reason || "Could not start WASM build");
  };

  $("btn-build-cancel").onclick = async () => {
    await apiFetch("/api/build/cancel", { method: "POST" });
  };

  $("btn-refresh-logs").onclick = refreshLogs;
  $("btn-saves-refresh").onclick = listBrowserSaves;

  $("btn-saves-export").onclick = () => {
    if (!wasmModule || !wasmModule.FS) {
      $("saves-msg").textContent = "Launch the WASM runtime first to export /user saves.";
      return;
    }
    const files = {};
    function walk(dir) {
      for (const name of wasmModule.FS.readdir(dir)) {
        if (name === "." || name === "..") continue;
        const p = `${dir}/${name}`;
        const st = wasmModule.FS.stat(p);
        if (wasmModule.FS.isDir(st.mode)) walk(p);
        else {
          const bytes = wasmModule.FS.readFile(p);
          let bin = "";
          for (let i = 0; i < bytes.length; i++) bin += String.fromCharCode(bytes[i]);
          files[p] = btoa(bin);
        }
      }
    }
    walk("/user");
    const blob = new Blob([JSON.stringify(files)], { type: "application/json" });
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = "hookshot-wasm-saves.json";
    a.click();
    URL.revokeObjectURL(url);
    $("saves-msg").textContent = `Exported ${Object.keys(files).length} file(s).`;
  };

  $("btn-saves-import").onclick = async () => {
    const file = $("saves-import-input").files[0];
    if (!file || !wasmModule || !wasmModule.FS) {
      $("saves-msg").textContent = "Launch the WASM runtime and choose a .json export file.";
      return;
    }
    const map = JSON.parse(await file.text());
    let count = 0;
    for (const [path, b64] of Object.entries(map)) {
      if (!path.startsWith("/user/")) continue;
      const parts = path.split("/").slice(1, -1);
      let cur = "";
      for (const part of parts) {
        cur += "/" + part;
        try { wasmModule.FS.mkdir(cur); } catch {}
      }
      const bin = atob(b64);
      const u8 = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i);
      wasmModule.FS.writeFile(path, u8);
      count++;
    }
    syncSavesToIDBFS();
    $("saves-msg").textContent = `Imported ${count} file(s) into browser storage.`;
    listBrowserSaves();
  };

  $("btn-auth-submit").onclick = async () => {
    const candidate = $("auth-token-input").value.trim();
    const errEl = $("auth-error");
    if (errEl) errEl.textContent = "Verifying token...";
    try {
      const res = await fetch("/api/auth/login", {
        method: "POST",
        credentials: "same-origin",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ token: candidate }),
      });
      if (!res.ok) {
        if (errEl) errEl.textContent = "Invalid token (401 Unauthorized).";
        return;
      }
      authToken = candidate;
      localStorage.setItem("hookshot_auth_token", authToken);
      if (errEl) errEl.textContent = "";
      authModal.classList.add("hidden");
      init();
    } catch {
      if (errEl) errEl.textContent = "Network error while verifying token.";
    }
  };

  async function init() {
    probeBrowserCaps();
    try {
      const res = await apiFetch("/api/status");
      const st = await res.json();
      updateStatusUI(st);
      connectWS();
      refreshLocalOotw();
    } catch {}
  }

  init();
})();
