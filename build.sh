#!/bin/bash
# SPDX-License-Identifier: MIT
# Build UnXNU:
#   1. Extended kwemu (Zig 0.16 -> wasm64 libkwemu.a with arm64e FEAT_PAuth & TTBR1)
#   2. unxnu.wasm (Clang 23 wasm64 kernel + xnulinux ADT/LINUX64 loader + Sv48 CoW pmap)
#   3. Real Apple arm64e Mach-O kernel & Darwin userland binaries (Xcode clang -arch arm64e)
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p dist/rootfs

ZIG="${ZIG:-$PWD/tools/zig-aarch64-macos-0.16.0/zig}"
WTARGET="wasm64-unknown-unknown"
if [ -n "${WCLANG:-}" ]; then
  WCLANG_CMD=("$WCLANG")
elif [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
  WCLANG_CMD=(/opt/homebrew/opt/llvm/bin/clang)
else
  WCLANG_CMD=("$ZIG" cc)
  WTARGET="wasm64-freestanding"
fi
if [ -n "${WASMLD:-}" ]; then
  WASMLD_CMD=("$WASMLD")
elif [ -x /opt/homebrew/bin/wasm-ld ]; then
  WASMLD_CMD=(/opt/homebrew/bin/wasm-ld)
elif [ -x /opt/homebrew/opt/lld/bin/wasm-ld ]; then
  WASMLD_CMD=(/opt/homebrew/opt/lld/bin/wasm-ld)
else
  WASMLD_CMD=("$ZIG" wasm-ld)
fi

echo "[1/3] Building kwemu (wasm64 + arm64e PAC + TTBR1)..."
(cd unkernel && "$ZIG" build)

echo "[2/3] Building unxnu.wasm (wasm64 kernel + FKI_CAP_EL0 host + xnulinux loader)..."
WFLAGS=("--target=$WTARGET" -O2 -ffreestanding -fno-builtin -fno-stack-protector -mbulk-memory -msign-ext -mnontrapping-fptoint -mmutable-globals)
"${WCLANG_CMD[@]}" "${WFLAGS[@]}" -c src/unxnu_kernel.c -o dist/unxnu_kernel.o
"${WCLANG_CMD[@]}" "${WFLAGS[@]}" -c src/fki_wasm_host.c -o dist/fki_wasm_host.o
"${WCLANG_CMD[@]}" "${WFLAGS[@]}" -I xnulinux/xnu-ko -c xnulinux/xnu-ko/adt.c -o dist/adt.o
"${WASMLD_CMD[@]}" -mwasm64 --no-entry --export-dynamic --allow-undefined --initial-memory=1040187392 -z stack-size=2097152 \
    dist/unxnu_kernel.o dist/fki_wasm_host.o dist/adt.o unkernel/zig-out/lib/libkwemu.a -o dist/unxnu.wasm

echo "[3/3] Building real Apple arm64e Mach-O kernel & Darwin userland..."
# Xcode 16 (macOS 15) requires -fixup_chains_section with -static; Xcode 26+ accepts both.
FIXUP_FLAG="-Wl,-fixup_chains_section"
if ! /usr/bin/clang -arch arm64e -static -nostdlib -Wl,-e,__start "$FIXUP_FLAG" -x c - -o /dev/null <<< 'void _start(void){}' 2>/dev/null; then
  FIXUP_FLAG="-Wl,-fixup_chains"
fi
UFLAGS=(-arch arm64e -O2 -static -nostdlib -fno-builtin -fno-stack-protector -Wl,-e,__start "$FIXUP_FLAG")
/usr/bin/clang "${UFLAGS[@]}" -Wl,-segaddr,__TEXT,0xffffffe000004000 -Wl,-segaddr,__DATA,0xffffffe000008000 \
    guest/kernel_xnu_arm64e.c -o dist/rootfs/kernel.arm64e.macho

for prog in dsh uname sysctl ls cat ps pactest gui; do
    /usr/bin/clang "${UFLAGS[@]}" "guest/${prog}.c" -o "dist/rootfs/${prog}"
done

# Create rootfs bundle manifest for browser fetch
node -e '
const fs = require("fs");
const files = [
  { vfs: "/boot/kernel.arm64e.macho", host: "dist/rootfs/kernel.arm64e.macho", mode: 0o100755 },
  { vfs: "/sbin/init",   host: "dist/rootfs/dsh",     mode: 0o100755 },
  { vfs: "/bin/dsh",     host: "dist/rootfs/dsh",     mode: 0o100755 },
  { vfs: "/bin/sh",      host: "dist/rootfs/dsh",     mode: 0o100755 },
  { vfs: "/bin/gui",     host: "dist/rootfs/gui",     mode: 0o100755 },
  { vfs: "/System/WindowServer", host: "dist/rootfs/gui", mode: 0o100755 },
  { vfs: "/bin/uname",   host: "dist/rootfs/uname",   mode: 0o100755 },
  { vfs: "/bin/sysctl",  host: "dist/rootfs/sysctl",  mode: 0o100755 },
  { vfs: "/usr/sbin/sysctl", host: "dist/rootfs/sysctl", mode: 0o100755 },
  { vfs: "/bin/ls",      host: "dist/rootfs/ls",      mode: 0o100755 },
  { vfs: "/bin/cat",     host: "dist/rootfs/cat",     mode: 0o100755 },
  { vfs: "/bin/ps",      host: "dist/rootfs/ps",      mode: 0o100755 },
  { vfs: "/bin/pactest", host: "dist/rootfs/pactest", mode: 0o100755 },
];
const bundle = files.map(f => ({
  path: f.vfs,
  mode: f.mode,
  b64: fs.readFileSync(f.host).toString("base64"),
  size: fs.statSync(f.host).size,
}));
fs.writeFileSync("dist/rootfs-bundle.json", JSON.stringify(bundle));
console.log("Wrote dist/rootfs-bundle.json (" + bundle.length + " arm64e Mach-O entries)");
'
echo "Build complete!"
