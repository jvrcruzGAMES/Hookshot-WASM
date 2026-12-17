"""GStreamer-backed low-latency WebRTC video/audio streamer with DataChannel input."""

from __future__ import annotations

import asyncio
import json
import logging
import os
import threading
import uuid
from typing import Any, Callable, Iterable

from server.config import ServerConfig
from server.input_handler import InputHandler

LOGGER = logging.getLogger("hookshot.webrtc")

ENCODER_PRIORITY = ("nvh264enc", "vah264enc", "vaapih264enc", "x264enc")
ENCODER_ALIASES = {
    "auto": None,
    "nvenc": "nvh264enc",
    "vaapi": "vah264enc",
    "x264": "x264enc",
}

try:
    import gi

    gi.require_version("Gst", "1.0")
    gi.require_version("GstWebRTC", "1.0")
    gi.require_version("GstSdp", "1.0")
    from gi.repository import GLib, Gst, GstSdp, GstWebRTC  # type: ignore

    GST_AVAILABLE = True
except (ImportError, ValueError):
    GLib = None
    Gst = None
    GstSdp = None
    GstWebRTC = None
    GST_AVAILABLE = False


def select_video_encoder(preferred: str, available_factories: Iterable[str]) -> str:
    """Choose the best available GStreamer H.264 encoder given user preference and factory list."""
    available = set(available_factories)
    pref_norm = (preferred or "auto").strip().lower()
    mapped = ENCODER_ALIASES.get(pref_norm, pref_norm)
    if mapped and mapped in available:
        return mapped
    if pref_norm == "vaapi":
        for cand in ("vah264enc", "vaapih264enc"):
            if cand in available:
                return cand
    for cand in ENCODER_PRIORITY:
        if cand in available:
            return cand
    return "x264enc"


def build_encoder_fragment(encoder: str, bitrate_kbps: int, fps: int) -> str:
    """Return the GStreamer encoder element string tuned for low-latency WebRTC."""
    gop = max(fps, 30)
    if encoder == "nvh264enc":
        return (
            f"nvh264enc bitrate={bitrate_kbps} rc-mode=cbr preset=low-latency-hq "
            f"zerolatency=true gop-size={gop}"
        )
    if encoder == "vah264enc":
        return f"vah264enc bitrate={bitrate_kbps} rate-control=cbr key-int-max={gop}"
    if encoder == "vaapih264enc":
        return f"vaapih264enc bitrate={bitrate_kbps} rate-control=cbr keyframe-period={gop} tune=low-power"
    return (
        f"x264enc bitrate={bitrate_kbps} tune=zerolatency speed-preset=ultrafast "
        f"key-int-max={gop} bframes=0"
    )


def build_video_capture_pipeline(
    display: str,
    width: int,
    height: int,
    fps: int,
    bitrate_kbps: int,
    encoder: str,
) -> str:
    """Build the shared X11 -> H.264 RTP tee pipeline description."""
    enc_frag = build_encoder_fragment(encoder, bitrate_kbps, fps)
    return (
        f"ximagesrc display-name={display} use-damage=0 show-pointer=0 ! "
        f"video/x-raw,framerate={fps}/1 ! "
        f"videoconvert ! videoscale ! "
        f"video/x-raw,format=NV12,width={width},height={height} ! "
        f"{enc_frag} ! "
        f"video/x-h264,profile=constrained-baseline,stream-format=byte-stream ! "
        f"h264parse config-interval=-1 ! "
        f"rtph264pay config-interval=-1 pt=96 mtu=1200 ! "
        f"application/x-rtp,media=video,encoding-name=H264,payload=96 ! "
        f"tee name=vtee allow-not-linked=true "
        f"vtee. ! queue leaky=downstream max-size-buffers=2 ! fakesink async=false sync=false"
    )


def build_audio_capture_pipeline(pulse_source: str) -> str:
    """Build the shared PulseAudio -> Opus RTP tee pipeline description."""
    return (
        f"pulsesrc device={pulse_source} provide-clock=false ! "
        f"audio/x-raw,rate=48000,channels=2 ! "
        f"audioconvert ! audioresample ! "
        f"opusenc bitrate=128000 frame-size=20 inband-fec=true ! "
        f"rtpopuspay pt=111 ! "
        f"application/x-rtp,media=audio,encoding-name=OPUS,payload=111 ! "
        f"tee name=atee allow-not-linked=true "
        f"atee. ! queue leaky=downstream max-size-buffers=4 ! fakesink async=false sync=false"
    )


