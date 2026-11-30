#!/usr/bin/env node
// SPDX-License-Identifier: MIT
/**
 * server.mjs — Zero-dependency HTTP server for UnXNU Browser Demo
 * Serves web/index.html + dist/unxnu.wasm + dist/rootfs-bundle.json + dist/xnu/{kc-free.bin,pd.img,pd.json}
 * with COOP/COEP headers and full HTTP Range (206 Partial Content) block streaming for pd.img!
 */
import http from "node:http";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const PORT = Number(process.env.PORT || 8787);

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".mjs": "text/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".wasm": "application/wasm",
  ".bin": "application/octet-stream",
  ".img": "application/octet-stream",
};

const BASE_HEADERS = {
  "Cross-Origin-Opener-Policy": "same-origin",
  "Cross-Origin-Embedder-Policy": "require-corp",
  "Accept-Ranges": "bytes",
  "Cache-Control": "no-store",
};

let cachedNativeFrame = { seq: 0, w: 960, h: 600, bytes: null };
const standaloneAgent = new http.Agent({ keepAlive: true, maxSockets: 8 });
const STANDALONE_STREAM_PORT = Number(process.env.STANDALONE_STREAM_PORT || 8788);

function proxyStandalone(method, upstreamPath, bodyBuf, timeoutMs = 1500) {
  return new Promise((resolve, reject) => {
    const reqUp = http.request(
      {
        hostname: "127.0.0.1",
        port: STANDALONE_STREAM_PORT,
        path: upstreamPath,
        method,
        agent: standaloneAgent,
        headers: bodyBuf ? { "Content-Length": bodyBuf.length } : {},
        timeout: timeoutMs,
      },
      (resUp) => {
        const chunks = [];
        resUp.on("data", (c) => chunks.push(c));
        resUp.on("end", () => resolve({ statusCode: resUp.statusCode || 500, headers: resUp.headers, body: Buffer.concat(chunks) }));
      }
    );
    reqUp.on("timeout", () => { reqUp.destroy(new Error("timeout")); });
    reqUp.on("error", reject);
    if (bodyBuf && bodyBuf.length > 0) reqUp.write(bodyBuf);
    reqUp.end();
  });
}

