"""Pack and unpack Zstandard/LZMA-compressed Hookshot WebAssembly bundles (.ootw).

Archive format (.ootw):
  - Zstandard-compressed TAR stream (default, compression level 19) or legacy XZ/LZMA2 TAR stream.
  - First member: manifest.json (JSON metadata + SHA-256 digests).
  - Top-level runtime files: hookshot.js, hookshot.wasm, image.bin,
    and optional hookshot.worker.js, romfs_index.json, build_meta.json,
    language.txt, teleport_places.bin.
  - Data directories: romfs/ (included by default) and optional texts/, prompts/, wheel/, mods/.

CLI usage:
    python -I wasm/ootw.py pack --dist <dir> --out <bundle.ootw> [--no-romfs] [--level 19]
    python -I wasm/ootw.py unpack --bundle <bundle.ootw> --dist <dir>
    python -I wasm/ootw.py inspect --bundle <bundle.ootw>
"""

from __future__ import annotations

import argparse
from contextlib import contextmanager
from datetime import datetime, timezone
import errno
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
from typing import Any, Callable, Iterator

try:
    from compression import zstd as _stdlib_zstd  # Python 3.14+
except ImportError:
    _stdlib_zstd = None  # type: ignore[assignment]

try:
    import zstandard as _zstandard  # Fallback for Python < 3.14 / Docker
except ImportError:
    _zstandard = None  # type: ignore[assignment]

_ZSTD_ERRORS: tuple[type[BaseException], ...] = tuple(
    err
    for err in (
        getattr(_stdlib_zstd, "ZstdError", None),
        getattr(_zstandard, "ZstdError", None),
    )
    if err is not None
)

ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"
XZ_MAGIC = b"\xfd7zXZ\x00"
DEFAULT_ZSTD_LEVEL = 19

REQUIRED_FILES = ("hookshot.js", "hookshot.wasm", "image.bin")
DATA_TOP_FILES = ("romfs_index.json", "teleport_places.bin")
COMPILED_ONLY_TOP_FILES = ("hookshot.worker.js", "build_meta.json", "language.txt")
OPTIONAL_TOP_FILES = (
    "hookshot.worker.js",
    "romfs_index.json",
    "build_meta.json",
    "language.txt",
    "teleport_places.bin",
)
ALLOWED_TOP_FILES = ("manifest.json",) + REQUIRED_FILES + OPTIONAL_TOP_FILES
ALLOWED_TOP_SET = set(ALLOWED_TOP_FILES)
ALLOWED_DATA_DIRS = ("romfs", "texts", "prompts", "wheel", "mods")
ALLOWED_DATA_DIR_SET = set(ALLOWED_DATA_DIRS)
MAX_MEMBERS = 1_000_000
CHUNK_SIZE = 1024 * 1024


class OotwError(RuntimeError):
    """Raised when packing, validating, or unpacking an .ootw bundle fails."""


def _utc_now_iso() -> str:
    return datetime.now(timezone.utc).replace(microsecond=0).isoformat().replace("+00:00", "Z")


def _sha256_file(path: Path, on_bytes: Callable[[int], None] | None = None) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(CHUNK_SIZE)
            if not chunk:
                break
            h.update(chunk)
            if on_bytes is not None:
                on_bytes(len(chunk))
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


def _default_zstd_threads(level: int) -> int:
    cores = os.cpu_count() or 1
    # Cap workers at level >= 20 to avoid multi-GB encoder memory blowups on many-core CPUs
    return max(1, min(cores, 8 if level >= 20 else 16))


@contextmanager
def _open_zstd_writer(path: Path, level: int, threads: int | None = None) -> Iterator[Any]:
    workers = max(1, int(threads)) if threads and threads > 0 else _default_zstd_threads(level)
    if _stdlib_zstd is not None:
        opts = {
            _stdlib_zstd.CompressionParameter.compression_level: level,
            _stdlib_zstd.CompressionParameter.nb_workers: workers,
        }
        with _stdlib_zstd.ZstdFile(path, mode="wb", options=opts) as zf:
            yield zf
        return
    if _zstandard is not None:
        cctx = _zstandard.ZstdCompressor(level=level, threads=workers)
        with open(path, "wb") as raw_f:
            with cctx.stream_writer(raw_f, closefd=False) as zw:
                yield zw
        return
    raise OotwError("Zstandard support unavailable: install 'zstandard' or use Python 3.14+")


