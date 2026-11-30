#!/bin/bash
# SPDX-License-Identifier: MIT
# run-standalone.sh — 100% Tart-Free Standalone Launcher for Native xnulinux + Virtio-GPU Venus HW
#
# Runs completely independently of Tart (`tart` is NOT required or invoked):
#   1. Starts self-contained `gvproxy` (user-mode NAT + 127.0.0.1:2223 SSH & 127.0.0.1:8788 Frame/Input stream)
#   2. Boots `standalone/linux-macos27.raw` via `standalone/krun/bin/krunkit` (Hypervisor.framework + UEFI +
#      tombstone-patched virglrenderer Venus -> MoltenVK -> Apple Silicon Hardware Metal GPU)
#   3. Automatically boots macOS 27.2 (`xnulinux.service` with `GPU=auto`) and streams its framebuffer to http://127.0.0.1:8787/?target=2048
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
KRUN="${KRUN:-$ROOT_DIR/standalone/krun}"
DISK="${DISK:-$ROOT_DIR/standalone/linux-macos27.raw}"
STATE="${STATE:-$ROOT_DIR/standalone/state}"
MAC="${MAC:-$(cat "$ROOT_DIR/standalone/vm.mac" 2>/dev/null || echo "52:54:00:58:4e:55")}"
# 10 host vCPUs = 8 dedicated macOS 27 XNU cores + 2 dedicated Linux Virtio-GPU/IRQ/stream cores
# 24576 MiB VM RAM = 6 GiB Linux (mem=6G) + 16640 MiB fki carve-out (16384 MiB = 16 GB macOS 27 RAM) + firmware headroom
# GPU_BACKEND:
#   pvg   — Apple Silicon Host Metal direct passthrough via ParavirtualizedGraphics.framework (macOS Host only, default)
#   venus — Portable cross-platform track: metal2vulkan -> Mesa Venus -> Virtio-GPU -> Host Vulkan (MoltenVK / Linux / non-Apple)
#   cpu   — Pure software Metal fallback (llvmpipe / lavapipe)
GPU_BACKEND="${GPU_BACKEND:-pvg}"
CPUS="${CPUS:-10}"
MEM="${MEM:-24576}"
SSH_PORT="${SSH_PORT:-2223}"
STREAM_PORT="${STREAM_PORT:-8788}"
VM_INTERNAL_STREAM_PORT="${VM_INTERNAL_STREAM_PORT:-8789}"

mkdir -p "$STATE"

if [ "${1:-}" = "stop" ]; then
  if [ -f "$STATE/pvg-streamd.pid" ]; then kill "$(cat "$STATE/pvg-streamd.pid")" 2>/dev/null || true; fi
  if [ -f "$STATE/krunkit.pid" ]; then kill "$(cat "$STATE/krunkit.pid")" 2>/dev/null || true; fi
  if [ -f "$STATE/gvproxy.pid" ]; then kill "$(cat "$STATE/gvproxy.pid")" 2>/dev/null || true; fi
  rm -f "$STATE/gv.sock" "$STATE/gvapi.sock" "$STATE/rest.sock" "$STATE/pvg-streamd.pid"
  echo "Stopped standalone krunkit + gvproxy + pvg-streamd."
  exit 0
fi

# Prevent two VMs from mounting the same raw disk simultaneously
LOCK_FILE="$DISK.lock"
touch "$LOCK_FILE"
exec 9<>"$LOCK_FILE"
if ! python3 -c 'import fcntl,sys; fcntl.lockf(9, fcntl.LOCK_EX | fcntl.LOCK_NB)' 2>/dev/null; then
  echo "Error: $DISK is already locked by another running standalone krunkit instance." >&2
  exit 1
fi

rm -f "$STATE/gv.sock" "$STATE/gvapi.sock" "$STATE/rest.sock"

"$KRUN/bin/gvproxy" \
  -listen-vfkit "unixgram://$STATE/gv.sock" \
  -listen "unix://$STATE/gvapi.sock" \
  -ssh-port -1 \
  -log-file "$STATE/gvproxy.log" \
  -pid-file "$STATE/gvproxy.pid" &
GV_PID=$!