class _PeerSession:
    """Tracks one connected browser WebRTC peer and its GStreamer branch elements."""

    def __init__(self, peer_id: str, on_signal: Callable[[dict[str, Any]], None]):
        self.peer_id = peer_id
        self.on_signal = on_signal
        self.webrtc: Any = None
        self.data_channel: Any = None
        self.vqueue: Any = None
        self.aqueue: Any = None
        self.vtee_pad: Any = None
        self.atee_pad: Any = None
        self.closed = False


class WebRTCManager:
    """Manages shared screen/audio capture and per-browser WebRTC peer sessions."""

    def __init__(self, config: ServerConfig, input_handler: InputHandler):
        self.config = config
        self.input_handler = input_handler
        self._loop: Any = None
        self._loop_thread: threading.Thread | None = None
        self._pipeline: Any = None
        self._vtee: Any = None
        self._atee: Any = None
        self._peers: dict[str, _PeerSession] = {}
        self._lock = threading.Lock()
        self._encoder: str = "unavailable"
        self._audio_enabled: bool = False
        self._available = False
        self._error: str = ""

    @property
    def available(self) -> bool:
        return self._available

    @property
    def encoder_name(self) -> str:
        return self._encoder

    @property
    def peer_count(self) -> int:
        with self._lock:
            return len(self._peers)

    @property
    def last_error(self) -> str:
        return self._error

    def start(self) -> None:
        if not GST_AVAILABLE:
            self._error = "GStreamer Python GI bindings are not installed"
            return

        Gst.init(None)
        available_factories = [
            name for name in ENCODER_PRIORITY if Gst.ElementFactory.find(name) is not None
        ]
        self._encoder = select_video_encoder(self.config.stream_encoder, available_factories)
        if Gst.ElementFactory.find(self._encoder) is None:
            self._error = f"Selected GStreamer encoder '{self._encoder}' is not available"
            return

        video_desc = build_video_capture_pipeline(
            display=self.config.display,
            width=self.config.stream_width,
            height=self.config.stream_height,
            fps=self.config.stream_fps,
            bitrate_kbps=self.config.stream_bitrate_kbps,
            encoder=self._encoder,
        )
        has_pulse = (
            Gst.ElementFactory.find("pulsesrc") is not None
            and Gst.ElementFactory.find("opusenc") is not None
        )
        if has_pulse:
            audio_desc = build_audio_capture_pipeline(self.config.pulse_source)
            full_desc = f"{video_desc}  {audio_desc}"
        else:
            full_desc = video_desc

        try:
            pipeline = Gst.parse_launch(full_desc)
        except GLib.Error as exc:
            if has_pulse:
                LOGGER.warning("Audio pipeline failed (%s); retrying video-only", exc)
                try:
                    pipeline = Gst.parse_launch(video_desc)
                    has_pulse = False
                except GLib.Error as exc2:
                    self._error = f"Failed to build GStreamer capture pipeline: {exc2}"
                    return
            else:
                self._error = f"Failed to build GStreamer capture pipeline: {exc}"
                return

        self._pipeline = pipeline
        self._vtee = pipeline.get_by_name("vtee")
        self._atee = pipeline.get_by_name("atee") if has_pulse else None
        self._audio_enabled = self._atee is not None

        bus = pipeline.get_bus()
        bus.add_signal_watch()
        bus.connect("message::error", self._on_bus_error)

        self._loop = GLib.MainLoop()
        self._loop_thread = threading.Thread(target=self._run_loop, name="gst-webrtc", daemon=True)
        self._loop_thread.start()

        ret = pipeline.set_state(Gst.State.PLAYING)
        if ret == Gst.StateChangeReturn.FAILURE:
            self._error = "GStreamer capture pipeline failed to enter PLAYING state"
            return

        self._available = True
        self._error = ""
        LOGGER.info(
            "WebRTC capture pipeline started (encoder=%s, %dx%d@%dfps, audio=%s)",
            self._encoder,
            self.config.stream_width,
            self.config.stream_height,
            self.config.stream_fps,
            self._audio_enabled,
        )

    def _run_loop(self) -> None:
        if self._loop is not None:
            self._loop.run()

    def _on_bus_error(self, _bus: Any, msg: Any) -> None:
        err, debug = msg.parse_error()
        self._error = f"{err.message} ({debug})"
        LOGGER.error("GStreamer pipeline error: %s", self._error)

    def create_peer(
        self,
        asyncio_loop: asyncio.AbstractEventLoop,
        send_coro: Callable[[dict[str, Any]], Any],
    ) -> str:
        """Create a new WebRTC peer branch and initiate SDP offer negotiation."""
        if not self._available or self._pipeline is None:
            raise RuntimeError(self._error or "WebRTC pipeline is not running")

        peer_id = uuid.uuid4().hex[:12]

        def emit_signal(payload: dict[str, Any]) -> None:
            asyncio.run_coroutine_threadsafe(send_coro(payload), asyncio_loop)

        peer = _PeerSession(peer_id, emit_signal)
        GLib.idle_add(self._attach_peer_in_gst, peer)
        with self._lock:
            self._peers[peer_id] = peer
        return peer_id

    def _attach_peer_in_gst(self, peer: _PeerSession) -> bool:
        if peer.closed or self._pipeline is None:
            return False

        webrtc = Gst.ElementFactory.make("webrtcbin", f"webrtc_{peer.peer_id}")
        if webrtc is None:
            peer.on_signal({"type": "error", "message": "webrtcbin element missing"})
            return False

        webrtc.set_property("bundle-policy", GstWebRTC.WebRTCBundlePolicy.MAX_BUNDLE)
        if self.config.stun_server:
            webrtc.set_property("stun-server", self.config.stun_server)
        if self.config.turn_server:
            webrtc.set_property("turn-server", self.config.turn_server)

        vqueue = Gst.ElementFactory.make("queue", f"vq_{peer.peer_id}")
        vqueue.set_property("leaky", 2)  # downstream
        vqueue.set_property("max-size-buffers", 3)

        self._pipeline.add(webrtc)
        self._pipeline.add(vqueue)
        vqueue.sync_state_with_parent()

        vtee_pad = self._vtee.request_pad_simple("src_%u")
        vqueue_sink = vqueue.get_static_pad("sink")
        vtee_pad.link(vqueue_sink)

        webrtc_vsink = webrtc.request_pad_simple("sink_%u")
        vqueue.get_static_pad("src").link(webrtc_vsink)

        peer.webrtc = webrtc
        peer.vqueue = vqueue
        peer.vtee_pad = vtee_pad

        if self._atee is not None:
            aqueue = Gst.ElementFactory.make("queue", f"aq_{peer.peer_id}")
            aqueue.set_property("leaky", 2)
            aqueue.set_property("max-size-buffers", 8)
            self._pipeline.add(aqueue)
            aqueue.sync_state_with_parent()
            atee_pad = self._atee.request_pad_simple("src_%u")
            atee_pad.link(aqueue.get_static_pad("sink"))
            webrtc_asink = webrtc.request_pad_simple("sink_%u")
            aqueue.get_static_pad("src").link(webrtc_asink)
            peer.aqueue = aqueue
            peer.atee_pad = atee_pad

        webrtc.connect("on-negotiation-needed", self._on_negotiation_needed, peer)
        webrtc.connect("on-ice-candidate", self._on_ice_candidate, peer)
        webrtc.connect("on-data-channel", self._on_remote_data_channel, peer)
        webrtc.sync_state_with_parent()

        # Configure UDP port range on the internal nice agent if supported
        self._configure_ice_ports(webrtc)

        # Create the input DataChannel from the server side so the browser gets it automatically
        opts = Gst.Structure.new_from_string("application/x-gst-data-channel-options,ordered=false,max-retransmits=0")
        dc = webrtc.emit("create-data-channel", "input", opts)
        if dc is not None:
            self._bind_data_channel(peer, dc)

        self.request_keyframe()
        return False

    def _configure_ice_ports(self, webrtc: Any) -> None:
        lo, hi = self.config.udp_port_range
        try:
            ice_agent = webrtc.get_property("ice-agent")
            if ice_agent is not None:
                ice_agent.set_property("min-rtp-port", lo)
                ice_agent.set_property("max-rtp-port", hi)
        except Exception:
            pass

    def _bind_data_channel(self, peer: _PeerSession, dc: Any) -> None:
        peer.data_channel = dc
        dc.connect("on-message-string", self._on_dc_message, peer)
        dc.connect("on-message-data", self._on_dc_data, peer)

    def _on_remote_data_channel(self, _webrtc: Any, dc: Any, peer: _PeerSession) -> None:
        self._bind_data_channel(peer, dc)

    def _on_dc_message(self, _dc: Any, text: str, _peer: _PeerSession) -> None:
        try:
            msg = json.loads(text)
            if isinstance(msg, dict):
                self.input_handler.handle_event(msg)
        except (json.JSONDecodeError, ValueError, TypeError):
            pass

    def _on_dc_data(self, _dc: Any, gbytes: Any, peer: _PeerSession) -> None:
        try:
            raw = gbytes.get_data()
            if raw:
                self._on_dc_message(_dc, raw.decode("utf-8", errors="replace"), peer)
        except Exception:
            pass

    def _on_negotiation_needed(self, webrtc: Any, peer: _PeerSession) -> None:
        promise = Gst.Promise.new_with_change_func(self._on_offer_created, webrtc, peer)
        webrtc.emit("create-offer", None, promise)

    def _on_offer_created(self, promise: Any, webrtc: Any, peer: _PeerSession) -> None:
        if peer.closed:
            return
        promise.wait()
        reply = promise.get_reply()
        offer = reply.get_value("offer")
        set_promise = Gst.Promise.new()
        webrtc.emit("set-local-description", offer, set_promise)
        set_promise.interrupt()
        sdp_text = offer.sdp.as_text()
        peer.on_signal({"type": "offer", "peer_id": peer.peer_id, "sdp": sdp_text})

    def _on_ice_candidate(self, _webrtc: Any, mline_index: int, candidate: str, peer: _PeerSession) -> None:
        if not peer.closed:
            peer.on_signal(
                {
                    "type": "ice",
                    "peer_id": peer.peer_id,
                    "candidate": {"candidate": candidate, "sdpMLineIndex": int(mline_index)},
                }
            )

    def handle_answer(self, peer_id: str, sdp_text: str) -> None:
        with self._lock:
            peer = self._peers.get(peer_id)
        if not peer or peer.closed:
            return
        GLib.idle_add(self._set_remote_answer, peer, sdp_text)

    def _set_remote_answer(self, peer: _PeerSession, sdp_text: str) -> bool:
        if peer.closed or peer.webrtc is None:
            return False
        res, sdpmsg = GstSdp.SDPMessage.new()
        if res != GstSdp.SDPResult.OK:
            return False
        GstSdp.sdp_message_parse_buffer(sdp_text.encode("utf-8"), sdpmsg)
        answer = GstWebRTC.WebRTCSessionDescription.new(GstWebRTC.WebRTCSDPType.ANSWER, sdpmsg)
        promise = Gst.Promise.new()
        peer.webrtc.emit("set-remote-description", answer, promise)
        promise.interrupt()
        self.request_keyframe()
        return False

    def handle_ice(self, peer_id: str, mline_index: int, candidate: str) -> None:
        with self._lock:
            peer = self._peers.get(peer_id)
        if not peer or peer.closed:
            return
        GLib.idle_add(self._add_ice_candidate, peer, int(mline_index), candidate)

    def _add_ice_candidate(self, peer: _PeerSession, mline_index: int, candidate: str) -> bool:
        if peer.closed or peer.webrtc is None or not candidate:
            return False
        peer.webrtc.emit("add-ice-candidate", mline_index, candidate)
        return False

    def request_keyframe(self) -> None:
        if not self._available or self._vtee is None:
            return
        GLib.idle_add(self._send_keyframe_in_gst)

    def _send_keyframe_in_gst(self) -> bool:
        if self._vtee is None:
            return False
        sink_pad = self._vtee.get_static_pad("sink")
        if sink_pad is None:
            return False
        struct_ev = Gst.Structure.new_empty("GstForceKeyUnit")
        struct_ev.set_value("all-headers", True)
        ev = Gst.Event.new_custom(Gst.EventType.CUSTOM_UPSTREAM, struct_ev)
        sink_pad.send_event(ev)
        return False

    def close_peer(self, peer_id: str) -> None:
        with self._lock:
            peer = self._peers.pop(peer_id, None)
        if not peer:
            return
        peer.closed = True
        if GST_AVAILABLE and GLib is not None and self._pipeline is not None:
            GLib.idle_add(self._detach_peer_in_gst, peer)

    def _detach_peer_in_gst(self, peer: _PeerSession) -> bool:
        if self._pipeline is None:
            return False
        for tee, pad, queue in (
            (self._vtee, peer.vtee_pad, peer.vqueue),
            (self._atee, peer.atee_pad, peer.aqueue),
        ):
            if tee is not None and pad is not None and queue is not None:
                try:
                    pad.unlink(queue.get_static_pad("sink"))
                    tee.release_request_pad(pad)
                except Exception:
                    pass
                queue.set_state(Gst.State.NULL)
                self._pipeline.remove(queue)
        if peer.webrtc is not None:
            peer.webrtc.set_state(Gst.State.NULL)
            self._pipeline.remove(peer.webrtc)
        return False

    def stop(self) -> None:
        with self._lock:
            peer_ids = list(self._peers.keys())
        for pid in peer_ids:
            self.close_peer(pid)
        if self._pipeline is not None and GST_AVAILABLE:
            self._pipeline.set_state(Gst.State.NULL)
            self._pipeline = None
        if self._loop is not None:
            self._loop.quit()
            self._loop = None
        self._available = False
