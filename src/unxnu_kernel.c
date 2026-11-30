// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * unxnu_kernel.c — Native wasm64 XNU/Darwin Personality Kernel + xnulinux Loader
 * powered by unkernel's kwemu (extended with arm64e FEAT_PAuth & TTBR1 Sv48 MMU).
 *
 * Architecture:
 *   1. Stage 1 (TTBR1 High-VA Hosted XNU Kernel):
 *      Loads an arm64e Mach-O XNU kernel image at 0xffffffe000004000 into TTBR1 (kpgd),
 *      applies LC_DYLD_CHAINED_FIXUPS / __thread_starts with PAC signing, builds Apple
 *      boot_args_v2 + Flattened Apple Device Tree (via xnulinux's adt.c), and runs
 *      _arm_init(boot_args) in kwemu, servicing linux64_abi.h upcalls (SVC #0x4242).
 *   2. Stage 2 (TTBR0 EL0 Darwin arm64e Userland):
 *      Maps Apple _COMM_PAGE at 0x0000000fffffc000, loads unmodified Xcode-built static
 *      arm64e Mach-O binaries (with LC_DYLD_CHAINED_FIXUPS PAC signing) at 0x100000000,
 *      and services Darwin SVC #0x80 (Mach traps x16 < 0 & BSD syscalls x16 > 0),
 *      including real Sv48 4KB Copy-on-Write fork(), execve(), wait4(), pipes, Mach IPC
 *      ports/messages, VFS, and JSPI async console I/O.
 */

#include <stdint.h>
#include <stddef.h>
#include "../unkernel/include/kw_emu.h"
#include "../xnulinux/xnu-ko/adt.h"
#include "../xnulinux/xnu-patches/include/linux64_abi.h"

/* ---- Wasm Host Imports (JSPI async read + console write + clock + RNG) ---- */
__attribute__((import_module("env"), import_name("host_write")))
extern void host_write(const char *buf, size_t len);

__attribute__((import_module("env"), import_name("host_read_async")))
extern long host_read_async(char *buf, size_t max_len);

__attribute__((import_module("env"), import_name("host_sleep_async")))
extern void host_sleep_async(uint32_t ms);

__attribute__((import_module("env"), import_name("host_time_ns")))
extern uint64_t host_time_ns(void);

__attribute__((import_module("env"), import_name("host_random")))
extern void host_random(uint8_t *buf, size_t len);

/* ---- Minimal freestanding libc primitives (clang compiler-rt builtins) ---- */
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s || d >= s + n) return memcpy(dst, src, n);
    while (n--) d[n] = s[n];
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    uint8_t v = (uint8_t)c;
    while (n--) *d++ = v;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *p = (const uint8_t *)a, *q = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) if (p[i] != q[i]) return (int)p[i] - (int)q[i];
    return 0;
}

size_t k_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

int k_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (uint8_t)*a - (uint8_t)*b;
}

int k_strncmp(const char *a, const char *b, size_t n) {
    for (; n; n--, a++, b++) {
        if (*a != *b) return (uint8_t)*a - (uint8_t)*b;
        if (!*a) return 0;
    }
    return 0;
}

char *k_strcpy(char *d, const char *s) {
    char *r = d;
    while ((*d++ = *s++)) {}
    return r;
}

static void kprint(const char *s) {
    host_write(s, k_strlen(s));
}

static void kprint_u64_dec(uint64_t v) {
    char buf[24];
    int i = 0;
    if (v == 0) { host_write("0", 1); return; }
    while (v > 0) { buf[i++] = (char)('0' + (v % 10)); v /= 10; }
    char out[24];
    for (int j = 0; j < i; j++) out[j] = buf[i - 1 - j];
    host_write(out, (size_t)i);
}

static void kprint_hex(uint64_t v) {
    char out[18];
    out[0] = '0'; out[1] = 'x';
    for (int i = 0; i < 16; i++) out[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    host_write(out, 18);
}

/* ---- CPU & Physical Memory Pool (96 MiB = 24,576 x 4 KiB frames) ---------- */
#define PAGE_SHIFT 12
#define PAGE_SIZE  4096ULL
#define PAGE_MASK  4095ULL
#define NFRAMES    24576

#define FB_WIDTH   960U
#define FB_HEIGHT  600U
#define FB_STRIDE  (FB_WIDTH * 4U)
#define FB_BYTES   (FB_STRIDE * FB_HEIGHT)
#define FB_FRAMES  ((FB_BYTES + PAGE_SIZE - 1) / PAGE_SIZE)

static uint8_t g_cpu_storage[KW_CPU_SIZE] __attribute__((aligned(16)));
#define g_cpu ((struct kw_cpu *)g_cpu_storage)

static uint8_t g_phys_ram[NFRAMES * PAGE_SIZE] __attribute__((aligned(4096)));
static uint16_t g_frame_ref[NFRAMES];
static uint32_t g_frames_used = 1; /* frame 0 reserved as null sentinel */
static uint64_t g_fb_pa = 0;       /* contiguous GOP framebuffer physical base */
static uint32_t g_fb_seq = 0;      /* increments on each presented GUI frame */
static int g_boot_gui = 0;         /* nonzero: boot PID 1 directly into /bin/gui */
static uint64_t g_cow_faults = 0;
static uint64_t g_bsd_syscalls = 0;
static uint64_t g_mach_traps = 0;
static uint64_t g_linux64_upcalls = 0;

/* XnuInput evdev ring buffer (matches xnulinux struct linux64_input_event) */
#define INPUT_RING_CAP 512
static struct linux64_input_event g_input_ring[INPUT_RING_CAP];
static uint32_t g_input_r = 0, g_input_w = 0, g_input_count = 0;

__attribute__((export_name("unxnu_push_input")))
void unxnu_push_input(uint32_t type, uint32_t code, int32_t value) {
    if (g_input_count >= INPUT_RING_CAP) {
        g_input_r = (g_input_r + 1) % INPUT_RING_CAP;
        g_input_count--;
    }
    g_input_ring[g_input_w].type = (uint16_t)type;
    g_input_ring[g_input_w].code = (uint16_t)code;
    g_input_ring[g_input_w].value = value;
    g_input_w = (g_input_w + 1) % INPUT_RING_CAP;
    g_input_count++;
}

__attribute__((export_name("unxnu_fb_ptr")))
uint8_t *unxnu_fb_ptr(void) { return &g_phys_ram[g_fb_pa]; }

__attribute__((export_name("unxnu_fb_width")))
uint32_t unxnu_fb_width(void) { return FB_WIDTH; }

__attribute__((export_name("unxnu_fb_height")))
uint32_t unxnu_fb_height(void) { return FB_HEIGHT; }

__attribute__((export_name("unxnu_fb_seq")))
uint32_t unxnu_fb_seq(void) { return g_fb_seq; }

/* PAC key domains: kernel vs user */
static uint64_t g_kern_pac_keys[10] = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, /* IA */
    0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL, /* IB */
    0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, /* DA */
    0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL, /* DB */
    0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL  /* GA */
};
static uint64_t g_user_pac_keys[10] = {
    0x736f6d6570736575ULL, 0x646f72616e646f6dULL, /* IA */
    0x6c7967656e657261ULL, 0x7465646279746573ULL, /* IB */
    0xdeadbeefcafebabeULL, 0x0123456789abcdefULL, /* DA */
    0xfedcba9876543210ULL, 0x1337c0de42424242ULL, /* DB */
    0xa5a5a5a55a5a5a5aULL, 0x9988776655443322ULL  /* GA */
};

static uint64_t alloc_frame(void) {
    for (uint32_t i = 1; i < NFRAMES; i++) {
        if (g_frame_ref[i] == 0) {
            g_frame_ref[i] = 1;
            g_frames_used++;
            memset(&g_phys_ram[(uint64_t)i * PAGE_SIZE], 0, PAGE_SIZE);
            return (uint64_t)i * PAGE_SIZE;
        }
    }
    return 0;
}

static void retain_frame(uint64_t pa) {
    uint32_t idx = (uint32_t)(pa >> PAGE_SHIFT);
    if (idx > 0 && idx < NFRAMES) g_frame_ref[idx]++;
}

static void release_frame(uint64_t pa) {
    uint32_t idx = (uint32_t)(pa >> PAGE_SHIFT);
    if (idx > 0 && idx < NFRAMES && g_frame_ref[idx] > 0) {
        g_frame_ref[idx]--;
        if (g_frame_ref[idx] == 0) g_frames_used--;
    }
}

static inline uint8_t *pa_ptr(uint64_t pa) {
    return &g_phys_ram[pa];
}

/* ---- Sv48 Page Table Manager (pmap) with Copy-on-Write -------------------- */
#define PTE_V   (1ULL << 0)
#define PTE_R   (1ULL << 1)
#define PTE_W   (1ULL << 2)
#define PTE_X   (1ULL << 3)
#define PTE_U   (1ULL << 4)
#define PTE_A   (1ULL << 6)
#define PTE_D   (1ULL << 7)
#define PTE_COW    (1ULL << 8) /* software bit: Copy-on-Write read-only shared page */
#define PTE_SHARED (1ULL << 9) /* software bit: MAP_SHARED (e.g. /dev/fb0), never CoW */
#define PPN_MASK ((1ULL << 44) - 1ULL)

static uint64_t g_kpgd = 0;

static uint64_t *pmap_walk(uint64_t pgd, uint64_t va, int create) {
    uint64_t table = pgd;
    for (int level = 3; level > 0; level--) {
        uint64_t idx = (va >> (PAGE_SHIFT + 9 * level)) & 511ULL;
        uint64_t *pte = (uint64_t *)(pa_ptr(table) + idx * 8);
        if (!(*pte & PTE_V)) {
            if (!create) return NULL;
            uint64_t next_pa = alloc_frame();
            if (!next_pa) return NULL;
            *pte = ((next_pa >> PAGE_SHIFT) << 10) | PTE_V;
        }
        table = ((*pte >> 10) & PPN_MASK) << PAGE_SHIFT;
    }
    uint64_t idx0 = (va >> PAGE_SHIFT) & 511ULL;
    return (uint64_t *)(pa_ptr(table) + idx0 * 8);
}

static int pmap_enter(uint64_t pgd, uint64_t va, uint64_t pa, uint64_t flags) {
    uint64_t *pte = pmap_walk(pgd, va, 1);
    if (!pte) return -1;
    if (*pte & PTE_V) {
        uint64_t old_pa = ((*pte >> 10) & PPN_MASK) << PAGE_SHIFT;
        if (old_pa != pa) release_frame(old_pa);
    }
    *pte = ((pa >> PAGE_SHIFT) << 10) | flags | PTE_V | PTE_A | ((flags & PTE_W) ? PTE_D : 0);
    return 0;
}

static uint64_t pmap_lookup_pa(uint64_t pgd, uint64_t va, uint64_t *out_pte) {
    uint64_t *pte = pmap_walk(pgd, va, 0);
    if (!pte || !(*pte & PTE_V)) return 0;
    if (out_pte) *out_pte = *pte;
    return ((*pte >> 10) & PPN_MASK) << PAGE_SHIFT;
}

/* Read/write arbitrary bytes in a guest address space (resolving CoW on write) */
static int vm_handle_cow(uint64_t pgd, uint64_t va) {
    uint64_t *pte = pmap_walk(pgd, va, 0);
    if (!pte || !(*pte & PTE_V)) return -1;
    if (!(*pte & PTE_COW)) return -1;
    uint64_t old_pa = ((*pte >> 10) & PPN_MASK) << PAGE_SHIFT;
    uint32_t fidx = (uint32_t)(old_pa >> PAGE_SHIFT);
    if (g_frame_ref[fidx] > 1) {
        uint64_t new_pa = alloc_frame();
        if (!new_pa) return -1;
        memcpy(pa_ptr(new_pa), pa_ptr(old_pa), PAGE_SIZE);
        release_frame(old_pa);
        uint64_t flags = (*pte & 0x3ffULL) & ~PTE_COW;
        *pte = ((new_pa >> PAGE_SHIFT) << 10) | flags | PTE_W | PTE_D | PTE_A | PTE_V;
        g_cow_faults++;
    } else {
        *pte = (*pte & ~PTE_COW) | PTE_W | PTE_D | PTE_A;
    }
    kw_flush_tlb_range(g_cpu, va & ~PAGE_MASK, (va & ~PAGE_MASK) + PAGE_SIZE);
    return 0;
}

static int copyin(uint64_t pgd, uint64_t uaddr, void *kdst, size_t len) {
    uint8_t *d = (uint8_t *)kdst;
    while (len > 0) {
        uint64_t pa = pmap_lookup_pa(pgd, uaddr, NULL);
        if (!pa) return -14; /* EFAULT */
        size_t off = uaddr & PAGE_MASK;
        size_t chunk = PAGE_SIZE - off;
        if (chunk > len) chunk = len;
        memcpy(d, pa_ptr(pa) + off, chunk);
        d += chunk; uaddr += chunk; len -= chunk;
    }
    return 0;
}

static int copyinstr(uint64_t pgd, uint64_t uaddr, char *kdst, size_t max_len) {
    for (size_t i = 0; i < max_len; i++) {
        uint64_t pa = pmap_lookup_pa(pgd, uaddr + i, NULL);
        if (!pa) return -14;
        char ch = (char)pa_ptr(pa)[(uaddr + i) & PAGE_MASK];
        kdst[i] = ch;
        if (ch == '\0') return 0;
    }
    kdst[max_len - 1] = '\0';
    return 0;
}

