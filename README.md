# UnXNU Workbench

**Dual-Track XNU / Darwin `arm64e` Interoperability & GPU Virtualization Research Workbench**

UnXNU pairs two complementary execution tracks behind a single zero-dependency Web Console (`server.mjs` + `web/index.html`):

1. **Track A · In-Browser `Wasm64` Sandbox (`unkernel` `kwemu`)**
   Runs `arm64e` Mach-O kernels and Darwin/PureDarwin userland directly inside WebAssembly Memory64 + JSPI, extending [`pithings/unkernel`](https://github.com/pithings/unkernel) with **ARMv8.3-A Pointer Authentication (`FEAT_PAuth`)** and **`TTBR1` `Sv48` copy-on-write page tables**. Zero host hypervisor or Apple hardware required.
2. **Track B · Native Apple Silicon `krunkit` + `xnulinux` + Dual-Backend GPU (`4K@120Hz`)**
   Builds on [`AFK-surf/xnulinux`](https://github.com/AFK-surf/xnulinux) (`fki.ko` + `xnu.ko`) inside a standalone `krunkit` VM (no Tart dependency), routing interactive `WindowServer` Liquid Glass compositing over `metal2vulkan` -> **Virtio-GPU Venus** -> host Apple Silicon Metal GPU at **`3840×2160 @ 120Hz` (2× Retina HiDPI)**, streamed to the browser via an ARM64 NEON `64×64` dirty-tile delta protocol (`UXF2`).

---

## Key Research Contributions & Patches

All upstream modifications are maintained as clean, auditable patch series in [`patches/`](patches/) against pinned Git submodules:

| Patch | Upstream Target | License | Technical Summary |
| :--- | :--- | :--- | :--- |
| [`01-unkernel-arm64e-pac-sv48.patch`](patches/01-unkernel-arm64e-pac-sv48.patch) | `pithings/unkernel` | `GPL-2.0` | Adds deterministic SplitMix64 `FEAT_PAuth` signing/authentication (`PACIA`/`AUTIA`/`PACDA`/`AUTDA`/`XPACI`/`RETAA`/`BLRAA`) in VA bits `[54:48]` and dual `TTBR0`/`TTBR1` `Sv48` translation for `arm64e` XNU Mach-O execution in `wasm64`. |
| [`02-xnulinux-venus-dual-gpu-4k120.patch`](patches/02-xnulinux-venus-dual-gpu-4k120.patch) | `AFK-surf/xnulinux` | Subdir-scoped (`GPL-2.0` / `APSL-2.0` / `MIT`) | **Dual-Track Guest Metal Routing**: Keeps `WindowServer` and interactive GUI apps on hardware `Venus` while isolating `iconservicesagent` & `com.apple.dock.extra` on CPU `lavapipe` to bypass MoltenVK's `[[raster_order_group(0)]]` (`InterlockedBoundBuffersUnordered`) `8×4` SIMD comb-stripe defect and prevent `IOGPU` `InnocentVictim` resets. Also fixes `libxnudrm` lockless fence `sync_fd` reclamation and eliminates idle `xnu.ko` 4K framebuffer writes. |
| [`03-virglrenderer-macos-venus-multiring-moltenvk.patch`](patches/03-virglrenderer-macos-venus-multiring-moltenvk.patch) | `virglrenderer` | `MIT` | Fixes multi-ring `object_table` & `dev->objects` data races under concurrent `vkr-ring` threads (`ctx->object_mutex`), prevents `gpu worker` deadlocks in `vkr_context_wait_ring_seqno`, stops `vkr-queue` threads prior to `vkDeviceWaitIdle`, and guards against MoltenVK `MVKCommandEncoder::finishQueries()` async `IOGPUNotificationQueue` UAFs on lost `VkDevice` teardown. |

---

## Repository Layout

```text
.
├── web/                  # Dual-track Web Workbench (OKLCH dark UI, UXF2 4K@120Hz blitter, evdev input)
├── server.mjs            # Zero-dependency COOP/COEP HTTP & UXF2 stream proxy (:8787)
├── cli.mjs               # Headless Node.js Wasm64 runner & test harness
├── src/                  # Wasm64 XNU personality kernel & FKI_CAP_EL0 host (GPL-2.0-or-later)
├── guest/                # Clean-room arm64e Mach-O test userland & framebuffer demo (MIT)
├── scripts/              # Submodule patcher, ARM64 NEON UXF2 encoder (fb_fast.c), native-streamd.py
├── patches/              # Standalone diff series against unkernel, xnulinux, and virglrenderer
├── run-standalone.sh     # Tart-free krunkit + gvproxy + Virtio-GPU Venus launcher
├── unkernel/             # Git submodule: pithings/unkernel
└── xnulinux/             # Git submodule: AFK-surf/xnulinux
```

---

## Quickstart

### 1. Clone & Apply Research Patches

```bash
git clone --recurse-submodules https://github.com/0xJacky/unxnu.git
cd unxnu
./scripts/apply-patches.sh
```

### 2. Track A · In-Browser `Wasm64` Sandbox

Requires Zig `0.16`, Homebrew `llvm` (`clang` + `wasm-ld`), Xcode Command Line Tools (`clang -arch arm64e`), and Node.js `22+`:

```bash
ZIG=/path/to/zig ./build.sh
node server.mjs
# Open http://127.0.0.1:8787/?target=256 in Chrome / Edge (WebAssembly Memory64 + JSPI)
```

### 3. Track B · Native `4K@120Hz` Virtio-GPU Venus (BYO-IPSW on Apple Silicon Mac)

Follow [`xnulinux/docs/hosted-service.md`](xnulinux/docs/hosted-service.md) to build your own hosted disk image locally from an official Apple IPSW on your Mac, compile `scripts/fb_fast.c` -> `/opt/xnulinux/libfb_fast.so` with `scripts/native-streamd.py` inside your Linux VM, and launch:

```bash
./run-standalone.sh
# In another terminal:
node server.mjs
# Open http://127.0.0.1:8787/ (auto-detects Track B at 3840x2160@120Hz)
```

---

## Legal & Compliance Notice

* **Zero Proprietary Blobs**: This repository distributes **source code and build scripts only**. No Apple Inc. firmware, IPSWs, kernelcaches (`kc-apple.bin`), trustcaches, or macOS disk images are stored, cached, or distributed here (enforced by [`.gitignore`](.gitignore) and [`.github/workflows/compliance.yml`](.github/workflows/compliance.yml)).
* **Apple macOS SLA**: Running Apple's macOS userland in Track B requires Apple-branded hardware already running macOS and obtaining macOS directly from Apple in compliance with the Apple macOS Software License Agreement. Track A and PureDarwin (`kc-free.bin`) contain zero Apple binary code.
* **License Partitioning**: See [`LICENSE`](LICENSE) and [`LICENSES/`](LICENSES/) for per-directory license terms (`MIT`, `GPL-2.0-only`, `GPL-2.0-or-later`, `APSL-2.0`, `BSD-2-Clause-Patent`). `xnu.ko` (`APSL-2.0`) and `fki.ko` (`GPL-2.0-only`) are shipped strictly as separate source trees compiled on the user's host.
* **Trademarks**: Apple, macOS, Darwin, XNU, Aqua, Metal, and Apple Silicon are trademarks of Apple Inc. This independent interoperability research project is not affiliated with or endorsed by Apple Inc.
