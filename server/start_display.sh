#!/bin/bash
set -euo pipefail

DISPLAY_NUM=${DISPLAY:-:99}
WIDTH=${STREAM_WIDTH:-1280}
HEIGHT=${STREAM_HEIGHT:-720}
BACKEND=${DISPLAY_BACKEND:-auto}
DISP_LOG=/tmp/hookshot-display.log

use_nvidia_xorg() {
    command -v nvidia-smi >/dev/null 2>&1 || return 1
    command -v Xorg >/dev/null 2>&1 || return 1
    # Check whether the NVIDIA X driver module is installed in the container (injected by nvidia-container-toolkit)
    find /usr/lib /usr/local/lib /lib -name "nvidia_drv.so" 2>/dev/null | grep -q . || return 1
    return 0
}

start_xvfb() {
    echo "[display] Starting Xvfb on ${DISPLAY_NUM} (${WIDTH}x${HEIGHT}x24)"
    Xvfb "${DISPLAY_NUM}" -screen 0 "${WIDTH}x${HEIGHT}x24" -ac +extension GLX +extension RANDR +extension XTEST -nolisten tcp >"$DISP_LOG" 2>&1 &
}

start_nvidia_xorg() {
    local bus_id
    bus_id=$(nvidia-smi --query-gpu=pci.bus_id --format=csv,noheader 2>/dev/null | head -n1 | tr -d '[:space:]' || true)
    # Convert 00000000:01:00.0 -> PCI:1:0:0 for Xorg
    local pci_line=""
    if [[ "$bus_id" =~ ^([0-9A-Fa-f]+:)?([0-9A-Fa-f]+):([0-9A-Fa-f]+)\.([0-9]+)$ ]]; then
        local b=$((16#${BASH_REMATCH[2]}))
        local d=$((16#${BASH_REMATCH[3]}))
        local f=${BASH_REMATCH[4]}
        pci_line="    BusID \"PCI:${b}:${d}:${f}\""
    fi

    cat >/tmp/xorg-nvidia.conf <<EOF
Section "ServerLayout"
    Identifier     "Layout0"
    Screen      0  "Screen0" 0 0
EndSection

Section "Device"
    Identifier     "Device0"
    Driver         "nvidia"
    Option         "AllowEmptyInitialConfiguration" "True"
${pci_line}
EndSection

Section "Screen"
    Identifier     "Screen0"
    Device         "Device0"
    DefaultDepth    24
    Option         "ConnectedMonitor" "DFP-0"
    Option         "CustomEDID" "DFP-0:/dev/null"
    SubSection     "Display"
        Depth       24
        Virtual     ${WIDTH} ${HEIGHT}
    EndSubSection
EndSection
EOF
    echo "[display] Starting headless NVIDIA Xorg on ${DISPLAY_NUM} (${WIDTH}x${HEIGHT})"
    Xorg "${DISPLAY_NUM}" -config /tmp/xorg-nvidia.conf -noreset +extension GLX +extension RANDR +extension XTEST -nolisten tcp >"$DISP_LOG" 2>&1 &
}

if [ "$BACKEND" = "nvidia-xorg" ]; then
    start_nvidia_xorg || { echo "[display] nvidia-xorg failed, falling back to Xvfb"; start_xvfb; }
elif [ "$BACKEND" = "xvfb" ]; then
    start_xvfb
else
    if use_nvidia_xorg; then
        start_nvidia_xorg
    else
        start_xvfb
    fi
fi

for _ in $(seq 1 50); do
    if xdpyinfo -display "${DISPLAY_NUM}" >/dev/null 2>&1; then
        echo "[display] X11 ${DISPLAY_NUM} is ready"
        openbox --sm-disable >/tmp/hookshot-openbox.log 2>&1 &
        exit 0
    fi
    sleep 0.2
done

echo "[display] ERROR: X11 display ${DISPLAY_NUM} failed to start:"
cat "$DISP_LOG" || true
exit 1