@contextmanager
def _open_zstd_reader(path: Path) -> Iterator[Any]:
    if _stdlib_zstd is not None:
        opts = {_stdlib_zstd.DecompressionParameter.window_log_max: 31}
        with _stdlib_zstd.ZstdFile(path, mode="rb", options=opts) as zf:
            yield zf
        return
    if _zstandard is not None:
        dctx = _zstandard.ZstdDecompressor(max_window_size=2**31)
        with open(path, "rb") as raw_f:
            with dctx.stream_reader(raw_f, closefd=False) as zr:
                yield zr
        return
    raise OotwError("Zstandard support unavailable: install 'zstandard' or use Python 3.14+")


def _detect_compression(archive: Path) -> str:
    try:
        with open(archive, "rb") as f:
            head = f.read(6)
    except OSError as exc:
        raise OotwError(f"Failed to read .ootw archive header: {exc}") from exc
    if head.startswith(ZSTD_MAGIC):
        return "zstd"
    if head.startswith(XZ_MAGIC):
        return "lzma"
    raise OotwError("Invalid or unsupported .ootw archive (expected Zstandard or LZMA stream)")


@contextmanager
def _open_archive_tar(archive: Path) -> Iterator[tuple[str, tarfile.TarFile]]:
    comp = _detect_compression(archive)
    if comp == "zstd":
        with _open_zstd_reader(archive) as zr:
            with tarfile.open(fileobj=zr, mode="r|", bufsize=CHUNK_SIZE) as tf:
                yield comp, tf
        return
    with tarfile.open(archive, mode="r:xz") as tf:
        yield comp, tf


def _walk_subdir(subdir: Path, arc_prefix: str) -> list[tuple[str, Path]]:
    real_dir = subdir.resolve()
    items: list[tuple[str, Path]] = []
    for dirpath, dirnames, filenames in os.walk(real_dir):
        dirnames.sort()
        for fname in sorted(filenames):
            full = Path(dirpath) / fname
            if full.is_symlink() or not full.is_file():
                continue
            rel = f"{arc_prefix}/{full.relative_to(real_dir).as_posix()}"
            items.append((rel, full))
    items.sort(key=lambda item: item[0])
    return items


def _collect_pack_entries(
    dist: Path,
    include_romfs: bool,
    romfs_dir: Path | None = None,
    include_data: bool = True,
) -> list[tuple[str, Path]]:
    for req in REQUIRED_FILES:
        if not (dist / req).is_file():
            raise OotwError(f"Missing required WASM artifact in {dist}: {req}")

    entries: list[tuple[str, Path]] = []
    top_names = REQUIRED_FILES + (OPTIONAL_TOP_FILES if include_data else COMPILED_ONLY_TOP_FILES)
    for name in top_names:
        p = dist / name
        if p.is_file() and not p.is_symlink():
            entries.append((name, p))

    if include_data:
        for dname in ALLOWED_DATA_DIRS:
            if dname == "romfs":
                continue
            sub = dist / dname
            if sub.is_dir():
                entries.extend(_walk_subdir(sub, dname))

    if include_romfs and include_data:
        romfs_src = Path(romfs_dir) if romfs_dir is not None else (dist / "romfs")
        if not romfs_src.is_dir():
            raise OotwError(f"RomFS requested in .ootw, but {romfs_src} does not exist")
        entries.extend(_walk_subdir(romfs_src, "romfs"))

    return entries


