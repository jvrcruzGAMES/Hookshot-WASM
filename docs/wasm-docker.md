# Hookshot WebAssembly + WebGPU Docker Build & Asset Server

Build the static recompilation of *The Legend of Zelda: Ocarina of Time* (Switch 2 remake) to client-side **Emscripten WebAssembly (`wasm64` / `wasm32`) + WebGPU**, and serve it from a lightweight CPU-only Docker container with `COOP`/`COEP` headers and HTTP `Range` RomFS streaming.

## Architecture

- **No WebRTC or server-side GPU required:** The server compiles the lifted C (`nx2/lift.py --standalone --write`) and WebGPU NVN2 renderer (`wasm/gpu/*.cpp`, `wasm/host/*.c`, `gpu/third_party/suyu/shader_recompiler/backend/wgsl`) via Emscripten (`wasm/build_wasm.py`) and serves static files to the user's browser.
- **Browser runtime:** Runs `hookshot.js` + `hookshot.wasm` inside Web Workers (Emscripten Pthreads + `SharedArrayBuffer`), fetches `image.bin` and `romfs` byte ranges on demand over HTTP `Range`, plays 48 kHz stereo PCM via `AudioWorklet`, reads keyboard/Pointer Lock mouse/Gamepad API directly in WASM shared memory, and stores saves persistently in IndexedDB (`IDBFS`).
- **NVN2 Shader & GPU Translation:** `wasm/gpu/wgpu_shader.cpp` lowers Switch 2 Ampere (`SM86`) shaders to Maxwell via `LowerToMaxwell` and compiles them to WGSL via Suyu's WGSL backend.

> [!IMPORTANT]
> **Experimental Hardware & WebGPU Caveats:** Switch 2 uses hardware features that WebGPU does not expose natively (such as `VK_EXT_mesh_shader` task/mesh shaders and 64-bit buffer device addresses). Mesh-shader draws are skipped on WebGPU until a software compute-mesh fallback is added for WGSL, and `wasm64` requires a modern browser supporting WebAssembly Memory64 (Chrome 133+, Edge 133+, Firefox 134+) and ~16 GB+ system RAM.

> [!IMPORTANT]
> **No game files, keys, or binaries are included in this repository or Docker image.** Mount your own supported dump (`0400486024DEC000`, update `v131072`, build `e0f3ccfa`) into `/data/dump`.

---

## Quick Start

1. **Configure environment and folders:**

   ```sh
   cp .env.example .env
   mkdir -p wasm-data/dump wasm-data/dist wasm-data/work
   ```

   Place your `.nup`, `.nx`, or extracted `exefs/` + `romfs/` folders inside `wasm-data/dump/`.

2. **Start the Docker container:**

   ```sh
   docker compose up -d --build
   ```

3. **Option A — Compile a `.ootw` bundle on your PC (`HookshotBuilder.exe`) and upload it:**
   - In `HookshotBuilder.exe`, select your game dump, switch **BUILD TARGET** to **WebAssembly bundle (.ootw, LZMA)**, choose `wasm64` (or `wasm32`) and output path (`hookshot.ootw`), and click **Build .ootw bundle**.
   - Open `http://localhost:8080` → **Upload .ootw Bundle** (or **WASM Manager → Upload / Build**) and drop/upload your `.ootw` archive.
   - Ensure your extracted `romfs/` (or `.nup`/`.nx` whose `romfs/` you extracted, or a `.ootw` packed with `--include-romfs`) is available in `wasm-data/dump` or `wasm-data/dist/romfs`.

4. **Option B — Compile directly on the server:**
   - Open `http://localhost:8080` in Chrome/Edge/Firefox.
   - Open **WASM Manager → Upload / Build**, verify your dump, choose `wasm64` (or `wasm32`) and your language, and click **Build WASM**.
   - Once built or uploaded, click **Launch in Browser** to run Hookshot in WebGPU.

---

## HTTPS Requirement for Remote Access

Browsers only enable `SharedArrayBuffer` (`crossOriginIsolated`), Pointer Lock, and `navigator.getGamepads()` on `http://localhost` / `http://127.0.0.1` or **HTTPS** origins. When hosting remotely, put a TLS reverse proxy (such as Caddy or Nginx) in front of port `8080` and set `HOOKSHOT_AUTH_TOKEN` in `.env`.