static int copyout(uint64_t pgd, const void *ksrc, uint64_t uaddr, size_t len) {
    const uint8_t *s = (const uint8_t *)ksrc;
    while (len > 0) {
        uint64_t pte_val = 0;
        uint64_t pa = pmap_lookup_pa(pgd, uaddr, &pte_val);
        if (!pa) return -14;
        if (!(pte_val & PTE_W)) {
            if (vm_handle_cow(pgd, uaddr) < 0) return -14;
            pa = pmap_lookup_pa(pgd, uaddr, &pte_val);
        }
        size_t off = uaddr & PAGE_MASK;
        size_t chunk = PAGE_SIZE - off;
        if (chunk > len) chunk = len;
        memcpy(pa_ptr(pa) + off, s, chunk);
        s += chunk; uaddr += chunk; len -= chunk;
    }
    return 0;
}

/* Clone Sv48 user page tables with Copy-on-Write */
static void pmap_clone_level(uint64_t src_tbl, uint64_t dst_tbl, int level, uint64_t va_prefix) {
    uint64_t *sp = (uint64_t *)pa_ptr(src_tbl);
    uint64_t *dp = (uint64_t *)pa_ptr(dst_tbl);
    for (int i = 0; i < 512; i++) {
        uint64_t e = sp[i];
        if (!(e & PTE_V)) continue;
        uint64_t va = va_prefix | ((uint64_t)i << (PAGE_SHIFT + 9 * level));
        if (level > 0) {
            uint64_t child_dst = alloc_frame();
            if (!child_dst) continue;
            dp[i] = ((child_dst >> PAGE_SHIFT) << 10) | PTE_V;
            uint64_t child_src = ((e >> 10) & PPN_MASK) << PAGE_SHIFT;
            pmap_clone_level(child_src, child_dst, level - 1, va);
        } else {
            uint64_t pa = ((e >> 10) & PPN_MASK) << PAGE_SHIFT;
            /* CommPage & MAP_SHARED (framebuffer) stay directly shared; private writable pages become CoW */
            if ((e & PTE_W) && !(e & PTE_SHARED) && va != 0x0000000fffffc000ULL) {
                e = (e & ~(PTE_W | PTE_D)) | PTE_COW;
                sp[i] = e;
            }
            retain_frame(pa);
            dp[i] = e;
        }
    }
}

static void pmap_destroy_level(uint64_t tbl_pa, int level) {
    uint64_t *p = (uint64_t *)pa_ptr(tbl_pa);
    for (int i = 0; i < 512; i++) {
        uint64_t e = p[i];
        if (!(e & PTE_V)) continue;
        uint64_t child_pa = ((e >> 10) & PPN_MASK) << PAGE_SHIFT;
        if (level > 0) pmap_destroy_level(child_pa, level - 1);
        else release_frame(child_pa);
        p[i] = 0;
    }
    release_frame(tbl_pa);
}

/* ---- In-Memory Darwin VFS (files, directories, /dev/..., pipes) ----------- */
#define MAX_VFS_NODES 64
#define VFS_FILE 1
#define VFS_DIR  2
#define VFS_DEV  3

struct vfs_node {
    int used;
    int type;
    uint32_t mode;
    char path[128];
    uint8_t *data;
    size_t size;
    size_t cap;
    int dev_id; /* 1=console, 2=null, 3=urandom */
};

static struct vfs_node g_vfs[MAX_VFS_NODES];
static uint8_t g_vfs_arena[8 * 1024 * 1024]; /* 8 MiB file storage pool */
static size_t g_vfs_arena_used = 0;

static uint8_t *vfs_alloc(size_t cap) {
    cap = (cap + 15) & ~15ULL;
    if (g_vfs_arena_used + cap > sizeof(g_vfs_arena)) return NULL;
    uint8_t *p = &g_vfs_arena[g_vfs_arena_used];
    g_vfs_arena_used += cap;
    return p;
}

static void norm_path(const char *cwd, const char *in, char *out) {
    char tmp[256];
    if (in[0] == '/') {
        k_strcpy(tmp, in);
    } else {
        size_t cl = k_strlen(cwd);
        memcpy(tmp, cwd, cl);
        if (cl > 1) tmp[cl++] = '/';
        k_strcpy(tmp + cl, in);
    }
    /* Collapse ., .., duplicate slashes */
    char *segs[32];
    int nseg = 0;
    char *p = tmp;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        if (*p) *p++ = '\0';
        if (k_strcmp(start, ".") == 0) continue;
        if (k_strcmp(start, "..") == 0) { if (nseg > 0) nseg--; continue; }
        if (nseg < 32) segs[nseg++] = start;
    }
    if (nseg == 0) { out[0] = '/'; out[1] = '\0'; return; }
    size_t pos = 0;
    for (int i = 0; i < nseg && pos < 120; i++) {
        out[pos++] = '/';
        size_t sl = k_strlen(segs[i]);
        if (pos + sl >= 126) sl = 126 - pos;
        memcpy(out + pos, segs[i], sl);
        pos += sl;
    }
    out[pos] = '\0';
}

static struct vfs_node *vfs_find(const char *path) {
    for (int i = 0; i < MAX_VFS_NODES; i++) {
        if (g_vfs[i].used && k_strcmp(g_vfs[i].path, path) == 0) return &g_vfs[i];
    }
    return NULL;
}

static struct vfs_node *vfs_create(const char *path, int type, uint32_t mode, size_t initial_cap) {
    struct vfs_node *n = vfs_find(path);
    if (n) return n;
    for (int i = 0; i < MAX_VFS_NODES; i++) {
        if (!g_vfs[i].used) {
            g_vfs[i].used = 1;
            g_vfs[i].type = type;
            g_vfs[i].mode = mode;
            k_strcpy(g_vfs[i].path, path);
            g_vfs[i].size = 0;
            g_vfs[i].cap = 0;
            g_vfs[i].data = NULL;
            g_vfs[i].dev_id = 0;
            if (type == VFS_FILE && initial_cap > 0) {
                g_vfs[i].data = vfs_alloc(initial_cap);
                if (g_vfs[i].data) g_vfs[i].cap = initial_cap;
            }
            return &g_vfs[i];
        }
    }
    return NULL;
}

/* Exported staging buffer so JS can upload Mach-O binaries & text files into VFS */
static uint8_t g_upload_buf[2 * 1024 * 1024];

__attribute__((export_name("unxnu_upload_ptr")))
uint8_t *unxnu_upload_ptr(void) { return g_upload_buf; }

__attribute__((export_name("unxnu_fs_add")))
int unxnu_fs_add(const char *path, size_t len, uint32_t mode, int is_dir) {
    if (is_dir) {
        return vfs_create(path, VFS_DIR, mode ? mode : 040755, 0) ? 0 : -1;
    }
    size_t cap = len < 4096 ? 4096 : len;
    struct vfs_node *n = vfs_create(path, VFS_FILE, mode ? mode : 0100755, cap);
    if (!n || (len > 0 && !n->data)) return -1;
    if (len > n->cap) {
        uint8_t *nd = vfs_alloc(len);
        if (!nd) return -1;
        n->data = nd;
        n->cap = len;
    }
    memcpy(n->data, g_upload_buf, len);
    n->size = len;
    return 0;
}

/* ---- Pipes & File Descriptors --------------------------------------------- */
#define MAX_PIPES 16
struct kpipe {
    int used;
    int readers, writers;
    uint8_t buf[4096];
    size_t rpos, wpos, count;
};
static struct kpipe g_pipes[MAX_PIPES];

#define FD_NONE  0
#define FD_VFS   1
#define FD_PIPE_R 2
#define FD_PIPE_W 3

struct fd_entry {
    int kind;
    int idx;     /* vfs index or pipe index */
    size_t off;
    int flags;
};

/* ---- Mach IPC Ports & Message Queues -------------------------------------- */
#define MAX_MACH_PORTS 32
struct mach_msg_slot {
    int valid;
    uint32_t msgh_id;
    uint32_t size;
    uint8_t body[256];
};
struct mach_port_obj {
    int used;
    int owner_pid;
    struct mach_msg_slot q[8];
    int head, tail, count;
};
static struct mach_port_obj g_ports[MAX_MACH_PORTS];

static uint32_t mach_port_alloc(int owner_pid) {
    for (int i = 1; i < MAX_MACH_PORTS; i++) {
        if (!g_ports[i].used) {
            memset(&g_ports[i], 0, sizeof(g_ports[i]));
            g_ports[i].used = 1;
            g_ports[i].owner_pid = owner_pid;
            return (uint32_t)(0x1003 + i * 4); /* Mach port name convention */
        }
    }
    return 0;
}

static struct mach_port_obj *mach_port_lookup(uint32_t name) {
    if (name < 0x1007) return NULL;
    uint32_t idx = (name - 0x1003) / 4;
    if (idx == 0 || idx >= MAX_MACH_PORTS || !g_ports[idx].used) return NULL;
    return &g_ports[idx];
}

/* ---- Darwin Process Table ------------------------------------------------- */
#define MAX_PROCS 16
#define MAX_FDS   16

enum proc_state {
    PROC_UNUSED = 0,
    PROC_RUNNABLE = 1,
    PROC_WAITING = 2,
    PROC_ZOMBIE = 3,
};

struct kproc {
    int state;
    int pid;
    int ppid;
    int exit_code;
    int wait_target; /* -1 any, >0 specific pid */
    uint64_t wait_status_uaddr;
    uint64_t pgd;
    uint64_t brk_va;
    uint64_t mmap_next_va;
    uint64_t tpidrro;
    struct kw_regs regs;
    char comm[64];
    char cwd[128];
    struct fd_entry fds[MAX_FDS];
    uint32_t task_port;
    uint32_t thread_port;
};

static struct kproc g_procs[MAX_PROCS];
static int g_next_pid = 1;
static int g_cur_proc = 0;
static char g_hw_model[32] = "iPhoneDuo1,1";
static uint64_t g_commpage_pa = 0;

/* ---- Apple _COMM_PAGE Initialization (0x0000000fffffc000) ----------------- */
#define COMMPAGE64_BASE 0x0000000fffffc000ULL

static void init_commpage(void) {
    g_commpage_pa = alloc_frame();
    uint8_t *cp = pa_ptr(g_commpage_pa);
    memset(cp, 0, PAGE_SIZE);
    /* Signature at +0x000: "commpage 64-bit" */
    memcpy(cp + 0x000, "commpage 64-bit", 15);
    *(uint16_t *)(cp + 0x01e) = 14;         /* _COMM_PAGE_VERSION */
    *(uint32_t *)(cp + 0x020) = 0x000080fdU;/* _COMM_PAGE_CPU_CAPABILITIES */
    cp[0x022] = 6;                          /* _COMM_PAGE_NCPUS (A20 Pro 6-core) */
    *(uint64_t *)(cp + 0x038) = 12ULL * 1024 * 1024 * 1024; /* _COMM_PAGE_MEMORY_SIZE (12 GB) */
    cp[0x034] = 6;                          /* _COMM_PAGE_ACTIVE_CPUS */
    cp[0x035] = 6;                          /* _COMM_PAGE_PHYSICAL_CPUS */
    cp[0x036] = 6;                          /* _COMM_PAGE_LOGICAL_CPUS */
    /* Timebase numer=1, denom=1 (1ns ticks matching CNTFRQ 1GHz) */
    *(uint64_t *)(cp + 0x050) = 0;          /* _COMM_PAGE_NT_TSC_BASE */
    *(uint32_t *)(cp + 0x058) = 1;          /* numer */
    *(uint32_t *)(cp + 0x05c) = 1;          /* denom */
    *(uint64_t *)(cp + 0x090) = 0x01010000ffffULL; /* _COMM_PAGE_CPU_CAPABILITIES64 (AdvSIMD+Crypto+LSE+PAC) */
}

/* ---- Mach-O 64 + LC_DYLD_CHAINED_FIXUPS Loader (Kernel & Userland) -------- */
#define MH_MAGIC_64_VAL          0xfeedfacfU
#define LC_SEGMENT_64_VAL        0x19U
#define LC_SYMTAB_VAL            0x2U
#define LC_UNIXTHREAD_VAL        0x5U
#define LC_MAIN_VAL              0x80000028U
#define LC_DYLD_CHAINED_FIXUPS_V 0x80000034U

struct macho_hdr64 {
    uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};
struct macho_lc { uint32_t cmd, cmdsize; };
struct macho_seg64 {
    uint32_t cmd, cmdsize;
    char segname[16];
    uint64_t vmaddr, vmsize, fileoff, filesize;
    uint32_t maxprot, initprot, nsects, flags;
};
struct macho_sect64 {
    char sectname[16], segname[16];
    uint64_t addr, size;
    uint32_t offset, align, reloff, nreloc, flags, r1, r2, r3;
};
struct macho_entry_point_cmd {
    uint32_t cmd, cmdsize;
    uint64_t entryoff, stacksize;
};
struct macho_linkedit_data_cmd {
    uint32_t cmd, cmdsize, dataoff, datasize;
};
struct macho_symtab_cmd {
    uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize;
};
struct macho_nlist64 {
    uint32_t n_strx;
    uint8_t n_type, n_sect;
    uint16_t n_desc;
    uint64_t n_value;
};

struct chained_fixups_hdr {
    uint32_t fixups_version, starts_offset, imports_offset, symbols_offset;
    uint32_t imports_count, imports_format, symbols_format;
};
struct chained_starts_image {
    uint32_t seg_count;
    uint32_t seg_info_offset[1];
};
struct chained_starts_seg {
    uint32_t size;
    uint16_t page_size, pointer_format;
    uint64_t segment_offset;
    uint32_t max_valid_pointer;
    uint16_t page_count;
    uint16_t page_start[1];
};

static uint64_t guest_read64(uint64_t pgd, uint64_t va) {
    uint64_t pa = pmap_lookup_pa(pgd, va, NULL);
    if (!pa) return 0;
    return *(uint64_t *)(pa_ptr(pa) + (va & PAGE_MASK));
}

