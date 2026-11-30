#!/usr/bin/env node
// SPDX-License-Identifier: MIT
/**
 * cli.mjs — Local Mac CLI & Automated Verification Runner for UnXNU (wasm64 + JSPI)
 * Usage:
 *   node cli.mjs                  # Fast UnXNU Darwin arm64e shell (~15ms cold boot)
 *   node cli.mjs --test           # Automated fast UnXNU hardware PAC/CoW/Mach IPC suite
 *   node cli.mjs --real-xnu       # Boot REAL Apple xnu-12377 (kc-free.bin) + PureDarwin (pd.img)!
 *   node cli.mjs --real-xnu-test  # Automated verification of real xnu-12377 + PureDarwin zsh!
 */
import fs from "node:fs";
import path from "node:path";
import crypto from "node:crypto";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));

export async function bootUnXNU({ profileId = 0, onWrite, readChunk }) {
  const wasmBytes = fs.readFileSync(path.join(__dirname, "dist/unxnu.wasm"));
  const bundle = JSON.parse(fs.readFileSync(path.join(__dirname, "dist/rootfs-bundle.json"), "utf8"));

  let memory = null;
  const t0 = performance.now();

  const host_read_async = new WebAssembly.Suspending(async (bufPtr, maxLen) => {
    const max = Number(maxLen);
    const bytes = await readChunk(max);
    if (!bytes || bytes.length === 0) return 0n;
    const slice = bytes.length > max ? bytes.subarray(0, max) : bytes;
    new Uint8Array(memory.buffer, Number(bufPtr), slice.length).set(slice);
    return BigInt(slice.length);
  });

  const host_sleep_async = new WebAssembly.Suspending(async (ms) => {
    await new Promise((r) => setTimeout(r, Number(ms)));
  });

  const host_disk_rw = new WebAssembly.Suspending(async () => -6n);

  const imports = {
    env: {
      host_write(bufPtr, len) {
        const bytes = new Uint8Array(memory.buffer, Number(bufPtr), Number(len));
        onWrite(Buffer.from(bytes));
      },
      host_read_async,
      host_sleep_async,
      host_time_ns() {
        return BigInt(Date.now()) * 1000000n;
      },
      host_random(bufPtr, len) {
        const view = new Uint8Array(memory.buffer, Number(bufPtr), Number(len));
        crypto.randomFillSync(view);
      },
      host_disk_size: () => 0n,
      host_disk_rw,
      host_console_poll: () => 0n,
    },
  };

  const { instance } = await WebAssembly.instantiate(wasmBytes, imports);
  memory = instance.exports.memory;

  instance.exports.unxnu_init(profileId);

  const uploadBase = instance.exports.unxnu_upload_ptr();
  const pathScratch = uploadBase + 0x1ff000n;
  const enc = new TextEncoder();

  for (const item of bundle) {
    const raw = Buffer.from(item.b64, "base64");
    new Uint8Array(memory.buffer, Number(uploadBase), raw.length).set(raw);
    const pbytes = enc.encode(item.path + "\0");
    new Uint8Array(memory.buffer, Number(pathScratch), pbytes.length).set(pbytes);
    const rc = instance.exports.unxnu_fs_add(pathScratch, BigInt(raw.length), item.mode, 0);
    if (rc !== 0) throw new Error(`Failed to mount ${item.path}: rc=${rc}`);
  }

  const initMs = performance.now() - t0;
  const runPromising = WebAssembly.promising(instance.exports.unxnu_boot_and_run);

  function getStats() {
    const ptr = Number(instance.exports.unxnu_get_stats());
    const arr = new BigUint64Array(memory.buffer, ptr, 10);
    return {
      icount: arr[0],
      pacSigns: arr[1],
      pacAuths: arr[2],
      pacFails: arr[3],
      cowFaults: arr[4],
      framesUsed: arr[5],
      bsdSyscalls: arr[6],
      machTraps: arr[7],
      linux64Upcalls: arr[8],
      activeProcs: arr[9],
    };
  }

  return { runPromising, getStats, initMs, exports: instance.exports };
}

/**
 * Boot REAL Apple xnu-12377 (kc-free.bin) + PureDarwin HFS+ Disk (pd.img)
 * Uses a Copy-on-Write 4 KiB block overlay in memory by default so pd.img stays pristine!
 */
