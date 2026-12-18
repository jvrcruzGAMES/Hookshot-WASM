"""Pack and unpack LZMA-compressed Hookshot WebAssembly bundles (.ootw).

Archive format (.ootw):
  - Standard XZ/LZMA2 compressed TAR stream.
  - First member: manifest.json (JSON metadata + SHA-256 digests).
  - Top-level runtime files: hookshot.js, hookshot.wasm, image.bin,
    and optional hookshot.worker.js, romfs_index.json, build_meta.json, language.txt.
  - Optional romfs/ tree when packed with --include-romfs.

CLI usage:
    python -I wasm/ootw.py pack --dist <dir> --out <bundle.ootw> [--include-romfs] [--preset 6]
    python -I wasm/ootw.py unpack --bundle <bundle.ootw> --dist <dir>
    python -I wasm/ootw.py inspect --bundle <bundle.ootw>
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import io
import json
import lzma
import os
from pathlib import Path
import shutil
import sys
import tarfile
import tempfile
from typing import Any, Callable

REQUIRED_FILES = ("hookshot.js", "hookshot.wasm", "image.bin")
OPTIONAL_TOP_FILES = ("hookshot.worker.js", "romfs_index.json", "build_meta.json", "language.txt")
ALLOWED_TOP_FILES = ("manifest.json",) + REQUIRED_FILES + OPTIONAL_TOP_FILES
ALLOWED_TOP_SET = set(ALLOWED_TOP_FILES)
MAX_MEMBERS = 200_000
CHUNK_SIZE = 1024 * 1024


class OotwError(RuntimeError):
    """Raised when packing, validating, or unpacking an .ootw bundle fails."""


def _utc_now_iso() -> str:
    return datetime.now(timezone.utc).replace(microsecond=0).isoformat().replace("+00:00", "Z")


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(CHUNK_SIZE)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


class _ProgressReader:
    """File-like wrapper that reports read bytes for smooth compression progress."""

    def __init__(self, stream: Any, on_bytes: Callable[[int], None]):
        self._stream = stream
        self._on_bytes = on_bytes

    def read(self, size: int = -1) -> bytes:
        data = self._stream.read(size)
        if data:
            self._on_bytes(len(data))
        return data


def _collect_pack_entries(dist: Path, include_romfs: bool) -> list[tuple[str, Path]]:
    for req in REQUIRED_FILES:
        if not (dist / req).is_file():
            raise OotwError(f"Missing required WASM artifact in {dist}: {req}")

    entries: list[tuple[str, Path]] = []
    for name in REQUIRED_FILES + OPTIONAL_TOP_FILES:
        p = dist / name
        if p.is_file() and not p.is_symlink():
            entries.append((name, p))

    if include_romfs:
        romfs_dir = dist / "romfs"
        if not romfs_dir.is_dir():
            raise OotwError(f"--include-romfs requested, but {romfs_dir} does not exist")
        real_romfs = romfs_dir.resolve()
        romfs_files: list[tuple[str, Path]] = []
        for dirpath, _dirnames, filenames in os.walk(real_romfs):
            for fname in sorted(filenames):
                full = Path(dirpath) / fname
                if full.is_symlink() or not full.is_file():
                    continue
                rel = "romfs/" + full.relative_to(real_romfs).as_posix()
                romfs_files.append((rel, full))
        romfs_files.sort(key=lambda item: item[0])
        entries.extend(romfs_files)

    return entries


def pack_ootw(
    dist_dir: str | Path,
    out_path: str | Path,
    *,
    include_romfs: bool = False,
    lzma_preset: int = 6,
    on_progress: Callable[[float], None] | None = None,
) -> dict[str, Any]:
    """Package WASM build outputs in dist_dir into an LZMA-compressed .ootw bundle."""
    dist = Path(dist_dir).resolve()
    out = Path(out_path).resolve()
    if not dist.is_dir():
        raise OotwError(f"Distribution directory does not exist: {dist}")

    entries = _collect_pack_entries(dist, include_romfs=include_romfs)

    meta: dict[str, Any] = {}
    meta_file = dist / "build_meta.json"
    if meta_file.is_file():
        try:
            parsed = json.loads(meta_file.read_text(encoding="utf-8"))
            if isinstance(parsed, dict):
                meta = parsed
        except Exception:
            meta = {}

    language = str(meta.get("language") or "").strip()
    if not language and (dist / "language.txt").is_file():
        language = (dist / "language.txt").read_text(encoding="utf-8").strip()
    if not language:
        language = "en-US"

    memory_mode = str(meta.get("memory_mode") or "wasm64").strip().lower()
    romfs_files_count = int(meta.get("romfs_files") or 0)
    if romfs_files_count == 0 and (dist / "romfs_index.json").is_file():
        try:
            idx = json.loads((dist / "romfs_index.json").read_text(encoding="utf-8"))
            if isinstance(idx, dict):
                romfs_files_count = len(idx)
        except Exception:
            pass

    file_records: dict[str, dict[str, Any]] = {}
    total_input_bytes = 0
    for arcname, src in entries:
        size = src.stat().st_size
        total_input_bytes += size
        file_records[arcname] = {
            "size": size,
            "sha256": _sha256_file(src),
        }

    manifest: dict[str, Any] = {
        "format": "ootw",
        "version": 1,
        "compression": "lzma",
        "memory_mode": memory_mode,
        "language": language,
        "includes_romfs": bool(include_romfs),
        "romfs_files": romfs_files_count,
        "created_at": _utc_now_iso(),
        "files": file_records,
    }
    manifest_bytes = json.dumps(manifest, indent=2, sort_keys=False).encode("utf-8")

    out.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out.with_name(f".{out.name}.{os.getpid()}.tmp")
    preset = max(0, min(9, int(lzma_preset)))

    processed = 0
    total_for_progress = max(1, total_input_bytes)

    def _report_bytes(n: int) -> None:
        nonlocal processed
        processed += n
        if on_progress is not None:
            on_progress(min(1.0, processed / total_for_progress))

    try:
        if on_progress is not None:
            on_progress(0.0)
        with lzma.open(tmp_path, mode="wb", format=lzma.FORMAT_XZ, preset=preset) as xz_f:
            with tarfile.open(fileobj=xz_f, mode="w") as tf:
                minfo = tarfile.TarInfo("manifest.json")
                minfo.size = len(manifest_bytes)
                minfo.mode = 0o644
                minfo.mtime = 0
                minfo.uid = 0
                minfo.gid = 0
                minfo.uname = ""
                minfo.gname = ""
                tf.addfile(minfo, io.BytesIO(manifest_bytes))

                for arcname, src in entries:
                    st = src.stat()
                    tinfo = tarfile.TarInfo(arcname)
                    tinfo.size = st.st_size
                    tinfo.mode = 0o644
                    tinfo.mtime = 0
                    tinfo.uid = 0
                    tinfo.gid = 0
                    tinfo.uname = ""
                    tinfo.gname = ""
                    with open(src, "rb") as src_f:
                        reader = _ProgressReader(src_f, _report_bytes)
                        tf.addfile(tinfo, reader)  # type: ignore[arg-type]

        os.replace(tmp_path, out)
        if on_progress is not None:
            on_progress(1.0)
    except Exception as exc:
        try:
            if tmp_path.exists():
                tmp_path.unlink()
        except OSError:
            pass
        if isinstance(exc, OotwError):
            raise
        raise OotwError(f"Failed to pack .ootw bundle: {exc}") from exc

    result = dict(manifest)
    result["archive_size"] = out.stat().st_size
    result["output_path"] = str(out)
    return result


def _validate_member_path(name: str, is_dir: bool) -> list[str]:
    if not name or "\x00" in name or "\\" in name:
        raise OotwError(f"Unsafe member path in .ootw archive: {name!r}")
    if name.startswith("/") or (len(name) >= 2 and name[1] == ":"):
        raise OotwError(f"Absolute member path not allowed in .ootw archive: {name!r}")

    norm = name.rstrip("/") if is_dir else name
    parts = norm.split("/")
    if not parts or any(p in ("", ".", "..") for p in parts):
        raise OotwError(f"Invalid member path in .ootw archive: {name!r}")

    if is_dir:
        if parts[0] != "romfs":
            raise OotwError(f"Disallowed directory in .ootw archive: {name!r}")
        return parts

    if len(parts) == 1:
        if parts[0] not in ALLOWED_TOP_SET:
            raise OotwError(f"Disallowed file in .ootw archive: {parts[0]!r}")
        return parts

    if parts[0] == "romfs":
        return parts

    raise OotwError(f"Disallowed nested path in .ootw archive: {name!r}")


def _remove_path(p: Path) -> None:
    if p.is_symlink() or p.is_file():
        p.unlink()
    elif p.is_dir():
        shutil.rmtree(p)


def unpack_ootw(
    archive_path: str | Path,
    dist_dir: str | Path,
    *,
    bundle_filename: str | None = None,
) -> dict[str, Any]:
    """Validate, verify SHA-256 digests, and atomically extract an .ootw bundle into dist_dir."""
    archive = Path(archive_path)
    dist = Path(dist_dir).resolve()
    if not archive.is_file():
        raise OotwError(f"Archive file does not exist: {archive}")

    dist.mkdir(parents=True, exist_ok=True)
    stage_dir = Path(tempfile.mkdtemp(prefix=".ootw_stage_", dir=str(dist.parent)))
    extracted_digests: dict[str, tuple[int, str]] = {}
    has_romfs = False
    total_extracted_bytes = 0

    try:
        try:
            with tarfile.open(archive, mode="r:xz") as tf:
                member_count = 0
                for member in tf:
                    member_count += 1
                    if member_count > MAX_MEMBERS:
                        raise OotwError(f".ootw archive exceeds {MAX_MEMBERS} members")

                    if member.issym() or member.islnk() or member.ischr() or member.isblk() or member.isfifo() or member.isdev():
                        raise OotwError(f"Special file/link member not allowed in .ootw archive: {member.name!r}")

                    if member.isdir():
                        parts = _validate_member_path(member.name, is_dir=True)
                        (stage_dir.joinpath(*parts)).mkdir(parents=True, exist_ok=True)
                        has_romfs = True
                        continue

                    if not member.isreg():
                        raise OotwError(f"Unsupported archive entry type for {member.name!r}")

                    parts = _validate_member_path(member.name, is_dir=False)
                    rel_key = "/".join(parts)
                    if parts[0] == "romfs":
                        has_romfs = True

                    dest = stage_dir.joinpath(*parts)
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    src_f = tf.extractfile(member)
                    if src_f is None:
                        raise OotwError(f"Failed to read member {rel_key} from archive")

                    h = hashlib.sha256()
                    size = 0
                    with src_f, open(dest, "wb") as out_f:
                        while True:
                            chunk = src_f.read(CHUNK_SIZE)
                            if not chunk:
                                break
                            out_f.write(chunk)
                            h.update(chunk)
                            size += len(chunk)

                    if size != member.size:
                        raise OotwError(f"Truncated member in .ootw archive: {rel_key}")

                    extracted_digests[rel_key] = (size, h.hexdigest())
                    total_extracted_bytes += size
        except (tarfile.TarError, lzma.LZMAError, EOFError, OSError) as exc:
            raise OotwError(f"Invalid or corrupted LZMA .ootw archive: {exc}") from exc

        manifest_path = stage_dir / "manifest.json"
        if not manifest_path.is_file():
            raise OotwError(".ootw archive is missing manifest.json")
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except Exception as exc:
            raise OotwError(f"Invalid manifest.json in .ootw archive: {exc}") from exc

        if not isinstance(manifest, dict):
            raise OotwError("manifest.json must be a JSON object")
        if manifest.get("format") != "ootw" or manifest.get("version") != 1:
            raise OotwError(f"Unsupported .ootw manifest format/version: {manifest.get('format')!r} v{manifest.get('version')!r}")

        for req in REQUIRED_FILES:
            if req not in extracted_digests:
                raise OotwError(f".ootw bundle is missing required file: {req}")

        manifest_files = manifest.get("files")
        if not isinstance(manifest_files, dict):
            raise OotwError("manifest.json is missing 'files' digest map")

        for rel_key, (size, digest) in extracted_digests.items():
            if rel_key == "manifest.json":
                continue
            expected = manifest_files.get(rel_key)
            if isinstance(expected, dict):
                exp_sha = expected.get("sha256")
                exp_size = expected.get("size")
                if exp_size is not None and int(exp_size) != size:
                    raise OotwError(f"Size mismatch for {rel_key}: expected {exp_size}, got {size}")
                if exp_sha and str(exp_sha).lower() != digest.lower():
                    raise OotwError(f"SHA-256 verification failed for {rel_key}")

        # Move top-level artifacts into dist_dir atomically
        for name in REQUIRED_FILES + OPTIONAL_TOP_FILES:
            staged_file = stage_dir / name
            target_file = dist / name
            if staged_file.is_file():
                os.replace(staged_file, target_file)
            elif name == "hookshot.worker.js" and target_file.exists():
                _remove_path(target_file)

        # Swap staged romfs only if included in bundle; otherwise keep existing dist_dir/romfs
        staged_romfs = stage_dir / "romfs"
        if has_romfs and staged_romfs.is_dir():
            target_romfs = dist / "romfs"
            backup_romfs = stage_dir / "_old_romfs"
            if target_romfs.is_symlink():
                target_romfs.unlink()
            elif target_romfs.exists():
                os.replace(target_romfs, backup_romfs)
            os.replace(staged_romfs, target_romfs)
            if backup_romfs.exists():
                _remove_path(backup_romfs)

        # Merge/write build_meta.json recording upload source
        merged_meta: dict[str, Any] = {}
        meta_path = dist / "build_meta.json"
        if meta_path.is_file():
            try:
                old_meta = json.loads(meta_path.read_text(encoding="utf-8"))
                if isinstance(old_meta, dict):
                    merged_meta.update(old_meta)
            except Exception:
                pass
        if manifest.get("memory_mode"):
            merged_meta["memory_mode"] = manifest["memory_mode"]
        if manifest.get("language"):
            merged_meta["language"] = manifest["language"]
        if manifest.get("romfs_files") is not None:
            merged_meta["romfs_files"] = manifest["romfs_files"]
        merged_meta["includes_romfs"] = bool(has_romfs)
        merged_meta["source"] = "ootw-upload"
        merged_meta["bundle_filename"] = bundle_filename or archive.name
        merged_meta["installed_at"] = _utc_now_iso()
        meta_path.write_text(json.dumps(merged_meta, separators=(",", ":")), encoding="utf-8")

        return {
            "ok": True,
            "manifest": manifest,
            "meta": merged_meta,
            "files": sorted(k for k in extracted_digests if k != "manifest.json"),
            "extracted_bytes": total_extracted_bytes,
            "includes_romfs": bool(has_romfs),
        }
    finally:
        shutil.rmtree(stage_dir, ignore_errors=True)


def inspect_ootw(archive_path: str | Path) -> dict[str, Any]:
    """Read manifest.json and member list from an .ootw bundle without extracting files."""
    archive = Path(archive_path)
    if not archive.is_file():
        raise OotwError(f"Archive file does not exist: {archive}")
    try:
        with tarfile.open(archive, mode="r:xz") as tf:
            manifest_data: dict[str, Any] | None = None
            members: list[dict[str, Any]] = []
            for m in tf:
                members.append({"name": m.name, "size": m.size, "type": "dir" if m.isdir() else "file"})
                if m.name == "manifest.json" and m.isreg():
                    f = tf.extractfile(m)
                    if f is not None:
                        with f:
                            manifest_data = json.loads(f.read().decode("utf-8"))
            if manifest_data is None:
                raise OotwError(".ootw archive is missing manifest.json")
            return {
                "archive_size": archive.stat().st_size,
                "manifest": manifest_data,
                "member_count": len(members),
            }
    except (tarfile.TarError, lzma.LZMAError, EOFError, OSError, json.JSONDecodeError) as exc:
        raise OotwError(f"Failed to inspect .ootw archive: {exc}") from exc


def main() -> int:
    p = argparse.ArgumentParser(description="Pack, unpack, or inspect Hookshot .ootw LZMA bundles")
    sub = p.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("pack", help="Create an .ootw bundle from a WASM dist folder")
    sp.add_argument("--dist", required=True)
    sp.add_argument("--out", required=True)
    sp.add_argument("--include-romfs", action="store_true")
    sp.add_argument("--preset", type=int, default=6)

    su = sub.add_parser("unpack", help="Verify and extract an .ootw bundle into a dist folder")
    su.add_argument("--bundle", required=True)
    su.add_argument("--dist", required=True)

    si = sub.add_parser("inspect", help="Print manifest details from an .ootw bundle")
    si.add_argument("--bundle", required=True)

    a = p.parse_args()
    try:
        if a.cmd == "pack":
            res = pack_ootw(a.dist, a.out, include_romfs=a.include_romfs, lzma_preset=a.preset)
        elif a.cmd == "unpack":
            res = unpack_ootw(a.bundle, a.dist)
        else:
            res = inspect_ootw(a.bundle)
        print(json.dumps(res, indent=2))
        return 0
    except OotwError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
