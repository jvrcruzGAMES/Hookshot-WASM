"""X11 keyboard/mouse injection and virtual gamepad input handling."""

from __future__ import annotations

import ctypes
try:
    import fcntl
except ImportError:
    fcntl = None  # type: ignore[assignment]
import os
import struct
import threading
import time
from typing import Any

from server.control_client import ControlBridgeClient, ControlBridgeError

# W3C KeyboardEvent.code -> X11 KeySym
W3C_CODE_TO_X11_KEYSYM: dict[str, int] = {
    **{f"Key{chr(c)}": ord(chr(c).lower()) for c in range(ord("A"), ord("Z") + 1)},
    **{f"Digit{d}": ord(str(d)) for d in range(10)},
    **{f"F{n}": 0xFFBD + n for n in range(1, 13)},
    "Space": 0x0020,
    "Enter": 0xFF0D,
    "NumpadEnter": 0xFF8D,
    "Escape": 0xFF1B,
    "Backspace": 0xFF08,
    "Tab": 0xFF09,
    "Insert": 0xFF63,
    "Delete": 0xFFFF,
    "Home": 0xFF50,
    "End": 0xFF57,
    "PageUp": 0xFF55,
    "PageDown": 0xFF56,
    "ArrowLeft": 0xFF51,
    "ArrowUp": 0xFF52,
    "ArrowRight": 0xFF53,
    "ArrowDown": 0xFF54,
    "ShiftLeft": 0xFFE1,
    "ShiftRight": 0xFFE2,
    "ControlLeft": 0xFFE3,
    "ControlRight": 0xFFE4,
    "AltLeft": 0xFFE9,
    "AltRight": 0xFFEA,
    "CapsLock": 0xFFE5,
    "Pause": 0xFF13,
    "Minus": 0x002D,
    "Equal": 0x003D,
    "BracketLeft": 0x005B,
    "BracketRight": 0x005D,
    "Backslash": 0x005C,
    "Semicolon": 0x003B,
    "Quote": 0x0027,
    "Backquote": 0x0060,
    "Comma": 0x002C,
    "Period": 0x002E,
    "Slash": 0x002F,
    **{f"Numpad{d}": 0xFFB0 + d for d in range(10)},
    "NumpadMultiply": 0xFFAA,
    "NumpadAdd": 0xFFAB,
    "NumpadSubtract": 0xFFAD,
    "NumpadDecimal": 0xFFAE,
    "NumpadDivide": 0xFFAF,
}

# W3C Standard Gamepad button index -> Switch button name (positional mapping matching host/nn_hid.c)
W3C_BUTTON_TO_HOS: dict[int, str] = {
    0: "B",       # Bottom face (Xbox A / PS Cross) -> Switch B
    1: "A",       # Right face (Xbox B / PS Circle) -> Switch A
    2: "Y",       # Left face (Xbox X / PS Square) -> Switch Y
    3: "X",       # Top face (Xbox Y / PS Triangle) -> Switch X
    4: "L",
    5: "R",
    6: "ZL",
    7: "ZR",
    8: "MINUS",
    9: "PLUS",
    10: "LS",
    11: "RS",
    12: "UP",
    13: "DOWN",
    14: "LEFT",
    15: "RIGHT",
}


