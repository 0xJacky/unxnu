#!/usr/bin/env node
// SPDX-License-Identifier: MIT
/**
 * test_server_and_web.mjs — Node.js built-in test suite for server.mjs & Track A Wasm64 (cli.mjs)
 * Runs with zero external npm packages (`node --test tests/test_server_and_web.mjs`).
 */
import test from "node:test";
import assert from "node:assert/strict";
import http from "node:http";
import fs from "node:fs";
import path from "node:path";
import { spawn } from "node:child_process";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const ROOT = path.resolve(__dirname, "..");

function createMockUpstream() {
  const received = { input: [], console: [] };
  const uxf2Frame = Buffer.alloc(16 + 8 + 4 * 4);
  uxf2Frame.write("UXF2", 0, "ascii");
  uxf2Frame.writeUInt16LE(640, 4);
  uxf2Frame.writeUInt16LE(480, 6);
  uxf2Frame.writeUInt32LE(1, 8);
  uxf2Frame.writeUInt32LE(1, 12);

  const srv = http.createServer((req, res) => {
    const [p, q = ""] = (req.url || "/").split("?");
    const qs = new URLSearchParams(q);
    if (p === "/status") {
      const body = JSON.stringify({
        ok: true,
        running: true,
        disk: "/var/tmp/mac.img",
        image: "xnu/kc-apple-pvg.bin",
        gpuModel: "Apple Silicon Host Metal (ParavirtualizedGraphics)",
        hasVenus: true,
        hasPvg: true,
        fbSeq: 5,
        width: 3840,
        height: 2160,
        hz: 120,
        fps: 55,
        logOff: Number(qs.get("log_since") || 0) + 12,
        logDelta: "[mock] ok\n",
      });
      res.writeHead(200, { "Content-Type": "application/json" });
      res.end(body);
      return;
    }
    if (p === "/frame") {
      if (Number(qs.get("since") || 0) === 5) {
        res.writeHead(204);
        res.end();
        return;
      }
      res.writeHead(200, {
        "Content-Type": "application/octet-stream",
        "X-FB-Seq": "5",
        "X-FB-Width": "3840",
        "X-FB-Height": "2160",
        "X-FB-Hz": "120",
        "X-FB-Format": "uxf2",
      });
      res.end(uxf2Frame);
      return;
    }
    if (req.method === "POST" && (p === "/input" || p === "/console")) {
      const chunks = [];
      req.on("data", (c) => chunks.push(c));
      req.on("end", () => {
        received[p.slice(1)].push(Buffer.concat(chunks));
        res.writeHead(204);
        res.end();
      });
      return;
    }
    res.writeHead(404);
    res.end();
  });

  return new Promise((resolve) => {
    srv.listen(0, "127.0.0.1", () => {
      resolve({ srv, port: srv.address().port, received, uxf2Frame });
    });
  });
}

