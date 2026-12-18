"""Compile and link Hookshot's lifted standalone C + WebGPU renderer to WebAssembly via Emscripten."""

from __future__ import annotations

import argparse
import concurrent.futures
import ctypes
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import threading
from typing import Mapping

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from wasm import rtgen_wasm  # noqa: E402

WASM_SPLIT_PIECE_KB = 8
WASM_SPLIT_MIN_KB = 64

LIFTED_SPEED_FLAGS = [
    "-mllvm",
    "-rotation-max-header-size=0",
    "-mllvm",
    "-capture-tracking-max-uses-to-explore=5000",
    "-Xclang",
    "-disable-lifetime-markers",
]

LIGHT_PASSES = [
    "ipsccp",
    "called-value-propagation",
    "globalopt",
    "openmp-opt",
    "deadargelim",
    "globaldce",
    "elim-avail-extern",
    "rpo-function-attrs",
    "function-attrs",
    "constmerge",
    "cg-profile",
    "rel-lookup-table-converter",
    "inline",
    "inliner-ml-advisor-release",
]
LIGHT_FLAGS = ["-mllvm", "-opt-disable=" + ",".join(LIGHT_PASSES), "-mllvm", "-opt-bisect-verbose=false"]

HOST_EXCLUDE = {
    "display.c",
    "mf_av1.c",
    "dav1d_av1.c",
    "rx_nowgpu.c",
    "pgo_rt.c",
    "hos_tracy_game.c",
    "windows_stop.c",
    "discord_rpc.c",
    "discord_activity.c",
    "hos_crash_dialog.c",
    "hos_crash_record.c",
    "control.c",
    "hos_sdl.c",
    "pad_sdl.c",
    "pad_switch2.c",
    "rumble_renhdrum.c",
    "hos_relaunch.c",
    "fullscreen_monitor.c",
    "audio_output_devices.c",
    "nn_video.c",
}


def find_emscripten_root() -> str:
    """Locate an EMSDK installation root directory if available."""
    env_emsdk = os.environ.get("EMSDK", "").strip()
    if env_emsdk and Path(env_emsdk).is_dir():
        return env_emsdk
    candidates: list[Path] = [ROOT / "emsdk"]
    if os.name == "nt":
        candidates.extend([Path(r"C:\emsdk"), Path.home() / "emsdk"])
    else:
        candidates.extend([Path("/emsdk"), Path.home() / "emsdk"])
    for cand in candidates:
        if (cand / "upstream" / "emscripten").is_dir():
            return str(cand)
    return env_emsdk


def find_emscripten_tool(name: str) -> str:
    """Locate emcc/em++ under EMSDK, standard paths, or PATH."""
    emsdk = find_emscripten_root()
    exts = (".bat", ".exe", "") if os.name == "nt" else ("",)
    if emsdk:
        for ext in exts:
            cand = Path(emsdk) / "upstream" / "emscripten" / f"{name}{ext}"
            if cand.is_file():
                return str(cand)
    found = shutil.which(name)
    return found or name


def verify_emscripten_tool(tool_path: str, name: str) -> None:
    """Ensure an Emscripten compiler driver is actually callable."""
    resolved = shutil.which(tool_path) or (tool_path if Path(tool_path).is_file() else None)
    if not resolved:
        hint = "C:\\emsdk" if os.name == "nt" else "/emsdk"
        raise RuntimeError(
            f"Emscripten '{name}' compiler not found (checked EMSDK, {hint}, and PATH). "
            "Install emsdk (with Emscripten >= 4.0) or set EMSDK to your emsdk folder."
        )


def _emscripten_env() -> dict[str, str]:
    env = dict(os.environ)
    if not env.get("EMSDK"):
        emsdk = find_emscripten_root()
        if emsdk:
            env["EMSDK"] = emsdk
    return env