def pack_ootw(
    dist_dir: str | Path,
    out_path: str | Path,
    *,
    include_romfs: bool = True,
    include_data: bool = True,
    romfs_dir: str | Path | None = None,
    compression: str = "zstd",
    zstd_level: int = DEFAULT_ZSTD_LEVEL,
    zstd_threads: int | None = None,
    lzma_preset: int | None = None,
    on_progress: Callable[[float], None] | None = None,
) -> dict[str, Any]:
    """Package WASM build outputs (and optionally game data/RomFS) into an .ootw bundle."""
    dist = Path(dist_dir).resolve()
    out = Path(out_path).resolve()
    if not dist.is_dir():
        raise OotwError(f"Distribution directory does not exist: {dist}")

    comp = compression.strip().lower()
    if comp not in ("zstd", "lzma"):
        raise OotwError(f"Unsupported .ootw compression method: {compression!r}")
    if comp == "zstd":
        level = max(1, min(22, int(zstd_level)))
    else:
        level = max(0, min(9, int(6 if lzma_preset is None else lzma_preset)))

    effective_romfs = bool(include_romfs and include_data)
    entries = _collect_pack_entries(
        dist,
        include_romfs=effective_romfs,
        romfs_dir=Path(romfs_dir).resolve() if romfs_dir is not None else None,
        include_data=bool(include_data),
    )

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

    entry_sizes: list[tuple[str, Path, int]] = []
    total_input_bytes = 0
    romfs_packed_count = 0
    for arcname, src in entries:
        size = src.stat().st_size
        total_input_bytes += size
        if arcname.startswith("romfs/"):
            romfs_packed_count += 1
        entry_sizes.append((arcname, src, size))

    romfs_files_count = romfs_packed_count if include_romfs else int(meta.get("romfs_files") or 0)
    if romfs_files_count == 0 and (dist / "romfs_index.json").is_file():
        try:
            idx = json.loads((dist / "romfs_index.json").read_text(encoding="utf-8"))
            if isinstance(idx, dict):
                romfs_files_count = len(idx)
        except Exception:
            pass

    total_for_progress = max(1, total_input_bytes)
    hashed_bytes = 0
    last_reported = -1.0

    def _emit_progress(frac: float) -> None:
        nonlocal last_reported
        if on_progress is None:
            return
        clamped = max(0.0, min(1.0, frac))
        if clamped < last_reported:
            clamped = last_reported
        last_reported = clamped
        on_progress(clamped)

    _emit_progress(0.0)

    def _on_hash_bytes(n: int) -> None:
        nonlocal hashed_bytes
        hashed_bytes += n
        _emit_progress(0.15 * min(1.0, hashed_bytes / total_for_progress))

    file_records: dict[str, dict[str, Any]] = {}
    for arcname, src, size in entry_sizes:
        file_records[arcname] = {
            "size": size,
            "sha256": _sha256_file(src, on_bytes=_on_hash_bytes),
        }

    manifest: dict[str, Any] = {
        "format": "ootw",
        "version": 1,
        "compression": comp,
        "compression_level": level,
        "memory_mode": memory_mode,
        "language": language,
        "includes_romfs": effective_romfs,
        "compiled_only": not bool(include_data),
        "romfs_files": romfs_files_count,
        "created_at": _utc_now_iso(),
        "files": file_records,
    }
    manifest_bytes = json.dumps(manifest, indent=2, sort_keys=False).encode("utf-8")

    out.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out.with_name(f".{out.name}.{os.getpid()}.tmp")

    processed = 0

    def _report_pack_bytes(n: int) -> None:
        nonlocal processed
        processed += n
        _emit_progress(0.15 + 0.85 * min(1.0, processed / total_for_progress))

    def _write_tar_stream(tf: tarfile.TarFile) -> None:
        minfo = tarfile.TarInfo("manifest.json")
        minfo.size = len(manifest_bytes)
        minfo.mode = 0o644
        minfo.mtime = 0
        minfo.uid = 0
        minfo.gid = 0
        minfo.uname = ""
        minfo.gname = ""
        tf.addfile(minfo, io.BytesIO(manifest_bytes))

        for arcname, src, size in entry_sizes:
            tinfo = tarfile.TarInfo(arcname)
            tinfo.size = size
            tinfo.mode = 0o644
            tinfo.mtime = 0
            tinfo.uid = 0
            tinfo.gid = 0
            tinfo.uname = ""
            tinfo.gname = ""
            with open(src, "rb") as src_f:
                reader = _ProgressReader(src_f, _report_pack_bytes)
                tf.addfile(tinfo, reader)  # type: ignore[arg-type]

    try:
        if comp == "zstd":
            with _open_zstd_writer(tmp_path, level=level, threads=zstd_threads) as zf:
                with tarfile.open(fileobj=zf, mode="w|", bufsize=CHUNK_SIZE) as tf:
                    _write_tar_stream(tf)
        else:
            with lzma.open(tmp_path, mode="wb", format=lzma.FORMAT_XZ, preset=level) as xz_f:
                with tarfile.open(fileobj=xz_f, mode="w") as tf:
                    _write_tar_stream(tf)

        os.replace(tmp_path, out)
        _emit_progress(1.0)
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
    result["file_count"] = len(file_records)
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
        if parts[0] not in ALLOWED_DATA_DIR_SET:
            raise OotwError(f"Disallowed directory in .ootw archive: {name!r}")
        return parts

    if len(parts) == 1:
        if parts[0] not in ALLOWED_TOP_SET:
            raise OotwError(f"Disallowed file in .ootw archive: {parts[0]!r}")
        return parts

    if parts[0] in ALLOWED_DATA_DIR_SET:
        return parts

    raise OotwError(f"Disallowed nested path in .ootw archive: {name!r}")


