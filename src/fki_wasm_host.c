// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * fki_wasm_host.c — Pure EL0 (FKI_CAP_EL0 / LINUX64_ABI_VERSION 5) Host Engine in Wasm64
 *
 * Boots Apple's real open-source xnu-12377 kernel collection (kc-free.bin: XNU + MbedTLS
 * corecrypto + PureDarwin AMFI/pthread/IOStorageFamily/HFSEncodings/hfs + XnuCPU/XnuDisk/XnuDrm)
 * and AFK-surf/PureDarwin's real arm64 userland (dyld, libSystem, launchd, zsh, toybox)
 * inside two isolated kwemu CPU instances (g_fki_kcpu for TTBR1 XNU kernel, g_fki_ucpu for
 * TTBR0 EL0 user threads) over JSPI async block & console I/O.
 */

#include <stdint.h>
#include <stddef.h>
#include "../unkernel/include/kw_emu.h"
#include "../xnulinux/xnu-ko/adt.h"
#include "../xnulinux/xnu-patches/include/linux64_abi.h"

/* ---- Wasm Host Imports ---------------------------------------------------- */
__attribute__((import_module("env"), import_name("host_write")))
extern void host_write(const char *buf, size_t len);

__attribute__((import_module("env"), import_name("host_sleep_async")))
extern void host_sleep_async(uint32_t ms);

__attribute__((import_module("env"), import_name("host_time_ns")))
extern uint64_t host_time_ns(void);

__attribute__((import_module("env"), import_name("host_random")))
extern void host_random(uint8_t *buf, size_t len);

__attribute__((import_module("env"), import_name("host_disk_size")))
extern uint64_t host_disk_size(void);

__attribute__((import_module("env"), import_name("host_disk_rw")))
extern long host_disk_rw(int32_t write, uint8_t *buf, size_t len, uint64_t off);

__attribute__((import_module("env"), import_name("host_console_poll")))
extern long host_console_poll(char *buf, size_t max_len);

/* Provided by unxnu_kernel.c */
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern int memcmp(const void *a, const void *b, size_t n);
extern size_t k_strlen(const char *s);
extern int k_strcmp(const char *a, const char *b);
extern int k_strncmp(const char *a, const char *b, size_t n);

/* ---- Logging Helpers ------------------------------------------------------ */
static void fki_puts(const char *s) {
    host_write(s, k_strlen(s));
}

static void fki_put_hex(uint64_t v) {
    char out[18];
    out[0] = '0'; out[1] = 'x';
    for (int i = 0; i < 16; i++) out[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    host_write(out, 18);
}

static void fki_put_dec(uint64_t v) {
    char buf[24], out[24];
    int i = 0;
    if (v == 0) { host_write("0", 1); return; }
    while (v > 0) { buf[i++] = (char)('0' + (v % 10)); v /= 10; }
    for (int j = 0; j < i; j++) out[j] = buf[i - 1 - j];
    host_write(out, (size_t)i);
}

static void fki_log_kv(const char *k, uint64_t v) {
    fki_puts("\x1b[90m[fki-wasm] ");
    fki_puts(k);
    fki_puts(" = ");
    fki_put_hex(v);
    fki_puts("\x1b[0m\n");
}

/* ---- Constants & Static Arenas -------------------------------------------- */
#define PAGE_SHIFT 12
#define PAGE_SIZE  4096ULL
#define PAGE_MASK  4095ULL
#define SZ_2M      0x200000ULL

#define XNU_FAKE_PHYS   0x800000000ULL
#define FKI_BOOT_STK_VA 0xffffffeffffe0000ULL
#define FKI_BOOT_STK_SZ (64ULL * 1024ULL)
#define FKI_TRAMP_VA    0xffffffeffffff000ULL

/* 120 MiB staging buffer for kc-free.bin (~71 MiB) and IPSW kc-apple.bin (~86 MiB) */
#define FKI_KC_CAP      (120ULL * 1024ULL * 1024ULL)
/* 480 MiB synthetic DRAM for XNU image (~90 MiB) + GOP FB + ram_mb (up to 368 MiB) */
#define FKI_DRAM_CAP    (480ULL * 1024ULL * 1024ULL)
/* 16,384 x 4 KiB = 64 MiB recyclable Sv48 page-table frame pool */
#define FKI_PT_CAP      16384U
/* Up to 256 concurrent hosted user address spaces (pmap->linux64_as) */
#define FKI_MAX_AS      256U
/* Up to 16 concurrent KMAP_TXN rollback transactions */
#define FKI_MAX_TXNS    16U

/* 960x600x32bpp XNU GOP Video Framebuffer (PE_state.video + XnuDisplay + XnuDrm zero-copy) */
#define FKI_FB_W        960U
#define FKI_FB_H        600U
#define FKI_FB_BYTES    (FKI_FB_W * FKI_FB_H * 4U)
#define FKI_FB_ALLOC    ((FKI_FB_BYTES + 0x3fffULL) & ~0x3fffULL)

struct fki_input_ev {
    uint16_t type;
    uint16_t code;
    int32_t  value;
};
static struct fki_input_ev g_fki_in_q[512];
static uint32_t g_fki_in_head = 0;
static uint32_t g_fki_in_tail = 0;
static uint64_t g_fb_off      = 0;
static uint32_t g_fki_fb_seq  = 0;
static uint64_t g_fki_fb_hash = 0;
static int      g_drm_gui_mapped = 0;
static uint8_t  g_fki_fb_rgba[FKI_FB_BYTES] __attribute__((aligned(16)));

static uint8_t g_kcpu_buf[KW_CPU_SIZE] __attribute__((aligned(16)));
static uint8_t g_ucpu_buf[KW_CPU_SIZE] __attribute__((aligned(16)));
#define g_fki_kcpu ((struct kw_cpu *)g_kcpu_buf)
#define g_fki_ucpu ((struct kw_cpu *)g_ucpu_buf)

static struct kw_regs g_fki_kregs __attribute__((aligned(16)));
static struct kw_regs g_fki_uregs __attribute__((aligned(16)));

static uint8_t g_kc_buf[FKI_KC_CAP] __attribute__((aligned(4096)));
static uint8_t g_xnu_dram[FKI_DRAM_CAP] __attribute__((aligned(4096)));
static uint8_t g_boot_stack[FKI_BOOT_STK_SZ] __attribute__((aligned(4096)));
static uint8_t g_tramp_page[PAGE_SIZE] __attribute__((aligned(4096)));
static uint8_t g_io_bounce[1024 * 1024] __attribute__((aligned(4096)));
static uint8_t g_keystore_ram[1024 * 1024] __attribute__((aligned(16)));

static uint8_t g_pt_frames[FKI_PT_CAP][PAGE_SIZE] __attribute__((aligned(4096)));
static uint32_t g_pt_free_stack[FKI_PT_CAP];
static uint32_t g_pt_free_top = 0;
static uint32_t g_pt_used = 0;

/* Sv48 PTE bits */
#define PTE_V   (1ULL << 0)
#define PTE_R   (1ULL << 1)
#define PTE_W   (1ULL << 2)
#define PTE_X   (1ULL << 3)
#define PTE_U   (1ULL << 4)
#define PTE_A   (1ULL << 6)
#define PTE_D   (1ULL << 7)
#define PPN_MASK ((1ULL << 44) - 1ULL)

static void pt_pool_reset(void) {
    g_pt_free_top = 0;
    /* Reserve slot 0 as null sentinel */
    for (uint32_t i = FKI_PT_CAP - 1; i >= 1; i--) {
        g_pt_free_stack[g_pt_free_top++] = i;
    }
    g_pt_used = 0;
}

static uint64_t pt_alloc(void) {
    if (g_pt_free_top == 0) return 0;
    uint32_t idx = g_pt_free_stack[--g_pt_free_top];
    g_pt_used++;
    void *p = &g_pt_frames[idx][0];
    memset(p, 0, PAGE_SIZE);
    return (uint64_t)(uintptr_t)p;
}

static void pt_free(uint64_t pt_pa) {
    uintptr_t base = (uintptr_t)&g_pt_frames[0][0];
    uintptr_t end  = (uintptr_t)&g_pt_frames[FKI_PT_CAP][0];
    if (pt_pa < base || pt_pa >= end) return;
    uint32_t idx = (uint32_t)((pt_pa - base) >> PAGE_SHIFT);
    if (idx >= 1 && idx < FKI_PT_CAP && g_pt_free_top < FKI_PT_CAP) {
        g_pt_free_stack[g_pt_free_top++] = idx;
        if (g_pt_used > 0) g_pt_used--;
    }
}

/* Recursively release L3->L2->L1->L0 Sv48 page-table hierarchy of a user AS */
static void pt_free_tree(uint64_t table_pa, int level) {
    if (!table_pa) return;
    if (level > 0) {
        uint64_t *entries = (uint64_t *)(uintptr_t)table_pa;
        for (int i = 0; i < 512; i++) {
            uint64_t e = entries[i];
            if ((e & PTE_V) && !(e & (PTE_R | PTE_W | PTE_X))) {
                uint64_t child = ((e >> 10) & PPN_MASK) << PAGE_SHIFT;
                pt_free_tree(child, level - 1);
            }
        }
    }
    pt_free(table_pa);
}

static uint64_t *sv48_walk(uint64_t root_pa, uint64_t va, int create) {
    uint64_t table = root_pa;
    for (int level = 3; level > 0; level--) {
        uint64_t idx = (va >> (PAGE_SHIFT + 9 * level)) & 511ULL;
        uint64_t *pte = (uint64_t *)(uintptr_t)(table + idx * 8);
        if (!(*pte & PTE_V)) {
            if (!create) return NULL;
            uint64_t next_pa = pt_alloc();
            if (!next_pa) return NULL;
            *pte = ((next_pa >> PAGE_SHIFT) << 10) | PTE_V;
        }
        table = ((*pte >> 10) & PPN_MASK) << PAGE_SHIFT;
    }
    uint64_t idx0 = (va >> PAGE_SHIFT) & 511ULL;
    return (uint64_t *)(uintptr_t)(table + idx0 * 8);
}

static int sv48_map_page(uint64_t root_pa, uint64_t va, uint64_t host_gpa, uint64_t flags, int *changed_out) {
    uint64_t *pte = sv48_walk(root_pa, va, 1);
    if (!pte) return -12; /* -ENOMEM */
    uint64_t want = ((host_gpa >> PAGE_SHIFT) << 10) | flags | PTE_V | PTE_A | ((flags & PTE_W) ? PTE_D : 0);
    if (*pte != want) {
        *pte = want;
        if (changed_out) *changed_out = 1;
    }
    return 0;
}

static void sv48_unmap_page(uint64_t root_pa, uint64_t va) {
    uint64_t *pte = sv48_walk(root_pa, va, 0);
    if (pte) *pte = 0;
}

/* ---- Hosted State --------------------------------------------------------- */
static uint64_t g_fki_kpgd = 0;
static uint64_t g_aperture_va = LINUX64_EL0_APERTURE_VA;
static uint64_t g_dram_size = 0;
static uint64_t g_alias_va = 0;
static uint64_t g_alias_size = 0;

static char g_root_uuid[40] = "";
static char g_model_name[32] = "VirtualMac2,1";
static int  g_ram_mb = 320;
static int  g_vm16k = 1;
static int  g_quiet_console = 1;
static volatile int g_stop_requested = 0;

/* Telemetry counters exported to JS */
static uint64_t g_fki_stats[10];
static uint64_t g_upcall_count = 0;
static uint64_t g_kmap_calls = 0;
static uint64_t g_as_map_calls = 0;
static uint64_t g_utcb_runs = 0;
static uint64_t g_user_syscalls = 0;
static uint64_t g_user_faults = 0;
static uint64_t g_disk_bytes = 0;
static uint32_t g_active_as_count = 0;

/* PAC key domains */
static const uint64_t g_xnu_kern_keys[10] = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, /* IA */
    0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL, /* IB */
    0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, /* DA */
    0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL, /* DB */
    0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL  /* GA */
};
static const uint64_t g_xnu_user_base_keys[10] = {
    0x736f6d6570736575ULL, 0x646f72616e646f6dULL, /* IA */
    0x6c7967656e657261ULL, 0x7465646279746573ULL, /* IB */
    0xdeadbeefcafebabeULL, 0x0123456789abcdefULL, /* DA */
    0xfedcba9876543210ULL, 0x1337c0de42424242ULL, /* DB */
    0xa5a5a5a55a5a5a5aULL, 0x9988776655443322ULL  /* GA */
};

