# Hookshot Docker WebRTC Server (Ubuntu 24.04)
# Runs native Linux Hookshot with Vulkan 1.3 and streams video/audio/input to any
# modern web browser over low-latency WebRTC.
#
# Note: No game files, keys, or ROM dumps are included in this image. Mount your
# own supported dump at /data/dump at runtime.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

# Install Hookshot Linux build prerequisites, Vulkan runtime, virtual X11 display,
# PulseAudio, and GStreamer WebRTC stack.
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      clang-18 lld-18 llvm-18 g++-13 libstdc++-13-dev build-essential pkg-config \
      git ca-certificates curl xz-utils zstd unzip file \
      python3 python3-pip python3-dev \
      libavcodec-dev libswscale-dev libswresample-dev libavutil-dev libdav1d-dev \
      libsdl2-2.0-0 libsdl2-dev \
      libvulkan1 vulkan-tools mesa-vulkan-drivers \
      libgl1 libglx-mesa0 libegl1 libdrm2 libgbm1 libwayland-client0 libxkbcommon0 \
      xvfb xserver-xorg-core xserver-xorg-video-dummy openbox x11-utils xdotool libxtst6 libx11-6 \
      pulseaudio pulseaudio-utils \
      gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
      gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav \
      gstreamer1.0-nice gstreamer1.0-pulseaudio gstreamer1.0-vaapi \
      python3-gi gir1.2-gstreamer-1.0 gir1.2-gst-plugins-base-1.0 \
      gir1.2-gst-plugins-bad-1.0 gir1.2-gst-plugins-good-1.0 \
 && rm -rf /var/lib/apt/lists/* \
 && for tool in clang clang++ lld ld.lld llvm-nm llvm-profdata; do \
      if [ ! -e "/usr/local/bin/$tool" ] && [ -e "/usr/bin/${tool}-18" ]; then \
        ln -s "/usr/bin/${tool}-18" "/usr/local/bin/$tool"; \
      fi; \
    done

# Fetch pinned Vulkan, SPIR-V, and VMA headers matching scripts/linux/deps.sh
ARG VK_HEADERS=v1.4.345
ARG SPIRV_HEADERS=vulkan-sdk-1.4.341.0
ARG VMA=v3.3.0
ENV RX_CPM=/opt/hookshot-deps/cpm

RUN set -eu; \
    mkdir -p "$RX_CPM/vulkanheaders/$VK_HEADERS" \
             "$RX_CPM/spirv-headers/$SPIRV_HEADERS" \
             "$RX_CPM/vulkanmemoryallocator/$VMA"; \
    curl -fsSL "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/$VK_HEADERS.tar.gz" \
      | tar -xz -C "$RX_CPM/vulkanheaders/$VK_HEADERS" --strip-components=1; \
    curl -fsSL "https://github.com/KhronosGroup/SPIRV-Headers/archive/refs/tags/$SPIRV_HEADERS.tar.gz" \
      | tar -xz -C "$RX_CPM/spirv-headers/$SPIRV_HEADERS" --strip-components=1; \
    curl -fsSL "https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/archive/refs/tags/$VMA.tar.gz" \
      | tar -xz -C "$RX_CPM/vulkanmemoryallocator/$VMA" --strip-components=1

WORKDIR /app

# Install Python dependencies first for better Docker layer caching
COPY requirements.txt /app/requirements.txt
COPY nx2/prompt_requirements.txt /app/nx2/prompt_requirements.txt
COPY server/requirements.txt /app/server/requirements.txt
RUN pip3 install --no-cache-dir --break-system-packages \
      -r /app/requirements.txt -r /app/server/requirements.txt

# Copy repository source (dumps, builds, and server-data/ are excluded via .dockerignore)
COPY . /app

RUN chmod +x /app/server/entrypoint.sh /app/server/start_display.sh \
 && git config --system --add safe.directory /app \
 && mkdir -p /data/dump /data/game /data/saves /data/work /run/hookshot \
 && chmod 0700 /run/hookshot

ENV HOME=/tmp \
    XDG_DATA_HOME=/data/saves \
    XDG_CONFIG_HOME=/data/saves/.config \
    XDG_CACHE_HOME=/data/work/.cache \
    XDG_RUNTIME_DIR=/run/hookshot \
    DISPLAY=:99 \
    PULSE_SERVER=unix:/run/hookshot/pulse/native \
    HOOKSHOT_NO_UPDATE_CHECK=1

EXPOSE 8080/tcp
EXPOSE 40000-40100/udp

HEALTHCHECK --interval=15s --timeout=5s --start-period=20s --retries=3 \
  CMD curl -fsS http://127.0.0.1:8080/api/health || exit 1

ENTRYPOINT ["/app/server/entrypoint.sh"]