class X11Injector:
    """Injects keyboard and mouse events into the virtual X11 display via libXtst."""

    def __init__(self, display_name: str = ":99"):
        self.display_name = display_name
        self._lock = threading.Lock()
        self._x11 = None
        self._xtst = None
        self._display = None
        self._held_keycodes: set[int] = set()
        self._held_buttons: set[int] = set()
        self._screen_w = 1280
        self._screen_h = 720
        self._try_open()

    @property
    def available(self) -> bool:
        return self._display is not None

    def _try_open(self) -> None:
        if os.name == "nt":
            return
        try:
            x11 = ctypes.CDLL("libX11.so.6")
            xtst = ctypes.CDLL("libXtst.so.6")
        except OSError:
            return

        x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
        x11.XOpenDisplay.restype = ctypes.c_void_p
        x11.XCloseDisplay.argtypes = [ctypes.c_void_p]
        x11.XFlush.argtypes = [ctypes.c_void_p]
        x11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        x11.XKeysymToKeycode.restype = ctypes.c_ubyte
        x11.XDefaultScreen.argtypes = [ctypes.c_void_p]
        x11.XDefaultScreen.restype = ctypes.c_int
        x11.XDisplayWidth.argtypes = [ctypes.c_void_p, ctypes.c_int]
        x11.XDisplayWidth.restype = ctypes.c_int
        x11.XDisplayHeight.argtypes = [ctypes.c_void_p, ctypes.c_int]
        x11.XDisplayHeight.restype = ctypes.c_int

        xtst.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
        xtst.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
        xtst.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]
        xtst.XTestFakeRelativeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]

        disp = x11.XOpenDisplay(self.display_name.encode("utf-8"))
        if not disp:
            return
        screen = x11.XDefaultScreen(disp)
        self._screen_w = max(1, x11.XDisplayWidth(disp, screen))
        self._screen_h = max(1, x11.XDisplayHeight(disp, screen))
        self._x11 = x11
        self._xtst = xtst
        self._display = disp

    def key(self, code: str, down: bool) -> bool:
        keysym = W3C_CODE_TO_X11_KEYSYM.get(code)
        if keysym is None:
            return False
        with self._lock:
            if not self._display:
                return False
            keycode = int(self._x11.XKeysymToKeycode(self._display, keysym))
            if not keycode:
                return False
            if down:
                self._held_keycodes.add(keycode)
            else:
                self._held_keycodes.discard(keycode)
            self._xtst.XTestFakeKeyEvent(self._display, keycode, 1 if down else 0, 0)
            self._x11.XFlush(self._display)
            return True

    def mouse_move_abs(self, nx: float, ny: float) -> None:
        with self._lock:
            if not self._display:
                return
            x = max(0, min(self._screen_w - 1, int(round(nx * self._screen_w))))
            y = max(0, min(self._screen_h - 1, int(round(ny * self._screen_h))))
            self._xtst.XTestFakeMotionEvent(self._display, -1, x, y, 0)
            self._x11.XFlush(self._display)

    def mouse_move_rel(self, dx: int, dy: int) -> None:
        if dx == 0 and dy == 0:
            return
        with self._lock:
            if not self._display:
                return
            self._xtst.XTestFakeRelativeMotionEvent(self._display, int(dx), int(dy), 0)
            self._x11.XFlush(self._display)

    def mouse_button(self, w3c_button: int, down: bool) -> None:
        # W3C: 0=left, 1=middle, 2=right -> X11: 1=left, 2=middle, 3=right
        xbtn = {0: 1, 1: 2, 2: 3}.get(int(w3c_button))
        if xbtn is None:
            return
        with self._lock:
            if not self._display:
                return
            if down:
                self._held_buttons.add(xbtn)
            else:
                self._held_buttons.discard(xbtn)
            self._xtst.XTestFakeButtonEvent(self._display, xbtn, 1 if down else 0, 0)
            self._x11.XFlush(self._display)

    def mouse_wheel(self, delta_y: float) -> None:
        if delta_y == 0:
            return
        # X11 button 4 = scroll up, button 5 = scroll down
        xbtn = 4 if delta_y < 0 else 5
        with self._lock:
            if not self._display:
                return
            self._xtst.XTestFakeButtonEvent(self._display, xbtn, 1, 0)
            self._xtst.XTestFakeButtonEvent(self._display, xbtn, 0, 0)
            self._x11.XFlush(self._display)

    def release_all(self) -> None:
        with self._lock:
            if not self._display:
                self._held_keycodes.clear()
                self._held_buttons.clear()
                return
            for keycode in list(self._held_keycodes):
                self._xtst.XTestFakeKeyEvent(self._display, keycode, 0, 0)
            for xbtn in list(self._held_buttons):
                self._xtst.XTestFakeButtonEvent(self._display, xbtn, 0, 0)
            self._held_keycodes.clear()
            self._held_buttons.clear()
            self._x11.XFlush(self._display)

    def close(self) -> None:
        with self._lock:
            if self._display and self._x11:
                self._x11.XCloseDisplay(self._display)
                self._display = None


