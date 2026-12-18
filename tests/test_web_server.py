"""Unit tests for Hookshot Emscripten WASM build tooling, COOP/COEP server, and WebGPU exports.

Standard library only (runs cleanly on Windows and Linux without aiohttp or emcc):

    python -I -B tests/test_web_server.py
"""

import asyncio
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from server.build_manager import (  # noqa: E402
    WasmBuildManager,
    discover_dump,
    parse_make_game_line,
    resolve_romfs_file,
)
from server.config import ServerConfig  # noqa: E402
from wasm import build_wasm, make_wasm_game, ootw, rtgen_wasm  # noqa: E402


class WasmServerConfigTests(unittest.TestCase):
    def test_defaults_and_overrides(self):
        cfg = ServerConfig.from_env({})
        self.assertEqual(cfg.port, 8080)
        self.assertEqual(cfg.memory_mode, "wasm64")
        self.assertEqual(cfg.language, "en-US")
        self.assertFalse(cfg.auto_build)
        self.assertEqual(cfg.max_upload_mb, 4096)
        self.assertFalse(hasattr(cfg, "udp_port_range"))

        cfg2 = ServerConfig.from_env(
            {
                "HOOKSHOT_PORT": "9091",
                "WASM_MEMORY_MODE": "WASM32",
                "HOOKSHOT_LANGUAGE": "ja",
                "HOOKSHOT_JOBS": "8",
                "HOOKSHOT_AUTO_BUILD": "true",
                "HOOKSHOT_AUTH_TOKEN": "tok",
                "HOOKSHOT_MAX_UPLOAD_MB": "8192",
            }
        )
        self.assertEqual(cfg2.port, 9091)
        self.assertEqual(cfg2.memory_mode, "wasm32")
        self.assertEqual(cfg2.language, "ja")
        self.assertEqual(cfg2.jobs, 8)
        self.assertTrue(cfg2.auto_build)
        self.assertEqual(cfg2.auth_token, "tok")
        self.assertEqual(cfg2.max_upload_mb, 8192)


class RomfsAndBuildManagerTests(unittest.TestCase):
    def test_discover_dump_and_parse_lines(self):
        with tempfile.TemporaryDirectory() as td:
            nup = Path(td) / "oot.nup"
            nup.write_bytes(b"nup")
            found = discover_dump(td)
            self.assertIsNotNone(found)
            self.assertEqual(found.kind, "nup")

        self.assertEqual(
            parse_make_game_line("@@stage compile Building WASM"),
            {"event": "stage", "stage": "compile", "text": "Building WASM"},
        )
        self.assertEqual(
            parse_make_game_line("@@progress 0.75"),
            {"event": "progress", "progress": 0.75},
        )
        self.assertIsNone(parse_make_game_line("regular line"))

    def test_build_romfs_index_and_safe_resolve(self):
        with tempfile.TemporaryDirectory() as td:
            sub = Path(td) / "Actor"
            sub.mkdir()
            target = sub / "Link.pack.zs"
            target.write_bytes(b"123456")

            idx = make_wasm_game.build_romfs_index(td)
            self.assertEqual(idx, {"Actor/Link.pack.zs": 6})

            resolved = resolve_romfs_file(td, "Actor/Link.pack.zs")
            self.assertEqual(resolved, target.resolve())

            for bad in ("../etc/passwd", "Actor/../../secret", "/etc/passwd", "missing.bin", "Actor\x00x"):
                self.assertIsNone(resolve_romfs_file(td, bad))


