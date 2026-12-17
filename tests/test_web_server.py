"""Unit tests for the Hookshot Docker WebRTC server and container configuration.

Runs cleanly with standard library only (no GStreamer, X11, or aiohttp runtime needed
for pure helpers, config parsing, archive safety, and container manifest checks):

    python -I -B tests/test_web_server.py
"""

import io
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from server.config import ServerConfig, parse_udp_port_range  # noqa: E402
from server.game_manager import (  # noqa: E402
    create_saves_zip,
    discover_dump,
    parse_make_game_line,
    safe_extract_zip,
)
from server.input_handler import W3C_CODE_TO_X11_KEYSYM, build_control_gamepad_step  # noqa: E402
from server.webrtc_streamer import (  # noqa: E402
    build_audio_capture_pipeline,
    build_video_capture_pipeline,
    select_video_encoder,
)


class ServerConfigTests(unittest.TestCase):
    def test_defaults(self):
        cfg = ServerConfig.from_env({})
        self.assertEqual(cfg.port, 8080)
        self.assertEqual(cfg.udp_port_range, (40000, 40100))
        self.assertEqual(cfg.stream_width, 1280)
        self.assertEqual(cfg.stream_height, 720)
        self.assertEqual(cfg.stream_fps, 60)
        self.assertEqual(cfg.stream_bitrate_kbps, 10000)
        self.assertEqual(cfg.stream_encoder, "auto")
        self.assertEqual(cfg.display_backend, "auto")
        self.assertFalse(cfg.auto_build)
        self.assertTrue(cfg.auto_start)

    def test_clamping_and_overrides(self):
        cfg = ServerConfig.from_env(
            {
                "HOOKSHOT_PORT": "9090",
                "WEBRTC_UDP_RANGE": "41000-40500",
                "STREAM_WIDTH": "99999",
                "STREAM_HEIGHT": "10",
                "STREAM_FPS": "500",
                "STREAM_BITRATE_KBPS": "50",
                "STREAM_ENCODER": "NVENC",
                "DISPLAY_BACKEND": "xvfb",
                "HOOKSHOT_JOBS": "6",
                "HOOKSHOT_AUTO_BUILD": "true",
                "HOOKSHOT_AUTO_START": "0",
                "HOOKSHOT_AUTH_TOKEN": "secret-token",
            }
        )
        self.assertEqual(cfg.port, 9090)
        self.assertEqual(cfg.udp_port_range, (40500, 41000))
        self.assertEqual(cfg.stream_width, 7680)
        self.assertEqual(cfg.stream_height, 240)
        self.assertEqual(cfg.stream_fps, 240)
        self.assertEqual(cfg.stream_bitrate_kbps, 500)
        self.assertEqual(cfg.stream_encoder, "nvenc")
        self.assertEqual(cfg.display_backend, "xvfb")
        self.assertEqual(cfg.jobs, 6)
        self.assertTrue(cfg.auto_build)
        self.assertFalse(cfg.auto_start)
        self.assertEqual(cfg.auth_token, "secret-token")

    def test_invalid_udp_range_falls_back(self):
        self.assertEqual(parse_udp_port_range("bad-range"), (40000, 40100))
        self.assertEqual(parse_udp_port_range("45000"), (45000, 45000))


class GameManagerHelpersTests(unittest.TestCase):
    def test_discover_dump_nup(self):
        with tempfile.TemporaryDirectory() as td:
            nup = Path(td) / "game.nup"
            nup.write_bytes(b"test")
            found = discover_dump(td)
            self.assertIsNotNone(found)
            self.assertEqual(found.kind, "nup")
            self.assertEqual(Path(found.path), nup)

    def test_discover_dump_nx(self):
        with tempfile.TemporaryDirectory() as td:
            nx = Path(td) / "oot.nx"
            nx.write_bytes(b"test")
            found = discover_dump(td)
            self.assertIsNotNone(found)
            self.assertEqual(found.kind, "nx")

    def test_discover_dump_folders(self):
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "exefs").mkdir()
            (Path(td) / "romfs").mkdir()
            found = discover_dump(td)
            self.assertIsNotNone(found)
            self.assertEqual(found.kind, "folders")
            self.assertTrue(found.exefs.endswith("exefs"))
            self.assertTrue(found.romfs.endswith("romfs"))

    def test_discover_dump_nested_folder(self):
        with tempfile.TemporaryDirectory() as td:
            sub = Path(td) / "my_dump"
            (sub / "exefs").mkdir(parents=True)
            (sub / "romfs").mkdir(parents=True)
            found = discover_dump(td)
            self.assertIsNotNone(found)
            self.assertEqual(found.kind, "folders")

    def test_discover_dump_empty_returns_none(self):
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / ".keep").write_text("", encoding="utf-8")
            self.assertIsNone(discover_dump(td))

    def test_parse_make_game_lines(self):
        self.assertEqual(
            parse_make_game_line("@@stage compile Compiling C code"),
            {"event": "stage", "stage": "compile", "text": "Compiling C code"},
        )
        self.assertEqual(
            parse_make_game_line("@@progress 0.425"),
            {"event": "progress", "progress": 0.425},
        )
        self.assertEqual(
            parse_make_game_line("@@plan 12 64"),
            {"event": "plan", "changed": 12, "total": 64},
        )
        self.assertEqual(
            parse_make_game_line("@@eta 180.5"),
            {"event": "eta", "seconds": 180.5},
        )
        self.assertEqual(
            parse_make_game_line("@@check ok Supported e0f3ccfa"),
            {"event": "check", "ok": True, "message": "Supported e0f3ccfa"},
        )
        self.assertEqual(
            parse_make_game_line("@@error Missing dump"),
            {"event": "error", "message": "Missing dump"},
        )
        self.assertIsNone(parse_make_game_line("plain log line"))

    def test_saves_zip_roundtrip_and_zip_slip_rejection(self):
        with tempfile.TemporaryDirectory() as src, tempfile.TemporaryDirectory() as dst:
            slot = Path(src) / "hookshot" / "save" / "slot_00"
            slot.mkdir(parents=True)
            (slot / "progress.sav").write_bytes(b"save-bytes-123")
            archive = create_saves_zip(src)
            extracted = safe_extract_zip(archive, dst)
            self.assertEqual(extracted, ["hookshot/save/slot_00/progress.sav"])
            self.assertEqual((Path(dst) / "hookshot" / "save" / "slot_00" / "progress.sav").read_bytes(), b"save-bytes-123")

        # Reject path traversal and absolute paths
        for bad_name in ("../escape.txt", "/etc/passwd", "a/../../b.sav"):
            buf = io.BytesIO()
            with zipfile.ZipFile(buf, "w") as zf:
                zf.writestr(bad_name, b"evil")
            with tempfile.TemporaryDirectory() as dst:
                with self.assertRaises(ValueError):
                    safe_extract_zip(buf.getvalue(), dst)


