// SPDX-License-Identifier: MIT
/**
 * xnu-worker.mjs — Dedicated Web Worker for Real Apple xnu-12377 (kc-free.bin / IPSW kc-apple.bin) + PureDarwin
 * Streams live 960x600 GOP / XnuDisplay / XnuDrm RGBA frames & serial console at 60 FPS!
 */

let inputQueue = [];
let sleepWake = null;
let instanceRef = null;
let memoryRef = null;
let lastFbSeq = 0;

function wakeSleep() {
  if (sleepWake) {
    const w = sleepWake;
    sleepWake = null;
    w();
  }
}

self.onmessage = async (ev) => {
  const msg = ev.data;
  if (msg.type === "input") {
    for (const b of msg.bytes) inputQueue.push(b);
    wakeSleep();
    return;
  }
  if (msg.type === "xnu_input") {
    if (instanceRef && instanceRef.exports.fki_wasm_push_input) {
      instanceRef.exports.fki_wasm_push_input(msg.evType >>> 0, msg.code >>> 0, msg.value | 0);
      wakeSleep();
    }
    return;
  }
  if (msg.type === "boot") {
    try {
      await runRealXnuWorker(
        msg.modelName || "iPhoneDuo1,1",
        msg.ramMb || 320,
        msg.flags ?? 4,
        Boolean(msg.useAppleKc)
      );
    } catch (err) {
      self.postMessage({
        type: "write",
        text: `\r\n\x1b[31;1m[xnu-worker error] ${err?.stack || err}\x1b[0m\r\n`,
      });
    }
  }
};

