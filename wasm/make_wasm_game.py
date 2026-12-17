"""Single-command WebAssembly + WebGPU builder for Hookshot.

    python -I wasm/make_wasm_game.py --nup <file.nup> --out /data/dist --work /data/work
    python -I wasm/make_wasm_game.py --exefs <dir> --romfs <dir> --out /data/dist --work /data/work
    python -I wasm/make_wasm_game.py --check --nup <file.nup>
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))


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
    for line in proc.stdout:
        print(line.rstrip("\r\n"), flush=True)
    rc = proc.wait()
    if rc != 0:
        raise RuntimeError(f"Step failed with exit code {rc}: {' '.join(cmd)}")


def main() -> int:
    p = argparse.ArgumentParser(description="Build Hookshot to WebAssembly + WebGPU from user dump")
    p.add_argument("--nup", help="Path to .nup or .nx dump")
    p.add_argument("--exefs", help="Path to extracted exefs/ folder")
    p.add_argument("--romfs", help="Path to extracted romfs/ folder")
    p.add_argument("--out", default=str(ROOT / "wasm-data" / "dist"))
    p.add_argument("--work", default=str(ROOT / "wasm-data" / "work"))
    p.add_argument("--language", default="en-US")
    p.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 1))
    p.add_argument("--memory-mode", choices=("wasm64", "wasm32"), default="wasm64")
    p.add_argument("--check", action="store_true", help="Verify dump without building")
    a = p.parse_args()

    py = [sys.executable, "-I", "-u"]
    make_game = str(ROOT / "nx2" / "make_game.py")
    env = dict(os.environ)
    env["OOT_WORK"] = str(Path(a.work).resolve())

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

    print("@@stage read Preparing game dump", flush=True)
    if a.nup:
        if a.nup.lower().endswith(".nx"):
            _run_step([*py, str(ROOT / "nx2" / "nxar.py"), a.nup, "--extract", str(dump_dir)], env)
        else:
            _run_step([*py, str(ROOT / "nx2" / "nup.py"), a.nup, "--extract", str(dump_dir)], env)
        exefs_dir = dump_dir / "exefs"
        romfs_dir = dump_dir / "romfs"
    elif a.exefs and a.romfs:
        exefs_dir = Path(a.exefs).resolve()
        romfs_dir = Path(a.romfs).resolve()
    else:
        print("@@error Specify --nup or --exefs + --romfs", flush=True)
        return 1

    _run_step([*py, str(ROOT / "nx2" / "dump.py"), "--dump", str(exefs_dir.parent), "--set"], env)

    print("@@stage lift Lifting AArch64 code to C", flush=True)
    _run_step([*py, str(ROOT / "nx2" / "lift.py"), "--standalone", "--write"], env)

    print("@@stage compile Compiling lifted C + WebGPU renderer to WebAssembly", flush=True)
    gen_dir = work_dir / "sa" / "gen"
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
    image_src = work_dir / "image" / "image.bin"
    if image_src.is_file():
        shutil.copy2(image_src, out_dir / "image.bin")
    (out_dir / "language.txt").write_text(f"{a.language}\n", encoding="utf-8")

    romfs_link = out_dir / "romfs"
    if not romfs_link.exists():
        try:
            os.symlink(str(romfs_dir), str(romfs_link), target_is_directory=True)
        except OSError:
            pass

    index = build_romfs_index(romfs_dir)
    (out_dir / "romfs_index.json").write_text(json.dumps(index, separators=(",", ":")), encoding="utf-8")
    (out_dir / "build_meta.json").write_text(
        json.dumps({"memory_mode": a.memory_mode, "language": a.language, "romfs_files": len(index)}),
        encoding="utf-8",
    )
    print(f"@@done {out_dir}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
