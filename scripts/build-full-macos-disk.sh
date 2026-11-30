#!/bin/bash
# SPDX-License-Identifier: MIT
# Build/resume full macOS 27.2 (26B123) APFS system disk (WindowServer / Finder / Dock / Safari)
# and hot-switch the `xnupoc` arm64 Linux VM onto it.
set -euo pipefail

export PATH="$HOME/.cargo/bin:/opt/homebrew/bin:$PATH"
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
GPU_DIR="$ROOT_DIR/xnulinux/gpu/xnu-cpu-metal"
IPSW_URL="https://updates.cdn-apple.com/2026FallFCS/c9671975-52db-4fb5-9af2-00217169ba8d/UniversalMac_27.2_26B123_Restore.ipsw"
TART="/opt/homebrew/bin/tart"

echo "[1/4] Authenticating sudo (kept alive in background)..."
sudo -v
( while true; do sudo -n true; sleep 50; kill -0 "$$" 2>/dev/null || exit 0; done ) &
SUDO_KEEPALIVE_PID=$!
trap 'kill $SUDO_KEEPALIVE_PID 2>/dev/null || true' EXIT

echo "[2/4] Checking XnuCpuMetal.bundle (arm64 + arm64e universal CPU Metal plugin)..."
if [ ! -d "$GPU_DIR/dist/XnuCpuMetal.bundle" ]; then
  (
    cd "$GPU_DIR"
    [ -d build/vk-deps ] || { scripts/fetch-sources.sh && scripts/setup-deps.sh; }
    [ -f build/vkloader-arm64e-install/lib/libvulkan.1.dylib ] || scripts/build-vkloader-arm64e.sh
    [ -f dist/lavapipe/lib/libvulkan_lvp.dylib ] || scripts/build-lavapipe.sh
    [ -f dist/m2v/lib/libxnu_m2v.dylib ] || scripts/build-m2v.sh
    [ -d build/llvm-arm64e-install ] || scripts/build-llvm-arm64e.sh
    [ -f dist/lavapipe-arm64e/lib/libvulkan_lvp.dylib ] || scripts/build-lavapipe-arm64e.sh
    [ -f dist/m2v-arm64e/lib/libxnu_m2v.dylib ] || scripts/build-m2v-arm64e.sh
    scripts/build-bundle-universal.sh
  )
else
  echo "  -> Already built: $GPU_DIR/dist/XnuCpuMetal.bundle"
fi

echo "[3/4] Checking Tart macOS 27.2 VM 'xnumac' (Virtualization.framework IPSW install)..."
if ! "$TART" list | awk '$2=="xnumac"{found=1} END{exit !found}'; then
  "$TART" create xnumac --from-ipsw "$IPSW_URL"
else
  echo "  -> Already created: ~/.tart/vms/xnumac/disk.img"
fi

echo "[4/4] Ensuring 'xnupoc' arm64 Linux VM is reachable in this session..."
if ! "$TART" exec xnupoc true >/dev/null 2>&1; then
  echo "  -> Restarting 'xnupoc' in current terminal session with VirtioFS share..."
  "$TART" stop --time 2 xnupoc >/dev/null 2>&1 || true
  rm -f "$HOME/.tart/vms/xnupoc/control.sock"
  nohup "$TART" run xnupoc --no-graphics --dir=unxnu:"$ROOT_DIR" >/tmp/xnupoc-tart.log 2>&1 &
  for _ in $(seq 1 45); do
    if "$TART" exec xnupoc true >/dev/null 2>&1; then
      break
    fi
    sleep 1
  done
  "$TART" exec xnupoc true
fi

"$TART" exec xnupoc bash -c 'cd /opt/xnulinux && bash scripts/xnulinux-boot.sh stop || true; rm -f /var/tmp/pd.img'

W="$ROOT_DIR/dist/macvm"
if [ "${FORCE_REBUILD_DISK:-0}" = "1" ] || [ ! -s "$W/mac.img" ] || [ ! -s "$W/mac.conf" ] || [ ! -s "$W/trustcache.bin" ]; then
  echo "=== Building hosted macOS 27.2 APFS disk (merging OS/App Cryptexes + XnuCpuMetal.bundle + auto-login user) ==="
  SRC="$HOME/.tart/vms/xnumac/disk.img" W="$W" bash "$ROOT_DIR/xnulinux/scripts/mk-macvm-disk.sh"
else
  echo "  -> Reusing existing $W/mac.img; syncing to xnupoc..."
  "$TART" exec xnupoc bash -c '
    sudo mount -a || true
    [ -s /var/tmp/mac.img ] || cp --sparse=always /mnt/unxnu/unxnu/dist/macvm/mac.img /var/tmp/mac.img
    cp -f /mnt/unxnu/unxnu/dist/macvm/mac.conf /var/tmp/mac.conf
    sudo cp -f /mnt/unxnu/unxnu/dist/macvm/trustcache.bin /lib/firmware/xnu/trustcache-mac.bin
  '
fi

echo "=== Booting full macOS 27.2 (WindowServer / Finder / Dock / Safari) on native xnu.ko ==="
"$TART" exec xnupoc bash -c '
  set -euo pipefail
  sudo mount -a || true
  sudo systemctl stop unxnu-bridge 2>/dev/null || true
  sudo systemctl reset-failed unxnu-bridge 2>/dev/null || true
  sudo rm -f /var/tmp/console-in /var/tmp/xnu-input /dev/shm/xnu-fb.raw

  cd /opt/xnulinux
  MAC_CONF=/var/tmp/mac.conf \
  DISK=/var/tmp/mac.img \
  IMAGE=xnu/kc-apple.bin \
  TRUSTCACHE=xnu/trustcache-mac.bin \
  GPU=off \
  CPUS=4 \
  RAM_MB=7900 \
  FB_DUMP=/dev/shm/xnu-fb.raw \
  XNU_ARGS="fb_width=1280 fb_height=800 fb_dump_ms=50 el0_fips_sha256=0f7a0f6093e162b097d42592336cfaa3617338b0c15b88b88afccf77c95fdb5f" \
  bash scripts/xnulinux-boot.sh

  sudo chown admin:admin /var/tmp/xnu-input /var/tmp/console-in
  sudo systemd-run --unit=unxnu-bridge --uid=admin --gid=admin -p CPUAffinity="4 5 6 7" \
    -E LIVE_DIR=/mnt/unxnu/unxnu/dist/native-live \
    -E FB_DUMP=/dev/shm/xnu-fb.raw \
    -E INPUT_IN=/var/tmp/xnu-input \
    -E CONSOLE_IN=/var/tmp/console-in \
    /usr/bin/python3 /mnt/unxnu/unxnu/scripts/native-virtiofs-bridge.py
'

echo ""
echo "✅ Full macOS 27.2 (loginwindow -> WindowServer -> Dock -> Finder / Safari) is booting (~32s to auto-login desktop)!"
echo "👉 View & control live at: http://127.0.0.1:8787/?target=2048"