def _remove_path(p: Path) -> None:
    if p.is_symlink() or p.is_file():
        p.unlink()
    elif p.is_dir():
        shutil.rmtree(p)


def _replace_path(src: Path, dst: Path) -> None:
    """Replace dst with src, falling back to same-filesystem copy/move on EXDEV."""
    try:
        os.replace(src, dst)
        return
    except OSError as exc:
        if exc.errno != errno.EXDEV:
            raise

    if src.is_dir():
        if dst.is_symlink() or dst.exists():
            _remove_path(dst)
        shutil.move(str(src), str(dst))
        return

    tmp = dst.with_name(f".{dst.name}.{os.getpid()}.tmp")
    try:
        shutil.copy2(src, tmp)
        os.replace(tmp, dst)
    except BaseException:
        try:
            if tmp.exists():
                tmp.unlink()
        except OSError:
            pass
        raise
    src.unlink()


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
    stage_dir = Path(tempfile.mkdtemp(prefix=".ootw_stage_", dir=str(dist)))
    extracted_digests: dict[str, tuple[int, str]] = {}
    included_dirs: set[str] = set()
    total_extracted_bytes = 0
    detected_comp = "zstd"

    try:
        try:
            with _open_archive_tar(archive) as (comp, tf):
                detected_comp = comp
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
                        included_dirs.add(parts[0])
                        continue

                    if not member.isreg():
                        raise OotwError(f"Unsupported archive entry type for {member.name!r}")

                    parts = _validate_member_path(member.name, is_dir=False)
                    rel_key = "/".join(parts)
                    if parts[0] in ALLOWED_DATA_DIR_SET:
                        included_dirs.add(parts[0])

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
        except (tarfile.TarError, lzma.LZMAError, EOFError, OSError, *_ZSTD_ERRORS) as exc:
            raise OotwError(f"Invalid or corrupted .ootw archive: {exc}") from exc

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

        # Snapshot existing build_meta.json before top-level files are replaced
        merged_meta: dict[str, Any] = {}
        meta_path = dist / "build_meta.json"
        if meta_path.is_file():
            try:
                old_meta = json.loads(meta_path.read_text(encoding="utf-8"))
                if isinstance(old_meta, dict):
                    merged_meta.update(old_meta)
            except Exception:
                pass

        # Move top-level artifacts into dist_dir atomically
        for name in REQUIRED_FILES + OPTIONAL_TOP_FILES:
            staged_file = stage_dir / name
            target_file = dist / name
            if staged_file.is_file():
                _replace_path(staged_file, target_file)
            elif name == "hookshot.worker.js" and target_file.exists():
                _remove_path(target_file)

        # Swap staged data directories (romfs, texts, prompts, wheel, mods) if included; preserve existing romfs otherwise
        for dname in ALLOWED_DATA_DIRS:
            staged_sub = stage_dir / dname
            if dname in included_dirs and staged_sub.is_dir():
                target_sub = dist / dname
                backup_sub = stage_dir / f"_old_{dname}"
                if target_sub.is_symlink():
                    target_sub.unlink()
                elif target_sub.exists():
                    _replace_path(target_sub, backup_sub)
                _replace_path(staged_sub, target_sub)
                if backup_sub.exists():
                    _remove_path(backup_sub)

        # Synthesize romfs_index.json if romfs/ was unpacked without a populated index
        has_romfs = "romfs" in included_dirs
        romfs_entries = {
            rel[len("romfs/"):]: sz
            for rel, (sz, _sha) in extracted_digests.items()
            if rel.startswith("romfs/")
        }
        if has_romfs and romfs_entries:
            idx_path = dist / "romfs_index.json"
            need_idx = True
            if idx_path.is_file():
                try:
                    existing_idx = json.loads(idx_path.read_text(encoding="utf-8"))
                    if isinstance(existing_idx, dict) and len(existing_idx) > 0:
                        need_idx = False
                except Exception:
                    need_idx = True
            if need_idx:
                idx_path.write_text(json.dumps(romfs_entries, separators=(",", ":"), sort_keys=True), encoding="utf-8")

        # Merge/write build_meta.json recording upload source
        if manifest.get("memory_mode"):
            merged_meta["memory_mode"] = manifest["memory_mode"]
        if manifest.get("language"):
            merged_meta["language"] = manifest["language"]
        if has_romfs:
            if manifest.get("romfs_files") is not None:
                merged_meta["romfs_files"] = manifest["romfs_files"]
            if romfs_entries and not merged_meta.get("romfs_files"):
                merged_meta["romfs_files"] = len(romfs_entries)
            merged_meta["includes_romfs"] = True
        elif not (dist / "romfs").is_dir():
            if manifest.get("romfs_files") is not None:
                merged_meta["romfs_files"] = manifest["romfs_files"]
            merged_meta["includes_romfs"] = False
        compiled_only = bool(manifest.get("compiled_only", False) or (not has_romfs and not included_dirs))
        merged_meta["compiled_only"] = compiled_only
        merged_meta["compression"] = detected_comp
        merged_meta["source"] = "ootw-upload"
        merged_meta["bundle_filename"] = bundle_filename or archive.name
        merged_meta["installed_at"] = _utc_now_iso()
        meta_path.write_text(json.dumps(merged_meta, separators=(",", ":")), encoding="utf-8")

        files_list = sorted(k for k in extracted_digests if k != "manifest.json")
        return {
            "ok": True,
            "compression": detected_comp,
            "manifest": manifest,
            "meta": merged_meta,
            "files": files_list,
            "file_count": len(files_list),
            "extracted_bytes": total_extracted_bytes,
            "includes_romfs": bool(has_romfs),
            "compiled_only": compiled_only,
        }
    finally:
        shutil.rmtree(stage_dir, ignore_errors=True)


