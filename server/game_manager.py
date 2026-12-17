"""Game dump discovery, build orchestration, process supervision, and save backups."""

from __future__ import annotations

import asyncio
from collections import deque
from dataclasses import dataclass, field
import io
import os
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import time
import zipfile
from typing import Any, Awaitable, Callable

from server.config import ServerConfig
from server.control_client import ControlBridgeClient, ControlBridgeError

MAX_SAVE_ARCHIVE_BYTES = 64 * 1024 * 1024
MAX_SAVE_FILES = 2048


@dataclass(frozen=True)
class DumpSource:
    """Validated user game dump located under dump_dir."""

    kind: str  # "nup" | "nx" | "folders"
    path: str
    exefs: str = ""
    romfs: str = ""
    label: str = ""

    def to_dict(self) -> dict[str, str]:
        return {
            "kind": self.kind,
            "path": self.path,
            "exefs": self.exefs,
            "romfs": self.romfs,
            "label": self.label,
        }


def _is_within_root(root: str, candidate: str) -> bool:
    real_root = os.path.realpath(root)
    real_cand = os.path.realpath(candidate)
    try:
        return os.path.commonpath([real_root, real_cand]) == real_root
    except ValueError:
        return False


def discover_dump(dump_dir: str) -> DumpSource | None:
    """Locate a .nup, .nx, or exefs/+romfs/ dump inside dump_dir without escaping root."""
    if not dump_dir or not os.path.isdir(dump_dir):
        return None

    direct_exefs = os.path.join(dump_dir, "exefs")
    direct_romfs = os.path.join(dump_dir, "romfs")
    if (
        os.path.isdir(direct_exefs)
        and os.path.isdir(direct_romfs)
        and _is_within_root(dump_dir, direct_exefs)
        and _is_within_root(dump_dir, direct_romfs)
    ):
        return DumpSource(
            kind="folders",
            path=dump_dir,
            exefs=direct_exefs,
            romfs=direct_romfs,
            label="exefs/ + romfs/",
        )

    try:
        entries = sorted(os.listdir(dump_dir))
    except OSError:
        return None

    # Prefer .nup / .nx files directly in dump_dir
    for name in entries:
        if name.startswith("."):
            continue
        full = os.path.join(dump_dir, name)
        if not _is_within_root(dump_dir, full) or not os.path.isfile(full):
            continue
        lower = name.lower()
        if lower.endswith(".nup"):
            return DumpSource(kind="nup", path=full, label=name)
        if lower.endswith(".nx"):
            return DumpSource(kind="nx", path=full, label=name)

    # Check one subdirectory level for exefs/ + romfs/ or .nup/.nx
    for name in entries:
        if name.startswith("."):
            continue
        sub = os.path.join(dump_dir, name)
        if not _is_within_root(dump_dir, sub) or not os.path.isdir(sub):
            continue
        sub_exefs = os.path.join(sub, "exefs")
        sub_romfs = os.path.join(sub, "romfs")
        if (
            os.path.isdir(sub_exefs)
            and os.path.isdir(sub_romfs)
            and _is_within_root(dump_dir, sub_exefs)
            and _is_within_root(dump_dir, sub_romfs)
        ):
            return DumpSource(
                kind="folders",
                path=sub,
                exefs=sub_exefs,
                romfs=sub_romfs,
                label=f"{name}/ (exefs + romfs)",
            )

    return None