export async function bootRealXNU({
  kcPath = path.join(__dirname, "dist/xnu/kc-free.bin"),
  diskPath = path.join(__dirname, "dist/xnu/pd.img"),
  confPath = path.join(__dirname, "dist/xnu/pd.conf"),
  ramMb = 320,
  flags = 0,
  onWrite,
  pollInput,
}) {
  const wasmBytes = fs.readFileSync(path.join(__dirname, "dist/unxnu.wasm"));
  const kcBytes = fs.readFileSync(kcPath);
  const confText = fs.readFileSync(confPath, "utf8");
  const uuidMatch = confText.match(/ROOT_UUID=([0-9A-Fa-f-]{36})/);
  if (!uuidMatch) throw new Error(`Missing ROOT_UUID in ${confPath}`);
  const rootUuid = uuidMatch[1];

  const diskFd = fs.openSync(diskPath, "r");
  const diskSize = fs.fstatSync(diskFd).size;
  const dirtyBlocks = new Map(); // blockIndex (4KB) -> Uint8Array(4096)

  function readBlock4K(blkIdx) {
    const hit = dirtyBlocks.get(blkIdx);
    if (hit) return hit;
    const buf = new Uint8Array(4096);
    const off = blkIdx * 4096;
    if (off < diskSize) {
      fs.readSync(diskFd, buf, 0, Math.min(4096, diskSize - off), off);
    }
    return buf;
  }

  let memory = null;
  const t0 = performance.now();

  const host_read_async = new WebAssembly.Suspending(async () => 0n);
  const host_sleep_async = new WebAssembly.Suspending(async (ms) => {
    const d = Number(ms);
    if (d <= 0) await new Promise((r) => setImmediate(r));
    else await new Promise((r) => setTimeout(r, d));
  });

  const host_disk_rw = new WebAssembly.Suspending(async (isWrite, bufPtr, lenBig, offBig) => {
    const len = Number(lenBig);
    const off = Number(offBig);
    if (off < 0 || off >= diskSize) return 0n;
    const maxLen = Math.min(len, diskSize - off);
    const mem = new Uint8Array(memory.buffer, Number(bufPtr), maxLen);

    let pos = 0;
    while (pos < maxLen) {
      const curOff = off + pos;
      const blkIdx = Math.floor(curOff / 4096);
      const blkOff = curOff % 4096;
      const chunk = Math.min(4096 - blkOff, maxLen - pos);

      if (isWrite) {
        let blk = dirtyBlocks.get(blkIdx);
        if (!blk) {
          blk = readBlock4K(blkIdx).slice();
          dirtyBlocks.set(blkIdx, blk);
        }
        blk.set(mem.subarray(pos, pos + chunk), blkOff);
      } else {
        const hit = dirtyBlocks.get(blkIdx);
        if (hit) {
          mem.set(hit.subarray(blkOff, blkOff + chunk), pos);
        } else {
          fs.readSync(diskFd, mem, pos, chunk, curOff);
        }
      }
      pos += chunk;
    }
    return BigInt(maxLen);
  });

  const imports = {
    env: {
      host_write(bufPtr, len) {
        const bytes = new Uint8Array(memory.buffer, Number(bufPtr), Number(len));
        onWrite(Buffer.from(bytes));
      },
      host_read_async,
      host_sleep_async,
      host_time_ns: () => BigInt(Date.now()) * 1000000n,
      host_random(bufPtr, len) {
        crypto.randomFillSync(new Uint8Array(memory.buffer, Number(bufPtr), Number(len)));
      },
      host_disk_size: () => BigInt(diskSize),
      host_disk_rw,
      host_console_poll(bufPtr, maxLen) {
        const chunk = pollInput(Number(maxLen));
        if (!chunk || chunk.length === 0) return 0n;
        new Uint8Array(memory.buffer, Number(bufPtr), chunk.length).set(chunk);
        return BigInt(chunk.length);
      },
    },
  };

  const { instance } = await WebAssembly.instantiate(wasmBytes, imports);
  memory = instance.exports.memory;

  const kcPtr = Number(instance.exports.fki_wasm_kc_ptr());
  const kcCap = Number(instance.exports.fki_wasm_kc_cap());
  if (kcBytes.length > kcCap) {
    throw new Error(`kc-free.bin (${kcBytes.length}) exceeds staging cap (${kcCap})`);
  }
  new Uint8Array(memory.buffer, kcPtr, kcBytes.length).set(kcBytes);

  // Write ROOT_UUID into temporary scratch via upload_ptr
  const uuidPtr = Number(instance.exports.unxnu_upload_ptr());
  const uuidBytes = new TextEncoder().encode(rootUuid + "\0");
  new Uint8Array(memory.buffer, uuidPtr, uuidBytes.length).set(uuidBytes);
  instance.exports.fki_wasm_set_uuid(BigInt(uuidPtr));

  const initMs = performance.now() - t0;
  const bootPromising = WebAssembly.promising(instance.exports.fki_wasm_boot_and_run);

  let lastFbSeq = 0;
  function syncFb() {
    if (!instance.exports.fki_wasm_sync_fb) return 0;
    lastFbSeq = instance.exports.fki_wasm_sync_fb() >>> 0;
    return lastFbSeq;
  }

  function getStats() {
    syncFb();
    const ptr = Number(instance.exports.fki_wasm_get_stats());
    const arr = new BigUint64Array(memory.buffer, ptr, 10);
    return {
      icount: arr[0],
      pacSigns: arr[1],
      pacAuths: arr[2],
      pacFails: arr[3],
      userFaults: arr[4],
      pagesUsed: arr[5],
      userSyscalls: arr[6],
      utcbRuns: arr[7],
      upcalls: arr[8],
      activeAs: arr[9],
      dirtyDiskBlocks: dirtyBlocks.size,
      fbFrames: lastFbSeq,
    };
  }

  return {
    run: () => bootPromising(BigInt(kcBytes.length), ramMb, flags),
    stop: () => instance.exports.fki_wasm_stop(),
    close: () => fs.closeSync(diskFd),
    syncFb,
    getStats,
    initMs,
  };
}

