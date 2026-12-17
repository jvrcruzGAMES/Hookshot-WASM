# Hookshot Emscripten WebAssembly + WebGPU Builder & COOP/COEP Asset Server
#
# Builds the static recompilation to WebAssembly (hookshot.js + hookshot.wasm + image.bin)
# from your own mounted dump, and serves it with Cross-Origin-Opener-Policy /
# Cross-Origin-Embedder-Policy headers + HTTP Range RomFS streaming so the game runs
# client-side in any WebGPU-capable browser.
#
# No game files, keys, or ROM dumps are included in this image.
ARG EMSDK_VERSION=4.0.7
FROM emscripten/emsdk:${EMSDK_VERSION}

ENV DEBIAN_FRONTEND=noninteractive

# Host-side tools for Python lifting (a64emit/zbic native helpers) and the static/Range server
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      python3 python3-pip python3-dev zstd curl git ca-certificates xz-utils build-essential \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /app

# Install Python dependencies first for better Docker layer caching
COPY requirements.txt /app/requirements.txt
COPY nx2/prompt_requirements.txt /app/nx2/prompt_requirements.txt
COPY server/requirements.txt /app/server/requirements.txt
RUN pip3 install --no-cache-dir --break-system-packages \
      -r /app/requirements.txt -r /app/server/requirements.txt

# Copy repository source (dumps, builds, server-data/, and wasm-data/ are excluded via .dockerignore)
COPY . /app

RUN chmod +x /app/server/entrypoint.sh \
 && git config --system --add safe.directory /app \
 && mkdir -p /data/dump /data/dist /data/work

ENV EMSDK=/emsdk \
    HOOKSHOT_NO_UPDATE_CHECK=1

EXPOSE 8080/tcp

HEALTHCHECK --interval=15s --timeout=5s --start-period=10s --retries=3 \
  CMD curl -fsS http://127.0.0.1:8080/api/health || exit 1

ENTRYPOINT ["/app/server/entrypoint.sh"]
