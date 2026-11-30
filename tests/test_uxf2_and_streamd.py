#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Unit and integration tests for fb_fast.c (UXF2), native-streamd.py, and pvg-streamd.py."""
import ctypes
import http.client
import importlib.util
import json
import os
import platform
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FB_FAST_C = ROOT / "scripts/fb_fast.c"
NATIVE_STREAMD = ROOT / "scripts/native-streamd.py"
PVG_STREAMD = ROOT / "scripts/pvg-streamd.py"

PVG_SHM_MAGIC = 0x50564746
PVG_SHM_HEADER_BYTES = 16384


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def compile_fb_fast(out_dir: Path) -> Path:
    ext = ".dylib" if platform.system() == "Darwin" else ".so"
    out_lib = out_dir / f"libfb_fast{ext}"
    cc = os.environ.get("CC", "cc")
    flags = ["-O2", "-Wall", "-Wextra", "-Werror", "-fPIC"]
    if platform.system() == "Darwin":
        flags.append("-dynamiclib")
    else:
        flags.append("-shared")
    subprocess.run([cc, *flags, str(FB_FAST_C), "-o", str(out_lib)], check=True)
    return out_lib


def apply_uxf2_to_rgba(uxf2_bytes: bytes, canvas: bytearray | None = None) -> tuple[int, int, int, int, bytearray]:
    magic, w, h, tile_count, is_kf = struct.unpack_from("<4sHHII", uxf2_bytes, 0)
    assert magic == b"UXF2", f"Bad UXF2 magic: {magic!r}"
    if canvas is None or len(canvas) != w * h * 4:
        canvas = bytearray(w * h * 4)
    off = 16
    dst_stride = w * 4
    for _ in range(tile_count):
        tx, ty, tw, th = struct.unpack_from("<HHHH", uxf2_bytes, off)
        off += 8
        row_bytes = tw * 4
        for r in range(th):
            d_off = (ty + r) * dst_stride + tx * 4
            canvas[d_off:d_off + row_bytes] = uxf2_bytes[off:off + row_bytes]
            off += row_bytes
    assert off == len(uxf2_bytes), f"UXF2 trailing bytes: {off} != {len(uxf2_bytes)}"
    return w, h, tile_count, is_kf, canvas