static void guest_write64(uint64_t pgd, uint64_t va, uint64_t v) {
    uint64_t pa = pmap_lookup_pa(pgd, va, NULL);
    if (!pa) return;
    *(uint64_t *)(pa_ptr(pa) + (va & PAGE_MASK)) = v;
}

static int walk_fixup_chain(uint64_t pgd, uint64_t addr, uint16_t fmt, uint64_t mh_base_va, uint64_t slide) {
    uint64_t stride = (fmt == 1 || fmt == 9 || fmt == 12 || fmt == 13 || fmt == 15) ? 8ULL : 4ULL;
    int fixed = 0;
    while (1) {
        uint64_t raw = guest_read64(pgd, addr);
        uint64_t next = 0;
        if (fmt == 1 || fmt == 7 || fmt == 9 || fmt == 10 || fmt == 12) {
            /* ARM64E formats */
            uint64_t auth = (raw >> 63) & 1ULL;
            uint64_t bind = (raw >> 62) & 1ULL;
            next = (raw >> 51) & 0x7ffULL;
            if (!bind) {
                if (auth) {
                    uint64_t target = mh_base_va + (raw & 0xffffffffULL);
                    uint64_t div = (raw >> 32) & 0xffffULL;
                    uint64_t addr_div = (raw >> 48) & 1ULL;
                    uint32_t key = (uint32_t)((raw >> 49) & 3ULL);
                    uint64_t disc = addr_div ? (div ? ((addr & 0x0000ffffffffffffULL) | (div << 48)) : addr) : div;
                    uint64_t signed_ptr = kw_pac_sign(g_cpu, target, disc, key);
                    guest_write64(pgd, addr, signed_ptr);
                } else {
                    uint64_t target;
                    if (fmt == 1 || fmt == 10) {
                        uint64_t b43 = raw & 0x000007ffffffffffULL;
                        uint64_t high8 = (raw >> 43) & 0xffULL;
                        int64_t sext43 = ((int64_t)(b43 << 21)) >> 21;
                        target = ((high8 << 56) | ((uint64_t)sext43 & 0x00ffffffffffffffULL)) + slide;
                    } else {
                        target = mh_base_va + (raw & 0x000007ffffffffffULL);
                    }
                    guest_write64(pgd, addr, target);
                }
                fixed++;
            }
        } else if (fmt == 2 || fmt == 6) {
            /* Plain 64-bit formats */
            uint64_t bind = (raw >> 63) & 1ULL;
            next = (raw >> 51) & 0xfffULL;
            if (!bind) {
                uint64_t t36 = raw & 0x0fffffffffULL;
                uint64_t high8 = (raw >> 36) & 0xffULL;
                uint64_t target = (fmt == 6 ? mh_base_va + t36 : t36 + slide) | (high8 << 56);
                guest_write64(pgd, addr, target);
                fixed++;
            }
        } else {
            break;
        }
        if (next == 0) break;
        addr += next * stride;
    }
    return fixed;
}

/* Apply LC_DYLD_CHAINED_FIXUPS inside a mapped Sv48 pmap using kw_pac_sign */
static int apply_chained_fixups(uint64_t pgd, const uint8_t *file, size_t file_len,
                                uint32_t dataoff, uint32_t datasize, uint64_t mh_base_va, uint64_t slide) {
    if ((uint64_t)dataoff + datasize > file_len || datasize < sizeof(struct chained_fixups_hdr))
        return -1;
    const uint8_t *cf_base = file + dataoff;
    const struct chained_fixups_hdr *fh = (const struct chained_fixups_hdr *)cf_base;
    if (fh->starts_offset >= datasize) return -1;
    const struct chained_starts_image *img = (const struct chained_starts_image *)(cf_base + fh->starts_offset);
    int fixed = 0;

    for (uint32_t s = 0; s < img->seg_count; s++) {
        uint32_t off = img->seg_info_offset[s];
        if (!off) continue;
        const struct chained_starts_seg *seg = (const struct chained_starts_seg *)((const uint8_t *)img + off);
        uint16_t fmt = seg->pointer_format;
        uint64_t seg_va = mh_base_va + seg->segment_offset;

        for (uint16_t p = 0; p < seg->page_count; p++) {
            uint16_t start = seg->page_start[p];
            if (start == 0xFFFF) continue;
            uint64_t addr = seg_va + (uint64_t)p * seg->page_size + (start & 0x7FFFU);
            fixed += walk_fixup_chain(pgd, addr, fmt, mh_base_va, slide);
        }
    }
    return fixed;
}

/* Apply __TEXT,__chain_starts (dyld_chained_starts_offsets from -Wl,-fixup_chains_section) */
static int apply_chain_starts_section(uint64_t pgd, const uint8_t *file, size_t file_len,
                                      uint32_t dataoff, uint32_t datasize, uint64_t mh_base_va, uint64_t slide) {
    if ((uint64_t)dataoff + datasize > file_len || datasize < 8U)
        return -1;
    const uint32_t *words = (const uint32_t *)(file + dataoff);
    uint16_t fmt = (uint16_t)words[0];
    uint32_t count = words[1];
    if (8ULL + (uint64_t)count * 4ULL > datasize)
        return -1;
    int fixed = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (words[2 + i] == 0xFFFFFFFFU) continue;
        fixed += walk_fixup_chain(pgd, mh_base_va + words[2 + i], fmt, mh_base_va, slide);
    }
    return fixed;
}

static uint64_t macho_find_symbol(const uint8_t *file, size_t file_len, const char *want, uint64_t slide) {
    const struct macho_hdr64 *mh = (const struct macho_hdr64 *)file;
    const uint8_t *p = file + sizeof(*mh);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct macho_lc *lc = (const struct macho_lc *)p;
        if (lc->cmd == LC_SYMTAB_VAL) {
            const struct macho_symtab_cmd *st = (const struct macho_symtab_cmd *)p;
            if ((uint64_t)st->symoff + (uint64_t)st->nsyms * sizeof(struct macho_nlist64) <= file_len &&
                (uint64_t)st->stroff + st->strsize <= file_len) {
                const struct macho_nlist64 *nl = (const struct macho_nlist64 *)(file + st->symoff);
                const char *strs = (const char *)(file + st->stroff);
                for (uint32_t k = 0; k < st->nsyms; k++) {
                    if ((nl[k].n_type & 0x0e) == 0x0e && nl[k].n_strx < st->strsize) {
                        if (k_strcmp(strs + nl[k].n_strx, want) == 0) return nl[k].n_value + slide;
                    }
                }
            }
        }
        p += lc->cmdsize;
    }
    return 0;
}

/* Load Mach-O segments into pgd; returns 0 on success */
static int load_macho_into_pmap(uint64_t pgd, const uint8_t *file, size_t file_len,
                                int is_kernel, uint64_t *out_entry, uint64_t *out_mh_va,
                                uint64_t *out_max_va, int *out_fixups) {
    if (!file || file_len < sizeof(struct macho_hdr64)) return -8;
    const struct macho_hdr64 *mh = (const struct macho_hdr64 *)file;
    if (mh->magic != MH_MAGIC_64_VAL) return -8;

    uint64_t mh_base_va = ~0ULL;
    uint64_t max_va = 0;
    uint64_t entry_va = 0;
    int has_entry_off = 0;
    uint64_t entry_off = 0;
    uint32_t cf_off = 0, cf_size = 0;
    uint32_t cs_off = 0, cs_size = 0;

    const uint8_t *p = file + sizeof(*mh);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct macho_lc *lc = (const struct macho_lc *)p;
        if (lc->cmd == LC_SEGMENT_64_VAL) {
            const struct macho_seg64 *seg = (const struct macho_seg64 *)p;
            if (seg->vmsize == 0 || k_strncmp(seg->segname, "__PAGEZERO", 16) == 0) {
                p += lc->cmdsize;
                continue;
            }
            const struct macho_sect64 *sects = (const struct macho_sect64 *)(p + sizeof(struct macho_seg64));
            for (uint32_t si = 0; si < seg->nsects; si++) {
                if (k_strncmp(sects[si].sectname, "__chain_starts", 16) == 0 && sects[si].size >= 8U) {
                    cs_off = sects[si].offset;
                    cs_size = (uint32_t)sects[si].size;
                }
            }
            if (seg->fileoff == 0 && k_strncmp(seg->segname, "__TEXT", 16) == 0)
                mh_base_va = seg->vmaddr;
            if (seg->vmaddr < mh_base_va) mh_base_va = seg->vmaddr;
            if (seg->vmaddr + seg->vmsize > max_va) max_va = seg->vmaddr + seg->vmsize;

            uint64_t flags = PTE_R | (is_kernel ? 0 : PTE_U);
            if (seg->initprot & 2) flags |= PTE_W;
            if (seg->initprot & 4) flags |= PTE_X;
            /* Allow writing chained fixups during load; keep RWX/RW as needed */
            uint64_t va_start = seg->vmaddr & ~PAGE_MASK;
            uint64_t va_end = (seg->vmaddr + seg->vmsize + PAGE_MASK) & ~PAGE_MASK;
            for (uint64_t va = va_start; va < va_end; va += PAGE_SIZE) {
                uint64_t pa = pmap_lookup_pa(pgd, va, NULL);
                if (!pa) {
                    pa = alloc_frame();
                    if (!pa) return -12;
                }
                pmap_enter(pgd, va, pa, flags | PTE_W);
            }
            if (seg->filesize > 0 && seg->fileoff + seg->filesize <= file_len) {
                for (uint64_t off = 0; off < seg->filesize; ) {
                    uint64_t va = seg->vmaddr + off;
                    uint64_t pa = pmap_lookup_pa(pgd, va, NULL);
                    size_t poff = va & PAGE_MASK;
                    size_t chunk = PAGE_SIZE - poff;
                    if (chunk > seg->filesize - off) chunk = (size_t)(seg->filesize - off);
                    memcpy(pa_ptr(pa) + poff, file + seg->fileoff + off, chunk);
                    off += chunk;
                }
            }
        } else if (lc->cmd == LC_MAIN_VAL) {
            const struct macho_entry_point_cmd *ep = (const struct macho_entry_point_cmd *)p;
            entry_off = ep->entryoff;
            has_entry_off = 1;
        } else if (lc->cmd == LC_UNIXTHREAD_VAL) {
            const uint32_t *t = (const uint32_t *)(p + sizeof(struct macho_lc));
            entry_va = *(const uint64_t *)(t + 2 + 2 * 32);
        } else if (lc->cmd == LC_DYLD_CHAINED_FIXUPS_V) {
            const struct macho_linkedit_data_cmd *ld = (const struct macho_linkedit_data_cmd *)p;
            cf_off = ld->dataoff;
            cf_size = ld->datasize;
        }
        p += lc->cmdsize;
    }

    if (mh_base_va == ~0ULL) return -8;
    if (has_entry_off) entry_va = mh_base_va + entry_off;

    int fixups = 0;
    if (cf_size > 0) {
        fixups = apply_chained_fixups(pgd, file, file_len, cf_off, cf_size, mh_base_va, 0);
    } else if (cs_size > 0) {
        fixups = apply_chain_starts_section(pgd, file, file_len, cs_off, cs_size, mh_base_va, 0);
    }

    /* Tighten segment permissions (drop temporary PTE_W on read-only __TEXT) */
    p = file + sizeof(*mh);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct macho_lc *lc = (const struct macho_lc *)p;
        if (lc->cmd == LC_SEGMENT_64_VAL) {
            const struct macho_seg64 *seg = (const struct macho_seg64 *)p;
            if (seg->vmsize > 0 && k_strncmp(seg->segname, "__PAGEZERO", 16) != 0 && !(seg->initprot & 2)) {
                uint64_t va_start = seg->vmaddr & ~PAGE_MASK;
                uint64_t va_end = (seg->vmaddr + seg->vmsize + PAGE_MASK) & ~PAGE_MASK;
                for (uint64_t va = va_start; va < va_end; va += PAGE_SIZE) {
                    uint64_t *pte = pmap_walk(pgd, va, 0);
                    if (pte && (*pte & PTE_V)) *pte &= ~(PTE_W | PTE_D);
                }
            }
        }
        p += lc->cmdsize;
    }

    kw_flush_tlb_all(g_cpu);
    if (out_entry) *out_entry = entry_va;
    if (out_mh_va) *out_mh_va = mh_base_va;
    if (out_max_va) *out_max_va = (max_va + PAGE_MASK) & ~PAGE_MASK;
    if (out_fixups) *out_fixups = fixups;
    return 0;
}

/* ---- Stage 1: Hosted XNU arm64e Kernel Bring-Up (TTBR1 + xnulinux ABI) ----- */
struct xnu_boot_args_v2 {
    uint16_t Revision, Version;
    uint64_t virtBase, physBase, memSize, topOfKernelData;
    struct { uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth; } Video;
    uint32_t machineType;
    uint64_t deviceTreeP;
    uint32_t deviceTreeLength;
    char CommandLine[1024];
    uint64_t bootFlags, memSizeActual;
};