function startUnxnuServer(upstreamPort) {
  return new Promise((resolve, reject) => {
    const proc = spawn(process.execPath, [path.join(ROOT, "server.mjs")], {
      env: { ...process.env, PORT: "0", STANDALONE_STREAM_PORT: String(upstreamPort) },
      stdio: ["ignore", "pipe", "pipe"],
    });
    let out = "";
    const timer = setTimeout(() => {
      proc.kill();
      reject(new Error(`server.mjs startup timed out: ${out}`));
    }, 5000);
    proc.stdout.on("data", (chunk) => {
      out += chunk.toString("utf8");
      const m = out.match(/http:\/\/127\.0\.0\.1:(\d+)\//);
      if (m) {
        clearTimeout(timer);
        resolve({ proc, port: Number(m[1]) });
      }
    });
    proc.on("exit", (code) => {
      clearTimeout(timer);
      reject(new Error(`server.mjs exited early with code ${code}: ${out}`));
    });
  });
}

function rawRequest(port, method, reqPath, headers = {}, body = null) {
  return new Promise((resolve, reject) => {
    const req = http.request(
      { hostname: "127.0.0.1", port, path: reqPath, method, headers },
      (res) => {
        const chunks = [];
        res.on("data", (c) => chunks.push(c));
        res.on("end", () => resolve({ status: res.statusCode, headers: res.headers, body: Buffer.concat(chunks) }));
      }
    );
    req.on("error", reject);
    if (body) req.write(body);
    req.end();
  });
}

test("server.mjs COOP/COEP headers, HTTP Range 206/416, path traversal guard, and Track B stream proxy", async () => {
  const up = await createMockUpstream();
  const app = await startUnxnuServer(up.port);

  try {
    // 1. Root HTML + COOP/COEP cross-origin isolation headers
    const rootResp = await fetch(`http://127.0.0.1:${app.port}/`);
    assert.equal(rootResp.status, 200);
    assert.equal(rootResp.headers.get("cross-origin-opener-policy"), "same-origin");
    assert.equal(rootResp.headers.get("cross-origin-embedder-policy"), "require-corp");
    assert.equal(rootResp.headers.get("accept-ranges"), "bytes");
    const html = await rootResp.text();
    assert.match(html, /UnXNU Workbench/);

    // 2. HEAD request returns exact byte length and empty body
    const headResp = await rawRequest(app.port, "HEAD", "/index.html");
    assert.equal(headResp.status, 200);
    assert.equal(Number(headResp.headers["content-length"]), Buffer.byteLength(html));
    assert.equal(headResp.body.length, 0);

    // 3. Path traversal attempts outside web/ or project root are rejected
    const trav1 = await rawRequest(app.port, "GET", "/..%2fserver.mjs");
    assert.ok(trav1.status === 403 || trav1.status === 404);
    const trav2 = await rawRequest(app.port, "GET", "/../../../../etc/passwd");
    assert.ok(trav2.status === 403 || trav2.status === 404);

    // 4. HTTP 206 Partial Content & 416 Range Not Satisfiable
    const r206 = await rawRequest(app.port, "GET", "/index.html", { Range: "bytes=0-14" });
    assert.equal(r206.status, 206);
    assert.equal(r206.body.length, 15);
    assert.equal(r206.body.toString("utf8"), html.slice(0, 15));

    const r416 = await rawRequest(app.port, "GET", "/index.html", { Range: "bytes=99999999-100000000" });
    assert.equal(r416.status, 416);

    // 5. Track B proxy endpoints: /api/native-xnu/status, /frame, /input, /console
    const stResp = await fetch(`http://127.0.0.1:${app.port}/api/native-xnu/status?log_off=10`);
    assert.equal(stResp.status, 200);
    const stJson = await stResp.json();
    assert.equal(stJson.hasPvg, true);
    assert.equal(stJson.width, 3840);
    assert.equal(stJson.logOff, 22);

    const frResp = await fetch(`http://127.0.0.1:${app.port}/api/native-xnu/frame?since=0&fmt=uxf2&wait=10`);
    assert.equal(frResp.status, 200);
    assert.equal(frResp.headers.get("x-fb-seq"), "5");
    assert.equal(frResp.headers.get("x-fb-format"), "uxf2");
    const frBytes = Buffer.from(await frResp.arrayBuffer());
    assert.deepEqual(frBytes, up.uxf2Frame);

    const fr204 = await fetch(`http://127.0.0.1:${app.port}/api/native-xnu/frame?since=5&fmt=uxf2`);
    assert.equal(fr204.status, 204);

    const inPayload = Buffer.from([1, 0, 28, 0, 1, 0, 0, 0]);
    const inResp = await fetch(`http://127.0.0.1:${app.port}/api/native-xnu/input`, { method: "POST", body: inPayload });
    assert.equal(inResp.status, 204);
    assert.equal(up.received.input.length, 1);
    assert.deepEqual(up.received.input[0], inPayload);

    const conResp = await fetch(`http://127.0.0.1:${app.port}/api/native-xnu/console`, { method: "POST", body: "sysctl kern.hv_vmm_present\n" });
    assert.equal(conResp.status, 204);
    assert.equal(up.received.console[0].toString("utf8"), "sysctl kern.hv_vmm_present\n");
  } finally {
    app.proc.kill("SIGTERM");
    await new Promise((r) => up.srv.close(r));
  }
});

test("web/index.html inline module syntax & 4K pointer single/double-click stabilizer", async () => {
  const html = fs.readFileSync(path.join(ROOT, "web/index.html"), "utf8");
  const m = html.match(/<script type="module">([\s\S]*?)<\/script>/);
  assert.ok(m, "web/index.html must contain <script type=\"module\">");
  const scriptSrc = m[1];

  // 1. Syntax-check inline module via node --check --input-type=module
  await new Promise((resolve, reject) => {
    const chk = spawn(process.execPath, ["--check", "--input-type=module"], { stdio: ["pipe", "pipe", "pipe"] });
    let err = "";
    chk.stderr.on("data", (c) => { err += c.toString("utf8"); });
    chk.on("exit", (code) => (code === 0 ? resolve() : reject(new Error(`web/index.html JS syntax error:\n${err}`))));
    chk.stdin.end(scriptSrc);
  });

  // 2. Extract and run the pointer stabilizer unit logic against simulated DOM events
  const startIdx = scriptSrc.indexOf("const DRAG_DEADZONE_PX =");
  const endIdx = scriptSrc.indexOf("let wheelAccum = 0;");
  assert.ok(startIdx > 0 && endIdx > startIdx, "Pointer stabilizer region must exist in web/index.html");
  const snippet = scriptSrc.slice(startIdx, endIdx);

  let fakeNow = 1000;
  const scheduled = [];
  const emitted = [];
  const canvasListeners = {};
  const winListeners = {};
  let rect = { left: 0, top: 0, width: 960, height: 540 };
  const fakeCanvas = {
    width: 3840,
    height: 2160,
    focus() {},
    setPointerCapture() {},
    releasePointerCapture() {},
    getBoundingClientRect: () => rect,
    addEventListener(ev, fn) { canvasListeners[ev] = fn; },
  };
  const fakeWindow = {
    addEventListener(ev, fn) { winListeners[ev] = fn; },
  };

  const fn = new Function(
    "canvas", "window", "performance", "setTimeout", "clearTimeout", "pushXnuInput", "queueNativeEv", "currentVm",
    `"use strict"; let showSoftCursorOverlay = false;\n${snippet}\nreturn { canvasClientToNorm };`
  );
  const { canvasClientToNorm } = fn(
    fakeCanvas,
    fakeWindow,
    { now: () => fakeNow },
    (cb, ms) => { const item = { fireAt: fakeNow + ms, cb, cancelled: false }; scheduled.push(item); return item; },
    (item) => { if (item) item.cancelled = true; },
    (t, c, v) => emitted.push([fakeNow, t, c, v]),
    () => {},
    { isNativeStream: true }
  );

  function advanceTo(t) {
    fakeNow = t;
    for (const s of scheduled) {
      if (!s.cancelled && s.fireAt <= fakeNow) {
        s.cancelled = true;
        s.cb();
      }
    }
  }

  // (a) Single-click with 3.5px press micro-jitter must NOT emit any EV_ABS while button is held
  canvasListeners.pointerdown({ button: 0, pointerId: 1, clientX: 200, clientY: 150, preventDefault() {} });
  advanceTo(1010);
  canvasListeners.pointermove({ clientX: 203, clientY: 151.5 });
  advanceTo(1035);
  winListeners.pointerup({ button: 0, pointerId: 1, clientX: 203, clientY: 151.5 });
  assert.deepEqual(emitted, [
    [1000, 3, 0, Math.round((200 / 960) * 32767)],
    [1000, 3, 1, Math.round((150 / 540) * 32767)],
    [1000, 1, 0x110, 1],
    [1035, 1, 0x110, 0],
  ]);

  // (b) Double-click with 5px hover drift + 4px press wobble must lock both clicks to identical coords
  emitted.length = 0;
  advanceTo(2000);
  canvasListeners.pointerdown({ button: 0, pointerId: 2, clientX: 480, clientY: 270, preventDefault() {} });
  advanceTo(2030);
  winListeners.pointerup({ button: 0, pointerId: 2, clientX: 482, clientY: 271 });
  advanceTo(2110);
  canvasListeners.pointermove({ clientX: 484, clientY: 273 }); // inside 8px multi-click radius -> suppressed!
  advanceTo(2150);
  canvasListeners.pointerdown({ button: 0, pointerId: 3, clientX: 485, clientY: 273, preventDefault() {} });
  advanceTo(2160);
  canvasListeners.pointermove({ clientX: 488, clientY: 275 }); // < 6px from raw (485,273) -> suppressed!
  advanceTo(2185);
  winListeners.pointerup({ button: 0, pointerId: 3, clientX: 488, clientY: 275 });
  const cxNorm = Math.round((480 / 960) * 32767);
  const cyNorm = Math.round((270 / 540) * 32767);
  assert.deepEqual(emitted, [
    [2000, 3, 0, cxNorm],
    [2000, 3, 1, cyNorm],
    [2000, 1, 0x110, 1],
    [2030, 1, 0x110, 0],
    [2150, 3, 0, cxNorm],
    [2150, 3, 1, cyNorm],
    [2150, 1, 0x110, 1],
    [2185, 1, 0x110, 0],
  ]);

  // (c) 0ms MacBook trackpad tap-to-click paces release at +22ms instead of 0ms coalescing
  emitted.length = 0;
  advanceTo(3000);
  canvasListeners.pointerdown({ button: 0, pointerId: 4, clientX: 100, clientY: 100, preventDefault() {} });
  winListeners.pointerup({ button: 0, pointerId: 4, clientX: 100, clientY: 100 });
  assert.equal(emitted.filter((e) => e[2] === 0x110 && e[3] === 0).length, 0);
  advanceTo(3023);
  assert.equal(emitted.filter((e) => e[2] === 0x110 && e[3] === 0).length, 1);

  // (d) 16:10 fullscreen letterbox mapping (960x600 container displaying 16:9 3840x2160 -> 30px top/bottom bars)
  rect = { left: 0, top: 0, width: 960, height: 600 };
  assert.deepEqual(canvasClientToNorm({ clientX: 480, clientY: 30 }), { normX: Math.round(0.5 * 32767), normY: 0 });
  assert.deepEqual(canvasClientToNorm({ clientX: 480, clientY: 570 }), { normX: Math.round(0.5 * 32767), normY: 32767 });
});

const wasmPath = path.join(ROOT, "dist/unxnu.wasm");
const bundlePath = path.join(ROOT, "dist/rootfs-bundle.json");
const hasBuiltWasm = fs.existsSync(wasmPath) && fs.existsSync(bundlePath);

test("Track A Wasm64 + FEAT_PAuth + Sv48 CoW + Mach IPC boot suite (iPhoneDuo1,1 & VirtualMac2,1)", { skip: !hasBuiltWasm }, async () => {
  const { bootUnXNU } = await import(path.join(ROOT, "cli.mjs"));

  for (const [profileId, expectedModel] of [[0, "iPhoneDuo1,1"], [1, "VirtualMac2,1"]]) {
    let out = "";
    const queue = Buffer.from("uname -a\npactest\nexit\n", "utf8");
    let pos = 0;

    const vm = await bootUnXNU({
      profileId,
      onWrite(chunk) {
        out += chunk.toString("utf8");
      },
      async readChunk(max) {
        if (pos >= queue.length) return new Uint8Array(0);
        const n = Math.min(max, 1, queue.length - pos);
        const slice = queue.subarray(pos, pos + n);
        pos += n;
        return slice;
      },
    });

    const rc = await vm.runPromising();
    const stats = vm.getStats();
    assert.equal(rc, 0);
    assert.match(out, new RegExp(`model=${expectedModel}`));
    assert.match(out, /ALL 5 HARDWARE\/KERNEL SUBSYSTEM TESTS PASSED ON WASM64!/);
    assert.ok(stats.pacSigns > 0n);
    assert.ok(stats.pacAuths > 0n);
    assert.ok(stats.pacFails >= 1n);
    assert.ok(stats.cowFaults >= 1n);
  }
});
