#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the Apple ParavirtualizedGraphics kernel collection (kc-apple-pvg.bin) for Dual-Track UnXNU.

Combines:
  1. Apple's macOS 27.2 VirtualMac kernelcache (from IPSW or unpacked Mach-O): keeps keep.txt +
     IOGPUFamily + AppleParavirtIOSurface + AppleParavirtGPUIOGPUFamily.
  2. The hosted XNU kernel and non-GPU platform kexts (XnuCPU, XnuDisk, XnuEAN, XnuEthernet, XnuInput,
     XnuSysCfg) from an existing kc-apple.bin (omitting XnuDisplay, XnuCpuMetal, XnuDrm, which remain in
     kc-apple.bin for the cross-platform Venus/CPU track).
  3. Newly compiled XnuPVG.kext (AppleARMIODevice bridge for PGDevice + PGIOSurfaceHostDevice), verified
     against AppleARMIODevice's vtable slot-for-slot.
"""
import argparse
import ctypes
import json
import plistlib
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KCLINK_DIR = ROOT / 'xnulinux/scripts/kclink'
APPLE_KC_DIR = ROOT / 'xnulinux/scripts/apple-kc'
sys.path.insert(0, str(KCLINK_DIR))
sys.path.insert(0, str(APPLE_KC_DIR))

import im4p  # noqa: E402
import kextld  # noqa: E402
from kclink import (ADDRESS_KEYS, HEADER, Holes, KERNEL_ID, KERNEL_REGION, KEXT_REGION,  # noqa: E402
                    KC_PAGE, LC_DYLD_CHAINED_FIXUPS, LC_FILESET_ENTRY, LC_SEGMENT_64,
                    LC_SYMTAB, LC_UNIXTHREAD, MH_FILESET, NLIST, N_EXT, N_SECT, N_STAB,
                    N_TYPE, Fixup, Image, Segment, align, has_code, kc_read_fixups,
                    kc_write_fixups, prelink_xml, u64)

PVG_EXTRA_KEEP = [
    'com.apple.iokit.IOGPUFamily',
    'com.apple.iokit.AppleParavirtIOSurface',
    'com.apple.driver.AppleParavirtGPUIOGPUFamily',
]

RETAIN_NATIVE_BUNDLES = [
    'org.xnulinux.driver.XnuCPU',
    'org.xnulinux.driver.XnuDisk',
    'org.xnulinux.driver.XnuEAN',
    'org.xnulinux.driver.XnuEthernet',
    'org.xnulinux.driver.XnuInput',
    'org.xnulinux.driver.XnuSysCfg',
]

PATCH_PERSONALITIES = {
    'com.apple.iokit.IOTimeSyncFamily': {
        'IOTimeSyncRootService': {
            'IOResourceMatch': 'XnuEthernet',
        }
    }
}


def load_vma2_kernelcache(src: Path) -> bytes:
    if zipfile.is_zipfile(src):
        with zipfile.ZipFile(src) as z:
            raw = z.read('kernelcache.release.vma2')
    else:
        raw = src.read_bytes()
    if raw[:4] == b'\xcf\xfa\xed\xfe':
        return raw
    body, size = im4p.payload(raw)
    if body[:4] == b'bvx2':
        lib = ctypes.CDLL('/usr/lib/libcompression.dylib')
        lib.compression_decode_buffer.restype = ctypes.c_size_t
        lib.compression_decode_buffer.argtypes = [
            ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_int
        ]
        out = ctypes.create_string_buffer(size)
        got = lib.compression_decode_buffer(out, size, body, len(body), None, 0x801)
        if got != size:
            sys.exit(f'LZFSE decode size mismatch: {got} != {size}')
        return out.raw
    sys.exit(f'Unsupported kernelcache payload magic: {body[:8]!r}')


def compile_xnupvg(work_dir: Path) -> Path:
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    obj = work_dir / 'XnuPVG.o'
    src = ROOT / 'xnulinux/kexts/XnuPVG/XnuPVG.cpp'
    cmd = [
        'xcrun', '-sdk', 'macosx', 'clang++',
        '-arch', 'arm64e', '-mkernel', '-mmacosx-version-min=26.0',
        '-std=gnu++17', '-O2', '-Wall', '-Wextra',
        '-isystem', f'{sdk}/System/Library/Frameworks/Kernel.framework/Headers',
        '-DNeXT', '-DDRIVER_PRIVATE',
        '-c', str(src), '-o', str(obj),
    ]
    subprocess.run(cmd, check=True)
    return obj


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--base', required=True, help='Path to macOS 27.2 IPSW or unpacked kernelcache.release.vma2')
    ap.add_argument('--kc-apple', required=True, help='Path to existing kc-apple.bin')
    ap.add_argument('--output', required=True, help='Output kc-apple-pvg.bin path')
    ap.add_argument('--amfi-platform', type=int, default=26)
    args = ap.parse_args()

    bbuf = load_vma2_kernelcache(Path(args.base))
    obuf = Path(args.kc_apple).read_bytes()

    base = Image(bbuf)
    orig = Image(obuf)
    if base.filetype != MH_FILESET or orig.filetype != MH_FILESET:
        sys.exit('Both --base and --kc-apple must be MH_FILESET kernel collections')

    old_hdr = base.segments[0].vmaddr
    hdr = orig.segments[0].vmaddr
    slide = u64(hdr - old_hdr)

    regions = {s.name: [s.fileoff, s.fileoff + s.vmsize] for s in base.segments}
    old_entries = {n: Image(bbuf, fo) for n, va, fo in base.entries}
    orig_entries = {n: Image(obuf, fo) for n, va, fo in orig.entries}

    old_kernel = old_entries[KERNEL_ID]
    kernel = orig_entries[KERNEL_ID]

    binfo_seg = base.segment('__PRELINK_INFO')
    binfo = plistlib.loads(bbuf[binfo_seg.fileoff:binfo_seg.fileoff + binfo_seg.filesize].rstrip(b'\0'))
    oinfo_seg = orig.segment('__PRELINK_INFO')
    oinfo = plistlib.loads(obuf[oinfo_seg.fileoff:oinfo_seg.fileoff + oinfo_seg.filesize].rstrip(b'\0'))

    infos = {d['CFBundleIdentifier']: d for d in binfo['_PrelinkInfoDictionary']}
    orig_infos = {d['CFBundleIdentifier']: d for d in oinfo['_PrelinkInfoDictionary']}

    keep_roots = [
        ln.strip() for ln in (APPLE_KC_DIR / 'keep.txt').read_text().splitlines()
        if ln.strip() and not ln.startswith('#')
    ] + PVG_EXTRA_KEEP

    keep = set()
    todo = list(keep_roots)
    while todo:
        k = todo.pop()
        if k in keep:
            continue
        if k not in infos:
            sys.exit(f'{k}: not in base kernelcache')
        keep.add(k)
        todo += list(infos[k].get('OSBundleLibraries', {}))
    changed = True
    while changed:
        changed = False
        for k, d in infos.items():
            if k not in keep and not has_code(d) and all(
                lib in keep or (lib not in infos and lib == KERNEL_ID)
                for lib in d.get('OSBundleLibraries', {})
            ):
                keep.add(k)
                changed = True

    kept = [n for n, va, fo in base.entries if n in keep and n != KERNEL_ID]
    print(f'[kc-pvg] keeping {len(kept)} Apple kexts (including PVG + IOGPUFamily)')

    out = bytearray(align(max(len(bbuf), len(obuf)), KC_PAGE))
    holes = {name: Holes(a, b) for name, (a, b) in regions.items()}
    members = {name: [] for name in regions}

    def claim(region, start, size, who):
        members[region].append((start, start + size, who))
        holes[region].take(start, start + size)

    # 1. Claim hosted kernel span
    kspan = {}
    for s in kernel.segments:
        if s.name == '__LINKEDIT' or not s.vmsize:
            continue
        reg = KERNEL_REGION[s.name]
        a, b = kspan.get(reg, (1 << 64, 0))
        kspan[reg] = (min(a, s.vmaddr - hdr), max(b, s.vmaddr - hdr + s.vmsize))
    for reg, (a, b) in kspan.items():
        claim(reg, a, b - a, f'kernel in {reg}')
    pd = kernel.segment('__PRELINK_DATA')
    if pd is not None and regions['__DATA'][0] <= pd.vmaddr - hdr <= regions['__DATA'][1]:
        holes['__DATA'].take(regions['__DATA'][0], pd.vmaddr - hdr)

    # 2. Claim kept Apple kexts
    for n in kept:
        for s in old_entries[n].segments:
            if s.name != '__LINKEDIT' and s.vmsize:
                claim(KEXT_REGION.get(s.name, s.name), s.vmaddr - old_hdr, s.vmsize, f'{n} {s.name}')

    # 3. Claim retained native kexts from kc-apple.bin
    retained_spans = []
    for n in RETAIN_NATIVE_BUNDLES:
        if n not in orig_entries:
            sys.exit(f'Missing native kext {n} in {args.kc_apple}')
        for s in orig_entries[n].segments:
            if s.name != '__LINKEDIT' and s.vmsize:
                off = s.vmaddr - hdr
                claim(KEXT_REGION.get(s.name, s.name), off, s.vmsize, f'{n} {s.name}')
                retained_spans.append((off, off + s.vmsize))

    for reg, ms in members.items():
        ms.sort()
        for (a1, b1, w1), (a2, b2, w2) in zip(ms, ms[1:]):
            if a2 < b1:
                sys.exit(f'Overlap in {reg}: {w1} ({a1:#x}-{b1:#x}) vs {w2} ({a2:#x}-{b2:#x})')

    # 4. Collect fixups for kernel + retained native kexts from kc-apple.bin
    orig_fixups = kc_read_fixups(obuf, hdr, None)
    fixups = {}

    def in_kernel_or_retained(off):
        if any(a <= off < b for a, b in kspan.values()):
            return True
        return any(a <= off < b for a, b in retained_spans)

    for loc, fx in orig_fixups.items():
        if in_kernel_or_retained(loc):
            fixups[loc] = fx
    print(f'[kc-pvg] inherited {len(fixups)} kernel + platform native kext fixups')

    # 5. Collect fixups for kept Apple kexts from base kernelcache
    old_ksyms = {}
    for n, t, sc, d, v in old_kernel.symbols():
        if not t & N_STAB and (t & N_TYPE) == N_SECT:
            old_ksyms.setdefault(v, []).append(n)
    ksyms, kexports = {}, {}
    for n, t, sc, d, v in kernel.symbols():
        if not t & N_STAB and (t & N_TYPE) == N_SECT:
            if t & N_EXT:
                kexports[n] = ksyms[n] = v
            else:
                ksyms.setdefault(n, v)

    def in_old_kernel(va):
        return any(s.contains(va) for s in old_kernel.segments if s.name != '__LINKEDIT')

    kept_ranges = sorted(
        (s.vmaddr, s.vmaddr + s.vmsize, n)
        for n in kept for s in old_entries[n].segments
        if s.name != '__LINKEDIT' and s.vmsize
    )

    def kept_owner(va):
        lo, hi = 0, len(kept_ranges)
        while lo < hi:
            mid = (lo + hi) // 2
            if kept_ranges[mid][1] <= va:
                lo = mid + 1
            else:
                hi = mid
        if lo < len(kept_ranges) and kept_ranges[lo][0] <= va < kept_ranges[lo][1]:
            return kept_ranges[lo][2]
        return None

    rebinds = {}
    for ln in (APPLE_KC_DIR / 'rebind.txt').read_text().splitlines():
        ln = ln.strip()
        if not ln or ln.startswith('#'):
            continue
        a, sym = ln.split('=', 1)
        rebinds[int(a, 0) - old_hdr] = ksyms[sym]

    old_fixups = kc_read_fixups(bbuf, old_hdr, None)
    unbound = {}
    for loc, f in old_fixups.items():
        owner = kept_owner(old_hdr + loc)
        if owner is None:
            continue
        if loc in rebinds:
            fixups[loc] = Fixup(rebinds.pop(loc), f.key, f.div, f.addr_div)
            continue
        if kept_owner(f.target):
            fixups[loc] = Fixup(u64(f.target + slide), f.key, f.div, f.addr_div)
            continue
        if in_old_kernel(f.target):
            names = old_ksyms.get(f.target, [])
            new = next((kexports[n] for n in names if n in kexports), None)
            if new is None:
                new = next((ksyms[n] for n in names if n in ksyms), None)
            if new is None:
                unbound.setdefault(owner, set()).add(f'{names[0] if names else "?"} ({f.target:#x})')
                continue
            fixups[loc] = Fixup(new, f.key, f.div, f.addr_div)
            continue
        unbound.setdefault(owner, set()).add(f'{f.target:#x}')
    if unbound:
        sys.exit(f'Unbound pointers in kept kexts: {unbound}')

    # 6. Compile and link XnuPVG.kext with full vtable verification
    with tempfile.TemporaryDirectory() as td:
        tdir = Path(td)
        pvg_obj = compile_xnupvg(tdir)
        spec = json.loads((ROOT / 'xnulinux/kexts/XnuPVG/XnuPVG.json').read_text())
        kx = kextld.Kext(spec, [str(pvg_obj)])
        addrs = {}
        for seg, (size, al) in kx.layout().items():
            reg = KEXT_REGION[seg]
            off = holes[reg].fit(size, al)
            if off is None:
                sys.exit(f'No room for XnuPVG {seg}')
            members[reg].append((off, off + size, f'XnuPVG {seg}'))
            addrs[seg] = hdr + off
        kx.place(addrs, hdr)

        kept_exports = {}
        for n in kept:
            for name, v in old_entries[n].exports().items():
                kept_exports.setdefault(name, u64(v + slide))
        native_exports = {name: kx.addr_of(where) for name, where in kx.globals.items()}

        def resolve(name):
            for table in (native_exports, kexports, kept_exports, ksyms):
                if name in table:
                    return table[name]
            return None

        vt = spec['vtable']
        base_syms = {}
        for n, t, sc, d, v in old_entries[vt['base_kext']].symbols():
            if not t & N_STAB and (t & N_TYPE) == N_SECT:
                base_syms.setdefault(n, set()).add(u64(v + slide))
        vt_sym = f'__ZTV{len(vt["base"])}{vt["base"]}'
        vt_addr = next(iter(base_syms[vt_sym]))
        vt_end = min(v for vs in base_syms.values() for v in vs if v > vt_addr)
        bvt = (vt_addr, (vt_end - vt_addr - 16) // 8)

        def slot(j):
            a, cnt = bvt
            if not 0 <= j < cnt:
                return None
            fx = fixups.get(a + 16 + 8 * j - hdr)
            return fx.target if fx else None

        r = kx.link(resolve, slot)
        nvt = kx.vtable()
        own = [(kx.segs[s]['addr'], kx.segs[s]['addr'] + kx.segs[s]['size']) for s in kx.segs if kx.segs[s]['size']]
        bad = []
        for j in range(vt['slots']):
            if j in vt.get('ignore_slots', []):
                continue
            fx = r['fixups'].get(nvt + 16 + 8 * j)
            t = fx.target if fx else None
            if t is not None and any(a <= t < b for a, b in own):
                continue
            if t != slot(j):
                bad.append(j)
        print(f'[kc-pvg] vtable check {vt["class"]} vs {vt["base"]}: {len(bad)} problem slots')
        if bad:
            sys.exit(f'vtable mismatch at slots: {bad}')
        for va, fx in r['fixups'].items():
            fixups[va - hdr] = fx

    # 7. Write segment bytes: kept Apple kexts + base __LINKEDIT + kernel + retained native kexts
    out = out[:len(bbuf)]
    if len(out) < align(len(bbuf), KC_PAGE):
        out += b'\0' * (align(len(bbuf), KC_PAGE) - len(out))

    for n in kept:
        for s in old_entries[n].segments:
            if s.name != '__LINKEDIT' and s.filesize:
                out[s.fileoff:s.fileoff + s.filesize] = bbuf[s.fileoff:s.fileoff + s.filesize]
    le = base.segment('__LINKEDIT')
    out[le.fileoff:len(bbuf)] = bbuf[le.fileoff:]

    for s in kernel.segments:
        if s.name != '__LINKEDIT' and s.filesize:
            off = s.vmaddr - hdr
            out[off:off + s.filesize] = obuf[s.fileoff:s.fileoff + s.filesize]

    for n in RETAIN_NATIVE_BUNDLES:
        for s in orig_entries[n].segments:
            if s.name != '__LINKEDIT' and s.filesize:
                off = s.vmaddr - hdr
                out[off:off + s.filesize] = obuf[s.fileoff:s.fileoff + s.filesize]

    # Slide kept Apple kexts
    for n in kept:
        img = Image(out, old_entries[n].off)
        p = img.off + HEADER.size
        for cmd, raw in img.cmds:
            if cmd == LC_SEGMENT_64:
                seg = Segment(raw)
                seg.vmaddr = u64(seg.vmaddr + slide)
                for sec in seg.sections:
                    sec.addr = u64(sec.addr + slide)
                out[p:p + len(raw)] = seg.pack()
            p += len(raw)
        if img.symtab:
            symoff, nsyms = img.symtab[:2]
            for i in range(nsyms):
                o = symoff + NLIST.size * i
                typ, value = out[o + 4], struct.unpack_from('<Q', out, o + 8)[0]
                if not typ & N_STAB and (typ & N_TYPE) == N_SECT:
                    struct.pack_into('<Q', out, o + 8, u64(value + slide))
        d = infos[n]
        kmod = d.get('_PrelinkKmodInfo')
        if kmod:
            o = u64(kmod) - old_hdr + kextld.KMOD_ADDRESS
            a = struct.unpack_from('<Q', out, o)[0]
            if a:
                struct.pack_into('<Q', out, o, u64(a + slide))

    # Append kernel symbols from orig
    symoff, nsyms, stroff, strsize = kernel.symtab
    k_symoff = len(out)
    out += obuf[symoff:symoff + NLIST.size * nsyms]
    k_stroff = len(out)
    out += obuf[stroff:stroff + strsize]
    out += b'\0' * (align(len(out), 8) - len(out))
    k_le = (k_symoff, len(out) - k_symoff)

    # Update kernel LC_SYMTAB in out
    koff = kernel.segment('__TEXT').vmaddr - hdr
    kimg = Image(out, koff)
    kp = koff + HEADER.size
    for cmd, raw in kimg.cmds:
        if cmd == LC_SYMTAB:
            out[kp:kp + 24] = struct.pack('<IIIIII', LC_SYMTAB, 24, k_symoff, nsyms, k_stroff, strsize)
        kp += len(raw)

    # Build PrelinkInfoDictionary
    prelink_entries = []
    for d in binfo['_PrelinkInfoDictionary']:
        k = d['CFBundleIdentifier']
        if k not in keep:
            continue
        d = dict(d)
        if has_code(d):
            for key in ADDRESS_KEYS:
                if key in d:
                    d[key] = kextld.signed(u64(d[key] + slide))
        if k in PATCH_PERSONALITIES:
            d['IOKitPersonalities'] = dict(d.get('IOKitPersonalities', {}))
            for pers, keys in PATCH_PERSONALITIES[k].items():
                d['IOKitPersonalities'][pers] = {**d['IOKitPersonalities'][pers], **keys}
        prelink_entries.append(d)

    for n in RETAIN_NATIVE_BUNDLES:
        prelink_entries.append(dict(orig_infos[n]))
    prelink_entries.append(kx.plist(kx.out[('__DATA', '__data')].addr))

    new_info = dict(binfo)
    new_info['_PrelinkInfoDictionary'] = prelink_entries
    plist = prelink_xml(new_info)

    pi = regions['__PRELINK_INFO']
    pi[1] = pi[0] + align(len(plist), KC_PAGE)
    for reg, ms in members.items():
        if ms and reg not in ('__LINKEDIT',):
            regions[reg][0] = min(regions[reg][0], min(a for a, b, w in ms))
            regions[reg][1] = max(regions[reg][1], align(max(b for a, b, w in ms), KC_PAGE))
    order = sorted(regions.items(), key=lambda kv: kv[1][0])
    for (n1, (a1, b1)), (n2, (a2, b2)) in zip(order, order[1:]):
        if a2 < b1:
            sys.exit(f'Top segments {n1} ({a1:#x}-{b1:#x}) and {n2} ({a2:#x}-{b2:#x}) overlap')

    out[pi[0]:pi[0] + len(plist)] = plist
    if pi[0] + len(plist) < pi[1]:
        out[pi[0] + len(plist):pi[1]] = b'\0' * (pi[1] - (pi[0] + len(plist)))

    # Write XnuPVG segments and header
    for seg, b in r['segments'].items():
        off = kx.segs[seg]['addr'] - hdr
        out[off:off + len(b)] = b
    xh = kx.header((hdr + k_le[0], k_le[0], k_le[1]))
    xoff = kx.segs['__TEXT']['addr'] - hdr
    out[xoff:xoff + len(xh)] = xh

    # Write chained fixups
    top = [(s.name, regions[s.name][0], regions[s.name][1] - regions[s.name][0]) for s in base.segments]
    blob = kc_write_fixups(out, hdr, top, fixups)
    fix_off = len(out)
    out += blob
    out += b'\0' * (align(len(out), KC_PAGE) - len(out))
    regions['__LINKEDIT'][1] = len(out)

    le_start = min(
        [k_symoff] +
        [old_entries[n].segment('__LINKEDIT').fileoff for n in kept if old_entries[n].segment('__LINKEDIT')]
    )
    all_entry_offs = (
        [koff] +
        [old_entries[n].off for n in kept] +
        [orig_entries[n].off for n in RETAIN_NATIVE_BUNDLES] +
        [xoff]
    )
    for off in all_entry_offs:
        img = Image(out, off)
        p = off + HEADER.size
        for cmd, raw in img.cmds:
            if cmd == LC_SEGMENT_64 and Segment(raw).name == '__LINKEDIT':
                seg = Segment(raw)
                seg.vmaddr, seg.fileoff = hdr + le_start, le_start
                seg.vmsize = seg.filesize = len(out) - le_start
                out[p:p + len(raw)] = seg.pack()
            p += len(raw)

    tcmds = []
    for cmd, raw in base.cmds:
        if cmd == LC_UNIXTHREAD:
            raw = orig.cmd(LC_UNIXTHREAD)
        elif cmd == LC_DYLD_CHAINED_FIXUPS:
            raw = struct.pack('<IIII', LC_DYLD_CHAINED_FIXUPS, 16, fix_off, len(blob))
        elif cmd == LC_SEGMENT_64:
            s = Segment(raw)
            a, size = regions[s.name][0], regions[s.name][1] - regions[s.name][0]
            s.vmaddr, s.vmsize, s.fileoff, s.filesize = hdr + a, size, a, size
            for sec in s.sections:
                sec.addr, sec.size, sec.offset = s.vmaddr, (len(plist) if s.name == '__PRELINK_INFO' else size), a
            raw = s.pack()
        elif cmd == LC_FILESET_ENTRY:
            continue
        tcmds.append(raw)

    fileset = (
        [(KERNEL_ID, kernel.segment('__TEXT').vmaddr)] +
        [(n, u64(old_entries[n].segment('__TEXT').vmaddr + slide)) for n in kept] +
        [(n, orig_entries[n].segment('__TEXT').vmaddr) for n in RETAIN_NATIVE_BUNDLES] +
        [(spec['bundle'], kx.segs['__TEXT']['addr'])]
    )
    for name, va in fileset:
        nm = name.encode() + b'\0'
        size = align(32 + len(nm), 8)
        tcmds.append(struct.pack('<IIQQII', LC_FILESET_ENTRY, size, va, va - hdr, 32, 0) + nm.ljust(size - 32, b'\0'))

    body = b''.join(tcmds)
    if HEADER.size + len(body) > regions['__TEXT'][1]:
        sys.exit('Top load commands overflow __TEXT')
    magic, cpu, sub, ft, _, _, flags, res = HEADER.unpack_from(bbuf, 0)
    out[0:regions['__TEXT'][1]] = (
        HEADER.pack(magic, cpu, sub, ft, len(tcmds), len(body), flags, res) + body
    ).ljust(regions['__TEXT'][1], b'\0')

    out_path = Path(args.output)
    out_path.write_bytes(out)

    # Apply AMFI platform patch (macOS 27.2 AMFI -> disk platform 26)
    subprocess.run(
        [sys.executable, str(ROOT / 'xnulinux/scripts/kc-amfi-platform.py'), str(out_path), str(args.amfi_platform)],
        check=True,
    )
    print(f'[kc-pvg] wrote {out_path}: {len(out):#x} bytes ({len(fileset)} fileset entries, {len(fixups)} fixups)')


if __name__ == '__main__':
    main()