/* User Address Space Table */
struct fki_as_slot {
    int      used;
    uint64_t pgd;
    uint64_t gen;
};
static struct fki_as_slot g_as_table[FKI_MAX_AS];
static uint64_t g_as_next_gen = 1;

/* Active UTCB state on CPU 0 */
static uint64_t g_utcb_as_handle = 0;
static uint64_t g_utcb_as_gen = 0;
static uint64_t g_utcb_thread_id = 0;
static int      g_utcb_fpu_live = 0;
static int      g_utcb_disable_jop = -1;
static uint64_t g_utcb_rop_pid = ~0ULL;
static uint64_t g_utcb_jop_pid = ~0ULL;
static int      g_utcb_faulted_regs_live = 0;

/* KMAP_TXN table */
struct fki_txn_slot {
    int      used;
    uint64_t va;
    uint64_t size;
};
static struct fki_txn_slot g_txns[FKI_MAX_TXNS];

/* ---- XNU Physical & Kernel Virtual Memory Helpers ------------------------- */
static inline int xpa_to_gpa(uint64_t xpa, uint64_t *gpa_out) {
    if (xpa < XNU_FAKE_PHYS) return -22;
    uint64_t off = xpa - XNU_FAKE_PHYS;
    if (off >= g_dram_size) return -22;
    *gpa_out = (uint64_t)(uintptr_t)&g_xnu_dram[off];
    return 0;
}

static inline int va_is_permanent(uint64_t va, uint64_t size) {
    uint64_t end = va + size;
    if (end < va) return 1;
    if (va < g_aperture_va + g_dram_size && end > g_aperture_va) return 1;
    if (g_alias_size && va < g_alias_va + g_alias_size && end > g_alias_va) return 1;
    return 0;
}

static inline uint8_t *kva_page_ptr(uint64_t kva) {
    /* Fast path for permanent linear aperture and static kernel alias */
    if (kva >= g_aperture_va && kva < g_aperture_va + g_dram_size) {
        return &g_xnu_dram[kva - g_aperture_va];
    }
    if (g_alias_size && kva >= g_alias_va && kva < g_alias_va + g_alias_size) {
        return &g_xnu_dram[kva - g_alias_va];
    }
    if ((kva >> 48) != 0xffffULL) return NULL;
    uint64_t *pte = sv48_walk(g_fki_kpgd, kva, 0);
    if (!pte || !(*pte & PTE_V)) return NULL;
    uint64_t gpa = (((*pte >> 10) & PPN_MASK) << PAGE_SHIFT) + (kva & PAGE_MASK);
    return (uint8_t *)(uintptr_t)gpa;
}

static int kva_read(void *dst, uint64_t kva, size_t len) {
    uint8_t *d = (uint8_t *)dst;
    while (len > 0) {
        uint8_t *p = kva_page_ptr(kva);
        if (!p) return -14; /* -EFAULT */
        size_t chunk = PAGE_SIZE - (kva & PAGE_MASK);
        if (chunk > len) chunk = len;
        memcpy(d, p, chunk);
        d += chunk; kva += chunk; len -= chunk;
    }
    return 0;
}

static int kva_write(uint64_t kva, const void *src, size_t len) {
    const uint8_t *s = (const uint8_t *)src;
    while (len > 0) {
        uint8_t *p = kva_page_ptr(kva);
        if (!p) return -14; /* -EFAULT */
        size_t chunk = PAGE_SIZE - (kva & PAGE_MASK);
        if (chunk > len) chunk = len;
        memcpy(p, s, chunk);
        s += chunk; kva += chunk; len -= chunk;
    }
    return 0;
}

/* ---- Mach-O MH_FILESET Loader (adapted from xnulinux/xnu-ko/macho.c) ------ */
#define MH_MAGIC_64      0xfeedfacfU
#define MH_FILESET       12U
#define LC_SEGMENT_64    0x19U
#define LC_SYMTAB        0x2U
#define LC_FILESET_ENTRY 0x80000035U

#define S_ATTR_PURE_INSTRUCTIONS 0x80000000U
#define S_ATTR_SOME_INSTRUCTIONS 0x00000400U

struct kc_mh64 {
    uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};
struct kc_lc {
    uint32_t cmd, cmdsize;
};
struct kc_seg64 {
    uint32_t cmd, cmdsize;
    char segname[16];
    uint64_t vmaddr, vmsize, fileoff, filesize;
    uint32_t maxprot, initprot, nsects, flags;
};
struct kc_sect64 {
    char sectname[16], segname[16];
    uint64_t addr, size;
    uint32_t offset, align, reloff, nreloc, flags, r1, r2, r3;
};
struct kc_symtab {
    uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize;
};
struct kc_nlist64 {
    uint32_t n_strx;
    uint8_t  n_type, n_sect;
    uint16_t n_desc;
    uint64_t n_value;
};
struct kc_fileset_entry {
    uint32_t cmd, cmdsize;
    uint64_t vmaddr, fileoff;
    uint32_t entry_id, reserved;
};

struct kc_image {
    const uint8_t *file;
    size_t         file_size;
    uint64_t       vmlow, vmhigh;
    uint32_t       filetype;
    uint64_t       kernel_mh;
    const struct kc_symtab *symtab;
};

static int cstr_bounded_eq(const char *s, size_t max_len, const char *want) {
    for (size_t i = 0; i < max_len; i++) {
        if (s[i] != want[i]) return 0;
        if (s[i] == '\0') return 1;
    }
    return 0;
}

static int kc_parse(struct kc_image *im, const uint8_t *file, size_t size) {
    memset(im, 0, sizeof(*im));
    if (!file || size < sizeof(struct kc_mh64)) return -8;
    const struct kc_mh64 *mh = (const struct kc_mh64 *)file;
    if (mh->magic != MH_MAGIC_64 || mh->sizeofcmds > size - sizeof(*mh)) return -8;
    im->file = file;
    im->file_size = size;
    im->filetype = mh->filetype;
    im->vmlow = ~0ULL;
    im->vmhigh = 0;

    const uint8_t *p = file + sizeof(*mh);
    const uint8_t *end = p + mh->sizeofcmds;
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        if ((size_t)(end - p) < sizeof(struct kc_lc)) return -8;
        const struct kc_lc *l = (const struct kc_lc *)p;
        if (l->cmdsize < sizeof(struct kc_lc) || l->cmdsize > (size_t)(end - p)) return -8;
        if (l->cmd == LC_SEGMENT_64) {
            if (l->cmdsize < sizeof(struct kc_seg64)) return -8;
            const struct kc_seg64 *s = (const struct kc_seg64 *)l;
            if (!s->vmsize || !k_strncmp(s->segname, "__PAGEZERO", 16)) { p += l->cmdsize; continue; }
            if (s->filesize > s->vmsize || s->fileoff > size || s->filesize > size - s->fileoff) return -8;
            if (s->vmaddr < im->vmlow) im->vmlow = s->vmaddr;
            if (s->vmaddr + s->vmsize > im->vmhigh) im->vmhigh = s->vmaddr + s->vmsize;
        } else if (l->cmd == LC_SYMTAB && mh->filetype != MH_FILESET) {
            if (l->cmdsize < sizeof(struct kc_symtab)) return -8;
            im->symtab = (const struct kc_symtab *)l;
        } else if (l->cmd == LC_FILESET_ENTRY && mh->filetype == MH_FILESET) {
            if (l->cmdsize < sizeof(struct kc_fileset_entry)) return -8;
            const struct kc_fileset_entry *fe = (const struct kc_fileset_entry *)l;
            if (fe->entry_id < fe->cmdsize &&
                cstr_bounded_eq((const char *)fe + fe->entry_id, fe->cmdsize - fe->entry_id, "com.apple.kernel")) {
                if (fe->fileoff > size || size - fe->fileoff < sizeof(struct kc_mh64)) return -8;
                const struct kc_mh64 *kh = (const struct kc_mh64 *)(file + fe->fileoff);
                if (kh->magic != MH_MAGIC_64 || kh->sizeofcmds > size - fe->fileoff - sizeof(*kh)) return -8;
                im->kernel_mh = fe->vmaddr;
                const uint8_t *kp = (const uint8_t *)(kh + 1);
                const uint8_t *ke = kp + kh->sizeofcmds;
                for (uint32_t ki = 0; ki < kh->ncmds && (size_t)(ke - kp) >= sizeof(struct kc_lc); ki++) {
                    const struct kc_lc *kl = (const struct kc_lc *)kp;
                    if (kl->cmdsize < sizeof(struct kc_lc) || kl->cmdsize > (size_t)(ke - kp)) break;
                    if (kl->cmd == LC_SYMTAB && kl->cmdsize >= sizeof(struct kc_symtab)) {
                        im->symtab = (const struct kc_symtab *)kl;
                    }
                    kp += kl->cmdsize;
                }
            }
        }
        p += l->cmdsize;
    }
    if (im->vmhigh <= im->vmlow || !im->symtab) return -8;
    const struct kc_symtab *st = im->symtab;
    if ((size_t)st->symoff > size || (size_t)st->nsyms > (size - st->symoff) / sizeof(struct kc_nlist64) ||
        (size_t)st->stroff > size || (size_t)st->strsize > size - st->stroff)
        return -8;
    return 0;
}

static int kc_copy_segments(const struct kc_image *im, uint8_t *dst_vmlow) {
    const struct kc_mh64 *mh = (const struct kc_mh64 *)im->file;
    const uint8_t *p = im->file + sizeof(*mh);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct kc_lc *l = (const struct kc_lc *)p;
        if (l->cmd == LC_SEGMENT_64) {
            const struct kc_seg64 *s = (const struct kc_seg64 *)l;
            if (s->vmsize && s->filesize && k_strncmp(s->segname, "__PAGEZERO", 16) != 0) {
                memcpy(dst_vmlow + (s->vmaddr - im->vmlow), im->file + s->fileoff, (size_t)s->filesize);
            }
        }
        p += l->cmdsize;
    }
    return 0;
}

