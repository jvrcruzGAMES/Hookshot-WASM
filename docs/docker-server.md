# Hookshot Docker WebRTC Server

Run Hookshot on a GPU-equipped Linux server inside Docker and play it from any modern web browser over low-latency WebRTC video, Opus audio, keyboard/mouse (including Pointer Lock camera), and Gamepad API input.

## Why server-side Vulkan + WebRTC instead of client-side browser WASM?

Hookshot is a static recompilation of the **Nintendo Switch 2** remake (`0400486024DEC000`), not an N64 ROM port:

- Its sole renderer (`gpu/vk`) targets **Vulkan 1.3** and compiles Switch 2 Ampere SASS (`SM86`) shaders exclusively to **SPIR-V**, requiring hardware **Task/Mesh Shaders** (`VK_EXT_mesh_shader`), 64-bit buffer device addresses, cooperative matrices, and sparse memory pools—features unavailable in browser WebGPU.
- The lifted game compiles **295,178 functions** (~1.4 GB of generated C, ~426 MB native executable), reserves a **512 GiB** 39-bit guest address space, uses **~10 GB RAM** and **~8 GB VRAM**, and streams from a **24.4 GiB** `romfs`.

Running native Linux Hookshot inside a Docker container on your GPU server and streaming frames + input over WebRTC lets you play in any browser without compromising rendering accuracy or performance.

---

## Prerequisites

1. **Linux host** with Docker Engine (`24+`) and Docker Compose v2.
2. **Supported GPU with Vulkan 1.3 + Mesh Shaders:**
   - **NVIDIA** (RTX 20 series or newer): install the NVIDIA driver and [NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/install-guide.html).
   - **AMD / Intel** (RX 6000+ or Arc): ensure Mesa Vulkan drivers are active on the host so `/dev/dri` exists. Optionally enable `/dev/udmabuf` for faster AMD/RADV GPU memory imports (see [the main README](../readme.md#on-linux)).
3. **16+ GB RAM** (32 GB recommended while compiling) and **~60 GB free disk space** during the initial build.
4. **Your own copy of the game** at the supported version (`0400486024DEC000`, update `v131072`, build `e0f3ccfa`) as a `.nup`, `.nx`, or extracted `exefs/` + `romfs/` folders.

> [!IMPORTANT]
> **No game files, keys, or binaries are included in this repository or Docker image.** Your dump is mounted read-only at `/data/dump` and compiled locally on your server into `/data/game`.

---

## Quick Start

1. **Configure environment and data folders:**

   ```sh
   cp .env.example .env
   mkdir -p server-data/dump server-data/game server-data/saves server-data/work
   ```

   Copy or symlink your `.nup` / `.nx` file (or `exefs/` + `romfs/` folders) into `server-data/dump/`.

   Edit `.env` if you want to set `HOOKSHOT_AUTH_TOKEN`, stream resolution (`STREAM_WIDTH`/`STREAM_HEIGHT`/`STREAM_FPS`), or `HOOKSHOT_JOBS` (e.g. `4` on 16 GB RAM servers to keep compiler memory bounded).

2. **Start the container for your GPU:**

   - **NVIDIA GPU:**
     ```sh
     docker compose -f docker-compose.yml -f docker-compose.nvidia.yml up -d --build
     ```
   - **AMD or Intel GPU:**
     ```sh
     docker compose -f docker-compose.yml -f docker-compose.amd-intel.yml up -d --build
     ```

3. **Open the web interface:**

   Navigate to `http://localhost:8080` (or `https://your-server` behind a reverse proxy).

4. **Build and play:**
   - Open **Server Manager → Build**, click **Verify Dump**, choose your language, and click **Build Game** (first compile takes ~10–45 minutes depending on CPU cores; progress and logs stream live in the UI).
   - Once built, switch to **Status & Game** and click **Start Game** (or restart with `HOOKSHOT_AUTO_START=true`).
   - Click **Connect & Play** to start the WebRTC stream.

---

## Optional Kernel Devices (`/dev/uinput` and `/dev/udmabuf`)

- **Native SDL2 Gamepad (`/dev/uinput`):** Without `/dev/uinput`, browser controllers still work via Hookshot's `HOS_CONTROL` bridge fallback (`ControlBridgeGamepad`). To expose a full virtual Xbox 360 controller directly to SDL2 (supporting simultaneous sticks, analog triggers, and low-jitter polling), uncomment `- /dev/uinput:/dev/uinput` in `docker-compose.nvidia.yml` or `docker-compose.amd-intel.yml`.
- **AMD RADV DMA-BUF (`/dev/udmabuf`):** Uncomment `- /dev/udmabuf:/dev/udmabuf` in `docker-compose.amd-intel.yml` if `/dev/udmabuf` is loaded on your host for faster GPU pool imports.

---

## Remote Access, HTTPS, and Firewall Notes

- **HTTPS is required outside `localhost`:** Browsers disable Pointer Lock (`Mouse: Camera Lock`) and `navigator.getGamepads()` on insecure `http://` origins other than `localhost` / `127.0.0.1`. Place a TLS reverse proxy (such as Caddy or Nginx) in front of port `8080` with WebSocket upgrade support on `/ws`, and set `HOOKSHOT_AUTH_TOKEN` in `.env`.
- **Example Caddyfile:**
  ```caddyfile
  hookshot.example.com {
      reverse_proxy 127.0.0.1:8080
  }
  ```
- **WebRTC UDP ports:** Open `WEBRTC_UDP_RANGE` (default `40000-40100/udp`) on your firewall/router, or configure `WEBRTC_TURN_SERVER` in `.env` for strict symmetric NATs.

---

## Persistent Volumes

| Host Path (default) | Container Mount | Purpose |
|---|---|---|
| `./server-data/dump` | `/data/dump` (ro) | Your `.nup`, `.nx`, or `exefs/` + `romfs/` dump |
| `./server-data/game` | `/data/game` | Compiled `bin/hookshot`, `bin/hookshot_vk.so`, `romfs`, shader caches |
| `./server-data/saves` | `/data/saves` | Persistent save files (`XDG_DATA_HOME`) and `hookshot_options.ini` |
| `./server-data/work` | `/data/work` | Incremental build cache (`XDG_CACHE_HOME` & `make_game.py --work`) |
