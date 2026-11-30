#!/bin/bash
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive
export POC=/workspace/xnulinux
export PATH=/usr/lib/llvm-21/bin:$PATH
mkdir -p /lib/firmware/xnu /workspace/dist/xnu /root/w

echo "[1/6] Installing Ubuntu 24.04 packages & LLVM 21..."
apt-get update -qq
apt-get install -y -qq sudo wget curl ca-certificates gnupg >/dev/null
if [ ! -x /usr/lib/llvm-21/bin/clang ]; then
  wget -qO- https://apt.llvm.org/llvm-snapshot.gpg.key | tee /etc/apt/trusted.gpg.d/apt.llvm.org.asc >/dev/null
  echo "deb http://apt.llvm.org/noble/ llvm-toolchain-noble-21 main" > /etc/apt/sources.list.d/llvm21.list
  apt-get update -qq
fi
apt-get install -y -qq build-essential autoconf automake libtool pkg-config git python3 python3-yaml python3-packaging \
  cmake ninja-build meson bison flex m4 unifdef tcsh pax libbsd-dev uuid-dev libssl-dev zlib1g-dev cpio xz-utils zstd \
  llvm-21 clang-21 lld-21 libmd-dev 7zip p7zip-full >/dev/null

echo "[2/6] Setting up macOS-DroidVM toolchain..."
cd /root/w
[ -d dvm ] || git clone -q https://github.com/Droid-VM/macOS-DroidVM dvm
cd dvm
python3 - <<'PY'
p='scripts/setup-env.py'; s=open(p).read()
a=s.find("    apple = linux / 'appleclang'"); b=s.find("    # bin26: the kernel's adapters")
if a>0 and b>a:
    s=s[:a]+"    # (xnupoc) no Darling/AppleClang: native_compile builds the kernel with host LLVM\n"+s[b:]
    open(p,'w').write(s)
s=open(p).read()
k="    (X / 'gunyah-linux.mk').write_text('\\n'.join(lines) + '\\n')"
if k in s and 'aarch64-linux-gnu' not in s:
    s=s.replace(k, k.replace("'\\n'.join(lines)", "'\\n'.join(lines).replace('x86_64-linux-gnu', 'aarch64-linux-gnu')"))
    open(p,'w').write(s)
PY

patch_cctools() {
  local d f T
  for d in $(find toolchains -type d -path '*/cctools/include/foreign' 2>/dev/null); do
    for f in $(grep -rl -E 'defined *\(__x86_64__\)' "$d"); do
      grep -q __aarch64__ "$f" || sed -i 's/defined *(__x86_64__)/defined(__x86_64__) || defined(__aarch64__)/g' "$f"
    done
    T=$d/mach/thread_status.h
    grep -q 'xnupoc' "$T" || sed -i 's|^typedef\tnatural_t\tthread_state_data_t\[THREAD_STATE_MAX\];|#ifndef THREAD_STATE_MAX /* xnupoc: aarch64 host */\n#define THREAD_STATE_MAX 144\n#endif\n&|' "$T"
  done
}

if [ ! -f /root/w/.toolchain_done ]; then
  python3 scripts/setup-env.py toolchain --jobs 16
  patch_cctools
  touch /root/w/.toolchain_done
else
  patch_cctools
fi

echo "[3/6] Fetching libclang_rt.cc_kext..."
A=toolchains/linux/appleclang; mkdir -p "$A"
[ -d "$A/apple-tools" ] || {
  python3 compat/xnu-linux/scripts/setup-appleclang.py fetch --directory "$A"
  python3 compat/xnu-linux/scripts/setup-appleclang.py extract --directory "$A"
}
ls "$A"/apple-tools/Library/Developer/CommandLineTools/usr/lib/clang/*/lib/darwin/ | grep cc_kext

echo "[4/6] Preparing xnu-12377 source tree & headers..."
if [ ! -f /root/w/.x12377_done ]; then
  python3 -c "import importlib.util as u; s = u.spec_from_file_location('setup_env', 'scripts/setup-env.py'); m = u.module_from_spec(s); s.loader.exec_module(m); m.kernel_tree()"
  D=out/k27/xnu/SETUP/decomment/decomment.c
  sed -i -E 's/^([[:space:]]*)char([[:space:]]+bufchar;)/\1int\2/' "$D"
  rm -f out/x12377/build/xnu/hdrs-obj/SETUP/decomment/decomment
  python3 scripts/setup-env.py x12377 --jobs 16
  touch /root/w/.x12377_done
fi

echo "[5/6] Building patched xnu-12377 kernel (vm-xnu-rebuild.sh)..."
POC="$POC" bash "$POC/scripts/vm-xnu-rebuild.sh"
cp /root/w/dvm/out/k27/kernel-k27.macho /workspace/dist/xnu/kernel-k27.macho

echo "[6/6] Building Apple-free kernel collection kc-free.bin (scripts/free-kc/build.sh)..."
OUT=/workspace/dist/xnu/kc-free.bin bash "$POC/scripts/free-kc/build.sh"
ls -lh /workspace/dist/xnu/kc-free.bin /workspace/dist/xnu/kernel-k27.macho
echo "BUILD_KC_FREE_SUCCESS"
