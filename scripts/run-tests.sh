#!/bin/bash
# SPDX-License-Identifier: MIT
# run-tests.sh — Unified local & CI test runner for UnXNU (Track A Wasm64 + Track B Native/PVG/Venus)
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

echo "==> [1/6] Repository Compliance & Syntax Gate"
FORBIDDEN=$(git ls-files | grep -Ev '\.(sh|md|patch|yml|js|mjs|c|h|py|json|txt)$|^docs/images/.*\.(png|jpg|jpeg|svg)$' | grep -Ei '\.(ipsw|im4p|dmg|pkg|raw|img|qcow2|ips|wasm|dylib|so|ko|a|o|bin)$|kernelcache|trustcache|kc-apple|kc-free|^vmkey' || true)
if [ -n "$FORBIDDEN" ]; then
  echo "ERROR: Forbidden binary or proprietary artifact tracked in Git:" >&2
  echo "$FORBIDDEN" >&2
  exit 1
fi
if git grep -En 'BEGIN (RSA|OPENSSH|EC|PRIVATE) KEY|/Users/[A-Za-z0-9_-]+/' -- ':!.github/workflows/compliance.yml' ':!scripts/run-tests.sh'; then
  echo "ERROR: Private key or hardcoded local macOS user path detected!" >&2
  exit 1
fi
node --check server.mjs
node --check cli.mjs
node --check web/xnu-worker.mjs
python3 -m py_compile scripts/build-kc-pvg.py scripts/pvg-streamd.py scripts/native-streamd.py tests/test_uxf2_and_streamd.py

echo "==> [2/6] Patch Series Clean-Apply & Idempotence Verification"
if [ -e "$ROOT_DIR/xnulinux/.git" ] && [ -e "$ROOT_DIR/unkernel/.git" ]; then
  TMP_PATCH_DIR="$(mktemp -d)"
  trap 'rm -rf "$TMP_PATCH_DIR"' EXIT
  git clone -q --no-hardlinks "$ROOT_DIR/unkernel" "$TMP_PATCH_DIR/unkernel"
  git -C "$TMP_PATCH_DIR/unkernel" checkout -q HEAD
  git -C "$TMP_PATCH_DIR/unkernel" apply "$ROOT_DIR/patches/01-unkernel-arm64e-pac-sv48.patch"
  git -C "$TMP_PATCH_DIR/unkernel" apply --reverse --check "$ROOT_DIR/patches/01-unkernel-arm64e-pac-sv48.patch"

  git clone -q --no-hardlinks "$ROOT_DIR/xnulinux" "$TMP_PATCH_DIR/xnulinux"
  git -C "$TMP_PATCH_DIR/xnulinux" checkout -q HEAD
  git -C "$TMP_PATCH_DIR/xnulinux" apply "$ROOT_DIR/patches/02-xnulinux-venus-dual-gpu-4k120.patch"
  git -C "$TMP_PATCH_DIR/xnulinux" apply "$ROOT_DIR/patches/05-xnulinux-pvg-dual-track.patch"
  git -C "$TMP_PATCH_DIR/xnulinux" apply --reverse --check "$ROOT_DIR/patches/05-xnulinux-pvg-dual-track.patch"
  rm -rf "$TMP_PATCH_DIR"
  trap - EXIT
  echo "[ok] Patches 01, 02, 05 apply cleanly onto fresh submodule checkouts."
fi

echo "==> [3/6] xnu.ko Kernel Loader & Apple DeviceTree ASan/UBSan Suite"
if [ -f "$ROOT_DIR/xnulinux/xnu-ko/test/run.sh" ]; then
  TMP_KOTEST="$(mktemp -d)"
  W="$TMP_KOTEST" bash "$ROOT_DIR/xnulinux/xnu-ko/test/run.sh"
  rm -rf "$TMP_KOTEST"
fi

echo "==> [4/6] UXF2 Dirty-Tile Encoder, native-streamd & Triple-Buffered pvg-streamd Unit Suite"
python3 "$ROOT_DIR/tests/test_uxf2_and_streamd.py"

echo "==> [5/6] Web Console HTTP Server, Range Streaming & Track A Wasm64 Suite"
node --test "$ROOT_DIR/tests/test_server_and_web.mjs"

echo "==> [6/6] Host Platform Kernel/PVG Native Suites"
if [ "$(uname -s)" = "Darwin" ]; then
  SDK="$(xcrun --sdk macosx --show-sdk-path)"
  TMP_MAC="$(mktemp -d)"
  if [ -f "$ROOT_DIR/xnulinux/kexts/XnuPVG/XnuPVG.cpp" ]; then
    xcrun -sdk macosx clang++ \
      -arch arm64e -mkernel -mmacosx-version-min=14.0 \
      -std=gnu++17 -O2 -Wall -Wextra -Werror \
      -isystem "$SDK/System/Library/Frameworks/Kernel.framework/Headers" \
      -DNeXT -DDRIVER_PRIVATE \
      -c "$ROOT_DIR/xnulinux/kexts/XnuPVG/XnuPVG.cpp" -o "$TMP_MAC/XnuPVG.o"
    echo "[ok] XnuPVG.kext compiled cleanly (-arch arm64e -mkernel -Werror, AppleARMIODevice static_assert verified)."
  fi

  # Extract pvg_bridge.{h,m} from patch 04 into TMP_MAC so CI runs without needing build/krun-src/
  mkdir -p "$TMP_MAC/pvg_inc"
  git apply --directory="$TMP_MAC/pvg_inc" --include='src/vmm/src/macos/pvg_bridge.*' "$ROOT_DIR/patches/04-libkrun-pvg-host-metal.patch"
  PVG_INC_DIR="$TMP_MAC/pvg_inc/src/vmm/src/macos"
  if [ ! -f "$PVG_INC_DIR/pvg_bridge.m" ] && [ -f "$ROOT_DIR/build/krun-src/libkrun/src/vmm/src/macos/pvg_bridge.m" ]; then
    PVG_INC_DIR="$ROOT_DIR/build/krun-src/libkrun/src/vmm/src/macos"
  fi
  xcrun -sdk macosx clang -x objective-c -fobjc-arc -O2 -Wall -Wextra \
    -I "$PVG_INC_DIR" \
    -framework Foundation -framework CoreGraphics -framework Metal -framework ParavirtualizedGraphics \
    "$ROOT_DIR/tests/test_pvg_bridge.c" -o "$TMP_MAC/test_pvg_bridge"
  "$TMP_MAC/test_pvg_bridge"
  rm -rf "$TMP_MAC"
else
  echo "[skip] macOS Kernel/PVG native checks skipped on $(uname -s)."
fi

echo "ALL UNXNU TEST SUITES PASSED!"