class UInputGamepad:
    """Virtual Xbox 360 controller backed by Linux /dev/uinput."""

    _UI_DEV_CREATE = 0x5501
    _UI_DEV_DESTROY = 0x5502
    _UI_DEV_SETUP = 0x405C5503
    _UI_ABS_SETUP = 0x401C5504
    _UI_SET_EVBIT = 0x40045564
    _UI_SET_KEYBIT = 0x40045565
    _UI_SET_ABSBIT = 0x40045567

    _EV_SYN = 0x00
    _EV_KEY = 0x01
    _EV_ABS = 0x03
    _SYN_REPORT = 0x00

    # Linux evdev Xbox 360 codes
    _BTN_CODES = (
        0x130,  # 0: BTN_SOUTH
        0x131,  # 1: BTN_EAST
        0x133,  # 2: BTN_WEST (X)
        0x134,  # 3: BTN_NORTH (Y)
        0x136,  # 4: BTN_TL
        0x137,  # 5: BTN_TR
        0x138,  # 6: BTN_TL2 (fallback if trigger not treated as button)
        0x139,  # 7: BTN_TR2
        0x13A,  # 8: BTN_SELECT
        0x13B,  # 9: BTN_START
        0x13D,  # 10: BTN_THUMBL
        0x13E,  # 11: BTN_THUMBR
        0x220,  # 12: BTN_DPAD_UP
        0x221,  # 13: BTN_DPAD_DOWN
        0x222,  # 14: BTN_DPAD_LEFT
        0x223,  # 15: BTN_DPAD_RIGHT
        0x13C,  # 16: BTN_MODE
    )
    _ABS_STICKS = (0x00, 0x01, 0x03, 0x04)  # ABS_X, ABS_Y, ABS_RX, ABS_RY
    _ABS_TRIGGERS = (0x02, 0x05)            # ABS_Z (LT), ABS_RZ (RT)

    def __init__(self) -> None:
        self._fd: int | None = None
        self._lock = threading.Lock()
        self._try_open()

    @property
    def available(self) -> bool:
        return self._fd is not None

    def _try_open(self) -> None:
        if fcntl is None or os.name == "nt" or not os.path.exists("/dev/uinput"):
            return
        fd = None
        try:
            fd = os.open("/dev/uinput", os.O_WRONLY | os.O_NONBLOCK)
            fcntl.ioctl(fd, self._UI_SET_EVBIT, self._EV_KEY)
            fcntl.ioctl(fd, self._UI_SET_EVBIT, self._EV_ABS)
            for code in self._BTN_CODES:
                fcntl.ioctl(fd, self._UI_SET_KEYBIT, code)
            for abs_code in self._ABS_STICKS:
                fcntl.ioctl(fd, self._UI_SET_ABSBIT, abs_code)
                abs_setup = struct.pack("Hiiiiii", abs_code, 0, -32767, 32767, 16, 128, 0)
                fcntl.ioctl(fd, self._UI_ABS_SETUP, abs_setup)
            for trig_code in self._ABS_TRIGGERS:
                fcntl.ioctl(fd, self._UI_SET_ABSBIT, trig_code)
                trig_setup = struct.pack("Hiiiiii", trig_code, 0, 0, 255, 0, 0, 0)
                fcntl.ioctl(fd, self._UI_ABS_SETUP, trig_setup)

            # struct uinput_setup { struct input_id { bustype, vendor, product, version }; char name[80]; uint32 ff_effects_max; }
            name = b"Hookshot WebRTC Gamepad"
            dev_setup = struct.pack("HHHH80sI", 0x03, 0x045E, 0x028E, 0x0110, name, 0)
            fcntl.ioctl(fd, self._UI_DEV_SETUP, dev_setup)
            fcntl.ioctl(fd, self._UI_DEV_CREATE)
            self._fd = fd
        except OSError:
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    pass
            self._fd = None

    def _emit(self, ev_type: int, code: int, value: int, ts_sec: int, ts_usec: int) -> bytes:
        return struct.pack("llHHi", ts_sec, ts_usec, ev_type, code, value)

    def update(self, buttons: list[Any], axes: list[Any]) -> None:
        with self._lock:
            if self._fd is None:
                return
            now = time.time()
            sec = int(now)
            usec = int((now - sec) * 1_000_000)
            chunks = []
            for idx, code in enumerate(self._BTN_CODES):
                if idx in (6, 7):
                    continue  # LT/RT handled via ABS_Z / ABS_RZ
                pressed = 1 if (idx < len(buttons) and bool(buttons[idx])) else 0
                chunks.append(self._emit(self._EV_KEY, code, pressed, sec, usec))
            # Triggers
            for b_idx, abs_code in ((6, 0x02), (7, 0x05)):
                val = 0.0
                if b_idx < len(buttons):
                    raw = buttons[b_idx]
                    val = float(raw) if isinstance(raw, (int, float)) else (1.0 if raw else 0.0)
                val = max(0.0, min(1.0, val))
                chunks.append(self._emit(self._EV_ABS, abs_code, int(round(val * 255)), sec, usec))
            # Sticks
            for a_idx, abs_code in enumerate(self._ABS_STICKS):
                val = float(axes[a_idx]) if a_idx < len(axes) else 0.0
                val = max(-1.0, min(1.0, val))
                chunks.append(self._emit(self._EV_ABS, abs_code, int(round(val * 32767)), sec, usec))
            chunks.append(self._emit(self._EV_SYN, self._SYN_REPORT, 0, sec, usec))
            try:
                os.write(self._fd, b"".join(chunks))
            except OSError:
                pass

    def release_all(self) -> None:
        self.update([0] * len(self._BTN_CODES), [0.0, 0.0, 0.0, 0.0])

    def close(self) -> None:
        with self._lock:
            if self._fd is not None:
                if fcntl is not None:
                    try:
                        fcntl.ioctl(self._fd, self._UI_DEV_DESTROY)
                    except OSError:
                        pass
                try:
                    os.close(self._fd)
                except OSError:
                    pass
                self._fd = None