class WasmPipelineAndWebGPUTests(unittest.TestCase):
    def test_rtgen_wasm_generation(self):
        with tempfile.TemporaryDirectory() as td:
            out = rtgen_wasm.generate(td)
            a64_h = (out / "a64.h").read_text(encoding="utf-8")
            a64_rt = (out / "a64_rt.c").read_text(encoding="utf-8")
            self.assertIn("recomp_sj_setjmp", a64_h)
            self.assertIn("A64_DIRTY_PAGES (1ull << 22)", a64_h)
            self.assertIn("tls_lookup_cache", a64_rt)
            self.assertIn("uint8_t a64_dirty[A64_DIRTY_PAGES];", a64_rt)

    def test_build_wasm_flags_and_sources(self):
        c64 = build_wasm.wasm_compile_flags("wasm64", is_cpp=False)
        self.assertIn("-sMEMORY64=1", c64)
        self.assertIn("-DA64_MEM_ZERO=1", c64)
        self.assertIn("--use-port=emdawnwebgpu", c64)

        l32 = build_wasm.wasm_link_flags("wasm32")
        self.assertIn("-sMAXIMUM_MEMORY=4294967296", l32)
        self.assertNotIn("-sMEMORY64=1", l32)

        with tempfile.TemporaryDirectory() as td:
            rt_dir = rtgen_wasm.generate(Path(td) / "rt")
            gen_dir = Path(td) / "gen"
            gen_dir.mkdir()
            srcs = build_wasm.collect_wasm_sources(ROOT, gen_dir, rt_dir)
            self.assertTrue(srcs["web_host"])
            self.assertTrue(srcs["wgpu"])
            self.assertTrue(srcs["suyu"])

    def test_all_wgr_exports_implemented_in_wgpu_replay(self):
        backend = (ROOT / "host" / "rx_backend.c").read_text(encoding="utf-8")
        declared = set(re.findall(r"^[\w \*]*?\b(wgr_\w+)\(", backend, re.M)) | {"rx_collect_written"}
        replay = (ROOT / "wasm" / "gpu" / "wgpu_replay.cpp").read_text(encoding="utf-8")
        defined = set(re.findall(r"\b(wgr_\w+|rx_collect_written)\s*\(", replay))
        missing = sorted(declared - defined)
        self.assertEqual(missing, [], f"Missing WebGPU exports in wgpu_replay.cpp: {missing}")

    def test_no_webrtc_artifacts_and_valid_container_files(self):
        for removed in (
            "server/webrtc_streamer.py",
            "server/input_handler.py",
            "server/control_client.py",
            "server/start_display.sh",
            "docker-compose.nvidia.yml",
            "docker-compose.amd-intel.yml",
        ):
            self.assertFalse((ROOT / removed).exists(), f"WebRTC file should be removed: {removed}")

        dockerfile = (ROOT / "Dockerfile").read_text(encoding="utf-8")
        self.assertIn("FROM emscripten/emsdk:", dockerfile)
        self.assertNotIn("gstreamer", dockerfile.lower())
        self.assertNotIn("xvfb", dockerfile.lower())

        entrypoint = (ROOT / "server" / "entrypoint.sh").read_bytes()
        self.assertNotIn(b"\r", entrypoint)
        self.assertTrue(entrypoint.startswith(b"#!/bin/bash\n"))