def light_flags_work(compiler: str, env: dict[str, str] | None = None) -> bool:
    """Return True if the Emscripten clang supports -mllvm -opt-disable module pass pruning."""
    try:
        res = subprocess.run(
            [compiler, "-x", "c", "-O1", "-Wno-everything", "-S", "-o", "-", "-", *LIGHT_FLAGS],
            input="int f(int x) { return x + 1; }\n",
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
        )
        return res.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def wasm_lifted_flags(
    base_c_flags: list[str],
    *,
    use_light_passes: bool = True,
    use_split_giants: bool = True,
) -> list[str]:
    """Return lifted-C compiler flags tuned to avoid superlinear LLVM WebAssembly passes."""
    flags = [*base_c_flags, "-Wno-everything", *LIFTED_SPEED_FLAGS]
    if use_light_passes:
        flags.extend(LIGHT_FLAGS)
    if use_split_giants:
        flags.append(f"-DHOOKSHOT_WASM_SPLIT={WASM_SPLIT_PIECE_KB}_{WASM_SPLIT_MIN_KB}_t")
    return flags


def wasm_compile_flags(memory_mode: str = "wasm64", is_cpp: bool = False) -> list[str]:
    """Return Emscripten compiler flags for C/C++ Hookshot WASM targets."""
    mode = memory_mode.strip().lower()
    flags = [
        "-pthread",
        "-msimd128",
        "-msse2",
        "-sSUPPORT_LONGJMP=wasm",
        "--use-port=emdawnwebgpu",
        "-DA64_MEM_ZERO=1",
        "-DA64_WRITE_TRACK=1",
        "-DA64_NO_SITE_CACHE=1",
        "-DA64_ADDR64=1",
        "-fno-delete-null-pointer-checks",
        "-fno-strict-aliasing",
    ]
    if mode == "wasm64":
        flags.append("-sMEMORY64=1")
    if is_cpp:
        flags.extend(["-std=c++20", "-fwasm-exceptions"])
    return flags


def wasm_link_flags(memory_mode: str = "wasm64", js_lib: str | Path | None = None) -> list[str]:
    """Return Emscripten linker flags for hookshot.js + hookshot.wasm."""
    mode = memory_mode.strip().lower()
    flags = [
        "-O0",  # Skip whole-program Binaryen wasm-opt while keeping per-object -O1/-O2 codegen
        "-pthread",
        "-fwasm-exceptions",
        "-sSUPPORT_LONGJMP=wasm",
        "--use-port=emdawnwebgpu",
        "-sSHARED_MEMORY=1",
        "-sALLOW_MEMORY_GROWTH=1",
        "-sEXIT_RUNTIME=0",
        "-sPTHREAD_POOL_SIZE=32",
        "-sSTACK_SIZE=2097152",
        "-sDEFAULT_PTHREAD_STACK_SIZE=2097152",
        "-sGLOBAL_BASE=2281701376",  # 0x88000000: guest image below, host data/heap above
        "-sMODULARIZE=1",
        "-sEXPORT_NAME=createHookshotModule",
        "-sEXPORTED_RUNTIME_METHODS=['ccall','cwrap','HEAPU8','HEAPU32','HEAP32','HEAPF32','FS','IDBFS','addRunDependency','removeRunDependency']",
        "-sEXPORTED_FUNCTIONS=['_main','_malloc','_free','_hookshot_web_input_ptr','_hookshot_web_audio_ptr','_hookshot_web_resize','_hookshot_web_quit']",
        "-sFORCE_FILESYSTEM=1",
        "-lidbfs.js",
    ]
    if mode == "wasm64":
        flags.extend(["-sMEMORY64=1", "-sINITIAL_MEMORY=2415919104", "-sMAXIMUM_MEMORY=8589934592"])
    else:
        flags.extend(["-sINITIAL_MEMORY=2415919104", "-sMAXIMUM_MEMORY=4294967296"])
    if js_lib is not None:
        flags.extend(["--js-library", str(js_lib)])
    return flags