def build_control_gamepad_step(buttons: list[Any], axes: list[Any], frames: int = 8) -> dict[str, Any] | None:
    """Translate W3C Gamepad buttons/axes into a Hookshot HOS_CONTROL input step, or None if idle."""
    pressed: list[str] = []
    for idx, name in W3C_BUTTON_TO_HOS.items():
        if idx < len(buttons):
            raw = buttons[idx]
            is_down = (float(raw) > 0.25) if isinstance(raw, (int, float)) and not isinstance(raw, bool) else bool(raw)
            if is_down:
                pressed.append(name)

    def _axis(i: int, invert: bool = False) -> float:
        if i >= len(axes):
            return 0.0
        val = max(-1.0, min(1.0, float(axes[i])))
        if abs(val) < 0.08:
            return 0.0
        return -val if invert else val

    lx = _axis(0, invert=False)
    ly = _axis(1, invert=True)  # W3C +y is down; Hookshot control.c +y is up
    rx = _axis(2, invert=False)
    ry = _axis(3, invert=True)

    has_stick = any(v != 0.0 for v in (lx, ly, rx, ry))
    if not pressed and not has_stick:
        return None

    step: dict[str, Any] = {"frames": max(1, int(frames)), "wait": False}
    if pressed:
        step["buttons"] = pressed
    if has_stick:
        step["lx"] = round(lx, 4)
        step["ly"] = round(ly, 4)
        step["rx"] = round(rx, 4)
        step["ry"] = round(ry, 4)
    return step


class ControlBridgeGamepad:
    """Fallback gamepad injector driving Hookshot via the HOS_CONTROL Unix socket."""

    def __init__(self, control_client: ControlBridgeClient):
        self._client = control_client
        self._active = False
        self._last_sent = 0.0

    def update(self, buttons: list[Any], axes: list[Any]) -> None:
        if not self._client.available():
            return
        step = build_control_gamepad_step(buttons, axes, frames=12)
        now = time.monotonic()
        if step is None:
            if self._active:
                self._active = False
                try:
                    self._client.release(all_clients=False)
                except ControlBridgeError:
                    pass
            return
        # Refresh every ~80 ms while held so frames stay smoothly active without flooding queue
        if self._active and (now - self._last_sent) < 0.08:
            return
        self._active = True
        self._last_sent = now
        cmd = "press" if "buttons" in step else "stick"
        if cmd == "stick":
            # send as press-style request or sequence so both sticks work at once
            step_only = {k: v for k, v in step.items() if k != "wait"}
            try:
                self._client.request("sequence", steps=[step_only], wait=False)
            except ControlBridgeError:
                pass
        else:
            try:
                self._client.request("press", **step)
            except ControlBridgeError:
                pass

    def release_all(self) -> None:
        if self._active and self._client.available():
            self._active = False
            try:
                self._client.release(all_clients=False)
            except ControlBridgeError:
                pass


class InputHandler:
    """Dispatches browser input messages (keyboard, mouse, gamepad) to X11 and gamepad backends."""

    def __init__(
        self,
        display_name: str = ":99",
        control_client: ControlBridgeClient | None = None,
    ):
        self.x11 = X11Injector(display_name=display_name)
        self.uinput = UInputGamepad()
        self.control_gamepad = ControlBridgeGamepad(control_client) if control_client else None

    @property
    def gamepad_backend_name(self) -> str:
        if self.uinput.available:
            return "uinput"
        if self.control_gamepad is not None:
            return "control_bridge"
        return "none"

    def handle_event(self, event: dict[str, Any]) -> None:
        kind = event.get("type")
        if kind == "key":
            code = str(event.get("code") or "")
            down = bool(event.get("down", False))
            self.x11.key(code, down)
        elif kind == "mouse_abs":
            self.x11.mouse_move_abs(float(event.get("x", 0.0)), float(event.get("y", 0.0)))
        elif kind == "mouse_rel":
            self.x11.mouse_move_rel(int(event.get("dx", 0)), int(event.get("dy", 0)))
        elif kind == "mouse_btn":
            self.x11.mouse_button(int(event.get("button", 0)), bool(event.get("down", False)))
        elif kind == "wheel":
            self.x11.mouse_wheel(float(event.get("dy", 0.0)))
        elif kind == "gamepad":
            buttons = event.get("buttons") or []
            axes = event.get("axes") or []
            if self.uinput.available:
                self.uinput.update(buttons, axes)
            elif self.control_gamepad is not None:
                self.control_gamepad.update(buttons, axes)
        elif kind == "release_all":
            self.release_all()

    def release_all(self) -> None:
        self.x11.release_all()
        if self.uinput.available:
            self.uinput.release_all()
        if self.control_gamepad is not None:
            self.control_gamepad.release_all()

    def close(self) -> None:
        self.release_all()
        self.uinput.close()
        self.x11.close()
