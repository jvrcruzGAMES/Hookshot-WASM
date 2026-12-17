"""Unit tests for Hookshot Emscripten WASM build tooling, COOP/COEP server, and WebGPU exports.

Standard library only (runs cleanly on Windows and Linux without aiohttp or emcc):

    python -I -B tests/test_web_server.py
"""

from pathlib import Path
import re
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from server.build_manager import (  # noqa: E402
    discover_dump,
    parse_make_game_line,
    resolve_romfs_file,
)
from server.config import ServerConfig  # noqa: E402
from wasm import build_wasm, make_wasm_game, rtgen_wasm  # noqa: E402


class WasmServerConfigTests(unittest.TestCase):
    def test_defaults_and_overrides(self):
        cfg = ServerConfig.from_env({})
        self.assertEqual(cfg.port, 8080)
        self.assertEqual(cfg.memory_mode, "wasm64")
        self.assertEqual(cfg.language, "en-US")
        self.assertFalse(cfg.auto_build)
        self.assertFalse(hasattr(cfg, "udp_port_range"))

        cfg2 = ServerConfig.from_env(
            {
                "HOOKSHOT_PORT": "9091",
                "WASM_MEMORY_MODE": "WASM32",
                "HOOKSHOT_LANGUAGE": "ja",
                "HOOKSHOT_JOBS": "8",
                "HOOKSHOT_AUTO_BUILD": "true",
                "HOOKSHOT_AUTH_TOKEN": "tok",
            }
        )
        self.assertEqual(cfg2.port, 9091)
        self.assertEqual(cfg2.memory_mode, "wasm32")
        self.assertEqual(cfg2.language, "ja")
        self.assertEqual(cfg2.jobs, 8)
        self.assertTrue(cfg2.auto_build)
        self.assertEqual(cfg2.auth_token, "tok")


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


if __name__ == "__main__":
    unittest.main()
