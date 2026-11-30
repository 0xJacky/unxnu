#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
native-virtiofs-bridge.py — High-speed VirtioFS Bridge inside xnupoc (arm64 Ubuntu 24.04 VM)
Bridges native fki.ko + xnu.ko (/dev/shm/xnu-fb.raw, /var/tmp/xnu-input, /var/tmp/console-in, dmesg)
to /mnt/unxnu/dist/native-live/ so the Mac host's server.mjs serves frames & input with zero TCP setup.
"""
import ctypes
import json
import os
import subprocess
import threading
import time
import zlib

FAST_LIB_PATH = os.environ.get("FAST_LIB", "/opt/xnulinux/libfb_fast.so")
fast_lib = None
if os.path.exists(FAST_LIB_PATH):
    try:
        fast_lib = ctypes.CDLL(FAST_LIB_PATH)
        fast_lib.fb_hash_and_swizzle.argtypes = [
            ctypes.c_char_p,
            ctypes.c_char_p,
            ctypes.c_size_t,
            ctypes.c_uint64,
        ]
        fast_lib.fb_hash_and_swizzle.restype = ctypes.c_uint64
    except Exception as e:
        print(f"[fast_lib] fallback to python: {e}", flush=True)
        fast_lib = None

LIVE_DIR = os.environ.get("LIVE_DIR", "/mnt/unxnu/dist/native-live")
FB_RAW = os.environ.get("FB_DUMP", "/dev/shm/xnu-fb.raw")
XNU_INPUT = os.environ.get("INPUT_IN", "/var/tmp/xnu-input")
XNU_CONSOLE = os.environ.get("CONSOLE_IN", "/var/tmp/console-in")

HOST_INPUT_Q = os.path.join(LIVE_DIR, "input.in")
HOST_CONSOLE_Q = os.path.join(LIVE_DIR, "console.in")
FRAME_RGBA = os.path.join(LIVE_DIR, "frame.rgba")
FRAME_TMP = os.path.join(LIVE_DIR, "frame.rgba.tmp")
FRAME_META = os.path.join(LIVE_DIR, "frame.json")
FRAME_META_TMP = os.path.join(LIVE_DIR, "frame.json.tmp")
STATUS_JSON = os.path.join(LIVE_DIR, "status.json")
STATUS_TMP = os.path.join(LIVE_DIR, "status.json.tmp")
DMESG_LOG = os.path.join(LIVE_DIR, "dmesg.log")

state_lock = threading.Lock()
shared = {
    "fb_seq": 0,
    "w": 960,
    "h": 600,
    "crc": None,
}


def read_int(path, default=0):
    try:
        with open(path, "r") as f:
            return int(f.read().strip())
    except Exception:
        return default


def read_str(path, default=""):
    try:
        with open(path, "r") as f:
            return f.read().strip()
    except Exception:
        return default


def fb_loop():
    alpha_cache = {}
    rgba_buf = None
    rgba_cap = 0
    while True:
        time.sleep(0.025)
        if not os.path.exists("/sys/module/xnu") or not os.path.exists(FB_RAW):
            continue
        w = read_int("/sys/module/xnu/parameters/fb_width", 960)
        h = read_int("/sys/module/xnu/parameters/fb_height", 600)
        want = w * h * 4
        if want <= 0:
            continue
        try:
            with open(FB_RAW, "rb") as f:
                bgra = f.read(want)
        except Exception:
            continue
        if len(bgra) < want:
            continue

        npix = w * h
        if fast_lib is not None:
            if rgba_buf is None or rgba_cap != want:
                rgba_buf = ctypes.create_string_buffer(want)
                rgba_cap = want
            prev_crc = shared["crc"] if (shared["crc"] is not None and w == shared["w"] and h == shared["h"]) else 0
            crc = int(fast_lib.fb_hash_and_swizzle(bgra, rgba_buf, npix, prev_crc))
            if crc == prev_crc and prev_crc != 0:
                continue
            out_bytes = rgba_buf.raw
        else:
            crc = (zlib.crc32(bgra[::32]) << 32) | zlib.crc32(bgra[12::89])
            with state_lock:
                if crc == shared["crc"] and w == shared["w"] and h == shared["h"]:
                    continue
            ff = alpha_cache.get(npix)
            if ff is None:
                ff = b"\xff" * npix
                alpha_cache[npix] = ff
            rgba = bytearray(want)
            rgba[0::4] = bgra[2::4]
            rgba[1::4] = bgra[1::4]
            rgba[2::4] = bgra[0::4]
            rgba[3::4] = ff
            out_bytes = bytes(rgba)

        with state_lock:
            shared["crc"] = crc
            shared["w"] = w
            shared["h"] = h
            shared["fb_seq"] += 1
            seq = shared["fb_seq"]

        try:
            with open(FRAME_TMP, "wb") as f:
                f.write(out_bytes)
            os.replace(FRAME_TMP, FRAME_RGBA)
            with open(FRAME_META_TMP, "w") as f:
                json.dump({"seq": seq, "w": w, "h": h}, f)
            os.replace(FRAME_META_TMP, FRAME_META)
        except Exception:
            pass


def input_relay_loop():
    in_off = os.path.getsize(HOST_INPUT_Q) if os.path.exists(HOST_INPUT_Q) else 0
    con_off = os.path.getsize(HOST_CONSOLE_Q) if os.path.exists(HOST_CONSOLE_Q) else 0
    while True:
        time.sleep(0.008)
        try:
            if os.path.exists(HOST_INPUT_Q):
                sz = os.path.getsize(HOST_INPUT_Q)
                if sz < in_off:
                    in_off = 0
                if sz - in_off >= 8:
                    take = (sz - in_off) & ~7
                    with open(HOST_INPUT_Q, "rb") as rf:
                        rf.seek(in_off)
                        chunk = rf.read(take)
                    if chunk:
                        fd = os.open(XNU_INPUT, os.O_WRONLY | os.O_APPEND)
                        try:
                            os.write(fd, chunk)
                        finally:
                            os.close(fd)
                        in_off += len(chunk)
        except Exception as e:
            print(f"[input_relay] {e}", flush=True)

        try:
            if os.path.exists(HOST_CONSOLE_Q):
                sz = os.path.getsize(HOST_CONSOLE_Q)
                if sz < con_off:
                    con_off = 0
                if sz > con_off:
                    with open(HOST_CONSOLE_Q, "rb") as rf:
                        rf.seek(con_off)
                        chunk = rf.read(sz - con_off)
                    if chunk:
                        fd = os.open(XNU_CONSOLE, os.O_WRONLY | os.O_APPEND)
                        try:
                            os.write(fd, chunk)
                        finally:
                            os.close(fd)
                        con_off += len(chunk)
        except Exception as e:
            print(f"[console_relay] {e}", flush=True)


def dmesg_loop():
    open(DMESG_LOG, "wb").close()
    proc = subprocess.Popen(
        ["sudo", "dmesg", "-w"],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        bufsize=1,
    )
    assert proc.stdout is not None
    for raw in proc.stdout:
        if "fki:" not in raw and "xnu" not in raw:
            continue
        try:
            with open(DMESG_LOG, "a", encoding="utf-8") as f:
                f.write(raw)
        except Exception:
            pass


def status_loop():
    t0 = time.time()
    while True:
        time.sleep(0.25)
        running = os.path.exists("/sys/module/xnu")
        img_name = read_str("/sys/module/xnu/parameters/image", "")
        disk_name = read_str("/sys/module/xnu/parameters/disk", "")
        ram_mb = read_int("/sys/module/xnu/parameters/ram_mb", 0)
        cpus = read_int("/sys/module/xnu/parameters/cpus", 1)
        carve_mb = read_int("/sys/module/fki/parameters/carve_mb", 0)
        with state_lock:
            seq = shared["fb_seq"]
            w = shared["w"]
            h = shared["h"]
        data = {
            "ok": True,
            "running": running,
            "image": img_name,
            "disk": disk_name,
            "ramMb": ram_mb,
            "cpus": cpus,
            "carveMb": carve_mb,
            "vmKernel": os.uname().release,
            "fbSeq": seq,
            "width": w,
            "height": h,
            "uptimeSec": round(time.time() - t0, 1),
            "ts": time.time(),
        }
        try:
            with open(STATUS_TMP, "w") as f:
                json.dump(data, f)
            os.replace(STATUS_TMP, STATUS_JSON)
        except Exception:
            pass


if __name__ == "__main__":
    os.makedirs(LIVE_DIR, exist_ok=True)
    for p in (XNU_INPUT, XNU_CONSOLE, HOST_INPUT_Q, HOST_CONSOLE_Q):
        if not os.path.exists(p):
            open(p, "ab").close()
    threading.Thread(target=fb_loop, daemon=True).start()
    threading.Thread(target=input_relay_loop, daemon=True).start()
    threading.Thread(target=dmesg_loop, daemon=True).start()
    print(f"native-virtiofs-bridge active -> {LIVE_DIR}", flush=True)
    status_loop()
