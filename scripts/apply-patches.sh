#!/bin/bash
# SPDX-License-Identifier: MIT
# apply-patches.sh — Idempotently apply UnXNU research patches onto pinned upstream submodules.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

apply_git_patch() {
  local dir="$1"
  local patch_file="$2"
  if [ ! -d "$dir/.git" ] && [ ! -f "$dir/.git" ]; then
    echo "Error: submodule '$dir' is not initialized. Run: git submodule update --init --recursive" >&2
    exit 1
  fi
  if git -C "$dir" apply --reverse --check "$patch_file" >/dev/null 2>&1; then
    echo "[skip] $patch_file already applied to $dir/"
  else
    echo "[apply] Applying $(basename "$patch_file") -> $dir/"
    git -C "$dir" apply "$patch_file"
  fi
}

apply_git_patch "unkernel" "$ROOT_DIR/patches/01-unkernel-arm64e-pac-sv48.patch"
apply_git_patch "xnulinux" "$ROOT_DIR/patches/02-xnulinux-venus-dual-gpu-4k120.patch"
apply_git_patch "xnulinux" "$ROOT_DIR/patches/05-xnulinux-pvg-dual-track.patch"

echo "[ok] Submodule patches applied."
echo "Note: When building host virglrenderer + libkrun on macOS, apply:"
echo "  patch -p1 < patches/03-virglrenderer-macos-venus-multiring-moltenvk.patch"
echo "  patch -p1 < patches/04-libkrun-pvg-host-metal.patch"