/* Patch UBSan minimal soft-trap `brk #0xff00` -> `nop` in executable sections */
static uint64_t kc_patch_ubsan_mh(const struct kc_image *im, const struct kc_mh64 *mh, uint8_t *dst_vmlow) {
    uint64_t patched = 0;
    size_t mh_off = (size_t)((const uint8_t *)mh - im->file);
    if (mh_off > im->file_size || im->file_size - mh_off < sizeof(*mh) || mh->magic != MH_MAGIC_64) return 0;
    if (mh->sizeofcmds > im->file_size - mh_off - sizeof(*mh)) return 0;
    const uint8_t *p = (const uint8_t *)(mh + 1);
    const uint8_t *end = p + mh->sizeofcmds;
    for (uint32_t ci = 0; ci < mh->ncmds && (size_t)(end - p) >= sizeof(struct kc_lc); ci++) {
        const struct kc_lc *l = (const struct kc_lc *)p;
        if (l->cmdsize < sizeof(struct kc_lc) || l->cmdsize > (size_t)(end - p)) break;
        if (l->cmd == LC_SEGMENT_64 && l->cmdsize >= sizeof(struct kc_seg64)) {
            const struct kc_seg64 *s = (const struct kc_seg64 *)l;
            if (s->vmsize && (s->initprot & 4) &&
                (size_t)s->nsects <= (l->cmdsize - sizeof(*s)) / sizeof(struct kc_sect64)) {
                const struct kc_sect64 *sc = (const struct kc_sect64 *)(s + 1);
                for (uint32_t si = 0; si < s->nsects; si++) {
                    if (!(sc[si].flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))) continue;
                    if (!sc[si].size || sc[si].addr < im->vmlow || sc[si].addr + sc[si].size > im->vmhigh) continue;
                    uint32_t *ins = (uint32_t *)(dst_vmlow + (sc[si].addr - im->vmlow));
                    uint64_t cnt = sc[si].size / 4;
                    for (uint64_t k = 0; k < cnt; k++) {
                        if (ins[k] == 0xd43fe000U) { /* brk #0xff00 */
                            ins[k] = 0xd503201fU;    /* nop */
                            patched++;
                        }
                    }
                }
            }
        }
        p += l->cmdsize;
    }
    return patched;
}

static uint64_t kc_sym(const struct kc_image *im, const char *name) {
    const struct kc_symtab *st = im->symtab;
    if (!st) return 0;
    const struct kc_nlist64 *nl = (const struct kc_nlist64 *)(im->file + st->symoff);
    const char *strs = (const char *)im->file + st->stroff;
    for (uint32_t i = 0; i < st->nsyms; i++) {
        if ((nl[i].n_type & 0x0e) != 0x0e || nl[i].n_strx >= st->strsize) continue;
        if (cstr_bounded_eq(strs + nl[i].n_strx, st->strsize - nl[i].n_strx, name)) {
            if (nl[i].n_value >= im->vmlow && nl[i].n_value < im->vmhigh)
                return nl[i].n_value;
        }
    }
    return 0;
}

/* ---- boot_args_v2 & Apple Device Tree Builder (matches xnulinux xnu_main.c) */
#define BOOT_LINE 1024
struct xnu_boot_args_v2 {
    uint16_t Revision, Version;
    uint64_t virtBase, physBase, memSize, topOfKernelData;
    struct { uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth; } Video;
    uint32_t machineType;
    uint64_t deviceTreeP;
    uint32_t deviceTreeLength;
    char     CommandLine[BOOT_LINE];
    uint64_t bootFlags, memSizeActual;
};

static uint64_t build_xnu_boot(uint8_t *dram_base, uint64_t window_va, uint64_t phys, uint64_t dram_sz,
                               uint64_t image_off, uint64_t image_size, uint64_t *top_phys_out) {
    uint64_t off_args = (image_off + image_size + 0x3fffULL) & ~0x3fffULL;
    uint64_t off_dt   = off_args + 0x4000ULL;
    struct xnu_boot_args_v2 *ba = (struct xnu_boot_args_v2 *)(dram_base + off_args);
    memset(ba, 0, sizeof(*ba));

    uint8_t seed[256];
    host_random(seed, sizeof(seed));

    char root_matching[256];
    memset(root_matching, 0, sizeof(root_matching));
    int has_uuid = (k_strlen(g_root_uuid) == 36);
    if (has_uuid) {
        static const char pre[] = "<dict><key>IOProviderClass</key><string>IOMedia</string><key>IOPropertyMatch</key>"
                                  "<dict><key>UUID</key><string>";
        static const char post[] = "</string></dict></dict>";
        memcpy(root_matching, pre, sizeof(pre) - 1);
        memcpy(root_matching + sizeof(pre) - 1, g_root_uuid, 36);
        memcpy(root_matching + sizeof(pre) - 1 + 36, post, sizeof(post));
    }

    struct adt a;
    adt_init(&a, dram_base + off_dt, 0x40000);
    adt_node(&a, 3, 7); /* / */
    adt_prop_str(&a, "name", "device-tree");
    {
        char compat[96];
        static const char own[] = "xnulinux,linux64";
        size_t n = sizeof(own), m = k_strlen(g_model_name);
        memcpy(compat, own, n);
        if (m && n + m + 1 <= sizeof(compat)) {
            memcpy(compat + n, g_model_name, m + 1);
            n += m + 1;
        }
        adt_prop(&a, "compatible", compat, (unsigned)n);
    }
    adt_prop_str(&a, "model", g_model_name);

    /* /chosen */
    unsigned chosen_props = 22 + (has_uuid ? 3 : 0);
    adt_node(&a, chosen_props, 3);
    if (has_uuid) {
        adt_prop_str(&a, "root-matching", root_matching);
        adt_prop_str(&a, "boot-uuid", g_root_uuid);
        adt_prop_str(&a, "apfs-preboot-uuid", g_root_uuid);
    }
    adt_prop_str(&a, "name", "chosen");
    adt_prop_u64(&a, "dram-base", phys);
    adt_prop_u64(&a, "dram-size", dram_sz);
    adt_prop(&a, "random-seed", seed, sizeof(seed));
    adt_prop_str(&a, "firmware-version", "unxnu-wasm64-fki");
    adt_prop_u32(&a, "debug-enabled", 1);
    {
        static const uint8_t zero48[48];
        adt_prop(&a, "boot-manifest-hash", zero48, sizeof(zero48));
    }
    {
        static uint8_t nvram[0x10000];
        memset(nvram, 0, sizeof(nvram));
        adt_prop_u32(&a, "nvram-bank-size", sizeof(nvram));
        adt_prop_u32(&a, "nvram-bank-count", 1);
        adt_prop_u32(&a, "nvram-current-bank", 0);
        adt_prop(&a, "nvram-proxy-data", nvram, sizeof(nvram));
    }
    adt_prop_str(&a, "crypto-hash-method", "sha2-384");
    adt_prop_u32(&a, "chip-id", 0xfe00);
    adt_prop_u32(&a, "board-id", 0x20);
    adt_prop_u64(&a, "unique-chip-id", 0x0000554e584e5557ULL);
    adt_prop_u32(&a, "chip-epoch", 0);
    adt_prop_u32(&a, "security-domain", 1);
    adt_prop_u32(&a, "certificate-production-status", 0);
    adt_prop_u32(&a, "certificate-security-mode", 0);
    adt_prop_u32(&a, "effective-production-status-ap", 0);
    adt_prop_u32(&a, "effective-security-mode-ap", 0);
    adt_prop_u32(&a, "mix-n-match-prevention-status", 0);

    /* /chosen/memory-map */
    adt_node(&a, 1, 0);
    adt_prop_str(&a, "name", "memory-map");

    /* /chosen/manifest-properties */
    adt_node(&a, 1, 0);
    adt_prop_str(&a, "name", "manifest-properties");

    /* /chosen/asmb */
    adt_node(&a, 3, 0);
    adt_prop_str(&a, "name", "asmb");
    adt_prop_u64(&a, "lp-sip0", 0x2);
    adt_prop_u32(&a, "lp-sip1", 1);

    /* /cpus/cpu0 (1 GHz nominal CNTVCT_EL0 scaled to 24 MHz via droidvm-timebase-hz) */
    adt_node(&a, 1, 1);
    adt_prop_str(&a, "name", "cpus");
    adt_node(&a, 6, 0);
    adt_prop_str(&a, "name", "cpu0");
    adt_prop_str(&a, "compatible", "xnulinux,cpu");
    adt_prop_str(&a, "state", "running");
    adt_prop_u32(&a, "reg", 0);
    adt_prop_u64(&a, "timebase-frequency", 1000000000ULL);
    adt_prop_u32(&a, "cluster-type", 'P');

    /* /defaults */
    adt_node(&a, 1, 0);
    adt_prop_str(&a, "name", "defaults");

    /* /product */
    adt_node(&a, 5, 0);
    adt_prop_str(&a, "name", "product");
    adt_prop_str(&a, "sub-product-type", g_model_name);
    adt_prop_str(&a, "unique-model", g_model_name);
    adt_prop_str(&a, "product-name", "UnXNU Wasm64");
    adt_prop_str(&a, "product-soc-name", "Apple Silicon (kwemu wasm64)");

    /* /sgx */
    adt_node(&a, 3, 0);
    adt_prop_str(&a, "name", "sgx");
    adt_prop_str(&a, "device_type", "sgx");
    adt_prop_str(&a, "compatible", "xnulinux,gpu");

    /* /options */
    adt_node(&a, 1, 0);
    adt_prop_str(&a, "name", "options");

    /* /arm-io + /arm-io/gpu ("paravirtualizedgraphics,gpu" for IOMobileFramebuffer & XnuDisplay) */
    adt_node(&a, 3, 1);
    adt_prop_str(&a, "name", "arm-io");
    adt_prop_str(&a, "device_type", "linux64-io");
    {
        uint64_t ranges[3] = { 0, 0x7000000000ULL, 0x10000000ULL };
        adt_prop(&a, "ranges", ranges, sizeof(ranges));
    }
    adt_node(&a, 2, 0);
    adt_prop_str(&a, "name", "gpu");
    adt_prop_str(&a, "compatible", "paravirtualizedgraphics,gpu");

    if (a.err) return 0;
    uint64_t dt_len = adt_size(&a);
    uint64_t off_fb = (off_dt + dt_len + 0x3fffULL) & ~0x3fffULL;

    /* Initialize 960x600x32bpp BGRA GOP scanout framebuffer in synthetic DRAM */
    uint32_t *fb_px = (uint32_t *)(dram_base + off_fb);
    for (uint32_t i = 0; i < (FKI_FB_W * FKI_FB_H); i++) fb_px[i] = 0xff0d1117U;
    g_fb_off = off_fb;

    ba->Revision = 2;
    ba->Version  = 2;
    ba->virtBase = window_va;
    ba->physBase = phys;
    ba->memSize  = dram_sz;
    ba->memSizeActual = dram_sz;
    ba->Video.v_baseAddr = phys + off_fb;
    ba->Video.v_display  = 0;
    ba->Video.v_rowBytes = FKI_FB_W * 4ULL;
    ba->Video.v_width    = FKI_FB_W;
    ba->Video.v_height   = FKI_FB_H;
    ba->Video.v_depth    = 32;
    ba->topOfKernelData  = phys + off_fb + FKI_FB_ALLOC;
    ba->deviceTreeP = window_va + off_dt;
    ba->deviceTreeLength = (uint32_t)dt_len;

    const char *base_cmd = g_vm16k
        ? "debug=0x8 -v vc-text=1 -noprogress serial=0 startup_debug=1 vm_compression_limit=393216 linux64_vm16k=1 ml-timeout-debug-ack-scale=100 droidvm-timebase-hz=24000000 amfi_get_out_of_my_way=1 lp-sip0=2050"
        : "debug=0x8 -v vc-text=1 -noprogress serial=0 startup_debug=1 vm_compression_limit=1572864 ml-timeout-debug-ack-scale=100 droidvm-timebase-hz=24000000 amfi_get_out_of_my_way=1 lp-sip0=2050";
    memcpy(ba->CommandLine, base_cmd, k_strlen(base_cmd) + 1);

    if (top_phys_out) *top_phys_out = ba->topOfKernelData;
    return window_va + off_args;
}