def parse_make_game_line(line: str) -> dict[str, Any] | None:
    """Parse nx2/make_game.py @@ protocol lines into structured progress events."""
    text = line.rstrip("\r\n")
    if not text.startswith("@@"):
        return None
    body = text[2:]
    parts = body.split(" ", 1)
    tag = parts[0]
    rest = parts[1] if len(parts) > 1 else ""

    if tag == "stage":
        sub = rest.split(" ", 1)
        return {"event": "stage", "stage": sub[0], "text": sub[1] if len(sub) > 1 else ""}
    if tag == "progress":
        try:
            return {"event": "progress", "progress": max(0.0, min(1.0, float(rest.strip())))}
        except ValueError:
            return None
    if tag == "plan":
        nums = rest.split()
        if len(nums) >= 2:
            try:
                return {"event": "plan", "changed": int(nums[0]), "total": int(nums[1])}
            except ValueError:
                return None
    if tag == "file":
        cols = rest.split()
        if len(cols) >= 3:
            try:
                return {
                    "event": "file",
                    "name": cols[0],
                    "seconds": float(cols[1]),
                    "status": cols[2],
                }
            except ValueError:
                return None
    if tag == "eta":
        try:
            return {"event": "eta", "seconds": float(rest.strip())}
        except ValueError:
            return None
    if tag == "times":
        cols = rest.split()
        if len(cols) >= 3:
            try:
                return {
                    "event": "times",
                    "total": float(cols[0]),
                    "compile": float(cols[1]),
                    "previous": float(cols[2]),
                }
            except ValueError:
                return None
    if tag == "check":
        sub = rest.split(" ", 1)
        return {"event": "check", "ok": sub[0] == "ok", "message": sub[1] if len(sub) > 1 else ""}
    if tag == "done":
        return {"event": "done", "folder": rest}
    if tag == "error":
        return {"event": "error", "message": rest}
    return {"event": tag, "raw": rest}


def create_saves_zip(saves_dir: str) -> bytes:
    """Pack all regular files inside saves_dir into an in-memory ZIP archive."""
    buf = io.BytesIO()
    if os.path.isdir(saves_dir):
        real_root = os.path.realpath(saves_dir)
        with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for dirpath, _dirnames, filenames in os.walk(saves_dir):
                for fname in sorted(filenames):
                    full = os.path.join(dirpath, fname)
                    if os.path.islink(full) or not os.path.isfile(full):
                        continue
                    if not _is_within_root(real_root, full):
                        continue
                    rel = os.path.relpath(full, saves_dir).replace(os.sep, "/")
                    zf.write(full, arcname=rel)
    return buf.getvalue()


def safe_extract_zip(zip_bytes: bytes, target_dir: str) -> list[str]:
    """Validate and extract a saves ZIP archive safely into target_dir (blocking Zip Slip and symlinks)."""
    if len(zip_bytes) > MAX_SAVE_ARCHIVE_BYTES:
        raise ValueError(f"Save archive exceeds {MAX_SAVE_ARCHIVE_BYTES // (1024 * 1024)} MB limit")

    os.makedirs(target_dir, exist_ok=True)
    real_target = os.path.realpath(target_dir)
    extracted: list[str] = []

    with zipfile.ZipFile(io.BytesIO(zip_bytes), "r") as zf:
        infos = zf.infolist()
        if len(infos) > MAX_SAVE_FILES:
            raise ValueError(f"Archive contains too many entries (max {MAX_SAVE_FILES})")

        total_uncompressed = 0
        validated: list[tuple[zipfile.ZipInfo, str, str]] = []
        for info in infos:
            name = info.filename.replace("\\", "/")
            if not name or name.startswith("/") or (len(name) >= 2 and name[1] == ":"):
                raise ValueError(f"Unsafe absolute path in archive: {info.filename}")
            parts = [p for p in name.split("/") if p]
            if any(p in (".", "..") for p in parts):
                raise ValueError(f"Path traversal in archive: {info.filename}")
            # Reject symlinks (external_attr upper 16 bits Unix mode S_IFLNK = 0o120000)
            unix_mode = (info.external_attr >> 16) & 0o170000
            if unix_mode == 0o120000:
                raise ValueError(f"Symlink entry rejected in archive: {info.filename}")
            total_uncompressed += max(0, info.file_size)
            if total_uncompressed > MAX_SAVE_ARCHIVE_BYTES * 2:
                raise ValueError("Uncompressed save archive exceeds size limit")

            dest = os.path.realpath(os.path.join(real_target, *parts)) if parts else real_target
            if os.path.commonpath([real_target, dest]) != real_target:
                raise ValueError(f"Archive entry escapes target directory: {info.filename}")
            if not info.is_dir():
                validated.append((info, dest, "/".join(parts)))

        for info, dest, rel in validated:
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with zf.open(info, "r") as src, open(dest, "wb") as dst:
                shutil.copyfileobj(src, dst)
            extracted.append(rel)

    return extracted