const server = http.createServer((req, res) => {
  const [urlPath, rawQuery = ""] = (req.url || "/").split("?");
  const qs = new URLSearchParams(rawQuery);
  const liveDir = path.join(__dirname, "dist/native-live");

  if (urlPath === "/api/native-xnu/status") {
    const logOffReq = Math.max(0, Number(qs.get("log_off") || 0));
    proxyStandalone("GET", `/status?log_since=${logOffReq}`, null, 900)
      .then((up) => {
        if (up.statusCode === 200) {
          res.writeHead(200, { ...BASE_HEADERS, "Content-Type": "application/json; charset=utf-8" });
          res.end(up.body);
          return;
        }
        throw new Error("bad upstream status");
      })
      .catch(() => {
        const stPath = path.join(liveDir, "status.json");
        const logPath = path.join(liveDir, "dmesg.log");
        let info = { ok: false, running: false };
        try {
          if (fs.existsSync(stPath)) info = JSON.parse(fs.readFileSync(stPath, "utf8"));
        } catch {}
        let logOff = logOffReq;
        let logDelta = "";
        try {
          if (fs.existsSync(logPath)) {
            const st = fs.statSync(logPath);
            if (st.size < logOff) logOff = 0;
            if (st.size > logOff) {
              const take = Math.min(65536, st.size - logOff);
              const buf = Buffer.alloc(take);
              const fd = fs.openSync(logPath, "r");
              const n = fs.readSync(fd, buf, 0, take, logOff);
              fs.closeSync(fd);
              logOff += n;
              logDelta = buf.subarray(0, n).toString("utf8");
            }
          }
        } catch {}
        res.writeHead(200, { ...BASE_HEADERS, "Content-Type": "application/json; charset=utf-8" });
        res.end(JSON.stringify({ ...info, logOff, logDelta }));
      });
    return;
  }

  if (urlPath === "/api/native-xnu/frame") {
    const since = Number(qs.get("since") || 0);
    const fmt = qs.get("fmt") || "";
    const wait = Number(qs.get("wait") || 0);
    const upQuery = `/frame?since=${since}${fmt ? `&fmt=${encodeURIComponent(fmt)}` : ""}${wait > 0 ? `&wait=${wait}` : ""}`;
    proxyStandalone("GET", upQuery, null, 4000)
      .then((up) => {
        if (up.statusCode === 204) {
          res.writeHead(204, BASE_HEADERS);
          res.end();
          return;
        }
        if (up.statusCode === 200) {
          res.writeHead(200, {
            ...BASE_HEADERS,
            "Content-Type": "application/octet-stream",
            "Content-Length": up.body.length,
            "X-FB-Seq": String(up.headers["x-fb-seq"] || "1"),
            "X-FB-Width": String(up.headers["x-fb-width"] || "3840"),
            "X-FB-Height": String(up.headers["x-fb-height"] || "2160"),
            "X-FB-Hz": String(up.headers["x-fb-hz"] || "0"),
            "X-FB-Format": String(up.headers["x-fb-format"] || "rgba"),
          });
          res.end(up.body);
          return;
        }
        throw new Error("bad frame status");
      })
      .catch(() => {
        const metaPath = path.join(liveDir, "frame.json");
        const rgbaPath = path.join(liveDir, "frame.rgba");
        try {
          if (fs.existsSync(metaPath) && fs.existsSync(rgbaPath)) {
            const meta = JSON.parse(fs.readFileSync(metaPath, "utf8"));
            const w = Number(meta.w || 960);
            const h = Number(meta.h || 600);
            if (meta.seq && meta.seq !== cachedNativeFrame.seq) {
              const bytes = fs.readFileSync(rgbaPath);
              if (bytes.length === w * h * 4) cachedNativeFrame = { seq: Number(meta.seq), w, h, bytes };
            }
          }
        } catch {}
        if (!cachedNativeFrame.bytes || cachedNativeFrame.seq === since) {
          res.writeHead(204, BASE_HEADERS);
          res.end();
          return;
        }
        res.writeHead(200, {
          ...BASE_HEADERS,
          "Content-Type": "application/octet-stream",
          "Content-Length": cachedNativeFrame.bytes.length,
          "X-FB-Seq": String(cachedNativeFrame.seq),
          "X-FB-Width": String(cachedNativeFrame.w),
          "X-FB-Height": String(cachedNativeFrame.h),
        });
        res.end(cachedNativeFrame.bytes);
      });
    return;
  }

  if (req.method === "POST" && (urlPath === "/api/native-xnu/input" || urlPath === "/api/native-xnu/console")) {
    const chunks = [];
    req.on("data", (c) => chunks.push(c));
    req.on("end", () => {
      const body = Buffer.concat(chunks);
      const isInput = urlPath.endsWith("/input");
      proxyStandalone("POST", isInput ? "/input" : "/console", body, 800)
        .catch(() => {
          try {
            fs.mkdirSync(liveDir, { recursive: true });
            const dst = path.join(liveDir, isInput ? "input.in" : "console.in");
            if (body.length > 0) fs.appendFileSync(dst, body);
          } catch {}
        })
        .finally(() => {
          res.writeHead(204, BASE_HEADERS);
          res.end();
        });
    });
    return;
  }

  if (urlPath === "/api/xnu-status") {
    const kcPath = path.join(__dirname, "dist/xnu/kc-free.bin");
    const kcApplePath = path.join(__dirname, "dist/xnu/kc-apple.bin");
    const pdPath = path.join(__dirname, "dist/xnu/pd.img");
    const confPath = path.join(__dirname, "dist/xnu/pd.conf");
    let rootUuid = "";
    if (fs.existsSync(confPath)) {
      const m = fs.readFileSync(confPath, "utf8").match(/ROOT_UUID=([0-9A-Fa-f-]{36})/);
      if (m) rootUuid = m[1];
    }
    const status = {
      ready: fs.existsSync(kcPath) && fs.existsSync(pdPath) && rootUuid.length === 36,
      kcAppleReady: fs.existsSync(kcApplePath) && fs.existsSync(pdPath) && rootUuid.length === 36,
      kcSize: fs.existsSync(kcPath) ? fs.statSync(kcPath).size : 0,
      kcAppleSize: fs.existsSync(kcApplePath) ? fs.statSync(kcApplePath).size : 0,
      diskSize: fs.existsSync(pdPath) ? fs.statSync(pdPath).size : 0,
      rootUuid,
    };
    res.writeHead(200, { ...BASE_HEADERS, "Content-Type": "application/json; charset=utf-8" });
    res.end(JSON.stringify(status));
    return;
  }

  let filePath;
  if (urlPath === "/" || urlPath === "/index.html") {
    filePath = path.join(__dirname, "web/index.html");
  } else if (urlPath.startsWith("/dist/")) {
    filePath = path.join(__dirname, urlPath.slice(1));
  } else {
    filePath = path.join(__dirname, "web", urlPath.slice(1));
  }

  const resolved = path.resolve(filePath);
  if (!resolved.startsWith(__dirname)) {
    res.writeHead(403, BASE_HEADERS);
    res.end("Forbidden");
    return;
  }

  if (!fs.existsSync(resolved) || fs.statSync(resolved).isDirectory()) {
    res.writeHead(404, BASE_HEADERS);
    res.end("Not Found");
    return;
  }

  const stat = fs.statSync(resolved);
  const ext = path.extname(resolved);
  const contentType = MIME[ext] || "application/octet-stream";

  if (req.method === "HEAD") {
    res.writeHead(200, {
      ...BASE_HEADERS,
      "Content-Type": contentType,
      "Content-Length": stat.size,
    });
    res.end();
    return;
  }

  const range = req.headers.range;
  if (range) {
    const m = /^bytes=(\d+)-(\d*)$/.exec(range);
    if (!m) {
      res.writeHead(416, { ...BASE_HEADERS, "Content-Range": `bytes */${stat.size}` });
      res.end();
      return;
    }
    const start = Number(m[1]);
    const end = m[2] ? Math.min(Number(m[2]), stat.size - 1) : stat.size - 1;
    if (start >= stat.size || start > end) {
      res.writeHead(416, { ...BASE_HEADERS, "Content-Range": `bytes */${stat.size}` });
      res.end();
      return;
    }
    res.writeHead(206, {
      ...BASE_HEADERS,
      "Content-Type": contentType,
      "Content-Range": `bytes ${start}-${end}/${stat.size}`,
      "Content-Length": end - start + 1,
    });
    fs.createReadStream(resolved, { start, end }).pipe(res);
    return;
  }

  res.writeHead(200, {
    ...BASE_HEADERS,
    "Content-Type": contentType,
    "Content-Length": stat.size,
  });
  fs.createReadStream(resolved).pipe(res);
});

server.listen(PORT, "127.0.0.1", () => {
  const addr = server.address();
  const actualPort = typeof addr === "object" && addr ? addr.port : PORT;
  console.log(`UnXNU Browser Lab running at http://127.0.0.1:${actualPort}/`);
});