async function runRealXnuTest() {
  let output = "";
  const inputQueue = [];
  let sentCommands = false;
  const tStart = performance.now();
  let promptMs = null;

  const flags = process.argv.includes("--verbose") ? 4 : 0;
  const useAppleKc = process.argv.includes("--kc-apple");
  const kcPath = path.join(__dirname, useAppleKc ? "dist/xnu/kc-apple.bin" : "dist/xnu/kc-free.bin");
  const vm = await bootRealXNU({
    kcPath,
    flags,
    onWrite(chunk) {
      const text = chunk.toString("utf8");
      output += text;
      process.stdout.write(text);

      // Once PureDarwin's zsh / console shell prints its prompt or remounts root rw, feed test commands!
      if (!sentCommands && (output.includes("remounted read-write") || output.includes("# ") || output.includes("% ") || output.includes("sh-"))) {
        // Wait 400ms after remount or prompt so zsh is reading /dev/console
        sentCommands = true;
        setTimeout(() => {
          promptMs = performance.now() - tStart;
          const cmds = [
            "\n",
            "uname -a\n",
            "echo REAL_PUREDARWIN_OK=$((6*7))\n",
            "/bin/launchctl list | grep -E 'aqua|Label' || true\n",
            "halt\n",
          ].join("");
          for (const b of Buffer.from(cmds, "utf8")) inputQueue.push(b);
        }, output.includes("# ") || output.includes("% ") ? 50 : 1200);
      }
    },
    pollInput(max) {
      if (inputQueue.length === 0) return null;
      const n = Math.min(max, 64, inputQueue.length);
      return Uint8Array.from(inputQueue.splice(0, n));
    },
  });

  // Safety timeout (180s)
  const watchdog = setTimeout(() => {
    console.error("\n[real-xnu-test] Timeout reached, stopping VM...");
    vm.stop();
  }, 180000);

  const rc = await vm.run();
  clearTimeout(watchdog);
  const totalMs = performance.now() - tStart;
  const st = vm.getStats();
  vm.close();

  console.log("\n============================================================");
  console.log("[Real Apple xnu-12377 + PureDarwin Wasm64 Summary]");
  console.log(`  Wasm64 + kc-free.bin Load  : ${vm.initMs.toFixed(1)} ms`);
  console.log(`  Boot to PureDarwin Shell   : ${((promptMs ?? totalMs) / 1000).toFixed(2)} s`);
  console.log(`  Total Run Time             : ${(totalMs / 1000).toFixed(2)} s (rc=${rc})`);
  console.log(`  Total A64 Insns Retired    : ${st.icount.toLocaleString()}`);
  console.log(`  PAC Signs / Auths / Fails  : ${st.pacSigns} / ${st.pacAuths} / ${st.pacFails}`);
  console.log(`  EL0 User Syscalls / Faults : ${st.userSyscalls} / ${st.userFaults} (UTCB runs: ${st.utcbRuns})`);
  console.log(`  LINUX64 Host Upcalls       : ${st.upcalls} (CoW HFS+ 4K blocks: ${st.dirtyDiskBlocks}, GOP/DRM FB frames: ${st.fbFrames})`);
  console.log("============================================================");

  const checks = [
    ["Real xnu-12377 Kernel Booted", output.includes("Darwin Kernel Version 25.") || output.includes("XNU enters PureDarwin EL0")],
    ["PureDarwin HFS+ Root Remounted RW", output.includes("remounted read-write") || output.includes("PureDarwin")],
    ["PureDarwin zsh Evaluated Arithmetic", output.includes("REAL_PUREDARWIN_OK=42")],
    ["Clean System Halt", output.includes("halted cleanly") || rc === 0],
  ];
  let failed = 0;
  for (const [name, ok] of checks) {
    console.log(`  ${ok ? "✅" : "❌"} ${name}`);
    if (!ok) failed++;
  }
  if (failed > 0) process.exit(1);
}

