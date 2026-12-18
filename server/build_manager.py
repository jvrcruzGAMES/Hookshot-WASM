"""WASM build orchestration, dump discovery, and safe RomFS path resolution."""

from __future__ import annotations

import asyncio
from collections import deque
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import secrets
import shlex
import shutil
import subprocess
import sys
import time
from typing import Any, Awaitable, Callable, Iterable

from server.config import ServerConfig
from wasm.ootw import OotwError, unpack_ootw

DEFAULT_UPLOAD_CHUNK_BYTES = 16 * 1024 * 1024
MIN_UPLOAD_CHUNK_BYTES = 1 * 1024 * 1024
MAX_UPLOAD_CHUNK_BYTES = 64 * 1024 * 1024
_UPLOAD_ID_RE = re.compile(r"^[0-9a-f]{16,64}$")


class UploadError(RuntimeError):
    """Base error for chunked .ootw uploads."""


class UploadNotFoundError(UploadError):
    """Raised when an upload session ID does not exist."""


class UploadTooLargeError(UploadError):
    """Raised when an upload exceeds max_bytes."""


class ChunkOffsetError(UploadError):
    """Raised when a chunk offset is out of sequence."""

    def __init__(self, expected_offset: int, message: str | None = None):
        self.expected_offset = expected_offset
        super().__init__(message or f"Unexpected chunk offset; expected {expected_offset}")


class ChunkedUploadStore:
    """Manages resumable chunked .ootw uploads on disk under work_dir/.uploads."""

    def __init__(self, work_dir: str | Path):
        self.root = Path(work_dir) / ".uploads"

    def _validate_id(self, upload_id: str) -> str:
        if not isinstance(upload_id, str) or not _UPLOAD_ID_RE.fullmatch(upload_id):
            raise UploadNotFoundError(f"Unknown upload session: {upload_id!r}")
        return upload_id

    def _paths(self, upload_id: str) -> tuple[Path, Path]:
        uid = self._validate_id(upload_id)
        return self.root / f"{uid}.ootw.part", self.root / f"{uid}.json"

    def cleanup_stale(self, max_age_seconds: int = 86400) -> int:
        if not self.root.is_dir():
            return 0
        now = time.time()
        removed = 0
        for p in list(self.root.iterdir()):
            if not (p.name.endswith(".json") or p.name.endswith(".ootw.part")):
                continue
            try:
                if now - p.stat().st_mtime > max_age_seconds:
                    p.unlink()
                    removed += 1
            except OSError:
                pass
        return removed

    def init_upload(
        self,
        filename: str,
        total_size: int,
        *,
        chunk_size: int | None = None,
        max_bytes: int = 0,
    ) -> dict[str, Any]:
        if total_size <= 0:
            raise UploadError("Uploaded .ootw archive must have total_size > 0")
        if max_bytes and total_size > max_bytes:
            raise UploadTooLargeError(f"Upload exceeds {max_bytes // (1024 * 1024)} MB limit")

        chosen_chunk = DEFAULT_UPLOAD_CHUNK_BYTES if chunk_size is None else int(chunk_size)
        chosen_chunk = max(MIN_UPLOAD_CHUNK_BYTES, min(MAX_UPLOAD_CHUNK_BYTES, chosen_chunk))
        safe_name = os.path.basename((filename or "").replace("\\", "/")).strip() or "bundle.ootw"

        self.root.mkdir(parents=True, exist_ok=True)
        self.cleanup_stale()

        upload_id = secrets.token_hex(16)
        part_path, meta_path = self._paths(upload_id)
        part_path.write_bytes(b"")
        meta: dict[str, Any] = {
            "upload_id": upload_id,
            "filename": safe_name,
            "total_size": int(total_size),
            "chunk_size": chosen_chunk,
            "received": 0,
            "created_at": time.time(),
        }
        meta_path.write_text(json.dumps(meta, separators=(",", ":")), encoding="utf-8")
        return dict(meta)

    def _load_meta(self, upload_id: str) -> tuple[dict[str, Any], Path, Path]:
        part_path, meta_path = self._paths(upload_id)
        if not meta_path.is_file() or not part_path.is_file():
            raise UploadNotFoundError(f"Upload session not found: {upload_id}")
        try:
            meta = json.loads(meta_path.read_text(encoding="utf-8"))
        except Exception as exc:
            raise UploadNotFoundError(f"Corrupt upload session metadata: {upload_id}") from exc
        if not isinstance(meta, dict):
            raise UploadNotFoundError(f"Invalid upload session metadata: {upload_id}")
        return meta, part_path, meta_path

    def begin_chunk(self, upload_id: str, offset: int) -> tuple[dict[str, Any], Path]:
        if offset < 0:
            raise UploadError("Chunk offset must be >= 0")
        meta, part_path, _meta_path = self._load_meta(upload_id)
        current_size = part_path.stat().st_size
        if offset > current_size:
            raise ChunkOffsetError(current_size)
        return meta, part_path

    def finish_chunk(self, upload_id: str, meta: dict[str, Any], new_size: int) -> dict[str, Any]:
        _part_path, meta_path = self._paths(upload_id)
        updated = dict(meta)
        updated["received"] = int(new_size)
        updated["updated_at"] = time.time()
        meta_path.write_text(json.dumps(updated, separators=(",", ":")), encoding="utf-8")
        return {
            "upload_id": upload_id,
            "received": int(new_size),
            "total_size": int(updated["total_size"]),
        }

    def write_chunk(
        self,
        upload_id: str,
        offset: int,
        data: bytes,
        *,
        max_bytes: int = 0,
    ) -> dict[str, Any]:
        meta, part_path = self.begin_chunk(upload_id, offset)
        end_pos = offset + len(data)
        total_size = int(meta["total_size"])
        if end_pos > total_size:
            raise UploadError(f"Chunk exceeds declared total_size ({end_pos} > {total_size})")
        if max_bytes and end_pos > max_bytes:
            raise UploadTooLargeError(f"Upload exceeds {max_bytes // (1024 * 1024)} MB limit")
        with open(part_path, "r+b") as f:
            f.seek(offset)
            if data:
                f.write(data)
            f.truncate(end_pos)
        return self.finish_chunk(upload_id, meta, end_pos)

    def complete_upload(self, upload_id: str) -> tuple[Path, str]:
        meta, part_path, _meta_path = self._load_meta(upload_id)
        actual_size = part_path.stat().st_size
        total_size = int(meta["total_size"])
        if actual_size != total_size:
            raise UploadError(f"Incomplete upload: received {actual_size} of {total_size} bytes")
        return part_path, str(meta["filename"])

    def cleanup(self, upload_id: str) -> bool:
        try:
            part_path, meta_path = self._paths(upload_id)
        except UploadNotFoundError:
            return False
        existed = False
        for p in (part_path, meta_path):
            try:
                if p.exists():
                    p.unlink()
                    existed = True
            except OSError:
                pass
        return existed