@dataclass
class BuildState:
    status: str = "idle"  # "idle" | "running" | "done" | "error" | "cancelled"
    stage: str = ""
    stage_text: str = ""
    progress: float = 0.0
    eta_seconds: float | None = None
    changed_files: int = 0
    total_files: int = 0
    last_file: str = ""
    error: str = ""
    started_at: float | None = None
    finished_at: float | None = None

    def to_dict(self) -> dict[str, Any]:
        return {
            "status": self.status,
            "stage": self.stage,
            "stage_text": self.stage_text,
            "progress": round(self.progress, 4),
            "eta_seconds": self.eta_seconds,
            "changed_files": self.changed_files,
            "total_files": self.total_files,
            "last_file": self.last_file,
            "error": self.error,
            "started_at": self.started_at,
            "finished_at": self.finished_at,
        }


class GameManager:
    """Manages Hookshot dump checks, native compilation, and runtime supervision."""

    def __init__(
        self,
        config: ServerConfig,
        control_client: ControlBridgeClient,
        on_event: Callable[[dict[str, Any]], Awaitable[None]] | None = None,
    ):
        self.config = config
        self.control = control_client
        self._on_event = on_event
        self.build_state = BuildState()
        self._build_proc: asyncio.subprocess.Process | None = None
        self._game_proc: asyncio.subprocess.Process | None = None
        self._logs: deque[str] = deque(maxlen=600)
        self._lock = asyncio.Lock()
        self._system_cache: dict[str, Any] | None = None
        self._system_cache_ts = 0.0

    def _append_log(self, line: str) -> None:
        clean = line.rstrip("\r\n")
        self._logs.append(clean)

    async def _emit(self, payload: dict[str, Any]) -> None:
        if self._on_event is not None:
            try:
                await self._on_event(payload)
            except Exception:
                pass

    def recent_logs(self, limit: int = 200) -> list[str]:
        items = list(self._logs)
        return items[-max(1, limit) :]

    def game_binary_path(self) -> str:
        bin_dir = os.path.join(self.config.game_dir, "bin")
        exe = os.path.join(bin_dir, "hookshot")
        if os.path.isfile(exe):
            return exe
        alt = os.path.join(self.config.game_dir, "hookshot")
        return alt if os.path.isfile(alt) else exe

    def is_game_built(self) -> bool:
        bin_dir = os.path.join(self.config.game_dir, "bin")
        return os.path.isfile(os.path.join(bin_dir, "hookshot")) and os.path.isfile(
            os.path.join(bin_dir, "hookshot_vk.so")
        )

    def is_game_running(self) -> bool:
        return self._game_proc is not None and self._game_proc.returncode is None

    def is_build_running(self) -> bool:
        return self._build_proc is not None and self._build_proc.returncode is None

    def probe_system(self, force: bool = False) -> dict[str, Any]:
        now = time.monotonic()
        if not force and self._system_cache is not None and (now - self._system_cache_ts) < 10.0:
            return dict(self._system_cache)

        vulkan_ok = False
        vulkan_devices: list[str] = []
        vulkan_detail = "vulkaninfo not available"
        if shutil.which("vulkaninfo"):
            try:
                res = subprocess.run(
                    ["vulkaninfo", "--summary"],
                    env={**os.environ, "DISPLAY": self.config.display},
                    capture_output=True,
                    text=True,
                    timeout=5,
                )
                out = res.stdout or res.stderr or ""
                for ln in out.splitlines():
                    s = ln.strip()
                    if s.startswith("deviceName"):
                        vulkan_devices.append(s.split("=", 1)[-1].strip())
                vulkan_ok = res.returncode == 0 and bool(vulkan_devices)
                vulkan_detail = ", ".join(vulkan_devices) if vulkan_devices else (out.splitlines()[-1] if out else "no device")
            except (OSError, subprocess.SubprocessError) as exc:
                vulkan_detail = str(exc)

        disk_free_gb = 0.0
        for check_path in (self.config.work_dir, self.config.game_dir, "/"):
            if os.path.exists(check_path):
                try:
                    usage = shutil.disk_usage(check_path)
                    disk_free_gb = round(usage.free / (1024 ** 3), 1)
                    break
                except OSError:
                    pass

        ram_gb = 0.0
        try:
            with open("/proc/meminfo", encoding="utf-8") as f:
                for line in f:
                    if line.startswith("MemTotal:"):
                        kb = int(line.split()[1])
                        ram_gb = round(kb / (1024 ** 2), 1)
                        break
        except OSError:
            pass

        info = {
            "vulkan_ok": vulkan_ok,
            "vulkan_devices": vulkan_devices,
            "vulkan_detail": vulkan_detail,
            "udmabuf": os.path.exists("/dev/udmabuf"),
            "uinput": os.path.exists("/dev/uinput"),
            "dri": os.path.isdir("/dev/dri"),
            "disk_free_gb": disk_free_gb,
            "ram_gb": ram_gb,
            "cpu_count": os.cpu_count() or 1,
        }
        self._system_cache = info
        self._system_cache_ts = now
        return dict(info)

    def _dump_args(self, dump: DumpSource) -> list[str]:
        if dump.kind in ("nup", "nx"):
            return ["--nup", dump.path]
        return ["--exefs", dump.exefs, "--romfs", dump.romfs]

    async def check_dump(self) -> dict[str, Any]:
        dump = discover_dump(self.config.dump_dir)
        if dump is None:
            return {
                "ok": False,
                "dump": None,
                "message": f"No supported dump found in {self.config.dump_dir}. Mount a .nup/.nx file or exefs/ + romfs/ folders.",
            }

        make_game = os.path.join(self.config.repo_root, "nx2", "make_game.py")
        cmd = [sys.executable, "-I", make_game, "--check", *self._dump_args(dump)]
        proc = await asyncio.create_subprocess_exec(
            *cmd,
            cwd=self.config.repo_root,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.STDOUT,
        )
        stdout, _ = await proc.communicate()
        text = stdout.decode("utf-8", errors="replace")
        check_ok = proc.returncode == 0
        message = ""
        for raw_line in text.splitlines():
            self._append_log(f"[check] {raw_line}")
            parsed = parse_make_game_line(raw_line)
            if parsed and parsed.get("event") == "check":
                check_ok = bool(parsed["ok"])
                message = str(parsed["message"])
            elif parsed and parsed.get("event") == "error":
                check_ok = False
                message = str(parsed["message"])
        if not message:
            lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
            message = lines[-1] if lines else ("Dump verified" if check_ok else "Dump check failed")
        return {"ok": check_ok, "dump": dump.to_dict(), "message": message}

    async def start_build(self, language: str | None = None, jobs: int | None = None) -> dict[str, Any]:
        async with self._lock:
            if self.is_build_running():
                return {"started": False, "reason": "A build is already in progress"}
            if self.is_game_running():
                return {"started": False, "reason": "Stop the running game before rebuilding"}

            dump = discover_dump(self.config.dump_dir)
            if dump is None:
                return {
                    "started": False,
                    "reason": f"No supported game dump found in {self.config.dump_dir}",
                }

            os.makedirs(self.config.game_dir, exist_ok=True)
            os.makedirs(self.config.work_dir, exist_ok=True)

            make_game = os.path.join(self.config.repo_root, "nx2", "make_game.py")
            lang = (language or self.config.language or "en-US").strip()
            use_jobs = jobs if (jobs and jobs > 0) else self.config.jobs

            cmd = [
                sys.executable,
                "-I",
                "-u",
                make_game,
                *self._dump_args(dump),
                "--out",
                self.config.game_dir,
                "--work",
                self.config.work_dir,
                "--language",
                lang,
            ]
            if use_jobs:
                cmd.extend(["--jobs", str(use_jobs)])

            env = dict(os.environ)
            env.setdefault("HOOKSHOT_NO_UPDATE_CHECK", "1")
            env["DISPLAY"] = self.config.display

            self.build_state = BuildState(
                status="running",
                stage="starting",
                stage_text="Starting Hookshot builder...",
                progress=0.0,
                started_at=time.time(),
            )
            self._append_log(f"[build] Running: {' '.join(shlex.quote(c) for c in cmd)}")
            self._build_proc = await asyncio.create_subprocess_exec(
                *cmd,
                cwd=self.config.repo_root,
                env=env,
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.STDOUT,
            )
            asyncio.create_task(self._watch_build(self._build_proc))
            return {"started": True, "dump": dump.to_dict(), "language": lang}

    async def _watch_build(self, proc: asyncio.subprocess.Process) -> None:
        assert proc.stdout is not None
        while True:
            raw = await proc.stdout.readline()
            if not raw:
                break
            line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
            self._append_log(f"[build] {line}")
            await self._emit({"type": "log", "line": f"[build] {line}"})
            parsed = parse_make_game_line(line)
            if not parsed:
                continue
            ev = parsed["event"]
            if ev == "stage":
                self.build_state.stage = parsed["stage"]
                self.build_state.stage_text = parsed["text"]
                self.build_state.progress = 0.0
            elif ev == "progress":
                self.build_state.progress = parsed["progress"]
            elif ev == "plan":
                self.build_state.changed_files = parsed["changed"]
                self.build_state.total_files = parsed["total"]
            elif ev == "file":
                self.build_state.last_file = f"{parsed['name']} ({parsed['seconds']:.1f}s)"
            elif ev == "eta":
                self.build_state.eta_seconds = parsed["seconds"]
            elif ev == "error":
                self.build_state.error = parsed["message"]
            await self._emit({"type": "build", "build": self.build_state.to_dict()})

        rc = await proc.wait()
        self.build_state.finished_at = time.time()
        if self.build_state.status == "cancelled":
            pass
        elif rc == 0 and self.is_game_built():
            self.build_state.status = "done"
            self.build_state.progress = 1.0
            self.build_state.stage = "done"
            self.build_state.stage_text = "Game built and ready"
        else:
            self.build_state.status = "error"
            if not self.build_state.error:
                self.build_state.error = f"Builder exited with code {rc}"
        await self._emit({"type": "build", "build": self.build_state.to_dict()})

    async def cancel_build(self) -> dict[str, Any]:
        proc = self._build_proc
        if not proc or proc.returncode is not None:
            return {"cancelled": False, "reason": "No build is currently running"}
        self.build_state.status = "cancelled"
        self.build_state.stage_text = "Cancelled by user"
        proc.terminate()
        try:
            await asyncio.wait_for(proc.wait(), timeout=10.0)
        except asyncio.TimeoutError:
            proc.kill()
            await proc.wait()
        await self._emit({"type": "build", "build": self.build_state.to_dict()})
        return {"cancelled": True}

    async def start_game(self) -> dict[str, Any]:
        async with self._lock:
            if self.is_game_running():
                return {"started": False, "reason": "Hookshot is already running"}
            if self.is_build_running():
                return {"started": False, "reason": "Wait for the build to finish first"}
            if not self.is_game_built():
                return {"started": False, "reason": "Game is not built yet. Build from your dump first."}

            exe = self.game_binary_path()
            bin_dir = os.path.dirname(exe)
            os.makedirs(self.config.saves_dir, exist_ok=True)
            sock_dir = os.path.dirname(self.config.control_socket)
            os.makedirs(sock_dir, mode=0o700, exist_ok=True)
            if os.path.exists(self.config.control_socket):
                try:
                    os.unlink(self.config.control_socket)
                except OSError:
                    pass

            env = dict(os.environ)
            ld_prev = env.get("LD_LIBRARY_PATH", "")
            env["LD_LIBRARY_PATH"] = f"{bin_dir}:{ld_prev}" if ld_prev else bin_dir
            env["DISPLAY"] = self.config.display
            env["SDL_VIDEODRIVER"] = "x11"
            env["SDL_AUDIODRIVER"] = "pulseaudio"
            env["PULSE_SINK"] = self.config.pulse_sink
            env["XDG_DATA_HOME"] = self.config.saves_dir
            env["XDG_CONFIG_HOME"] = os.path.join(self.config.saves_dir, ".config")
            env["HOS_CONTROL"] = self.config.control_socket
            env["HOS_WINDOW_SIZE"] = f"{self.config.stream_width}x{self.config.stream_height}"
            env["HOS_FULLSCREEN"] = "1"
            env["HOS_INPUT_BACKGROUND"] = "1"
            env["HOOKSHOT_NO_UPDATE_CHECK"] = "1"

            self._append_log(f"[game] Starting {exe} ({self.config.stream_width}x{self.config.stream_height})")
            self._game_proc = await asyncio.create_subprocess_exec(
                exe,
                cwd=self.config.game_dir,
                env=env,
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.STDOUT,
            )
            asyncio.create_task(self._watch_game(self._game_proc))
            return {"started": True, "pid": self._game_proc.pid}

    async def _watch_game(self, proc: asyncio.subprocess.Process) -> None:
        assert proc.stdout is not None
        while True:
            raw = await proc.stdout.readline()
            if not raw:
                break
            line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
            self._append_log(f"[game] {line}")
            await self._emit({"type": "log", "line": f"[game] {line}"})
        rc = await proc.wait()
        self._append_log(f"[game] Process exited with code {rc}")
        await self._emit({"type": "log", "line": f"[game] Process exited with code {rc}"})

    async def stop_game(self) -> dict[str, Any]:
        proc = self._game_proc
        if not proc or proc.returncode is not None:
            return {"stopped": False, "reason": "Hookshot is not running"}

        # Prefer clean shutdown through Hookshot's control bridge so caches & logs flush
        if self.control.available():
            try:
                await asyncio.to_thread(self.control.quit)
                await asyncio.wait_for(proc.wait(), timeout=10.0)
                return {"stopped": True, "method": "control_quit"}
            except (ControlBridgeError, asyncio.TimeoutError):
                pass

        try:
            proc.send_signal(signal.SIGTERM)
            await asyncio.wait_for(proc.wait(), timeout=8.0)
            return {"stopped": True, "method": "sigterm"}
        except asyncio.TimeoutError:
            proc.kill()
            await proc.wait()
            return {"stopped": True, "method": "sigkill"}

    async def restart_game(self) -> dict[str, Any]:
        if self.is_game_running():
            await self.stop_game()
        return await self.start_game()

    async def get_status(self) -> dict[str, Any]:
        dump = discover_dump(self.config.dump_dir)
        bridge_status: dict[str, Any] | None = None
        if self.is_game_running() and self.control.available():
            try:
                bridge_status = await asyncio.to_thread(self.control.status)
            except ControlBridgeError:
                bridge_status = None

        return {
            "built": self.is_game_built(),
            "running": self.is_game_running(),
            "pid": self._game_proc.pid if self.is_game_running() and self._game_proc else None,
            "dump": dump.to_dict() if dump else None,
            "build": self.build_state.to_dict(),
            "bridge": bridge_status,
            "system": self.probe_system(),
            "stream": {
                "width": self.config.stream_width,
                "height": self.config.stream_height,
                "fps": self.config.stream_fps,
                "bitrate_kbps": self.config.stream_bitrate_kbps,
            },
        }