def expected_rgba_from_bgra(bgra: bytes) -> bytearray:
    out = bytearray(len(bgra))
    out[0::4] = bgra[2::4]
    out[1::4] = bgra[1::4]
    out[2::4] = bgra[0::4]
    out[3::4] = b"\xff" * (len(bgra) // 4)
    return out


class TestFbFastAndStreamDaemons(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory()
        cls.tmp_path = Path(cls._tmp.name)
        cls.lib_path = compile_fb_fast(cls.tmp_path)
        cls.lib = ctypes.CDLL(str(cls.lib_path))
        cls.lib.fb_hash_and_swizzle.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint64]
        cls.lib.fb_hash_and_swizzle.restype = ctypes.c_uint64
        cls.lib.fb_encode_uxf2.argtypes = [
            ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int,
            ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
        ]
        cls.lib.fb_encode_uxf2.restype = ctypes.c_size_t

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_fb_hash_and_swizzle_vector_and_tail(self):
        for npix in (1, 7, 15, 16, 17, 31, 32, 33, 129):
            bgra = bytes(((i * 37 + c * 13) & 0xFF) for i in range(npix) for c in range(4))
            rgba = ctypes.create_string_buffer(npix * 4)
            h1 = self.lib.fb_hash_and_swizzle(bgra, rgba, npix, 0)
            self.assertNotEqual(h1, 0)
            self.assertEqual(bytearray(rgba.raw), expected_rgba_from_bgra(bgra))

            # Calling again with prev_crc == h1 must short-circuit without touching output buffer
            sentinel = ctypes.create_string_buffer(b"\xaa" * (npix * 4), npix * 4)
            h2 = self.lib.fb_hash_and_swizzle(bgra, sentinel, npix, h1)
            self.assertEqual(h1, h2)
            self.assertEqual(sentinel.raw, b"\xaa" * (npix * 4))

    def test_fb_encode_uxf2_keyframe_delta_and_edge_tiles(self):
        # Non-64-multiple dimensions (200x130 -> 4x3 = 12 tiles including 8px right & 2px bottom edge tiles)
        w, h = 200, 130
        want = w * h * 4
        max_tiles = ((w + 63) // 64) * ((h + 63) // 64)
        out = ctypes.create_string_buffer(16 + max_tiles * 8 + want)
        prev = ctypes.create_string_buffer(want)

        frame1 = bytearray(((i * 19 + 3) & 0xFF) for i in range(want))
        c_f1 = (ctypes.c_char * want).from_buffer(frame1)
        n1 = self.lib.fb_encode_uxf2(c_f1, prev, 0, w, h, out)
        self.assertGreater(n1, 16)
        uw, uh, tiles, is_kf, canvas = apply_uxf2_to_rgba(out.raw[:n1])
        self.assertEqual((uw, uh, tiles, is_kf), (w, h, 12, 1))
        self.assertEqual(canvas, expected_rgba_from_bgra(bytes(frame1)))
        self.assertEqual(prev.raw, bytes(frame1))

        # Unchanged frame -> 0 bytes
        n_same = self.lib.fb_encode_uxf2(c_f1, prev, 1, w, h, out)
        self.assertEqual(n_same, 0)

        # Modify 2 pixels: one in tile (0,0) and one in edge tile (192,128)
        frame2 = bytearray(frame1)
        for px, py in ((10, 10), (199, 129)):
            off = (py * w + px) * 4
            frame2[off:off + 4] = b"\x11\x22\x33\x00"
        c_f2 = (ctypes.c_char * want).from_buffer(frame2)
        n2 = self.lib.fb_encode_uxf2(c_f2, prev, 1, w, h, out)
        self.assertGreater(n2, 16)
        uw2, uh2, tiles2, is_kf2, canvas = apply_uxf2_to_rgba(out.raw[:n2], canvas)
        self.assertEqual((uw2, uh2, tiles2, is_kf2), (w, h, 2, 0))
        self.assertEqual(canvas, expected_rgba_from_bgra(bytes(frame2)))

    def test_native_streamd_helpers(self):
        os.environ["FAST_LIB"] = str(self.lib_path)
        spec = importlib.util.spec_from_file_location("native_streamd_mod", NATIVE_STREAMD)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        self.assertEqual(mod.mode_refresh_hz(""), 120)
        self.assertEqual(mod.mode_refresh_hz("debug=0x8 droidvm-display-hz=60 -v"), 60)
        self.assertEqual(mod.mode_refresh_hz("droidvm-display-hz=0x90"), 144)
        self.assertEqual(mod.mode_refresh_hz("droidvm-display-hz=15"), 120)
        self.assertEqual(mod.mode_refresh_hz("droidvm-display-hz=480"), 120)
        self.assertEqual(mod.mode_refresh_hz("xxdroidvm-display-hz=60"), 120)

        mod.frame_times.clear()
        mod.frame_times.extend([10.0, 10.4, 10.9, 11.2])
        self.assertEqual(mod.measured_fps(11.3), 3)

        in_file = self.tmp_path / "cached-input.bin"
        mod.INPUT_PATH = str(in_file)
        mod.write_input_records(b"\x01\x00\x10\x01\x01\x00\x00\x00")
        first_fd = mod.input_fd_cache["fd"]
        self.assertGreaterEqual(first_fd, 0)
        mod.write_input_records(b"\x00\x00\x00\x00\x00\x00\x00\x00")
        self.assertEqual(mod.input_fd_cache["fd"], first_fd)
        self.assertEqual(in_file.read_bytes(), b"\x01\x00\x10\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00")
        os.close(mod.input_fd_cache["fd"])
        mod.input_fd_cache["fd"] = -1

    def test_pvg_streamd_triple_buffer_and_cursor_mode_guard(self):
        # Start a mock VM upstream server for /status, /input, /console
        received = {"input": bytearray(), "console": bytearray(), "conns": set(), "input_posts": 0}

        class MockUpstream(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                pass

            def do_GET(self):
                received["conns"].add(self.client_address[1])
                if self.path.startswith("/status"):
                    body = json.dumps({
                        "ok": True,
                        "running": True,
                        "disk": "/var/tmp/mac.img",
                        "image": "xnu/kc-apple-pvg.bin",
                        "cpus": 8,
                        "ramMb": 16384,
                        "carveMb": 16640,
                        "vmKernel": "7.0.0-test",
                        "logOff": 7,
                        "logDelta": "fki: boot ok\n",
                    }).encode()
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def do_POST(self):
                received["conns"].add(self.client_address[1])
                n = int(self.headers.get("Content-Length", "0"))
                data = self.rfile.read(n)
                if self.path == "/input":
                    received["input"].extend(data)
                    received["input_posts"] += 1
                elif self.path == "/console":
                    received["console"].extend(data)
                self.send_response(204)
                self.send_header("Content-Length", "0")
                if received["input_posts"] == 3 and self.path == "/input":
                    self.send_header("Connection", "close")
                    self.close_connection = True
                self.end_headers()

        up_port = free_port()
        up_srv = ThreadingHTTPServer(("127.0.0.1", up_port), MockUpstream)
        threading.Thread(target=up_srv.serve_forever, daemon=True).start()

        pvg_port = free_port()
        shm_path = self.tmp_path / "pvg-test.shm"
        w, h = 640, 480
        slot_bytes = w * h * 4
        num_slots = 3
        total_shm = PVG_SHM_HEADER_BYTES + num_slots * slot_bytes
        with open(shm_path, "wb") as f:
            f.truncate(total_shm)

        env = os.environ.copy()
        env.update({
            "FAST_LIB": str(self.lib_path),
            "UNXNU_PVG_SHM": str(shm_path),
            "VM_STREAM_PORT": str(up_port),
            "PORT": str(pvg_port),
        })
        proc = subprocess.Popen(
            [sys.executable, str(PVG_STREAMD)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        try:
            # Wait for HTTP server readiness
            st = None
            for _ in range(50):
                try:
                    c = http.client.HTTPConnection("127.0.0.1", pvg_port, timeout=1)
                    c.request("GET", "/status")
                    r = c.getresponse()
                    st = json.loads(r.read().decode())
                    c.close()
                    if st.get("ok"):
                        break
                except Exception:
                    time.sleep(0.05)
            self.assertIsNotNone(st)
            self.assertEqual(st["fbSeq"], 0)
            self.assertTrue(st["hasPvg"])

            with open(shm_path, "r+b") as shm_f:
                # 1. Sub-VGA 128x128 cursor surface must be ignored!
                shm_f.seek(0)
                shm_f.write(struct.pack("<IIIIIIQQII", PVG_SHM_MAGIC, 2, 128, 128, 512, 0, 1, 1, slot_bytes, num_slots))
                shm_f.flush()
                time.sleep(0.05)
                c = http.client.HTTPConnection("127.0.0.1", pvg_port, timeout=1)
                c.request("GET", "/status")
                st_sub = json.loads(c.getresponse().read().decode())
                c.close()
                self.assertEqual(st_sub["fbSeq"], 0)

                # 2. Publish Frame #1 in slot 1
                f1 = bytes([0x20, 0x40, 0x80, 0xFF]) * (w * h)
                shm_f.seek(PVG_SHM_HEADER_BYTES + 1 * slot_bytes)
                shm_f.write(f1)
                shm_f.seek(0)
                shm_f.write(struct.pack("<IIIIIIQQII", PVG_SHM_MAGIC, 2, w, h, w * 4, 1, 2, 2, slot_bytes, num_slots))
                shm_f.flush()

                c = http.client.HTTPConnection("127.0.0.1", pvg_port, timeout=2)
                c.request("GET", "/frame?since=0&fmt=uxf2&wait=50")
                resp1 = c.getresponse()
                b1 = resp1.read()
                c.close()
                self.assertEqual(resp1.status, 200)
                self.assertEqual(resp1.getheader("X-FB-Seq"), "1")
                uw, uh, tiles1, kf1, canvas = apply_uxf2_to_rgba(b1)
                self.assertEqual((uw, uh, kf1), (w, h, 1))
                self.assertEqual(canvas[:4], bytearray([0x80, 0x40, 0x20, 0xFF]))

                # 3. Publish Frame #2 in slot 2 (1 dirty tile) and Frame #3 in slot 0 (another dirty tile), test coalesced delta!
                f2 = bytearray(f1)
                f2[0:4] = b"\x01\x02\x03\xff"
                shm_f.seek(PVG_SHM_HEADER_BYTES + 2 * slot_bytes)
                shm_f.write(f2)
                shm_f.seek(0)
                shm_f.write(struct.pack("<IIIIIIQQII", PVG_SHM_MAGIC, 2, w, h, w * 4, 2, 3, 2, slot_bytes, num_slots))
                shm_f.flush()
                time.sleep(0.03)

                f3 = bytearray(f2)
                off_tile2 = (100 * w + 100) * 4
                f3[off_tile2:off_tile2 + 4] = b"\x0a\x0b\x0c\xff"
                shm_f.seek(PVG_SHM_HEADER_BYTES + 0 * slot_bytes)
                shm_f.write(f3)
                shm_f.seek(0)
                shm_f.write(struct.pack("<IIIIIIQQII", PVG_SHM_MAGIC, 2, w, h, w * 4, 0, 4, 2, slot_bytes, num_slots))
                shm_f.flush()
                time.sleep(0.03)

                c = http.client.HTTPConnection("127.0.0.1", pvg_port, timeout=2)
                c.request("GET", "/frame?since=1&fmt=uxf2&wait=20")
                resp3 = c.getresponse()
                b3 = resp3.read()
                c.close()
                self.assertEqual(resp3.status, 200)
                self.assertEqual(resp3.getheader("X-FB-Seq"), "3")
                uw3, uh3, tiles3, kf3, canvas = apply_uxf2_to_rgba(b3, canvas)
                self.assertEqual((uw3, uh3, tiles3, kf3), (w, h, 2, 0))
                self.assertEqual(canvas, expected_rgba_from_bgra(bytes(f3)))

                # 4. Proxy POST /input burst (verifying keep-alive reuse + reconnect on close) & /console
                c = http.client.HTTPConnection("127.0.0.1", pvg_port, timeout=2)
                ev_pkt = struct.pack("<HHi", 1, 28, 1)
                for _ in range(6):
                    c.request("POST", "/input", body=ev_pkt, headers={"Content-Length": str(len(ev_pkt))})
                    r_in = c.getresponse()
                    r_in.read()
                    self.assertEqual(r_in.status, 204)
                c.request("POST", "/console", body=b"uname -a\n", headers={"Content-Length": "9"})
                r_con = c.getresponse()
                r_con.read()
                self.assertEqual(r_con.status, 204)
                c.close()
                self.assertEqual(bytes(received["input"]), ev_pkt * 6)
                self.assertEqual(bytes(received["console"]), b"uname -a\n")
        finally:
            proc.terminate()
            proc.wait(timeout=5)
            if proc.stdout:
                proc.stdout.close()
            up_srv.shutdown()
            up_srv.server_close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
