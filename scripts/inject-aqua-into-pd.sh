#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

SDK_TMP=$(mktemp -d)
cleanup() { rm -rf "$SDK_TMP"; }
trap cleanup EXIT

echo "[1/3] Extracting PureDarwin arm64 dylibs for linking..."
tar -xzf dist/xnu/root.tar.gz -C "$SDK_TMP" \
  ./usr/lib/libSystem.B.dylib \
  ./usr/lib/libIOKitCF.dylib \
  ./usr/lib/libCoreFoundation.dylib \
  ./usr/lib/libobjc.A.dylib \
  ./usr/lib/libFoundation.dylib \
  ./usr/lib/system

echo "[2/3] Compiling guest/unxnu_aqua_darwin.c against PureDarwin libSystem + libIOKitCF..."
mkdir -p dist/xnu/overlay/usr/bin dist/xnu/overlay/System/Library/LaunchDaemons
/usr/bin/clang -target arm64-apple-macos13.0 -mcpu=apple-a10 -O2 -fno-stack-protector \
  -L"$SDK_TMP/usr/lib" -Wl,-rpath,/usr/lib \
  -lSystem.B -lIOKitCF -lCoreFoundation \
  guest/unxnu_aqua_darwin.c -o dist/xnu/overlay/usr/bin/unxnu-aqua
codesign -s - -f dist/xnu/overlay/usr/bin/unxnu-aqua
otool -L dist/xnu/overlay/usr/bin/unxnu-aqua

cat > dist/xnu/overlay/System/Library/LaunchDaemons/org.unxnu.aqua.plist <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>org.unxnu.aqua</string>
    <key>ProgramArguments</key>
    <array>
        <string>/usr/bin/unxnu-aqua</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <false/>
</dict>
</plist>
PLIST

echo "[3/3] Updating pd.img inside Nix container with /usr/bin/unxnu-aqua + LaunchDaemon..."
docker run --rm --platform linux/amd64 \
  -v unxnu-nix-store:/nix \
  -v unxnu-pd-work:/work \
  -v "$ROOT_DIR":/workspace \
  nixos/nix:latest sh -c '
    set -eu
    PATHS=$(cat /work/hfs-tool-paths.txt)
    for p in $PATHS; do PATH="$p/bin:$p/sbin:$PATH"; done
    export PATH

    nix shell nixpkgs#gnutar nixpkgs#gzip nixpkgs#util-linux nixpkgs#coreutils -c sh -c '\''
      set -eu
      WORK=$(mktemp -d /work/mkpd_gui.XXXXXX)
      trap "rm -rf $WORK" EXIT
      STAGE="$WORK/stage"
      mkdir -p "$STAGE"
      tar -xzf /workspace/dist/xnu/root.tar.gz -C "$STAGE"
      cp -a /workspace/dist/xnu/overlay/. "$STAGE/"
      chmod 0755 "$STAGE/usr/bin/unxnu-aqua"
      chmod 0644 "$STAGE/System/Library/LaunchDaemons/org.unxnu.aqua.plist"

      find "$STAGE" -type l | while IFS= read -r link; do
        target=$(readlink "$link")
        case "$target" in */*) continue ;; esac
        base=$(basename "$link")
        lbase=$(printf "%s" "$base" | tr "A-Z" "a-z")
        ltarg=$(printf "%s" "$target" | tr "A-Z" "a-z")
        if [ "$lbase" = "$ltarg" ] && [ "$base" != "$target" ]; then rm -f "$link"; fi
      done

      tar --format=ustar --owner=0 --group=0 --hard-dereference -cf "$WORK/staging.tar" -C "$STAGE" .

      UUID=$(grep "^ROOT_UUID=" /workspace/dist/xnu/pd.conf | cut -d= -f2)
      TOTAL_SECTORS=$((768 * 2048))
      START_SECTOR=2048
      ROOT_SECTORS=$((TOTAL_SECTORS - 4096))
      END_SECTOR=$((START_SECTOR + ROOT_SECTORS - 1))

      truncate -s $((ROOT_SECTORS * 512)) "$WORK/root.img"
      mkfs.hfsplus -v PureDarwin "$WORK/root.img" >/dev/null
      hfsplus "$WORK/root.img" untar "$WORK/staging.tar" >/dev/null
      hfsplus "$WORK/root.img" ls /usr/bin | grep -q unxnu-aqua

      truncate -s $((TOTAL_SECTORS * 512)) "$WORK/pd.img"
      sgdisk -o -n "1:${START_SECTOR}:${END_SECTOR}" -t 1:af00 -c 1:PureDarwin -u "1:${UUID}" "$WORK/pd.img" >/dev/null
      dd if="$WORK/root.img" of="$WORK/pd.img" bs=512 seek="$START_SECTOR" count="$ROOT_SECTORS" conv=notrunc,sparse status=none
      mv -f "$WORK/pd.img" /workspace/dist/xnu/pd.img
      ls -lh /workspace/dist/xnu/pd.img
    '\''
  '
echo "INJECT_AQUA_SUCCESS"