def collect_wasm_sources(repo_root: Path, gen_dir: Path, rt_dir: Path) -> dict[str, list[Path]]:
    """Collect all C/C++ translation units required for the Hookshot WASM build."""
    lifted = sorted(gen_dir.glob("*.c")) if gen_dir.is_dir() else []
    rt_srcs = [rt_dir / "a64_rt.c"]

    host_dir = repo_root / "host"
    host_srcs = sorted(p for p in host_dir.glob("*.c") if p.name not in HOST_EXCLUDE)

    web_host_srcs = sorted((repo_root / "wasm" / "host").glob("*.c"))
    wgpu_srcs = sorted((repo_root / "wasm" / "gpu").glob("*.cpp"))

    native_src_dir = repo_root / "native" / "src"
    native_srcs = sorted(native_src_dir.rglob("*.cpp")) if native_src_dir.is_dir() else []

    opus_dir = repo_root / "third_party" / "opus"
    opus_srcs = [opus_dir / rel for rel in (opus_dir / "sources.txt").read_text(encoding="utf-8").split()]

    zstd_dir = repo_root / "third_party" / "zstd" / "lib"
    zstd_srcs = sorted((zstd_dir / "common").glob("*.c")) + sorted((zstd_dir / "decompress").glob("*.c"))

    suyu_sr = repo_root / "gpu" / "third_party" / "suyu" / "shader_recompiler"
    suyu_srcs: list[Path] = []
    for sub in (
        suyu_sr / "frontend" / "ir",
        suyu_sr / "frontend" / "maxwell",
        suyu_sr / "ir_opt",
        suyu_sr / "backend" / "wgsl",
        repo_root / "gpu" / "third_party" / "suyu" / "common",
    ):
        if sub.is_dir():
            suyu_srcs.extend(sorted(sub.rglob("*.cpp")))
    for top_cpp in sorted(suyu_sr.glob("*.cpp")):
        suyu_srcs.append(top_cpp)

    suyu_exclude = {"attribute.cpp", "flow_test.cpp"}
    suyu_srcs = [p for p in suyu_srcs if p.name not in suyu_exclude]

    return {
        "lifted": lifted,
        "rt": rt_srcs,
        "host": host_srcs,
        "web_host": web_host_srcs,
        "wgpu": wgpu_srcs,
        "native": native_srcs,
        "opus": opus_srcs,
        "zstd": zstd_srcs,
        "suyu": suyu_srcs,
    }


def _detect_ram_gb() -> float | None:
    if os.name == "nt":
        class MemoryStatusEx(ctypes.Structure):
            _fields_ = [
                ("dwLength", ctypes.c_ulong),
                ("dwMemoryLoad", ctypes.c_ulong),
                ("ullTotalPhys", ctypes.c_ulonglong),
                ("ullAvailPhys", ctypes.c_ulonglong),
                ("ullTotalPageFile", ctypes.c_ulonglong),
                ("ullAvailPageFile", ctypes.c_ulonglong),
                ("ullTotalVirtual", ctypes.c_ulonglong),
                ("ullAvailVirtual", ctypes.c_ulonglong),
                ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
            ]

        st = MemoryStatusEx()
        st.dwLength = ctypes.sizeof(MemoryStatusEx)
        try:
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(st)):
                return st.ullTotalPhys / float(1 << 30)
        except (AttributeError, OSError):
            return None
        return None
    if hasattr(os, "sysconf"):
        try:
            pages = os.sysconf("SC_PHYS_PAGES")
            page_size = os.sysconf("SC_PAGE_SIZE")
            if pages > 0 and page_size > 0:
                return (pages * page_size) / float(1 << 30)
        except (ValueError, OSError):
            return None
    return None