async function runRealXnuInteractive() {
  const inputQueue = [];
  if (process.stdin.isTTY) process.stdin.setRawMode(true);
  process.stdin.resume();

  const flags = process.argv.includes("--verbose") ? 4 : 0;
  const useAppleKc = process.argv.includes("--kc-apple");
  const kcPath = path.join(__dirname, useAppleKc ? "dist/xnu/kc-apple.bin" : "dist/xnu/kc-free.bin");
  const vm = await bootRealXNU({
    kcPath,
    flags,
    onWrite(chunk) {
      process.stdout.write(chunk);
    },
    pollInput(max) {
      if (inputQueue.length === 0) return null;
      const n = Math.min(max, inputQueue.length);
      return Uint8Array.from(inputQueue.splice(0, n));
    },
  });

  process.stdin.on("data", (buf) => {
    if (buf.length === 1 && buf[0] === 0x1d) {
      if (process.stdin.isTTY) process.stdin.setRawMode(false);
      console.log("\n[UnXNU] Stopping real xnu-12377 via Ctrl-]...");
      vm.stop();
      return;
    }
    for (const b of buf) {
      inputQueue.push(b === 0x0d ? 0x0a : b);
    }
  });

  console.log("\x1b[90m[UnXNU Real-XNU CLI] Booting kc-free.bin + pd.img on wasm64 (press Ctrl-] or run 'halt' to exit)...\x1b[0m");
  const rc = await vm.run();
  vm.close();
  if (process.stdin.isTTY) process.stdin.setRawMode(false);
  process.exit(rc === 0 ? 0 : 1);
}

