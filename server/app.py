"""COOP/COEP static, HTTP-Range RomFS, and Emscripten WASM build management server."""

from __future__ import annotations

import asyncio
import hmac
import json
import logging
import mimetypes
import os
from pathlib import Path
import sys
from typing import Any

from aiohttp import WSMsgType, web

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if REPO_ROOT not in sys.path:
    sys.path.insert(0, REPO_ROOT)

from server.build_manager import (  # noqa: E402
    ChunkOffsetError,
    ChunkedUploadStore,
    UploadError,
    UploadNotFoundError,
    UploadTooLargeError,
    WasmBuildManager,
    discover_dump,
    resolve_romfs_file,
)
from server.config import (  # noqa: E402
    AUTH_COOKIE_NAME,
    ServerConfig,
    derive_auth_cookie,
    verify_auth_credentials,
)

mimetypes.add_type("application/wasm", ".wasm")
mimetypes.add_type("application/javascript", ".js")

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
)
LOGGER = logging.getLogger("hookshot.wasm.server")
STATIC_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")

ALLOWED_WASM_ARTIFACTS = {
    "hookshot.js": "application/javascript",
    "hookshot.wasm": "application/wasm",
    "hookshot.worker.js": "application/javascript",
    "image.bin": "application/octet-stream",
    "romfs_index.json": "application/json",
    "build_meta.json": "application/json",
    "language.txt": "text/plain; charset=utf-8",
    "teleport_places.bin": "application/octet-stream",
}


def _check_auth(request: web.Request, token: str) -> bool:
    return verify_auth_credentials(
        token,
        authorization=request.headers.get("Authorization", ""),
        query_token=request.query.get("token", ""),
        cookie_value=request.cookies.get(AUTH_COOKIE_NAME, ""),
    )


def _is_https_request(request: web.Request) -> bool:
    if request.secure:
        return True
    fwd_proto = request.headers.get("X-Forwarded-Proto", "")
    return fwd_proto.split(",")[0].strip().lower() == "https"


def _set_auth_cookie(request: web.Request, resp: web.StreamResponse, token: str) -> None:
    if not token or resp.prepared:
        return
    resp.set_cookie(
        AUTH_COOKIE_NAME,
        derive_auth_cookie(token),
        httponly=True,
        samesite="Lax",
        path="/",
        secure=_is_https_request(request),
    )


