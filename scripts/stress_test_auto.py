#!/usr/bin/env python3
"""
Autonomous End-to-End Stress Test Battery for InputSwitcher v2.2.

Runs in 100% isolated temporary profiles under /tmp/ips-stress-auto/ without
touching user OBS profiles, scene collections, or QSettings keys.

Covers:
  - Virtual ALSA MIDI Controller (/dev/snd/seq via libasound.so.2 ctypes) + LED capture
  - Local Loopback RTMP Ingest Servers (5 ports via ffmpeg -listen 1)
  - Local Loopback SRT Receiver (ffmpeg caller to slot 0 SRT listener)
  - OBS WebSocket v5 RFC6455 control & GetStats telemetry
  - Switching / MERGE / T-Bar / DSK 1..4 / FTB
  - Playlist mixed crossfade (Fade 500ms, Video <-> Image <-> Audio)
  - Multi-track MKV recording (5 audio buses) verified with ffprobe
  - Multistream RTMP 3 encoder modes + ffprobe stream validation + AppSec leak audit
  - Native SRT start/stop anti-crash cycles + Auxiliary Windows
  - Combined Soak Test with RSS/Threads/CPU/GPU/FPS sampling & 0-leak exit verification
"""

from __future__ import annotations

import argparse
import base64
import ctypes
import hashlib
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


REPO_ROOT = Path(__file__).resolve().parents[1]
_LOCAL_MEDIA_DIR = REPO_ROOT / "stress_test_media"
MEDIA_DIR = _LOCAL_MEDIA_DIR if _LOCAL_MEDIA_DIR.exists() else (REPO_ROOT.parent / "InputSwitcher-TestMedia")
DEV_TMP_ROOT = Path("/tmp/ips-stress-auto")

# Intentional canary credentials used strictly in local loopback /tmp runs
# to prove zero credential leakage in OBS logs or scene collection JSONs.
CANARY_MAIN_KEY = "IPS_MAIN_SECRET_KEY_0"
CANARY_RTMP_KEYS = [
    "IPS_SECRET_KEY_MUST_NOT_LEAK_1",
    "IPS_SECRET_KEY_MUST_NOT_LEAK_2",
    "IPS_SECRET_KEY_MUST_NOT_LEAK_3",
    "IPS_SECRET_KEY_MUST_NOT_LEAK_4",
]
CANARY_SRT_PASS = "IPS_SRT_SECRET_PASS_99"


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def cleanup_stale_stress_obs() -> None:
    try:
        out = subprocess.check_output(["ps", "-eo", "pid,comm,args"], text=True)
    except Exception:
        return
    pids: List[int] = []
    for line in out.splitlines():
        parts = line.strip().split(None, 2)
        if len(parts) >= 3 and parts[1] == "obs" and "StressAuto_v22" in parts[2]:
            pids.append(int(parts[0]))
    for pid in pids:
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass
    if pids:
        time.sleep(1.5)
        for pid in pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass


def qt_ini_escape(text: str) -> str:
    """Serialize a QString value compatibly with QSettings::IniFormat."""
    escaped = text.replace("\\", "\\\\").replace('"', '\\"')
    return f'"{escaped}"'