/* ---- User PAC Key Derivation & Execution ---------------------------------- */
static void derive_user_pac_keys(uint64_t rop_pid, uint64_t jop_pid, uint64_t out[10]) {
    for (int i = 0; i < 10; i++) out[i] = g_xnu_user_base_keys[i];
    uint64_t jmix = jop_pid * 0x9e3779b97f4a7c15ULL;
    uint64_t rmix = rop_pid * 0x9e3779b97f4a7c15ULL;
    out[0] ^= jop_pid; out[1] ^= jmix; /* IA */
    out[2] ^= rop_pid; out[3] ^= rmix; /* IB */
    out[4] ^= jop_pid; out[5] ^= jmix; /* DA */
    out[6] ^= rop_pid; out[7] ^= rmix; /* DB */
    out[8] ^= jop_pid; out[9] ^= jmix; /* GA */
}

static inline uint64_t strip_user_ptr(uint64_t v) {
    return ((v >> 55) & 1ULL) ? (v | 0xffff000000000000ULL) : (v & 0x0000ffffffffffffULL);
}

/* ---- Quiet Console Line Filter (matches xnu_main.c) ----------------------- */
static int is_quiet_line(const char *l, size_t n) {
    static const char *const pfx[] = {
        "com.apple.xpc.launchd|", "kmutil: AppleImage4", "cryptexd: AppleImage4",
        "ACMTRM", "ACM:", "AppleCredentialManagerUserClient",
        "hfs: set hardlink bit", "Couldn't alloc class", "  dynamic: platformVersion"
    };
    for (size_t i = 0; i < sizeof(pfx) / sizeof(pfx[0]); i++) {
        size_t k = 0;
        while (pfx[i][k] && k < n && l[k] == pfx[i][k]) k++;
        if (!pfx[i][k]) return 1;
    }
    for (size_t k = 0; k + 16 <= n; k++) {
        if (!k_strncmp(l + k, "triggered unnest", 16)) return 1;
    }
    return 0;
}

/* ---- Execute User Thread Slice on g_fki_ucpu ------------------------------ */
static int run_utcb_slice(struct fki_as_slot *as, struct linux64_utcb_req *q, int is_resume) {
    if (g_utcb_as_handle != q->as_handle || g_utcb_as_gen != as->gen) {
        kw_set_pgd(g_fki_ucpu, as->pgd);
        g_utcb_as_handle = q->as_handle;
        g_utcb_as_gen    = as->gen;
    }
    int djop = q->disable_jop ? 1 : 0;
    if (g_utcb_disable_jop != djop || g_utcb_rop_pid != q->rop_pid || g_utcb_jop_pid != q->jop_pid) {
        uint64_t ukeys[10];
        derive_user_pac_keys(q->rop_pid, q->jop_pid, ukeys);
        kw_set_pac_keys(g_fki_ucpu, ukeys, djop ? 0ULL : 0x1fULL);
        g_utcb_disable_jop = djop;
        g_utcb_rop_pid     = q->rop_pid;
        g_utcb_jop_pid     = q->jop_pid;
    }

    if (!is_resume) {
        if (q->fpu_dirty || g_utcb_thread_id != q->thread_id) {
            if (!q->neon_ptr) return -22;
            uint8_t nbuf[520];
            if (kva_read(nbuf, q->neon_ptr, 520) != 0) return -14;
            memcpy(g_fki_uregs.v, nbuf, 512);
            memcpy(&g_fki_uregs.fpsr, nbuf + 512, 4);
            memcpy(&g_fki_uregs.fpcr, nbuf + 516, 4);
            g_utcb_thread_id = q->thread_id;
            g_utcb_fpu_live  = 0;
            q->fpu_dirty     = 0;
        }
        for (int i = 0; i < 31; i++) g_fki_uregs.x[i] = q->x[i];
        g_fki_uregs.sp        = q->sp;
        g_fki_uregs.pc        = q->pc;
        g_fki_uregs.nzcv      = (uint32_t)(q->pstate & 0xf0000000ULL);
        g_fki_uregs.tpidr_el0 = q->tpidr;
    } else if (!g_utcb_faulted_regs_live) {
        /* Fallback if resume requested without stashed fault regs */
        for (int i = 0; i < 31; i++) g_fki_uregs.x[i] = q->x[i];
        g_fki_uregs.sp        = q->sp;
        g_fki_uregs.pc        = q->pc;
        g_fki_uregs.nzcv      = (uint32_t)(q->pstate & 0xf0000000ULL);
        g_fki_uregs.tpidr_el0 = q->tpidr;
    }

    kw_set_tpidrro(g_fki_ucpu, q->tpidrro);
    kw_clear_reservation(g_fki_ucpu);

    /* Synchronize unified 1 GHz CNTVCT_EL0 monotonic clock before running user code */
    uint64_t k_now = kw_get_cntvct(g_fki_kcpu);
    kw_set_cntvct_offset(g_fki_ucpu, k_now - g_fki_ucpu->icount);
    uint64_t u_ic0 = g_fki_ucpu->icount;

    g_fki_ucpu->budget = 250000ULL;
    uint32_t ev = kw_run(g_fki_ucpu, &g_fki_uregs);

    /* Advance kernel CNTVCT_EL0 by the instructions user space retired */
    uint64_t u_retired = g_fki_ucpu->icount - u_ic0;
    uint64_t k_off_new = (k_now + u_retired) - g_fki_kcpu->icount;
    kw_set_cntvct_offset(g_fki_kcpu, k_off_new);

    g_utcb_fpu_live = 1;
    g_utcb_runs++;

    if (ev == KW_EV_FAULT) {
        g_user_faults++;
        g_utcb_faulted_regs_live = 1;
        uint64_t fva = g_fki_ucpu->ev.addr;
        uint32_t acc = g_fki_ucpu->ev.access;
        uint64_t *pte = ((fva >> 48) == 0 || (acc != KW_ACCESS_EXEC && ((fva >> 48) & 0xff) == 0))
            ? sv48_walk(as->pgd, fva & 0x0000ffffffffffffULL, 0) : NULL;
        uint64_t fsc = (pte && (*pte & PTE_V)) ? 0x0fULL /* permission L3 */ : 0x07ULL /* translation L3 */;
        uint64_t esr;
        if (acc == KW_ACCESS_EXEC) {
            esr = (0x20ULL << 26) | (1ULL << 25) | fsc;
        } else {
            uint64_t wnr = (acc == KW_ACCESS_WRITE) ? (1ULL << 6) : 0ULL;
            esr = (0x24ULL << 26) | (1ULL << 25) | wnr | fsc;
        }
        q->stop_kind  = LINUX64_STOP_PAGEFAULT;
        q->fault_addr = fva;
        q->fault_ip   = g_fki_uregs.pc;
        q->esr        = esr;
        return 0;
    }

    /* Full stop: sync GP registers back into q */
    g_utcb_faulted_regs_live = 0;
    for (int i = 0; i < 31; i++) q->x[i] = g_fki_uregs.x[i];
    q->sp     = g_fki_uregs.sp;
    q->pc     = g_fki_uregs.pc;
    q->pstate = (uint64_t)(g_fki_uregs.nzcv & 0xf0000000U);
    q->tpidr  = g_fki_uregs.tpidr_el0;

    if (ev == KW_EV_SYSCALL) {
        g_user_syscalls++;
        uint32_t imm = kw_last_svc_imm(g_fki_ucpu) & 0xffffU;
        q->stop_kind  = LINUX64_STOP_SYSCALL;
        q->esr        = (0x15ULL << 26) | (1ULL << 25) | (uint64_t)imm;
        q->fault_ip   = g_fki_uregs.pc;
        q->fault_addr = 0;
    } else if (ev == KW_EV_BUDGET || ev == KW_EV_INTERRUPT) {
        q->stop_kind  = LINUX64_STOP_INTERRUPT;
        q->esr        = ~0ULL;
        q->fault_ip   = g_fki_uregs.pc;
        q->fault_addr = 0;
    } else if (ev == KW_EV_BREAKPOINT) {
        uint64_t imm16 = (g_fki_ucpu->ev.insn >> 5) & 0xffffULL;
        q->stop_kind  = LINUX64_STOP_EXCEPTION;
        q->esr        = (0x3cULL << 26) | (1ULL << 25) | imm16;
        q->fault_ip   = g_fki_uregs.pc;
        q->fault_addr = g_fki_uregs.pc;
    } else if (ev == KW_EV_MISALIGNED) {
        q->stop_kind  = LINUX64_STOP_EXCEPTION;
        q->esr        = (g_fki_ucpu->ev.addr == g_fki_uregs.pc)
            ? ((0x22ULL << 26) | (1ULL << 25))
            : ((0x24ULL << 26) | (1ULL << 25) | 0x21ULL);
        q->fault_ip   = g_fki_uregs.pc;
        q->fault_addr = g_fki_ucpu->ev.addr;
    } else { /* KW_EV_ILLEGAL */
        q->stop_kind  = LINUX64_STOP_EXCEPTION;
        q->esr        = (1ULL << 25); /* EC=0x00 unknown reason */
        q->fault_ip   = g_fki_uregs.pc;
        q->fault_addr = g_fki_uregs.pc;
    }
    return 0;
}

/* ---- LINUX64_ABI v5 Upcall Handler ---------------------------------------- */
static uint64_t g_last_yield_ns = 0;

static void maybe_yield_event_loop(void) {
    uint64_t now = host_time_ns();
    if (now - g_last_yield_ns >= 25000000ULL) { /* 25 ms (~40 Hz live UI streaming) */
        g_last_yield_ns = now;
        host_sleep_async(0);
    }
}

