#!/bin/bash
set -euo pipefail

export HOME=${HOME:-/tmp}
export XDG_DATA_HOME=${XDG_DATA_HOME:-/data/saves}
export XDG_CONFIG_HOME=${XDG_CONFIG_HOME:-/data/saves/.config}
export XDG_CACHE_HOME=${XDG_CACHE_HOME:-/data/work/.cache}
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/hookshot}
export DISPLAY=${DISPLAY:-:99}

mkdir -p /data/game /data/saves /data/work "$XDG_CONFIG_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR"
chmod 0700 "$XDG_RUNTIME_DIR" || true

# Start PulseAudio in session mode with a virtual null sink for low-latency WebRTC audio capture
export PULSE_RUNTIME_PATH="$XDG_RUNTIME_DIR/pulse"
export PULSE_SERVER="unix:$PULSE_RUNTIME_PATH/native"
mkdir -p "$PULSE_RUNTIME_PATH"
pulseaudio --kill >/dev/null 2>&1 || true
pulseaudio --daemonize=yes --exit-idle-time=-1 --disallow-exit --log-target=file:/tmp/pulseaudio.log >/dev/null 2>&1 || true

for _ in $(seq 1 25); do
    if pactl info >/dev/null 2>&1; then
        break
    fi
    sleep 0.2
done

if pactl info >/dev/null 2>&1; then
    if ! pactl list short sinks | grep -q "hookshot_sink"; then
        pactl load-module module-null-sink sink_name=hookshot_sink sink_properties=device.description=HookshotSink >/dev/null
    fi
    pactl set-default-sink hookshot_sink >/dev/null 2>&1 || true
    echo "[audio] PulseAudio ready (default sink: hookshot_sink)"
else
    echo "[audio] WARNING: PulseAudio did not start; continuing without audio sink"
fi

/app/server/start_display.sh

cleanup() {
    echo "[entrypoint] Shutting down..."
    pulseaudio --kill >/dev/null 2>&1 || true
}
trap cleanup EXIT INT TERM

exec python3 -u /app/server/app.py
