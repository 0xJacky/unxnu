#!/bin/bash
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive
export POC=/workspace/xnulinux
export PATH=/usr/lib/llvm-21/bin:$PATH

echo "[1/4] Installing Ubuntu 24.04 packages + lzfse + LLVM 21..."
apt-get update -qq
apt-get install -y -qq sudo wget curl ca-certificates gnupg >/dev/null
if [ ! -x /usr/lib/llvm-21/bin/clang ]; then
  wget -qO- https://apt.llvm.org/llvm-snapshot.gpg.key | tee /etc/apt/trusted.gpg.d/apt.llvm.org.asc >/dev/null
  echo "deb http://apt.llvm.org/noble/ llvm-toolchain-noble-21 main" > /etc/apt/sources.list.d/llvm21.list
  apt-get update -qq
fi
apt-get install -y -qq build-essential autoconf automake libtool pkg-config git python3 python3-yaml python3-packaging \
  cmake ninja-build meson bison flex m4 unifdef tcsh pax libbsd-dev uuid-dev libssl-dev zlib1g-dev cpio xz-utils zstd \
  llvm-21 clang-21 lld-21 libmd-dev 7zip p7zip-full lzfse >/dev/null

cd /root/w/dvm
mkdir -p out/kc /lib/firmware/xnu /workspace/dist/xnu

IPSW_URL=$(python3 -c 'import json; print(json.load(open("configs/macos-27.2-26B123.json"))["ipsw"]["url"])')
echo "[2/4] Fetching kernelcache.release.vma2 via HTTP Range from Apple CDN:"
echo "      $IPSW_URL"
if [ ! -s out/kc/kc27.bin ]; then
  python3 "$POC/scripts/apple-kc/im4p.py" "$IPSW_URL" out/kc/kc27.bin
fi
ls -lh out/kc/kc27.bin

echo "[3/4] Running vm-xnu-rebuild.sh to link kc-apple.bin with Apple's 72 closed-source kexts + XnuDisplay + XnuInput..."
POC="$POC" AMFI_PLATFORM=26 bash "$POC/scripts/vm-xnu-rebuild.sh"

echo "[4/4] Exporting kc-apple.bin to /workspace/dist/xnu/kc-apple.bin..."
cp -f out/k27/kc-k27.bin /workspace/dist/xnu/kc-apple.bin
cp -f out/k27/kernel-k27.macho /workspace/dist/xnu/kernel-k27.macho
ls -lh /workspace/dist/xnu/kc-apple.bin /workspace/dist/xnu/kc-free.bin
echo "BUILD_KC_APPLE_SUCCESS"
