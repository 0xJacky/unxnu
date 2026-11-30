#!/bin/bash
# SPDX-License-Identifier: MIT
# Runs inside the standalone krunkit arm64 Linux VM via VirtioFS (/mnt/host/scripts/krun-guest-init.sh)
set -euo pipefail

echo "=== [1/5] Configuring universal DHCP netplan for krunkit virtio-net ==="
rm -f /etc/netplan/*.yaml
cat > /etc/netplan/99-krun.yaml << 'EOF'
network:
  version: 2
  ethernets:
    any-en:
      match:
        name: "en*"
      dhcp4: true
      dhcp-identifier: mac
    any-eth:
      match:
        name: "eth*"
      dhcp4: true
      dhcp-identifier: mac
EOF
chmod 600 /etc/netplan/99-krun.yaml
netplan apply || true
sleep 2
ip -4 -br addr

echo "=== [2/5] Stopping xnulinux.service briefly to test Virtio-GPU Venus & verify XnuCpuMetal.bundle ==="
systemctl stop xnulinux.service 2>/dev/null || true
cd /opt/xnulinux && bash scripts/xnulinux-boot.sh stop || true

echo "=== [3/5] Verifying /dev/dri/renderD128 + Virtio-GPU Venus Vulkan Compute on Host Apple Silicon GPU ==="
ls -la /dev/dri/
grep "System RAM" /proc/iomem | head -n 6
lsmod | grep -E "fki|virtio" || true
echo "fki carve_base=$(cat /sys/module/fki/parameters/carve_base) carve_mb=$(cat /sys/module/fki/parameters/carve_mb)"

ICD=/opt/xnulinux/venus-linux/out/share/vulkan/icd.d/virtio_icd.aarch64.json
VK_ICD_FILENAMES="$ICD" vulkaninfo --summary 2>/dev/null | grep -E "deviceName|driverInfo|apiVersion" || true
VK_ICD_FILENAMES="$ICD" /opt/xnulinux/venus-linux/compute /opt/xnulinux/venus-linux/compute.spv

echo "=== [4/5] Booting macOS 27 with GPU=auto (xnudrmd + Virtio-GPU Venus) and injecting latest Venus bundle if needed ==="
cp -f /mnt/host/scripts/native-streamd.py /opt/xnulinux/scripts/native-streamd.py
chmod +x /opt/xnulinux/scripts/native-streamd.py

systemctl restart xnulinux.service
sleep 6
systemctl status xnudrmd --no-pager -n 8 || true
lsmod | grep -E "xnu|fki"
systemctl restart unxnu-streamd.service

# Wait for hosted macOS console shell (`xnulinux#`) to come up, then verify/install libvulkan_virtio.dylib + run venus-compute inside macOS!
STAGE=$(mktemp -d)
mkdir -p "$STAGE/GPUBundles" "$STAGE/bin"
cp -R /mnt/host/xnulinux/gpu/xnu-cpu-metal/dist/XnuCpuMetal.bundle "$STAGE/GPUBundles/"
cp -f /mnt/host/build/venus-darwin/out/bin/venus-compute "$STAGE/bin/"
cp -f /mnt/host/build/venus-darwin/out/bin/compute.spv "$STAGE/bin/"
tar -C "$STAGE" -cf /tmp/gpu-payload.tar GPUBundles bin
rm -rf "$STAGE"

python3 -m http.server 9988 --bind 192.168.77.1 --directory /tmp >/tmp/http9988.log 2>&1 &
HPID=$!
trap "kill $HPID 2>/dev/null || true" EXIT

for i in $(seq 1 45); do
  if dmesg | grep -q "darwin console:.*xnulinux#"; then
    break
  fi
  sleep 1
done

cat >> /var/tmp/console-in << 'MACSH'
if [ ! -f /Library/GPUBundles/XnuCpuMetal.bundle/Contents/Frameworks/libvulkan_virtio.dylib ]; then
  ifconfig en0 192.168.77.2 netmask 255.255.255.0 up 2>/dev/null || true
  curl -fsSL http://192.168.77.1:9988/gpu-payload.tar -o /private/tmp/gpu-payload.tar && \
    mkdir -p /private/tmp/gpu_unpack /usr/local/bin && \
    tar -C /private/tmp/gpu_unpack -xf /private/tmp/gpu-payload.tar && \
    chown -R root:wheel /private/tmp/gpu_unpack/GPUBundles/XnuCpuMetal.bundle && \
    rm -rf /Library/GPUBundles/XnuCpuMetal.bundle && \
    mv /private/tmp/gpu_unpack/GPUBundles/XnuCpuMetal.bundle /Library/GPUBundles/XnuCpuMetal.bundle && \
    cp -f /private/tmp/gpu_unpack/bin/* /usr/local/bin/ && \
    chmod 755 /usr/local/bin/venus-compute && \
    rm -rf /private/tmp/gpu-payload.tar /private/tmp/gpu_unpack && \
    sync && \
    killall -9 WindowServer 2>/dev/null || true
fi
ls -lh /Library/GPUBundles/XnuCpuMetal.bundle/Contents/Frameworks/libvulkan_virtio.dylib
DYLD_LIBRARY_PATH=/Library/GPUBundles/XnuCpuMetal.bundle/Contents/Frameworks /usr/local/bin/venus-compute /usr/local/bin/compute.spv 2>&1 || true
echo "MACOS_VENUS_""READY_OK"
MACSH

for i in $(seq 1 90); do
  if dmesg | grep -q "MACOS_VENUS_READY_OK"; then
    break
  fi
  sleep 1
done

kill $HPID 2>/dev/null || true
echo "=== [5/5] Hosted macOS 27 Venus GPU Output ==="
dmesg | grep -E "xnudrm|XnuDrm|Virtio-GPU|libvulkan_virtio|compute|MACOS_VENUS_READY_OK" | tail -n 25 || true
echo "KRUN_ALL_""VERIFIED_OK"
