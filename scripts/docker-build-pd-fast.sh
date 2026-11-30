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
max-jobs = 4
cores = 12
EOF

cd /work/pd

echo "[1/3] Stripping unused QEMU kernelArm64VirtDebugBuild from splitBaseSystemArm64VirtMinimal..."
nix shell nixpkgs#python3 -c python3 - <<'PY'
p = "/work/pd/nix/arm64.nix"
s = open(p).read()
old = '    cp -a ${kernelArm64VirtDebugBuild}/. "$out/"\n    chmod -R u+w "$out"\n'
if old in s:
    s = s.replace(old, '    # skipped unused QEMU kernel for xnulinux kc-free.bin\n')
    open(p, "w").write(s)
    print("Patched arm64.nix successfully.")
else:
    print("arm64.nix already patched.")
PY

echo "[2/3] Building .#image-arm64-virt-minimal.systemTree at full CPU speed (log -> /work/nix-fast.log)..."
if ! nix build --impure .#image-arm64-virt-minimal.systemTree -o /work/result-tree > /work/nix-fast.log 2>&1; then
  echo "nix build failed! Last 60 lines of /work/nix-fast.log:" >&2
  tail -n 60 /work/nix-fast.log >&2
  exit 1
fi
echo "systemTree built: $(readlink -f /work/result-tree)"

echo "[3/3] Packaging PureDarwin HFS+ GPT disk (/workspace/dist/xnu/pd.img + pd.conf + root.tar.gz)..."
PATHS=$(cat /work/hfs-tool-paths.txt 2>/dev/null || nix build --no-link --print-out-paths --impure --expr 'let f = builtins.getFlake "/work/pd"; pkgs = f.inputs.nixpkgs.legacyPackages.x86_64-linux; in [ pkgs.hfsprogs pkgs.gptfdisk (pkgs.callPackage /work/pd/nix/pkgs/toolchain/libdmg-hfsplus.nix {}) ]')
for p in $PATHS; do
  PATH="$p/bin:$p/sbin:$PATH"
done
export PATH

nix shell nixpkgs#gnutar nixpkgs#gzip nixpkgs#util-linux nixpkgs#coreutils -c sh -c '
  set -eu
  WORK=$(mktemp -d /work/mkpd.XXXXXX)
  cleanup() { rm -rf "$WORK"; }
  trap cleanup EXIT

  STAGE="$WORK/stage"
  mkdir -p "$STAGE"
  cp -a /work/result-tree/. "$STAGE/"
  chmod -R u+w "$STAGE"

  rm -rf "$STAGE/.fseventsd" "$STAGE/.Spotlight-V100" "$STAGE/System/Library/Kernels" "$STAGE/System/Library/Extensions"
  mkdir -p "$STAGE/sbin" "$STAGE/var/empty"
  chmod 0755 "$STAGE/var/empty"

  cat > "$STAGE/sbin/fsck" <<'\''FSCK'\''
#!/bin/zsh
# xnulinux: remount the HFS+ root read-write
dev=$(/bin/df / | /bin/awk '\''NR==2 {print $1}'\'')
/sbin/mount -t hfs -o update,rw "$dev" / && echo "xnulinux: root $dev remounted read-write"
exit 0
FSCK
  chmod 0755 "$STAGE/sbin/fsck"

  # Save root.tar.gz for reproducibility
  tar --owner=0 --group=0 --numeric-owner -czf /workspace/dist/xnu/root.tar.gz -C "$STAGE" .

  # Drop case-only sibling alias symlinks for case-insensitive HFS+
  find "$STAGE" -type l | while IFS= read -r link; do
    target=$(readlink "$link")
    case "$target" in
      */*) continue ;;
    esac
    base=$(basename "$link")
    lbase=$(printf "%s" "$base" | tr "A-Z" "a-z")
    ltarg=$(printf "%s" "$target" | tr "A-Z" "a-z")
    if [ "$lbase" = "$ltarg" ] && [ "$base" != "$target" ]; then
      rm -f "$link"
    fi
  done

  tar --format=ustar --owner=0 --group=0 --hard-dereference -cf "$WORK/staging.tar" -C "$STAGE" .

  UUID=$(cat /proc/sys/kernel/random/uuid | tr "a-z" "A-Z")
  TOTAL_MB=768
  TOTAL_SECTORS=$((TOTAL_MB * 2048))
  START_SECTOR=2048
  ROOT_SECTORS=$((TOTAL_SECTORS - 4096))
  END_SECTOR=$((START_SECTOR + ROOT_SECTORS - 1))

  truncate -s $((ROOT_SECTORS * 512)) "$WORK/root.img"
  mkfs.hfsplus -v PureDarwin "$WORK/root.img" >/dev/null

  if ! hfsplus "$WORK/root.img" untar "$WORK/staging.tar" > "$WORK/untar.log" 2>&1; then
    echo "hfsplus untar failed:" >&2
    tail -n 40 "$WORK/untar.log" >&2
    exit 1
  fi

  hfsplus "$WORK/root.img" ls /usr/lib | grep -q libSystem.B.dylib
  hfsplus "$WORK/root.img" ls /bin | grep -q zsh
  hfsplus "$WORK/root.img" ls /sbin | grep -q fsck

  truncate -s $((TOTAL_SECTORS * 512)) "$WORK/pd.img"
  sgdisk -o -n "1:${START_SECTOR}:${END_SECTOR}" -t 1:af00 -c 1:PureDarwin -u "1:${UUID}" "$WORK/pd.img" >/dev/null
  dd if="$WORK/root.img" of="$WORK/pd.img" bs=512 seek="$START_SECTOR" count="$ROOT_SECTORS" conv=notrunc,sparse status=none

  mv -f "$WORK/pd.img" /workspace/dist/xnu/pd.img
  printf "ROOT_UUID=%s\nBOOT_UUID=%s\n" "$UUID" "$UUID" > /workspace/dist/xnu/pd.conf
  ls -lh /workspace/dist/xnu/pd.img /workspace/dist/xnu/pd.conf /workspace/dist/xnu/root.tar.gz
  cat /workspace/dist/xnu/pd.conf
'

echo "BUILD_PD_FAST_SUCCESS"