def discover_local_ootw(search_dirs: Iterable[str | Path]) -> list[dict[str, Any]]:
    """Find readable .ootw files in top-level and 1-level subdirectories of search_dirs."""
    seen_roots: set[Path] = set()
    seen_files: set[Path] = set()
    results: list[dict[str, Any]] = []

    def _maybe_add(p: Path) -> None:
        if not p.is_file() or p.suffix.lower() != ".ootw":
            return
        try:
            resolved = p.resolve()
            if resolved in seen_files:
                return
            st = resolved.stat()
        except OSError:
            return
        seen_files.add(resolved)
        results.append(
            {
                "path": str(resolved),
                "name": p.name,
                "size": st.st_size,
                "mtime": int(st.st_mtime),
            }
        )

    for raw_root in search_dirs:
        if not raw_root:
            continue
        root = Path(raw_root)
        if not root.is_dir():
            continue
        try:
            resolved_root = root.resolve()
        except OSError:
            continue
        if resolved_root in seen_roots:
            continue
        seen_roots.add(resolved_root)

        try:
            entries = sorted(resolved_root.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            continue
        for entry in entries:
            if entry.name.startswith("."):
                continue
            if entry.is_file():
                _maybe_add(entry)
            elif entry.is_dir() and not entry.is_symlink():
                try:
                    sub_entries = sorted(entry.iterdir(), key=lambda p: p.name.lower())
                except OSError:
                    continue
                for sub in sub_entries:
                    if sub.name.startswith("."):
                        continue
                    _maybe_add(sub)

    results.sort(key=lambda item: (item["name"].lower(), item["path"]))
    return results


def resolve_local_ootw_path(raw_path: str, allowed_roots: Iterable[str | Path] = ()) -> Path:
    """Validate and resolve a server-local .ootw path, enforcing allowed_roots when non-empty."""
    cleaned = (raw_path or "").strip()
    if not cleaned or "\x00" in cleaned:
        raise OotwError("Please provide a valid server file path to a .ootw bundle")
    resolved = Path(cleaned).expanduser().resolve()
    roots = [Path(r).expanduser().resolve() for r in allowed_roots if str(r).strip()]
    if roots and not any(resolved.is_relative_to(r) for r in roots):
        allowed_str = ", ".join(str(r) for r in roots)
        raise OotwError(f"Path must be inside configured import folders ({allowed_str}): {resolved}")
    if not resolved.is_file():
        raise OotwError(f".ootw file not found on server: {resolved}")
    if resolved.suffix.lower() != ".ootw":
        raise OotwError(f"Expected a .ootw file, got: {resolved.name}")
    return resolved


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


def resolve_romfs_file(romfs_dir: str, rel_path: str) -> Path | None:
    """Resolve rel_path strictly inside romfs_dir, blocking path traversal and symlinks."""
    if not romfs_dir or not rel_path or "\x00" in rel_path:
        return None
    norm = rel_path.replace("\\", "/").lstrip("/")
    if not norm:
        return None
    parts = [p for p in norm.split("/") if p]
    if any(p in (".", "..") for p in parts):
        return None

    root_path = Path(romfs_dir).resolve()
    if not root_path.is_dir():
        return None

    candidate = root_path.joinpath(*parts)
    try:
        resolved = candidate.resolve()
    except OSError:
        return None
    if not resolved.is_file():
        return None
    try:
        resolved.relative_to(root_path)
    except ValueError:
        return None
    return resolved


def parse_make_game_line(line: str) -> dict[str, Any] | None:
    """Parse @@ protocol lines emitted by nx2/make_game.py or wasm/make_wasm_game.py."""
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
    if tag == "check":
        sub = rest.split(" ", 1)
        return {"event": "check", "ok": sub[0] == "ok", "message": sub[1] if len(sub) > 1 else ""}
    if tag == "done":
        return {"event": "done", "folder": rest}
    if tag == "error":
        return {"event": "error", "message": rest}
    return {"event": tag, "raw": rest}


@dataclass
class BuildState:
    status: str = "idle"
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


class WasmBuildManager:
    """Manages dump verification, Emscripten WASM builds, and built bundle inspection."""

    def __init__(
        self,
        config: ServerConfig,
        on_event: Callable[[dict[str, Any]], Awaitable[None]] | None = None,
    ):
        self.config = config
        self._on_event = on_event
        self.build_state = BuildState()
        self._build_proc: asyncio.subprocess.Process | None = None
        self._installing: bool = False
        self._logs: deque[str] = deque(maxlen=600)
        self._lock = asyncio.Lock()
        self._emcc_version_cache: str | None = None

    def _append_log(self, line: str) -> None:
        self._logs.append(line.rstrip("\r\n"))

    async def _emit(self, payload: dict[str, Any]) -> None:
        if self._on_event is not None:
            try:
                await self._on_event(payload)
            except Exception:
                pass

    def recent_logs(self, limit: int = 250) -> list[str]:
        items = list(self._logs)
        return items[-max(1, limit) :]

    def is_build_running(self) -> bool:
        return self._build_proc is not None and self._build_proc.returncode is None

    def is_installing(self) -> bool:
        return self._installing

    def bundle_artifacts(self) -> dict[str, Any]:
        dist = Path(self.config.dist_dir)
        files: dict[str, int | None] = {}
        for name in ("hookshot.js", "hookshot.wasm", "hookshot.worker.js", "image.bin", "romfs_index.json"):
            p = dist / name
            files[name] = p.stat().st_size if p.is_file() else None
        ready = all(files[n] is not None for n in ("hookshot.js", "hookshot.wasm", "image.bin"))
        meta: dict[str, Any] = {}
        meta_path = dist / "build_meta.json"
        if meta_path.is_file():
            try:
                meta = json.loads(meta_path.read_text(encoding="utf-8"))
            except Exception:
                meta = {}
        romfs = self.romfs_root()
        return {"ready": ready, "romfs_ready": bool(romfs and os.path.isdir(romfs)), "files": files, "meta": meta}

    def romfs_root(self) -> str:
        dist_romfs = os.path.join(self.config.dist_dir, "romfs")
        if os.path.isdir(dist_romfs):
            return dist_romfs
        work_romfs = os.path.join(self.config.work_dir, "dump", "romfs")
        if os.path.isdir(work_romfs):
            return work_romfs
        dump = discover_dump(self.config.dump_dir)
        if dump and dump.romfs:
            return dump.romfs
        return dist_romfs

    def probe_system(self) -> dict[str, Any]:
        if self._emcc_version_cache is None:
            emcc = shutil.which("emcc") or "/emsdk/upstream/emscripten/emcc"
            ver = "unavailable"
            if os.path.isfile(emcc) or shutil.which("emcc"):
                try:
                    res = subprocess.run([emcc, "--version"], capture_output=True, text=True, timeout=5)
                    if res.returncode == 0 and res.stdout:
                        ver = res.stdout.splitlines()[0].strip()
                except (OSError, subprocess.SubprocessError):
                    pass
            self._emcc_version_cache = ver

        disk_free_gb = 0.0
        for p in (self.config.work_dir, self.config.dist_dir, "/"):
            if os.path.exists(p):
                try:
                    disk_free_gb = round(shutil.disk_usage(p).free / (1024 ** 3), 1)
                    break
                except OSError:
                    pass

        return {
            "emcc": self._emcc_version_cache,
            "cpu_count": os.cpu_count() or 1,
            "disk_free_gb": disk_free_gb,
        }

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
                "message": f"No supported dump found in {self.config.dump_dir}. Mount a .nup/.nx file or exefs/ + romfs/.",
            }
        script = os.path.join(self.config.repo_root, "wasm", "make_wasm_game.py")
        cmd = [sys.executable, "-I", script, "--check", *self._dump_args(dump)]
        proc = await asyncio.create_subprocess_exec(
            *cmd,
            cwd=self.config.repo_root,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.STDOUT,
        )
        stdout, _ = await proc.communicate()
        text = stdout.decode("utf-8", errors="replace")
        ok = proc.returncode == 0
        message = ""
        for raw_line in text.splitlines():
            self._append_log(f"[check] {raw_line}")
            parsed = parse_make_game_line(raw_line)
            if parsed and parsed.get("event") == "check":
                ok = bool(parsed["ok"])
                message = str(parsed["message"])
            elif parsed and parsed.get("event") == "error":
                ok = False
                message = str(parsed["message"])
        if not message:
            lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
            message = lines[-1] if lines else ("Dump verified" if ok else "Dump check failed")
        return {"ok": ok, "dump": dump.to_dict(), "message": message}

    async def start_build(
        self,
        language: str | None = None,
        jobs: int | None = None,
        memory_mode: str | None = None,
    ) -> dict[str, Any]:
        async with self._lock:
            if self.is_build_running():
                return {"started": False, "reason": "A WASM build is already in progress"}
            if self._installing:
                return {"started": False, "reason": "An .ootw bundle installation is already in progress"}

            dump = discover_dump(self.config.dump_dir)
            if dump is None:
                return {"started": False, "reason": f"No supported game dump found in {self.config.dump_dir}"}

            os.makedirs(self.config.dist_dir, exist_ok=True)
            os.makedirs(self.config.work_dir, exist_ok=True)

            script = os.path.join(self.config.repo_root, "wasm", "make_wasm_game.py")
            lang = (language or self.config.language or "en-US").strip()
            mode = (memory_mode or self.config.memory_mode or "wasm64").strip().lower()
            if mode not in ("wasm64", "wasm32"):
                mode = "wasm64"
            use_jobs = jobs if (jobs and jobs > 0) else self.config.jobs

            cmd = [
                sys.executable,
                "-I",
                "-u",
                script,
                *self._dump_args(dump),
                "--out",
                self.config.dist_dir,
                "--work",
                self.config.work_dir,
                "--language",
                lang,
                "--memory-mode",
                mode,
            ]
            if use_jobs:
                cmd.extend(["--jobs", str(use_jobs)])

            self.build_state = BuildState(
                status="running",
                stage="starting",
                stage_text="Starting Emscripten WASM build...",
                progress=0.0,
                started_at=time.time(),
            )
            self._append_log(f"[wasm-build] Running: {' '.join(shlex.quote(c) for c in cmd)}")
            self._build_proc = await asyncio.create_subprocess_exec(
                *cmd,
                cwd=self.config.repo_root,
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.STDOUT,
            )
            asyncio.create_task(self._watch_build(self._build_proc))
            return {"started": True, "dump": dump.to_dict(), "language": lang, "memory_mode": mode}

    async def _watch_build(self, proc: asyncio.subprocess.Process) -> None:
        assert proc.stdout is not None
        while True:
            raw = await proc.stdout.readline()
            if not raw:
                break
            line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
            self._append_log(f"[wasm-build] {line}")
            await self._emit({"type": "log", "line": f"[wasm-build] {line}"})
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
        elif rc == 0 and self.bundle_artifacts()["ready"]:
            self.build_state.status = "done"
            self.build_state.progress = 1.0
            self.build_state.stage = "done"
            self.build_state.stage_text = "WASM build ready"
        else:
            self.build_state.status = "error"
            if not self.build_state.error:
                self.build_state.error = f"Builder exited with code {rc}"
        await self._emit({"type": "build", "build": self.build_state.to_dict()})

    async def install_ootw(self, archive_path: str | Path, filename: str = "bundle.ootw") -> dict[str, Any]:
        """Verify and extract an uploaded LZMA .ootw bundle into dist_dir."""
        async with self._lock:
            if self.is_build_running():
                return {"ok": False, "error": "Cannot install .ootw bundle while a WASM build is running"}
            if self._installing:
                return {"ok": False, "error": "Another .ootw bundle installation is already in progress"}

            self._installing = True
            started_at = time.time()
            self.build_state = BuildState(
                status="running",
                stage="unpack",
                stage_text=f"Decompressing {filename}...",
                progress=0.5,
                started_at=started_at,
            )
            self._append_log(f"[ootw] Installing uploaded bundle {filename}...")
            await self._emit({"type": "log", "line": f"[ootw] Installing uploaded bundle {filename}..."})
            await self._emit({"type": "build", "build": self.build_state.to_dict()})

            try:
                os.makedirs(self.config.dist_dir, exist_ok=True)
                res = await asyncio.to_thread(
                    unpack_ootw,
                    archive_path,
                    self.config.dist_dir,
                    bundle_filename=filename,
                )
                self.build_state.finished_at = time.time()
                self.build_state.status = "done"
                self.build_state.stage = "done"
                self.build_state.progress = 1.0
                self.build_state.stage_text = f"Installed {filename}"
                file_count = res.get("file_count", len(res.get("files", ())))
                msg = (
                    f"[ootw] Installed {filename} "
                    f"({file_count} file(s), {res['extracted_bytes'] / (1024 * 1024):.1f} MB extracted)"
                )
                self._append_log(msg)
                await self._emit({"type": "log", "line": msg})
                await self._emit({"type": "build", "build": self.build_state.to_dict()})
                await self._emit({"type": "status", "status": await self.get_status()})
                return res
            except OotwError as exc:
                self.build_state.finished_at = time.time()
                self.build_state.status = "error"
                self.build_state.error = str(exc)
                self._append_log(f"[ootw] Install failed: {exc}")
                await self._emit({"type": "log", "line": f"[ootw] Install failed: {exc}"})
                await self._emit({"type": "build", "build": self.build_state.to_dict()})
                return {"ok": False, "error": str(exc)}
            except Exception as exc:
                self.build_state.finished_at = time.time()
                self.build_state.status = "error"
                self.build_state.error = str(exc)
                self._append_log(f"[ootw] Unexpected error: {exc}")
                await self._emit({"type": "log", "line": f"[ootw] Unexpected error: {exc}"})
                await self._emit({"type": "build", "build": self.build_state.to_dict()})
                return {"ok": False, "error": str(exc)}
            finally:
                self._installing = False

    def local_ootw_search_dirs(self) -> list[str]:
        if self.config.import_dirs:
            return list(self.config.import_dirs)
        return [self.config.dump_dir, self.config.work_dir, self.config.dist_dir]

    def list_local_ootw(self) -> list[dict[str, Any]]:
        return discover_local_ootw(self.local_ootw_search_dirs())

    async def import_local_ootw(self, raw_path: str) -> dict[str, Any]:
        try:
            resolved = resolve_local_ootw_path(raw_path, self.config.import_dirs)
        except OotwError as exc:
            return {"ok": False, "error": str(exc)}
        self._append_log(f"[ootw] Importing local bundle {resolved}...")
        await self._emit({"type": "log", "line": f"[ootw] Importing local bundle {resolved}..."})
        return await self.install_ootw(resolved, filename=resolved.name)

    async def cancel_build(self) -> dict[str, Any]:
        proc = self._build_proc
        if not proc or proc.returncode is not None:
            return {"cancelled": False, "reason": "No WASM build is currently running"}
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

    async def get_status(self) -> dict[str, Any]:
        dump = discover_dump(self.config.dump_dir)
        return {
            "bundle": self.bundle_artifacts(),
            "dump": dump.to_dict() if dump else None,
            "build": self.build_state.to_dict(),
            "system": self.probe_system(),
            "defaults": {
                "memory_mode": self.config.memory_mode,
                "language": self.config.language,
            },
        }