static int run_hosted_xnu_kernel_stage(void) {
    struct vfs_node *kn = vfs_find("/boot/kernel.arm64e.macho");
    if (!kn || !kn->data) return 0;

    g_kpgd = alloc_frame();
    kw_set_kpgd(g_cpu, g_kpgd);
    kw_set_pac_keys(g_cpu, g_kern_pac_keys, 0x1fULL); /* Enable IA, IB, DA, DB, GA */

    uint64_t entry = 0, mh_va = 0, max_va = 0;
    int fixups = 0;
    int err = load_macho_into_pmap(g_kpgd, kn->data, kn->size, 1, &entry, &mh_va, &max_va, &fixups);
    if (err < 0) return err;

    /* Allocate high-VA trampoline page (SVC #0x4242; RET), boot_args + ADT page, and kernel stack */
    uint64_t tramp_va = 0xffffffe000001000ULL;
    uint64_t boot_va  = 0xffffffe000002000ULL;
    uint64_t adt_va   = 0xffffffe000003000ULL;
    uint64_t kstk_va  = 0xffffffe0000f0000ULL;

    uint64_t tramp_pa = alloc_frame();
    uint64_t boot_pa  = alloc_frame();
    uint64_t adt_pa   = alloc_frame();
    for (int i = 0; i < 4; i++) {
        pmap_enter(g_kpgd, kstk_va + (uint64_t)i * PAGE_SIZE, alloc_frame(), PTE_R | PTE_W);
    }
    pmap_enter(g_kpgd, tramp_va, tramp_pa, PTE_R | PTE_X);
    pmap_enter(g_kpgd, boot_va,  boot_pa,  PTE_R | PTE_W);
    pmap_enter(g_kpgd, adt_va,   adt_pa,   PTE_R | PTE_W);

    /* Write linux64_hook trampoline:
     *   svc #0x4242  -> 0xd4084841
     *   ret          -> 0xd65f03c0
     */
    uint32_t *tramp = (uint32_t *)pa_ptr(tramp_pa);
    tramp[0] = 0xd4084841U;
    tramp[1] = 0xd65f03c0U;

    /* Build Apple Flattened Device Tree using xnulinux's real adt.c */
    struct adt dt;
    adt_init(&dt, pa_ptr(adt_pa), PAGE_SIZE);
    adt_node(&dt, 4, 2); /* root "/" with 2 children: chosen, cpus */
    adt_prop_str(&dt, "name", "device-tree");
    adt_prop_str(&dt, "model", g_hw_model);
    adt_prop_str(&dt, "compatible", "Apple,UnXNU-Wasm64");
    adt_prop_u32(&dt, "#address-cells", 2);

    /* child 1: /chosen */
    adt_node(&dt, 3, 0);
    adt_prop_str(&dt, "name", "chosen");
    adt_prop_str(&dt, "boot-args", "-v serial=1 unxnu_wasm64=1 amfi_get_out_of_my_way=1");
    adt_prop_u64(&dt, "random-seed", 0x20261129deadbeefULL);

    /* child 2: /cpus */
    adt_node(&dt, 1, 1);
    adt_prop_str(&dt, "name", "cpus");
    adt_node(&dt, 3, 0);
    adt_prop_str(&dt, "name", "cpu0");
    adt_prop_str(&dt, "compatible", "apple,icestorm-firestorm-wasm64");
    adt_prop_u64(&dt, "timebase-frequency", 1000000000ULL);

    /* Map GOP boot framebuffer (XnuDisplay Stage 1: 960x600x32bpp) at 0xffffffe001000000 */
    uint64_t kfb_va = 0xffffffe001000000ULL;
    for (uint64_t i = 0; i < FB_FRAMES; i++) {
        retain_frame(g_fb_pa + i * PAGE_SIZE);
        pmap_enter(g_kpgd, kfb_va + i * PAGE_SIZE, g_fb_pa + i * PAGE_SIZE, PTE_R | PTE_W | PTE_SHARED);
    }

    /* Populate XNU boot_args_v2 */
    struct xnu_boot_args_v2 *ba = (struct xnu_boot_args_v2 *)pa_ptr(boot_pa);
    ba->Revision = 2;
    ba->Version = 2;
    ba->virtBase = 0xffffffe000000000ULL;
    ba->physBase = 0x800000000ULL;
    ba->memSize = (uint64_t)NFRAMES * PAGE_SIZE;
    ba->topOfKernelData = ba->physBase + (max_va - mh_va);
    ba->Video.v_baseAddr = kfb_va;
    ba->Video.v_display = 1;
    ba->Video.v_rowBytes = FB_STRIDE;
    ba->Video.v_width = FB_WIDTH;
    ba->Video.v_height = FB_HEIGHT;
    ba->Video.v_depth = 32;
    ba->deviceTreeP = adt_va;
    ba->deviceTreeLength = (uint32_t)adt_size(&dt);
    k_strcpy(ba->CommandLine, "debug=0x8 -v unxnu=wasm64 kwemu=arm64e");

    /* Wire up xnulinux symbols (_arm_init, _linux64_hook, _linux64_abi_version) */
    uint64_t a_init = macho_find_symbol(kn->data, kn->size, "_arm_init", 0);
    uint64_t a_hook = macho_find_symbol(kn->data, kn->size, "_linux64_hook", 0);
    uint64_t a_host_abi = macho_find_symbol(kn->data, kn->size, "_linux64_host_abi_version", 0);
    if (!a_init) a_init = entry;
    if (a_host_abi) {
        uint64_t pa = pmap_lookup_pa(g_kpgd, a_host_abi, NULL);
        if (pa) *(uint32_t *)(pa_ptr(pa) + (a_host_abi & PAGE_MASK)) = LINUX64_ABI_VERSION;
    }
    if (a_hook) {
        /* Sign _linux64_hook with Key IA (modifier 0, for BLRAAZ) */
        uint64_t signed_hook = kw_pac_sign(g_cpu, tramp_va, 0, 0 /* KEY_IA */);
        guest_write64(g_kpgd, a_hook, signed_hook);
    }
    kw_flush_tlb_all(g_cpu);

    struct kw_regs kregs;
    memset(&kregs, 0, sizeof(kregs));
    kregs.pc = a_init;
    kregs.sp = kstk_va + 4 * PAGE_SIZE - 16;
    kregs.x[0] = boot_va;
    /* Sign return address to trampoline halt in case _arm_init returns */
    kregs.x[30] = tramp_va;

    while (1) {
        g_cpu->budget = 500000;
        uint32_t ev = kw_run(g_cpu, &kregs);
        if (ev == KW_EV_BUDGET) continue;
        if (ev == KW_EV_SYSCALL && kw_last_svc_imm(g_cpu) == 0x4242) {
            g_linux64_upcalls++;
            uint64_t call_id = kregs.x[0];
            uint64_t a1 = kregs.x[1];
            uint64_t a2 = kregs.x[2];
            if (call_id == LINUX64_CALL_KPRINTF) {
                char line[512];
                if (copyinstr(g_kpgd, a1, line, sizeof(line)) == 0) kprint(line);
                kregs.x[0] = 0;
            } else if (call_id == LINUX64_CALL_CONSOLE_WRITE) {
                char buf[512];
                size_t n = a2 < sizeof(buf) ? (size_t)a2 : sizeof(buf);
                if (copyin(g_kpgd, a1, buf, n) == 0) host_write(buf, n);
                kregs.x[0] = 0;
            } else if (call_id == LINUX64_CALL_RANDOM) {
                uint8_t rbuf[256];
                size_t n = a2 < sizeof(rbuf) ? (size_t)a2 : sizeof(rbuf);
                host_random(rbuf, n);
                copyout(g_kpgd, rbuf, a1, n);
                kregs.x[0] = 0;
            } else if (call_id == LINUX64_CALL_WALLCLOCK) {
                uint64_t ns = host_time_ns();
                uint64_t wc[2] = { ns / 1000000000ULL, ns % 1000000000ULL };
                copyout(g_kpgd, wc, a1, sizeof(wc));
                kregs.x[0] = 0;
            } else if (call_id == LINUX64_CALL_INPUT_READ) {
                struct linux64_buf_req req;
                if (copyin(g_kpgd, a1, &req, sizeof(req)) == 0) {
                    size_t max_ev = req.len / sizeof(struct linux64_input_event);
                    size_t n = 0;
                    while (n < max_ev && g_input_count > 0) {
                        copyout(g_kpgd, &g_input_ring[g_input_r], (uint64_t)req.buf + n * 8, 8);
                        g_input_r = (g_input_r + 1) % INPUT_RING_CAP;
                        g_input_count--;
                        n++;
                    }
                    req.result = (int64_t)(n * 8);
                    copyout(g_kpgd, &req, a1, sizeof(req));
                }
                kregs.x[0] = 0;
            } else if (call_id == LINUX64_CALL_USER_ENTER || call_id == LINUX64_CALL_HALT) {
                /* Kernel stage complete: mark boot splash frame ready & transition to EL0! */
                g_fb_seq++;
                break;
            } else {
                kregs.x[0] = 0;
            }
            continue;
        }
        kprint("[unxnu] Hosted XNU kernel stage trap ev=");
        kprint_u64_dec(ev);
        kprint(" pc=");
        kprint_hex(kregs.pc);
        kprint(" addr=");
        kprint_hex(g_cpu->ev.addr);
        kprint("\r\n");
        return -1;
    }

    /* Unbind TTBR1 before entering unprivileged EL0 userland */
    kw_set_kpgd(g_cpu, 0);
    return 0;
}

/* ---- Stage 2: Darwin EL0 Process Setup & execve --------------------------- */
#define USER_STACK_TOP  0x000000016fffc000ULL
#define USER_STACK_SIZE (64 * 1024ULL)
#define USER_TLS_VA     0x000000016fffd000ULL
#define USER_MMAP_BASE  0x0000000200000000ULL

static int proc_setup_exec(struct kproc *pr, const char *path,
                           int argc, char argv_buf[16][128], int envc, char env_buf[8][128]) {
    struct vfs_node *vn = vfs_find(path);
    if (!vn || vn->type != VFS_FILE || !vn->data) return -2; /* ENOENT */

    uint64_t new_pgd = alloc_frame();
    if (!new_pgd) return -12;

    /* Set user PAC keys before loading so LC_DYLD_CHAINED_FIXUPS signs with user keys */
    kw_set_pac_keys(g_cpu, g_user_pac_keys, 0x1fULL);

    uint64_t entry = 0, mh_va = 0, max_va = 0;
    int fixups = 0;
    int err = load_macho_into_pmap(new_pgd, vn->data, vn->size, 0, &entry, &mh_va, &max_va, &fixups);
    if (err < 0) {
        pmap_destroy_level(new_pgd, 3);
        return err;
    }

    /* Map Apple _COMM_PAGE at 0x0000000fffffc000 (read + exec for user) */
    retain_frame(g_commpage_pa);
    pmap_enter(new_pgd, COMMPAGE64_BASE, g_commpage_pa, PTE_R | PTE_X | PTE_U);

    /* Map 64 KiB user stack + 4 KiB pthread TLS/TSD page */
    for (uint64_t off = 0; off < USER_STACK_SIZE; off += PAGE_SIZE) {
        pmap_enter(new_pgd, (USER_STACK_TOP - USER_STACK_SIZE) + off, alloc_frame(), PTE_R | PTE_W | PTE_U);
    }
    uint64_t tls_pa = alloc_frame();
    pmap_enter(new_pgd, USER_TLS_VA, tls_pa, PTE_R | PTE_W | PTE_U);
    /* TSD slot 0 = self pointer, slot 1 = errno addr */
    *(uint64_t *)pa_ptr(tls_pa) = USER_TLS_VA;

    /* Build Darwin ABI stack frame:
     *   sp+0:   mh_execute_header (or argc at sp+0 and x0=argc, x1=argv, x2=envp, x3=apple)
     *   Standard Darwin main/entry layout pushed on stack:
     *   [argc] [argv[0]..argv[n-1], NULL] [envp[0]..NULL] [apple[0]..NULL] + string area
     */
    uint64_t str_sp = USER_STACK_TOP - 64;
    uint64_t argv_ptrs[17];
    uint64_t env_ptrs[9];
    uint64_t apple_ptr = 0;

    char exec_apple[160];
    k_strcpy(exec_apple, "executable_path=");
    k_strcpy(exec_apple + 16, path);
    size_t alen = k_strlen(exec_apple) + 1;
    str_sp = (str_sp - alen) & ~7ULL;
    copyout(new_pgd, exec_apple, str_sp, alen);
    apple_ptr = str_sp;

    for (int i = envc - 1; i >= 0; i--) {
        size_t l = k_strlen(env_buf[i]) + 1;
        str_sp = (str_sp - l) & ~7ULL;
        copyout(new_pgd, env_buf[i], str_sp, l);
        env_ptrs[i] = str_sp;
    }
    env_ptrs[envc] = 0;

    for (int i = argc - 1; i >= 0; i--) {
        size_t l = k_strlen(argv_buf[i]) + 1;
        str_sp = (str_sp - l) & ~7ULL;
        copyout(new_pgd, argv_buf[i], str_sp, l);
        argv_ptrs[i] = str_sp;
    }
    argv_ptrs[argc] = 0;

    size_t frame_words = 1 + (size_t)(argc + 1) + (size_t)(envc + 1) + 2;
    uint64_t sp = (str_sp - frame_words * 8) & ~15ULL;
    uint64_t cur = sp;
    uint64_t argc_u64 = (uint64_t)argc;
    copyout(new_pgd, &argc_u64, cur, 8); cur += 8;
    uint64_t argv_base = cur;
    for (int i = 0; i <= argc; i++) { copyout(new_pgd, &argv_ptrs[i], cur, 8); cur += 8; }
    uint64_t envp_base = cur;
    for (int i = 0; i <= envc; i++) { copyout(new_pgd, &env_ptrs[i], cur, 8); cur += 8; }
    uint64_t apple_base = cur;
    copyout(new_pgd, &apple_ptr, cur, 8); cur += 8;
    uint64_t zero = 0;
    copyout(new_pgd, &zero, cur, 8);

    if (pr->pgd) pmap_destroy_level(pr->pgd, 3);
    pr->pgd = new_pgd;
    pr->brk_va = max_va;
    pr->mmap_next_va = USER_MMAP_BASE;
    pr->tpidrro = USER_TLS_VA;

    /* Extract basename for ps comm */
    const char *base = path;
    for (const char *q = path; *q; q++) if (*q == '/') base = q + 1;
    k_strcpy(pr->comm, *base ? base : path);

    memset(&pr->regs, 0, sizeof(pr->regs));
    pr->regs.pc = entry;
    pr->regs.sp = sp;
    pr->regs.tpidr_el0 = USER_TLS_VA;
    pr->regs.x[0] = (uint64_t)argc;
    pr->regs.x[1] = argv_base;
    pr->regs.x[2] = envp_base;
    pr->regs.x[3] = apple_base;
    return 0;
}

