#!/bin/bash
# SPDX-License-Identifier: MIT
# apply-patches.sh — Idempotently apply UnXNU research patches onto pinned upstream submodules.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

apply_git_patch() {
  local dir="$1"
  local patch_file="$2"
  local base_name
  base_name="$(basename "$patch_file")"
  if [ ! -d "$dir/.git" ] && [ ! -f "$dir/.git" ]; then
    echo "Error: submodule '$dir' is not initialized. Run: git submodule update --init --recursive" >&2
    exit 1
  fi
  local git_dir
  git_dir="$(git -C "$dir" rev-parse --absolute-git-dir)"
  local stamp="$git_dir/unxnu-applied-$base_name"
  if [ -f "$stamp" ] || git -C "$dir" apply --reverse --check "$patch_file" >/dev/null 2>&1; then
    touch "$stamp"
    echo "[skip] $base_name already applied to $dir/"
  else
    echo "[apply] Applying $base_name -> $dir/"
    git -C "$dir" apply "$patch_file"
    touch "$stamp"
  fi
}

apply_git_patch "unkernel" "$ROOT_DIR/patches/01-unkernel-arm64e-pac-sv48.patch"
apply_git_patch "xnulinux" "$ROOT_DIR/patches/02-xnulinux-venus-dual-gpu-4k120.patch"
apply_git_patch "xnulinux" "$ROOT_DIR/patches/05-xnulinux-pvg-dual-track.patch"

echo "[ok] Submodule patches applied."
echo "Note: When building host virglrenderer + libkrun on macOS, apply:"
echo "  patch -p1 < patches/03-virglrenderer-macos-venus-multiring-moltenvk.patch"
echo "  patch -p1 < patches/04-libkrun-pvg-host-metal.patch"