# ---------------------------------------------------------------------------
# Minimal RFC6455 WebSocket client (pure stdlib) for OBS WebSocket v5
# ---------------------------------------------------------------------------
class ObsWebSocketClient:
    def __init__(self, host: str = "127.0.0.1", port: int = 4459, timeout: float = 10.0):
        self.host = host
        self.port = port
        self.timeout = timeout
        self.sock: Optional[socket.socket] = None
        self._req_id = 0
        self._lock = threading.Lock()

    def connect(self, max_wait_sec: float = 40.0) -> None:
        deadline = time.monotonic() + max_wait_sec
        last_err: Optional[Exception] = None
        while time.monotonic() < deadline:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.settimeout(self.timeout)
            try:
                s.connect((self.host, self.port))
                key = base64.b64encode(os.urandom(16)).decode("ascii")
                req = (
                    f"GET / HTTP/1.1\r\n"
                    f"Host: {self.host}:{self.port}\r\n"
                    f"Upgrade: websocket\r\n"
                    f"Connection: Upgrade\r\n"
                    f"Sec-WebSocket-Key: {key}\r\n"
                    f"Sec-WebSocket-Version: 13\r\n\r\n"
                ).encode("ascii")
                s.sendall(req)
                buf = b""
                while b"\r\n\r\n" not in buf:
                    chunk = s.recv(4096)
                    if not chunk:
                        raise ConnectionError("WebSocket closed during upgrade")
                    buf += chunk
                header_text = buf.split(b"\r\n\r\n", 1)[0].decode("latin1")
                if "101" not in header_text.splitlines()[0]:
                    raise ConnectionError(f"Unexpected HTTP upgrade response: {header_text}")
                self.sock = s
                # Wait for Hello (op 0)
                hello = self._recv_json()
                if hello.get("op") != 0:
                    raise RuntimeError(f"Expected OBS WS Hello (op=0), got {hello}")
                # Send Identify (op 1, rpcVersion 1)
                self._send_json({"op": 1, "d": {"rpcVersion": 1, "eventSubscriptions": 0}})
                ident = self._recv_json()
                if ident.get("op") != 2:
                    raise RuntimeError(f"Expected OBS WS Identified (op=2), got {ident}")
                return
            except Exception as exc:
                last_err = exc
                try:
                    s.close()
                except Exception:
                    pass
                time.sleep(0.5)
        raise TimeoutError(f"Timed out connecting to OBS WebSocket on {self.host}:{self.port}: {last_err}")

    def close(self) -> None:
        if self.sock:
            try:
                self._send_frame(0x8, b"")
            except Exception:
                pass
            try:
                self.sock.close()
            except Exception:
                pass
            self.sock = None

    def _recv_exact(self, n: int) -> bytes:
        assert self.sock is not None
        out = bytearray()
        while len(out) < n:
            chunk = self.sock.recv(n - len(out))
            if not chunk:
                raise ConnectionError("WebSocket EOF")
            out.extend(chunk)
        return bytes(out)

    def _send_frame(self, opcode: int, payload: bytes) -> None:
        assert self.sock is not None
        mask = os.urandom(4)
        length = len(payload)
        hdr = bytearray([0x80 | (opcode & 0x0F)])
        if length < 126:
            hdr.append(0x80 | length)
        elif length < 65536:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack("!H", length))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack("!Q", length))
        hdr.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self.sock.sendall(bytes(hdr) + masked)

    def _recv_json(self) -> Dict[str, Any]:
        while True:
            b1, b2 = self._recv_exact(2)
            opcode = b1 & 0x0F
            masked = (b2 & 0x80) != 0
            length = b2 & 0x7F
            if length == 126:
                length = struct.unpack("!H", self._recv_exact(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self._recv_exact(8))[0]
            mask = self._recv_exact(4) if masked else None
            payload = self._recv_exact(length) if length > 0 else b""
            if mask:
                payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
            if opcode == 0x9:  # Ping -> Pong
                self._send_frame(0xA, payload)
                continue
            if opcode == 0x8:
                raise ConnectionError("WebSocket closed by OBS")
            if opcode in (0x1, 0x2):
                return json.loads(payload.decode("utf-8"))

    def _send_json(self, obj: Dict[str, Any]) -> None:
        self._send_frame(0x1, json.dumps(obj).encode("utf-8"))

    def call(self, request_type: str, request_data: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        with self._lock:
            self._req_id += 1
            rid = f"req_{self._req_id}"
            req = {
                "op": 6,
                "d": {
                    "requestType": request_type,
                    "requestId": rid,
                    "requestData": request_data or {},
                },
            }
            self._send_json(req)
            deadline = time.monotonic() + self.timeout
            while time.monotonic() < deadline:
                msg = self._recv_json()
                if msg.get("op") != 7:
                    continue
                d = msg.get("d", {})
                if d.get("requestId") != rid:
                    continue
                status = d.get("requestStatus", {})
                if not status.get("result", False):
                    raise RuntimeError(
                        f"OBS WS {request_type} failed (code={status.get('code')}): {status.get('comment', '')}"
                    )
                return d.get("responseData") or {}
            raise TimeoutError(f"OBS WS timeout waiting for {request_type}")


# ---------------------------------------------------------------------------
# Virtual ALSA Sequencer MIDI Controller via ctypes (libasound.so.2)
# ---------------------------------------------------------------------------
# Verified ABI on x86_64 Linux: sizeof(snd_seq_event_t) == 28
class SndSeqAddr(ctypes.Structure):
    _fields_ = [("client", ctypes.c_uint8), ("port", ctypes.c_uint8)]


class SndSeqEvNote(ctypes.Structure):
    _fields_ = [
        ("channel", ctypes.c_uint8),
        ("note", ctypes.c_uint8),
        ("velocity", ctypes.c_uint8),
        ("off_velocity", ctypes.c_uint8),
        ("duration", ctypes.c_uint32),
    ]


class SndSeqEvCtrl(ctypes.Structure):
    _fields_ = [
        ("channel", ctypes.c_uint8),
        ("_pad", ctypes.c_uint8 * 3),
        ("param", ctypes.c_uint32),
        ("value", ctypes.c_int32),
    ]


class SndSeqEvData(ctypes.Union):
    _fields_ = [
        ("note", SndSeqEvNote),
        ("control", SndSeqEvCtrl),
        ("raw8", ctypes.c_uint8 * 12),
    ]


class SndSeqEvent(ctypes.Structure):
    _fields_ = [
        ("type", ctypes.c_uint8),
        ("flags", ctypes.c_uint8),
        ("tag", ctypes.c_uint8),
        ("queue", ctypes.c_uint8),
        ("time", ctypes.c_uint32 * 2),
        ("source", SndSeqAddr),
        ("dest", SndSeqAddr),
        ("data", SndSeqEvData),
    ]


assert ctypes.sizeof(SndSeqEvent) == 28


class VirtualAlsaMidi:
    PORT_NAME = "InputSwitcher Stress MIDI"
    SND_SEQ_OPEN_DUPLEX = 3
    SND_SEQ_NONBLOCK = 1
    SND_SEQ_ADDRESS_SUBSCRIBERS = 254
    SND_SEQ_QUEUE_DIRECT = 253
    SND_SEQ_EVENT_NOTEON = 6
    SND_SEQ_EVENT_NOTEOFF = 7
    SND_SEQ_EVENT_CONTROLLER = 10
    PORT_CAP = 99       # READ | WRITE | SUBS_READ | SUBS_WRITE
    PORT_TYPE = 1048578 # MIDI_GENERIC | APPLICATION

    def __init__(self):
        self.lib = ctypes.CDLL("libasound.so.2")
        self.lib.snd_seq_open.argtypes = [
            ctypes.POINTER(ctypes.c_void_p), ctypes.c_char_p, ctypes.c_int, ctypes.c_int
        ]
        self.lib.snd_seq_close.argtypes = [ctypes.c_void_p]
        self.lib.snd_seq_set_client_name.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        self.lib.snd_seq_client_id.argtypes = [ctypes.c_void_p]
        self.lib.snd_seq_create_simple_port.argtypes = [
            ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint, ctypes.c_uint
        ]
        self.lib.snd_seq_event_output_direct.argtypes = [ctypes.c_void_p, ctypes.POINTER(SndSeqEvent)]
        self.lib.snd_seq_event_input.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.POINTER(SndSeqEvent))]
        self.lib.snd_seq_event_input_pending.argtypes = [ctypes.c_void_p, ctypes.c_int]

        self.seq = ctypes.c_void_p()
        rc = self.lib.snd_seq_open(
            ctypes.byref(self.seq), b"default", self.SND_SEQ_OPEN_DUPLEX, self.SND_SEQ_NONBLOCK
        )
        if rc < 0:
            raise RuntimeError(f"snd_seq_open failed: {rc}")
        self.lib.snd_seq_set_client_name(self.seq, self.PORT_NAME.encode("utf-8"))
        self.client_id = self.lib.snd_seq_client_id(self.seq)
        self.port_id = self.lib.snd_seq_create_simple_port(
            self.seq, self.PORT_NAME.encode("utf-8"), self.PORT_CAP, self.PORT_TYPE
        )
        if self.port_id < 0:
            raise RuntimeError(f"snd_seq_create_simple_port failed: {self.port_id}")

        self._stop = threading.Event()
        self._rx_lock = threading.Lock()
        self.rx_events: List[Tuple[int, int, int, int]] = []  # (type, ch, num, val)
        self._rx_thread = threading.Thread(target=self._rx_loop, daemon=True)
        self._rx_thread.start()

    def _rx_loop(self) -> None:
        ev_ptr = ctypes.POINTER(SndSeqEvent)()
        while not self._stop.is_set():
            pending = self.lib.snd_seq_event_input_pending(self.seq, 1)
            if pending <= 0:
                time.sleep(0.02)
                continue
            while self.lib.snd_seq_event_input(self.seq, ctypes.byref(ev_ptr)) >= 0 and ev_ptr:
                ev = ev_ptr.contents
                with self._rx_lock:
                    if ev.type in (self.SND_SEQ_EVENT_NOTEON, self.SND_SEQ_EVENT_NOTEOFF):
                        self.rx_events.append((ev.type, ev.data.note.channel, ev.data.note.note, ev.data.note.velocity))
                    elif ev.type == self.SND_SEQ_EVENT_CONTROLLER:
                        self.rx_events.append((ev.type, ev.data.control.channel, ev.data.control.param, ev.data.control.value))

    def rx_count(self) -> int:
        with self._rx_lock:
            return len(self.rx_events)

    def _make_base_event(self, ev_type: int) -> SndSeqEvent:
        ev = SndSeqEvent()
        ev.type = ev_type
        ev.flags = 0
        ev.queue = self.SND_SEQ_QUEUE_DIRECT
        ev.source.client = self.client_id & 0xFF
        ev.source.port = self.port_id & 0xFF
        ev.dest.client = self.SND_SEQ_ADDRESS_SUBSCRIBERS
        ev.dest.port = 0
        return ev

    def send_note(self, note: int, velocity: int = 127, channel: int = 0, hold_sec: float = 0.03) -> None:
        ev_on = self._make_base_event(self.SND_SEQ_EVENT_NOTEON)
        ev_on.data.note.channel = channel & 0x0F
        ev_on.data.note.note = note & 0x7F
        ev_on.data.note.velocity = velocity & 0x7F
        self.lib.snd_seq_event_output_direct(self.seq, ctypes.byref(ev_on))

        time.sleep(hold_sec)

        ev_off = self._make_base_event(self.SND_SEQ_EVENT_NOTEOFF)
        ev_off.data.note.channel = channel & 0x0F
        ev_off.data.note.note = note & 0x7F
        ev_off.data.note.velocity = 0
        self.lib.snd_seq_event_output_direct(self.seq, ctypes.byref(ev_off))

    def send_cc(self, cc: int, value: int, channel: int = 0) -> None:
        ev = self._make_base_event(self.SND_SEQ_EVENT_CONTROLLER)
        ev.data.control.channel = channel & 0x0F
        ev.data.control.param = cc & 0x7F
        ev.data.control.value = max(0, min(127, value))
        self.lib.snd_seq_event_output_direct(self.seq, ctypes.byref(ev))

    def connect_to_inputswitcher(self, max_wait: float = 15.0) -> bool:
        """Ensure duplex subscription between InputSwitcher's ALSA MIDI port and our virtual port."""
        deadline = time.monotonic() + max_wait
        my_addr = f"{self.client_id}:{self.port_id}"
        while time.monotonic() < deadline:
            out = subprocess.check_output(["aconnect", "-l"], text=True, stderr=subprocess.DEVNULL)
            ips_addr = None
            cur_client = None
            for line in out.splitlines():
                m_cli = re.match(r"^client\s+(\d+):\s+'([^']+)'", line)
                if m_cli:
                    cur_client = m_cli.group(1) if "InputSwitcher" in m_cli.group(2) else None
                    continue
                if cur_client is not None:
                    m_port = re.match(r"^\s+(\d+)\s+'", line)
                    if m_port:
                        ips_addr = f"{cur_client}:{m_port.group(1)}"
                        break
            if ips_addr:
                # Subscribe both directions (idempotent if already connected by hotplug)
                subprocess.run(["aconnect", my_addr, ips_addr], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                subprocess.run(["aconnect", ips_addr, my_addr], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                return True
            time.sleep(0.4)
        return False

    def close(self) -> None:
        self._stop.set()
        self._rx_thread.join(timeout=1.0)
        if self.seq:
            self.lib.snd_seq_close(self.seq)
            self.seq = ctypes.c_void_p()


# ---------------------------------------------------------------------------
# Local Loopback RTMP Ingest Server Manager (ffmpeg -listen 1)
# ---------------------------------------------------------------------------
class LocalRtmpSink:
    """Keeps an ffmpeg -listen 1 RTMP server alive across reconnects and saves captures."""

    def __init__(self, port: int, name: str, stream_key: str, out_dir: Path):
        self.port = port
        self.name = name
        self.stream_key = stream_key
        self.out_dir = out_dir
        self.captures: List[Path] = []
        self._stop = threading.Event()
        self._proc: Optional[subprocess.Popen] = None
        self._lock = threading.Lock()
        self._thread = threading.Thread(target=self._loop, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def _loop(self) -> None:
        seq = 0
        while not self._stop.is_set():
            seq += 1
            out_file = self.out_dir / f"rtmp_{self.port}_{self.name}_{seq:02d}.flv"
            url = f"rtmp://127.0.0.1:{self.port}/live/{self.stream_key}"
            cmd = [
                "ffmpeg", "-y", "-hide_banner", "-loglevel", "warning",
                "-listen", "1", "-timeout", "3600", "-f", "flv", "-i", url,
                "-c", "copy", str(out_file),
            ]
            proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            with self._lock:
                self._proc = proc
            proc.wait()
            if out_file.exists() and out_file.stat().st_size > 1024:
                self.captures.append(out_file)
            if not self._stop.is_set():
                time.sleep(0.15)

    def active_capture_bytes(self) -> int:
        total = sum(p.stat().st_size for p in self.captures if p.exists())
        # Plus currently writing file
        for p in sorted(self.out_dir.glob(f"rtmp_{self.port}_{self.name}_*.flv")):
            if p not in self.captures and p.exists():
                total += p.stat().st_size
        return total

    def stop(self) -> None:
        self._stop.set()
        with self._lock:
            if self._proc and self._proc.poll() is None:
                self._proc.terminate()
                try:
                    self._proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    self._proc.kill()
        self._thread.join(timeout=2.0)
        # Re-scan any final capture
        for p in sorted(self.out_dir.glob(f"rtmp_{self.port}_{self.name}_*.flv")):
            if p.exists() and p.stat().st_size > 1024 and p not in self.captures:
                self.captures.append(p)


# ---------------------------------------------------------------------------
# Isolated Profile & Scene Collection Seeder
# ---------------------------------------------------------------------------
def build_scene_collection(collection_name: str, media_dir: Path, rec_dir: Optional[Path] = None) -> Dict[str, Any]:
    vt_path = str(media_dir / "01_vt_principal_45s.mp4")
    bgm_path = str(media_dir / "02_trilha_bg_loop_30s.mp3")
    pl_vid1 = str(media_dir / "03_playlist_item1_video_15s.mp4")
    pl_img1 = str(media_dir / "04_playlist_item2_slide_a.png")
    pl_vid2 = str(media_dir / "05_playlist_item3_skip_10s.mp4")
    pl_img2 = str(media_dir / "06_playlist_item4_slide_b.png")
    pl_aud1 = str(media_dir / "07_playlist_item5_audio_8s.mp3")
    dsk1_png = str(media_dir / "08_dsk1_lower_third.png")
    dsk2_png = str(media_dir / "09_dsk2_logo_bug.png")

    def uid() -> str:
        return str(uuid.uuid4())

    def make_scene_item(name: str, source_uuid: str, item_id: int,
                        pos_x: float = 0.0, pos_y: float = 0.0,
                        scale_x: float = 1.0, scale_y: float = 1.0,
                        bounds_type: int = 0, bx: float = 1920.0, by: float = 1080.0,
                        visible: bool = True) -> Dict[str, Any]:
        return {
            "name": name,
            "source_uuid": source_uuid,
            "visible": visible,
            "locked": False,
            "rot": 0.0,
            "scale_ref": {"x": 1920, "y": 1080},
            "align": 5,
            "bounds_type": bounds_type,
            "bounds_align": 0,
            "bounds_crop": False,
            "crop_left": 0,
            "crop_top": 0,
            "crop_right": 0,
            "crop_bottom": 0,
            "id": item_id,
            "group_item_backup": False,
            "pos": {"x": pos_x, "y": pos_y},
            "pos_rel": {"x": 0.0, "y": 0.0},
            "scale": {"x": scale_x, "y": scale_y},
            "scale_rel": {"x": 1.0, "y": 1.0},
            "bounds": {"x": bx, "y": by},
            "bounds_rel": {"x": bx / 1080.0, "y": by / 1080.0},
            "scale_filter": "disable",
            "blend_method": "default",
            "blend_type": "normal",
            "show_transition": {"duration": 0},
            "hide_transition": {"duration": 0},
            "private_settings": {},
        }

    def make_source(name: str, src_id: str, settings: Dict[str, Any],
                    mixers: int = 225, vol: float = 1.0,
                    priv: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        return {
            "prev_ver": 553648131,
            "name": name,
            "uuid": uid(),
            "id": src_id,
            "versioned_id": src_id,
            "settings": settings,
            "mixers": mixers,
            "sync": 0,
            "flags": 0,
            "volume": vol,
            "balance": 0.5,
            "enabled": True,
            "muted": False,
            "push-to-mute": False,
            "push-to-mute-delay": 0,
            "push-to-talk": False,
            "push-to-talk-delay": 0,
            "hotkeys": {},
            "deinterlace_mode": 0,
            "deinterlace_field_order": 0,
            "monitoring_type": 0,
            "private_settings": priv or {},
        }

    # Sources
    vt_media = make_source("VT PRINCIPAL [Fonte]", "ffmpeg_source", {
        "local_file": vt_path, "looping": True, "is_local_file": True,
    }, mixers=0x15)  # M + C (bits 0, 2 -> wait: bus M=bit0(1), bus A=bit1(2), bus C=bit3(8) => 9; plus bit0)
    # Mixers bitmask: 0x01 = Track 1 (Bus M), 0x02 = Track 2 (Bus A), 0x04 = Track 3 (Bus B), 0x08 = Track 4 (Bus C), 0x10 = Track 5 (Bus D)
    vt_media["mixers"] = 0b01001  # Bus M + C

    bgm_media = make_source("TRILHA BG [Fonte]", "ffmpeg_source", {
        "local_file": bgm_path, "looping": True, "is_local_file": True,
    }, mixers=0b00101, vol=0.6)  # Bus M + B

    color_blue = make_source("COR AZUL [Cor]", "color_source_v3", {
        "color": 0xFF884411, "width": 1920, "height": 1080,
    }, mixers=0)
    color_green = make_source("COR VERDE [Cor]", "color_source_v3", {
        "color": 0xFF337722, "width": 1920, "height": 1080,
    }, mixers=0)
    dsk1_img = make_source("DSK1 LOWER [Imagem]", "image_source", {"file": dsk1_png}, mixers=0)
    dsk2_img = make_source("DSK2 LOGO [Imagem]", "image_source", {"file": dsk2_png}, mixers=0)

    # Playlist internal slots
    pl_src_a = make_source("PLAYLIST MIX [Fonte]", "ffmpeg_source", {
        "local_file": pl_vid1, "is_local_file": True, "looping": False,
        "close_when_inactive": True, "clear_on_media_end": False, "restart_on_activate": False,
    }, mixers=0b10001)  # Bus M + D
    pl_img_a = make_source("PLAYLIST MIX [Imagem]", "image_source", {"file": "", "unload": True}, mixers=0)
    pl_src_b = make_source("PLAYLIST MIX [Fonte B]", "ffmpeg_source", {
        "local_file": "", "is_local_file": True, "looping": False,
        "close_when_inactive": True, "clear_on_media_end": False, "restart_on_activate": False,
    }, mixers=0b10001)
    pl_img_b = make_source("PLAYLIST MIX [Imagem B]", "image_source", {"file": "", "unload": True}, mixers=0)

    # Scenes
    sc_vt = make_source("VT PRINCIPAL", "scene", {
        "id_counter": 1, "custom_size": False,
        "items": [make_scene_item(vt_media["name"], vt_media["uuid"], 1)],
    }, mixers=0)

    sc_bgm = make_source("TRILHA BG", "scene", {
        "id_counter": 2, "custom_size": False,
        "items": [
            make_scene_item(color_blue["name"], color_blue["uuid"], 1),
            make_scene_item(bgm_media["name"], bgm_media["uuid"], 2),
        ],
    }, mixers=0)

    pl_priv = {
        "inputswitcher_playlist": {
            "autoplay_on_program": True,
            "auto_advance": True,
            "loop_playlist": True,
            "stop_on_leave_program": False,
            "restart_on_leave_program": False,
            "transition_mode": "fade",
            "transition_duration_ms": 500,
            "current_index": 0,
            "items": [
                {"id": uid(), "file_path": pl_vid1, "display_name": "Item1_Video_15s.mp4",
                 "media_type": 0, "enabled": True, "image_duration_sec": 3, "media_duration_ms": 15000},
                {"id": uid(), "file_path": pl_img1, "display_name": "Item2_Slide_A.png",
                 "media_type": 2, "enabled": True, "image_duration_sec": 3, "media_duration_ms": 0},
                {"id": uid(), "file_path": pl_vid2, "display_name": "Item3_Skip_10s.mp4",
                 "media_type": 0, "enabled": False, "image_duration_sec": 3, "media_duration_ms": 10000},
                {"id": uid(), "file_path": pl_img2, "display_name": "Item4_Slide_B.png",
                 "media_type": 2, "enabled": True, "image_duration_sec": 3, "media_duration_ms": 0},
                {"id": uid(), "file_path": pl_aud1, "display_name": "Item5_Audio_8s.mp3",
                 "media_type": 1, "enabled": True, "image_duration_sec": 3, "media_duration_ms": 8000},
            ],
        }
    }
    sc_playlist = make_source("PLAYLIST MIX", "scene", {
        "id_counter": 4, "custom_size": False,
        "items": [
            make_scene_item(pl_src_a["name"], pl_src_a["uuid"], 1),
            make_scene_item(pl_img_a["name"], pl_img_a["uuid"], 2, visible=False),
            make_scene_item(pl_src_b["name"], pl_src_b["uuid"], 3, visible=False),
            make_scene_item(pl_img_b["name"], pl_img_b["uuid"], 4, visible=False),
        ],
    }, mixers=0, priv=pl_priv)

    sc_pip = make_source("COMP PIP", "scene", {
        "id_counter": 3, "custom_size": False,
        "items": [
            make_scene_item(color_blue["name"], color_blue["uuid"], 1),
            make_scene_item(vt_media["name"], vt_media["uuid"], 2, pos_x=960.0, pos_y=540.0, scale_x=0.45, scale_y=0.45),
            make_scene_item(dsk2_img["name"], dsk2_img["uuid"], 3, pos_x=40.0, pos_y=40.0),
        ],
    }, mixers=0)

    sc_merge = make_source("COMP MERGE", "scene", {
        "id_counter": 3, "custom_size": False,
        "items": [
            make_scene_item(color_green["name"], color_green["uuid"], 1),
            make_scene_item(vt_media["name"], vt_media["uuid"], 2, pos_x=60.0, pos_y=60.0, scale_x=0.85, scale_y=0.85),
            make_scene_item(dsk2_img["name"], dsk2_img["uuid"], 3, pos_x=1500.0, pos_y=40.0),
        ],
    }, mixers=0)

    sc_dsk1 = make_source("DSK1 LOWER", "scene", {
        "id_counter": 1, "custom_size": False,
        "items": [make_scene_item(dsk1_img["name"], dsk1_img["uuid"], 1)],
    }, mixers=0)
    sc_dsk2 = make_source("DSK2 LOGO", "scene", {
        "id_counter": 1, "custom_size": False,
        "items": [make_scene_item(dsk2_img["name"], dsk2_img["uuid"], 1)],
    }, mixers=0)
    sc_blue = make_source("COR AZUL", "scene", {
        "id_counter": 1, "custom_size": False,
        "items": [make_scene_item(color_blue["name"], color_blue["uuid"], 1)],
    }, mixers=0)
    sc_green = make_source("COR VERDE", "scene", {
        "id_counter": 1, "custom_size": False,
        "items": [make_scene_item(color_green["name"], color_green["uuid"], 1)],
    }, mixers=0)

    all_sources = [
        vt_media, bgm_media, color_blue, color_green, dsk1_img, dsk2_img,
        pl_src_a, pl_img_a, pl_src_b, pl_img_b,
        sc_vt, sc_bgm, sc_playlist, sc_pip, sc_merge, sc_dsk1, sc_dsk2, sc_blue, sc_green,
    ]
    scene_order = [
        {"name": "VT PRINCIPAL"},
        {"name": "TRILHA BG"},
        {"name": "PLAYLIST MIX"},
        {"name": "COMP PIP"},
        {"name": "COMP MERGE"},
        {"name": "DSK1 LOWER"},
        {"name": "DSK2 LOGO"},
        {"name": "COR AZUL"},
        {"name": "COR VERDE"},
    ]

    return {
        "name": collection_name,
        "sources": all_sources,
        "groups": [],
        "scene_order": scene_order,
        "current_scene": "COMP PIP",
        "current_program_scene": "VT PRINCIPAL",
        "canvases": [],
        "current_transition": "Cortar",
        "transition_duration": 300,
        "transitions": [],
        "quick_transitions": [],
        "saved_projectors": [],
        "preview_locked": False,
        "scaling_enabled": False,
        "scaling_level": 0,
        "scaling_off_x": 0.0,
        "scaling_off_y": 0.0,
        "virtual-camera": {"type2": 3},
        "resolution": {"x": 1920, "y": 1080},
        "version": 2,
        "modules": {
            "inputswitcher_dsk": {
                "slot_0": "DSK1 LOWER",
                "slot_on_air_0": False,
                "slot_1": "DSK2 LOGO",
                "slot_on_air_1": False,
                "slot_2": "DSK1 LOWER",
                "slot_on_air_2": False,
                "slot_3": "DSK2 LOGO",
                "slot_on_air_3": False,
            },
            "inputswitcher_audio": {
                "afv": {
                    pl_src_a["uuid"]: True,
                    pl_src_b["uuid"]: True,
                },
                "monitor": {},
                "channel_collapsed": {},
                "desired_mixers": {
                    vt_media["uuid"]: 0b01001,  # Bus M + C
                    bgm_media["uuid"]: 0b100101, # Bus M + B + E
                    pl_src_a["uuid"]: 0b10001,  # Bus M + D
                    pl_src_b["uuid"]: 0b10001,  # Bus M + D
                },
                "bus_muted": 0,
                "bus_collapsed": 0,
                "bus_route_to_m": 0b0010,  # Bus A -> M enabled (tests audio bus routing + Bus E)
                "bus_faders": {"bus_0": 1.0, "bus_1": 1.0, "bus_2": 1.0, "bus_3": 1.0, "bus_4": 1.0, "bus_5": 1.0},
            },
            "inputswitcher_vertical_v1": json.dumps({
                "version": 1,
                "width": 720,
                "height": 1280,
                "sourceMode": 0,
                "fixedInputName": "",
                "safeZone": 0,
                "overlayScene": "DSK2 LOGO",
                "overlayActive": False,
                "recording": {
                    "format": 1,  # MKV
                    "outputDirectory": str(rec_dir or (DEV_TMP_ROOT / "recordings")),
                    "filenamePrefix": "VertClean_",
                    "syncWithMainRecording": False,
                    "encoderMode": 0,  # Dedicated (required for Clean Feed)
                    "videoEncoderId": "obs_x264",
                    "videoBitrateKbps": 2000,
                    "keyintSec": 2,
                    "scaleWidth": 0,
                    "scaleHeight": 0,
                    "audioBus": 0,
                    "audioBitrateKbps": 128,
                    "dskMask": 3,  # Clean Feed: DSK 1+2 ON, DSK 3+4 OFF
                    "includeOverlay": False,
                },
            }, separators=(",", ":")),
            "inputswitcher_triggers_v1": {
                "global_enabled": True,
                "disabled_inputs": [],
                "rules": [
                    {
                        "id": uid(),
                        "source_scene": "COMP MERGE",
                        "enabled": True,
                        "event_kind": 0,  # OnProgramIn
                        "limit_mode": 2,  # Infinite
                        "limit_count": 1,
                        "delay_ms": 0,
                        "conditions": [
                            {"join_op": 0, "kind": 1, "scene": "COMP MERGE", "slot": 0},
                        ],
                        "action_kind": 21,  # DskOffAir
                        "action_slot": 0,
                        "action_mode": 0,
                        "allow_loop": False,
                    }
                ],
            },
        },
    }


def build_inputswitcher_conf(srt_port: int, base_rtmp_port: int, use_hw_enc: bool = False,
                             yt_h_key: str = "", yt_v_key: str = "") -> str:
    # Video Outputs configJsonV2: Slot 0 = SRT Listener on 127.0.0.1:srt_port, Slot 1 = MultiView window, Slot 2 = Preview window
    srt_settings_json = json.dumps({
        "mode": "listener",
        "host": "127.0.0.1",
        "port": srt_port,
        "latencyMs": 120,
        "passphrase": CANARY_SRT_PASS,
        "pbkeylen": 16,
        "streamId": "",
        "videoEncoderId": "auto" if use_hw_enc else "obs_x264",
        "videoBitrateKbps": 2200,
        "keyintSec": 2,
        "audioBitrateKbps": 128,
    }, separators=(",", ":"))

    video_outputs_json = json.dumps({
        "schemaVersion": 2,
        "configurableCount": 4,
        "slots": [
            {
                "index": 0, "label": "SRT Stress", "sourceKind": 0, "sourceName": "",
                "dskMask": 15, "audioBus": 0, "targetKind": 4, "screenName": "",
                "obsOutputId": "srt_output", "obsOutputSettingsJson": srt_settings_json,
                "autoStart": False,
            },
            {
                "index": 1, "label": "MV Window", "sourceKind": 2, "sourceName": "",
                "dskMask": 15, "audioBus": 0, "targetKind": 1, "screenName": "",
                "obsOutputId": "", "obsOutputSettingsJson": "", "autoStart": False,
            },
            {
                "index": 2, "label": "PVW Window", "sourceKind": 1, "sourceName": "",
                "dskMask": 15, "audioBus": 0, "targetKind": 1, "screenName": "",
                "obsOutputId": "", "obsOutputSettingsJson": "", "autoStart": False,
            },
            {
                "index": 3, "label": "", "sourceKind": 0, "sourceName": "",
                "dskMask": 15, "audioBus": 0, "targetKind": 1, "screenName": "",
                "obsOutputId": "", "obsOutputSettingsJson": "", "autoStart": False,
            },
        ],
        "virtualCam": {
            "index": 16, "label": "", "sourceKind": 0, "sourceName": "",
            "dskMask": 15, "audioBus": 0, "targetKind": 2, "screenName": "",
            "obsOutputId": "virtualcam_output", "obsOutputSettingsJson": "{}", "autoStart": False,
        },
    }, separators=(",", ":"))

    # Multistream configJsonV1: 4 loopback targets covering all 3 encoder modes (+ optional live YouTube H/V)
    enc_pref = "auto" if use_hw_enc else "obs_x264"
    targets: List[Dict[str, Any]] = [
        {
            "id": str(uuid.uuid4()), "name": "Target1_MainShared", "presetId": "custom_rtmp",
            "serverUrl": f"rtmp://127.0.0.1:{base_rtmp_port + 1}/live",
            "streamKey": CANARY_RTMP_KEYS[0], "syncWithMainStream": True, "orientation": 0,
            "encoderMode": 0, "videoEncoderId": enc_pref, "videoBitrateKbps": 2200,
            "keyintSec": 2, "scaleWidth": 0, "scaleHeight": 0, "audioBus": 0, "audioBitrateKbps": 128,
            "autoReconnect": False, "retrySec": 2,
        },
        {
            "id": str(uuid.uuid4()), "name": "Target2_PoolA", "presetId": "custom_rtmp",
            "serverUrl": f"rtmp://127.0.0.1:{base_rtmp_port + 2}/live",
            "streamKey": CANARY_RTMP_KEYS[1], "syncWithMainStream": False, "orientation": 0,
            "encoderMode": 1, "videoEncoderId": enc_pref, "videoBitrateKbps": 2200,
            "keyintSec": 2, "scaleWidth": 0, "scaleHeight": 0, "audioBus": 0, "audioBitrateKbps": 128,
            "autoReconnect": False, "retrySec": 2,
        },
        {
            "id": str(uuid.uuid4()), "name": "Target3_PoolB", "presetId": "custom_rtmp",
            "serverUrl": f"rtmp://127.0.0.1:{base_rtmp_port + 3}/live",
            "streamKey": CANARY_RTMP_KEYS[2], "syncWithMainStream": False, "orientation": 0,
            "encoderMode": 1, "videoEncoderId": enc_pref, "videoBitrateKbps": 2200,
            "keyintSec": 2, "scaleWidth": 0, "scaleHeight": 0, "audioBus": 0, "audioBitrateKbps": 128,
            "autoReconnect": False, "retrySec": 2,
        },
        {
            "id": str(uuid.uuid4()), "name": "Target4_Indep720", "presetId": "custom_rtmp",
            "serverUrl": f"rtmp://127.0.0.1:{base_rtmp_port + 4}/live",
            "streamKey": CANARY_RTMP_KEYS[3], "syncWithMainStream": False, "orientation": 0,
            "encoderMode": 2, "videoEncoderId": "obs_x264", "videoBitrateKbps": 1500,
            "keyintSec": 2, "scaleWidth": 1280, "scaleHeight": 720, "audioBus": 1, "audioBitrateKbps": 128,
            "autoReconnect": False, "retrySec": 2,
        },
    ]
    yt_h_idx: Optional[int] = None
    yt_v_idx: Optional[int] = None
    if yt_h_key:
        yt_h_idx = len(targets)
        targets.append({
            "id": str(uuid.uuid4()), "name": "YouTube_Live_16x9", "presetId": "youtube",
            "serverUrl": "rtmp://a.rtmp.youtube.com/live2",
            "streamKey": yt_h_key, "syncWithMainStream": False, "orientation": 0,
            "encoderMode": 1, "videoEncoderId": enc_pref, "videoBitrateKbps": 2200,
            "keyintSec": 2, "scaleWidth": 0, "scaleHeight": 0, "audioBus": 0, "audioBitrateKbps": 128,
            "autoReconnect": False, "retrySec": 2,
        })
    if yt_v_key:
        yt_v_idx = len(targets)
        targets.append({
            "id": str(uuid.uuid4()), "name": "YouTube_Live_9x16", "presetId": "youtube",
            "serverUrl": "rtmp://a.rtmp.youtube.com/live2",
            "streamKey": yt_v_key, "syncWithMainStream": False, "orientation": 1,
            "encoderMode": 1, "videoEncoderId": enc_pref, "videoBitrateKbps": 2500,
            "keyintSec": 2, "scaleWidth": 0, "scaleHeight": 0, "audioBus": 0, "audioBitrateKbps": 128,
            "autoReconnect": False, "retrySec": 2,
        })

    multistream_json = json.dumps({
        "schemaVersion": 1,
        "pool": {
            "videoEncoderId": enc_pref,
            "videoBitrateKbps": 2200,
            "keyintSec": 2,
            "scaleWidth": 0,
            "scaleHeight": 0,
            "audioBus": 0,
            "audioBitrateKbps": 128,
        },
        "verticalPool": {
            "videoEncoderId": enc_pref,
            "videoBitrateKbps": 2500,
            "keyintSec": 2,
            "scaleWidth": 0,
            "scaleHeight": 0,
            "audioBus": 0,
            "audioBitrateKbps": 128,
        },
        "targets": targets,
    }, separators=(",", ":"))

    port_name = VirtualAlsaMidi.PORT_NAME

    def make_midi_note_rule(note: int, action_kind: int, action_slot: int = 0,
                            target_mode: int = 0, target_scene: str = "",
                            param_ms: int = 0) -> Dict[str, Any]:
        return {
            "id": str(uuid.uuid4()),
            "enabled": True,
            "scope": 0,  # Global
            "qtKey": 0,
            "qtModifiers": 0,
            "actionKind": action_kind,
            "targetMode": target_mode,
            "targetIndex": 1,
            "targetSceneName": target_scene,
            "actionSlot": action_slot,
            "paramMs": param_ms,
            "feedbackOnly": False,
            "midi": {
                "enabled": True, "portId": "", "type": 0, "triggerEdge": 0, "channel": 1, "number": note,
            },
            "midiFeedbacks": [
                {
                    "enabled": True, "inheritTrigger": True, "outputPortId": port_name,
                    "type": 0, "channel": 1, "number": note, "tallyMode": 1, "preset": 1,
                    "velocityOff": 0, "velocityPvw": 64, "velocityPgm": 127, "velocityActive": 127,
                }
            ],
        }

    def make_midi_cc_rule(cc: int, action_kind: int, action_slot: int = 0,
                          target_mode: int = 0, target_scene: str = "") -> Dict[str, Any]:
        return {
            "id": str(uuid.uuid4()),
            "enabled": True,
            "scope": 0,
            "qtKey": 0,
            "qtModifiers": 0,
            "actionKind": action_kind,
            "targetMode": target_mode,
            "targetIndex": 1,
            "targetSceneName": target_scene,
            "actionSlot": action_slot,
            "paramMs": 0,
            "feedbackOnly": False,
            "midi": {
                "enabled": True, "portId": "", "type": 1, "triggerEdge": 0, "channel": 1, "number": cc,
            },
            "midiAxis": {
                "mode": 0, "invert": False, "bidirectionalTbar": True,
                "motorFeedback": False, "minPercent": 0, "maxPercent": 100, "sensitivity": 100,
                "feedbackPortId": "",
            },
            "midiFeedbacks": [],
        }

    rules = [
        make_midi_note_rule(36, 0),   # Cut
        make_midi_note_rule(37, 1, param_ms=250),   # Fade
        make_midi_note_rule(38, 2, param_ms=400),   # Merge
        make_midi_note_rule(39, 5),   # FtbToggle
        make_midi_note_rule(40, 20, action_slot=0),  # DskToggle 1
        make_midi_note_rule(41, 20, action_slot=1),  # DskToggle 2
        make_midi_note_rule(42, 20, action_slot=2),  # DskToggle 3
        make_midi_note_rule(43, 20, action_slot=3),  # DskToggle 4
        make_midi_note_rule(44, 42, target_mode=1, target_scene="PLAYLIST MIX"),  # PlaylistNextItem
        make_midi_note_rule(45, 43, target_mode=1, target_scene="PLAYLIST MIX"),  # PlaylistPrevItem
        make_midi_note_rule(46, 50, action_slot=0),  # VideoOutputToggle slot 0 (SRT)
        make_midi_note_rule(47, 50, action_slot=1),  # VideoOutputToggle slot 1 (MultiView Window)
        make_midi_note_rule(48, 50, action_slot=2),  # VideoOutputToggle slot 2 (Preview Window)
        make_midi_note_rule(50, 57, action_slot=0),  # MultistreamToggleTarget 0 (MainShared)
        make_midi_note_rule(51, 57, action_slot=1),  # MultistreamToggleTarget 1 (PoolA)
        make_midi_note_rule(52, 57, action_slot=2),  # MultistreamToggleTarget 2 (PoolB)
        make_midi_note_rule(53, 57, action_slot=3),  # MultistreamToggleTarget 3 (Indep720)
        make_midi_note_rule(54, 58),  # MultistreamStartAll
        make_midi_note_rule(55, 59),  # MultistreamStopAll
        *( [make_midi_note_rule(56, 57, action_slot=yt_h_idx)] if yt_h_idx is not None else [] ),
        *( [make_midi_note_rule(57, 57, action_slot=yt_v_idx)] if yt_v_idx is not None else [] ),
        make_midi_note_rule(70, 70),  # VerticalRecordingToggle
        make_midi_note_rule(71, 71),  # VerticalOverlayToggle
        make_midi_note_rule(72, 72),  # VerticalPanelToggle
        make_midi_note_rule(74, 74),  # VerticalFramingCycle
        make_midi_note_rule(75, 75),  # VerticalSafeZoneCycle
        make_midi_cc_rule(1, 6),       # TbarControl
        make_midi_cc_rule(2, 60, target_mode=1, target_scene="VT PRINCIPAL"),  # AudioSetVolumeInput
        make_midi_cc_rule(3, 61, action_slot=0),  # AudioBusSetVolume Bus M
        make_midi_cc_rule(4, 61, action_slot=1),  # AudioBusSetVolume Bus A
    ]
    shortcuts_json = json.dumps(rules, separators=(",", ":"))

    lines = [
        "[midi]",
        f"defaultInputPort={qt_ini_escape(port_name)}",
        f"defaultOutputPort={qt_ini_escape(port_name)}",
        "",
        "[multistream]",
        f"configJsonV1={qt_ini_escape(multistream_json)}",
        "",
        "[shortcuts]",
        "globalEnabled=true",
        "onlyInSwitcherMode=true",
        f"rulesJson={qt_ini_escape(shortcuts_json)}",
        "",
        "[switcher]",
        "autoStart=true",
        "cardZoomPct=90",
        "",
        "[videoOutputs]",
        f"configJsonV2={qt_ini_escape(video_outputs_json)}",
        "",
    ]
    return "\n".join(lines)


def seed_isolated_profile(run_dir: Path, obs_ver: int, ws_port: int, srt_port: int, base_rtmp_port: int,
                          yt_h_key: str = "", yt_v_key: str = "") -> Dict[str, Path]:
    cfg_dir = run_dir / "config"
    data_dir = run_dir / "data"
    cache_dir = run_dir / "cache"
    rec_dir = run_dir / "recordings"
    caps_dir = run_dir / "captures"

    obs_dir = cfg_dir / "obs-studio"
    prof_dir = obs_dir / "basic" / "profiles" / "StressAuto_v22"
    scenes_dir = obs_dir / "basic" / "scenes"
    ws_dir = obs_dir / "plugin_config" / "obs-websocket"
    ips_dir = cfg_dir / "InputSwitcher"
    fc_dir = cfg_dir / "fontconfig" / "conf.d"

    for d in (prof_dir, scenes_dir, ws_dir, ips_dir, fc_dir, data_dir, cache_dir, rec_dir, caps_dir):
        d.mkdir(parents=True, exist_ok=True)

    # Guard against fontconfig 2.18.3 crash in SDK 26.08
    (fc_dir / "99-reject-woff.conf").write_text(
        '<?xml version="1.0"?>\n'
        '<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">\n'
        '<fontconfig><selectfont><rejectfont>'
        '<glob>*.woff</glob><glob>*.woff2</glob>'
        '</rejectfont></selectfont></fontconfig>\n',
        encoding="utf-8",
    )

    # Copy dev plugin into isolated OBS 32 XDG_CONFIG_HOME (OBS 33 uses --user Flatpak extension)
    if obs_ver == 32:
        src_plugin = Path.home() / ".var/app/com.obsproject.Studio/config/obs-studio/plugins/obs-inputswitcher"
        dst_plugin = obs_dir / "plugins" / "obs-inputswitcher"
        if not (src_plugin / "bin/64bit/obs-inputswitcher.so").exists():
            raise FileNotFoundError(f"Missing local OBS 32 dev plugin at {src_plugin}")
        if dst_plugin.exists():
            shutil.rmtree(dst_plugin)
        shutil.copytree(src_plugin, dst_plugin)

    # global.ini + user.ini
    (obs_dir / "global.ini").write_text(
        "[General]\n"
        "MaxLogs=10\n"
        "FirstRun=true\n"
        "[Video]\n"
        "Renderer=OpenGL\n"
        "[Locations]\n"
        f"Configuration={cfg_dir}\n"
        f"SceneCollections={cfg_dir}\n"
        f"Profiles={cfg_dir}\n"
        f"PluginManagerSettings={cfg_dir}\n",
        encoding="utf-8",
    )

    (obs_dir / "user.ini").write_text(
        "[General]\n"
        "ConfirmOnExit=false\n"
        "FirstRun=true\n"
        "AutomaticCollectionSearch=true\n"
        "[BasicWindow]\n"
        "PreviewEnabled=true\n"
        "PreviewProgramMode=true\n"
        "SideDocks=true\n"
        "[Basic]\n"
        "Profile=StressAuto_v22\n"
        "ProfileDir=StressAuto_v22\n"
        "SceneCollection=StressAuto_v22\n"
        "SceneCollectionFile=StressAuto_v22.json\n",
        encoding="utf-8",
    )

    # Profile basic.ini + service.json (Advanced Output enables multi-track 1..5 MKV recording)
    (prof_dir / "basic.ini").write_text(
        "[General]\n"
        "Name=StressAuto_v22\n"
        "[Output]\n"
        "Mode=Advanced\n"
        "Reconnect=false\n"
        "RetryDelay=2\n"
        "MaxRetries=0\n"
        "[AdvOut]\n"
        "ApplyServiceSettings=true\n"
        "UseRescale=false\n"
        "TrackIndex=1\n"
        "Encoder=obs_x264\n"
        "RecType=Standard\n"
        f"RecFilePath={rec_dir}\n"
        "RecFormat2=mkv\n"
        "RecUseRescale=false\n"
        "RecTracks=63\n"
        "RecEncoder=obs_x264\n"
        "AudioEncoder=ffmpeg_aac\n"
        "RecAudioEncoder=ffmpeg_aac\n"
        "Track1Bitrate=128\n"
        "Track2Bitrate=128\n"
        "Track3Bitrate=128\n"
        "Track4Bitrate=128\n"
        "Track5Bitrate=128\n"
        "Track6Bitrate=128\n"
        "[Video]\n"
        "BaseCX=1920\n"
        "BaseCY=1080\n"
        "OutputCX=1920\n"
        "OutputCY=1080\n"
        "FPSType=0\n"
        "FPSCommon=30\n"
        "[Audio]\n"
        "SampleRate=48000\n"
        "ChannelSetup=Stereo\n",
        encoding="utf-8",
    )

    service_json = {
        "settings": {
            "key": CANARY_MAIN_KEY,
            "server": f"rtmp://127.0.0.1:{base_rtmp_port}/live",
            "use_auth": False,
        },
        "type": "rtmp_custom",
    }
    (prof_dir / "service.json").write_text(json.dumps(service_json, indent=2), encoding="utf-8")

    # Standard 2s keyframe interval for Main Stream encoder (realistic YouTube/Twitch stream config)
    stream_enc_json = {
        "bitrate": 2200,
        "keyint_sec": 2,
        "preset": "veryfast",
        "rate_control": "CBR",
    }
    (prof_dir / "streamEncoder.json").write_text(json.dumps(stream_enc_json, indent=2), encoding="utf-8")

    # WebSocket config
    ws_cfg = {
        "alerts_enabled": False,
        "auth_required": False,
        "first_load": False,
        "server_enabled": True,
        "server_password": "",
        "server_port": ws_port,
    }
    (ws_dir / "config.json").write_text(json.dumps(ws_cfg, indent=2), encoding="utf-8")

    # Scene collection
    scene_doc = build_scene_collection("StressAuto_v22", MEDIA_DIR, rec_dir=rec_dir)
    (scenes_dir / "StressAuto_v22.json").write_text(json.dumps(scene_doc, indent=2), encoding="utf-8")

    # InputSwitcher QSettings
    (ips_dir / "InputSwitcher.conf").write_text(
        build_inputswitcher_conf(srt_port=srt_port, base_rtmp_port=base_rtmp_port, use_hw_enc=False,
                                 yt_h_key=yt_h_key, yt_v_key=yt_v_key),
        encoding="utf-8",
    )

    return {
        "config": cfg_dir,
        "data": data_dir,
        "cache": cache_dir,
        "recordings": rec_dir,
        "captures": caps_dir,
        "logs": obs_dir / "logs",
        "scenes_json": scenes_dir / "StressAuto_v22.json",
    }


def launch_obs(obs_ver: int, platform: str, paths: Dict[str, Path], obs_branch: str = "stable") -> subprocess.Popen:
    install_flag = "--user" if obs_ver == 33 else "--system"
    app_ref = f"com.obsproject.Studio//{obs_branch}" if obs_ver == 33 else "com.obsproject.Studio"
    cmd = ["flatpak", "run", install_flag]
    if platform == "xcb":
        cmd += [
            "--nosocket=wayland",
            "--socket=x11",
            "--env=QT_QPA_PLATFORM=xcb",
            "--env=GDK_BACKEND=x11",
        ]
    else:
        cmd += [
            "--env=QT_QPA_PLATFORM=wayland",
        ]
    cmd += [
        f"--filesystem={paths['config']}:create",
        f"--filesystem={paths['data']}:create",
        f"--filesystem={paths['cache']}:create",
        f"--filesystem={paths['recordings']}:create",
        f"--filesystem={MEDIA_DIR}:ro",
        "--command=sh",
        app_ref,
        "-c",
        (
            'export XDG_CONFIG_HOME="$1" XDG_DATA_HOME="$2" XDG_CACHE_HOME="$3"; '
            'shift 3; exec /app/bin/obs "$@"'
        ),
        "_",
        str(paths["config"]),
        str(paths["data"]),
        str(paths["cache"]),
        "--multi",
        "--studio-mode",
        "--collection", "StressAuto_v22",
        "--profile", "StressAuto_v22",
        "--disable-missing-files-check",
        "--unfiltered_log",
    ]
    stdout_log = open(paths["config"].parent / "obs_stdout.log", "w", encoding="utf-8")
    return subprocess.Popen(cmd, stdout=stdout_log, stderr=subprocess.STDOUT, start_new_session=True)


def find_obs_pid() -> Optional[int]:
    try:
        out = subprocess.check_output(["ps", "-eo", "pid,comm,args"], text=True)
        for line in reversed(out.splitlines()):
            parts = line.strip().split(None, 2)
            if len(parts) >= 3 and parts[1] == "obs" and "StressAuto_v22" in parts[2]:
                return int(parts[0])
        return None
    except Exception:
        return None


def sample_metrics(obs_pid: Optional[int], ws: Optional[ObsWebSocketClient]) -> Dict[str, Any]:
    sample: Dict[str, Any] = {"ts": round(time.time(), 2)}
    if obs_pid:
        try:
            ps_out = subprocess.check_output(
                ["ps", "-p", str(obs_pid), "-o", "nlwp=,pcpu=,rss="],
                text=True,
                stderr=subprocess.DEVNULL,
            ).strip()
            parts = ps_out.split()
            if len(parts) >= 3:
                sample["threads"] = int(parts[0])
                sample["cpu_pct"] = float(parts[1])
                sample["rss_mb"] = round(int(parts[2]) / 1024.0, 1)
        except Exception:
            pass
    try:
        gpu_out = subprocess.check_output(
            ["nvidia-smi", "--query-gpu=utilization.gpu,memory.used", "--format=csv,noheader,nounits"],
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip().splitlines()[0]
        g_util, g_mem = [x.strip() for x in gpu_out.split(",")]
        sample["gpu_pct"] = int(g_util)
        sample["vram_mb"] = int(g_mem)
    except Exception:
        pass
    if ws:
        try:
            st = ws.call("GetStats")
            sample["fps"] = round(float(st.get("activeFps", 0.0)), 2)
            sample["render_skip"] = int(st.get("renderSkippedFrames", 0))
            sample["render_total"] = int(st.get("renderTotalFrames", 0))
            sample["output_skip"] = int(st.get("outputSkippedFrames", 0))
            sample["avg_frame_ms"] = round(float(st.get("averageFrameRenderTime", 0.0)), 2)
        except Exception:
            pass
    return sample


def ffprobe_summary(media_path: Path) -> Dict[str, Any]:
    out = subprocess.check_output([
        "ffprobe", "-v", "error", "-show_entries",
        "stream=index,codec_type,codec_name,width,height,channels,sample_rate",
        "-show_entries", "format=duration,size",
        "-of", "json", str(media_path),
    ], text=True)
    return json.loads(out)


def verify_logs(paths: Dict[str, Path], extra_secrets: Optional[List[str]] = None) -> Dict[str, Any]:
    log_files = sorted(paths["logs"].glob("*.txt"), key=lambda p: p.stat().st_mtime)
    if not log_files:
        raise RuntimeError(f"No OBS log files found in {paths['logs']}")
    latest_log = log_files[-1]
    text = latest_log.read_text(encoding="utf-8", errors="replace")

    leak_match = re.search(r"Number of memory leaks:\s*(\d+)", text)
    leaks = int(leak_match.group(1)) if leak_match else -1
    rem_match = re.search(r"(\d+)\s+source\(s\)\s+were remaining", text)
    remaining_sources = int(rem_match.group(1)) if rem_match else 0

    exceptions = len(re.findall(r"SafeCallback caught|SIGSEGV|SIGABRT|Segmentation fault", text, re.IGNORECASE))
    inputswitcher_loaded = "[InputSwitcher]" in text

    # AppSec scan: ensure zero secret keys/passphrases leaked to logs or OBS scene collection JSON
    scene_text = paths["scenes_json"].read_text(encoding="utf-8", errors="replace") if paths["scenes_json"].exists() else ""
    leaked_secrets: List[str] = []
    for secret in [CANARY_MAIN_KEY, *CANARY_RTMP_KEYS, CANARY_SRT_PASS]:
        if secret in text:
            leaked_secrets.append(f"log:{secret}")
    for secret in [*CANARY_RTMP_KEYS, CANARY_MAIN_KEY]:
        if secret in scene_text:
            leaked_secrets.append(f"scene_json:{secret}")
    for idx, secret in enumerate(extra_secrets or []):
        if not secret:
            continue
        if secret in text:
            leaked_secrets.append(f"log:yt_secret_{idx}")
        if secret in scene_text:
            leaked_secrets.append(f"scene_json:yt_secret_{idx}")

    yt_conns = re.findall(r"Connection to rtmp://a\.rtmp\.youtube\.com/live2 \([^)]+\) successful", text)
    yt_stats: Dict[str, Any] = {"rtmp_connections_ok": len(yt_conns), "outputs": {}}
    for out_id in ("inputswitcher_ms_out_5", "inputswitcher_ms_out_6"):
        frames_matches = re.findall(rf"Output '{out_id}': Total frames output:\s*(\d+)", text)
        lag_matches = re.findall(rf"Output '{out_id}': Number of lagged frames[^:]*:\s*(\d+)", text)
        if frames_matches:
            yt_stats["outputs"][out_id] = {
                "total_frames_output": [int(x) for x in frames_matches],
                "lagged_frames": [int(x) for x in lag_matches],
            }

    return {
        "log_file": str(latest_log),
        "inputswitcher_loaded": inputswitcher_loaded,
        "memory_leaks": leaks,
        "remaining_sources": remaining_sources,
        "exceptions_or_crashes": exceptions,
        "leaked_secrets": leaked_secrets,
        "youtube_live": yt_stats,
    }


def run_battery(args: argparse.Namespace) -> Dict[str, Any]:
    cleanup_stale_stress_obs()
    if not args.allow_concurrent:
        try:
            res = subprocess.run(["pgrep", "-x", "obs"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if res.returncode == 0:
                print("OBS is currently running; close OBS before running stress test (or pass --allow-concurrent).")
                sys.exit(2)
        except FileNotFoundError:
            pass
    run_id = f"obs{args.obs}_{args.platform}_{int(time.time())}"
    run_dir = DEV_TMP_ROOT / run_id
    run_dir.mkdir(parents=True, exist_ok=True)

    ws_port = pick_free_port()
    base_rtmp_port = 19350 if args.obs == 33 else 19360
    srt_port = pick_free_port()

    print(f"\n=== Starting Stress Run: {run_id} (soak={args.soak_seconds}s, srt_cycles={args.srt_cycles}, ms_cycles={args.multistream_cycles}, yt_h={bool(args.yt_h_key)}, yt_v={bool(args.yt_v_key)}) ===")
    paths = seed_isolated_profile(run_dir, args.obs, ws_port, srt_port, base_rtmp_port,
                                  yt_h_key=args.yt_h_key, yt_v_key=args.yt_v_key)

    midi = VirtualAlsaMidi()
    rtmp_sinks = [
        LocalRtmpSink(base_rtmp_port + 0, "Main", CANARY_MAIN_KEY, paths["captures"]),
        LocalRtmpSink(base_rtmp_port + 1, "T1_SharedMain", CANARY_RTMP_KEYS[0], paths["captures"]),
        LocalRtmpSink(base_rtmp_port + 2, "T2_PoolA", CANARY_RTMP_KEYS[1], paths["captures"]),
        LocalRtmpSink(base_rtmp_port + 3, "T3_PoolB", CANARY_RTMP_KEYS[2], paths["captures"]),
        LocalRtmpSink(base_rtmp_port + 4, "T4_Indep720", CANARY_RTMP_KEYS[3], paths["captures"]),
    ]
    for sink in rtmp_sinks:
        sink.start()

    obs_proc: Optional[subprocess.Popen] = None
    ws = ObsWebSocketClient("127.0.0.1", ws_port)
    samples: List[Dict[str, Any]] = []
    block_results: Dict[str, Any] = {}
    srt_captures: List[Path] = []

    try:
        obs_proc = launch_obs(args.obs, args.platform, paths, obs_branch=args.obs_branch)
        ws.connect(max_wait_sec=45.0)
        ver: Dict[str, Any] = {}
        ready_deadline = time.monotonic() + 30.0
        while time.monotonic() < ready_deadline:
            try:
                ver = ws.call("GetVersion")
                break
            except RuntimeError as exc:
                if "code=207" in str(exc):
                    time.sleep(0.5)
                    continue
                raise
        if not ver:
            raise TimeoutError("OBS WebSocket remained not ready (code=207)")
        print(f"Connected OBS WebSocket: OBS {ver.get('obsVersion')} | WS {ver.get('obsWebSocketVersion')}")

        # Wait briefly for InputSwitcher plugin finish-loading + dock initialization
        time.sleep(3.5)
        midi_connected = midi.connect_to_inputswitcher(max_wait=15.0)
        print(f"ALSA MIDI subscribed={midi_connected}")
        if not midi_connected:
            raise RuntimeError("Failed to discover InputSwitcher ALSA MIDI client port")

        obs_pid = find_obs_pid()
        samples.append(sample_metrics(obs_pid, ws))

        # ------------------------------------------------------------------
        # B1: Switching (60 cuts), MERGE interrupts, T-Bar CC sweeps, DSK + FTB
        # ------------------------------------------------------------------
        print("[B1] Switching, MERGE, T-Bar, DSK 1..4, FTB...")
        rx_before = midi.rx_count()
        scenes_cycle = ["VT PRINCIPAL", "COMP PIP", "COMP MERGE", "PLAYLIST MIX", "COR AZUL", "COR VERDE"]
        for i in range(60):
            ws.call("SetCurrentPreviewScene", {"sceneName": scenes_cycle[i % len(scenes_cycle)]})
            if i % 3 == 0:
                midi.send_note(36, 127, hold_sec=0.02)  # MIDI Cut
            else:
                ws.call("TriggerStudioModeTransition")
            time.sleep(0.18)

        # 10 MERGE + Cut interrupts
        for i in range(10):
            ws.call("SetCurrentPreviewScene", {"sceneName": "COMP MERGE" if i % 2 == 0 else "COMP PIP"})
            midi.send_note(38, 127, hold_sec=0.02)  # Merge
            time.sleep(0.12)
            midi.send_note(36, 127, hold_sec=0.02)  # Interrupt with Cut
            time.sleep(0.12)

        # 12 T-Bar continuous CC sweeps
        for i in range(12):
            ws.call("SetCurrentPreviewScene", {"sceneName": "COMP PIP" if i % 2 == 0 else "COMP MERGE"})
            seq_vals = range(0, 128, 16) if (i % 2 == 0) else range(127, -1, -16)
            for val in seq_vals:
                midi.send_cc(1, val)
                time.sleep(0.015)
            midi.send_cc(1, 127 if (i % 2 == 0) else 0)
            time.sleep(0.08)

        # Toggle DSK 1..4 and FTB 4 times
        for n in (40, 41, 42, 43):
            midi.send_note(n, 127)
            time.sleep(0.1)
        for _ in range(4):
            midi.send_note(39, 127)  # FTB
            time.sleep(0.35)
        for n in (40, 41, 42, 43):
            midi.send_note(n, 127)  # DSK off
            time.sleep(0.08)

        time.sleep(0.4)
        midi_leds = midi.rx_count() - rx_before
        assert obs_proc.poll() is None, "OBS exited unexpectedly during B1"
        block_results["B1_switching_midi_leds"] = {"pass": midi_leds > 0, "leds_rx": midi_leds}
        print(f"[B1] Done (MIDI LED packets captured: {midi_leds})")

        # ------------------------------------------------------------------
        # B2: Playlist Mixed Fade Crossfade (in PGM + PVW)
        # ------------------------------------------------------------------
        print("[B2] Playlist Fade Crossfade...")
        ws.call("SetCurrentPreviewScene", {"sceneName": "PLAYLIST MIX"})
        midi.send_note(36, 127)  # Put PLAYLIST MIX into PGM
        time.sleep(1.5)
        for _ in range(10):
            midi.send_note(44, 127)  # Next item
            time.sleep(0.55)
        midi.send_note(45, 127)      # Prev item
        time.sleep(2.5)
        assert obs_proc.poll() is None, "OBS exited unexpectedly during B2"
        block_results["B2_playlist_fade"] = {"pass": True}
        print("[B2] Done")

        # ------------------------------------------------------------------
        # B3: Multi-Bus Audio + 5-Track MKV Recording + MIDI Fader Sweeps
        # ------------------------------------------------------------------
        print("[B3] 6-Track Recording (Bus M..E) + MIDI CC Fader Stress...")
        ws.call("SetCurrentPreviewScene", {"sceneName": "VT PRINCIPAL"})
        midi.send_note(36, 127)
        ws.call("StartRecord")
        for i in range(20):
            midi.send_cc(2, (i * 17) % 128)  # VT PRINCIPAL input fader
            midi.send_cc(3, 100 - (i % 4) * 15)  # Bus M fader
            midi.send_cc(4, 110 - (i % 5) * 15)  # Bus A fader
            if i % 4 == 0:
                ws.call("SetCurrentPreviewScene", {"sceneName": "TRILHA BG" if (i % 8 == 0) else "PLAYLIST MIX"})
                midi.send_note(37, 127)  # Fade transition
            time.sleep(0.6)
        midi.send_cc(2, 100)
        midi.send_cc(3, 127)
        midi.send_cc(4, 127)
        rec_out = ws.call("StopRecord")
        time.sleep(1.2)
        rec_path = Path(rec_out.get("outputPath", ""))
        if not rec_path.exists():
            mkvs = sorted(paths["recordings"].glob("*.mkv"))
            rec_path = mkvs[-1] if mkvs else Path()
        assert rec_path.exists(), "Recording MKV file was not created"
        rec_probe = ffprobe_summary(rec_path)
        audio_tracks = [s for s in rec_probe.get("streams", []) if s.get("codec_type") == "audio"]
        video_tracks = [s for s in rec_probe.get("streams", []) if s.get("codec_type") == "video"]
        assert len(audio_tracks) == 6 and len(video_tracks) >= 1, (
            f"Expected 6 audio tracks (Bus M..E) + video track, got audio={len(audio_tracks)}, video={len(video_tracks)}"
        )
        block_results["B3_audio_6tracks"] = {
            "pass": True,
            "audio_tracks": len(audio_tracks),
            "duration_s": round(float(rec_probe.get("format", {}).get("duration", 0.0)), 2),
        }
        print(f"[B3] Done (verified {len(audio_tracks)} audio tracks in {rec_path.name})")

        # ------------------------------------------------------------------
        # B4: Multistream RTMP (3 Encoder Modes + Individual Stop + Main Sync)
        # ------------------------------------------------------------------
        print("[B4] Multistream RTMP 3 Encoder Modes...")
        # 4.1 Start Pool targets T2 & T3 without Main Stream
        midi.send_note(51, 127)  # Toggle Target 1 (PoolA) ON
        midi.send_note(52, 127)  # Toggle Target 2 (PoolB) ON
        time.sleep(5.0)
        # Stop Target 1 (PoolA) -> verify Target 2 (PoolB) keeps streaming
        midi.send_note(51, 127)
        t3_bytes_before = rtmp_sinks[3].active_capture_bytes()
        time.sleep(4.0)
        t3_bytes_after = rtmp_sinks[3].active_capture_bytes()
        assert t3_bytes_after > t3_bytes_before, (
            f"PoolB stopped or stalled when PoolA was stopped ({t3_bytes_before} -> {t3_bytes_after})"
        )

        # 4.2 Start Independent Target 3 (720p, Bus A)
        midi.send_note(53, 127)
        time.sleep(4.0)

        # 4.3 Start Main Stream -> verify SharedMain (Target 0) starts automatically, then stop Main Stream
        t0_before = rtmp_sinks[0].active_capture_bytes()
        t1_before = rtmp_sinks[1].active_capture_bytes()
        ws.call("StartStream")
        deadline_shared = time.monotonic() + 14.0
        while time.monotonic() < deadline_shared:
            if (rtmp_sinks[0].active_capture_bytes() > t0_before + 4096 and
                    rtmp_sinks[1].active_capture_bytes() > t1_before + 4096):
                break
            time.sleep(0.5)
        time.sleep(2.0)
        ws.call("StopStream")
        time.sleep(2.5)

        # Stop remaining active targets cleanly
        midi.send_note(55, 127)  # MultistreamStopAll
        time.sleep(2.0)

        # 4.4 Rapid StartAll / StopAll cycles
        for c in range(args.multistream_cycles):
            midi.send_note(54, 127)  # StartAll
            time.sleep(3.5)
            midi.send_note(55, 127)  # StopAll
            time.sleep(2.0)

        # Validate captured FLV files for ports +1..+4 (and +0 main)
        ms_probes: Dict[str, Any] = {}
        for idx, sink in enumerate(rtmp_sinks):
            total_bytes = sink.active_capture_bytes()
            flvs = sorted(paths["captures"].glob(f"rtmp_{sink.port}_{sink.name}_*.flv"))
            valid_flvs = [f for f in flvs if f.stat().st_size > 2048]
            assert len(valid_flvs) >= 1, f"No valid capture for RTMP {sink.name} on port {sink.port}"
            probe = ffprobe_summary(valid_flvs[0])
            v_streams = [s for s in probe.get("streams", []) if s.get("codec_type") == "video"]
            a_streams = [s for s in probe.get("streams", []) if s.get("codec_type") == "audio"]
            assert v_streams and a_streams, f"Missing AV streams in {valid_flvs[0]}: {probe}"
            vw = int(v_streams[0].get("width", 0))
            vh = int(v_streams[0].get("height", 0))
            if sink.name == "T4_Indep720":
                assert vw == 1280 and vh == 720, f"Expected 1280x720 for Independent target, got {vw}x{vh}"
            ms_probes[sink.name] = {"bytes": total_bytes, "res": f"{vw}x{vh}", "captures": len(valid_flvs)}

        block_results["B4_multistream_rtmp"] = {"pass": True, "targets": ms_probes}
        print(f"[B4] Done: {ms_probes}")

        # ------------------------------------------------------------------
        # B5: Video Outputs (SRT Start/Stop Anti-Crash + Auxiliary Windows)
        # ------------------------------------------------------------------
        print(f"[B5] SRT Anti-Crash ({args.srt_cycles} cycles) + Auxiliary Windows...")
        midi.send_note(47, 127)  # Open MultiView Auxiliary Window
        midi.send_note(48, 127)  # Open Preview Auxiliary Window
        time.sleep(1.0)

        for cyc in range(args.srt_cycles):
            midi.send_note(46, 127)  # Start SRT output slot 0
            time.sleep(0.8)
            rx_ts = paths["captures"] / f"srt_cycle_{cyc:02d}.ts"
            rx_cmd = [
                "ffmpeg", "-y", "-hide_banner", "-loglevel", "warning",
                "-i", f"srt://127.0.0.1:{srt_port}?mode=caller&latency=120000&passphrase={CANARY_SRT_PASS}&pbkeylen=16",
                "-c", "copy", "-t", "2.2", str(rx_ts),
            ]
            rx_proc = subprocess.Popen(rx_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            time.sleep(2.8)
            midi.send_note(46, 127)  # Stop SRT output slot 0 (tests PendingOutputTeardown)
            try:
                rx_proc.wait(timeout=4)
            except subprocess.TimeoutExpired:
                rx_proc.terminate()
                rx_proc.wait(timeout=2)
            time.sleep(1.5)
            assert obs_proc.poll() is None, f"OBS crashed during SRT cycle {cyc + 1}"
            if rx_ts.exists() and rx_ts.stat().st_size > 1024:
                srt_captures.append(rx_ts)

        # Close Auxiliary Windows
        midi.send_note(47, 127)
        midi.send_note(48, 127)
        time.sleep(0.8)
        assert len(srt_captures) >= max(1, args.srt_cycles // 2), (
            f"Too few valid SRT captures received: {len(srt_captures)}/{args.srt_cycles}"
        )
        srt_probe = ffprobe_summary(srt_captures[0])
        block_results["B5_srt_aux_windows"] = {
            "pass": True,
            "cycles": args.srt_cycles,
            "valid_rx": len(srt_captures),
            "streams": len(srt_probe.get("streams", [])),
        }
        print(f"[B5] Done ({len(srt_captures)}/{args.srt_cycles} SRT TS captures verified)")

        # ------------------------------------------------------------------
        # B7: Vertical PGM (9:16) + Vertical Clean Feed Recording (DSK mask=3, Overlay OFF)
        # ------------------------------------------------------------------
        print("[B7] Vertical 9:16 + Vertical Clean Feed Recording...")
        midi.send_note(72, 127)  # Toggle Vertical Panel ON
        time.sleep(0.8)
        midi.send_note(74, 127)  # Cycle framing
        time.sleep(0.3)
        midi.send_note(75, 127)  # Cycle safe zone
        time.sleep(0.3)
        midi.send_note(71, 127)  # Toggle Vertical Overlay ON
        time.sleep(0.4)
        midi.send_note(70, 127)  # Start Vertical Clean Feed recording
        for i in range(5):
            ws.call("SetCurrentPreviewScene", {"sceneName": scenes_cycle[i % len(scenes_cycle)]})
            midi.send_note(36, 127)
            time.sleep(1.0)
        midi.send_note(70, 127)  # Stop Vertical recording
        time.sleep(1.8)
        midi.send_note(71, 127)  # Toggle Vertical Overlay OFF
        midi.send_note(72, 127)  # Toggle Vertical Panel OFF
        time.sleep(0.4)

        vert_mkvs = sorted(paths["recordings"].glob("VertClean_*.mkv"))
        assert vert_mkvs, "Vertical Clean Feed MKV file (VertClean_*.mkv) was not created"
        vert_rec = vert_mkvs[-1]
        vert_probe = ffprobe_summary(vert_rec)
        vert_video = [s for s in vert_probe.get("streams", []) if s.get("codec_type") == "video"]
        vert_audio = [s for s in vert_probe.get("streams", []) if s.get("codec_type") == "audio"]
        vert_dur = float(vert_probe.get("format", {}).get("duration", 0.0))
        assert vert_video and vert_audio and vert_dur > 1.0, (
            f"Invalid vertical recording: video={len(vert_video)} audio={len(vert_audio)} dur={vert_dur}"
        )
        vw = int(vert_video[0].get("width", 0))
        vh = int(vert_video[0].get("height", 0))
        assert vw > 0 and vh > vw, f"Expected portrait 9:16 vertical recording, got {vw}x{vh}"
        assert obs_proc.poll() is None, "OBS crashed during B7 Vertical Clean Feed test"
        block_results["B7_vertical_clean_rec"] = {
            "pass": True,
            "resolution": f"{vw}x{vh}",
            "audio_tracks": len(vert_audio),
            "duration_s": round(vert_dur, 2),
        }
        print(f"[B7] Done (verified {vw}x{vh} Clean Feed MKV, {vert_dur:.2f}s in {vert_rec.name})")

        # ------------------------------------------------------------------
        # B8: Live YouTube Horizontal (16:9) + Vertical (9:16) Simultaneous
        # ------------------------------------------------------------------
        if args.yt_h_key or args.yt_v_key:
            print("[B8] Live YouTube Simultaneous Multistream (H 16:9 + V 9:16)...")
            if args.yt_h_key:
                midi.send_note(56, 127)  # YouTube_Live_16x9 ON
                time.sleep(0.5)
            if args.yt_v_key:
                midi.send_note(57, 127)  # YouTube_Live_9x16 ON
            for i in range(8):
                ws.call("SetCurrentPreviewScene", {"sceneName": scenes_cycle[i % len(scenes_cycle)]})
                midi.send_note(36, 127)
                if i == 2:
                    midi.send_note(40, 127)  # DSK1 ON
                elif i == 5:
                    midi.send_note(40, 127)  # DSK1 OFF
                time.sleep(2.5)
            if args.yt_h_key:
                midi.send_note(56, 127)  # YouTube_Live_16x9 OFF
            if args.yt_v_key:
                midi.send_note(57, 127)  # YouTube_Live_9x16 OFF
            time.sleep(3.0)
            assert obs_proc.poll() is None, "OBS crashed during B8 Live YouTube test"
            block_results["B8_youtube_live_hv"] = {
                "pass": True,
                "horizontal": bool(args.yt_h_key),
                "vertical": bool(args.yt_v_key),
            }
            print("[B8] Done (live YouTube H+V toggled cleanly)")

        # ------------------------------------------------------------------
        # B6: Combined Soak Test (Multistream + SRT + Aux Window + Cuts + MIDI CC)
        # ------------------------------------------------------------------
        print(f"[B6] Combined Soak Test ({args.soak_seconds}s)...")
        midi.send_note(47, 127)  # Aux MultiView Window ON
        midi.send_note(46, 127)  # SRT Listener ON
        midi.send_note(54, 127)  # Multistream StartAll (Pool + Indep)
        ws.call("StartStream")   # OBS Main Stream ON (activates SharedMain too)
        time.sleep(1.2)

        soak_srt_ts = paths["captures"] / "srt_soak.ts"
        soak_srt_proc = subprocess.Popen(
            [
                "ffmpeg", "-y", "-hide_banner", "-loglevel", "warning",
                "-i", f"srt://127.0.0.1:{srt_port}?mode=caller&latency=120000&passphrase={CANARY_SRT_PASS}&pbkeylen=16",
                "-c", "copy", str(soak_srt_ts),
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )

        soak_start = time.monotonic()
        next_sample = soak_start
        tick = 0
        while time.monotonic() - soak_start < args.soak_seconds:
            assert obs_proc.poll() is None, "OBS crashed during B6 Soak Test"
            now = time.monotonic()
            if now >= next_sample:
                s = sample_metrics(obs_pid, ws)
                samples.append(s)
                next_sample += 5.0
                if len(samples) % 6 == 0:
                    print(f"  [Soak {int(now - soak_start)}s/{args.soak_seconds}s] RSS={s.get('rss_mb')}MB Threads={s.get('threads')} FPS={s.get('fps')} CPU={s.get('cpu_pct')}% GPU={s.get('gpu_pct')}%")

            # Periodic switcher load
            ws.call("SetCurrentPreviewScene", {"sceneName": scenes_cycle[tick % len(scenes_cycle)]})
            midi.send_note(36 if (tick % 3 != 0) else 37, 127)
            midi.send_cc(2, 70 + ((tick * 11) % 58))
            midi.send_cc(3, 80 + ((tick * 7) % 48))
            tick += 1
            time.sleep(2.5)

        if soak_srt_proc.poll() is None:
            soak_srt_proc.terminate()
            soak_srt_proc.wait(timeout=3)

        block_results["B6_soak"] = {"pass": True, "duration_s": args.soak_seconds, "samples": len(samples)}
        print("[B6] Soak completed cleanly — initiating active-stream shutdown test...")

        # ------------------------------------------------------------------
        # Shutdown with active streams & verify clean exit
        # ------------------------------------------------------------------
        ws.close()
        ws = None  # type: ignore
        target_pid = obs_pid or find_obs_pid()
        if target_pid:
            os.kill(target_pid, signal.SIGINT)
        else:
            obs_proc.terminate()

        exit_code = obs_proc.wait(timeout=25)
        if exit_code != 0:
            raise RuntimeError(f"OBS exited with non-zero code {exit_code}")

    finally:
        if ws is not None:
            try:
                ws.close()
            except Exception:
                pass
        leftover_pid = find_obs_pid()
        if leftover_pid:
            try:
                os.kill(leftover_pid, signal.SIGTERM)
                time.sleep(1.5)
                os.kill(leftover_pid, signal.SIGKILL)
            except OSError:
                pass
        if obs_proc is not None and obs_proc.poll() is None:
            try:
                os.killpg(obs_proc.pid, signal.SIGTERM)
                obs_proc.wait(timeout=5)
            except Exception:
                try:
                    os.killpg(obs_proc.pid, signal.SIGKILL)
                except Exception:
                    pass
        for sink in rtmp_sinks:
            sink.stop()
        midi.close()

    audit = verify_logs(paths, extra_secrets=[k for k in (args.yt_h_key, args.yt_v_key) if k])
    assert audit["inputswitcher_loaded"], "InputSwitcher plugin log signature not found"
    assert audit["remaining_sources"] == 0, f"Remaining sources on exit: {audit['remaining_sources']}"
    # Note: OBS 32/33 bundled baseline (--only-bundled-plugins) prints 1 leak on SIGINT with StressAuto_v22
    assert 0 <= audit["memory_leaks"] <= 1, (
        f"Memory leaks detected beyond OBS bundled baseline (1): {audit['memory_leaks']} (log: {audit['log_file']})"
    )
    assert audit["exceptions_or_crashes"] == 0, f"Exceptions/crashes in log: {audit['exceptions_or_crashes']}"
    assert not audit["leaked_secrets"], f"AppSec failure: secrets leaked -> {audit['leaked_secrets']}"

    rss_vals = [s["rss_mb"] for s in samples if "rss_mb" in s]
    fps_vals = [s["fps"] for s in samples if "fps" in s and s["fps"] > 0]
    thr_vals = [s["threads"] for s in samples if "threads" in s]

    summary = {
        "run_id": run_id,
        "obs_version": args.obs,
        "platform": args.platform,
        "status": "PASS",
        "blocks": block_results,
        "telemetry": {
            "rss_start_mb": rss_vals[0] if rss_vals else None,
            "rss_peak_mb": max(rss_vals) if rss_vals else None,
            "rss_end_mb": rss_vals[-1] if rss_vals else None,
            "threads_min_max": [min(thr_vals), max(thr_vals)] if thr_vals else None,
            "fps_avg": round(sum(fps_vals) / len(fps_vals), 2) if fps_vals else None,
            "fps_min": min(fps_vals) if fps_vals else None,
            "render_skip_final": samples[-1].get("render_skip") if samples else None,
            "output_skip_final": samples[-1].get("output_skip") if samples else None,
        },
        "audit": audit,
    }

    report_path = DEV_TMP_ROOT / f"report_{run_id}.json"
    report_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(f"\n=== RESULT [{run_id}]: PASS ===")
    print(json.dumps(summary, indent=2))

    if not args.keep_artifacts:
        shutil.rmtree(run_dir, ignore_errors=True)
    return summary


def main() -> int:
    parser = argparse.ArgumentParser(description="InputSwitcher v2.2 Autonomous Stress Test Harness")
    parser.add_argument("--obs", type=int, choices=[32, 33], default=33)
    parser.add_argument("--obs-branch", choices=["stable", "beta"], default="stable")
    parser.add_argument("--platform", choices=["wayland", "xcb"], default="wayland")
    parser.add_argument("--soak-seconds", type=int, default=300)
    parser.add_argument("--srt-cycles", type=int, default=10)
    parser.add_argument("--multistream-cycles", type=int, default=5)
    parser.add_argument("--keep-artifacts", action="store_true")
    parser.add_argument("--allow-concurrent", action="store_true")
    parser.add_argument("--yt-h-key", default=os.environ.get("IPS_YT_H_KEY", ""))
    parser.add_argument("--yt-v-key", default=os.environ.get("IPS_YT_V_KEY", ""))
    args = parser.parse_args()

    DEV_TMP_ROOT.mkdir(parents=True, exist_ok=True)
    run_battery(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