class OotwBundleAndBuilderTests(unittest.TestCase):
    def _make_fake_dist(self, dist: Path, *, with_romfs: bool = False) -> None:
        dist.mkdir(parents=True, exist_ok=True)
        (dist / "hookshot.js").write_text("// fake hookshot.js", encoding="utf-8")
        (dist / "hookshot.wasm").write_bytes(b"\x00asm\x01\x00\x00\x00" + b"W" * 64)
        (dist / "image.bin").write_bytes(b"IMG" * 1024)
        (dist / "romfs_index.json").write_text('{"a/b.zs":5}', encoding="utf-8")
        (dist / "build_meta.json").write_text('{"memory_mode":"wasm64","language":"en-US","romfs_files":1}', encoding="utf-8")
        if with_romfs:
            (dist / "romfs" / "a").mkdir(parents=True, exist_ok=True)
            (dist / "romfs" / "a" / "b.zs").write_bytes(b"HELLO")

    def test_pack_and_unpack_ootw_lzma_and_preserve_romfs(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_dist = root / "src_dist"
            dst_dist = root / "dst_dist"
            self._make_fake_dist(src_dist, with_romfs=False)

            # Pre-existing romfs inside server dist should be preserved when bundle omits romfs/
            (dst_dist / "romfs" / "Actor").mkdir(parents=True, exist_ok=True)
            (dst_dist / "romfs" / "Actor" / "keep.bin").write_bytes(b"KEEP")

            progress_vals: list[float] = []
            bundle = root / "hookshot.ootw"
            packed = ootw.pack_ootw(src_dist, bundle, include_romfs=False, lzma_preset=3, on_progress=progress_vals.append)

            self.assertEqual(packed["format"], "ootw")
            self.assertEqual(packed["compression"], "lzma")
            self.assertFalse(packed["includes_romfs"])
            self.assertTrue(bundle.read_bytes().startswith(b"\xfd7zXZ\x00"))
            self.assertGreaterEqual(len(progress_vals), 2)
            self.assertEqual(progress_vals[0], 0.0)
            self.assertEqual(progress_vals[-1], 1.0)
            self.assertEqual(progress_vals, sorted(progress_vals))

            inspected = ootw.inspect_ootw(bundle)
            self.assertEqual(inspected["manifest"]["memory_mode"], "wasm64")

            res = ootw.unpack_ootw(bundle, dst_dist, bundle_filename="custom.ootw")
            self.assertTrue(res["ok"])
            self.assertFalse(res["includes_romfs"])
            self.assertEqual((dst_dist / "hookshot.js").read_text(encoding="utf-8"), "// fake hookshot.js")
            self.assertEqual((dst_dist / "romfs" / "Actor" / "keep.bin").read_bytes(), b"KEEP")
            meta = json.loads((dst_dist / "build_meta.json").read_text(encoding="utf-8"))
            self.assertEqual(meta["source"], "ootw-upload")
            self.assertEqual(meta["bundle_filename"], "custom.ootw")

    def test_pack_with_romfs_and_reject_bad_archives(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_dist = root / "src"
            dst_dist = root / "dst"
            self._make_fake_dist(src_dist, with_romfs=True)

            bundle_romfs = root / "with_romfs.ootw"
            ootw.pack_ootw(src_dist, bundle_romfs, include_romfs=True, lzma_preset=1)
            res = ootw.unpack_ootw(bundle_romfs, dst_dist)
            self.assertTrue(res["includes_romfs"])
            self.assertEqual((dst_dist / "romfs" / "a" / "b.zs").read_bytes(), b"HELLO")

            # Non-LZMA archive is rejected
            bad_file = root / "bad.ootw"
            bad_file.write_bytes(b"not an xz archive")
            with self.assertRaises(ootw.OotwError):
                ootw.unpack_ootw(bad_file, dst_dist)

            # Path traversal member is rejected before extraction
            trav = root / "trav.ootw"
            with tarfile.open(trav, "w:xz") as tf:
                payload = b"evil"
                ti = tarfile.TarInfo("../escape.txt")
                ti.size = len(payload)
                tf.addfile(ti, __import__("io").BytesIO(payload))
            with self.assertRaises(ootw.OotwError):
                ootw.unpack_ootw(trav, dst_dist)

            # Corrupt SHA-256 digest in manifest is rejected
            tampered = root / "tampered.ootw"
            with tarfile.open(bundle_romfs, "r:xz") as src_tf, tarfile.open(tampered, "w:xz") as out_tf:
                for m in src_tf.getmembers():
                    f = src_tf.extractfile(m)
                    data = f.read() if f is not None else b""
                    if m.name == "manifest.json":
                        man = json.loads(data.decode("utf-8"))
                        man["files"]["hookshot.wasm"]["sha256"] = "0" * 64
                        data = json.dumps(man).encode("utf-8")
                        m.size = len(data)
                    out_tf.addfile(m, __import__("io").BytesIO(data) if m.isreg() else None)
            with self.assertRaises(ootw.OotwError):
                ootw.unpack_ootw(tampered, root / "dst_tampered")

    def test_build_manager_install_ootw(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_dist = root / "src"
            self._make_fake_dist(src_dist, with_romfs=False)
            bundle = root / "game.ootw"
            ootw.pack_ootw(src_dist, bundle, lzma_preset=1)

            dump_dir = root / "dump"
            dist_dir = root / "dist"
            work_dir = root / "work"
            dump_dir.mkdir()
            dist_dir.mkdir()
            work_dir.mkdir()
            cfg = ServerConfig(
                repo_root=str(ROOT),
                dump_dir=str(dump_dir),
                dist_dir=str(dist_dir),
                work_dir=str(work_dir),
            )
            mgr = WasmBuildManager(cfg)
            self.assertFalse(mgr.bundle_artifacts()["ready"])

            res = asyncio.run(mgr.install_ootw(bundle, filename="game.ootw"))
            self.assertTrue(res["ok"])
            artifacts = mgr.bundle_artifacts()
            self.assertTrue(artifacts["ready"])
            self.assertEqual(artifacts["meta"]["source"], "ootw-upload")
            self.assertEqual(mgr.build_state.status, "done")

    def test_hookshot_builder_has_ootw_target_and_ignores(self):
        runner_cs = (ROOT / "builder" / "HookshotBuilder" / "Runner.cs").read_text(encoding="utf-8")
        self.assertIn("scriptRelativePath", runner_cs)

        settings_cs = (ROOT / "builder" / "HookshotBuilder" / "BuilderSettings.cs").read_text(encoding="utf-8")
        self.assertIn("BuildTarget", settings_cs)
        self.assertIn("WasmMemoryMode", settings_cs)

        xaml = (ROOT / "builder" / "HookshotBuilder" / "MainWindow.xaml").read_text(encoding="utf-8")
        self.assertIn('x:Name="TargetBox"', xaml)
        self.assertIn('Tag="wasm"', xaml)
        self.assertIn(".ootw", xaml)

        main_cs = (ROOT / "builder" / "HookshotBuilder" / "MainWindow.xaml.cs").read_text(encoding="utf-8")
        self.assertIn("make_wasm_game.py", main_cs)
        self.assertIn("--ootw", main_cs)

        gitignore = (ROOT / ".gitignore").read_text(encoding="utf-8")
        dockerignore = (ROOT / ".dockerignore").read_text(encoding="utf-8")
        self.assertIn("*.ootw", gitignore)
        self.assertIn("*.ootw", dockerignore)


if __name__ == "__main__":
    unittest.main()