static long fki_handle_upcall(uint64_t call, uint64_t a1, uint64_t a2) {
    g_upcall_count++;
    if (g_stop_requested) {
        fki_puts("\n\x1b[33m[fki-wasm] Run stopped by host request.\x1b[0m\n");
        return 1;
    }

    switch (call) {
    case LINUX64_CALL_KMAP: {
        g_kmap_calls++;
        struct linux64_map_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        if (q.size == 0) {
            q.result = 0;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        if ((q.va | q.pa | q.size) & PAGE_MASK) {
            q.result = -22;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        /* Identity mappings inside permanent aperture or static alias are already RWX */
        if (q.va >= g_aperture_va && q.va + q.size <= g_aperture_va + g_dram_size &&
            q.pa >= XNU_FAKE_PHYS && (q.va - g_aperture_va) == (q.pa - XNU_FAKE_PHYS)) {
            q.result = 0;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        if (g_alias_size && q.va >= g_alias_va && q.va + q.size <= g_alias_va + g_alias_size &&
            q.pa >= XNU_FAKE_PHYS && (q.va - g_alias_va) == (q.pa - XNU_FAKE_PHYS)) {
            q.result = 0;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        if (va_is_permanent(q.va, q.size)) {
            q.result = -16; /* -EBUSY */
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        uint64_t flags = 0;
        if (q.prot & LINUX64_PROT_READ)  flags |= PTE_R;
        if (q.prot & LINUX64_PROT_WRITE) flags |= PTE_R | PTE_W;
        if (q.prot & LINUX64_PROT_EXEC)  flags |= PTE_X;
        if (!flags) {
            for (uint64_t o = 0; o < q.size; o += PAGE_SIZE) sv48_unmap_page(g_fki_kpgd, q.va + o);
            kw_flush_tlb_range(g_fki_kcpu, q.va, q.va + q.size);
            q.result = 0;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        int err = 0;
        for (uint64_t o = 0; o < q.size; o += PAGE_SIZE) {
            uint64_t gpa = 0;
            err = xpa_to_gpa(q.pa + o, &gpa);
            if (err != 0) break;
            err = sv48_map_page(g_fki_kpgd, q.va + o, gpa, flags, NULL);
            if (err != 0) break;
        }
        kw_flush_tlb_range(g_fki_kcpu, q.va, q.va + q.size);
        q.result = err;
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_KUNMAP: {
        struct linux64_map_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        if (q.size && !((q.va | q.size) & PAGE_MASK)) {
            for (uint64_t o = 0; o < q.size; o += PAGE_SIZE) {
                uint64_t cva = q.va + o;
                if (va_is_permanent(cva, PAGE_SIZE)) continue;
                sv48_unmap_page(g_fki_kpgd, cva);
            }
            kw_flush_tlb_range(g_fki_kcpu, q.va, q.va + q.size);
        }
        q.result = 0;
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_KFLUSH:
        kw_flush_tlb_all(g_fki_kcpu);
        return 0;

    case LINUX64_CALL_KMAP_TXN: {
        struct linux64_map_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        if (q.prot == LINUX64_KMAP_TXN_BEGIN) {
            int slot = -1;
            for (int i = 0; i < (int)FKI_MAX_TXNS; i++) {
                if (!g_txns[i].used) { slot = i; break; }
            }
            if (slot < 0) {
                q.as_handle = 0;
                q.result = -12;
            } else {
                g_txns[slot].used = 1;
                g_txns[slot].va   = q.va;
                g_txns[slot].size = q.size;
                for (uint64_t o = 0; o < q.size; o += PAGE_SIZE) {
                    uint64_t cva = q.va + o;
                    if (!va_is_permanent(cva, PAGE_SIZE)) sv48_unmap_page(g_fki_kpgd, cva);
                }
                kw_flush_tlb_range(g_fki_kcpu, q.va, q.va + q.size);
                q.as_handle = (uint64_t)(slot + 1);
                q.result = 0;
            }
        } else if (q.prot == LINUX64_KMAP_TXN_RESTORE) {
            q.result = 0;
        } else if (q.prot == LINUX64_KMAP_TXN_END) {
            if (q.as_handle >= 1 && q.as_handle <= FKI_MAX_TXNS) {
                g_txns[q.as_handle - 1].used = 0;
            }
            q.result = 0;
        } else {
            q.result = -22;
        }
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_AS_CREATE: {
        struct linux64_map_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        int slot = -1;
        for (int i = 0; i < (int)FKI_MAX_AS; i++) {
            if (!g_as_table[i].used) { slot = i; break; }
        }
        if (slot < 0) {
            q.as_handle = 0;
            q.result = -12;
        } else {
            uint64_t pgd = pt_alloc();
            if (!pgd) {
                q.as_handle = 0;
                q.result = -12;
            } else {
                g_as_table[slot].used = 1;
                g_as_table[slot].pgd  = pgd;
                g_as_table[slot].gen  = g_as_next_gen++;
                g_active_as_count++;
                q.as_handle = (uint64_t)(slot + 1);
                q.result = 0;
            }
        }
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_AS_DESTROY: {
        struct linux64_map_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        if (q.as_handle >= 1 && q.as_handle <= FKI_MAX_AS) {
            struct fki_as_slot *as = &g_as_table[q.as_handle - 1];
            if (as->used) {
                if (g_utcb_as_handle == q.as_handle) {
                    kw_set_pgd(g_fki_ucpu, 0);
                    g_utcb_as_handle = 0;
                }
                pt_free_tree(as->pgd, 3);
                as->pgd  = 0;
                as->used = 0;
                if (g_active_as_count > 0) g_active_as_count--;
            }
        }
        q.as_handle = 0;
        q.result = 0;
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_AS_MAP: {
        g_as_map_calls++;
        struct linux64_map_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        if (q.as_handle < 1 || q.as_handle > FKI_MAX_AS || !g_as_table[q.as_handle - 1].used) {
            q.result = -22;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        if ((q.va | q.pa | q.size) & PAGE_MASK) {
            q.result = -22;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        struct fki_as_slot *as = &g_as_table[q.as_handle - 1];
        uint64_t flags = PTE_U;
        if (q.prot & LINUX64_PROT_READ)  flags |= PTE_R;
        if (q.prot & LINUX64_PROT_WRITE) flags |= PTE_R | PTE_W;
        if (q.prot & LINUX64_PROT_EXEC)  flags |= PTE_X;
        if (flags == PTE_U) {
            for (uint64_t o = 0; o < q.size; o += PAGE_SIZE) sv48_unmap_page(as->pgd, q.va + o);
            if (g_utcb_as_handle == q.as_handle) kw_flush_tlb_range(g_fki_ucpu, q.va, q.va + q.size);
            q.result = 0;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        int err = 0, changed = 0;
        for (uint64_t o = 0; o < q.size; o += PAGE_SIZE) {
            uint64_t gpa = 0;
            err = xpa_to_gpa(q.pa + o, &gpa);
            if (err != 0) break;
            err = sv48_map_page(as->pgd, q.va + o, gpa, flags, &changed);
            if (err != 0) break;
        }
        if (g_utcb_as_handle == q.as_handle) kw_flush_tlb_range(g_fki_ucpu, q.va, q.va + q.size);
        q.result = err ? err : changed;
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_AS_UNMAP: {
        struct linux64_map_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        if (q.size && !((q.va | q.size) & PAGE_MASK)) {
            if (q.as_handle == 0) {
                /* Shared nested / commpage unmap across all live user address spaces */
                for (uint32_t i = 0; i < FKI_MAX_AS; i++) {
                    if (!g_as_table[i].used) continue;
                    for (uint64_t o = 0; o < q.size; o += PAGE_SIZE)
                        sv48_unmap_page(g_as_table[i].pgd, q.va + o);
                }
                kw_flush_tlb_range(g_fki_ucpu, q.va, q.va + q.size);
            } else if (q.as_handle <= FKI_MAX_AS && g_as_table[q.as_handle - 1].used) {
                struct fki_as_slot *as = &g_as_table[q.as_handle - 1];
                for (uint64_t o = 0; o < q.size; o += PAGE_SIZE)
                    sv48_unmap_page(as->pgd, q.va + o);
                if (g_utcb_as_handle == q.as_handle)
                    kw_flush_tlb_range(g_fki_ucpu, q.va, q.va + q.size);
            }
        }
        q.result = 0;
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_AS_FLUSH: {
        struct linux64_map_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        if (q.as_handle == 0 || g_utcb_as_handle == q.as_handle)
            kw_flush_tlb_all(g_fki_ucpu);
        q.result = 0;
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_ICACHE_FLUSH:
        kw_flush_tlb_all(g_fki_kcpu);
        kw_flush_tlb_all(g_fki_ucpu);
        return 0;

    case LINUX64_CALL_USER_PAC_OP: {
        struct linux64_user_pac_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        uint64_t ukeys[10];
        derive_user_pac_keys(0, q.jop_key, ukeys);
        /* Temporarily load derived JOP key into g_fki_ucpu, invalidate cached PAC state */
        kw_set_pac_keys(g_fki_ucpu, ukeys, 0x1fULL);
        g_utcb_disable_jop = -1;
        uint32_t kid = (q.key == LINUX64_PAC_KEY_IA) ? 0U : 2U;
        if (!q.is_auth) {
            q.result = kw_pac_sign(g_fki_ucpu, q.value, q.discriminator, kid);
        } else {
            uint64_t stripped = strip_user_ptr(q.value);
            uint64_t expected = kw_pac_sign(g_fki_ucpu, stripped, q.discriminator, kid);
            if (expected == q.value)
                q.result = stripped;
            else
                q.result = (stripped & ~(3ULL << 61)) | (1ULL << 61);
        }
        q.err = 0;
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_UTCB_RUN:
    case LINUX64_CALL_UTCB_RESUME: {
        struct linux64_utcb_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        if (q.as_handle < 1 || q.as_handle > FKI_MAX_AS || !g_as_table[q.as_handle - 1].used) {
            q.result = -22;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        struct fki_as_slot *as = &g_as_table[q.as_handle - 1];
        int is_resume = (call == LINUX64_CALL_UTCB_RESUME);
        if (is_resume && (g_utcb_thread_id != q.thread_id || q.fpu_dirty || g_utcb_as_handle != q.as_handle)) {
            q.result = -116; /* -ESTALE */
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        int err = run_utcb_slice(as, &q, is_resume);
        q.result = err;
        kva_write(a1, &q, sizeof(q));
        maybe_yield_event_loop();
        return 0;
    }

    case LINUX64_CALL_UTCB_SYNC_REGS: {
        struct linux64_utcb_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        for (int i = 0; i < 31; i++) q.x[i] = g_fki_uregs.x[i];
        q.sp     = g_fki_uregs.sp;
        q.pc     = g_fki_uregs.pc;
        q.pstate = (uint64_t)(g_fki_uregs.nzcv & 0xf0000000U);
        q.tpidr  = g_fki_uregs.tpidr_el0;
        q.result = 0;
        g_utcb_faulted_regs_live = 0;
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_UTCB_FPU_SYNC: {
        struct linux64_fpu_sync_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        q.result = 0;
        if ((q.flags & LINUX64_FPU_FLUSH) && g_utcb_thread_id == q.thread_id && g_utcb_fpu_live) {
            if (!q.neon_ptr) {
                q.result = -22;
            } else {
                uint8_t nbuf[520];
                memcpy(nbuf, g_fki_uregs.v, 512);
                memcpy(nbuf + 512, &g_fki_uregs.fpsr, 4);
                memcpy(nbuf + 516, &g_fki_uregs.fpcr, 4);
                if (kva_write(q.neon_ptr, nbuf, 520) != 0) q.result = -14;
                else g_utcb_fpu_live = 0;
            }
        }
        if ((q.flags & LINUX64_FPU_INVALIDATE) && g_utcb_thread_id == q.thread_id) {
            g_utcb_fpu_live  = 0;
            g_utcb_thread_id = 0;
        }
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_IDLE: {
        uint32_t ipi_word = 0;
        if (a2) kva_read(&ipi_word, a2, sizeof(ipi_word));
        if (a1 > 0 && ipi_word == 0) {
            uint64_t ns = a1 < 15000000ULL ? a1 : 15000000ULL;
            uint32_t ms = (uint32_t)(ns / 1000000ULL);
            if (ms == 0) ms = 1;
            uint64_t t0 = host_time_ns();
            host_sleep_async(ms);
            uint64_t t1 = host_time_ns();
            g_last_yield_ns = t1;
            uint64_t elapsed = (t1 > t0) ? (t1 - t0) : ns;
            if (elapsed < ns) elapsed = ns;
            uint64_t k_now = kw_get_cntvct(g_fki_kcpu) + elapsed;
            kw_set_cntvct_offset(g_fki_kcpu, k_now - g_fki_kcpu->icount);
        } else {
            maybe_yield_event_loop();
        }
        return 0;
    }

    case LINUX64_CALL_PREEMPTED:
        maybe_yield_event_loop();
        return 0;

    case LINUX64_CALL_WALLCLOCK: {
        if (a1) {
            uint64_t ns = host_time_ns();
            uint64_t wc[2] = { ns / 1000000000ULL, ns % 1000000000ULL };
            kva_write(a1, wc, sizeof(wc));
        }
        return 0;
    }

    case LINUX64_CALL_RANDOM: {
        if (a1 && a2) {
            uint64_t off = 0;
            uint8_t rbuf[512];
            while (off < a2) {
                size_t chunk = (a2 - off) < sizeof(rbuf) ? (size_t)(a2 - off) : sizeof(rbuf);
                host_random(rbuf, chunk);
                if (kva_write(a1 + off, rbuf, chunk) != 0) break;
                off += chunk;
            }
        }
        return 0;
    }

    case LINUX64_CALL_DISK_SIZE: {
        if (a1) {
            uint64_t sz = host_disk_size();
            kva_write(a1, &sz, sizeof(sz));
        }
        return 0;
    }

    case LINUX64_CALL_DISK_RW: {
        struct linux64_rw_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        uint64_t buf_va = (uint64_t)(uintptr_t)q.buf;
        uint64_t rem = q.len;
        uint64_t foff = q.off;
        int64_t total = 0;
        while (rem > 0) {
            size_t piece = rem < sizeof(g_io_bounce) ? (size_t)rem : sizeof(g_io_bounce);
            if (q.write) {
                if (kva_read(g_io_bounce, buf_va + (uint64_t)total, piece) != 0) {
                    total = -14;
                    break;
                }
                long n = host_disk_rw(1, g_io_bounce, piece, foff);
                if (n <= 0) { total = n < 0 ? n : -5; break; }
                total += n; foff += (uint64_t)n; rem -= (uint64_t)n;
                if ((size_t)n < piece) break;
            } else {
                long n = host_disk_rw(0, g_io_bounce, piece, foff);
                if (n < 0) { total = n; break; }
                if (n == 0) break;
                if (kva_write(buf_va + (uint64_t)total, g_io_bounce, (size_t)n) != 0) {
                    total = -14;
                    break;
                }
                total += n; foff += (uint64_t)n; rem -= (uint64_t)n;
                if ((size_t)n < piece) break;
            }
        }
        if (total > 0) g_disk_bytes += (uint64_t)total;
        q.result = total;
        kva_write(a1, &q, sizeof(q));
        maybe_yield_event_loop();
        return 0;
    }

    case LINUX64_CALL_KEYSTORE_RW: {
        struct linux64_rw_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        uint64_t buf_va = (uint64_t)(uintptr_t)q.buf;
        if (q.off >= sizeof(g_keystore_ram)) {
            q.result = 0;
        } else {
            size_t avail = sizeof(g_keystore_ram) - (size_t)q.off;
            size_t n = q.len < avail ? (size_t)q.len : avail;
            if (q.write) {
                q.result = (kva_read(g_keystore_ram + q.off, buf_va, n) == 0) ? (int64_t)n : -14;
            } else {
                q.result = (kva_write(buf_va, g_keystore_ram + q.off, n) == 0) ? (int64_t)n : -14;
            }
        }
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_RAMDISK_SIZE: {
        if (a1) {
            uint64_t zero = 0;
            kva_write(a1, &zero, sizeof(zero));
        }
        return 0;
    }

    case LINUX64_CALL_RAMDISK_RW: {
        struct linux64_rw_req q;
        if (kva_read(&q, a1, sizeof(q)) == 0) {
            q.result = -6; /* -ENXIO */
            kva_write(a1, &q, sizeof(q));
        }
        return 0;
    }

    case LINUX64_CALL_HOSTCALL: {
        /* XnuDrm (AGXDeviceUserClient 'XNDR') zero-copy GOP framebuffer + input bridge */
        struct {
            uint32_t magic, op, client;
            int32_t  status;
            uint64_t arg0, arg1;
            uint32_t payload_len, pad;
        } hdr;
        struct linux64_hostcall_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        uint64_t req_va = (uint64_t)(uintptr_t)q.req;
        uint64_t rep_va = (uint64_t)(uintptr_t)q.reply;
        if (q.len < sizeof(hdr) || q.max < sizeof(hdr) || kva_read(&hdr, req_va, sizeof(hdr)) != 0 ||
            hdr.magic != 0x4d52444eU /* 'NDRM' */) {
            q.result = -61;
            kva_write(a1, &q, sizeof(q));
            return 0;
        }
        if (hdr.op == 1U /* XNUDRM_OPEN */) {
            hdr.client = 1U;
            hdr.status = 0;
            hdr.payload_len = 0;
            kva_write(rep_va, &hdr, sizeof(hdr));
            q.result = (int64_t)sizeof(hdr);
        } else if (hdr.op == 2U /* XNUDRM_CLOSE */) {
            g_drm_gui_mapped = 0;
            hdr.status = 0;
            hdr.payload_len = 0;
            kva_write(rep_va, &hdr, sizeof(hdr));
            q.result = (int64_t)sizeof(hdr);
        } else if (hdr.op == 4U /* XNUDRM_MAP */ && hdr.arg0 == 0xfb00ULL && g_fb_off != 0) {
            struct { uint64_t pa, len; } rg = { XNU_FAKE_PHYS + g_fb_off, FKI_FB_ALLOC };
            g_drm_gui_mapped = 1;
            hdr.status = 0;
            hdr.arg0   = 1ULL; /* map_id */
            hdr.payload_len = sizeof(rg);
            kva_write(rep_va, &hdr, sizeof(hdr));
            kva_write(rep_va + sizeof(hdr), &rg, sizeof(rg));
            q.result = (int64_t)(sizeof(hdr) + sizeof(rg));
        } else if (hdr.op == 5U /* XNUDRM_UNMAP */) {
            g_drm_gui_mapped = 0;
            hdr.status = 0;
            hdr.payload_len = 0;
            kva_write(rep_va, &hdr, sizeof(hdr));
            q.result = (int64_t)sizeof(hdr);
        } else if (hdr.op == 3U /* XNUDRM_IOCTL */ && hdr.arg0 == 0x554e5801ULL) {
            /* Present frame + drain up to 32 input events to userland GUI */
            struct fki_input_ev evs[32];
            uint32_t cnt = 0;
            while (cnt < 32 && g_fki_in_tail != g_fki_in_head &&
                   sizeof(hdr) + (cnt + 1) * sizeof(struct fki_input_ev) <= q.max) {
                evs[cnt++] = g_fki_in_q[g_fki_in_tail & 511U];
                g_fki_in_tail++;
            }
            hdr.status = 0;
            hdr.arg0   = cnt;
            hdr.payload_len = cnt * (uint32_t)sizeof(struct fki_input_ev);
            kva_write(rep_va, &hdr, sizeof(hdr));
            if (cnt > 0) kva_write(rep_va + sizeof(hdr), evs, cnt * sizeof(struct fki_input_ev));
            q.result = (int64_t)(sizeof(hdr) + cnt * sizeof(struct fki_input_ev));
            maybe_yield_event_loop();
        } else {
            q.result = -61;
        }
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_NET_SEND:
    case LINUX64_CALL_NET_RECV: {
        struct linux64_buf_req q;
        if (kva_read(&q, a1, sizeof(q)) == 0) {
            q.result = 0;
            kva_write(a1, &q, sizeof(q));
        }
        return 0;
    }

    case LINUX64_CALL_INPUT_READ: {
        struct linux64_buf_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        q.result = 0;
        if (!g_drm_gui_mapped && q.len >= sizeof(struct fki_input_ev) && q.buf) {
            struct fki_input_ev evs[32];
            uint32_t max_ev = (uint32_t)(q.len / sizeof(struct fki_input_ev));
            if (max_ev > 32U) max_ev = 32U;
            uint32_t cnt = 0;
            while (cnt < max_ev && g_fki_in_tail != g_fki_in_head) {
                evs[cnt++] = g_fki_in_q[g_fki_in_tail & 511U];
                g_fki_in_tail++;
            }
            if (cnt > 0) {
                size_t bytes = cnt * sizeof(struct fki_input_ev);
                if (kva_write((uint64_t)(uintptr_t)q.buf, evs, bytes) == 0)
                    q.result = (int64_t)bytes;
            }
        }
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_CONSOLE_READ: {
        struct linux64_buf_req q;
        if (kva_read(&q, a1, sizeof(q)) != 0) return 0;
        q.result = 0;
        if (q.len > 0 && q.buf) {
            char cbuf[256];
            size_t max = q.len < sizeof(cbuf) ? (size_t)q.len : sizeof(cbuf);
            long n = host_console_poll(cbuf, max);
            if (n > 0) {
                if (kva_write((uint64_t)(uintptr_t)q.buf, cbuf, (size_t)n) == 0)
                    q.result = n;
            }
        }
        kva_write(a1, &q, sizeof(q));
        return 0;
    }

    case LINUX64_CALL_CONSOLE_WRITE: {
        if (!a1 || !a2) return 0;
        static char cline[1024];
        static size_t clen = 0;
        static int drop_line = 0;
        uint64_t rem = a2, cur = a1;
        while (rem > 0) {
            char chunk[256];
            size_t take = rem < sizeof(chunk) ? (size_t)rem : sizeof(chunk);
            if (kva_read(chunk, cur, take) != 0) break;
            for (size_t i = 0; i < take; i++) {
                char c = chunk[i];
                if (g_quiet_console) {
                    /* Check prefix at start of line to suppress launchd log flood */
                    if (clen < sizeof(cline) - 1 && c != '\n') cline[clen++] = c;
                    if (clen == 22 && !k_strncmp(cline, "com.apple.xpc.launchd|", 22)) {
                        drop_line = 1;
                    }
                    if (!drop_line) {
                        if (clen == 1 && c != 'c') {
                            host_write(&c, 1);
                        } else if (clen > 1 && clen <= 22 && k_strncmp(cline, "com.apple.xpc.launchd|", clen) != 0) {
                            /* Prefix diverged: flush buffered prefix chars immediately! */
                            host_write(cline, clen);
                            clen = 500; /* sentinel: pass-through rest of line directly */
                        } else if (clen > 22) {
                            host_write(&c, 1);
                        }
                    }
                    if (c == '\n') {
                        if (!drop_line && clen > 0 && clen <= 22) {
                            host_write(cline, clen);
                        }
                        if (!drop_line) host_write("\n", 1);
                        clen = 0;
                        drop_line = 0;
                    }
                } else {
                    host_write(&c, 1);
                }
            }
            cur += take;
            rem -= take;
        }
        /* Flush partial prompt/echo bytes that might match <22 chars of 'c...' */
        if (g_quiet_console && !drop_line && clen > 0 && clen < 22 &&
            k_strncmp(cline, "com.apple.xpc.launchd|", clen) == 0) {
            /* Only hold if literally typing/outputting exact prefix of launchd tag; otherwise safe */
            if (clen <= 4) {
                host_write(cline, clen);
                clen = 500;
            }
        }
        return 0;
    }

    case LINUX64_CALL_KPRINTF: {
        if (!a1) return 0;
        char line[320];
        size_t i = 0;
        for (; i < sizeof(line) - 1; i++) {
            char ch = 0;
            if (kva_read(&ch, a1 + i, 1) != 0 || ch == '\0') break;
            line[i] = ch;
        }
        line[i] = '\0';
        while (i > 0 && (line[i - 1] == '\n' || line[i - 1] == '\r')) line[--i] = '\0';
        if (i == 0) return 0;
        if (!k_strncmp(line, "kernel_startup_initialize_upto[", 31)) return 0;
        if (g_quiet_console && is_quiet_line(line, i)) return 0;
        fki_puts("\x1b[90m[xnu] ");
        host_write(line, i);
        fki_puts("\x1b[0m\n");
        maybe_yield_event_loop();
        return 0;
    }

    case LINUX64_CALL_ASSERT: {
        struct { uint64_t file_va; int64_t line; uint64_t expr_va; } ai;
        if (kva_read(&ai, a1, sizeof(ai)) == 0) {
            char fbuf[128] = {0}, ebuf[160] = {0};
            for (int i = 0; i < 127; i++) if (kva_read(&fbuf[i], ai.file_va + (uint64_t)i, 1) != 0 || !fbuf[i]) break;
            for (int i = 0; i < 159; i++) if (kva_read(&ebuf[i], ai.expr_va + (uint64_t)i, 1) != 0 || !ebuf[i]) break;
            fki_puts("\x1b[33m[xnu assert] ");
            fki_puts(fbuf);
            fki_puts(":");
            fki_put_dec((uint64_t)ai.line);
            fki_puts(": ");
            fki_puts(ebuf);
            fki_puts("\x1b[0m\n");
        }
        return 0; /* non-fatal, matching xnu.ko assert_fatal=0 */
    }

    case LINUX64_CALL_USER_ENTER:
        fki_log_kv("XNU enters PureDarwin EL0 user space at PC", a1);
        maybe_yield_event_loop();
        return 0;

    case LINUX64_CALL_CPU_START:
    case LINUX64_CALL_IPI:
    case LINUX64_CALL_KERNEL_TABLES:
        return 0;

    case LINUX64_CALL_HALT:
        fki_puts(a1 ? "\n\x1b[36m[fki-wasm] Hosted XNU system requested restart.\x1b[0m\n"
                    : "\n\x1b[36m[fki-wasm] Hosted XNU system halted cleanly.\x1b[0m\n");
        return 1;

    case LINUX64_CALL_PANIC: {
        char pmsg[512] = {0};
        if (a1) {
            for (int i = 0; i < 511; i++) {
                if (kva_read(&pmsg[i], a1 + (uint64_t)i, 1) != 0 || !pmsg[i]) break;
            }
        }
        fki_puts("\n\x1b[31;1m[XNU PANIC] ");
        fki_puts(pmsg);
        fki_puts("\x1b[0m\n");
        fki_log_kv("panic caller", a2);
        return 1;
    }

    default: {
        static uint64_t last_unk = 0;
        if (last_unk != call) {
            last_unk = call;
            fki_log_kv("unhandled linux64_call", call);
        }
        return 0;
    }
    }
}

/* ---- Exported Wasm API for Real XNU 12377 + PureDarwin -------------------- */
__attribute__((export_name("fki_wasm_kc_ptr")))
uint8_t *fki_wasm_kc_ptr(void) {
    return g_kc_buf;
}

__attribute__((export_name("fki_wasm_kc_cap")))
uint64_t fki_wasm_kc_cap(void) {
    return FKI_KC_CAP;
}

__attribute__((export_name("fki_wasm_set_uuid")))
void fki_wasm_set_uuid(const char *uuid_cstr) {
    memset(g_root_uuid, 0, sizeof(g_root_uuid));
    if (!uuid_cstr) return;
    for (int i = 0; i < 36 && uuid_cstr[i]; i++) g_root_uuid[i] = uuid_cstr[i];
}

__attribute__((export_name("fki_wasm_set_model")))
void fki_wasm_set_model(int profile_id) {
    const char *m = (profile_id & 1) ? "VirtualMac2,1" : "iPhoneDuo1,1";
    /* Note: XNU userland MobileGestalt expects a Mac-like model identifier unless configured;
     * keep VirtualMac2,1 when bit 0 is set, or MacBookPro / VirtualMac2,1. */
    if ((profile_id & 1) == 0) m = "MacBookAir10,1";
    size_t l = k_strlen(m);
    memcpy(g_model_name, m, l + 1);
}

__attribute__((export_name("fki_wasm_stop")))
void fki_wasm_stop(void) {
    g_stop_requested = 1;
}

__attribute__((export_name("fki_wasm_get_stats")))
uint64_t *fki_wasm_get_stats(void) {
    uint64_t kpac[3] = {0}, upac[3] = {0};
    kw_get_pac_stats(g_fki_kcpu, kpac);
    kw_get_pac_stats(g_fki_ucpu, upac);
    g_fki_stats[0] = g_fki_kcpu->icount + g_fki_ucpu->icount;
    g_fki_stats[1] = kpac[0] + upac[0];
    g_fki_stats[2] = kpac[1] + upac[1];
    g_fki_stats[3] = kpac[2] + upac[2];
    g_fki_stats[4] = g_user_faults;
    g_fki_stats[5] = (uint64_t)g_pt_used + (g_dram_size >> PAGE_SHIFT);
    g_fki_stats[6] = g_user_syscalls;
    g_fki_stats[7] = g_utcb_runs;
    g_fki_stats[8] = g_upcall_count;
    g_fki_stats[9] = g_active_as_count;
    return g_fki_stats;
}

__attribute__((export_name("fki_wasm_fb_ptr")))
uint8_t *fki_wasm_fb_ptr(void) {
    return g_fki_fb_rgba;
}

__attribute__((export_name("fki_wasm_fb_width")))
uint32_t fki_wasm_fb_width(void) {
    return FKI_FB_W;
}

__attribute__((export_name("fki_wasm_fb_height")))
uint32_t fki_wasm_fb_height(void) {
    return FKI_FB_H;
}

__attribute__((export_name("fki_wasm_push_input")))
void fki_wasm_push_input(uint32_t type, uint32_t code, int32_t value) {
    if ((g_fki_in_head - g_fki_in_tail) >= 500U) return;
    g_fki_in_q[g_fki_in_head & 511U] = (struct fki_input_ev){ (uint16_t)type, (uint16_t)code, value };
    g_fki_in_head++;
}

__attribute__((export_name("fki_wasm_sync_fb")))
uint32_t fki_wasm_sync_fb(void) {
    if (!g_fb_off || g_fb_off + FKI_FB_BYTES > FKI_DRAM_CAP) return g_fki_fb_seq;
    const uint32_t *src = (const uint32_t *)(g_xnu_dram + g_fb_off);
    uint64_t h = 1469598103934665603ULL;
    const uint32_t total = FKI_FB_W * FKI_FB_H;
    /* Fast stride-7 hash to detect dirty GOP / XnuDisplay / XnuDrm frames in ~0.1 ms */
    for (uint32_t i = 0; i < total; i += 7U) {
        h ^= (uint64_t)src[i];
        h *= 1099511628211ULL;
    }
    if (h != g_fki_fb_hash) {
        g_fki_fb_hash = h;
        uint32_t *dst = (uint32_t *)g_fki_fb_rgba;
        for (uint32_t i = 0; i < total; i++) {
            uint32_t bgra = src[i];
            /* Convert BGRA8888 -> RGBA8888 (opaque alpha 0xff) */
            dst[i] = 0xff000000U | ((bgra & 0x00ff0000U) >> 16) | (bgra & 0x0000ff00U) | ((bgra & 0x000000ffU) << 16);
        }
        g_fki_fb_seq++;
    }
    return g_fki_fb_seq;
}

__attribute__((export_name("fki_wasm_boot_and_run")))
int fki_wasm_boot_and_run(uint64_t kc_size, int ram_mb, int flags) {
    g_stop_requested = 0;
    g_fb_off = 0;
    g_fki_fb_seq = 0;
    g_fki_fb_hash = 0;
    g_fki_in_head = 0;
    g_fki_in_tail = 0;
    g_drm_gui_mapped = 0;
    g_upcall_count = 0;
    g_kmap_calls = 0;
    g_as_map_calls = 0;
    g_utcb_runs = 0;
    g_user_syscalls = 0;
    g_user_faults = 0;
    g_disk_bytes = 0;
    g_active_as_count = 0;
    g_utcb_as_handle = 0;
    g_utcb_as_gen = 0;
    g_utcb_thread_id = 0;
    g_utcb_fpu_live = 0;
    g_utcb_disable_jop = -1;
    g_utcb_rop_pid = ~0ULL;
    g_utcb_jop_pid = ~0ULL;
    g_utcb_faulted_regs_live = 0;

    if (ram_mb >= 128 && ram_mb <= 368) g_ram_mb = ram_mb;
    else g_ram_mb = 320;
    g_vm16k = (flags & 2) ? 0 : 1;
    g_quiet_console = (flags & 4) ? 0 : 1;

    memset(g_as_table, 0, sizeof(g_as_table));
    memset(g_txns, 0, sizeof(g_txns));
    memset(g_keystore_ram, 0, sizeof(g_keystore_ram));
    pt_pool_reset();

    if (kc_size == 0 || kc_size > FKI_KC_CAP) {
        fki_puts("\x1b[31m[fki-wasm] Invalid kc-free.bin size.\x1b[0m\n");
        return -22;
    }

    struct kc_image img;
    int perr = kc_parse(&img, g_kc_buf, (size_t)kc_size);
    if (perr != 0 || img.filetype != MH_FILESET) {
        fki_puts("\x1b[31m[fki-wasm] Failed to parse MH_FILESET kc-free.bin.\x1b[0m\n");
        return -8;
    }

    uint64_t window_base = img.vmlow & ~(SZ_2M - 1ULL);
    uint64_t image_off   = img.vmlow - window_base;
    uint64_t image_size  = img.vmhigh - img.vmlow;
    uint64_t overhead    = image_off + image_size + 0x60000ULL;
    uint64_t want        = (overhead + ((uint64_t)g_ram_mb << 20) + (SZ_2M - 1ULL)) & ~(SZ_2M - 1ULL);
    if (want > FKI_DRAM_CAP) {
        want = FKI_DRAM_CAP & ~(SZ_2M - 1ULL);
    }
    g_dram_size = want;
    memset(g_xnu_dram, 0, (size_t)g_dram_size);

    fki_puts("\x1b[36;1m[UnXNU FKI-Wasm64] Booting Real Apple xnu-12377 (kc-free.bin) + PureDarwin...\x1b[0m\n");
    fki_log_kv("MH_FILESET vmlow", img.vmlow);
    fki_log_kv("MH_FILESET vmhigh", img.vmhigh);
    fki_log_kv("EL0 aperture VA", g_aperture_va);
    fki_log_kv("Synthetic DRAM bytes", g_dram_size);

    /* Copy MH_FILESET segments into synthetic DRAM at image_off.
     * Note: we do NOT patch brk #0xff00 statically so com.apple.kec.corecrypto's
     * signed __TEXT bytes remain 100% intact for FIPS POST HMAC verification;
     * UBSan brk #0xff00 soft traps are skipped dynamically in kw_run below. */
    kc_copy_segments(&img, g_xnu_dram + image_off);

    /* Build boot_args_v2 + Flattened Apple Device Tree */
    uint64_t top_phys = 0;
    uint64_t ba_va = build_xnu_boot(g_xnu_dram, window_base, XNU_FAKE_PHYS, g_dram_size,
                                    image_off, image_size, &top_phys);
    if (!ba_va) {
        fki_puts("\x1b[31m[fki-wasm] Failed to build Apple Device Tree.\x1b[0m\n");
        return -22;
    }
    g_alias_va   = window_base;
    g_alias_size = ((top_phys - XNU_FAKE_PHYS) + (SZ_2M - 1ULL)) & ~(SZ_2M - 1ULL);
    fki_log_kv("Kernel static alias base", g_alias_va);
    fki_log_kv("Kernel static alias end ", g_alias_va + g_alias_size);

    /* Build TTBR1 kernel Sv48 page table (g_fki_kpgd) */
    g_fki_kpgd = pt_alloc();
    if (!g_fki_kpgd) return -12;

    /* 1. Permanent linear aperture [LINUX64_EL0_APERTURE_VA, +g_dram_size) */
    for (uint64_t o = 0; o < g_dram_size; o += PAGE_SIZE) {
        uint64_t gpa = (uint64_t)(uintptr_t)&g_xnu_dram[o];
        if (sv48_map_page(g_fki_kpgd, g_aperture_va + o, gpa, PTE_R | PTE_W | PTE_X, NULL) != 0)
            return -12;
    }
    /* 2. Permanent static kernel alias [window_base, +g_alias_size) */
    for (uint64_t o = 0; o < g_alias_size; o += PAGE_SIZE) {
        uint64_t gpa = (uint64_t)(uintptr_t)&g_xnu_dram[o];
        if (sv48_map_page(g_fki_kpgd, g_alias_va + o, gpa, PTE_R | PTE_W | PTE_X, NULL) != 0)
            return -12;
    }
    /* 3. Bootstrap 64 KiB kernel stack [FKI_BOOT_STK_VA, +64K) */
    memset(g_boot_stack, 0, sizeof(g_boot_stack));
    for (uint64_t o = 0; o < FKI_BOOT_STK_SZ; o += PAGE_SIZE) {
        uint64_t gpa = (uint64_t)(uintptr_t)&g_boot_stack[o];
        if (sv48_map_page(g_fki_kpgd, FKI_BOOT_STK_VA + o, gpa, PTE_R | PTE_W, NULL) != 0)
            return -12;
    }
    /* 4. Upcall trampoline page at FKI_TRAMP_VA: svc #0x4242; ret */
    memset(g_tramp_page, 0, sizeof(g_tramp_page));
    ((uint32_t *)g_tramp_page)[0] = 0xd4084841U; /* svc #0x4242 */
    ((uint32_t *)g_tramp_page)[1] = 0xd65f03c0U; /* ret */
    if (sv48_map_page(g_fki_kpgd, FKI_TRAMP_VA, (uint64_t)(uintptr_t)g_tramp_page, PTE_R | PTE_X, NULL) != 0)
        return -12;

    /* Resolve & handshake LINUX64_ABI_VERSION == 5 symbols */
    uint64_t a_init     = kc_sym(&img, "_arm_init");
    uint64_t a_hook     = kc_sym(&img, "_linux64_hook");
    uint64_t a_slide    = kc_sym(&img, "_linux64_slide");
    uint64_t a_el0      = kc_sym(&img, "_linux64_el0");
    uint64_t a_el0_caps = kc_sym(&img, "_linux64_el0_caps");
    uint64_t a_abi      = kc_sym(&img, "_linux64_abi_version");
    uint64_t a_host_abi = kc_sym(&img, "_linux64_host_abi_version");

    if (!a_init || !a_hook || !a_slide || !a_el0 || !a_el0_caps || !a_abi || !a_host_abi) {
        fki_puts("\x1b[31m[fki-wasm] Missing required _linux64_* symbols in kc-free.bin.\x1b[0m\n");
        return -2;
    }
    uint32_t k_abi = 0;
    kva_read(&k_abi, a_abi, 4);
    if (k_abi != LINUX64_ABI_VERSION) {
        fki_log_kv("LINUX64_ABI_VERSION mismatch, kernel has", k_abi);
        return -22;
    }

    uint32_t host_abi = LINUX64_ABI_VERSION;
    uint32_t el0_on   = 1;
    uint32_t el0_caps = LINUX64_EL0_CAP_XO_COMPAT | LINUX64_EL0_CAP_EXEC_ONLY;
    uint64_t hook_va  = FKI_TRAMP_VA;
    uint64_t slide_zero = 0;

    kva_write(a_host_abi, &host_abi, 4);
    kva_write(a_el0,      &el0_on, 4);
    kva_write(a_el0_caps, &el0_caps, 4);
    kva_write(a_hook,     &hook_va, 8);
    kva_write(a_slide,    &slide_zero, 8);

    /* Initialize dual kwemu CPUs (phys_base = 0 -> direct Wasm64 linear addresses) */
    kw_cpu_init(g_fki_kcpu);
    g_fki_kcpu->phys_base = 0;
    kw_set_kpgd(g_fki_kcpu, g_fki_kpgd);
    kw_set_pgd(g_fki_kcpu, 0);
    kw_set_tpidrro(g_fki_kcpu, 0); /* CPU slot 0 */
    kw_set_pac_keys(g_fki_kcpu, g_xnu_kern_keys, 0x1fULL);

    kw_cpu_init(g_fki_ucpu);
    g_fki_ucpu->phys_base = 0;
    kw_set_kpgd(g_fki_ucpu, 0);
    kw_set_pgd(g_fki_ucpu, 0);

    memset(&g_fki_kregs, 0, sizeof(g_fki_kregs));
    memset(&g_fki_uregs, 0, sizeof(g_fki_uregs));
    g_fki_kregs.x[0]  = ba_va;
    g_fki_kregs.x[30] = FKI_TRAMP_VA;
    g_fki_kregs.sp    = FKI_BOOT_STK_VA + FKI_BOOT_STK_SZ - 16ULL;
    g_fki_kregs.pc    = a_init;

    fki_log_kv("Entering real XNU _arm_init at", a_init);
    g_last_yield_ns = host_time_ns();
    host_sleep_async(0);

    for (;;) {
        if (g_stop_requested) break;
        g_fki_kcpu->budget = 2000000ULL;
        uint32_t ev = kw_run(g_fki_kcpu, &g_fki_kregs);

        if (ev == KW_EV_BUDGET || ev == KW_EV_INTERRUPT) {
            maybe_yield_event_loop();
            continue;
        }
        if (ev == KW_EV_SYSCALL) {
            uint32_t imm = kw_last_svc_imm(g_fki_kcpu);
            if (imm == 0x4242U) {
                long stop = fki_handle_upcall(g_fki_kregs.x[0], g_fki_kregs.x[1], g_fki_kregs.x[2]);
                g_fki_kregs.x[0] = (uint64_t)stop;
                if (stop != 0) return 0;
                continue;
            }
        }
        if (ev == KW_EV_BREAKPOINT && (g_fki_kcpu->ev.insn & 0xffffffffULL) == 0xd43fe000ULL) {
            /* UBSan signed-overflow soft trap: skip instruction */
            g_fki_kregs.pc += 4;
            continue;
        }

        /* Unexpected kernel trap — dump full diagnostics */
        fki_puts("\n\x1b[31;1m[fki-wasm] Unexpected XNU kernel trap!\x1b[0m\n");
        fki_log_kv("ev.kind  ", ev);
        fki_log_kv("ev.access", g_fki_kcpu->ev.access);
        fki_log_kv("ev.addr  ", g_fki_kcpu->ev.addr);
        fki_log_kv("ev.insn  ", g_fki_kcpu->ev.insn);
        fki_log_kv("pc       ", g_fki_kregs.pc);
        fki_log_kv("lr (x30) ", g_fki_kregs.x[30]);
        fki_log_kv("sp       ", g_fki_kregs.sp);
        fki_log_kv("tpidr_el0", g_fki_kregs.tpidr_el0);
        fki_log_kv("x0       ", g_fki_kregs.x[0]);
        fki_log_kv("x1       ", g_fki_kregs.x[1]);
        fki_log_kv("x16      ", g_fki_kregs.x[16]);
        fki_log_kv("x17      ", g_fki_kregs.x[17]);

        uint64_t fp = g_fki_kregs.x[29];
        for (int i = 0; i < 16 && fp && !(fp & 7ULL); i++) {
            uint64_t frame[2] = {0, 0};
            if (kva_read(frame, fp, 16) != 0) break;
            fki_log_kv("  bt lr  ", frame[1] | 0xffff000000000000ULL);
            if (frame[0] <= fp || frame[0] - fp > 0x100000ULL) break;
            fp = frame[0];
        }
        return -1;
    }
    return 0;
}