def default_wasm_jobs(
    environ: Mapping[str, str] | None = None,
    cpu_count: int | None = None,
    total_ram_gb: float | None = None,
) -> int:
    """Choose parallel Emscripten worker count bounded by CPU and available RAM (~3.5 GB/worker)."""
    env = os.environ if environ is None else environ
    raw_jobs = (env.get("HOOKSHOT_JOBS") or "").strip()
    if raw_jobs:
        try:
            n = int(raw_jobs)
            if n > 0:
                return n
        except ValueError:
            pass

    cpus = cpu_count if (cpu_count is not None and cpu_count > 0) else (os.cpu_count() or 2)
    cpu_cap = max(1, cpus - 1)

    ram_gb: float | None = total_ram_gb
    raw_mem = (env.get("HOOKSHOT_MEM_LIMIT_GB") or "").strip()
    if raw_mem:
        try:
            mem_val = float(raw_mem)
            if mem_val > 0:
                ram_gb = mem_val
        except ValueError:
            pass
    if ram_gb is None:
        ram_gb = _detect_ram_gb()
    if ram_gb is not None and ram_gb > 0:
        return max(1, min(cpu_cap, int(ram_gb // 2.0) or 1))
    return cpu_cap


_ACTIVE_LOCK = threading.Lock()
_ACTIVE_PROCS: set[subprocess.Popen[str]] = set()


def _terminate_proc_tree(proc: subprocess.Popen[str]) -> None:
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


def terminate_active_builds() -> None:
    with _ACTIVE_LOCK:
        procs = list(_ACTIVE_PROCS)
    for proc in procs:
        _terminate_proc_tree(proc)


def _legacy_mtime_key(src: Path, flags: list[str]) -> str:
    st = src.stat()
    h = hashlib.sha1(usedforsecurity=False)
    h.update(f"{src}|{st.st_size}|{st.st_mtime_ns}|".encode("utf-8"))
    h.update("\0".join(flags).encode("utf-8"))
    return h.hexdigest()[:16]


def _obj_key(src: Path, flags: list[str]) -> str:
    h = hashlib.sha1(usedforsecurity=False)
    h.update(src.read_bytes())
    h.update(b"\0")
    h.update("\0".join(flags).encode("utf-8"))
    return h.hexdigest()[:16]


def _prepare_split_source(src: Path, obj: Path) -> Path | None:
    nx2_dir = str(ROOT / "nx2")
    if nx2_dir not in sys.path:
        sys.path.insert(0, nx2_dir)
    import split_giants

    text = src.read_text(encoding="utf-8")
    out_text, stats = split_giants.split_text(
        text,
        piece_kb=WASM_SPLIT_PIECE_KB,
        min_kb=WASM_SPLIT_MIN_KB,
        direct=False,
    )
    if not stats["functions_split"]:
        return None
    split_path = obj.with_suffix(".split.c")
    split_path.write_text(out_text, encoding="utf-8")
    return split_path


def _compile_one(
    compiler: str,
    src: Path,
    obj: Path,
    flags: list[str],
    env: dict[str, str] | None = None,
    split_lifted: bool = False,
) -> tuple[Path, float]:
    import time

    t0 = time.monotonic()
    obj.parent.mkdir(parents=True, exist_ok=True)
    key_file = Path(str(obj) + ".key")
    content_key = _obj_key(src, flags)
    if obj.is_file() and key_file.is_file():
        cached = key_file.read_text(encoding="utf-8").strip()
        if cached == content_key:
            return (src, 0.0)
        if cached == _legacy_mtime_key(src, flags):
            key_file.write_text(content_key, encoding="utf-8")
            return (src, 0.0)

    compile_src = src
    split_temp: Path | None = None
    try:
        if split_lifted:
            split_temp = _prepare_split_source(src, obj)
            if split_temp is not None:
                compile_src = split_temp

        cmd = [compiler, *flags, "-c", str(compile_src), "-o", str(obj)]
        proc = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        with _ACTIVE_LOCK:
            _ACTIVE_PROCS.add(proc)
        try:
            stdout, stderr = proc.communicate()
        except BaseException:
            _terminate_proc_tree(proc)
            raise
        finally:
            with _ACTIVE_LOCK:
                _ACTIVE_PROCS.discard(proc)
        if proc.returncode != 0:
            raise RuntimeError(f"Compile failed for {src}:\n{stdout}\n{stderr}")
    finally:
        if split_temp is not None:
            try:
                split_temp.unlink(missing_ok=True)
            except OSError:
                pass
    key_file.write_text(content_key, encoding="utf-8")
    return (src, time.monotonic() - t0)


def patch_wasm64_js(out_js: Path, memory_mode: str = "wasm64") -> int:
    """Fix emdawnwebgpu importJs* default parentPtr = 0 -> 0n for wasm64 BigInt pointer exports."""
    if memory_mode.strip().lower() != "wasm64" or not out_js.is_file():
        return 0
    text = out_js.read_text(encoding="utf-8")
    patched, count = re.subn(r"\bparentPtr\s*=\s*0\)", "parentPtr = 0n)", text)
    if count:
        out_js.write_text(patched, encoding="utf-8")
    return count


def build_wasm(
    gen_dir: Path,
    out_dir: Path,
    work_dir: Path,
    memory_mode: str = "wasm64",
    jobs: int = 4,
    dry_run: bool = False,
) -> Path:
    rt_dir = work_dir / "rt_wasm"
    obj_dir = work_dir / "obj_wasm"
    rtgen_wasm.generate(rt_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    obj_dir.mkdir(parents=True, exist_ok=True)

    sources = collect_wasm_sources(ROOT, gen_dir, rt_dir)
    total_files = sum(len(v) for v in sources.values())
    if dry_run:
        print(f"dry run: {total_files} WASM translation units collected ({memory_mode})")
        return out_dir / "hookshot.js"

    emcc = find_emscripten_tool("emcc")
    emxx = find_emscripten_tool("em++")
    verify_emscripten_tool(emcc, "emcc")
    verify_emscripten_tool(emxx, "em++")
    em_env = _emscripten_env()

    wasm_host = ROOT / "wasm" / "host"
    opus_inc = ROOT / "third_party" / "opus"
    zstd_inc = ROOT / "third_party" / "zstd" / "lib"
    kit_rt = ROOT / "third_party" / "a64-kit" / "rt"
    nx2_rt = ROOT / "nx2" / "rt"
    suyu_root = ROOT / "gpu" / "third_party" / "suyu"
    eden_root = ROOT / "gpu" / "vk" / "eden"
    compat_root = ROOT / "gpu" / "compat"
    vk_compat = ROOT / "gpu" / "vk" / "compat"

    common_c = wasm_compile_flags(memory_mode, is_cpp=False) + [
        "-O1",
        "-g0",
        "-DNDEBUG",
        f"-I{wasm_host}",
        f"-I{rt_dir}",
        f"-I{kit_rt}",
        f"-I{nx2_rt}",
        f"-I{gen_dir}",
        f"-I{ROOT / 'gpu' / 'render'}",
        f"-I{ROOT / 'gpu' / 'vk'}",
        f"-I{vk_compat}",
    ]
    use_light = light_flags_work(emcc, em_env)
    lifted_flags = wasm_lifted_flags(common_c, use_light_passes=use_light, use_split_giants=True)
    rt_flags = [*common_c, "-Wno-everything", *LIFTED_SPEED_FLAGS]
    host_flags = common_c + [
        "-O2",
        f"-I{ROOT / 'host'}",
        f"-I{opus_inc / 'include'}",
        f"-I{zstd_inc}",
        f"-I{ROOT / 'native' / 'include'}",
        "-include",
        str(wasm_host / "wasm_compat.h"),
        "-Wno-unused-parameter",
    ]
    opus_flags = common_c + [
        "-O2",
        "-Wno-everything",
        "-DOPUS_BUILD",
        "-DUSE_ALLOCA",
        "-DHAVE_LRINTF",
        "-DHAVE_LRINT",
    ] + [f"-I{opus_inc / d}" for d in ("include", "celt", "silk", "silk/float", "src")]
    zstd_flags = common_c + [
        "-O2",
        "-Wno-everything",
        "-DZSTD_DISABLE_ASM",
        "-DZSTD_LEGACY_SUPPORT=0",
        "-DZSTD_MULTITHREAD=0",
        f"-I{zstd_inc}",
        f"-I{zstd_inc / 'common'}",
    ]

    cpp_base = wasm_compile_flags(memory_mode, is_cpp=True) + [
        "-O2",
        "-g0",
        "-DNDEBUG",
        "-DA64_NOESC=",
        f"-I{wasm_host}",
        f"-I{ROOT / 'host'}",
        f"-I{rt_dir}",
        f"-I{kit_rt}",
        f"-I{nx2_rt}",
        f"-I{gen_dir}",
        f"-I{ROOT / 'gpu' / 'render'}",
        f"-I{ROOT / 'gpu' / 'vk'}",
        f"-I{vk_compat}",
        f"-I{compat_root}",
        f"-I{suyu_root}",
        f"-I{eden_root}",
        f"-I{ROOT / 'native' / 'include'}",
        "-include",
        str(wasm_host / "wasm_compat.h"),
        "-Wno-unused-parameter",
        "-Wno-sign-compare",
    ]

    tasks: list[tuple[str, Path, Path, list[str], bool]] = []
    group_map = [
        ("lifted", emcc, lifted_flags, True),
        ("rt", emcc, rt_flags, False),
        ("host", emcc, host_flags, False),
        ("web_host", emcc, host_flags, False),
        ("opus", emcc, opus_flags, False),
        ("zstd", emcc, zstd_flags, False),
        ("native", emxx, cpp_base, False),
        ("suyu", emxx, cpp_base + ["-Wno-everything"], False),
        ("wgpu", emxx, cpp_base, False),
    ]
    objs: list[Path] = []
    for group, compiler, cflags, split_flag in group_map:
        for src in sources[group]:
            rel_hash = hashlib.sha1(str(src).encode("utf-8"), usedforsecurity=False).hexdigest()[:8]
            obj = obj_dir / f"{group}_{src.stem}_{rel_hash}.o"
            objs.append(obj)
            tasks.append((compiler, src, obj, cflags, split_flag))

    # Schedule largest translation units first to avoid a single-core tail at the end
    tasks.sort(key=lambda t: t[1].stat().st_size if t[1].is_file() else 0, reverse=True)

    print(f"@@plan {len(tasks)} {len(tasks)}", flush=True)
    done = 0
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
            futs = [pool.submit(_compile_one, c, s, o, f, em_env, spl) for c, s, o, f, spl in tasks]
            for fut in concurrent.futures.as_completed(futs):
                src, secs = fut.result()
                done += 1
                print(f"@@file {src.name} {secs:.2f} {'cached' if secs == 0 else 'new'}", flush=True)
                print(f"@@progress {done / max(1, len(tasks)):.3f}", flush=True)
    except BaseException:
        terminate_active_builds()
        raise

    out_js = out_dir / "hookshot.js"
    rsp = obj_dir / "objs.rsp"
    rsp.write_text("\n".join(o.as_posix() for o in objs), encoding="utf-8")
    link_cmd = [
        emxx,
        f"@{rsp}",
        *wasm_link_flags(memory_mode, js_lib=wasm_host / "web_js_lib.js"),
        "-o",
        str(out_js),
    ]
    res = subprocess.run(link_cmd, env=em_env, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Emscripten link failed:\n{res.stdout}\n{res.stderr}")
    patch_wasm64_js(out_js, memory_mode)
    return out_js


def main() -> int:
    p = argparse.ArgumentParser(description="Build Hookshot to WebAssembly + WebGPU")
    p.add_argument("--gen", required=True, help="Standalone lifted C folder (work/sa/gen)")
    p.add_argument("--out", required=True, help="Output directory for hookshot.js + hookshot.wasm")
    p.add_argument("--work", required=True, help="Build work/object cache directory")
    p.add_argument("--memory-mode", choices=("wasm64", "wasm32"), default="wasm64")
    p.add_argument("--jobs", type=int, default=default_wasm_jobs())
    p.add_argument("--dry-run", action="store_true")
    a = p.parse_args()
    out = build_wasm(Path(a.gen), Path(a.out), Path(a.work), a.memory_mode, a.jobs, a.dry_run)
    print(f"Built {out}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
