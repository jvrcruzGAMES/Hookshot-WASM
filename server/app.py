"""aiohttp HTTP/WebSocket server for Hookshot browser streaming and container management."""

from __future__ import annotations

import asyncio
import hmac
import json
import logging
import os
import sys
from typing import Any

from aiohttp import WSMsgType, web

# Ensure repo root is importable even when invoked via `python3 -u /app/server/app.py`
REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if REPO_ROOT not in sys.path:
    sys.path.insert(0, REPO_ROOT)

from server.config import ServerConfig  # noqa: E402
from server.control_client import ControlBridgeClient, ControlBridgeError  # noqa: E402
from server.game_manager import (  # noqa: E402
    GameManager,
    create_saves_zip,
    discover_dump,
    safe_extract_zip,
)
from server.input_handler import InputHandler  # noqa: E402
from server.webrtc_streamer import WebRTCManager  # noqa: E402

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
)
LOGGER = logging.getLogger("hookshot.server")
STATIC_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")


def _check_auth(request: web.Request, token: str) -> bool:
    if not token:
        return True
    header = request.headers.get("Authorization", "")
    if header.startswith("Bearer "):
        candidate = header[len("Bearer ") :].strip()
        if hmac.compare_digest(candidate, token):
            return True
    q_token = request.query.get("token", "")
    if q_token and hmac.compare_digest(q_token, token):
        return True
    return False


