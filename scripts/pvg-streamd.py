#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
pvg-streamd.py — Host Zero-Copy ParavirtualizedGraphics UXF2 Frame + Proxy Server
Reads libkrun's Metal-blitted shared memory file (pvg-fb.shm) directly on the macOS host
and proxies /input, /console, and guest dmesg /status to the VM's native-streamd (:8789).
"""
import ctypes
import http.client
import json
import mmap
import os
import struct
import threading
import time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

ROOT_DIR = Path(__file__).resolve().parents[1]
SHM_PATH = os.environ.get("UNXNU_PVG_SHM", str(ROOT_DIR / "standalone/state/pvg-fb.shm"))
FAST_LIB_PATH = os.environ.get("FAST_LIB", str(ROOT_DIR / "standalone/krun/lib/libfb_fast.dylib"))
VM_UPSTREAM_PORT = int(os.environ.get("VM_STREAM_PORT", "8789"))
PORT = int(os.environ.get("PORT", "8788"))
DEFAULT_HZ = int(os.environ.get("PVG_HZ", "120"))

PVG_SHM_MAGIC = 0x50564746
PVG_SHM_HEADER_BYTES = 16384

fast_lib = ctypes.CDLL(FAST_LIB_PATH)
fast_lib.fb_hash_and_swizzle.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint64]
fast_lib.fb_hash_and_swizzle.restype = ctypes.c_uint64
fast_lib.fb_encode_uxf2.argtypes = [
    ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int,
    ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
]
fast_lib.fb_encode_uxf2.restype = ctypes.c_size_t

frame_cond = threading.Condition()
DELTA_RING_MAX = 24
frame_times = deque()
fb_state = {
    "seq": 0,
    "w": 3840,
    "h": 2160,
    "hz": DEFAULT_HZ,
    "keyframe_bgra": None,
    "deltas": {},
}


def measured_fps(now):
    while frame_times and now - frame_times[0] > 1.0:
        frame_times.popleft()
    return len(frame_times)


def shm_poller():
    mm = None
    mm_fd = -1
    base_addr = 0
    prev_bgra = None
    uxf2_buf = None
    alloc_wh = (0, 0)
    last_hw_seq = 0

    while True:
        time.sleep(0.002)
        if mm is None:
            if not os.path.exists(SHM_PATH):
                time.sleep(0.05)
                continue
            try:
                mm_fd = os.open(SHM_PATH, os.O_RDWR)
                sz = os.fstat(mm_fd).st_size
                if sz <= PVG_SHM_HEADER_BYTES:
                    os.close(mm_fd)
                    mm_fd = -1
                    time.sleep(0.05)
                    continue
                mm = mmap.mmap(mm_fd, sz, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
                base_addr = ctypes.addressof(ctypes.c_char.from_buffer(mm))
            except Exception as exc:
                print(f"[pvg-streamd] mmap error: {exc}", flush=True)
                if mm_fd >= 0:
                    os.close(mm_fd)
                    mm_fd = -1
                mm = None
                time.sleep(0.2)
                continue

        magic, ver, w, h, stride, active_slot, hw_seq, _mode_seq, slot_bytes, num_slots = struct.unpack_from("<IIIIIIQQII", mm, 0)
        if magic != PVG_SHM_MAGIC or w < 640 or h < 480 or hw_seq == 0 or hw_seq == last_hw_seq:
            continue
        want = w * h * 4
        slot_off = PVG_SHM_HEADER_BYTES
        if ver >= 2 and slot_bytes >= want and num_slots >= 1:
            slot_off += (active_slot % num_slots) * slot_bytes
        if slot_off + want > len(mm):
            continue

        last_hw_seq = hw_seq
        has_prev = 1
        if alloc_wh != (w, h) or prev_bgra is None or uxf2_buf is None:
            prev_bgra = ctypes.create_string_buffer(want)
            max_tiles = ((w + 63) // 64) * ((h + 63) // 64)
            uxf2_buf = ctypes.create_string_buffer(16 + max_tiles * 8 + want)
            alloc_wh = (w, h)
            has_prev = 0

        src_ptr = ctypes.c_void_p(base_addr + slot_off)
        nbytes = int(fast_lib.fb_encode_uxf2(src_ptr, prev_bgra, has_prev, w, h, uxf2_buf))
        if nbytes == 0:
            continue

        delta_pkt = ctypes.string_at(uxf2_buf, nbytes)
        with frame_cond:
            if fb_state["w"] != w or fb_state["h"] != h:
                fb_state["deltas"].clear()
            seq = fb_state["seq"] + 1
            fb_state["seq"] = seq
            now = time.monotonic()
            frame_times.append(now)
            measured_fps(now)
            fb_state["w"] = w
            fb_state["h"] = h
            # prev_bgra was updated in-place by fb_encode_uxf2 to hold the exact frame snapshot
            fb_state["keyframe_bgra"] = prev_bgra
            fb_state["deltas"][seq] = delta_pkt
            cutoff = seq - DELTA_RING_MAX
            for old_k in [k for k in fb_state["deltas"] if k <= cutoff]:
                fb_state["deltas"].pop(old_k, None)
            frame_cond.notify_all()


def encode_keyframe_uxf2(bgra_buf, w, h):
    want = w * h * 4
    max_tiles = ((w + 63) // 64) * ((h + 63) // 64)
    buf = ctypes.create_string_buffer(16 + max_tiles * 8 + want)
    n = int(fast_lib.fb_encode_uxf2(bgra_buf, None, 0, w, h, buf))
    return ctypes.string_at(buf, n)


def encode_legacy_rgba(bgra_buf, w, h):
    want = w * h * 4
    rgba_buf = ctypes.create_string_buffer(want)
    fast_lib.fb_hash_and_swizzle(bgra_buf, rgba_buf, w * h, 0)
    return rgba_buf.raw


_vm_tls = threading.local()


def _get_vm_conn(force_new=False):
    conn = getattr(_vm_tls, "conn", None)
    port = getattr(_vm_tls, "port", None)
    if force_new or conn is None or port != VM_UPSTREAM_PORT:
        if conn is not None:
            try:
                conn.close()
            except Exception:
                pass
        conn = http.client.HTTPConnection("127.0.0.1", VM_UPSTREAM_PORT, timeout=1.5)
        _vm_tls.conn = conn
        _vm_tls.port = VM_UPSTREAM_PORT
    return conn


def proxy_vm(method, path, body=None):
    headers = {"Connection": "keep-alive"}
    if body is not None:
        headers["Content-Length"] = str(len(body))
    for attempt in range(2):
        conn = _get_vm_conn(force_new=(attempt > 0))
        try:
            conn.request(method, path, body=body, headers=headers)
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, data
        except Exception:
            try:
                conn.close()
            except Exception:
                pass
            _vm_tls.conn = None
    return 502, b""


class PvgStreamHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        parsed = urlparse(self.path)
        qs = parse_qs(parsed.query)

        if parsed.path == "/status":
            st_code, raw = proxy_vm("GET", self.path)
            info = {}
            if st_code == 200 and raw:
                try:
                    info = json.loads(raw.decode("utf-8"))
                except Exception:
                    info = {}
            with frame_cond:
                fb_seq = fb_state["seq"]
                w = fb_state["w"]
                h = fb_state["h"]
                hz = fb_state["hz"]
                fps = measured_fps(time.monotonic())

            info.update({
                "ok": True,
                "running": info.get("running", fb_seq > 0),
                "gpuModel": "Apple Silicon Host Metal (ParavirtualizedGraphics)",
                "hasVenus": True,
                "hasPvg": True,
                "fbSeq": fb_seq,
                "width": w,
                "height": h,
                "hz": hz,
                "fps": fps,
            })
            payload = json.dumps(info).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return

        if parsed.path == "/frame":
            since = int(qs.get("since", ["0"])[0])
            fmt = qs.get("fmt", ["rgba"])[0]
            wait_ms = min(50, max(0, int(qs.get("wait", ["0"])[0])))

            with frame_cond:
                if wait_ms > 0 and (fb_state["seq"] == 0 or fb_state["seq"] == since):
                    frame_cond.wait(timeout=wait_ms / 1000.0)
                seq = fb_state["seq"]
                w = fb_state["w"]
                h = fb_state["h"]
                hz = fb_state["hz"]
                bgra_buf = fb_state["keyframe_bgra"]
                if seq == 0 or seq == since or bgra_buf is None:
                    self.send_response(204)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return

                out_fmt = "rgba"
                data = None
                if fmt == "uxf2":
                    out_fmt = "uxf2"
                    if since == seq - 1 and seq in fb_state["deltas"]:
                        data = fb_state["deltas"][seq]
                    elif (
                        0 < since < seq
                        and (seq - since) <= DELTA_RING_MAX
                        and all(k in fb_state["deltas"] for k in range(since + 1, seq + 1))
                    ):
                        parts = [fb_state["deltas"][k] for k in range(since + 1, seq + 1)]
                        if sum(len(p) for p in parts) < (w * h * 2):
                            total_tiles = sum(struct.unpack_from("<I", p, 8)[0] for p in parts)
                            hdr = struct.pack("<4sHHII", b"UXF2", w, h, total_tiles, 0)
                            data = hdr + b"".join(p[16:] for p in parts)
                snap = ctypes.string_at(bgra_buf, w * h * 4) if data is None else None

            if data is None:
                if fmt == "uxf2":
                    out_fmt = "uxf2"
                    data = encode_keyframe_uxf2(snap, w, h)
                else:
                    out_fmt = "rgba"
                    data = encode_legacy_rgba(snap, w, h)

            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("X-FB-Seq", str(seq))
            self.send_header("X-FB-Width", str(w))
            self.send_header("X-FB-Height", str(h))
            self.send_header("X-FB-Hz", str(hz))
            self.send_header("X-FB-Format", out_fmt)
            self.end_headers()
            self.wfile.write(data)
            return

        self.send_response(404)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(n) if n > 0 else b""
        if self.path in ("/input", "/console"):
            proxy_vm("POST", self.path, body)
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        self.send_response(404)
        self.send_header("Content-Length", "0")
        self.end_headers()


if __name__ == "__main__":
    threading.Thread(target=shm_poller, daemon=True).start()
    srv = ThreadingHTTPServer(("127.0.0.1", PORT), PvgStreamHandler)
    print(f"[pvg-streamd] Host zero-copy UXF2 listening on 127.0.0.1:{PORT} (shm={SHM_PATH})", flush=True)
    srv.serve_forever()
