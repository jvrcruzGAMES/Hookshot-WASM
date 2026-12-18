"""Unit tests for Hookshot Emscripten WASM build tooling, COOP/COEP server, and WebGPU exports.

Standard library only (runs cleanly on Windows and Linux without aiohttp or emcc):

    python -I -B tests/test_web_server.py
"""

import asyncio
import errno
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from server.build_manager import (  # noqa: E402
    ChunkOffsetError,
    ChunkedUploadStore,
    UploadTooLargeError,
    WasmBuildManager,
    discover_dump,
    discover_local_ootw,
    parse_make_game_line,
    resolve_local_ootw_path,
    resolve_romfs_file,
)
from server.config import ServerConfig, derive_auth_cookie, verify_auth_credentials  # noqa: E402
from wasm import build_wasm, make_wasm_game, ootw, rtgen_wasm  # noqa: E402


class WasmServerConfigTests(unittest.TestCase):
    def test_defaults_and_overrides(self):
        cfg = ServerConfig.from_env({})
        self.assertEqual(cfg.port, 8080)
        self.assertEqual(cfg.memory_mode, "wasm64")
        self.assertEqual(cfg.language, "en-US")
        self.assertFalse(cfg.auto_build)
        self.assertEqual(cfg.max_upload_mb, 0)
        self.assertEqual(cfg.import_dirs, ())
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
                "HOOKSHOT_IMPORT_DIRS": os.pathsep.join(["/srv/bundles", "/data/dump"]),
            }
        )
        self.assertEqual(cfg2.port, 9091)
        self.assertEqual(cfg2.memory_mode, "wasm32")
        self.assertEqual(cfg2.language, "ja")
        self.assertEqual(cfg2.jobs, 8)
        self.assertTrue(cfg2.auto_build)
        self.assertEqual(cfg2.auth_token, "tok")
        self.assertEqual(cfg2.max_upload_mb, 8192)
        self.assertEqual(cfg2.import_dirs, ("/srv/bundles", "/data/dump"))

    def test_auth_credentials_header_query_and_cookie(self):
        self.assertTrue(verify_auth_credentials(""))
        secret = "s3cr3t-token"
        cookie = derive_auth_cookie(secret)
        self.assertNotEqual(cookie, secret)
        self.assertEqual(cookie, derive_auth_cookie(secret))

        self.assertTrue(verify_auth_credentials(secret, authorization=f"Bearer {secret}"))
        self.assertTrue(verify_auth_credentials(secret, query_token=secret))
        self.assertTrue(verify_auth_credentials(secret, cookie_value=cookie))

        self.assertFalse(verify_auth_credentials(secret))
        self.assertFalse(verify_auth_credentials(secret, authorization="Bearer wrong"))
        self.assertFalse(verify_auth_credentials(secret, query_token="wrong"))
        self.assertFalse(verify_auth_credentials(secret, cookie_value=secret))

        app_js = (ROOT / "server" / "static" / "app.js").read_text(encoding="utf-8")
        self.assertIn('authUrl("/wasm/hookshot.js")', app_js)
        self.assertIn("/api/auth/login", app_js)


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
        self.assertIn("-O0", l32)
        self.assertIn("-sMAXIMUM_MEMORY=4294967296", l32)
        self.assertNotIn("-sMEMORY64=1", l32)

        lifted_f = build_wasm.wasm_lifted_flags(c64, use_light_passes=True, use_split_giants=True)
        self.assertIn("-rotation-max-header-size=0", lifted_f)
        self.assertTrue(any(f.startswith("-opt-disable=") for f in lifted_f))
        self.assertTrue(any(f.startswith("-DHOOKSHOT_WASM_SPLIT=") for f in lifted_f))

        with tempfile.TemporaryDirectory() as td:
            rt_dir = rtgen_wasm.generate(Path(td) / "rt")
            gen_dir = Path(td) / "gen"
            gen_dir.mkdir()
            srcs = build_wasm.collect_wasm_sources(ROOT, gen_dir, rt_dir)
            self.assertTrue(srcs["web_host"])
            self.assertTrue(srcs["wgpu"])
            self.assertTrue(srcs["suyu"])

            fake_js = Path(td) / "hookshot.js"
            fake_js.write_text("importJsDevice: (d, parentPtr = 0) => _emwgpuCreateQueue(parentPtr);\n", encoding="utf-8")
            self.assertEqual(build_wasm.patch_wasm64_js(fake_js, "wasm32"), 0)
            self.assertEqual(build_wasm.patch_wasm64_js(fake_js, "wasm64"), 1)
            self.assertIn("parentPtr = 0n)", fake_js.read_text(encoding="utf-8"))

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
    def _make_fake_dist(self, dist: Path, *, with_romfs: bool = False, with_aux: bool = False) -> None:
        dist.mkdir(parents=True, exist_ok=True)
        (dist / "hookshot.js").write_text("// fake hookshot.js", encoding="utf-8")
        (dist / "hookshot.wasm").write_bytes(b"\x00asm\x01\x00\x00\x00" + b"W" * 64)
        (dist / "image.bin").write_bytes(b"IMG" * 1024)
        (dist / "romfs_index.json").write_text('{"a/b.zs":5}', encoding="utf-8")
        (dist / "build_meta.json").write_text('{"memory_mode":"wasm64","language":"en-US","romfs_files":1}', encoding="utf-8")
        if with_romfs:
            (dist / "romfs" / "a").mkdir(parents=True, exist_ok=True)
            (dist / "romfs" / "a" / "b.zs").write_bytes(b"HELLO")
        if with_aux:
            (dist / "teleport_places.bin").write_bytes(b"TPP2\x00\x00\x00\x00")
            (dist / "texts").mkdir(parents=True, exist_ok=True)
            (dist / "texts" / "en-US.zs").write_bytes(b"TEXTS")
            (dist / "prompts").mkdir(parents=True, exist_ok=True)
            (dist / "prompts" / "pad.bin").write_bytes(b"PROMPTS")
            (dist / "wheel").mkdir(parents=True, exist_ok=True)
            (dist / "wheel" / "icons.bin").write_bytes(b"ICONS")
            (dist / "mods" / "00-dump-repair").mkdir(parents=True, exist_ok=True)
            (dist / "mods" / "00-dump-repair" / "fix.txt").write_text("ok", encoding="utf-8")

    def test_pack_defaults_zstd_level19_includes_romfs_and_aux_assets(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_dist = root / "src_dist"
            dst_dist = root / "dst_dist"
            self._make_fake_dist(src_dist, with_romfs=True, with_aux=True)
            (src_dist / "romfs_index.json").unlink()  # Verify unpack synthesizes romfs_index.json if absent

            progress_vals: list[float] = []
            bundle = root / "hookshot.ootw"
            packed = ootw.pack_ootw(src_dist, bundle, zstd_threads=1, on_progress=progress_vals.append)

            self.assertEqual(packed["format"], "ootw")
            self.assertEqual(packed["compression"], "zstd")
            self.assertEqual(packed["compression_level"], 19)
            self.assertTrue(packed["includes_romfs"])
            self.assertEqual(packed["romfs_files"], 1)
            self.assertTrue(bundle.read_bytes().startswith(ootw.ZSTD_MAGIC))
            self.assertGreaterEqual(len(progress_vals), 2)
            self.assertEqual(progress_vals[0], 0.0)
            self.assertEqual(progress_vals[-1], 1.0)
            self.assertEqual(progress_vals, sorted(progress_vals))

            inspected = ootw.inspect_ootw(bundle)
            self.assertEqual(inspected["compression"], "zstd")
            self.assertEqual(inspected["manifest"]["compression_level"], 19)

            res = ootw.unpack_ootw(bundle, dst_dist, bundle_filename="full.ootw")
            self.assertTrue(res["ok"])
            self.assertTrue(res["includes_romfs"])
            self.assertEqual(res["compression"], "zstd")
            self.assertEqual((dst_dist / "romfs" / "a" / "b.zs").read_bytes(), b"HELLO")
            self.assertEqual((dst_dist / "teleport_places.bin").read_bytes(), b"TPP2\x00\x00\x00\x00")
            self.assertEqual((dst_dist / "texts" / "en-US.zs").read_bytes(), b"TEXTS")
            self.assertEqual((dst_dist / "prompts" / "pad.bin").read_bytes(), b"PROMPTS")
            self.assertEqual((dst_dist / "wheel" / "icons.bin").read_bytes(), b"ICONS")
            self.assertEqual((dst_dist / "mods" / "00-dump-repair" / "fix.txt").read_text(encoding="utf-8"), "ok")
            self.assertEqual(json.loads((dst_dist / "romfs_index.json").read_text(encoding="utf-8")), {"a/b.zs": 5})

            meta = json.loads((dst_dist / "build_meta.json").read_text(encoding="utf-8"))
            self.assertEqual(meta["source"], "ootw-upload")
            self.assertEqual(meta["compression"], "zstd")
            self.assertEqual(meta["bundle_filename"], "full.ootw")

    def test_pack_external_romfs_and_preserve_when_omitted(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_dist = root / "src_dist"
            dst_dist = root / "dst_dist"
            ext_romfs = root / "external_romfs"
            self._make_fake_dist(src_dist, with_romfs=False)
            (ext_romfs / "Stage").mkdir(parents=True, exist_ok=True)
            (ext_romfs / "Stage" / "demo.zs").write_bytes(b"DEMO")

            # Pack with explicit romfs_dir (no symlink in dist)
            full_bundle = root / "ext.ootw"
            packed = ootw.pack_ootw(src_dist, full_bundle, romfs_dir=ext_romfs, zstd_level=1, zstd_threads=1)
            self.assertTrue(packed["includes_romfs"])
            res = ootw.unpack_ootw(full_bundle, dst_dist)
            self.assertEqual((dst_dist / "romfs" / "Stage" / "demo.zs").read_bytes(), b"DEMO")

            # Pre-existing romfs inside server dist should be preserved when bundle omits romfs/
            lite_bundle = root / "lite.ootw"
            ootw.pack_ootw(src_dist, lite_bundle, include_romfs=False, compression="lzma", lzma_preset=0)
            self.assertTrue(lite_bundle.read_bytes().startswith(ootw.XZ_MAGIC))
            res_lite = ootw.unpack_ootw(lite_bundle, dst_dist)
            self.assertFalse(res_lite["includes_romfs"])
            self.assertEqual(res_lite["compression"], "lzma")
            self.assertEqual((dst_dist / "romfs" / "Stage" / "demo.zs").read_bytes(), b"DEMO")

    def test_reject_bad_zstd_archives_traversal_and_tampered_sha256(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_dist = root / "src"
            dst_dist = root / "dst"
            self._make_fake_dist(src_dist, with_romfs=True)

            bundle = root / "good.ootw"
            ootw.pack_ootw(src_dist, bundle, zstd_level=1, zstd_threads=1)

            # Corrupt / unknown magic rejected
            bad_file = root / "bad.ootw"
            bad_file.write_bytes(b"not a zstd archive")
            with self.assertRaises(ootw.OotwError):
                ootw.unpack_ootw(bad_file, dst_dist)

            # Path traversal member in Zstandard archive is rejected before extraction
            trav = root / "trav.ootw"
            with ootw._open_zstd_writer(trav, level=1, threads=1) as zw:
                with tarfile.open(fileobj=zw, mode="w|") as tf:
                    payload = b"evil"
                    ti = tarfile.TarInfo("../escape.txt")
                    ti.size = len(payload)
                    tf.addfile(ti, __import__("io").BytesIO(payload))
            with self.assertRaises(ootw.OotwError):
                ootw.unpack_ootw(trav, dst_dist)

            # Corrupt SHA-256 digest in manifest is rejected
            tampered = root / "tampered.ootw"
            with ootw._open_archive_tar(bundle) as (_comp, src_tf):
                with ootw._open_zstd_writer(tampered, level=1, threads=1) as zw:
                    with tarfile.open(fileobj=zw, mode="w|") as out_tf:
                        for m in src_tf:
                            f = src_tf.extractfile(m) if m.isreg() else None
                            data = f.read() if f is not None else b""
                            if f is not None:
                                f.close()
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
            self._make_fake_dist(src_dist, with_romfs=True)
            bundle = root / "game.ootw"
            ootw.pack_ootw(src_dist, bundle, zstd_level=1, zstd_threads=1)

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
            self.assertTrue(res["includes_romfs"])
            self.assertEqual(res["compression"], "zstd")
            artifacts = mgr.bundle_artifacts()
            self.assertTrue(artifacts["ready"])
            self.assertTrue(artifacts["romfs_ready"])
            self.assertEqual(artifacts["meta"]["source"], "ootw-upload")
            self.assertEqual(mgr.build_state.status, "done")

    def test_hookshot_builder_has_ootw_target_and_ignores(self):
        runner_cs = (ROOT / "builder" / "HookshotBuilder" / "Runner.cs").read_text(encoding="utf-8")
        self.assertIn("scriptRelativePath", runner_cs)

        settings_cs = (ROOT / "builder" / "HookshotBuilder" / "BuilderSettings.cs").read_text(encoding="utf-8")
        self.assertIn("BuildTarget", settings_cs)
        self.assertIn("WasmMemoryMode", settings_cs)
        self.assertIn("WasmCompiledOnly", settings_cs)

        xaml = (ROOT / "builder" / "HookshotBuilder" / "MainWindow.xaml").read_text(encoding="utf-8")
        self.assertIn('x:Name="TargetBox"', xaml)
        self.assertIn('Tag="wasm"', xaml)
        self.assertIn('x:Name="WasmCompiledOnlyTick"', xaml)
        self.assertIn(".ootw", xaml)

        main_cs = (ROOT / "builder" / "HookshotBuilder" / "MainWindow.xaml.cs").read_text(encoding="utf-8")
        self.assertIn("make_wasm_game.py", main_cs)
        self.assertIn("--ootw", main_cs)
        self.assertIn("--compiled-only", main_cs)

        gitignore = (ROOT / ".gitignore").read_text(encoding="utf-8")
        dockerignore = (ROOT / ".dockerignore").read_text(encoding="utf-8")
        self.assertIn("*.ootw", gitignore)
        self.assertIn("*.ootw", dockerignore)

    def test_pack_and_unpack_compiled_only_preserves_existing_data(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            full_dist = root / "full_dist"
            update_dist = root / "update_dist"
            srv_dist = root / "srv_dist"
            self._make_fake_dist(full_dist, with_romfs=True, with_aux=True)
            self._make_fake_dist(update_dist, with_romfs=True, with_aux=True)
            (update_dist / "hookshot.js").write_text("// updated hookshot.js", encoding="utf-8")
            (update_dist / "hookshot.wasm").write_bytes(b"\x00asm\x01\x00\x00\x00" + b"NEW!")

            # Install initial full bundle onto server dist
            full_bundle = root / "full.ootw"
            ootw.pack_ootw(full_dist, full_bundle, zstd_level=1, zstd_threads=1)
            ootw.unpack_ootw(full_bundle, srv_dist)

            # Pack compiled-only bundle (excludes romfs/, romfs_index.json, teleport_places.bin, texts/, prompts/, wheel/, mods/)
            code_bundle = root / "code_only.ootw"
            packed = ootw.pack_ootw(
                update_dist,
                code_bundle,
                include_romfs=False,
                include_data=False,
                zstd_level=1,
                zstd_threads=1,
            )
            self.assertTrue(packed["compiled_only"])
            self.assertFalse(packed["includes_romfs"])
            for excluded in ("romfs/a/b.zs", "romfs_index.json", "teleport_places.bin", "texts/en-US.zs", "wheel/icons.bin"):
                self.assertNotIn(excluded, packed["files"])
            for included in ("hookshot.js", "hookshot.wasm", "image.bin"):
                self.assertIn(included, packed["files"])

            # Unpack compiled-only update onto server dist; compiled files update, existing data is preserved
            res = ootw.unpack_ootw(code_bundle, srv_dist, bundle_filename="code_only.ootw")
            self.assertTrue(res["ok"])
            self.assertTrue(res["compiled_only"])
            self.assertFalse(res["includes_romfs"])
            self.assertEqual((srv_dist / "hookshot.js").read_text(encoding="utf-8"), "// updated hookshot.js")
            self.assertEqual((srv_dist / "romfs" / "a" / "b.zs").read_bytes(), b"HELLO")
            self.assertEqual((srv_dist / "teleport_places.bin").read_bytes(), b"TPP2\x00\x00\x00\x00")
            self.assertEqual((srv_dist / "texts" / "en-US.zs").read_bytes(), b"TEXTS")
            self.assertEqual((srv_dist / "wheel" / "icons.bin").read_bytes(), b"ICONS")
            self.assertEqual(json.loads((srv_dist / "romfs_index.json").read_text(encoding="utf-8")), {"a/b.zs": 5})

            meta = json.loads((srv_dist / "build_meta.json").read_text(encoding="utf-8"))
            self.assertTrue(meta["includes_romfs"])
            self.assertEqual(meta["romfs_files"], 1)
            self.assertTrue(meta["compiled_only"])

    def test_default_wasm_jobs_and_cache_key_migration(self):
        self.assertEqual(build_wasm.default_wasm_jobs({"HOOKSHOT_JOBS": "6"}, cpu_count=20, total_ram_gb=32), 6)
        self.assertEqual(build_wasm.default_wasm_jobs({}, cpu_count=20, total_ram_gb=31.7), 15)
        self.assertEqual(build_wasm.default_wasm_jobs({"HOOKSHOT_MEM_LIMIT_GB": "14"}, cpu_count=20, total_ram_gb=64), 7)
        self.assertEqual(build_wasm.default_wasm_jobs({}, cpu_count=4, total_ram_gb=64), 3)

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "unit.c"
            obj = root / "unit.o"
            src.write_text("int f(void) { return 1; }\n", encoding="utf-8")
            obj.write_bytes(b"ELFOBJ")
            flags = ["-O1"]
            legacy = build_wasm._legacy_mtime_key(src, flags)
            content = build_wasm._obj_key(src, flags)
            self.assertNotEqual(legacy, content)
            key_file = Path(str(obj) + ".key")
            key_file.write_text(legacy, encoding="utf-8")

            # Legacy mtime key hits cache AND migrates to content hash
            hit_src, elapsed = build_wasm._compile_one("false_compiler", src, obj, flags)
            self.assertEqual(hit_src, src)
            self.assertEqual(elapsed, 0.0)
            self.assertEqual(key_file.read_text(encoding="utf-8"), content)

            # Updating mtime without changing contents still hits content-hashed cache
            now_ns = src.stat().st_mtime_ns + 5_000_000_000
            os.utime(src, ns=(now_ns, now_ns))
            _, elapsed2 = build_wasm._compile_one("false_compiler", src, obj, flags)
            self.assertEqual(elapsed2, 0.0)

    def test_find_image_bin_and_can_reuse_lift(self):
        with tempfile.TemporaryDirectory() as td:
            work = Path(td) / "work"
            exefs = work / "dump" / "exefs"
            exefs.mkdir(parents=True)
            (exefs / "main").write_bytes(b"NSO0_MAIN_TEST")

            gen = work / "sa" / "gen"
            gen.mkdir(parents=True)
            for name in ("a64_fpx.h", "hos_image.c", "nvn2_exports.c", "code_000.c"):
                (gen / name).write_text("/* ok */", encoding="utf-8")

            self.assertIsNone(make_wasm_game.find_image_bin(work))
            self.assertFalse(make_wasm_game.can_reuse_lift(work, exefs))

            sa_image = work / "sa" / "image" / "image.bin"
            sa_image.parent.mkdir(parents=True)
            sa_image.write_bytes(b"IMAGEBIN")
            self.assertEqual(make_wasm_game.find_image_bin(work), sa_image)

            # Legacy lift without stamp is adopted and reused
            self.assertTrue(make_wasm_game.can_reuse_lift(work, exefs))
            self.assertTrue((work / "sa" / ".wasm_lift_stamp").is_file())

            # Changing exefs/main invalidates reuse
            (exefs / "main").write_bytes(b"NSO0_DIFFERENT")
            self.assertFalse(make_wasm_game.can_reuse_lift(work, exefs))

    def test_unpack_stages_inside_dist_and_handles_exdev(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_dist = root / "src_dist"
            src_dist.mkdir()
            (src_dist / "hookshot.js").write_text("console.log('ok');", encoding="utf-8")
            (src_dist / "hookshot.wasm").write_bytes(b"\x00asm\x01\x00\x00\x00")
            (src_dist / "image.bin").write_bytes(b"IMG")
            bundle = root / "bundle.ootw"
            ootw.pack_ootw(src_dist, bundle, include_romfs=False, zstd_level=1, zstd_threads=1)

            parent_ro = root / "ro_parent"
            parent_ro.mkdir()
            dst_dist = parent_ro / "dist"
            dst_dist.mkdir()

            seen_stage_dirs: list[str] = []
            real_mkdtemp = tempfile.mkdtemp

            def track_mkdtemp(*args, **kwargs):
                seen_stage_dirs.append(str(kwargs.get("dir", "")))
                return real_mkdtemp(*args, **kwargs)

            with mock.patch("wasm.ootw.tempfile.mkdtemp", side_effect=track_mkdtemp):
                res = ootw.unpack_ootw(bundle, dst_dist)

            self.assertTrue(res["ok"])
            self.assertEqual(seen_stage_dirs, [str(dst_dist.resolve())])
            self.assertEqual(list(dst_dist.glob(".ootw_stage_*")), [])
            self.assertEqual(list(parent_ro.glob(".ootw_stage_*")), [])
            self.assertTrue((dst_dist / "hookshot.js").is_file())

            # Verify EXDEV fallback for both files and directories
            xdev_src = root / "xdev_src"
            xdev_dst = root / "xdev_dst"
            xdev_src.mkdir()
            xdev_dst.mkdir()
            f_src = xdev_src / "hookshot.js"
            f_src.write_text("new", encoding="utf-8")
            f_dst = xdev_dst / "hookshot.js"
            f_dst.write_text("old", encoding="utf-8")
            d_src = xdev_src / "romfs"
            d_src.mkdir()
            (d_src / "a.txt").write_text("rom", encoding="utf-8")
            d_dst = xdev_dst / "romfs"
            d_dst.mkdir()
            (d_dst / "stale.txt").write_text("stale", encoding="utf-8")

            real_replace = os.replace

            def exdev_across_dirs(s, d):
                if Path(s).parent != Path(d).parent:
                    raise OSError(errno.EXDEV, "Invalid cross-device link")
                return real_replace(s, d)

            with mock.patch("wasm.ootw.os.replace", side_effect=exdev_across_dirs):
                ootw._replace_path(f_src, f_dst)
                ootw._replace_path(d_src, d_dst)

            self.assertFalse(f_src.exists())
            self.assertEqual(f_dst.read_text(encoding="utf-8"), "new")
            self.assertFalse(d_src.exists())
            self.assertTrue((d_dst / "a.txt").is_file())
            self.assertFalse((d_dst / "stale.txt").exists())

    def test_chunked_upload_store_lifecycle_retry_offset_and_cancel(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_dist = root / "src"
            self._make_fake_dist(src_dist, with_romfs=True)
            bundle = root / "chunked.ootw"
            ootw.pack_ootw(src_dist, bundle, zstd_level=1, zstd_threads=1)
            raw = bundle.read_bytes()

            work_dir = root / "work"
            dist_dir = root / "dist"
            dump_dir = root / "dump"
            work_dir.mkdir()
            dist_dir.mkdir()
            dump_dir.mkdir()

            store = ChunkedUploadStore(work_dir)
            with self.assertRaises(UploadTooLargeError):
                store.init_upload("too_big.ootw", len(raw), max_bytes=len(raw) - 1)

            sess = store.init_upload("sub/dir\\chunked.ootw", len(raw), chunk_size=2 * 1024 * 1024)
            uid = sess["upload_id"]
            self.assertEqual(sess["filename"], "chunked.ootw")

            mid = len(raw) // 2
            with self.assertRaises(ChunkOffsetError) as ctx:
                store.write_chunk(uid, mid, raw[mid:])
            self.assertEqual(ctx.exception.expected_offset, 0)

            res1 = store.write_chunk(uid, 0, raw[:mid])
            self.assertEqual(res1["received"], mid)

            # Simulate failed/truncated chunk 2 followed by clean retry at mid
            store.write_chunk(uid, mid, raw[mid : mid + 5])
            res2 = store.write_chunk(uid, mid, raw[mid:])
            self.assertEqual(res2["received"], len(raw))

            part_path, fname = store.complete_upload(uid)
            self.assertEqual(fname, "chunked.ootw")
            cfg = ServerConfig(
                repo_root=str(ROOT),
                dump_dir=str(dump_dir),
                dist_dir=str(dist_dir),
                work_dir=str(work_dir),
            )
            mgr = WasmBuildManager(cfg)
            install_res = asyncio.run(mgr.install_ootw(part_path, filename=fname))
            self.assertTrue(install_res["ok"])
            self.assertTrue(mgr.bundle_artifacts()["ready"])
            self.assertTrue(mgr.bundle_artifacts()["romfs_ready"])

            self.assertTrue(store.cleanup(uid))
            self.assertFalse(part_path.exists())

            sess2 = store.init_upload("cancel.ootw", 128)
            self.assertTrue(store.cleanup(sess2["upload_id"]))
            self.assertFalse(store.cleanup(sess2["upload_id"]))

    def test_local_ootw_discover_and_import(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src_dist = root / "src"
            self._make_fake_dist(src_dist, with_romfs=True)

            dump_dir = root / "dump"
            work_dir = root / "work"
            dist_dir = root / "dist"
            other_dir = root / "other"
            for d in (dump_dir, work_dir, dist_dir, other_dir):
                d.mkdir()
            (work_dir / ".uploads").mkdir()

            bundle_in_dump = dump_dir / "nested" / "game.ootw"
            bundle_in_dump.parent.mkdir()
            ootw.pack_ootw(src_dist, bundle_in_dump, zstd_level=1, zstd_threads=1)
            ootw.pack_ootw(src_dist, work_dir / ".uploads" / "hidden.ootw", zstd_level=1, zstd_threads=1)
            outside_bundle = other_dir / "outside.ootw"
            ootw.pack_ootw(src_dist, outside_bundle, zstd_level=1, zstd_threads=1)
            not_ootw = dump_dir / "readme.txt"
            not_ootw.write_text("hi", encoding="utf-8")

            found = discover_local_ootw([dump_dir, work_dir, dist_dir])
            self.assertEqual([Path(item["path"]) for item in found], [bundle_in_dump.resolve()])

            with self.assertRaises(ootw.OotwError):
                resolve_local_ootw_path(str(not_ootw))
            with self.assertRaises(ootw.OotwError):
                resolve_local_ootw_path(str(outside_bundle), allowed_roots=[dump_dir])

            cfg = ServerConfig(
                repo_root=str(ROOT),
                dump_dir=str(dump_dir),
                dist_dir=str(dist_dir),
                work_dir=str(work_dir),
                import_dirs=(str(dump_dir),),
            )
            mgr = WasmBuildManager(cfg)
            self.assertEqual(len(mgr.list_local_ootw()), 1)

            bad = asyncio.run(mgr.import_local_ootw(str(outside_bundle)))
            self.assertFalse(bad["ok"])

            ok = asyncio.run(mgr.import_local_ootw(str(bundle_in_dump)))
            self.assertTrue(ok["ok"])
            self.assertTrue(bundle_in_dump.is_file())  # Source .ootw is preserved
            self.assertTrue(mgr.bundle_artifacts()["ready"])
            self.assertEqual((dist_dir / "romfs" / "a" / "b.zs").read_bytes(), b"HELLO")


if __name__ == "__main__":
    unittest.main()
