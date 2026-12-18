"""Single-command WebAssembly + WebGPU builder for Hookshot.

    python -I wasm/make_wasm_game.py --nup <file.nup> --out /data/dist --work /data/work
    python -I wasm/make_wasm_game.py --nup <file.nup> --ootw <bundle.ootw> --work <work>
    python -I wasm/make_wasm_game.py --exefs <dir> --romfs <dir> --out /data/dist --work /data/work
    python -I wasm/make_wasm_game.py --check --nup <file.nup>
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from wasm import build_wasm, ootw  # noqa: E402


def build_romfs_index(romfs_dir: str | Path) -> dict[str, int]:
    """Walk romfs_dir and return a sorted {relative_posix_path: file_size} index."""
    root = Path(romfs_dir)
    entries: dict[str, int] = {}
    if not root.is_dir():
        return entries
    real_root = root.resolve()
    for dirpath, _dirnames, filenames in os.walk(real_root):
        for fname in sorted(filenames):
            full = Path(dirpath) / fname
            if full.is_symlink() or not full.is_file():
                continue
            rel = full.relative_to(real_root).as_posix()
            entries[rel] = full.stat().st_size
    return dict(sorted(entries.items()))


def find_image_bin(work_dir: str | Path) -> Path | None:
    """Locate image.bin produced by lift.py (standalone uses work/sa/image/image.bin)."""
    root = Path(work_dir)
    for rel in (Path("sa") / "image" / "image.bin", Path("image") / "image.bin"):
        cand = root / rel
        if cand.is_file():
            return cand
    return None


def _exefs_fingerprint(exefs_dir: Path) -> str:
    main_bin = exefs_dir / "main"
    if not main_bin.is_file():
        return ""
    h = hashlib.sha256()
    with open(main_bin, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return f"{main_bin.stat().st_size}:{h.hexdigest()}"


def _lift_outputs_complete(work_dir: Path) -> bool:
    gen_dir = work_dir / "sa" / "gen"
    if not gen_dir.is_dir():
        return False
    for req in ("a64_fpx.h", "hos_image.c", "nvn2_exports.c"):
        if not (gen_dir / req).is_file():
            return False
    if not any(gen_dir.glob("code_*.c")):
        return False
    return find_image_bin(work_dir) is not None


def can_reuse_lift(work_dir: str | Path, exefs_dir: str | Path) -> bool:
    """Return True when sa/gen and image.bin are already lifted for exefs_dir."""
    work = Path(work_dir)
    exefs = Path(exefs_dir)
    if not _lift_outputs_complete(work):
        return False
    fp = _exefs_fingerprint(exefs)
    if not fp:
        return False
    stamp = work / "sa" / ".wasm_lift_stamp"
    if stamp.is_file():
        return stamp.read_text(encoding="utf-8").strip() == fp
    stamp.parent.mkdir(parents=True, exist_ok=True)
    stamp.write_text(fp + "\n", encoding="utf-8")
    return True


def _write_lift_stamp(work_dir: Path, exefs_dir: Path) -> None:
    fp = _exefs_fingerprint(exefs_dir)
    if fp:
        stamp = work_dir / "sa" / ".wasm_lift_stamp"
        stamp.parent.mkdir(parents=True, exist_ok=True)
        stamp.write_text(fp + "\n", encoding="utf-8")


def _terminate_tree(proc: subprocess.Popen[str]) -> None:
    try:
        if proc.poll() is not None:
            return
        if os.name == "nt":
            subprocess.run(
                ["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                capture_output=True,
                check=False,
            )
        else:
            proc.terminate()
    except OSError:
        pass


def _run_step(cmd: list[str], env: dict[str, str]) -> None:
    proc = subprocess.Popen(
        cmd,
        cwd=str(ROOT),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        bufsize=1,
    )
    assert proc.stdout is not None
    tail: list[str] = []
    try:
        for line in proc.stdout:
            clean = line.rstrip("\r\n")
            print(clean, flush=True)
            if clean.strip():
                tail.append(clean.strip())
                if len(tail) > 12:
                    tail.pop(0)
        rc = proc.wait()
    except BaseException:
        _terminate_tree(proc)
        raise
    if rc != 0:
        detail = tail[-1] if tail else ""
        msg = f"Step failed with exit code {rc}: {' '.join(cmd)}"
        if detail:
            msg += f" ({detail})"
        raise RuntimeError(msg)


def _run_optional_step(cmd: list[str], env: dict[str, str], label: str) -> None:
    try:
        _run_step(cmd, env)
    except Exception as exc:
        print(f"[warn] {label} skipped: {exc}", flush=True)


def main() -> int:
    p = argparse.ArgumentParser(description="Build Hookshot to WebAssembly + WebGPU from user dump")
    p.add_argument("--nup", help="Path to .nup or .nx dump")
    p.add_argument("--exefs", help="Path to extracted exefs/ folder")
    p.add_argument("--romfs", help="Path to extracted romfs/ folder")
    p.add_argument("--out", default=str(ROOT / "wasm-data" / "dist"))
    p.add_argument("--work", default=str(ROOT / "wasm-data" / "work"))
    p.add_argument("--ootw", help="Optional output path for compressed .ootw bundle")
    p.add_argument("--include-romfs", dest="include_romfs", action="store_true", default=True, help="Include romfs/ tree inside the .ootw bundle (default)")
    p.add_argument("--no-romfs", dest="include_romfs", action="store_false", help="Exclude romfs/ tree from the .ootw bundle")
    p.add_argument(
        "--compiled-only",
        action="store_true",
        help="Exclude uncompiled data (romfs/, texts/, prompts/, wheel/, mods/, romfs_index.json, teleport_places.bin)",
    )
    p.add_argument("--compression", choices=("zstd", "lzma"), default="zstd", help="Archive compression format (default zstd)")
    p.add_argument("--zstd-level", type=int, default=ootw.DEFAULT_ZSTD_LEVEL, help="Zstandard compression level 1..22 (default 22)")
    p.add_argument("--lzma-preset", type=int, default=3, help="Legacy LZMA compression level 0..9 (default 3)")
    p.add_argument("--language", default="en-US")
    p.add_argument("--jobs", type=int, default=build_wasm.default_wasm_jobs())
    p.add_argument("--memory-mode", choices=("wasm64", "wasm32"), default="wasm64")
    p.add_argument("--force-lift", action="store_true", help="Re-run AArch64 lifting even when lifted C is cached")
    p.add_argument("--check", action="store_true", help="Verify dump without building")
    a = p.parse_args()

    py = [sys.executable, "-I", "-u", "-X", "utf8"]
    make_game = str(ROOT / "nx2" / "make_game.py")
    env = dict(os.environ)
    env["PYTHONIOENCODING"] = "utf-8"
    env["OOT_WORK"] = str(Path(a.work).resolve())

    try:
        if a.check:
            cmd = [*py, make_game, "--check"]
            if a.nup:
                cmd.extend(["--nup", a.nup])
            elif a.exefs and a.romfs:
                cmd.extend(["--exefs", a.exefs, "--romfs", a.romfs])
            else:
                print("@@error Specify --nup or --exefs + --romfs", flush=True)
                return 1
            _run_step(cmd, env)
            return 0

        work_dir = Path(a.work).resolve()
        out_dir = Path(a.out).resolve()
        dump_dir = work_dir / "dump"
        out_dir.mkdir(parents=True, exist_ok=True)
        work_dir.mkdir(parents=True, exist_ok=True)

        include_data = not bool(a.compiled_only)
        include_romfs = bool(a.include_romfs) and include_data
        skip_romfs_extract = bool(a.ootw) and not include_romfs

        print("@@stage read Preparing game dump", flush=True)
        if a.nup:
            tool = "nxar.py" if a.nup.lower().endswith(".nx") else "nup.py"
            extract_cmd = [*py, str(ROOT / "nx2" / tool), a.nup, "--extract", str(dump_dir)]
            if skip_romfs_extract:
                extract_cmd.extend(["--only", "exefs"])
            _run_step(extract_cmd, env)
            exefs_dir = dump_dir / "exefs"
            romfs_dir = dump_dir / "romfs"
        elif a.exefs and a.romfs:
            exefs_dir = Path(a.exefs).resolve()
            romfs_dir = Path(a.romfs).resolve()
            if exefs_dir.name.lower() != "exefs":
                staged_exefs = dump_dir / "exefs"
                staged_exefs.mkdir(parents=True, exist_ok=True)
                shutil.copytree(exefs_dir, staged_exefs, dirs_exist_ok=True)
                exefs_dir = staged_exefs
        else:
            print("@@error Specify --nup or --exefs + --romfs", flush=True)
            return 1

        dump_cmd = [*py, str(ROOT / "nx2" / "dump.py"), "--dump", str(exefs_dir.parent), "--set"]
        if skip_romfs_extract:
            dump_cmd.append("--no-romfs")
        _run_step(dump_cmd, env)

        print("@@stage lift Lifting AArch64 code to C", flush=True)
        gen_dir = work_dir / "sa" / "gen"
        if not a.force_lift and can_reuse_lift(work_dir, exefs_dir):
            print(f"Reusing existing lifted C in {gen_dir}", flush=True)
        else:
            _run_step([*py, str(ROOT / "nx2" / "lift.py"), "--standalone", "--write"], env)
            _write_lift_stamp(work_dir, exefs_dir)

        print("@@stage compile Compiling lifted C + WebGPU renderer to WebAssembly", flush=True)
        _run_step(
            [
                *py,
                str(ROOT / "wasm" / "build_wasm.py"),
                "--gen",
                str(gen_dir),
                "--out",
                str(out_dir),
                "--work",
                str(work_dir),
                "--memory-mode",
                a.memory_mode,
                "--jobs",
                str(a.jobs),
            ],
            env,
        )

        print("@@stage finish Packaging image.bin and romfs index", flush=True)
        image_src = find_image_bin(work_dir)
        if image_src is None:
            raise RuntimeError(f"Missing lifted image.bin in {work_dir}")
        shutil.copy2(image_src, out_dir / "image.bin")
        (out_dir / "language.txt").write_text(f"{a.language}\n", encoding="utf-8")

        if romfs_dir.is_dir() and include_data:
            nx2_dir = ROOT / "nx2"
            repair = nx2_dir / "repair_dump.py"
            if repair.is_file():
                _run_optional_step(
                    [*py, str(repair), str(romfs_dir), str(out_dir / "mods" / "00-dump-repair")],
                    env,
                    "repair_dump",
                )
            text_script = nx2_dir / "text_assets.py"
            if text_script.is_file():
                _run_optional_step(
                    [*py, str(text_script), "--romfs", str(romfs_dir), "--out", str(out_dir / "texts")],
                    env,
                    "text_assets",
                )
            prompt_script = nx2_dir / "prompt_assets.py"
            if prompt_script.is_file() and importlib.util.find_spec("fontTools") is not None:
                _run_optional_step(
                    [*py, str(prompt_script), "--romfs", str(romfs_dir), "--out", str(out_dir / "prompts"), "--incremental"],
                    env,
                    "prompt_assets",
                )
            tp_script = nx2_dir / "teleport_places.py"
            if tp_script.is_file():
                _run_optional_step(
                    [*py, str(tp_script), "--romfs", str(romfs_dir), "--out", str(out_dir)],
                    env,
                    "teleport_places",
                )
            wheel_dir = out_dir / "wheel"
            wheel_assets = nx2_dir / "wheel_assets.py"
            if wheel_assets.is_file():
                _run_optional_step(
                    [*py, str(wheel_assets), "--romfs", str(romfs_dir), "--icons", str(wheel_dir / "icons.bin")],
                    env,
                    "wheel_assets",
                )
            wheel_names = nx2_dir / "wheel_names.py"
            if wheel_names.is_file():
                _run_optional_step(
                    [*py, str(wheel_names), "--romfs", str(romfs_dir), "--out", str(wheel_dir / "names.bin")],
                    env,
                    "wheel_names",
                )

            romfs_link = out_dir / "romfs"
            if not romfs_link.exists():
                try:
                    os.symlink(str(romfs_dir), str(romfs_link), target_is_directory=True)
                except OSError:
                    pass
            index = build_romfs_index(romfs_dir)
        else:
            index = {}
        (out_dir / "romfs_index.json").write_text(json.dumps(index, separators=(",", ":")), encoding="utf-8")
        (out_dir / "build_meta.json").write_text(
            json.dumps(
                {
                    "memory_mode": a.memory_mode,
                    "language": a.language,
                    "romfs_files": len(index),
                    "includes_romfs": bool(include_romfs and romfs_dir.is_dir()),
                    "compiled_only": bool(a.compiled_only),
                }
            ),
            encoding="utf-8",
        )

        if a.ootw:
            ootw_path = Path(a.ootw).resolve()
            kind_label = "compiled-only .ootw bundle" if a.compiled_only else ".ootw bundle"
            if a.compression == "zstd":
                print(f"@@stage pack Compressing {kind_label} (Zstandard level {a.zstd_level})", flush=True)
            else:
                print(f"@@stage pack Compressing {kind_label} (LZMA preset {a.lzma_preset})", flush=True)
            last_pct = [-1]

            def _on_pack_progress(frac: float) -> None:
                pct = int(frac * 100)
                if pct != last_pct[0]:
                    last_pct[0] = pct
                    print(f"@@progress {frac:.3f}", flush=True)

            ootw.pack_ootw(
                out_dir,
                ootw_path,
                include_romfs=include_romfs,
                include_data=include_data,
                romfs_dir=romfs_dir if (include_romfs and romfs_dir.is_dir()) else None,
                compression=a.compression,
                zstd_level=int(a.zstd_level),
                lzma_preset=int(a.lzma_preset),
                on_progress=_on_pack_progress,
            )
            print(f"@@done {ootw_path}", flush=True)
        else:
            print(f"@@done {out_dir}", flush=True)
        return 0
    except Exception as exc:
        print(f"@@error {exc}", flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