def inspect_ootw(archive_path: str | Path) -> dict[str, Any]:
    """Read manifest.json and member count from an .ootw bundle without extracting files."""
    archive = Path(archive_path)
    if not archive.is_file():
        raise OotwError(f"Archive file does not exist: {archive}")
    try:
        with _open_archive_tar(archive) as (comp, tf):
            manifest_data: dict[str, Any] | None = None
            member_count = 0
            for m in tf:
                member_count += 1
                if m.name == "manifest.json" and m.isreg():
                    f = tf.extractfile(m)
                    if f is not None:
                        with f:
                            manifest_data = json.loads(f.read().decode("utf-8"))
            if manifest_data is None:
                raise OotwError(".ootw archive is missing manifest.json")
            return {
                "compression": comp,
                "archive_size": archive.stat().st_size,
                "manifest": manifest_data,
                "member_count": member_count,
            }
    except (tarfile.TarError, lzma.LZMAError, EOFError, OSError, json.JSONDecodeError, *_ZSTD_ERRORS) as exc:
        raise OotwError(f"Failed to inspect .ootw archive: {exc}") from exc


def main() -> int:
    p = argparse.ArgumentParser(description="Pack, unpack, or inspect Hookshot .ootw Zstandard/LZMA bundles")
    sub = p.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("pack", help="Create an .ootw bundle from a WASM dist folder")
    sp.add_argument("--dist", required=True)
    sp.add_argument("--out", required=True)
    sp.add_argument("--include-romfs", dest="include_romfs", action="store_true", default=True)
    sp.add_argument("--no-romfs", dest="include_romfs", action="store_false")
    sp.add_argument(
        "--compiled-only",
        action="store_true",
        help="Exclude uncompiled data (romfs/, texts/, prompts/, wheel/, mods/, romfs_index.json, teleport_places.bin)",
    )
    sp.add_argument("--romfs-dir", default=None)
    sp.add_argument("--compression", choices=("zstd", "lzma"), default="zstd")
    sp.add_argument("--level", type=int, default=DEFAULT_ZSTD_LEVEL)
    sp.add_argument("--preset", type=int, default=None, help="Legacy LZMA preset (0..9)")
    sp.add_argument("--threads", type=int, default=None)

    su = sub.add_parser("unpack", help="Verify and extract an .ootw bundle into a dist folder")
    su.add_argument("--bundle", required=True)
    su.add_argument("--dist", required=True)

    si = sub.add_parser("inspect", help="Print manifest details from an .ootw bundle")
    si.add_argument("--bundle", required=True)

    a = p.parse_args()
    try:
        if a.cmd == "pack":
            res = pack_ootw(
                a.dist,
                a.out,
                include_romfs=False if a.compiled_only else a.include_romfs,
                include_data=not a.compiled_only,
                romfs_dir=a.romfs_dir,
                compression=a.compression,
                zstd_level=a.level,
                zstd_threads=a.threads,
                lzma_preset=a.preset,
            )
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
