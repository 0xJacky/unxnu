# UnXNU Workbench

[![UnXNU Build & Unit Test CI](https://github.com/0xJacky/unxnu/actions/workflows/ci.yml/badge.svg)](https://github.com/0xJacky/unxnu/actions/workflows/ci.yml)
[![Repository Compliance & Syntax Gate](https://github.com/0xJacky/unxnu/actions/workflows/compliance.yml/badge.svg)](https://github.com/0xJacky/unxnu/actions/workflows/compliance.yml)

**Dual-Track XNU / Darwin `arm64e` Interoperability & GPU Virtualization Research Workbench**

UnXNU pairs two complementary execution tracks behind a single zero-dependency Web Console (`server.mjs` + `web/index.html`):

1. **Track A · In-Browser `Wasm64` Sandbox (`unkernel` `kwemu`)**
   Runs `arm64e` Mach-O kernels and Darwin/PureDarwin userland directly inside WebAssembly Memory64 + JSPI, extending [`pithings/unkernel`](https://github.com/pithings/unkernel) with **ARMv8.3-A Pointer Authentication (`FEAT_PAuth`)** and **`TTBR1` `Sv48` copy-on-write page tables**. Zero host hypervisor or Apple hardware required.
2. **Track B · Native `krunkit` + `xnulinux` + Dual-Track GPU (`GPU_BACKEND=pvg` Host Metal & `GPU_BACKEND=venus|cpu`)**
   Builds on [`AFK-surf/xnulinux`](https://github.com/AFK-surf/xnulinux) (`fki.ko` + `xnu.ko`) inside a standalone `krunkit` VM (no Tart dependency) with two runtime-selectable GPU stacks behind a **`3840×2160` (2× Retina HiDPI) display mode published at 120 Hz** and streamed via a `64×64` dirty-tile delta protocol (`UXF2`):
   - **Host Metal Passthrough (`GPU_BACKEND=pvg`, default on Apple Silicon macOS)**: Bridges Apple's `ParavirtualizedGraphics.framework` (`PGDevice` + `PGIOSurfaceHostDevice` + `PGDisplay`) into `libkrun` + `XnuPVG.kext` (`kc-apple-pvg.bin`), running guest `WindowServer`, `Spotlight`, and Metal apps natively via `AppleParavirtGPUMetalIOGPUFamily` on the host Apple GPU (zero `metal2vulkan`/Vulkan translation, triple-buffered zero-copy `pvg-fb.shm` -> `pvg-streamd.py`).
   - **Portable Cross-Platform Vulkan/CPU (`GPU_BACKEND=venus` / `GPU_BACKEND=cpu`)**: Preserves `kc-apple.bin` (`XnuDisplay` + `XnuCpuMetal` + `XnuDrm`) routing `metal2vulkan` -> **Mesa Venus** -> Virtio-GPU -> host Vulkan (MoltenVK on macOS, or native Linux Vulkan drivers on non-Apple hardware) with `lavapipe` fallback. 120 Hz is the display mode, not a sustained static frame rate: only changed frames are sent, reaching ~52–57 fps during full-4K scrolling (`p50 = 16.7 ms`).

![Track A: In-Browser Wasm64 Sandbox (kwemu arm64e + FEAT_PAuth + Sv48)](docs/images/workbench-track-a-wasm64.png)
*Track A (`?target=256`): Pure in-browser `Wasm64` execution of `arm64e` Mach-O kernel & userland inside `kwemu` (`Cold Boot: 160.5 ms`, live `FEAT_PAuth` pointer signing/authentication & forgery trap verification, `Sv48` CoW `fork()`, zero Apple code).*

![Track B: Native 3840x2160 Virtio-GPU Venus + macOS 27 Retina Desktop](docs/images/workbench-track-b-4k120.jpg)
*Track B (`?target=2048`): Standalone `krunkit` + `fki.ko`/`xnu.ko` (`8 vCPU`, `16 GiB` CMA carve-out) driving hardware-accelerated Virtio-GPU Venus on Apple M5 Pro in a `3840×2160`, 120 Hz (2× Retina HiDPI) display mode over `UXF2` dirty-tile streaming.*

![Before vs After: MoltenVK Pixel Interlock Shader Defect & Dual-Backend Mitigation](docs/images/shader-interlock-before-after.jpg)
*Layered `.icon` compositing on Venus (left) and after routing `iconservicesagent` & `com.apple.dock.extra` to CPU `lavapipe` (right): `FaceTime` and `Mail` render correctly, but the dated `Calendar` icon in the Apps grid was still striped, because `Spotlight` draws it in its own process.*

![Calendar in the Apps grid, Spotlight on Venus vs lavapipe](docs/images/calendar-spotlight-before-after.png)
*The same `Calendar` icon with `Spotlight` on Venus (left, a different pattern each launch) and on `lavapipe` (right, identical across three launches). RenderBox's `uber_fragment` reads the framebuffer; MoltenVK lacks `VK_EXT_rasterization_order_attachment_access`, so [`metal2vulkan`](https://github.com/steelbrain/metal2vulkan) emulates the read with storage images in the pixel interlock. On the portable `Venus` track, routing by process name is a mitigation for MoltenVK; on the default **`GPU_BACKEND=pvg` Host Metal** track, `Spotlight` runs natively on `AppleParavirtGPUMetalIOGPUFamily` using hardware tile programmable blending with zero `lavapipe` fallback and zero stripes (blank-area adjacent luminance diff `0.29` vs `9.8`/`3.9` on Venus).*

---

## Key Research Contributions & Patches

All upstream modifications are maintained as clean, auditable patch series in [`patches/`](patches/) against pinned Git submodules:

| Patch | Upstream Target | License | Technical Summary |
| :--- | :--- | :--- | :--- |
| [`01-unkernel-arm64e-pac-sv48.patch`](patches/01-unkernel-arm64e-pac-sv48.patch) | `pithings/unkernel` | `GPL-2.0` | Adds deterministic SplitMix64 `FEAT_PAuth` signing/authentication (`PACIA`/`AUTIA`/`PACDA`/`AUTDA`/`XPACI`/`RETAA`/`BLRAA`) in VA bits `[54:48]` and dual `TTBR0`/`TTBR1` `Sv48` translation for `arm64e` XNU Mach-O execution in `wasm64`. |
| [`02-xnulinux-venus-dual-gpu-4k120.patch`](patches/02-xnulinux-venus-dual-gpu-4k120.patch) | `AFK-surf/xnulinux` | Subdir-scoped (`GPL-2.0` / `APSL-2.0` / `MIT`) | **Dual-Track Guest Metal Routing**: Keeps `WindowServer` and interactive GUI apps on hardware `Venus` while isolating `iconservicesagent`, `com.apple.dock.extra` & `Spotlight` on CPU `lavapipe` to avoid striped icons (framebuffer fetch emulated in MoltenVK's pixel interlock) and prevent `IOGPU` `InnocentVictim` resets. Also fixes `libxnudrm` lockless fence `sync_fd` reclamation and eliminates idle `xnu.ko` 4K framebuffer writes. |
| [`03-virglrenderer-macos-venus-multiring-moltenvk.patch`](patches/03-virglrenderer-macos-venus-multiring-moltenvk.patch) | `virglrenderer` | `MIT` | Fixes multi-ring `object_table` & `dev->objects` data races under concurrent `vkr-ring` threads (`ctx->object_mutex`), prevents `gpu worker` deadlocks in `vkr_context_wait_ring_seqno`, stops `vkr-queue` threads prior to `vkDeviceWaitIdle`, and guards against MoltenVK `MVKCommandEncoder::finishQueries()` async `IOGPUNotificationQueue` UAFs on lost `VkDevice` teardown. |
| [`04-libkrun-pvg-host-metal.patch`](patches/04-libkrun-pvg-host-metal.patch) | `containers/libkrun` | `Apache-2.0` | Adds macOS 27 `ParavirtualizedGraphics.framework` (`PGDevice` + 64-bit `PGIOSurfaceHostDevice` + `PGDisplay` `cursorGlyphHandler2`) MMIO & FDT bridge (`UNXNU_PVG=1`) with triple-buffered zero-copy Metal `NoCopy` scanout (`pvg-fb.shm`). |
| [`05-xnulinux-pvg-dual-track.patch`](patches/05-xnulinux-pvg-dual-track.patch) | `AFK-surf/xnulinux` | Subdir-scoped (`GPL-2.0` / `APSL-2.0`) | Adds `XnuPVG.kext` (`AppleARMIODevice` 289-slot vtable bridge), `xnu.ko` `vmm_present=1` (`/defaults/vmm-present` for `MobileGestalt` `IsVirtualDevice`), and automatic `GPU_BACKEND=pvg|venus|cpu` selection in `xnulinux-boot.sh`. |

---

## Repository Layout

```text
.
├── web/                  # Dual-track Web Workbench (OKLCH dark UI, UXF2 blitter, evdev input)
├── server.mjs            # Zero-dependency COOP/COEP HTTP & UXF2 stream proxy (:8787)
├── cli.mjs               # Headless Node.js Wasm64 runner & test harness
├── src/                  # Wasm64 XNU personality kernel & FKI_CAP_EL0 host (GPL-2.0-or-later)
├── guest/                # Clean-room arm64e Mach-O test userland & framebuffer demo (MIT)
├── scripts/              # Patcher, test runner, kc-apple-pvg builder, UXF2 encoder & stream daemons
├── tests/                # Unit & sanitizer suites (UXF2/streamd, server.mjs, Wasm64 PAC/CoW, PVG bridge)
├── patches/              # Standalone diff series against unkernel, xnulinux, virglrenderer, and libkrun
├── run-standalone.sh     # Tart-free krunkit + gvproxy launcher (GPU_BACKEND=pvg|venus|cpu)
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

### 3. Track B · Native 4K Host Metal PVG & Virtio-GPU Venus (BYO-IPSW on Apple Silicon Mac)

Follow [`xnulinux/docs/hosted-service.md`](xnulinux/docs/hosted-service.md) to build your own hosted disk image locally from an official Apple IPSW on your Mac (plus `scripts/build-kc-pvg.py` for `/lib/firmware/xnu/kc-apple-pvg.bin` on the Host Metal track), compile `scripts/fb_fast.c`, and launch:

```bash
./run-standalone.sh                  # Default on Apple Silicon: GPU_BACKEND=pvg (Host Metal ParavirtualizedGraphics)
# GPU_BACKEND=venus ./run-standalone.sh  # Portable Virtio-GPU Venus -> Vulkan track
# GPU_BACKEND=cpu   ./run-standalone.sh  # Software lavapipe fallback
# In another terminal:
node server.mjs
# Open http://127.0.0.1:8787/ (auto-detects Track B)
```

### 4. Run Unit & Sanitizer Test Suites

```bash
./scripts/run-tests.sh
# Runs: compliance gate, clean patch apply (01/02/05), xnu.ko ASan+UBSan loader/ADT suite,
# UXF2 + native-streamd + triple-buffered pvg-streamd unit tests, server.mjs HTTP/Range/COOP-COEP
# tests, Track A Wasm64 PAC/CoW/Mach IPC boot tests, and macOS XnuPVG/pvg_bridge native checks.
```

---

## Legal & Compliance Notice

* **Zero Proprietary Blobs**: This repository distributes **source code and build scripts only**. No Apple Inc. firmware, IPSWs, kernelcaches (`kc-apple.bin`), trustcaches, or macOS disk images are stored, cached, or distributed here (enforced by [`.gitignore`](.gitignore) and [`.github/workflows/compliance.yml`](.github/workflows/compliance.yml)).
* **Apple macOS SLA**: Running Apple's macOS userland in Track B requires Apple-branded hardware already running macOS and obtaining macOS directly from Apple in compliance with the Apple macOS Software License Agreement. Track A and PureDarwin (`kc-free.bin`) contain zero Apple binary code.
* **License Partitioning**: See [`LICENSE`](LICENSE) and [`LICENSES/`](LICENSES/) for per-directory license terms (`MIT`, `GPL-2.0-only`, `GPL-2.0-or-later`, `APSL-2.0`, `BSD-2-Clause-Patent`). `xnu.ko` (`APSL-2.0`) and `fki.ko` (`GPL-2.0-only`) are shipped strictly as separate source trees compiled on the user's host.
* **Trademarks**: Apple, macOS, Darwin, XNU, Aqua, Metal, and Apple Silicon are trademarks of Apple Inc. This independent interoperability research project is not affiliated with or endorsed by Apple Inc.