def create_app(config: ServerConfig | None = None) -> web.Application:
    cfg = config or ServerConfig.from_env()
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

    manager = WasmBuildManager(cfg, on_event=broadcast)
    upload_store = ChunkedUploadStore(cfg.work_dir)

    def _compact_install_result(res: dict[str, Any]) -> dict[str, Any]:
        return {
            "ok": True,
            "file_count": res.get("file_count", len(res.get("files", ()))),
            "extracted_bytes": res.get("extracted_bytes", 0),
            "includes_romfs": bool(res.get("includes_romfs")),
            "compiled_only": bool(res.get("compiled_only")),
            "compression": res.get("compression", ""),
            "meta": res.get("meta", {}),
        }

    @web.middleware
    async def coop_coep_middleware(request: web.Request, handler: Any) -> web.StreamResponse:
        resp = await handler(request)
        # Required by browsers for SharedArrayBuffer (Emscripten Pthreads + AudioWorklet)
        resp.headers["Cross-Origin-Opener-Policy"] = "same-origin"
        resp.headers["Cross-Origin-Embedder-Policy"] = "require-corp"
        resp.headers["Cross-Origin-Resource-Policy"] = "same-origin"
        return resp

    @web.middleware
    async def auth_middleware(request: web.Request, handler: Any) -> web.StreamResponse:
        path = request.path
        protected = path.startswith("/api/") or path.startswith("/wasm/") or path.startswith("/romfs/") or path == "/ws"
        if path in ("/api/health", "/api/auth/login", "/api/auth/logout") or not protected:
            return await handler(request)
        if not _check_auth(request, cfg.auth_token):
            return web.json_response({"ok": False, "error": "unauthorized"}, status=401)
        resp = await handler(request)
        if cfg.auth_token and not resp.prepared:
            expected_cookie = derive_auth_cookie(cfg.auth_token)
            cur_cookie = request.cookies.get(AUTH_COOKIE_NAME, "")
            if not cur_cookie or not hmac.compare_digest(cur_cookie, expected_cookie):
                _set_auth_cookie(request, resp, cfg.auth_token)
        return resp

    app = web.Application(middlewares=[coop_coep_middleware, auth_middleware], client_max_size=0)
    app["config"] = cfg
    app["manager"] = manager

    async def handle_auth_login(request: web.Request) -> web.Response:
        candidate = ""
        header = request.headers.get("Authorization", "")
        if header.startswith("Bearer "):
            candidate = header[len("Bearer ") :].strip()
        elif request.can_read_body:
            try:
                body = await request.json()
                if isinstance(body, dict):
                    candidate = str(body.get("token") or "").strip()
            except Exception:
                pass
        if cfg.auth_token and (not candidate or not hmac.compare_digest(candidate, cfg.auth_token)):
            return web.json_response({"ok": False, "error": "unauthorized"}, status=401)
        resp = web.json_response({"ok": True, "auth_required": bool(cfg.auth_token)})
        if cfg.auth_token:
            _set_auth_cookie(request, resp, cfg.auth_token)
        return resp

    async def handle_auth_logout(_request: web.Request) -> web.Response:
        resp = web.json_response({"ok": True})
        resp.del_cookie(AUTH_COOKIE_NAME, path="/")
        return resp

    async def handle_health(_request: web.Request) -> web.Response:
        bundle = manager.bundle_artifacts()
        return web.json_response(
            {
                "ok": True,
                "mode": "wasm-webgpu",
                "wasm_ready": bundle["ready"],
                "building": manager.is_build_running(),
            }
        )

    async def handle_status(_request: web.Request) -> web.Response:
        data = await manager.get_status()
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
        mode = body.get("memory_mode")
        jobs = body.get("jobs")
        if jobs is not None:
            try:
                jobs = int(jobs)
            except (TypeError, ValueError):
                jobs = None
        res = await manager.start_build(language=lang, jobs=jobs, memory_mode=mode)
        return web.json_response(res, status=200 if res.get("started") else 400)

    async def handle_build_cancel(_request: web.Request) -> web.Response:
        res = await manager.cancel_build()
        return web.json_response(res, status=200 if res.get("cancelled") else 400)

    async def handle_bundle_upload(request: web.Request) -> web.Response:
        if manager.is_build_running() or manager.is_installing():
            return web.json_response(
                {"ok": False, "error": "Another build or bundle installation is already running"},
                status=409,
            )

        upload_dir = Path(cfg.work_dir) / ".uploads"
        upload_dir.mkdir(parents=True, exist_ok=True)
        tmp_path = upload_dir / f"upload_{os.getpid()}_{id(request)}.ootw.part"
        max_bytes = cfg.max_upload_mb * 1024 * 1024 if cfg.max_upload_mb > 0 else 0
        raw_name = ""
        received = 0

        try:
            ctype = (request.headers.get("Content-Type") or "").lower()
            if ctype.startswith("multipart/"):
                reader = await request.multipart()
                file_field = None
                while True:
                    part = await reader.next()
                    if part is None:
                        break
                    if part.name == "file" or (file_field is None and part.filename):
                        file_field = part
                        raw_name = part.filename or ""
                        break
                if file_field is None:
                    return web.json_response({"ok": False, "error": "Missing 'file' field in multipart upload"}, status=400)
                with open(tmp_path, "wb") as out_f:
                    while True:
                        chunk = await file_field.read_chunk(1024 * 1024)
                        if not chunk:
                            break
                        received += len(chunk)
                        if max_bytes and received > max_bytes:
                            return web.json_response(
                                {"ok": False, "error": f"Upload exceeds {cfg.max_upload_mb} MB limit"},
                                status=413,
                            )
                        out_f.write(chunk)
            else:
                raw_name = request.headers.get("X-Filename") or "bundle.ootw"
                with open(tmp_path, "wb") as out_f:
                    async for chunk in request.content.iter_chunked(1024 * 1024):
                        if not chunk:
                            continue
                        received += len(chunk)
                        if max_bytes and received > max_bytes:
                            return web.json_response(
                                {"ok": False, "error": f"Upload exceeds {cfg.max_upload_mb} MB limit"},
                                status=413,
                            )
                        out_f.write(chunk)

            if received == 0:
                return web.json_response({"ok": False, "error": "Uploaded .ootw archive is empty"}, status=400)

            safe_name = os.path.basename(raw_name.replace("\\", "/")).strip() or "bundle.ootw"
            res = await manager.install_ootw(tmp_path, filename=safe_name)
            if res.get("ok"):
                return web.json_response(_compact_install_result(res), status=200)
            return web.json_response(res, status=400)
        finally:
            try:
                if tmp_path.exists():
                    tmp_path.unlink()
            except OSError:
                pass

    async def handle_bundle_upload_init(request: web.Request) -> web.Response:
        if manager.is_build_running() or manager.is_installing():
            return web.json_response(
                {"ok": False, "error": "Another build or bundle installation is already running"},
                status=409,
            )
        try:
            body = await request.json()
        except Exception:
            return web.json_response({"ok": False, "error": "Invalid JSON body"}, status=400)
        if not isinstance(body, dict):
            return web.json_response({"ok": False, "error": "JSON body must be an object"}, status=400)

        filename = str(body.get("filename") or "bundle.ootw")
        try:
            total_size = int(body.get("total_size", 0))
            chunk_size = int(body["chunk_size"]) if body.get("chunk_size") is not None else None
        except (TypeError, ValueError):
            return web.json_response({"ok": False, "error": "Invalid total_size or chunk_size"}, status=400)

        max_bytes = cfg.max_upload_mb * 1024 * 1024 if cfg.max_upload_mb > 0 else 0
        try:
            session = upload_store.init_upload(filename, total_size, chunk_size=chunk_size, max_bytes=max_bytes)
        except UploadTooLargeError as exc:
            return web.json_response({"ok": False, "error": str(exc)}, status=413)
        except UploadError as exc:
            return web.json_response({"ok": False, "error": str(exc)}, status=400)
        return web.json_response({"ok": True, **session}, status=200)

    async def handle_bundle_upload_chunk(request: web.Request) -> web.Response:
        upload_id = request.match_info.get("upload_id", "")
        raw_offset = request.query.get("offset")
        if raw_offset is None:
            raw_offset = request.headers.get("X-Upload-Offset", "0")
        try:
            offset = int(raw_offset)
        except ValueError:
            return web.json_response({"ok": False, "error": "Invalid chunk offset"}, status=400)

        try:
            meta, part_path = upload_store.begin_chunk(upload_id, offset)
        except UploadNotFoundError as exc:
            return web.json_response({"ok": False, "error": str(exc)}, status=404)
        except ChunkOffsetError as exc:
            return web.json_response(
                {"ok": False, "error": str(exc), "expected_offset": exc.expected_offset},
                status=409,
            )
        except UploadError as exc:
            return web.json_response({"ok": False, "error": str(exc)}, status=400)

        total_size = int(meta["total_size"])
        max_bytes = cfg.max_upload_mb * 1024 * 1024 if cfg.max_upload_mb > 0 else 0
        written = 0
        with open(part_path, "r+b") as out_f:
            out_f.seek(offset)
            async for chunk in request.content.iter_chunked(1024 * 1024):
                if not chunk:
                    continue
                new_end = offset + written + len(chunk)
                if new_end > total_size:
                    return web.json_response(
                        {"ok": False, "error": f"Chunk exceeds declared total_size ({new_end} > {total_size})"},
                        status=400,
                    )
                if max_bytes and new_end > max_bytes:
                    return web.json_response(
                        {"ok": False, "error": f"Upload exceeds {cfg.max_upload_mb} MB limit"},
                        status=413,
                    )
                out_f.write(chunk)
                written += len(chunk)
            out_f.truncate(offset + written)

        updated = upload_store.finish_chunk(upload_id, meta, offset + written)
        return web.json_response({"ok": True, **updated}, status=200)

    async def handle_bundle_upload_complete(request: web.Request) -> web.Response:
        if manager.is_build_running() or manager.is_installing():
            return web.json_response(
                {"ok": False, "error": "Another build or bundle installation is already running"},
                status=409,
            )
        upload_id = request.match_info.get("upload_id", "")
        try:
            part_path, filename = upload_store.complete_upload(upload_id)
        except UploadNotFoundError as exc:
            return web.json_response({"ok": False, "error": str(exc)}, status=404)
        except UploadError as exc:
            return web.json_response({"ok": False, "error": str(exc)}, status=400)

        try:
            res = await manager.install_ootw(part_path, filename=filename)
            if res.get("ok"):
                return web.json_response(_compact_install_result(res), status=200)
            return web.json_response(res, status=400)
        finally:
            upload_store.cleanup(upload_id)

    async def handle_bundle_upload_cancel(request: web.Request) -> web.Response:
        upload_id = request.match_info.get("upload_id", "")
        cancelled = upload_store.cleanup(upload_id)
        return web.json_response({"ok": True, "cancelled": cancelled}, status=200)

    async def handle_bundle_local(_request: web.Request) -> web.Response:
        return web.json_response(
            {
                "ok": True,
                "files": manager.list_local_ootw(),
                "search_dirs": manager.local_ootw_search_dirs(),
            },
            status=200,
        )

    async def handle_bundle_import(request: web.Request) -> web.Response:
        if manager.is_build_running() or manager.is_installing():
            return web.json_response(
                {"ok": False, "error": "Another build or bundle installation is already running"},
                status=409,
            )
        try:
            body = await request.json()
        except Exception:
            return web.json_response({"ok": False, "error": "Invalid JSON body"}, status=400)
        if not isinstance(body, dict):
            return web.json_response({"ok": False, "error": "JSON body must be an object"}, status=400)

        raw_path = str(body.get("path") or "")
        res = await manager.import_local_ootw(raw_path)
        if res.get("ok"):
            return web.json_response(_compact_install_result(res), status=200)
        return web.json_response(res, status=400)

    async def handle_wasm_asset(request: web.Request) -> web.StreamResponse:
        name = request.match_info.get("name", "")
        ctype = ALLOWED_WASM_ARTIFACTS.get(name)
        if not ctype:
            raise web.HTTPNotFound(text="Unknown WASM asset")
        path = Path(cfg.dist_dir) / name
        if not path.is_file():
            raise web.HTTPNotFound(text=f"{name} has not been built yet")
        return web.FileResponse(path, headers={"Content-Type": ctype, "Accept-Ranges": "bytes"})

    async def handle_romfs_file(request: web.Request) -> web.StreamResponse:
        rel_path = request.match_info.get("relpath", "")
        resolved = resolve_romfs_file(manager.romfs_root(), rel_path)
        if resolved is None:
            raise web.HTTPNotFound(text="RomFS file not found")
        return web.FileResponse(resolved, headers={"Accept-Ranges": "bytes"})

    async def handle_ws(request: web.Request) -> web.WebSocketResponse:
        ws = web.WebSocketResponse(heartbeat=20.0)
        await ws.prepare(request)
        ws_clients.add(ws)
        try:
            await ws.send_str(json.dumps({"type": "status", "status": await manager.get_status()}))
            async for msg in ws:
                if msg.type == WSMsgType.TEXT and msg.data == "ping":
                    await ws.send_str('{"type":"pong"}')
        finally:
            ws_clients.discard(ws)
        return ws

    async def handle_index(_request: web.Request) -> web.Response:
        return web.FileResponse(os.path.join(STATIC_DIR, "index.html"))

    async def status_poller() -> None:
        while True:
            await asyncio.sleep(2.0)
            if ws_clients:
                try:
                    await broadcast({"type": "status", "status": await manager.get_status()})
                except Exception:
                    pass

    async def on_startup(_app: web.Application) -> None:
        app["poller_task"] = asyncio.create_task(status_poller())
        if cfg.auto_build and not manager.bundle_artifacts()["ready"] and discover_dump(cfg.dump_dir):
            LOGGER.info("HOOKSHOT_AUTO_BUILD enabled and dump detected; starting Emscripten WASM build")
            await manager.start_build()

    async def on_shutdown(_app: web.Application) -> None:
        poller = app.get("poller_task")
        if poller:
            poller.cancel()
        if manager.is_build_running():
            await manager.cancel_build()

    app.on_startup.append(on_startup)
    app.on_shutdown.append(on_shutdown)

    app.router.add_get("/", handle_index)
    app.router.add_get("/api/health", handle_health)
    app.router.add_post("/api/auth/login", handle_auth_login)
    app.router.add_post("/api/auth/logout", handle_auth_logout)
    app.router.add_get("/api/status", handle_status)
    app.router.add_get("/api/logs", handle_logs)
    app.router.add_post("/api/dump/check", handle_dump_check)
    app.router.add_post("/api/build/start", handle_build_start)
    app.router.add_post("/api/build/cancel", handle_build_cancel)
    app.router.add_post("/api/bundle/upload", handle_bundle_upload)
    app.router.add_post("/api/bundle/upload/init", handle_bundle_upload_init)
    app.router.add_put("/api/bundle/upload/{upload_id}", handle_bundle_upload_chunk)
    app.router.add_post("/api/bundle/upload/{upload_id}", handle_bundle_upload_chunk)
    app.router.add_post("/api/bundle/upload/{upload_id}/complete", handle_bundle_upload_complete)
    app.router.add_delete("/api/bundle/upload/{upload_id}", handle_bundle_upload_cancel)
    app.router.add_get("/api/bundle/local", handle_bundle_local)
    app.router.add_post("/api/bundle/import", handle_bundle_import)
    app.router.add_get("/wasm/{name}", handle_wasm_asset)
    app.router.add_get("/romfs/{relpath:.*}", handle_romfs_file)
    app.router.add_get("/ws", handle_ws)
    app.router.add_static("/static", STATIC_DIR, show_index=False)
    return app


def main() -> None:
    cfg = ServerConfig.from_env()
    app = create_app(cfg)
    LOGGER.info("Starting Hookshot WASM + WebGPU server on 0.0.0.0:%d", cfg.port)
    web.run_app(app, host="0.0.0.0", port=cfg.port, access_log=None)


if __name__ == "__main__":
    main()
