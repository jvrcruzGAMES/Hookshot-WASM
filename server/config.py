"""Configuration parsing and validation for the Hookshot Docker WebRTC server."""

from __future__ import annotations

from dataclasses import dataclass
import os
from typing import Mapping


VALID_ENCODERS = ("auto", "nvenc", "vaapi", "x264")
VALID_DISPLAY_BACKENDS = ("auto", "nvidia-xorg", "xvfb")


def _parse_bool(value: str | None, default: bool) -> bool:
    if value is None or not value.strip():
        return default
    norm = value.strip().lower()
    if norm in ("1", "true", "yes", "on"):
        return True
    if norm in ("0", "false", "no", "off"):
        return False
    return default


def _parse_int(value: str | None, default: int, lo: int, hi: int) -> int:
    if value is None or not value.strip():
        return default
    try:
        parsed = int(value.strip())
    except ValueError:
        return default
    return max(lo, min(hi, parsed))


def _parse_optional_positive_int(value: str | None) -> int | None:
    if value is None or not value.strip():
        return None
    try:
        parsed = int(value.strip())
    except ValueError:
        return None
    return parsed if parsed > 0 else None


def parse_udp_port_range(raw: str | None, default: tuple[int, int] = (40000, 40100)) -> tuple[int, int]:
    """Parse a '<min>-<max>' UDP port range string and clamp it to valid unprivileged ports."""
    if not raw or not raw.strip():
        return default
    text = raw.strip()
    if "-" not in text:
        try:
            port = max(1024, min(65535, int(text)))
            return (port, port)
        except ValueError:
            return default
    lo_s, hi_s = text.split("-", 1)
    try:
        lo = int(lo_s.strip())
        hi = int(hi_s.strip())
    except ValueError:
        return default
    lo = max(1024, min(65535, lo))
    hi = max(1024, min(65535, hi))
    if lo > hi:
        lo, hi = hi, lo
    return (lo, hi)


@dataclass(frozen=True)
class ServerConfig:
    """Runtime configuration resolved from environment variables."""

    port: int = 8080
    udp_port_range: tuple[int, int] = (40000, 40100)
    repo_root: str = "/app"
    dump_dir: str = "/data/dump"
    game_dir: str = "/data/game"
    saves_dir: str = "/data/saves"
    work_dir: str = "/data/work"
    control_socket: str = "/run/hookshot/control.sock"
    display: str = ":99"
    pulse_sink: str = "hookshot_sink"
    pulse_source: str = "hookshot_sink.monitor"
    stream_width: int = 1280
    stream_height: int = 720
    stream_fps: int = 60
    stream_bitrate_kbps: int = 10000
    stream_encoder: str = "auto"
    display_backend: str = "auto"
    language: str = "en-US"
    jobs: int | None = None
    auto_build: bool = False
    auto_start: bool = True
    auth_token: str = ""
    stun_server: str = "stun://stun.l.google.com:19302"
    turn_server: str = ""

    @classmethod
    def from_env(cls, environ: Mapping[str, str] | None = None) -> "ServerConfig":
        """Build a validated ServerConfig from environment variables."""
        env = os.environ if environ is None else environ

        encoder = (env.get("STREAM_ENCODER") or "auto").strip().lower()
        if encoder not in VALID_ENCODERS:
            encoder = "auto"

        display_backend = (env.get("DISPLAY_BACKEND") or "auto").strip().lower()
        if display_backend not in VALID_DISPLAY_BACKENDS:
            display_backend = "auto"

        default_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        repo_root = (env.get("HOOKSHOT_REPO_ROOT") or "").strip() or (
            "/app" if os.path.isdir("/app/nx2") else default_root
        )

        return cls(
            port=_parse_int(env.get("HOOKSHOT_PORT"), 8080, 1, 65535),
            udp_port_range=parse_udp_port_range(env.get("WEBRTC_UDP_RANGE")),
            repo_root=repo_root,
            dump_dir=(env.get("HOOKSHOT_DUMP_DIR_IN_CONTAINER") or "/data/dump").strip(),
            game_dir=(env.get("HOOKSHOT_GAME_DIR_IN_CONTAINER") or "/data/game").strip(),
            saves_dir=(env.get("HOOKSHOT_SAVES_DIR_IN_CONTAINER") or "/data/saves").strip(),
            work_dir=(env.get("HOOKSHOT_WORK_DIR_IN_CONTAINER") or "/data/work").strip(),
            control_socket=(env.get("HOS_CONTROL") or "/run/hookshot/control.sock").strip(),
            display=(env.get("DISPLAY") or ":99").strip(),
            pulse_sink=(env.get("HOOKSHOT_PULSE_SINK") or "hookshot_sink").strip(),
            pulse_source=(env.get("HOOKSHOT_PULSE_SOURCE") or "hookshot_sink.monitor").strip(),
            stream_width=_parse_int(env.get("STREAM_WIDTH"), 1280, 320, 7680),
            stream_height=_parse_int(env.get("STREAM_HEIGHT"), 720, 240, 4320),
            stream_fps=_parse_int(env.get("STREAM_FPS"), 60, 15, 240),
            stream_bitrate_kbps=_parse_int(env.get("STREAM_BITRATE_KBPS"), 10000, 500, 100000),
            stream_encoder=encoder,
            display_backend=display_backend,
            language=(env.get("HOOKSHOT_LANGUAGE") or "en-US").strip(),
            jobs=_parse_optional_positive_int(env.get("HOOKSHOT_JOBS")),
            auto_build=_parse_bool(env.get("HOOKSHOT_AUTO_BUILD"), False),
            auto_start=_parse_bool(env.get("HOOKSHOT_AUTO_START"), True),
            auth_token=(env.get("HOOKSHOT_AUTH_TOKEN") or "").strip(),
            stun_server=(env.get("WEBRTC_STUN_SERVER") or "stun://stun.l.google.com:19302").strip(),
            turn_server=(env.get("WEBRTC_TURN_SERVER") or "").strip(),
        )