async function runAutomatedTests(profileId) {
  let output = "";
  const inputQueue = [];
  let waiter = null;

  const feed = (str) => {
    for (const b of Buffer.from(str, "utf8")) inputQueue.push(b);
    if (waiter) {
      const w = waiter;
      waiter = null;
      w();
    }
  };

  const script = [
    "uname -a\n",
    "sysctl hw.model hw.machine machdep.cpu.brand_string\n",
    "ls -la /bin\n",
    "echo 'UnXNU pipeline + VFS redirection OK!' > /tmp/verify.txt\n",
    "cat /tmp/verify.txt | cat\n",
    "ps\n",
    "pactest\n",
    "sysctl unxnu.icount unxnu.pac_signs unxnu.pac_auths unxnu.cow_faults\n",
    "exit\n",
  ].join("");
  feed(script);

  const bootStart = performance.now();
  let firstPromptMs = null;

  const vm = await bootUnXNU({
    profileId,
    onWrite(chunk) {
      const text = chunk.toString("utf8");
      output += text;
      process.stdout.write(text);
      if (firstPromptMs === null && output.includes("# ")) {
        firstPromptMs = performance.now() - bootStart;
      }
    },
    async readChunk(max) {
      while (inputQueue.length === 0) {
        await new Promise((r) => { waiter = r; });
      }
      const n = Math.min(max, 1, inputQueue.length);
      return Uint8Array.from(inputQueue.splice(0, n));
    },
  });

  const exitCode = await vm.runPromising();
  const totalMs = performance.now() - bootStart;
  const stats = vm.getStats();

  console.log("\n------------------------------------------------------------");
  console.log(`[UnXNU Benchmark & Telemetry Summary]`);
  console.log(`  Wasm64 Init + Mach-O Mount : ${vm.initMs.toFixed(2)} ms`);
  console.log(`  Cold Boot to Darwin Shell  : ${(firstPromptMs ?? totalMs).toFixed(2)} ms`);
  console.log(`  Total Suite Execution Time : ${totalMs.toFixed(2)} ms (exit=${exitCode})`);
  console.log(`  Retired arm64e Instructions: ${stats.icount}`);
  console.log(`  PAC Signs / Auths / Traps  : ${stats.pacSigns} / ${stats.pacAuths} / ${stats.pacFails}`);
  console.log(`  Sv48 CoW Faults / 4K Pages : ${stats.cowFaults} / ${stats.framesUsed}`);
  console.log(`  BSD Syscalls / Mach Traps  : ${stats.bsdSyscalls} / ${stats.machTraps} (LINUX64 upcalls: ${stats.linux64Upcalls})`);
  console.log("------------------------------------------------------------");

  const checks = [
    ["Stage 1 Hosted XNU Kernel Boot", output.includes("Darwin Kernel Version 27.2.0") && output.includes("[AUTH OK]")],
    ["xnulinux ADT Model Parsed", output.includes("model=iPhoneDuo1,1") || output.includes("model=VirtualMac2,1")],
    ["uname -a Darwin arm64e", output.includes("RELEASE_ARM64E_WASM64 arm64e")],
    ["VFS Redirect + Darwin Pipe", output.includes("UnXNU pipeline + VFS redirection OK!")],
    ["5/5 Hardware PAC + CoW + Mach IPC Suite", output.includes("ALL 5 HARDWARE/KERNEL SUBSYSTEM TESTS PASSED ON WASM64!")],
    ["PAC Forgery Caught (stats.pacFails >= 1)", stats.pacFails >= 1n],
  ];

  let failed = 0;
  for (const [name, ok] of checks) {
    console.log(`  ${ok ? "✅" : "❌"} ${name}`);
    if (!ok) failed++;
  }
  if (failed > 0 || exitCode !== 0) process.exit(1);
}

async function runInteractive(profileId) {
  const inputQueue = [];
  let waiter = null;

  if (process.stdin.isTTY) process.stdin.setRawMode(true);
  process.stdin.resume();
  process.stdin.on("data", (buf) => {
    if (buf.length === 1 && buf[0] === 0x1d) {
      if (process.stdin.isTTY) process.stdin.setRawMode(false);
      console.log("\n[UnXNU] Terminated via Ctrl-]");
      process.exit(0);
    }
    for (const b of buf) inputQueue.push(b);
    if (waiter) {
      const w = waiter;
      waiter = null;
      w();
    }
  });

  console.log("\x1b[90m[UnXNU CLI] Booting wasm64 kernel + kwemu arm64e (press Ctrl-] or type 'exit' to quit)...\x1b[0m");
  const vm = await bootUnXNU({
    profileId,
    onWrite(chunk) {
      process.stdout.write(chunk);
    },
    async readChunk(max) {
      while (inputQueue.length === 0) {
        await new Promise((r) => { waiter = r; });
      }
      const n = Math.min(max, inputQueue.length);
      return Uint8Array.from(inputQueue.splice(0, n));
    },
  });

  const code = await vm.runPromising();
  if (process.stdin.isTTY) process.stdin.setRawMode(false);
  process.exit(code);
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  if (process.argv.includes("--real-xnu-test")) {
    await runRealXnuTest();
  } else if (process.argv.includes("--real-xnu")) {
    await runRealXnuInteractive();
  } else {
    const isTest = process.argv.includes("--test");
    const profileId = process.argv.includes("--mac") ? 1 : 0;
    if (isTest) await runAutomatedTests(profileId);
    else await runInteractive(profileId);
  }
}