class InputAndWebRTCTests(unittest.TestCase):
    def test_keymap_essentials(self):
        for code in ("KeyW", "KeyA", "KeyS", "KeyD", "Space", "Enter", "Escape", "F1", "Insert", "ShiftLeft", "ArrowUp"):
            self.assertIn(code, W3C_CODE_TO_X11_KEYSYM)

    def test_control_gamepad_translation(self):
        # Idle returns None
        self.assertIsNone(build_control_gamepad_step([0] * 16, [0.0, 0.0, 0.0, 0.0]))
        # Button 1 (East -> Switch A) + W3C stick up (axes[1] = -1.0 -> Hookshot ly = +1.0)
        buttons = [0] * 16
        buttons[1] = 1
        step = build_control_gamepad_step(buttons, [0.5, -1.0, 0.0, 0.25], frames=10)
        self.assertIsNotNone(step)
        self.assertEqual(step["buttons"], ["A"])
        self.assertEqual(step["lx"], 0.5)
        self.assertEqual(step["ly"], 1.0)
        self.assertEqual(step["ry"], -0.25)
        self.assertEqual(step["frames"], 10)

    def test_encoder_selection_and_pipelines(self):
        self.assertEqual(select_video_encoder("auto", ["x264enc", "nvh264enc"]), "nvh264enc")
        self.assertEqual(select_video_encoder("auto", ["x264enc", "vah264enc"]), "vah264enc")
        self.assertEqual(select_video_encoder("x264", ["nvh264enc", "x264enc"]), "x264enc")
        self.assertEqual(select_video_encoder("nvenc", ["x264enc"]), "x264enc")

        vpipe = build_video_capture_pipeline(":99", 1280, 720, 60, 10000, "nvh264enc")
        self.assertIn("ximagesrc display-name=:99", vpipe)
        self.assertIn("nvh264enc bitrate=10000", vpipe)
        self.assertIn("tee name=vtee", vpipe)

        apipe = build_audio_capture_pipeline("hookshot_sink.monitor")
        self.assertIn("pulsesrc device=hookshot_sink.monitor", apipe)
        self.assertIn("opusenc", apipe)
        self.assertIn("tee name=atee", apipe)


class ContainerFilesTests(unittest.TestCase):
    def test_dockerfile_pins_match_linux_deps(self):
        deps_text = (ROOT / "scripts" / "linux" / "deps.sh").read_text(encoding="utf-8")
        dockerfile_text = (ROOT / "Dockerfile").read_text(encoding="utf-8")
        for var in ("VK_HEADERS", "SPIRV_HEADERS", "VMA"):
            m_deps = re.search(rf"^{var}=(\S+)", deps_text, re.M)
            m_dock = re.search(rf"^ARG {var}=(\S+)", dockerfile_text, re.M)
            self.assertIsNotNone(m_deps, f"{var} missing in deps.sh")
            self.assertIsNotNone(m_dock, f"{var} missing in Dockerfile")
            self.assertEqual(m_dock.group(1), m_deps.group(1))

    def test_dockerignore_excludes_game_files(self):
        ignore = (ROOT / ".dockerignore").read_text(encoding="utf-8").splitlines()
        for pattern in ("work/", "gen/", "romfs/", "exefs/", "*.nup", "*.nx", "*.sav", "*.keys", "server-data/", ".env"):
            self.assertIn(pattern, ignore)

    def test_shell_scripts_use_lf_line_endings(self):
        for rel in ("server/entrypoint.sh", "server/start_display.sh"):
            raw = (ROOT / rel).read_bytes()
            self.assertNotIn(b"\r", raw, f"{rel} must use Unix LF line endings only")
            self.assertTrue(raw.startswith(b"#!/bin/bash\n"), f"{rel} must start with #!/bin/bash")


if __name__ == "__main__":
    unittest.main()
