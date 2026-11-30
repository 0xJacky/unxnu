#!/bin/sh
set -eu

ROOT="/workspace/dist/xnu/root.tar.gz"
OUT="/workspace/dist/xnu/pd.img"
CONF="/workspace/dist/xnu/pd.conf"

if [ ! -s "$ROOT" ]; then
  echo "Missing $ROOT" >&2
  exit 1
fi

cd /work/pd
PATHS=$(cat /work/hfs-tool-paths.txt 2>/dev/null || nix build --no-link --print-out-paths --impure --expr 'let f = builtins.getFlake "/work/pd"; pkgs = f.inputs.nixpkgs.legacyPackages.x86_64-linux; in [ pkgs.hfsprogs pkgs.gptfdisk (pkgs.callPackage /work/pd/nix/pkgs/toolchain/libdmg-hfsplus.nix {}) ]')
for p in $PATHS; do
  PATH="$p/bin:$p/sbin:$PATH"
done
export PATH

WORK=$(mktemp -d /work/mkpd.XXXXXX)
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

STAGE="$WORK/stage"
mkdir -p "$STAGE"
echo "[1/4] Unpacking PureDarwin rootfs..."
tar -xzf "$ROOT" -C "$STAGE"

# Strip unused kernel/kext payloads if present to keep pd.img compact & fast
rm -rf "$STAGE/.fseventsd" "$STAGE/.Spotlight-V100" "$STAGE/System/Library/Kernels"

# Install xnulinux /sbin/fsck helper to remount HFS+ root read-write under launchd
mkdir -p "$STAGE/sbin" "$STAGE/var/empty"
chmod 0755 "$STAGE/var/empty"
cat > "$STAGE/sbin/fsck" <<'FSCK'
#!/bin/zsh
# xnulinux: remount the HFS+ root read-write
dev=$(/bin/df / | /bin/awk 'NR==2 {print $1}')
/sbin/mount -t hfs -o update,rw "$dev" / && echo "xnulinux: root $dev remounted read-write"
exit 0
FSCK
chmod 0755 "$STAGE/sbin/fsck"

# Drop case-only sibling alias symlinks for case-insensitive HFS+
find "$STAGE" -type l | while IFS= read -r link; do
  target=$(readlink "$link")
  case "$target" in
    */*) continue ;;
  esac
  base=$(basename "$link")
  lbase=$(printf '%s' "$base" | tr 'A-Z' 'a-z')
  ltarg=$(printf '%s' "$target" | tr 'A-Z' 'a-z')
  if [ "$lbase" = "$ltarg" ] && [ "$base" != "$target" ]; then
    echo "Dropping case-alias symlink $link -> $target"
    rm -f "$link"
  fi
done

echo "[2/4] Creating ustar archive (uid=0, gid=0, hardlinks dereferenced)..."
nix shell nixpkgs#gnutar nixpkgs#util-linux nixpkgs#coreutils -c sh -c '
  set -eu
  STAGE="$1"
  WORK="$2"
  OUT="$3"
  CONF="$4"

  tar --format=ustar --owner=0 --group=0 --hard-dereference -cf "$WORK/staging.tar" -C "$STAGE" .

  UUID=$(cat /proc/sys/kernel/random/uuid | tr "a-z" "A-Z")
  TOTAL_MB=768
  TOTAL_SECTORS=$((TOTAL_MB * 2048))
  START_SECTOR=2048
  ROOT_SECTORS=$((TOTAL_SECTORS - 4096))
  END_SECTOR=$((START_SECTOR + ROOT_SECTORS - 1))

  echo "[3/4] Formatting 768 MiB GPT + HFS+ volume (UUID=$UUID)..."
  rm -f "$WORK/root.img" "$WORK/pd.img"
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

  echo "[4/4] Assembling GPT disk image $OUT..."
  truncate -s $((TOTAL_SECTORS * 512)) "$WORK/pd.img"
  sgdisk -o -n "1:${START_SECTOR}:${END_SECTOR}" -t 1:af00 -c 1:PureDarwin -u "1:${UUID}" "$WORK/pd.img" >/dev/null
  dd if="$WORK/root.img" of="$WORK/pd.img" bs=512 seek="$START_SECTOR" count="$ROOT_SECTORS" conv=notrunc,sparse status=none

  mv -f "$WORK/pd.img" "$OUT"
  printf "ROOT_UUID=%s\nBOOT_UUID=%s\n" "$UUID" "$UUID" > "$CONF"
  ls -lh "$OUT" "$CONF"
  cat "$CONF"
' -- "$STAGE" "$WORK" "$OUT" "$CONF"

echo "BUILD_PD_IMG_SUCCESS"