cleanup() {
  kill "${PVG_STREAM_PID:-}" "${KR_PID:-}" "$GV_PID" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

for _ in $(seq 1 50); do [ -S "$STATE/gv.sock" ] && break; sleep 0.1; done
: > "$STATE/console.log"

export DYLD_LIBRARY_PATH="$KRUN/lib"
export MVK_CONFIG_LOG_LEVEL=1
export MVK_CONFIG_RESUME_LOST_DEVICE=1

KRUN_GPU_ARGS=()
if [ "$GPU_BACKEND" = "pvg" ]; then
  export UNXNU_PVG=1
  export UNXNU_PVG_SHM="$STATE/pvg-fb.shm"
  export UNXNU_PVG_MODES="${UNXNU_PVG_MODES:-3840x2160@120,2560x1440@120,1920x1080@120,3840x2160@60,2560x1440@60,1920x1080@60,1280x800@60}"
  rm -f "$UNXNU_PVG_SHM"
elif [ "$GPU_BACKEND" = "venus" ]; then
  export UNXNU_PVG=0
  KRUN_GPU_ARGS=(--device "virtio-gpu,width=1280,height=800")
elif [ "$GPU_BACKEND" = "cpu" ]; then
  export UNXNU_PVG=0
else
  echo "Unknown GPU_BACKEND='$GPU_BACKEND' (expected: pvg | venus | cpu)" >&2
  exit 1
fi

"$KRUN/bin/krunkit" \
  --cpus "$CPUS" \
  --memory "$MEM" \
  --bootloader "efi,variable-store=$STATE/efi-vars,create" \
  --device "virtio-blk,path=$DISK,format=raw" \
  --device "virtio-net,type=unixgram,path=$STATE/gv.sock,mac=$MAC,offloading=on,vfkitMagic=on" \
  --device "virtio-serial,logFilePath=$STATE/console.log" \
  --device "virtio-fs,sharedDir=$ROOT_DIR,mountTag=unxnu" \
  ${KRUN_GPU_ARGS[@]+"${KRUN_GPU_ARGS[@]}"} \
  --restful-uri "unix://$STATE/rest.sock" \
  --pidfile "$STATE/krunkit.pid" \
  --log-file "$STATE/krunkit.log" &
KR_PID=$!

api() {
  curl -s --fail-with-body --unix-socket "$STATE/gvapi.sock" "http://gv$1" "${@:2}"
}

GUEST_IP=""
for _ in $(seq 1 90); do
  if ! kill -0 "$KR_PID" 2>/dev/null; then
    echo "krunkit exited early! Check $STATE/krunkit.log and $STATE/console.log:" >&2
    tail -n 30 "$STATE/krunkit.log" "$STATE/console.log" >&2 || true
    exit 1
  fi
  GUEST_IP=$(api /services/dhcp/leases | python3 -c 'import json,sys; m=sys.argv[1].lower(); print(next((k for k,v in json.load(sys.stdin).items() if v.lower()==m), ""))' "$MAC" 2>/dev/null || true)
  [ -n "$GUEST_IP" ] && break
  sleep 1
done

if [ -n "$GUEST_IP" ]; then
  api /services/forwarder/expose -X POST -d "{\"local\":\"127.0.0.1:$SSH_PORT\",\"remote\":\"$GUEST_IP:22\"}" >/dev/null && \
    echo "[standalone] SSH forwarded   : 127.0.0.1:$SSH_PORT -> $GUEST_IP:22"
  if [ "$GPU_BACKEND" = "pvg" ]; then
    api /services/forwarder/expose -X POST -d "{\"local\":\"127.0.0.1:$VM_INTERNAL_STREAM_PORT\",\"remote\":\"$GUEST_IP:8788\"}" >/dev/null && \
      echo "[standalone] VM Upstream     : 127.0.0.1:$VM_INTERNAL_STREAM_PORT -> $GUEST_IP:8788"
    PORT="$STREAM_PORT" VM_STREAM_PORT="$VM_INTERNAL_STREAM_PORT" UNXNU_PVG_SHM="$UNXNU_PVG_SHM" \
      python3 "$ROOT_DIR/scripts/pvg-streamd.py" > "$STATE/pvg-streamd.log" 2>&1 &
    PVG_STREAM_PID=$!
    echo "$PVG_STREAM_PID" > "$STATE/pvg-streamd.pid"
    echo "[standalone] PVG Zero-Copy   : 127.0.0.1:$STREAM_PORT (PID=$PVG_STREAM_PID)"
  else
    api /services/forwarder/expose -X POST -d "{\"local\":\"127.0.0.1:$STREAM_PORT\",\"remote\":\"$GUEST_IP:8788\"}" >/dev/null && \
      echo "[standalone] Stream forwarded: 127.0.0.1:$STREAM_PORT -> $GUEST_IP:8788"
  fi
else
  echo "Warning: guest did not acquire DHCP lease within 90s" >&2
fi

echo "[standalone] krunkit running (GPU_BACKEND=$GPU_BACKEND, PID=$KR_PID). UI: http://127.0.0.1:8787/?target=2048"
wait "$KR_PID"