/* ---- Darwin Stat64 Layout (arm64 macOS <sys/stat.h>) ---------------------- */
struct darwin_timespec { int64_t tv_sec; int64_t tv_nsec; };
struct darwin_stat64 {
    int32_t  st_dev;
    uint16_t st_mode;
    uint16_t st_nlink;
    uint64_t st_ino;
    uint32_t st_uid;
    uint32_t st_gid;
    int32_t  st_rdev;
    int32_t  _pad0;
    struct darwin_timespec st_atimespec;
    struct darwin_timespec st_mtimespec;
    struct darwin_timespec st_ctimespec;
    struct darwin_timespec st_birthtimespec;
    int64_t  st_size;
    int64_t  st_blocks;
    int32_t  st_blksize;
    uint32_t st_flags;
    uint32_t st_gen;
    int32_t  st_lspare;
    int64_t  st_qspare[2];
};

static void fill_stat64(struct vfs_node *vn, int idx, struct darwin_stat64 *st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_mode = (uint16_t)vn->mode;
    st->st_nlink = 1;
    st->st_ino = (uint64_t)(idx + 100);
    st->st_size = (int64_t)vn->size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)((vn->size + 511) / 512);
    uint64_t sec = (int64_t)(host_time_ns() / 1000000000ULL);
    st->st_mtimespec.tv_sec = (int64_t)sec;
    st->st_atimespec.tv_sec = (int64_t)sec;
    st->st_ctimespec.tv_sec = (int64_t)sec;
}

/* Darwin dirent64 (<sys/dirent.h> with __DARWIN_64_BIT_INO_T) */
struct darwin_dirent64 {
    uint64_t d_ino;
    uint64_t d_seekoff;
    uint16_t d_reclen;
    uint16_t d_namlen;
    uint8_t  d_type;
    char     d_name[256];
};

/* ---- Mach Traps (x16 < 0) & BSD Syscalls (x16 > 0) ------------------------ */
#define NZCV_CARRY (1U << 29)

static void set_bsd_ok(struct kw_regs *r, uint64_t v0, uint64_t v1) {
    r->nzcv &= ~NZCV_CARRY;
    r->x[0] = v0;
    r->x[1] = v1;
}

static void set_bsd_err(struct kw_regs *r, int pos_errno) {
    r->nzcv |= NZCV_CARRY;
    r->x[0] = (uint64_t)pos_errno;
}

static void handle_mach_trap(struct kproc *pr, int64_t trap_no) {
    g_mach_traps++;
    struct kw_regs *r = &pr->regs;
    switch (trap_no) {
        case -3: /* mach_absolute_time */
            r->x[0] = host_time_ns();
            return;
        case -10: { /* _kernelrpc_mach_vm_allocate_trap(target, addr_ptr, size, flags) */
            uint64_t addr_ptr = r->x[1];
            uint64_t sz = (r->x[2] + PAGE_MASK) & ~PAGE_MASK;
            if (sz == 0) { r->x[0] = 0; return; }
            uint64_t base = pr->mmap_next_va;
            pr->mmap_next_va += sz + PAGE_SIZE;
            for (uint64_t o = 0; o < sz; o += PAGE_SIZE) {
                uint64_t pa = alloc_frame();
                if (!pa) { r->x[0] = 3 /* KERN_NO_SPACE */; return; }
                pmap_enter(pr->pgd, base + o, pa, PTE_R | PTE_W | PTE_U);
            }
            copyout(pr->pgd, &base, addr_ptr, 8);
            r->x[0] = 0;
            return;
        }
        case -12: /* _kernelrpc_mach_vm_deallocate_trap */
            r->x[0] = 0;
            return;
        case -16: { /* _kernelrpc_mach_port_allocate_trap(target, right, name_ptr) */
            uint64_t name_ptr = r->x[2];
            uint32_t port = mach_port_alloc(pr->pid);
            if (!port) { r->x[0] = 6 /* KERN_RESOURCE_SHORTAGE */; return; }
            copyout(pr->pgd, &port, name_ptr, 4);
            r->x[0] = 0;
            return;
        }
        case -26: /* mach_reply_port */
            r->x[0] = mach_port_alloc(pr->pid);
            return;
        case -27: /* thread_self_trap */
            r->x[0] = pr->thread_port;
            return;
        case -28: /* task_self_trap */
            r->x[0] = pr->task_port;
            return;
        case -29: /* host_self_trap */
            r->x[0] = 0x0f03;
            return;
        case -31: /* mach_msg_trap(msg, option, send_size, rcv_size, rcv_name, timeout, notify) */
        case -47: {
            /* Minimal real Mach IPC message header:
             *   +0: msgh_bits (u32), +4: msgh_size (u32), +8: msgh_remote_port (u32),
             *   +12: msgh_local_port (u32), +16: msgh_voucher_port (u32), +20: msgh_id (s32)
             */
            uint64_t msg_va = r->x[0];
            uint32_t opt = (uint32_t)r->x[1];
            uint32_t send_sz = (uint32_t)r->x[2];
            uint32_t rcv_sz = (uint32_t)r->x[3];
            uint32_t rcv_name = (uint32_t)r->x[4];

            if (opt & 1 /* MACH_SEND_MSG */) {
                uint8_t buf[256];
                if (send_sz < 24 || send_sz > sizeof(buf)) { r->x[0] = 0x10000003U; return; }
                if (copyin(pr->pgd, msg_va, buf, send_sz) < 0) { r->x[0] = 0x10000002U; return; }
                uint32_t remote = *(uint32_t *)(buf + 8);
                uint32_t local  = *(uint32_t *)(buf + 12);
                struct mach_port_obj *mp = mach_port_lookup(remote);
                if (!mp || mp->count >= 8) { r->x[0] = 0x10000004U; return; }
                struct mach_msg_slot *sl = &mp->q[mp->tail];
                sl->valid = 1;
                sl->size = send_sz;
                sl->msgh_id = *(uint32_t *)(buf + 20);
                memcpy(sl->body, buf, send_sz);
                /* In received header: remote_port = sender's reply(local) port, local_port = dest */
                *(uint32_t *)(sl->body + 8) = local;
                *(uint32_t *)(sl->body + 12) = remote;
                mp->tail = (mp->tail + 1) & 7;
                mp->count++;
            }
            if (opt & 2 /* MACH_RCV_MSG */) {
                struct mach_port_obj *mp = mach_port_lookup(rcv_name);
                if (!mp || mp->count == 0) { r->x[0] = 0x10004003U /* MACH_RCV_TIMED_OUT */; return; }
                struct mach_msg_slot *sl = &mp->q[mp->head];
                uint32_t cp_sz = sl->size < rcv_sz ? sl->size : rcv_sz;
                if (copyout(pr->pgd, sl->body, msg_va, cp_sz) < 0) { r->x[0] = 0x10004002U; return; }
                sl->valid = 0;
                mp->head = (mp->head + 1) & 7;
                mp->count--;
            }
            r->x[0] = 0; /* MACH_MSG_SUCCESS */
            return;
        }
        case -89: { /* mach_timebase_info_trap(info_ptr) */
            uint32_t tb[2] = { 1, 1 };
            if (copyout(pr->pgd, tb, r->x[0], 8) < 0) { r->x[0] = 1; return; }
            r->x[0] = 0;
            return;
        }
        default:
            r->x[0] = 0;
            return;
    }
}

static int alloc_fd(struct kproc *pr) {
    for (int i = 0; i < MAX_FDS; i++) if (pr->fds[i].kind == FD_NONE) return i;
    return -1;
}

static void close_fd(struct kproc *pr, int fd) {
    if (fd < 0 || fd >= MAX_FDS || pr->fds[fd].kind == FD_NONE) return;
    int kind = pr->fds[fd].kind;
    int idx = pr->fds[fd].idx;
    if (kind == FD_PIPE_R && g_pipes[idx].readers > 0) g_pipes[idx].readers--;
    if (kind == FD_PIPE_W && g_pipes[idx].writers > 0) g_pipes[idx].writers--;
    if ((kind == FD_PIPE_R || kind == FD_PIPE_W) && g_pipes[idx].readers == 0 && g_pipes[idx].writers == 0)
        g_pipes[idx].used = 0;
    pr->fds[fd].kind = FD_NONE;
}

static void wake_parent_wait(int parent_pid) {
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state == PROC_WAITING && g_procs[i].pid == parent_pid) {
            /* Check if any matching zombie child exists */
            for (int c = 0; c < MAX_PROCS; c++) {
                if (g_procs[c].state == PROC_ZOMBIE && g_procs[c].ppid == parent_pid &&
                    (g_procs[i].wait_target <= 0 || g_procs[i].wait_target == g_procs[c].pid)) {
                    uint32_t st = (uint32_t)((g_procs[c].exit_code & 0xff) << 8);
                    if (g_procs[i].wait_status_uaddr)
                        copyout(g_procs[i].pgd, &st, g_procs[i].wait_status_uaddr, 4);
                    set_bsd_ok(&g_procs[i].regs, (uint64_t)g_procs[c].pid, 0);
                    g_procs[c].state = PROC_UNUSED;
                    g_procs[i].state = PROC_RUNNABLE;
                    break;
                }
            }
        }
    }
}

static int handle_sysctl_name(struct kproc *pr, const char *name, uint64_t oldp, uint64_t oldlenp) {
    char str_val[256];
    uint64_t u64_val = 0;
    uint32_t u32_val = 0;
    int kind = 0; /* 1=str, 2=u64, 3=u32 */

    if (k_strcmp(name, "kern.ostype") == 0) { k_strcpy(str_val, "Darwin"); kind = 1; }
    else if (k_strcmp(name, "kern.osrelease") == 0) { k_strcpy(str_val, "27.2.0"); kind = 1; }
    else if (k_strcmp(name, "kern.osproductversion") == 0) { k_strcpy(str_val, "27.2.1"); kind = 1; }
    else if (k_strcmp(name, "kern.hostname") == 0) { k_strcpy(str_val, "iphone-duo.local"); kind = 1; }
    else if (k_strcmp(name, "kern.version") == 0) {
        k_strcpy(str_val, "Darwin Kernel Version 27.2.0: UnXNU-Wasm64 (unkernel kwemu arm64e + xnulinux); RELEASE_ARM64E_WASM64");
        kind = 1;
    }
    else if (k_strcmp(name, "hw.machine") == 0) { k_strcpy(str_val, "arm64e"); kind = 1; }
    else if (k_strcmp(name, "hw.model") == 0) { k_strcpy(str_val, g_hw_model); kind = 1; }
    else if (k_strcmp(name, "machdep.cpu.brand_string") == 0) {
        k_strcpy(str_val, "Apple A20 Pro (kwemu arm64e + FEAT_PAuth on WebAssembly memory64)");
        kind = 1;
    }
    else if (k_strcmp(name, "hw.ncpu") == 0 || k_strcmp(name, "hw.logicalcpu") == 0) { u32_val = 6; kind = 3; }
    else if (k_strcmp(name, "hw.pagesize") == 0) { u64_val = 4096; kind = 2; }
    else if (k_strcmp(name, "hw.memsize") == 0) { u64_val = (uint64_t)NFRAMES * PAGE_SIZE; kind = 2; }
    else if (k_strcmp(name, "unxnu.icount") == 0) { u64_val = g_cpu->icount; kind = 2; }
    else if (k_strcmp(name, "unxnu.cow_faults") == 0) { u64_val = g_cow_faults; kind = 2; }
    else if (k_strcmp(name, "unxnu.pac_signs") == 0) {
        uint64_t st[3]; kw_get_pac_stats(g_cpu, st); u64_val = st[0]; kind = 2;
    }
    else if (k_strcmp(name, "unxnu.pac_auths") == 0) {
        uint64_t st[3]; kw_get_pac_stats(g_cpu, st); u64_val = st[1]; kind = 2;
    }
    else return -2; /* ENOENT */

    size_t src_len = kind == 1 ? k_strlen(str_val) + 1 : (kind == 2 ? 8 : 4);
    const void *src = kind == 1 ? (const void *)str_val : (kind == 2 ? (const void *)&u64_val : (const void *)&u32_val);

    uint64_t req_len = src_len;
    if (oldlenp) {
        if (copyin(pr->pgd, oldlenp, &req_len, 8) < 0) return -14;
        uint64_t out_len = src_len;
        copyout(pr->pgd, &out_len, oldlenp, 8);
    }
    if (oldp) {
        size_t n = req_len < src_len ? (size_t)req_len : src_len;
        if (copyout(pr->pgd, src, oldp, n) < 0) return -14;
    }
    return 0;
}