async function runRealXnuWorker(modelName, ramMb, flags, useAppleKc) {
  const t0 = performance.now();
  lastFbSeq = 0;
  const kcLabel = useAppleKc ? "IPSW kc-apple.bin (72 Apple Kexts)" : "kc-free.bin";
  const kcUrl   = useAppleKc ? "/dist/xnu/kc-apple.bin" : "/dist/xnu/kc-free.bin";

  self.postMessage({
    type: "write",
    text: `\x1b[36;1m[UnXNU Worker] Checking Real XNU 12377 (${kcLabel}) & PureDarwin HFS+ (pd.img)…\x1b[0m\n`,
  });

  const stResp = await fetch("/api/xnu-status");
  const stInfo = await stResp.json();
  const okReady = useAppleKc ? stInfo.kcAppleReady : stInfo.ready;
  if (!okReady) {
    self.postMessage({ type: "status", badge: "Building Images…", ok: false });
    self.postMessage({
      type: "write",
      text: `\x1b[33m[UnXNU Worker] ${kcLabel} / pd.img not ready yet on server.\x1b[0m\n`,
    });
    return;
  }

  const kcBytesExpected = useAppleKc ? stInfo.kcAppleSize : stInfo.kcSize;
  self.postMessage({
    type: "write",
    text: `\x1b[90mLoading ${kcLabel} (${(kcBytesExpected / 1048576).toFixed(1)} MiB) + mounting pd.img (${(stInfo.diskSize / 1048576).toFixed(0)} MiB via HTTP Range CoW)…\x1b[0m\n`,
  });

  const [wasmResp, kcResp] = await Promise.all([
    fetch("/dist/unxnu.wasm"),
    fetch(kcUrl),
  ]);
  const [wasmBytes, kcBuf] = await Promise.all([
    wasmResp.arrayBuffer(),
    kcResp.arrayBuffer(),
  ]);

  const diskSize = stInfo.diskSize;
  const CHUNK_SIZE = 512 * 1024;
  const cleanChunks = new Map();
  const dirtyBlocks = new Map();

  async function ensureChunk(chunkIdx) {
    const hit = cleanChunks.get(chunkIdx);
    if (hit) return hit;
    const start = chunkIdx * CHUNK_SIZE;
    const end = Math.min(diskSize - 1, start + CHUNK_SIZE - 1);
    const resp = await fetch("/dist/xnu/pd.img", {
      headers: { Range: `bytes=${start}-${end}` },
    });
    const bytes = new Uint8Array(await resp.arrayBuffer());
    cleanChunks.set(chunkIdx, bytes);
    return bytes;
  }

  let memory = null;
  let bootRecorded = false;
  let outBuf = "";
  let lastPostMs = 0;
  const dec = new TextDecoder();
  const enc = new TextEncoder();

  function flushStatsAndText(force = false) {
    const now = performance.now();
    if (!force && now - lastPostMs < 30 && outBuf.length < 4096) return;
    lastPostMs = now;

    let stats = null;
    if (memory && instanceRef) {
      const sPtr = Number(instanceRef.exports.fki_wasm_get_stats());
      const s = new BigUint64Array(memory.buffer, sPtr, 10);
      stats = [
        s[0].toString(),
        s[1].toString(),
        s[2].toString(),
        s[3].toString(),
        s[4].toString(),
        s[5].toString(),
        s[6].toString(),
        s[7].toString(),
        s[8].toString(),
        s[9].toString(),
      ];

      if (instanceRef.exports.fki_wasm_sync_fb) {
        const seq = instanceRef.exports.fki_wasm_sync_fb() >>> 0;
        if (seq !== lastFbSeq) {
          lastFbSeq = seq;
          const fbPtr = Number(instanceRef.exports.fki_wasm_fb_ptr());
          const w = instanceRef.exports.fki_wasm_fb_width();
          const h = instanceRef.exports.fki_wasm_fb_height();
          const copy = new Uint8ClampedArray(memory.buffer, fbPtr, w * h * 4).slice();
          self.postMessage({ type: "frame", seq, w, h, pixels: copy.buffer }, [copy.buffer]);
        }
      }
    }

    if (outBuf.length > 0 || stats) {
      self.postMessage({ type: "tick", text: outBuf, stats });
      outBuf = "";
    }
  }

  const host_read_async = new WebAssembly.Suspending(async () => 0n);
  const host_sleep_async = new WebAssembly.Suspending(async (ms) => {
    flushStatsAndText(true);
    const delay = Number(ms);
    if (delay <= 0) {
      await new Promise((r) => setTimeout(r, 0));
      return;
    }
    await new Promise((resolve) => {
      const timer = setTimeout(() => {
        if (sleepWake === wake) sleepWake = null;
        resolve();
      }, Math.min(delay, 40));
      const wake = () => {
        clearTimeout(timer);
        resolve();
      };
      sleepWake = wake;
    });
  });

  const host_disk_rw = new WebAssembly.Suspending(async (isWrite, bufPtr, lenBig, offBig) => {
    const len = Number(lenBig);
    const off = Number(offBig);
    if (off < 0 || off >= diskSize) return 0n;
    const maxLen = Math.min(len, diskSize - off);

    const firstChunk = Math.floor(off / CHUNK_SIZE);
    const lastChunk = Math.floor((off + maxLen - 1) / CHUNK_SIZE);
    const pending = [];
    for (let c = firstChunk; c <= lastChunk; c++) {
      if (!cleanChunks.has(c)) pending.push(ensureChunk(c));
    }
    if (pending.length) await Promise.all(pending);

    const mem = new Uint8Array(memory.buffer, Number(bufPtr), maxLen);
    let pos = 0;
    while (pos < maxLen) {
      const curOff = off + pos;
      const blkIdx = Math.floor(curOff / 4096);
      const blkOff = curOff % 4096;
      const step = Math.min(4096 - blkOff, maxLen - pos);
      const cIdx = Math.floor(curOff / CHUNK_SIZE);
      const cOff = curOff % CHUNK_SIZE;
      const backing = cleanChunks.get(cIdx);

      if (isWrite) {
        let blk = dirtyBlocks.get(blkIdx);
        if (!blk) {
          blk = new Uint8Array(4096);
          const blkStartInChunk = Math.floor((blkIdx * 4096) % CHUNK_SIZE);
          const avail = Math.min(4096, backing.length - blkStartInChunk);
          if (avail > 0) blk.set(backing.subarray(blkStartInChunk, blkStartInChunk + avail));
          dirtyBlocks.set(blkIdx, blk);
        }
        blk.set(mem.subarray(pos, pos + step), blkOff);
      } else {
        const hit = dirtyBlocks.get(blkIdx);
        if (hit) {
          mem.set(hit.subarray(blkOff, blkOff + step), pos);
        } else {
          mem.set(backing.subarray(cOff, cOff + step), pos);
        }
      }
      pos += step;
    }
    return BigInt(maxLen);
  });

  const { instance } = await WebAssembly.instantiate(wasmBytes, {
    env: {
      host_write(bufPtr, len) {
        const bytes = new Uint8Array(memory.buffer, Number(bufPtr), Number(len));
        const text = dec.decode(bytes, { stream: true });
        outBuf += text;
        if (!bootRecorded && (outBuf.includes("exec /bin/zsh") || outBuf.includes("remounted read-write") || text.includes("# "))) {
          bootRecorded = true;
          const bootSec = ((performance.now() - t0) / 1000).toFixed(2);
          self.postMessage({
            type: "booted",
            bootText: `${bootSec} s`,
            badge: useAppleKc ? "IPSW kc-apple + GUI Active" : "PureDarwin Active",
          });
        }
        flushStatsAndText(false);
      },
      host_read_async,
      host_sleep_async,
      host_time_ns: () => BigInt(Date.now()) * 1000000n,
      host_random(bufPtr, len) {
        crypto.getRandomValues(new Uint8Array(memory.buffer, Number(bufPtr), Number(len)));
      },
      host_disk_size: () => BigInt(diskSize),
      host_disk_rw,
      host_console_poll(bufPtr, maxLen) {
        if (inputQueue.length === 0) return 0n;
        const n = Math.min(Number(maxLen), 64, inputQueue.length);
        const chunk = inputQueue.splice(0, n);
        new Uint8Array(memory.buffer, Number(bufPtr), n).set(chunk);
        return BigInt(n);
      },
    },
  });

  instanceRef = instance;
  memory = instance.exports.memory;
  memoryRef = memory;

  const kcPtr = Number(instance.exports.fki_wasm_kc_ptr());
  new Uint8Array(memory.buffer, kcPtr, kcBuf.byteLength).set(new Uint8Array(kcBuf));

  const uuidPtr = Number(instance.exports.unxnu_upload_ptr());
  const uuidBytes = enc.encode(stInfo.rootUuid + "\0");
  new Uint8Array(memory.buffer, uuidPtr, uuidBytes.length).set(uuidBytes);
  instance.exports.fki_wasm_set_uuid(BigInt(uuidPtr));
  instance.exports.fki_wasm_set_model(modelName === "VirtualMac2,1" ? 1 : 0);

  self.postMessage({
    type: "status",
    badge: useAppleKc ? "Booting IPSW kc-apple…" : "Booting XNU 12377…",
    ok: false,
  });

  const runPromising = WebAssembly.promising(instance.exports.fki_wasm_boot_and_run);
  const code = await runPromising(BigInt(kcBuf.byteLength), ramMb, flags);
  flushStatsAndText(true);
  self.postMessage({ type: "halted", code });
}
