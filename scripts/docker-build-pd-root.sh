#!/bin/sh
set -eu

mkdir -p /etc/nix /workspace/dist/xnu /work
cat > /etc/nix/nix.conf <<'EOF'
experimental-features = nix-command flakes
accept-flake-config = true
substituters = https://cache.nixos.org https://hydra.lab004.dev
trusted-public-keys = cache.nixos.org-1:6NCHdD59X431o0gWypbMrAURkbJ16ZPMQFGspcDShjY= hydra.lab004.dev-1:gPXVaEarmWgIFDuqmpf+9gXetBCC9jxzkZg+CZ8cC+M=
filter-syscalls = false
sandbox = false
max-jobs = 16
cores = 16
EOF

cd /work
echo "[1/3] Cloning AFK-surf/PureDarwin rev b3b4b2812fdd1c5c251dc3089b5a1a9e00d29970..."
if [ ! -d pd ]; then
  git init pd
  git -C pd remote add origin https://github.com/AFK-surf/PureDarwin.git
  git -C pd fetch --depth 1 origin b3b4b2812fdd1c5c251dc3089b5a1a9e00d29970
  git -C pd checkout FETCH_HEAD
  git -C pd submodule update --init --depth 1
fi

cd /work/pd
echo "[2/3] Building .#image-arm64-virt-minimal with Hydra binary cache..."
nix build -L .#image-arm64-virt-minimal -o /work/result-img

IMG=$(find -L /work/result-img -maxdepth 1 -type f \( -name '*.img' -o -name '*.bin' \) | head -n 1)
echo "Built PureDarwin image: $IMG"
ls -lh "$IMG"

echo "[3/3] Extracting Darwin ext4 Root to /workspace/dist/xnu/root.tar.gz..."
nix shell nixpkgs#python3 nixpkgs#util-linux nixpkgs#gnutar nixpkgs#gzip -c sh -c '
  set -eu
  IMG="$1"
  OUT="/workspace/dist/xnu/root.tar.gz"
  start=$(python3 - "$IMG" <<PY
import struct, sys
f = open(sys.argv[1], "rb"); f.seek(512)
h = f.read(92); lba, n, size = struct.unpack("<QIi", h[72:88])
f.seek(lba * 512)
for _ in range(n):
    e = f.read(size)
    if e[56:128].decode("utf-16le").rstrip("\0") == "Darwin ext4 Root":
        print(struct.unpack("<Q", e[32:40])[0]); break
else:
    sys.exit("no Darwin ext4 Root partition")
PY
)
  echo "Darwin ext4 Root LBA start: $start"
  M=$(mktemp -d)
  cleanup() { umount "$M" 2>/dev/null || true; rmdir "$M" 2>/dev/null || true; }
  trap cleanup EXIT
  mount -o ro,loop,offset=$((start * 512)) "$IMG" "$M"
  tar -C "$M" --numeric-owner -czf "$OUT" .
  ls -lh "$OUT"
' -- "$IMG"

echo "BUILD_PD_ROOT_SUCCESS"
