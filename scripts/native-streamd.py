#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
native-streamd.py — UXF2 Dirty-Tile HTTP/1.1 Frame + Input + Console Server
Runs inside the standalone krunkit arm64 Linux VM on 0.0.0.0:8788.
"""
import ctypes
import json
import os
import re
import struct
import subprocess
import threading
import time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

FB_PATH = os.environ.get("FB_DUMP", "/run/unxnu/xnu-fb.raw")
INPUT_PATH = os.environ.get("INPUT_IN", "/var/tmp/xnu-input")
CONSOLE_PATH = os.environ.get("CONSOLE_IN", "/var/tmp/console-in")
FAST_LIB_PATH = os.environ.get("FAST_LIB", "/opt/xnulinux/libfb_fast.so")
PORT = int(os.environ.get("PORT", "8788"))

fast_lib = ctypes.CDLL(FAST_LIB_PATH)
fast_lib.fb_hash_and_swizzle.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64]
fast_lib.fb_hash_and_swizzle.restype = ctypes.c_uint64
fast_lib.fb_encode_uxf2.argtypes = [
    ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int,
    ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
]
fast_lib.fb_encode_uxf2.restype = ctypes.c_size_t

frame_cond = threading.Condition()
log_lock = threading.Lock()
input_lock = threading.Lock()
input_fd_cache = {"fd": -1, "path": ""}
held_keys = {}


def write_input_records(payload):
    """Write evdev records using a cached O_APPEND descriptor (under input_lock) to avoid open/close churn."""
    fd = input_fd_cache["fd"]
    if fd < 0 or input_fd_cache["path"] != INPUT_PATH:
        if fd >= 0:
            try:
                os.close(fd)
            except OSError:
                pass
        fd = os.open(INPUT_PATH, os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o666)
        input_fd_cache["fd"] = fd
        input_fd_cache["path"] = INPUT_PATH
    try:
        os.write(fd, payload)
    except OSError:
        try:
            os.close(fd)
        except OSError:
            pass
        input_fd_cache["fd"] = -1
        fd = os.open(INPUT_PATH, os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o666)
        input_fd_cache["fd"] = fd
        input_fd_cache["path"] = INPUT_PATH
        os.write(fd, payload)

DELTA_RING_MAX = 24
DEFAULT_MODE_HZ = 120
frame_times = deque()  # time.monotonic() of each published frame, guarded by frame_cond
fb_state = {
    "seq": 0,
    "w": 3840,
    "h": 2160,
    "hz": DEFAULT_MODE_HZ,
    "bgra": b"",
    "deltas": {},
}
log_state = {"seq": 0, "lines": []}


def read_int_file(path, default=0):
    try:
        with open(path, "r") as f:
            return int(f.read().strip())
    except Exception:
        return default


def read_str_file(path, default=""):
    try:
        with open(path, "r") as f:
            return f.read().strip()
    except Exception:
        return default


def mode_refresh_hz(bootargs):
    """Refresh rate of the timing XnuDisplay publishes: boot-arg droidvm-display-hz (30-240), else 120."""
    m = re.search(r"(?:^|\s)droidvm-display-hz=(0[xX][0-9a-fA-F]+|\d+)(?=\s|$)", bootargs)
    hz = int(m.group(1), 0) if m else DEFAULT_MODE_HZ
    return hz if 30 <= hz <= 240 else DEFAULT_MODE_HZ


def measured_fps(now):
    """Frames published in the last second (changed frames only). Call with frame_cond held."""
    while frame_times and now - frame_times[0] > 1.0:
        frame_times.popleft()
    return len(frame_times)


def fb_poller():
    prev_bgra = None
    uxf2_buf = None
    alloc_wh = (0, 0)
    last_mtime_ns = 0
    last_dim_check = 0.0
    w, h = 3840, 2160

    while True:
        time.sleep(0.004)
        try:
            st = os.stat(FB_PATH)
        except OSError:
            continue
        now = time.monotonic()
        if now - last_dim_check >= 0.5:
            last_dim_check = now
            if not os.path.exists("/sys/module/xnu"):
                continue
            w = read_int_file("/sys/module/xnu/parameters/fb_width", 3840)
            h = read_int_file("/sys/module/xnu/parameters/fb_height", 2160)
            fb_state["hz"] = mode_refresh_hz(read_str_file("/sys/module/xnu/parameters/bootargs"))
        want = w * h * 4
        if want <= 0 or st.st_size < want:
            continue
        if st.st_mtime_ns == last_mtime_ns and fb_state["seq"] > 0 and (w, h) == alloc_wh:
            continue
        try:
            with open(FB_PATH, "rb") as f:
                bgra = f.read(want)
        except Exception:
            continue
        if len(bgra) < want:
            continue
        last_mtime_ns = st.st_mtime_ns

        has_prev = 1
        if alloc_wh != (w, h) or prev_bgra is None or uxf2_buf is None:
            prev_bgra = ctypes.create_string_buffer(want)
            max_tiles = ((w + 63) // 64) * ((h + 63) // 64)
            uxf2_buf = ctypes.create_string_buffer(16 + max_tiles * 8 + want)
            alloc_wh = (w, h)
            has_prev = 0

        nbytes = int(fast_lib.fb_encode_uxf2(bgra, prev_bgra, has_prev, w, h, uxf2_buf))
        if nbytes == 0:
            continue

        delta_pkt = ctypes.string_at(uxf2_buf, nbytes)
        with frame_cond:
            if fb_state["w"] != w or fb_state["h"] != h:
                fb_state["deltas"].clear()
            seq = fb_state["seq"] + 1
            fb_state["seq"] = seq
            frame_times.append(time.monotonic())
            measured_fps(frame_times[-1])
            fb_state["w"] = w
            fb_state["h"] = h
            fb_state["bgra"] = bgra
            fb_state["deltas"][seq] = delta_pkt
            cutoff = seq - DELTA_RING_MAX
            for old_k in [k for k in fb_state["deltas"] if k <= cutoff]:
                fb_state["deltas"].pop(old_k, None)
            frame_cond.notify_all()


def encode_keyframe_uxf2(bgra, w, h):
    want = w * h * 4
    max_tiles = ((w + 63) // 64) * ((h + 63) // 64)
    buf = ctypes.create_string_buffer(16 + max_tiles * 8 + want)
    n = int(fast_lib.fb_encode_uxf2(bgra, None, 0, w, h, buf))
    return ctypes.string_at(buf, n)


def encode_legacy_rgba(bgra, w, h):
    want = w * h * 4
    rgba_buf = ctypes.create_string_buffer(want)
    fast_lib.fb_hash_and_swizzle(bgra, rgba_buf, w * h, 0)
    return rgba_buf.raw


def dmesg_watcher():
    proc = subprocess.Popen(
        ["sudo", "dmesg", "-w"],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        bufsize=1,
    )
    assert proc.stdout is not None
    for raw in proc.stdout:
        line = raw.rstrip("\r\n")
        if "fki:" not in line and "xnu" not in line and "drm" not in line:
            continue
        with log_lock:
            log_state["seq"] += 1
            log_state["lines"].append((log_state["seq"], line + "\n"))
            if len(log_state["lines"]) > 600:
                log_state["lines"] = log_state["lines"][-400:]


class StreamHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        parsed = urlparse(self.path)
        qs = parse_qs(parsed.query)

        if parsed.path == "/status":
            log_since = int(qs.get("log_since", ["0"])[0])
            running = os.path.exists("/sys/module/xnu")
            disk = read_str_file("/sys/module/xnu/parameters/disk", "") if running else ""
            image = read_str_file("/sys/module/xnu/parameters/image", "") if running else ""
            ram_mb = read_int_file("/sys/module/xnu/parameters/ram_mb", 0) if running else 0
            cpus = read_int_file("/sys/module/xnu/parameters/cpus", 0) if running else 0
            carve_mb = read_int_file("/sys/module/fki/parameters/carve_mb", 0)
            has_dri = os.path.exists("/dev/dri/renderD128")
            gpu_model = ""
            try:
                with open("/etc/xnulinux.conf", "r") as cf:
                    for ln in cf:
                        if ln.startswith("GPU_MODEL="):
                            gpu_model = ln.split("=", 1)[1].strip().strip('"').strip("'")
            except Exception:
                pass
            with frame_cond:
                fb_seq = fb_state["seq"]
                w = fb_state["w"]
                h = fb_state["h"]
                hz = fb_state["hz"]
                fps = measured_fps(time.monotonic())
            with log_lock:
                cur_log_seq = log_state["seq"]
                new_logs = "".join(txt for s, txt in log_state["lines"] if s > log_since)

            payload = json.dumps({
                "ok": True,
                "running": running,
                "disk": disk,
                "image": image,
                "ramMb": ram_mb,
                "cpus": cpus,
                "carveMb": carve_mb,
                "gpuModel": gpu_model or ("Virtio-GPU Venus" if has_dri else "CPU lavapipe"),
                "hasVenus": has_dri,
                "vmKernel": os.uname().release,
                "fbSeq": fb_seq,
                "width": w,
                "height": h,
                "hz": hz,
                "fps": fps,
                "logOff": cur_log_seq,
                "logDelta": new_logs,
            }).encode("utf-8")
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
                bgra = fb_state["bgra"]
                if seq == 0 or seq == since or not bgra:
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
                    elif 0 < since < seq and (seq - since) <= DELTA_RING_MAX and all(k in fb_state["deltas"] for k in range(since + 1, seq + 1)):
                        parts = [fb_state["deltas"][k] for k in range(since + 1, seq + 1)]
                        if sum(len(p) for p in parts) < (w * h * 2):
                            total_tiles = sum(struct.unpack_from("<I", p, 8)[0] for p in parts)
                            hdr = struct.pack("<4sHHII", b"UXF2", w, h, total_tiles, 0)
                            data = hdr + b"".join(p[16:] for p in parts)

            if data is None:
                if fmt == "uxf2":
                    out_fmt = "uxf2"
                    data = encode_keyframe_uxf2(bgra, w, h)
                else:
                    out_fmt = "rgba"
                    data = encode_legacy_rgba(bgra, w, h)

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
        parsed = urlparse(self.path)
        n = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(n) if n > 0 else b""

        if parsed.path == "/input":
            if body and len(body) % 8 == 0:
                now = time.time()
                with input_lock:
                    for off in range(0, len(body), 8):
                        typ, code, val = struct.unpack("<HHi", body[off:off + 8])
                        if typ == 1 and code < 0x100:
                            if val == 1:
                                held_keys[code] = now
                            elif val == 0:
                                held_keys.pop(code, None)
                    try:
                        write_input_records(body)
                    except Exception:
                        pass
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        if parsed.path == "/console":
            if body:
                try:
                    fd = os.open(CONSOLE_PATH, os.O_WRONLY | os.O_APPEND)
                    try:
                        os.write(fd, body)
                    finally:
                        os.close(fd)
                except Exception:
                    pass
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        self.send_response(404)
        self.send_header("Content-Length", "0")
        self.end_headers()


def key_watchdog():
    while True:
        time.sleep(0.5)
        now = time.time()
        with input_lock:
            stale = [c for c, ts in held_keys.items() if now - ts > 1.5]
            if not stale:
                continue
            pkt = bytearray()
            for c in stale:
                held_keys.pop(c, None)
                pkt += struct.pack("<HHi", 1, c, 0)
            pkt += struct.pack("<HHi", 0, 0, 0)
            try:
                write_input_records(bytes(pkt))
            except Exception:
                pass


if __name__ == "__main__":
    os.makedirs("/var/tmp", exist_ok=True)
    for p in (INPUT_PATH, CONSOLE_PATH):
        if not os.path.exists(p):
            open(p, "ab").close()
    threading.Thread(target=fb_poller, daemon=True).start()
    threading.Thread(target=dmesg_watcher, daemon=True).start()
    threading.Thread(target=key_watchdog, daemon=True).start()
    srv = ThreadingHTTPServer(("0.0.0.0", PORT), StreamHandler)
    print(f"native-streamd UXF2 listening on 0.0.0.0:{PORT}", flush=True)
    srv.serve_forever()
