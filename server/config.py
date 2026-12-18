"""Configuration parsing and validation for the Hookshot WASM + WebGPU Docker server."""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
import hmac
import os
from typing import Mapping

VALID_MEMORY_MODES = ("wasm64", "wasm32")
AUTH_COOKIE_NAME = "hookshot_auth"


def derive_auth_cookie(token: str) -> str:
    """Derive a non-reversible session cookie value from the configured auth token."""
    return hmac.new(token.encode("utf-8"), b"hookshot-session-v1", hashlib.sha256).hexdigest()


def verify_auth_credentials(
    expected_token: str,
    *,
    authorization: str = "",
    query_token: str = "",
    cookie_value: str = "",
) -> bool:
    """Validate Bearer header, query token, or derived session cookie against expected_token."""
    if not expected_token:
        return True
    if authorization.startswith("Bearer "):
        candidate = authorization[len("Bearer ") :].strip()
        if candidate and hmac.compare_digest(candidate, expected_token):
            return True
    if query_token and hmac.compare_digest(query_token, expected_token):
        return True
    if cookie_value:
        expected_cookie = derive_auth_cookie(expected_token)
        if hmac.compare_digest(cookie_value, expected_cookie):
            return True
    return False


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


@dataclass(frozen=True)
class ServerConfig:
    """Runtime configuration resolved from environment variables."""

    port: int = 8080
    repo_root: str = "/app"
    dump_dir: str = "/data/dump"
    dist_dir: str = "/data/dist"
    work_dir: str = "/data/work"
    memory_mode: str = "wasm64"
    language: str = "en-US"
    jobs: int | None = None
    auto_build: bool = False
    auth_token: str = ""
    max_upload_mb: int = 0
    import_dirs: tuple[str, ...] = ()

    @classmethod
    def from_env(cls, environ: Mapping[str, str] | None = None) -> "ServerConfig":
        """Build a validated ServerConfig from environment variables."""
        env = os.environ if environ is None else environ

        memory_mode = (env.get("WASM_MEMORY_MODE") or "wasm64").strip().lower()
        if memory_mode not in VALID_MEMORY_MODES:
            memory_mode = "wasm64"

        default_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        repo_root = (env.get("HOOKSHOT_REPO_ROOT") or "").strip() or (
            "/app" if os.path.isdir("/app/nx2") else default_root
        )

        raw_import_dirs = (env.get("HOOKSHOT_IMPORT_DIRS") or "").strip()
        import_dirs = tuple(p.strip() for p in raw_import_dirs.split(os.pathsep) if p.strip()) if raw_import_dirs else ()

        return cls(
            port=_parse_int(env.get("HOOKSHOT_PORT"), 8080, 1, 65535),
            repo_root=repo_root,
            dump_dir=(env.get("HOOKSHOT_DUMP_DIR_IN_CONTAINER") or "/data/dump").strip(),
            dist_dir=(env.get("HOOKSHOT_DIST_DIR_IN_CONTAINER") or "/data/dist").strip(),
            work_dir=(env.get("HOOKSHOT_WORK_DIR_IN_CONTAINER") or "/data/work").strip(),
            memory_mode=memory_mode,
            language=(env.get("HOOKSHOT_LANGUAGE") or "en-US").strip(),
            jobs=_parse_optional_positive_int(env.get("HOOKSHOT_JOBS")),
            auto_build=_parse_bool(env.get("HOOKSHOT_AUTO_BUILD"), False),
            auth_token=(env.get("HOOKSHOT_AUTH_TOKEN") or "").strip(),
            max_upload_mb=_parse_int(env.get("HOOKSHOT_MAX_UPLOAD_MB"), 0, 0, 262144),
            import_dirs=import_dirs,
        )