def create_app(config: ServerConfig | None = None) -> web.Application:
    cfg = config or ServerConfig.from_env()
    control = ControlBridgeClient(cfg.control_socket)
    input_handler = InputHandler(display_name=cfg.display, control_client=control)
    webrtc = WebRTCManager(cfg, input_handler)
    ws_clients: set[web.WebSocketResponse] = set()

    async def broadcast(payload: dict[str, Any]) -> None:
        if not ws_clients:
            return
        text = json.dumps(payload, separators=(",", ":"))
        dead: list[web.WebSocketResponse] = []
        for ws in list(ws_clients):
            if ws.closed:
                dead.append(ws)
                continue
            try:
                await ws.send_str(text)
            except Exception:
                dead.append(ws)
        for ws in dead:
            ws_clients.discard(ws)

    manager = GameManager(cfg, control, on_event=broadcast)

    @web.middleware
    async def auth_middleware(request: web.Request, handler: Any) -> web.StreamResponse:
        path = request.path
        if path in ("/api/health",) or not (path.startswith("/api/") or path == "/ws"):
            return await handler(request)
        if not _check_auth(request, cfg.auth_token):
            return web.json_response({"ok": False, "error": "unauthorized"}, status=401)
        return await handler(request)

    app = web.Application(middlewares=[auth_middleware], client_max_size=64 * 1024 * 1024)
    app["config"] = cfg
    app["manager"] = manager
    app["webrtc"] = webrtc
    app["input"] = input_handler

    async def handle_health(_request: web.Request) -> web.Response:
        return web.json_response(
            {
                "ok": True,
                "webrtc_available": webrtc.available,
                "encoder": webrtc.encoder_name,
                "game_built": manager.is_game_built(),
                "game_running": manager.is_game_running(),
            }
        )

    async def handle_status(_request: web.Request) -> web.Response:
        data = await manager.get_status()
        data["webrtc"] = {
            "available": webrtc.available,
            "encoder": webrtc.encoder_name,
            "peers": webrtc.peer_count,
            "error": webrtc.last_error,
            "gamepad_backend": input_handler.gamepad_backend_name,
            "x11_available": input_handler.x11.available,
        }
        data["auth_required"] = bool(cfg.auth_token)
        return web.json_response(data)

    async def handle_logs(request: web.Request) -> web.Response:
        try:
            limit = int(request.query.get("limit", "250"))
        except ValueError:
            limit = 250
        return web.json_response({"lines": manager.recent_logs(limit=limit)})

    async def handle_dump_check(_request: web.Request) -> web.Response:
        res = await manager.check_dump()
        return web.json_response(res, status=200 if res.get("ok") else 400)

    async def handle_build_start(request: web.Request) -> web.Response:
        body: dict[str, Any] = {}
        if request.can_read_body:
            try:
                body = await request.json()
            except Exception:
                body = {}
        lang = body.get("language")
        jobs = body.get("jobs")
        if jobs is not None:
            try:
                jobs = int(jobs)
            except (TypeError, ValueError):
                jobs = None
        res = await manager.start_build(language=lang, jobs=jobs)
        return web.json_response(res, status=200 if res.get("started") else 400)

    async def handle_build_cancel(_request: web.Request) -> web.Response:
        res = await manager.cancel_build()
        return web.json_response(res, status=200 if res.get("cancelled") else 400)

    async def handle_game_start(_request: web.Request) -> web.Response:
        res = await manager.start_game()
        return web.json_response(res, status=200 if res.get("started") else 400)

    async def handle_game_stop(_request: web.Request) -> web.Response:
        res = await manager.stop_game()
        return web.json_response(res, status=200 if res.get("stopped") else 400)

    async def handle_game_restart(_request: web.Request) -> web.Response:
        res = await manager.restart_game()
        return web.json_response(res, status=200 if res.get("started") else 400)

    async def handle_saves_list(_request: web.Request) -> web.Response:
        if control.available():
            try:
                res = await asyncio.to_thread(control.saves)
                return web.json_response({"ok": True, "source": "bridge", "saves": res})
            except ControlBridgeError:
                pass
        files: list[str] = []
        if os.path.isdir(cfg.saves_dir):
            for dirpath, _dirs, fnames in os.walk(cfg.saves_dir):
                for fn in sorted(fnames):
                    files.append(os.path.relpath(os.path.join(dirpath, fn), cfg.saves_dir).replace(os.sep, "/"))
        return web.json_response({"ok": True, "source": "disk", "files": files})

    async def handle_saves_download(_request: web.Request) -> web.Response:
        archive = await asyncio.to_thread(create_saves_zip, cfg.saves_dir)
        return web.Response(
            body=archive,
            content_type="application/zip",
            headers={"Content-Disposition": 'attachment; filename="hookshot-saves.zip"'},
        )

    async def handle_saves_upload(request: web.Request) -> web.Response:
        data = await request.read()
        if not data:
            return web.json_response({"ok": False, "error": "Empty upload"}, status=400)
        try:
            extracted = await asyncio.to_thread(safe_extract_zip, data, cfg.saves_dir)
        except Exception as exc:
            return web.json_response({"ok": False, "error": str(exc)}, status=400)
        return web.json_response({"ok": True, "extracted": extracted, "count": len(extracted)})

    async def handle_options_get(request: web.Request) -> web.Response:
        if not control.available():
            return web.json_response({"ok": False, "error": "Game control bridge unavailable"}, status=503)
        name = request.query.get("name")
        try:
            res = await asyncio.to_thread(control.option_get, name)
            return web.json_response(res)
        except ControlBridgeError as exc:
            return web.json_response({"ok": False, "error": str(exc)}, status=400)

    async def handle_options_set(request: web.Request) -> web.Response:
        if not control.available():
            return web.json_response({"ok": False, "error": "Game control bridge unavailable"}, status=503)
        body = await request.json()
        name = str(body.get("name") or "")
        value = body.get("value")
        if not name or value is None:
            return web.json_response({"ok": False, "error": "name and value required"}, status=400)
        try:
            res = await asyncio.to_thread(control.option_set, name, value)
            return web.json_response(res)
        except ControlBridgeError as exc:
            return web.json_response({"ok": False, "error": str(exc)}, status=400)

    async def handle_ws(request: web.Request) -> web.WebSocketResponse:
        ws = web.WebSocketResponse(heartbeat=20.0)
        await ws.prepare(request)
        ws_clients.add(ws)
        loop = asyncio.get_running_loop()
        active_peer_id: str | None = None

        async def send_json(obj: dict[str, Any]) -> None:
            if not ws.closed:
                await ws.send_str(json.dumps(obj, separators=(",", ":")))

        try:
            await send_json({"type": "status", "status": await manager.get_status()})
            async for msg in ws:
                if msg.type != WSMsgType.TEXT:
                    continue
                try:
                    data = json.loads(msg.data)
                except json.JSONDecodeError:
                    continue
                mtype = data.get("type")
                if mtype == "start_stream":
                    if active_peer_id:
                        webrtc.close_peer(active_peer_id)
                        active_peer_id = None
                    try:
                        active_peer_id = webrtc.create_peer(loop, send_json)
                    except Exception as exc:
                        await send_json({"type": "error", "message": str(exc)})
                elif mtype == "answer" and active_peer_id:
                    webrtc.handle_answer(active_peer_id, str(data.get("sdp") or ""))
                elif mtype == "ice" and active_peer_id:
                    cand = data.get("candidate") or {}
                    if isinstance(cand, dict) and cand.get("candidate"):
                        webrtc.handle_ice(
                            active_peer_id,
                            int(cand.get("sdpMLineIndex", 0)),
                            str(cand["candidate"]),
                        )
                elif mtype == "stop_stream":
                    if active_peer_id:
                        webrtc.close_peer(active_peer_id)
                        active_peer_id = None
                    input_handler.release_all()
                elif mtype == "keyframe":
                    webrtc.request_keyframe()
                elif mtype == "input":
                    ev = data.get("event")
                    if isinstance(ev, dict):
                        input_handler.handle_event(ev)
        finally:
            ws_clients.discard(ws)
            if active_peer_id:
                webrtc.close_peer(active_peer_id)
            input_handler.release_all()
        return ws

    async def handle_index(_request: web.Request) -> web.Response:
        return web.FileResponse(os.path.join(STATIC_DIR, "index.html"))

    async def status_poller() -> None:
        while True:
            await asyncio.sleep(2.0)
            if ws_clients:
                try:
                    status = await manager.get_status()
                    status["webrtc"] = {
                        "available": webrtc.available,
                        "encoder": webrtc.encoder_name,
                        "peers": webrtc.peer_count,
                        "error": webrtc.last_error,
                    }
                    await broadcast({"type": "status", "status": status})
                except Exception:
                    pass

    async def on_startup(_app: web.Application) -> None:
        webrtc.start()
        app["poller_task"] = asyncio.create_task(status_poller())

        if cfg.auto_build and not manager.is_game_built() and discover_dump(cfg.dump_dir):
            LOGGER.info("HOOKSHOT_AUTO_BUILD enabled and dump detected; starting build")
            await manager.start_build()
        elif cfg.auto_start and manager.is_game_built():
            LOGGER.info("HOOKSHOT_AUTO_START enabled and game is built; starting Hookshot")
            await manager.start_game()

    async def on_shutdown(_app: web.Application) -> None:
        poller = app.get("poller_task")
        if poller:
            poller.cancel()
        if manager.is_game_running():
            await manager.stop_game()
        if manager.is_build_running():
            await manager.cancel_build()
        webrtc.stop()
        input_handler.close()

    app.on_startup.append(on_startup)
    app.on_shutdown.append(on_shutdown)

    app.router.add_get("/", handle_index)
    app.router.add_get("/api/health", handle_health)
    app.router.add_get("/api/status", handle_status)
    app.router.add_get("/api/logs", handle_logs)
    app.router.add_post("/api/dump/check", handle_dump_check)
    app.router.add_post("/api/build/start", handle_build_start)
    app.router.add_post("/api/build/cancel", handle_build_cancel)
    app.router.add_post("/api/game/start", handle_game_start)
    app.router.add_post("/api/game/stop", handle_game_stop)
    app.router.add_post("/api/game/restart", handle_game_restart)
    app.router.add_get("/api/saves", handle_saves_list)
    app.router.add_get("/api/saves/download", handle_saves_download)
    app.router.add_post("/api/saves/upload", handle_saves_upload)
    app.router.add_get("/api/options", handle_options_get)
    app.router.add_post("/api/options", handle_options_set)
    app.router.add_get("/ws", handle_ws)
    app.router.add_static("/static", STATIC_DIR, show_index=False)
    return app


def main() -> None:
    cfg = ServerConfig.from_env()
    app = create_app(cfg)
    LOGGER.info("Starting Hookshot WebRTC server on 0.0.0.0:%d", cfg.port)
    web.run_app(app, host="0.0.0.0", port=cfg.port, access_log=None)


if __name__ == "__main__":
    main()
