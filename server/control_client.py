"""Client for Hookshot's local Unix-domain control bridge (docs/control.md)."""

from __future__ import annotations

import itertools
import json
import os
import socket
import threading
from typing import Any


class ControlBridgeError(RuntimeError):
    """Raised when the control bridge is unreachable or returns an error reply."""

    def __init__(self, message: str, error_code: str = "unavailable"):
        super().__init__(message)
        self.error_code = error_code


class ControlBridgeClient:
    """Thread-safe JSON-over-Unix-socket client for HOS_CONTROL."""

    def __init__(self, socket_path: str, timeout: float = 3.0):
        self.socket_path = socket_path
        self.timeout = timeout
        self._lock = threading.Lock()
        self._ids = itertools.count(1)

    def available(self) -> bool:
        """Return True if the Unix domain socket path currently exists."""
        return bool(self.socket_path) and os.path.exists(self.socket_path)

    def request(self, cmd: str, timeout: float | None = None, **params: Any) -> dict[str, Any]:
        """Send a single request to the Hookshot control bridge and wait for its matching reply."""
        if not hasattr(socket, "AF_UNIX"):
            raise ControlBridgeError("AF_UNIX sockets are unsupported on this platform")
        if not self.available():
            raise ControlBridgeError(f"Control socket not present: {self.socket_path}")

        req_id = next(self._ids)
        payload = {"id": req_id, "cmd": cmd}
        payload.update({k: v for k, v in params.items() if v is not None})
        raw = (json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8")
        wait_timeout = self.timeout if timeout is None else timeout

        with self._lock:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                sock.settimeout(wait_timeout)
                sock.connect(self.socket_path)
                sock.sendall(raw)
                buf = b""
                while True:
                    nl = buf.find(b"\n")
                    if nl != -1:
                        line = buf[:nl]
                        buf = buf[nl + 1 :]
                        if not line.strip():
                            continue
                        reply = json.loads(line.decode("utf-8", errors="replace"))
                        if reply.get("id") == req_id:
                            if not reply.get("ok", False):
                                raise ControlBridgeError(
                                    reply.get("message") or reply.get("error") or "command failed",
                                    error_code=str(reply.get("error") or "failed"),
                                )
                            return reply
                        continue
                    chunk = sock.recv(65536)
                    if not chunk:
                        raise ControlBridgeError("Control bridge closed connection before replying")
                    buf += chunk
            except OSError as exc:
                raise ControlBridgeError(f"Control bridge communication error: {exc}") from exc
            finally:
                try:
                    sock.close()
                except OSError:
                    pass

    def status(self) -> dict[str, Any]:
        return self.request("status")

    def quit(self) -> dict[str, Any]:
        return self.request("quit")

    def relaunch(self) -> dict[str, Any]:
        return self.request("relaunch")

    def option_get(self, name: str | None = None) -> dict[str, Any]:
        return self.request("option_get", name=name)

    def option_set(self, name: str, value: int | bool) -> dict[str, Any]:
        return self.request("option_set", name=name, value=value)

    def saves(self) -> dict[str, Any]:
        return self.request("saves")

    def press(self, buttons: list[str] | str, frames: int = 8, wait: bool = False) -> dict[str, Any]:
        return self.request("press", buttons=buttons, frames=frames, wait=wait)

    def stick(
        self,
        stick: str,
        x: float,
        y: float,
        buttons: list[str] | str | None = None,
        frames: int = 8,
        wait: bool = False,
    ) -> dict[str, Any]:
        return self.request("stick", stick=stick, x=x, y=y, buttons=buttons, frames=frames, wait=wait)

    def release(self, all_clients: bool = True) -> dict[str, Any]:
        return self.request("release", all=all_clients)