static void handle_bsd_syscall(struct kproc *pr, uint64_t sysno) {
    g_bsd_syscalls++;
    struct kw_regs *r = &pr->regs;

    switch (sysno) {
        case 1: { /* exit(status) */
            pr->exit_code = (int)(r->x[0] & 0xff);
            for (int fd = 0; fd < MAX_FDS; fd++) close_fd(pr, fd);
            if (pr->pgd) { pmap_destroy_level(pr->pgd, 3); pr->pgd = 0; }
            pr->state = PROC_ZOMBIE;
            wake_parent_wait(pr->ppid);
            return;
        }
        case 2: { /* fork() -> parent gets (child_pid, 0), child gets (parent_pid, 1) */
            int slot = -1;
            for (int i = 0; i < MAX_PROCS; i++) if (g_procs[i].state == PROC_UNUSED) { slot = i; break; }
            if (slot < 0) { set_bsd_err(r, 35 /* EAGAIN */); return; }

            uint64_t child_pgd = alloc_frame();
            if (!child_pgd) { set_bsd_err(r, 12 /* ENOMEM */); return; }
            pmap_clone_level(pr->pgd, child_pgd, 3, 0);
            kw_flush_tlb_all(g_cpu);

            struct kproc *ch = &g_procs[slot];
            *ch = *pr;
            ch->state = PROC_RUNNABLE;
            ch->pid = g_next_pid++;
            ch->ppid = pr->pid;
            ch->pgd = child_pgd;
            ch->task_port = mach_port_alloc(ch->pid);
            ch->thread_port = mach_port_alloc(ch->pid);
            for (int fd = 0; fd < MAX_FDS; fd++) {
                if (ch->fds[fd].kind == FD_PIPE_R) g_pipes[ch->fds[fd].idx].readers++;
                if (ch->fds[fd].kind == FD_PIPE_W) g_pipes[ch->fds[fd].idx].writers++;
            }
            /* Darwin fork convention: x0=pid, x1=0 in parent; x0=ppid (or 0), x1=1 in child */
            set_bsd_ok(r, (uint64_t)ch->pid, 0);
            set_bsd_ok(&ch->regs, 0, 1);
            return;
        }
        case 3: { /* read(fd, buf, count) */
            int fd = (int)r->x[0];
            uint64_t ubuf = r->x[1];
            size_t count = (size_t)r->x[2];
            if (fd < 0 || fd >= MAX_FDS || pr->fds[fd].kind == FD_NONE) { set_bsd_err(r, 9 /* EBADF */); return; }
            if (count == 0) { set_bsd_ok(r, 0, 0); return; }
            if (count > 4096) count = 4096;
            uint8_t kbuf[4096];

            if (pr->fds[fd].kind == FD_VFS) {
                struct vfs_node *vn = &g_vfs[pr->fds[fd].idx];
                if (vn->type == VFS_DEV) {
                    if (vn->dev_id == 1) { /* /dev/console — JSPI async read! */
                        long got = host_read_async((char *)kbuf, count);
                        if (got < 0) got = 0;
                        if (got > 0 && copyout(pr->pgd, kbuf, ubuf, (size_t)got) < 0) { set_bsd_err(r, 14); return; }
                        set_bsd_ok(r, (uint64_t)got, 0);
                        return;
                    } else if (vn->dev_id == 2) {
                        set_bsd_ok(r, 0, 0);
                        return;
                    } else if (vn->dev_id == 3) {
                        host_random(kbuf, count);
                        if (copyout(pr->pgd, kbuf, ubuf, count) < 0) { set_bsd_err(r, 14); return; }
                        set_bsd_ok(r, count, 0);
                        return;
                    } else if (vn->dev_id == 5) { /* /dev/input0 — non-blocking XnuInput evdev stream */
                        size_t max_ev = count / sizeof(struct linux64_input_event);
                        size_t n = 0;
                        while (n < max_ev && g_input_count > 0) {
                            memcpy(kbuf + n * 8, &g_input_ring[g_input_r], 8);
                            g_input_r = (g_input_r + 1) % INPUT_RING_CAP;
                            g_input_count--;
                            n++;
                        }
                        if (n > 0 && copyout(pr->pgd, kbuf, ubuf, n * 8) < 0) { set_bsd_err(r, 14); return; }
                        set_bsd_ok(r, n * 8, 0);
                        return;
                    }
                }
                if (vn->type == VFS_DIR) { set_bsd_err(r, 21 /* EISDIR */); return; }
                size_t avail = pr->fds[fd].off < vn->size ? vn->size - pr->fds[fd].off : 0;
                if (count > avail) count = avail;
                if (count > 0 && copyout(pr->pgd, vn->data + pr->fds[fd].off, ubuf, count) < 0) {
                    set_bsd_err(r, 14); return;
                }
                pr->fds[fd].off += count;
                set_bsd_ok(r, count, 0);
                return;
            } else if (pr->fds[fd].kind == FD_PIPE_R) {
                struct kpipe *pp = &g_pipes[pr->fds[fd].idx];
                if (pp->count == 0) {
                    if (pp->writers == 0) { set_bsd_ok(r, 0, 0); return; }
                    if (pr->fds[fd].flags & 0x0004 /* O_NONBLOCK */) { set_bsd_err(r, 35 /* EAGAIN */); return; }
                    /* Yield back to writer process */
                    r->pc -= 4;
                    return;
                }
                size_t n = count < pp->count ? count : pp->count;
                for (size_t i = 0; i < n; i++) {
                    kbuf[i] = pp->buf[pp->rpos];
                    pp->rpos = (pp->rpos + 1) & 4095;
                }
                pp->count -= n;
                if (copyout(pr->pgd, kbuf, ubuf, n) < 0) { set_bsd_err(r, 14); return; }
                set_bsd_ok(r, n, 0);
                return;
            }
            set_bsd_err(r, 9);
            return;
        }
        case 4: { /* write(fd, buf, count) */
            int fd = (int)r->x[0];
            uint64_t ubuf = r->x[1];
            size_t count = (size_t)r->x[2];
            if (fd < 0 || fd >= MAX_FDS || pr->fds[fd].kind == FD_NONE) { set_bsd_err(r, 9); return; }
            if (count == 0) { set_bsd_ok(r, 0, 0); return; }
            if (count > 4096) count = 4096;
            uint8_t kbuf[4096];
            if (copyin(pr->pgd, ubuf, kbuf, count) < 0) { set_bsd_err(r, 14); return; }

            if (pr->fds[fd].kind == FD_VFS) {
                struct vfs_node *vn = &g_vfs[pr->fds[fd].idx];
                if (vn->type == VFS_DEV) {
                    if (vn->dev_id == 1) host_write((const char *)kbuf, count);
                    set_bsd_ok(r, count, 0);
                    return;
                }
                size_t end_pos = pr->fds[fd].off + count;
                if (end_pos > vn->cap) {
                    size_t ncap = end_pos < 8192 ? 8192 : end_pos * 2;
                    uint8_t *nd = vfs_alloc(ncap);
                    if (!nd) { set_bsd_err(r, 28 /* ENOSPC */); return; }
                    if (vn->size > 0 && vn->data) memcpy(nd, vn->data, vn->size);
                    vn->data = nd;
                    vn->cap = ncap;
                }
                memcpy(vn->data + pr->fds[fd].off, kbuf, count);
                pr->fds[fd].off = end_pos;
                if (end_pos > vn->size) vn->size = end_pos;
                set_bsd_ok(r, count, 0);
                return;
            } else if (pr->fds[fd].kind == FD_PIPE_W) {
                struct kpipe *pp = &g_pipes[pr->fds[fd].idx];
                if (pp->readers == 0) { set_bsd_err(r, 32 /* EPIPE */); return; }
                size_t space = 4096 - pp->count;
                size_t n = count < space ? count : space;
                for (size_t i = 0; i < n; i++) {
                    pp->buf[pp->wpos] = kbuf[i];
                    pp->wpos = (pp->wpos + 1) & 4095;
                }
                pp->count += n;
                set_bsd_ok(r, n, 0);
                return;
            }
            set_bsd_err(r, 9);
            return;
        }
        case 5: { /* open(path, flags, mode) */
            char raw_path[128], full[128];
            if (copyinstr(pr->pgd, r->x[0], raw_path, sizeof(raw_path)) < 0) { set_bsd_err(r, 14); return; }
            norm_path(pr->cwd, raw_path, full);
            int flags = (int)r->x[1];
            uint32_t mode = (uint32_t)r->x[2];
            struct vfs_node *vn = vfs_find(full);
            if (!vn) {
                if (flags & 0x0200 /* O_CREAT */) {
                    vn = vfs_create(full, VFS_FILE, 0100000 | (mode ? (mode & 0777) : 0644), 4096);
                    if (!vn) { set_bsd_err(r, 28); return; }
                } else {
                    set_bsd_err(r, 2 /* ENOENT */);
                    return;
                }
            }
            if ((flags & 0x0400 /* O_TRUNC */) && vn->type == VFS_FILE) vn->size = 0;
            int fd = alloc_fd(pr);
            if (fd < 0) { set_bsd_err(r, 24 /* EMFILE */); return; }
            pr->fds[fd].kind = FD_VFS;
            pr->fds[fd].idx = (int)(vn - g_vfs);
            pr->fds[fd].off = (flags & 0x0008 /* O_APPEND */) ? vn->size : 0;
            pr->fds[fd].flags = flags;
            set_bsd_ok(r, (uint64_t)fd, 0);
            return;
        }
        case 6: { /* close(fd) */
            int fd = (int)r->x[0];
            if (fd < 0 || fd >= MAX_FDS || pr->fds[fd].kind == FD_NONE) { set_bsd_err(r, 9); return; }
            close_fd(pr, fd);
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 7: { /* wait4(pid, status_uaddr, options, rusage) */
            int target = (int)(int64_t)r->x[0];
            uint64_t st_uaddr = r->x[1];
            int options = (int)r->x[2];
            int has_child = 0;
            for (int i = 0; i < MAX_PROCS; i++) {
                if (g_procs[i].state != PROC_UNUSED && g_procs[i].ppid == pr->pid &&
                    (target <= 0 || g_procs[i].pid == target)) {
                    has_child = 1;
                    if (g_procs[i].state == PROC_ZOMBIE) {
                        uint32_t st = (uint32_t)((g_procs[i].exit_code & 0xff) << 8);
                        if (st_uaddr) copyout(pr->pgd, &st, st_uaddr, 4);
                        int cpid = g_procs[i].pid;
                        g_procs[i].state = PROC_UNUSED;
                        set_bsd_ok(r, (uint64_t)cpid, 0);
                        return;
                    }
                }
            }
            if (!has_child) { set_bsd_err(r, 10 /* ECHILD */); return; }
            if (options & 1 /* WNOHANG */) { set_bsd_ok(r, 0, 0); return; }
            pr->wait_target = target;
            pr->wait_status_uaddr = st_uaddr;
            pr->state = PROC_WAITING;
            return;
        }
        case 10: { /* unlink(path) */
            char raw[128], full[128];
            if (copyinstr(pr->pgd, r->x[0], raw, sizeof(raw)) < 0) { set_bsd_err(r, 14); return; }
            norm_path(pr->cwd, raw, full);
            struct vfs_node *vn = vfs_find(full);
            if (!vn || vn->type == VFS_DIR) { set_bsd_err(r, 2); return; }
            vn->used = 0;
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 12: { /* chdir(path) */
            char raw[128], full[128];
            if (copyinstr(pr->pgd, r->x[0], raw, sizeof(raw)) < 0) { set_bsd_err(r, 14); return; }
            norm_path(pr->cwd, raw, full);
            struct vfs_node *vn = vfs_find(full);
            if (!vn || vn->type != VFS_DIR) { set_bsd_err(r, 2); return; }
            k_strcpy(pr->cwd, full);
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 20: /* getpid */
            set_bsd_ok(r, (uint64_t)pr->pid, 0);
            return;
        case 24: /* getuid */
        case 25: /* geteuid */
        case 43: /* getegid */
        case 47: /* getgid */
            set_bsd_ok(r, 0, 0);
            return;
        case 33: { /* access(path, mode) */
            char raw[128], full[128];
            if (copyinstr(pr->pgd, r->x[0], raw, sizeof(raw)) < 0) { set_bsd_err(r, 14); return; }
            norm_path(pr->cwd, raw, full);
            if (!vfs_find(full)) { set_bsd_err(r, 2); return; }
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 39: /* getppid */
            set_bsd_ok(r, (uint64_t)pr->ppid, 0);
            return;
        case 41: { /* dup(fd) */
            int oldfd = (int)r->x[0];
            if (oldfd < 0 || oldfd >= MAX_FDS || pr->fds[oldfd].kind == FD_NONE) { set_bsd_err(r, 9); return; }
            int nfd = alloc_fd(pr);
            if (nfd < 0) { set_bsd_err(r, 24); return; }
            pr->fds[nfd] = pr->fds[oldfd];
            if (pr->fds[nfd].kind == FD_PIPE_R) g_pipes[pr->fds[nfd].idx].readers++;
            if (pr->fds[nfd].kind == FD_PIPE_W) g_pipes[pr->fds[nfd].idx].writers++;
            set_bsd_ok(r, (uint64_t)nfd, 0);
            return;
        }
        case 42: { /* pipe() -> Darwin returns rfd in x0, wfd in x1! */
            int pidx = -1;
            for (int i = 0; i < MAX_PIPES; i++) if (!g_pipes[i].used) { pidx = i; break; }
            if (pidx < 0) { set_bsd_err(r, 23); return; }
            int rfd = alloc_fd(pr);
            if (rfd < 0) { set_bsd_err(r, 24); return; }
            pr->fds[rfd].kind = FD_PIPE_R; pr->fds[rfd].idx = pidx;
            int wfd = alloc_fd(pr);
            if (wfd < 0) { pr->fds[rfd].kind = FD_NONE; set_bsd_err(r, 24); return; }
            pr->fds[wfd].kind = FD_PIPE_W; pr->fds[wfd].idx = pidx;
            memset(&g_pipes[pidx], 0, sizeof(g_pipes[pidx]));
            g_pipes[pidx].used = 1;
            g_pipes[pidx].readers = 1;
            g_pipes[pidx].writers = 1;
            set_bsd_ok(r, (uint64_t)rfd, (uint64_t)wfd);
            return;
        }
        case 54: { /* ioctl (framebuffer geometry / present / tty) */
            uint64_t cmd = r->x[1];
            uint64_t arg = r->x[2];
            if (cmd == 0x4600 && arg) { /* UNXNU_FBIO_GETINFO */
                uint32_t info[4] = { FB_WIDTH, FB_HEIGHT, FB_STRIDE, 32 };
                if (copyout(pr->pgd, info, arg, sizeof(info)) < 0) { set_bsd_err(r, 14); return; }
            } else if (cmd == 0x4601) { /* UNXNU_FBIO_PRESENT */
                g_fb_seq++;
            }
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 59: { /* execve(path, argv, envp) */
            char raw[128], full[128];
            if (copyinstr(pr->pgd, r->x[0], raw, sizeof(raw)) < 0) { set_bsd_err(r, 14); return; }
            norm_path(pr->cwd, raw, full);

            char argv_buf[16][128];
            int argc = 0;
            if (r->x[1]) {
                for (; argc < 15; argc++) {
                    uint64_t ap = 0;
                    if (copyin(pr->pgd, r->x[1] + (uint64_t)argc * 8, &ap, 8) < 0 || !ap) break;
                    if (copyinstr(pr->pgd, ap, argv_buf[argc], 128) < 0) break;
                }
            }
            if (argc == 0) { k_strcpy(argv_buf[0], full); argc = 1; }

            char env_buf[8][128];
            int envc = 0;
            if (r->x[2]) {
                for (; envc < 7; envc++) {
                    uint64_t ep = 0;
                    if (copyin(pr->pgd, r->x[2] + (uint64_t)envc * 8, &ep, 8) < 0 || !ep) break;
                    if (copyinstr(pr->pgd, ep, env_buf[envc], 128) < 0) break;
                }
            }
            int err = proc_setup_exec(pr, full, argc, argv_buf, envc, env_buf);
            if (err < 0) { set_bsd_err(r, -err); return; }
            kw_set_pgd(g_cpu, pr->pgd);
            kw_set_tpidrro(g_cpu, pr->tpidrro);
            return;
        }
        case 73: /* munmap */
        case 74: /* mprotect */
            set_bsd_ok(r, 0, 0);
            return;
        case 90: { /* dup2(oldfd, newfd) */
            int oldfd = (int)r->x[0], newfd = (int)r->x[1];
            if (oldfd < 0 || oldfd >= MAX_FDS || newfd < 0 || newfd >= MAX_FDS || pr->fds[oldfd].kind == FD_NONE) {
                set_bsd_err(r, 9); return;
            }
            if (oldfd != newfd) {
                close_fd(pr, newfd);
                pr->fds[newfd] = pr->fds[oldfd];
                if (pr->fds[newfd].kind == FD_PIPE_R) g_pipes[pr->fds[newfd].idx].readers++;
                if (pr->fds[newfd].kind == FD_PIPE_W) g_pipes[pr->fds[newfd].idx].writers++;
            }
            set_bsd_ok(r, (uint64_t)newfd, 0);
            return;
        }
        case 92: { /* fcntl(fd, cmd, arg) */
            int fd = (int)r->x[0];
            int cmd = (int)r->x[1];
            int arg = (int)r->x[2];
            if (fd < 0 || fd >= MAX_FDS || pr->fds[fd].kind == FD_NONE) { set_bsd_err(r, 9); return; }
            if (cmd == 3 /* F_GETFL */) { set_bsd_ok(r, (uint64_t)pr->fds[fd].flags, 0); return; }
            if (cmd == 4 /* F_SETFL */) { pr->fds[fd].flags = arg; set_bsd_ok(r, 0, 0); return; }
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 116: { /* gettimeofday(tv, tz) */
            uint64_t ns = host_time_ns();
            int64_t tv[2] = { (int64_t)(ns / 1000000000ULL), (int32_t)((ns % 1000000000ULL) / 1000ULL) };
            if (r->x[0] && copyout(pr->pgd, tv, r->x[0], 16) < 0) { set_bsd_err(r, 14); return; }
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 136: { /* mkdir(path, mode) */
            char raw[128], full[128];
            if (copyinstr(pr->pgd, r->x[0], raw, sizeof(raw)) < 0) { set_bsd_err(r, 14); return; }
            norm_path(pr->cwd, raw, full);
            if (vfs_find(full)) { set_bsd_err(r, 17 /* EEXIST */); return; }
            if (!vfs_create(full, VFS_DIR, 040755, 0)) { set_bsd_err(r, 28); return; }
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 197: { /* mmap(addr, len, prot, flags, fd, pos) */
            uint64_t req_addr = r->x[0];
            uint64_t len = (r->x[1] + PAGE_MASK) & ~PAGE_MASK;
            uint32_t prot = (uint32_t)r->x[2];
            uint32_t flags = (uint32_t)r->x[3];
            int fd = (int)(int64_t)r->x[4];
            uint64_t foff = r->x[5];
            if (len == 0) { set_bsd_err(r, 22); return; }
            uint64_t base = (flags & 0x0010 /* MAP_FIXED */) && req_addr ? (req_addr & ~PAGE_MASK) : pr->mmap_next_va;
            if (base == pr->mmap_next_va) pr->mmap_next_va += len + PAGE_SIZE;

            uint64_t pflags = PTE_U | PTE_R;
            if (prot & 2) pflags |= PTE_W;
            if (prot & 4) pflags |= PTE_X;
            if (flags & 0x0001 /* MAP_SHARED */) pflags |= PTE_SHARED;

            /* Direct zero-copy mapping for /dev/fb0 (XnuDisplay GOP framebuffer) */
            if (!(flags & 0x1000 /* MAP_ANON */) && fd >= 0 && fd < MAX_FDS && pr->fds[fd].kind == FD_VFS &&
                g_vfs[pr->fds[fd].idx].type == VFS_DEV && g_vfs[pr->fds[fd].idx].dev_id == 4) {
                for (uint64_t o = 0; o < len; o += PAGE_SIZE) {
                    uint64_t frame_off = foff + o;
                    if (frame_off >= (uint64_t)FB_FRAMES * PAGE_SIZE) break;
                    uint64_t pa = g_fb_pa + frame_off;
                    retain_frame(pa);
                    pmap_enter(pr->pgd, base + o, pa, pflags | PTE_SHARED);
                }
                kw_flush_tlb_all(g_cpu);
                set_bsd_ok(r, base, 0);
                return;
            }

            for (uint64_t o = 0; o < len; o += PAGE_SIZE) {
                uint64_t pa = alloc_frame();
                if (!pa) { set_bsd_err(r, 12); return; }
                if (!(flags & 0x1000 /* MAP_ANON */) && fd >= 0 && fd < MAX_FDS && pr->fds[fd].kind == FD_VFS) {
                    struct vfs_node *vn = &g_vfs[pr->fds[fd].idx];
                    if (vn->data && foff + o < vn->size) {
                        size_t avail = vn->size - (size_t)(foff + o);
                        if (avail > PAGE_SIZE) avail = PAGE_SIZE;
                        memcpy(pa_ptr(pa), vn->data + foff + o, avail);
                    }
                }
                pmap_enter(pr->pgd, base + o, pa, pflags);
            }
            kw_flush_tlb_all(g_cpu);
            set_bsd_ok(r, base, 0);
            return;
        }
        case 199: { /* lseek(fd, offset, whence) */
            int fd = (int)r->x[0];
            int64_t off = (int64_t)r->x[1];
            int whence = (int)r->x[2];
            if (fd < 0 || fd >= MAX_FDS || pr->fds[fd].kind != FD_VFS) { set_bsd_err(r, 29 /* ESPIPE */); return; }
            struct vfs_node *vn = &g_vfs[pr->fds[fd].idx];
            int64_t base = whence == 0 ? 0 : (whence == 1 ? (int64_t)pr->fds[fd].off : (int64_t)vn->size);
            if (base + off < 0) { set_bsd_err(r, 22); return; }
            pr->fds[fd].off = (size_t)(base + off);
            set_bsd_ok(r, pr->fds[fd].off, 0);
            return;
        }
        case 240: { /* vsync_wait(ms): presents frame & yields via JSPI if idle */
            uint32_t ms = (uint32_t)r->x[0];
            g_fb_seq++;
            /* If another Darwin process (e.g. a child spawned by GUI Terminal) is runnable,
             * let the round-robin loop run it immediately instead of sleeping! */
            int other_runnable = 0;
            for (int i = 0; i < MAX_PROCS; i++) {
                if (&g_procs[i] != pr && g_procs[i].state == PROC_RUNNABLE) { other_runnable = 1; break; }
            }
            if (!other_runnable && g_input_count == 0 && ms > 0) {
                host_sleep_async(ms > 50 ? 50 : ms);
            }
            set_bsd_ok(r, g_input_count, 0);
            return;
        }
        case 274: { /* sysctlbyname(name, namelen, oldp, oldlenp, newp, newlen) */
            char name[128];
            if (copyinstr(pr->pgd, r->x[0], name, sizeof(name)) < 0) { set_bsd_err(r, 14); return; }
            /* Note: Darwin kernel trap 274 (__sysctlbyname) passes:
             * x0=name, x1=namelen, x2=oldp, x3=oldlenp, x4=newp, x5=newlen */
            int err = handle_sysctl_name(pr, name, r->x[2], r->x[3]);
            if (err < 0) set_bsd_err(r, -err);
            else set_bsd_ok(r, 0, 0);
            return;
        }
        case 304: { /* getcwd(buf, size) — custom helper / __pthread_chdir slot */
            size_t sz = (size_t)r->x[1];
            size_t l = k_strlen(pr->cwd) + 1;
            if (l > sz) { set_bsd_err(r, 34 /* ERANGE */); return; }
            if (copyout(pr->pgd, pr->cwd, r->x[0], l) < 0) { set_bsd_err(r, 14); return; }
            set_bsd_ok(r, r->x[0], 0);
            return;
        }
        case 327: /* issetugid */
            set_bsd_ok(r, 0, 0);
            return;
        case 336: { /* proc_info — custom fast ps snapshot when callnum == 0x554e58 ('UNX') */
            if (r->x[0] == 0x554e58ULL) {
                char out[1024];
                size_t pos = 0;
                const char *hdr = "  PID  PPID STATE     PAGES  COMMAND\n";
                memcpy(out + pos, hdr, k_strlen(hdr)); pos += k_strlen(hdr);
                for (int i = 0; i < MAX_PROCS; i++) {
                    if (g_procs[i].state == PROC_UNUSED) continue;
                    /* Format line */
                    char line[128];
                    int lp = 0;
                    int vals[2] = { g_procs[i].pid, g_procs[i].ppid };
                    for (int vi = 0; vi < 2; vi++) {
                        int v = vals[vi];
                        char nb[12]; int ni = 0;
                        if (v == 0) nb[ni++] = '0';
                        while (v > 0) { nb[ni++] = (char)('0' + (v % 10)); v /= 10; }
                        for (int pad = 0; pad < 5 - ni; pad++) line[lp++] = ' ';
                        while (ni--) line[lp++] = nb[ni];
                        line[lp++] = ' ';
                    }
                    const char *st = g_procs[i].state == PROC_RUNNABLE ? "RUN      " :
                                     g_procs[i].state == PROC_WAITING  ? "SLEEP    " : "ZOMBIE   ";
                    memcpy(line + lp, st, 9); lp += 9;
                    /* Pages count */
                    uint32_t pgc = g_frames_used;
                    char pb[12]; int pi = 0;
                    while (pgc > 0) { pb[pi++] = (char)('0' + (pgc % 10)); pgc /= 10; }
                    for (int pad = 0; pad < 6 - pi; pad++) line[lp++] = ' ';
                    while (pi--) line[lp++] = pb[pi];
                    line[lp++] = ' '; line[lp++] = ' ';
                    size_t cl = k_strlen(g_procs[i].comm);
                    memcpy(line + lp, g_procs[i].comm, cl); lp += (int)cl;
                    line[lp++] = '\n';
                    if (pos + (size_t)lp < sizeof(out) - 1) {
                        memcpy(out + pos, line, (size_t)lp);
                        pos += (size_t)lp;
                    }
                }
                out[pos] = '\0';
                size_t max = (size_t)r->x[2];
                if (pos + 1 < max) max = pos + 1;
                if (copyout(pr->pgd, out, r->x[1], max) < 0) { set_bsd_err(r, 14); return; }
                set_bsd_ok(r, pos, 0);
                return;
            }
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 338: /* stat64(path, ub) */
        case 340: { /* lstat64(path, ub) */
            char raw[128], full[128];
            if (copyinstr(pr->pgd, r->x[0], raw, sizeof(raw)) < 0) { set_bsd_err(r, 14); return; }
            norm_path(pr->cwd, raw, full);
            struct vfs_node *vn = vfs_find(full);
            if (!vn) { set_bsd_err(r, 2); return; }
            struct darwin_stat64 st;
            fill_stat64(vn, (int)(vn - g_vfs), &st);
            if (copyout(pr->pgd, &st, r->x[1], sizeof(st)) < 0) { set_bsd_err(r, 14); return; }
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 339: { /* fstat64(fd, ub) */
            int fd = (int)r->x[0];
            if (fd < 0 || fd >= MAX_FDS || pr->fds[fd].kind != FD_VFS) { set_bsd_err(r, 9); return; }
            struct vfs_node *vn = &g_vfs[pr->fds[fd].idx];
            struct darwin_stat64 st;
            fill_stat64(vn, pr->fds[fd].idx, &st);
            if (copyout(pr->pgd, &st, r->x[1], sizeof(st)) < 0) { set_bsd_err(r, 14); return; }
            set_bsd_ok(r, 0, 0);
            return;
        }
        case 344: { /* getdirentries64(fd, buf, bufsize, position_ptr) */
            int fd = (int)r->x[0];
            uint64_t ubuf = r->x[1];
            size_t bsize = (size_t)r->x[2];
            uint64_t pos_ptr = r->x[3];
            if (fd < 0 || fd >= MAX_FDS || pr->fds[fd].kind != FD_VFS) { set_bsd_err(r, 9); return; }
            struct vfs_node *dir = &g_vfs[pr->fds[fd].idx];
            if (dir->type != VFS_DIR) { set_bsd_err(r, 20 /* ENOTDIR */); return; }

            size_t dir_len = k_strlen(dir->path);
            size_t written = 0;
            int idx = (int)pr->fds[fd].off;
            for (; idx < MAX_VFS_NODES; idx++) {
                if (!g_vfs[idx].used) continue;
                const char *p = g_vfs[idx].path;
                if (k_strcmp(p, dir->path) == 0) continue;
                const char *sub = NULL;
                if (dir_len == 1 && dir->path[0] == '/') {
                    if (p[0] == '/') sub = p + 1;
                } else if (k_strncmp(p, dir->path, dir_len) == 0 && p[dir_len] == '/') {
                    sub = p + dir_len + 1;
                }
                if (!sub || !*sub) continue;
                /* Immediate child only (no '/' in sub) */
                int nested = 0;
                for (const char *q = sub; *q; q++) if (*q == '/') { nested = 1; break; }
                if (nested) continue;

                struct darwin_dirent64 de;
                memset(&de, 0, sizeof(de));
                size_t nl = k_strlen(sub);
                uint16_t reclen = (uint16_t)((21 + nl + 1 + 7) & ~7ULL);
                if (written + reclen > bsize) break;
                de.d_ino = (uint64_t)(idx + 100);
                de.d_seekoff = (uint64_t)(idx + 1);
                de.d_reclen = reclen;
                de.d_namlen = (uint16_t)nl;
                de.d_type = g_vfs[idx].type == VFS_DIR ? 4 /* DT_DIR */ :
                            g_vfs[idx].type == VFS_DEV ? 2 /* DT_CHR */ : 8 /* DT_REG */;
                memcpy(de.d_name, sub, nl + 1);
                if (copyout(pr->pgd, &de, ubuf + written, reclen) < 0) { set_bsd_err(r, 14); return; }
                written += reclen;
            }
            pr->fds[fd].off = (size_t)idx;
            if (pos_ptr) {
                uint64_t pval = (uint64_t)idx;
                copyout(pr->pgd, &pval, pos_ptr, 8);
            }
            set_bsd_ok(r, written, 0);
            return;
        }
        case 372: /* thread_selfid */
            set_bsd_ok(r, (uint64_t)(pr->pid * 100 + 1), 0);
            return;
        case 500: { /* getentropy(buf, buflen) */
            size_t len = (size_t)r->x[1];
            if (len > 256) { set_bsd_err(r, 5 /* EIO */); return; }
            uint8_t rbuf[256];
            host_random(rbuf, len);
            if (copyout(pr->pgd, rbuf, r->x[0], len) < 0) { set_bsd_err(r, 14); return; }
            set_bsd_ok(r, 0, 0);
            return;
        }
        default:
            set_bsd_err(r, 78 /* ENOSYS */);
            return;
    }
}

/* ---- Initialize Base Darwin VFS Hierarchy --------------------------------- */
static void vfs_seed_base(void) {
    const char *dirs[] = { "/", "/bin", "/sbin", "/usr", "/usr/sbin", "/etc", "/dev", "/tmp", "/boot", "/System" };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        vfs_create(dirs[i], VFS_DIR, 040755, 0);
    }
    struct vfs_node *con = vfs_create("/dev/console", VFS_DEV, 020666, 0); con->dev_id = 1;
    struct vfs_node *nul = vfs_create("/dev/null",    VFS_DEV, 020666, 0); nul->dev_id = 2;
    struct vfs_node *rnd = vfs_create("/dev/urandom", VFS_DEV, 020666, 0); rnd->dev_id = 3;
    struct vfs_node *fb0 = vfs_create("/dev/fb0",     VFS_DEV, 020666, 0); fb0->dev_id = 4; fb0->size = FB_BYTES;
    struct vfs_node *inp = vfs_create("/dev/input0",  VFS_DEV, 020666, 0); inp->dev_id = 5;

    const char *plist =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>\n"
        "  <key>ProductName</key><string>Darwin / macOS (UnXNU-Wasm64)</string>\n"
        "  <key>ProductVersion</key><string>27.2.1</string>\n"
        "  <key>ProductBuildVersion</key><string>26B131-wasm64</string>\n"
        "</dict></plist>\n";
    struct vfs_node *pn = vfs_create("/System/SystemVersion.plist", VFS_FILE, 0100644, 512);
    memcpy(pn->data, plist, k_strlen(plist));
    pn->size = k_strlen(plist);

    const char *motd =
        "Welcome to UnXNU (Darwin 27.2.0 arm64e on WebAssembly memory64 + JSPI)!\n"
        "  * CPU Engine : unkernel kwemu (Zig wasm64) + Apple arm64e FEAT_PAuth & TTBR1\n"
        "  * Boot Loader: AFK-surf/xnulinux ADT + LINUX64_ABI v5 + Chained PAC Fixups\n"
        "  * Try commands: uname -a | sysctl -a | ls -la /bin | pactest | ps | cat /System/SystemVersion.plist\n";
    struct vfs_node *mn = vfs_create("/etc/motd", VFS_FILE, 0100644, 512);
    memcpy(mn->data, motd, k_strlen(motd));
    mn->size = k_strlen(motd);
}

/* ---- Exported Kernel Entry & Telemetry ------------------------------------ */
__attribute__((export_name("unxnu_init")))
int unxnu_init(int profile_id) {
    memset(g_frame_ref, 0, sizeof(g_frame_ref));
    g_frame_ref[0] = 1;
    /* Reserve contiguous frames [1 .. 1 + FB_FRAMES) permanently for GOP /dev/fb0 */
    g_fb_pa = PAGE_SIZE;
    for (uint32_t i = 1; i <= FB_FRAMES; i++) {
        g_frame_ref[i] = 2;
        memset(&g_phys_ram[(uint64_t)i * PAGE_SIZE], 0, PAGE_SIZE);
    }
    g_frames_used = 1 + FB_FRAMES;
    g_fb_seq = 0;
    g_input_r = g_input_w = g_input_count = 0;
    g_cow_faults = 0;
    g_bsd_syscalls = 0;
    g_mach_traps = 0;
    g_linux64_upcalls = 0;
    memset(g_vfs, 0, sizeof(g_vfs));
    g_vfs_arena_used = 0;
    memset(g_procs, 0, sizeof(g_procs));
    memset(g_pipes, 0, sizeof(g_pipes));
    memset(g_ports, 0, sizeof(g_ports));
    g_next_pid = 1;

    g_boot_gui = (profile_id & 0x100) ? 1 : 0;
    if ((profile_id & 0xff) == 1) k_strcpy(g_hw_model, "VirtualMac2,1");
    else k_strcpy(g_hw_model, "iPhoneDuo1,1");

    kw_cpu_init(g_cpu);
    g_cpu->phys_base = (uint64_t)(uintptr_t)&g_phys_ram[0];
    kw_set_isa(g_cpu, kw_isa_supported());

    init_commpage();
    vfs_seed_base();
    return 0;
}

__attribute__((export_name("unxnu_boot_and_run")))
int unxnu_boot_and_run(void) {
    /* Stage 1: Boot high-VA arm64e hosted XNU kernel image via xnulinux ABI */
    int kerr = run_hosted_xnu_kernel_stage();
    if (kerr < 0) return kerr;

    /* Stage 2: Spawn PID 1 (/bin/gui in GUI boot mode, else /sbin/init) in EL0 Darwin userland */
    const char *init_path = (g_boot_gui && vfs_find("/bin/gui")) ? "/bin/gui" :
                            (vfs_find("/sbin/init") ? "/sbin/init" : "/bin/dsh");
    struct kproc *p1 = &g_procs[0];
    memset(p1, 0, sizeof(*p1));
    p1->state = PROC_RUNNABLE;
    p1->pid = g_next_pid++;
    p1->ppid = 0;
    k_strcpy(p1->cwd, "/");
    p1->task_port = mach_port_alloc(p1->pid);
    p1->thread_port = mach_port_alloc(p1->pid);

    /* Open fds 0, 1, 2 -> /dev/console */
    struct vfs_node *con = vfs_find("/dev/console");
    int con_idx = (int)(con - g_vfs);
    for (int fd = 0; fd < 3; fd++) {
        p1->fds[fd].kind = FD_VFS;
        p1->fds[fd].idx = con_idx;
    }

    char argv_buf[16][128];
    char env_buf[8][128];
    k_strcpy(argv_buf[0], init_path);
    k_strcpy(env_buf[0], "PATH=/bin:/sbin:/usr/sbin");
    k_strcpy(env_buf[1], "HOME=/tmp");
    k_strcpy(env_buf[2], "TERM=xterm-256color");
    k_strcpy(env_buf[3], "HOST_ARCH=wasm64");

    int err = proc_setup_exec(p1, init_path, 1, argv_buf, 4, env_buf);
    if (err < 0) {
        kprint("[unxnu] Failed to exec PID 1!\r\n");
        return err;
    }

    kw_set_pac_keys(g_cpu, g_user_pac_keys, 0x1fULL);

    /* Cooperative round-robin scheduler over runnable Darwin processes */
    while (1) {
        int any_alive = 0;
        int ran_one = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            struct kproc *pr = &g_procs[i];
            if (pr->state == PROC_UNUSED || pr->state == PROC_ZOMBIE) continue;
            any_alive = 1;
            if (pr->state != PROC_RUNNABLE) continue;
            ran_one = 1;
            g_cur_proc = i;

            kw_set_pgd(g_cpu, pr->pgd);
            kw_set_tpidrro(g_cpu, pr->tpidrro);
            g_cpu->budget = 100000;

            uint32_t ev = kw_run(g_cpu, &pr->regs);
            if (ev == KW_EV_BUDGET || ev == KW_EV_INTERRUPT) {
                continue;
            } else if (ev == KW_EV_SYSCALL) {
                uint32_t imm = kw_last_svc_imm(g_cpu);
                if (imm == 0x80) {
                    int64_t num = (int64_t)pr->regs.x[16];
                    if (num < 0) handle_mach_trap(pr, num);
                    else handle_bsd_syscall(pr, (uint64_t)num);
                } else {
                    set_bsd_err(&pr->regs, 78);
                }
            } else if (ev == KW_EV_FAULT) {
                /* Check if Copy-on-Write page fault */
                if (g_cpu->ev.access == KW_ACCESS_WRITE && vm_handle_cow(pr->pgd, g_cpu->ev.addr) == 0) {
                    continue;
                }
                /* Non-recoverable segmentation / PAC authentication fault! */
                kprint("\x1b[31m[SIGSEGV / EXC_BAD_ACCESS (PAC/MMU Fault)] pid=");
                kprint_u64_dec((uint64_t)pr->pid);
                kprint(" ("); kprint(pr->comm); kprint(") pc=");
                kprint_hex(pr->regs.pc);
                kprint(" fault_addr=");
                kprint_hex(g_cpu->ev.addr);
                kprint("\x1b[0m\r\n");
                pr->regs.x[0] = 139; /* 128 + SIGSEGV(11) */
                handle_bsd_syscall(pr, 1 /* exit */);
            } else {
                kprint("\x1b[31m[EXC_BAD_INSTRUCTION] pid=");
                kprint_u64_dec((uint64_t)pr->pid);
                kprint(" pc=");
                kprint_hex(pr->regs.pc);
                kprint(" insn=");
                kprint_hex(g_cpu->ev.insn);
                kprint("\x1b[0m\r\n");
                pr->regs.x[0] = 132; /* 128 + SIGILL(4) */
                handle_bsd_syscall(pr, 1 /* exit */);
            }
        }
        if (!any_alive || (g_procs[0].state == PROC_ZOMBIE || g_procs[0].state == PROC_UNUSED))
            break;
        if (!ran_one) break;
    }
    return g_procs[0].exit_code;
}

/* Telemetry snapshot buffer: 10 x uint64_t */
static uint64_t g_stats_buf[10];

__attribute__((export_name("unxnu_get_stats")))
uint64_t *unxnu_get_stats(void) {
    uint64_t pac[3] = {0, 0, 0};
    kw_get_pac_stats(g_cpu, pac);
    uint64_t nprocs = 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state == PROC_RUNNABLE || g_procs[i].state == PROC_WAITING) nprocs++;
    }
    g_stats_buf[0] = g_cpu->icount;         /* retired arm64e instructions */
    g_stats_buf[1] = pac[0];                /* PAC pointer signs */
    g_stats_buf[2] = pac[1];                /* PAC pointer authentications */
    g_stats_buf[3] = pac[2];                /* PAC tamper failures caught */
    g_stats_buf[4] = g_cow_faults;          /* Sv48 CoW page copies */
    g_stats_buf[5] = g_frames_used;         /* 4KB physical frames allocated */
    g_stats_buf[6] = g_bsd_syscalls;        /* BSD syscalls */
    g_stats_buf[7] = g_mach_traps;          /* Mach traps */
    g_stats_buf[8] = g_linux64_upcalls;     /* XNU kernel LINUX64 upcalls */
    g_stats_buf[9] = nprocs;                /* active Darwin processes */
    return g_stats_buf;
}
