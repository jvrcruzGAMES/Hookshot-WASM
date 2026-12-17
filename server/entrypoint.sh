#!/bin/bash
set -euo pipefail

mkdir -p /data/dist /data/work

# Ensure Emscripten environment variables (EMSDK, PATH) are active when available
if [ -f /emsdk/emsdk_env.sh ]; then
    # shellcheck disable=SC1091
    source /emsdk/emsdk_env.sh >/dev/null 2>&1 || true
fi

exec python3 -u /app/server/app.py
