(() => {
  "use strict";

  const $ = (id) => document.getElementById(id);
  const video = $("stream-video");
  const hudBar = $("hud-bar");
  const centerOverlay = $("center-overlay");
  const drawer = $("drawer");
  const authModal = $("auth-modal");

  let authToken = localStorage.getItem("hookshot_auth_token") || "";
  let ws = null;
  let pc = null;
  let dc = null;
  let statsTimer = null;
  let hudHideTimer = null;
  let pointerLockMode = false;
  let streaming = false;
  let lastStatus = null;
  let lastGamepadSig = "";

  const touchState = {
    buttons: new Array(17).fill(0),
    axes: [0, 0, 0, 0],
  };

  function apiHeaders(extra = {}) {
    const h = { ...extra };
    if (authToken) h["Authorization"] = `Bearer ${authToken}`;
    return h;
  }

  async function apiFetch(url, opts = {}) {
    const res = await fetch(url, {
      ...opts,
      headers: apiHeaders(opts.headers || {}),
    });
    if (res.status === 401) {
      authModal.classList.remove("hidden");
      throw new Error("Unauthorized");
    }
    return res;
  }

  function wsUrl() {
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    const q = authToken ? `?token=${encodeURIComponent(authToken)}` : "";
    return `${proto}//${location.host}/ws${q}`;
  }

  function connectWS() {
    if (ws && (ws.readyState === WebSocket.OPEN || ws.readyState === WebSocket.CONNECTING)) return;
    ws = new WebSocket(wsUrl());
    ws.onopen = () => {
      refreshLogs();
    };
    ws.onmessage = async (ev) => {
      let msg;
      try {
        msg = JSON.parse(ev.data);
      } catch {
        return;
      }
      if (msg.type === "status" && msg.status) {
        updateStatusUI(msg.status);
      } else if (msg.type === "build" && msg.build) {
        updateBuildUI(msg.build);
      } else if (msg.type === "log" && msg.line) {
        appendLogLine(msg.line);
      } else if (msg.type === "offer") {
        await handleOffer(msg.sdp);
      } else if (msg.type === "ice" && msg.candidate && pc) {
        try {
          await pc.addIceCandidate(new RTCIceCandidate(msg.candidate));
        } catch {
          // ignore late/duplicate ICE candidate
        }
      } else if (msg.type === "error" && msg.message) {
        appendLogLine(`[webrtc] ERROR: ${msg.message}`);
      }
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

  function sendWS(obj) {
    if (ws && ws.readyState === WebSocket.OPEN) {
      ws.send(JSON.stringify(obj));
    }
  }

  function sendInput(eventObj) {
    const payload = JSON.stringify(eventObj);
    if (dc && dc.readyState === "open") {
      try {
        dc.send(payload);
        return;
      } catch {
        // fall through to WS
      }
    }
    sendWS({ type: "input", event: eventObj });
  }

  async function startStream() {
    if (!ws || ws.readyState !== WebSocket.OPEN) {
      connectWS();
      await new Promise((r) => setTimeout(r, 400));
    }
    stopStream(false);

    pc = new RTCPeerConnection({
      iceServers: [{ urls: "stun:stun.l.google.com:19302" }],
    });

    pc.ontrack = (ev) => {
      if (ev.streams && ev.streams[0]) {
        video.srcObject = ev.streams[0];
        video.play().catch(() => {});
      } else {
        const ms = video.srcObject instanceof MediaStream ? video.srcObject : new MediaStream();
        ms.addTrack(ev.track);
        video.srcObject = ms;
        video.play().catch(() => {});
      }
      centerOverlay.classList.add("hidden");
    };

    pc.ondatachannel = (ev) => {
      dc = ev.channel;
      dc.onclose = () => { dc = null; };
    };

    pc.onicecandidate = (ev) => {
      if (ev.candidate) {
        sendWS({
          type: "ice",
          candidate: {
            candidate: ev.candidate.candidate,
            sdpMLineIndex: ev.candidate.sdpMLineIndex ?? 0,
          },
        });
      }
    };

    pc.onconnectionstatechange = () => {
      if (!pc) return;
      if (pc.connectionState === "connected") {
        streaming = true;
        $("btn-stream").textContent = "Disconnect";
        centerOverlay.classList.add("hidden");
      } else if (["failed", "closed", "disconnected"].includes(pc.connectionState)) {
        if (pc.connectionState === "failed") {
          stopStream(true);
        }
      }
    };

    streaming = true;
    $("btn-stream").textContent = "Connecting...";
    sendWS({ type: "start_stream" });

    statsTimer = setInterval(pollWebRTCStats, 1500);
  }

  async function handleOffer(sdp) {
    if (!pc) return;
    await pc.setRemoteDescription({ type: "offer", sdp });
    const answer = await pc.createAnswer();
    await pc.setLocalDescription(answer);
    sendWS({ type: "answer", sdp: answer.sdp });
  }

  function stopStream(showOverlay = true) {
    if (statsTimer) {
      clearInterval(statsTimer);
      statsTimer = null;
    }
    sendInput({ type: "release_all" });
    if (dc) {
      try { dc.close(); } catch {}
      dc = null;
    }
    if (pc) {
      try { pc.close(); } catch {}
      pc = null;
    }
    video.srcObject = null;
    streaming = false;
    $("btn-stream").textContent = "Connect Stream";
    $("pill-rtt").textContent = "RTT: —";
    sendWS({ type: "stop_stream" });
    if (showOverlay) {
      centerOverlay.classList.remove("hidden");
    }
  }

  async function pollWebRTCStats() {
    if (!pc) return;
    try {
      const stats = await pc.getStats();
      let fps = null;
      let rttMs = null;
      stats.forEach((rep) => {
        if (rep.type === "inbound-rtp" && rep.kind === "video" && rep.framesPerSecond != null) {
          fps = Math.round(rep.framesPerSecond);
        }
        if (rep.type === "candidate-pair" && rep.state === "succeeded" && rep.currentRoundTripTime != null) {
          rttMs = Math.round(rep.currentRoundTripTime * 1000);
        }
      });
      if (fps !== null) $("pill-fps").textContent = `Stream FPS: ${fps}`;
      if (rttMs !== null) $("pill-rtt").textContent = `RTT: ${rttMs} ms`;
    } catch {
      // ignore stats errors
    }
  }

  // ---- UI Rendering ----
  function renderKV(el, pairs) {
    el.innerHTML = pairs
      .map(([k, v]) => `<dt>${escapeHtml(k)}</dt><dd>${escapeHtml(String(v ?? "—"))}</dd>`)
      .join("");
  }

  function escapeHtml(s) {
    return s.replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
  }

  function updateStatusUI(st) {
    lastStatus = st;
    const bridge = st.bridge || {};
    const gamePill = $("pill-game");
    if (st.running) {
      gamePill.textContent = `Game: ${bridge.state || "Running"}${bridge.fps ? ` (${bridge.fps.toFixed(0)} fps)` : ""}`;
      gamePill.className = "pill pill-ok";
    } else if (st.built) {
      gamePill.textContent = "Game: Built (Stopped)";
      gamePill.className = "pill";
    } else {
      gamePill.textContent = "Game: Not Built";
      gamePill.className = "pill pill-muted";
    }

    $("pill-map").textContent = `Map: ${bridge.map || "—"}`;
    if (bridge.fps && !streaming) {
      $("pill-fps").textContent = `Game FPS: ${bridge.fps.toFixed(1)}`;
    }

    const sys = st.system || {};
    const wrtc = st.webrtc || {};
    renderKV($("game-info-list"), [
      ["Built", st.built ? "Yes" : "No"],
      ["Running", st.running ? `Yes (PID ${st.pid})` : "No"],
      ["Bridge State", bridge.state || "—"],
      ["Bridge FPS", bridge.fps != null ? bridge.fps.toFixed(1) : "—"],
      ["Map", bridge.map || "—"],
      ["Link Pos", bridge.game && bridge.game.pos ? bridge.game.pos.map((n) => n.toFixed(2)).join(", ") : "—"],
      ["Rupees / Life", bridge.game ? `${bridge.game.rupees ?? "—"} / ${bridge.game.life ?? "—"}` : "—"],
      ["Renderer", bridge.renderer || "—"],
    ]);

    renderKV($("system-info-list"), [
      ["Vulkan", sys.vulkan_ok ? sys.vulkan_detail : `Unavailable (${sys.vulkan_detail || ""})`],
      ["WebRTC Stream", wrtc.available ? `Ready (${wrtc.encoder})` : `Unavailable (${wrtc.error || ""})`],
      ["X11 Input", wrtc.x11_available === false ? "Unavailable" : "XTest Ready"],
      ["Gamepad Backend", wrtc.gamepad_backend || "—"],
      ["/dev/udmabuf", sys.udmabuf ? "Available" : "Absent (host-pointer fallback)"],
      ["/dev/uinput", sys.uinput ? "Available" : "Control bridge fallback"],
      ["CPU / RAM", `${sys.cpu_count || "?"} cores / ${sys.ram_gb || "?"} GB`],
      ["Free Disk", `${sys.disk_free_gb ?? "?"} GB`],
    ]);

    const dump = st.dump;
    renderKV($("dump-info-list"), [
      ["Detected", dump ? `${dump.kind.toUpperCase()}: ${dump.label}` : "None found in /data/dump"],
      ["Path", dump ? dump.path : "/data/dump"],
    ]);

    if (st.build) updateBuildUI(st.build);

    const badges = [
      st.built ? "Game Built" : "Needs Build",
      st.running ? "Game Running" : "Game Stopped",
      sys.vulkan_ok ? `Vulkan: ${sys.vulkan_devices[0] || "OK"}` : "No Vulkan GPU",
      wrtc.available ? `Encoder: ${wrtc.encoder}` : "Stream Unavailable",
    ];
    $("overlay-badges").innerHTML = badges.map((b) => `<span class="pill">${escapeHtml(b)}</span>`).join("");

    $("btn-game-start").disabled = st.running || !st.built || (st.build && st.build.status === "running");
    $("btn-game-stop").disabled = !st.running;
    $("btn-game-restart").disabled = !st.built || (st.build && st.build.status === "running");
    $("btn-build-start").disabled = st.running || !dump || (st.build && st.build.status === "running");
    $("btn-build-cancel").disabled = !(st.build && st.build.status === "running");
  }

  function updateBuildUI(build) {
    const pct = Math.round((build.progress || 0) * 100);
    $("build-progress-bar").style.width = `${pct}%`;
    let txt = `${build.status.toUpperCase()}`;
    if (build.stage_text) txt += ` — ${build.stage_text}`;
    if (build.status === "running") {
      txt += ` (${pct}%)`;
      if (build.eta_seconds != null) txt += ` | ETA ~${Math.round(build.eta_seconds)}s`;
      if (build.last_file) txt += ` | ${build.last_file}`;
    } else if (build.error) {
      txt += ` — ${build.error}`;
    }
    $("build-status-text").textContent = txt;
  }

  function appendLogLine(line) {
    const pre = $("logs-pre");
    pre.textContent += line + "\n";
    if (pre.textContent.length > 160000) {
      pre.textContent = pre.textContent.slice(-120000);
    }
    pre.scrollTop = pre.scrollHeight;
  }

  async function refreshLogs() {
    try {
      const res = await apiFetch("/api/logs?limit=250");
      const data = await res.json();
      const pre = $("logs-pre");
      pre.textContent = (data.lines || []).join("\n") + (data.lines && data.lines.length ? "\n" : "");
      pre.scrollTop = pre.scrollHeight;
    } catch {
      // ignore
    }
  }

  async function refreshSaves() {
    try {
      const res = await apiFetch("/api/saves");
      const data = await res.json();
      $("saves-list-pre").textContent = JSON.stringify(data.saves || data.files || [], null, 2);
    } catch (e) {
      $("saves-msg").textContent = String(e);
    }
  }

  // ---- Input Handling (Keyboard, Mouse, Pointer Lock, Gamepad, Touch) ----
  function isTypingInUI() {
    const el = document.activeElement;
    return el && ["INPUT", "SELECT", "TEXTAREA"].includes(el.tagName);
  }

  function shouldCaptureInput() {
    return streaming && drawer.classList.contains("hidden") && authModal.classList.contains("hidden") && !isTypingInUI();
  }

  window.addEventListener("keydown", (e) => {
    if (!shouldCaptureInput()) return;
    if (["Tab", "Space", "ArrowUp", "ArrowDown", "ArrowLeft", "ArrowRight", "F1", "F11", "F12"].includes(e.code)) {
      e.preventDefault();
    }
    if (!e.repeat) {
      sendInput({ type: "key", code: e.code, down: true });
    }
  });

  window.addEventListener("keyup", (e) => {
    if (!streaming || isTypingInUI()) return;
    sendInput({ type: "key", code: e.code, down: false });
  });

  window.addEventListener("blur", () => {
    if (streaming) sendInput({ type: "release_all" });
  });

  document.addEventListener("visibilitychange", () => {
    if (document.hidden && streaming) sendInput({ type: "release_all" });
  });

  function normalizedVideoCoords(e) {
    const rect = video.getBoundingClientRect();
    const vw = video.videoWidth || rect.width;
    const vh = video.videoHeight || rect.height;
    const scale = Math.min(rect.width / vw, rect.height / vh);
    const drawnW = vw * scale;
    const drawnH = vh * scale;
    const offX = rect.left + (rect.width - drawnW) / 2;
    const offY = rect.top + (rect.height - drawnH) / 2;
    const nx = Math.max(0, Math.min(1, (e.clientX - offX) / drawnW));
    const ny = Math.max(0, Math.min(1, (e.clientY - offY) / drawnH));
    return [nx, ny];
  }

  video.addEventListener("click", () => {
    if (!shouldCaptureInput()) return;
    if (pointerLockMode && document.pointerLockElement !== video) {
      video.requestPointerLock?.();
    }
  });

  video.addEventListener("mousemove", (e) => {
    resetHudIdle();
    if (!shouldCaptureInput()) return;
    if (document.pointerLockElement === video) {
      sendInput({ type: "mouse_rel", dx: e.movementX || 0, dy: e.movementY || 0 });
    } else if (!pointerLockMode) {
      const [nx, ny] = normalizedVideoCoords(e);
      sendInput({ type: "mouse_abs", x: nx, y: ny });
    }
  });

  video.addEventListener("mousedown", (e) => {
    if (!shouldCaptureInput()) return;
    if (pointerLockMode && document.pointerLockElement !== video) return;
    sendInput({ type: "mouse_btn", button: e.button, down: true });
  });

  video.addEventListener("mouseup", (e) => {
    if (!streaming) return;
    sendInput({ type: "mouse_btn", button: e.button, down: false });
  });

  video.addEventListener("contextmenu", (e) => {
    if (streaming) e.preventDefault();
  });

  video.addEventListener("wheel", (e) => {
    if (!shouldCaptureInput()) return;
    e.preventDefault();
    sendInput({ type: "wheel", dy: e.deltaY });
  }, { passive: false });

  document.addEventListener("pointerlockchange", () => {
    const locked = document.pointerLockElement === video;
    $("btn-pointer-lock").classList.toggle("active", locked);
    $("btn-pointer-lock").textContent = locked ? "Mouse: Locked (Esc)" : (pointerLockMode ? "Mouse: Camera Lock" : "Mouse: Menu");
  });

  // Gamepad polling loop
  function pollGamepads() {
    const pads = navigator.getGamepads ? navigator.getGamepads() : [];
    const activePad = Array.from(pads || []).find((p) => p && p.connected);
    const touchOn = !$("touch-overlay").classList.contains("hidden");

    if (activePad) {
      $("pill-pad").textContent = `Pad: ${activePad.id.slice(0, 18)}`;
      $("pill-pad").className = "pill pill-ok";
      if (streaming) {
        const buttons = activePad.buttons.map((b, i) => (i === 6 || i === 7 ? b.value : (b.pressed ? 1 : 0)));
        const axes = Array.from(activePad.axes || [0, 0, 0, 0]).slice(0, 4).map((a) => Math.round(a * 1000) / 1000);
        const sig = JSON.stringify([buttons, axes]);
        if (sig !== lastGamepadSig) {
          lastGamepadSig = sig;
          sendInput({ type: "gamepad", buttons, axes });
        }
      }
    } else if (touchOn) {
      $("pill-pad").textContent = "Pad: Touch";
      $("pill-pad").className = "pill pill-ok";
      if (streaming) {
        const sig = JSON.stringify([touchState.buttons, touchState.axes]);
        if (sig !== lastGamepadSig) {
          lastGamepadSig = sig;
          sendInput({ type: "gamepad", buttons: touchState.buttons, axes: touchState.axes });
        }
      }
    } else {
      $("pill-pad").textContent = "Pad: None";
      $("pill-pad").className = "pill pill-muted";
    }
    requestAnimationFrame(pollGamepads);
  }
  requestAnimationFrame(pollGamepads);

  // Touch gamepad bindings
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
    touchState.axes[0] = Math.round((dx / maxR) * 1000) / 1000;
    touchState.axes[1] = Math.round((dy / maxR) * 1000) / 1000;
  }
  stickZone.addEventListener("pointerdown", (e) => {
    e.preventDefault();
    stickPointer = e.pointerId;
    stickZone.setPointerCapture(e.pointerId);
    updateTouchStick(e.clientX, e.clientY);
  });
  stickZone.addEventListener("pointermove", (e) => {
    if (e.pointerId === stickPointer) updateTouchStick(e.clientX, e.clientY);
  });
  function resetTouchStick(e) {
    if (e.pointerId !== stickPointer) return;
    stickPointer = null;
    stickKnob.style.transform = "translate(0px, 0px)";
    touchState.axes[0] = 0;
    touchState.axes[1] = 0;
  }
  stickZone.addEventListener("pointerup", resetTouchStick);
  stickZone.addEventListener("pointercancel", resetTouchStick);

  // HUD auto-hide
  function resetHudIdle() {
    hudBar.classList.remove("hud-idle");
    if (hudHideTimer) clearTimeout(hudHideTimer);
    if (streaming && drawer.classList.contains("hidden")) {
      hudHideTimer = setTimeout(() => {
        hudBar.classList.add("hud-idle");
      }, 3200);
    }
  }
  document.addEventListener("mousemove", resetHudIdle);

  // ---- Button Wiring ----
  $("btn-stream").onclick = () => (streaming ? stopStream(true) : startStream());
  $("btn-overlay-connect").onclick = () => startStream();
  $("btn-overlay-manage").onclick = () => drawer.classList.remove("hidden");
  $("btn-drawer").onclick = () => drawer.classList.toggle("hidden");
  $("btn-drawer-close").onclick = () => drawer.classList.add("hidden");

  $("btn-pointer-lock").onclick = () => {
    pointerLockMode = !pointerLockMode;
    if (!pointerLockMode && document.pointerLockElement === video) {
      document.exitPointerLock?.();
    } else if (pointerLockMode && streaming) {
      video.requestPointerLock?.();
    }
    $("btn-pointer-lock").textContent = pointerLockMode ? "Mouse: Camera Lock" : "Mouse: Menu";
  };

  $("btn-menu-f1").onclick = () => {
    sendInput({ type: "key", code: "F1", down: true });
    setTimeout(() => sendInput({ type: "key", code: "F1", down: false }), 60);
  };

  $("btn-mute").onclick = () => {
    video.muted = !video.muted;
    $("btn-mute").textContent = video.muted ? "Muted" : "Audio On";
  };
  $("vol-slider").oninput = (e) => {
    video.volume = Number(e.target.value);
    if (video.volume > 0 && video.muted) {
      video.muted = false;
      $("btn-mute").textContent = "Audio On";
    }
  };

  $("btn-touch-pad").onclick = () => {
    $("touch-overlay").classList.toggle("hidden");
  };

  $("btn-fullscreen").onclick = () => {
    if (!document.fullscreenElement) {
      $("stage").requestFullscreen?.().catch(() => {});
    } else {
      document.exitFullscreen?.();
    }
  };

  // Tabs
  document.querySelectorAll(".tab").forEach((tab) => {
    tab.onclick = () => {
      document.querySelectorAll(".tab").forEach((t) => t.classList.remove("active"));
      document.querySelectorAll(".tab-panel").forEach((p) => p.classList.remove("active"));
      tab.classList.add("active");
      $(`tab-${tab.dataset.tab}`).classList.add("active");
      if (tab.dataset.tab === "logs") refreshLogs();
      if (tab.dataset.tab === "saves") refreshSaves();
    };
  });

  // REST Actions
  $("btn-game-start").onclick = async () => {
    const res = await apiFetch("/api/game/start", { method: "POST" });
    const data = await res.json();
    if (!data.started) alert(data.reason || "Failed to start game");
  };
  $("btn-game-stop").onclick = async () => {
    await apiFetch("/api/game/stop", { method: "POST" });
  };
  $("btn-game-restart").onclick = async () => {
    await apiFetch("/api/game/restart", { method: "POST" });
  };

  $("btn-check-dump").onclick = async () => {
    $("dump-check-msg").textContent = "Checking dump...";
    const res = await apiFetch("/api/dump/check", { method: "POST" });
    const data = await res.json();
    $("dump-check-msg").textContent = `${data.ok ? "OK" : "ERROR"}: ${data.message}`;
  };

  $("btn-build-start").onclick = async () => {
    const lang = $("build-lang").value;
    const jobsRaw = $("build-jobs").value.trim();
    const payload = { language: lang };
    if (jobsRaw) payload.jobs = Number(jobsRaw);
    const res = await apiFetch("/api/build/start", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload),
    });
    const data = await res.json();
    if (!data.started) alert(data.reason || "Could not start build");
  };

  $("btn-build-cancel").onclick = async () => {
    await apiFetch("/api/build/cancel", { method: "POST" });
  };

  $("btn-refresh-logs").onclick = refreshLogs;
  $("btn-saves-refresh").onclick = refreshSaves;
  $("btn-saves-download").onclick = async (e) => {
    if (!authToken) return;
    e.preventDefault();
    const res = await apiFetch("/api/saves/download");
    const blob = await res.blob();
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = "hookshot-saves.zip";
    a.click();
    URL.revokeObjectURL(url);
  };

  $("btn-saves-upload").onclick = async () => {
    const file = $("saves-upload-input").files[0];
    if (!file) return;
    $("saves-msg").textContent = "Uploading and restoring...";
    const res = await apiFetch("/api/saves/upload", {
      method: "POST",
      body: await file.arrayBuffer(),
    });
    const data = await res.json();
    $("saves-msg").textContent = data.ok ? `Restored ${data.count} file(s).` : `Error: ${data.error}`;
    refreshSaves();
  };

  $("btn-auth-submit").onclick = () => {
    authToken = $("auth-token-input").value.trim();
    localStorage.setItem("hookshot_auth_token", authToken);
    authModal.classList.add("hidden");
    init();
  };

  async function init() {
    try {
      const res = await apiFetch("/api/status");
      const st = await res.json();
      updateStatusUI(st);
      connectWS();
    } catch {
      // auth modal shown if 401
    }
  }

  init();
})();
