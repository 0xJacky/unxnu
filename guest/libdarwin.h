// SPDX-License-Identifier: MIT
/*
 * libdarwin.h — Minimal Freestanding Apple Darwin arm64e Userland Runtime
 * Uses genuine macOS arm64 SVC #0x80 ABI (x16 > 0 BSD syscalls, x16 < 0 Mach traps,
 * PSTATE.C carry bit on error) and reads Apple's _COMM_PAGE at 0x0000000fffffc000.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

static int g_errno = 0;

struct sys_pair { uint64_t r0, r1; int err; };

static inline struct sys_pair darwin_syscall6(int64_t num, uint64_t a0, uint64_t a1,
                                              uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    register int64_t x16 __asm__("x16") = num;
    uint64_t cflag = 0;
    __asm__ volatile(
        "svc #0x80\n\t"
        "cset %0, cs"
        : "=r"(cflag), "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16)
        : "memory", "cc"
    );
    struct sys_pair p = { x0, x1, (int)cflag };
    if (cflag && num > 0) g_errno = (int)x0;
    return p;
}

static inline int64_t bsd_call(int64_t num, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    struct sys_pair p = darwin_syscall6(num, a0, a1, a2, a3, a4, a5);
    return p.err ? -1 : (int64_t)p.r0;
}

__attribute__((noreturn))
static inline void sys_exit(int code) {
    darwin_syscall6(1, (uint64_t)code, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static inline int sys_fork(void) {
    struct sys_pair p = darwin_syscall6(2, 0, 0, 0, 0, 0, 0);
    if (p.err) return -1;
    return p.r1 ? 0 : (int)p.r0; /* Darwin fork: r1 == 1 in child! */
}

static inline int64_t sys_read(int fd, void *buf, size_t n) {
    return bsd_call(3, (uint64_t)fd, (uint64_t)buf, n, 0, 0, 0);
}
static inline int64_t sys_write(int fd, const void *buf, size_t n) {
    return bsd_call(4, (uint64_t)fd, (uint64_t)buf, n, 0, 0, 0);
}
static inline int sys_open(const char *path, int flags, int mode) {
    return (int)bsd_call(5, (uint64_t)path, (uint64_t)flags, (uint64_t)mode, 0, 0, 0);
}
static inline int sys_close(int fd) {
    return (int)bsd_call(6, (uint64_t)fd, 0, 0, 0, 0, 0);
}
static inline int sys_wait4(int pid, int *status, int options) {
    return (int)bsd_call(7, (uint64_t)(int64_t)pid, (uint64_t)status, (uint64_t)options, 0, 0, 0);
}
static inline int sys_unlink(const char *path) {
    return (int)bsd_call(10, (uint64_t)path, 0, 0, 0, 0, 0);
}
static inline int sys_chdir(const char *path) {
    return (int)bsd_call(12, (uint64_t)path, 0, 0, 0, 0, 0);
}
static inline int sys_getpid(void) {
    return (int)bsd_call(20, 0, 0, 0, 0, 0, 0);
}
static inline int sys_getppid(void) {
    return (int)bsd_call(39, 0, 0, 0, 0, 0, 0);
}
static inline int sys_pipe(int fds[2]) {
    struct sys_pair p = darwin_syscall6(42, 0, 0, 0, 0, 0, 0);
    if (p.err) return -1;
    fds[0] = (int)p.r0;
    fds[1] = (int)p.r1;
    return 0;
}
static inline int sys_execve(const char *path, char *const argv[], char *const envp[]) {
    return (int)bsd_call(59, (uint64_t)path, (uint64_t)argv, (uint64_t)envp, 0, 0, 0);
}
static inline int sys_dup2(int oldfd, int newfd) {
    return (int)bsd_call(90, (uint64_t)oldfd, (uint64_t)newfd, 0, 0, 0, 0);
}
static inline int sys_fcntl(int fd, int cmd, int arg) {
    return (int)bsd_call(92, (uint64_t)fd, (uint64_t)cmd, (uint64_t)arg, 0, 0, 0);
}
static inline int sys_ioctl(int fd, uint64_t cmd, void *arg) {
    return (int)bsd_call(54, (uint64_t)fd, cmd, (uint64_t)arg, 0, 0, 0);
}
static inline int sys_vsync_wait(uint32_t ms) {
    return (int)bsd_call(240, (uint64_t)ms, 0, 0, 0, 0, 0);
}
static inline int sys_gettimeofday_sec(void) {
    int64_t tv[2] = {0, 0};
    bsd_call(116, (uint64_t)tv, 0, 0, 0, 0, 0);
    return (int)tv[0];
}
static inline int sys_mkdir(const char *path, int mode) {
    return (int)bsd_call(136, (uint64_t)path, (uint64_t)mode, 0, 0, 0, 0);
}
static inline void *sys_mmap_anon(size_t len) {
    int64_t r = bsd_call(197, 0, len, 3 /* PROT_READ|PROT_WRITE */, 0x1002 /* MAP_PRIVATE|MAP_ANON */, (uint64_t)-1, 0);
    return r < 0 ? (void *)-1 : (void *)(uintptr_t)r;
}
static inline void *sys_mmap_shared(int fd, size_t len) {
    int64_t r = bsd_call(197, 0, len, 3 /* PROT_READ|PROT_WRITE */, 0x0001 /* MAP_SHARED */, (uint64_t)(int64_t)fd, 0);
    return r < 0 ? (void *)-1 : (void *)(uintptr_t)r;
}

struct xnu_input_event {
    uint16_t type;
    uint16_t code;
    int32_t  value;
};
static inline int sys_sysctlbyname(const char *name, void *oldp, size_t *oldlenp) {
    size_t nlen = 0;
    while (name[nlen]) nlen++;
    return (int)bsd_call(274, (uint64_t)name, nlen, (uint64_t)oldp, (uint64_t)oldlenp, 0, 0);
}
static inline int sys_getcwd(char *buf, size_t sz) {
    return (int)bsd_call(304, (uint64_t)buf, sz, 0, 0, 0, 0);
}
static inline int64_t sys_ps_snapshot(char *buf, size_t sz) {
    return bsd_call(336, 0x554e58ULL, (uint64_t)buf, sz, 0, 0, 0);
}

struct darwin_timespec { int64_t tv_sec; int64_t tv_nsec; };
struct darwin_stat64 {
    int32_t st_dev; uint16_t st_mode; uint16_t st_nlink; uint64_t st_ino;
    uint32_t st_uid; uint32_t st_gid; int32_t st_rdev; int32_t _pad0;
    struct darwin_timespec st_atimespec, st_mtimespec, st_ctimespec, st_birthtimespec;
    int64_t st_size, st_blocks; int32_t st_blksize;
    uint32_t st_flags, st_gen; int32_t st_lspare; int64_t st_qspare[2];
};
struct darwin_dirent64 {
    uint64_t d_ino; uint64_t d_seekoff; uint16_t d_reclen; uint16_t d_namlen;
    uint8_t d_type; char d_name[256];
};

static inline int sys_stat64(const char *path, struct darwin_stat64 *st) {
    return (int)bsd_call(338, (uint64_t)path, (uint64_t)st, 0, 0, 0, 0);
}
static inline int64_t sys_getdirentries64(int fd, void *buf, size_t sz, uint64_t *pos) {
    return bsd_call(344, (uint64_t)fd, (uint64_t)buf, sz, (uint64_t)pos, 0, 0);
}

/* Mach traps (x16 < 0) */
static inline uint64_t mach_absolute_time_trap(void) {
    return darwin_syscall6(-3, 0, 0, 0, 0, 0, 0).r0;
}
static inline uint32_t mach_task_self(void) {
    return (uint32_t)darwin_syscall6(-28, 0, 0, 0, 0, 0, 0).r0;
}
static inline int mach_port_allocate_rcv(uint32_t task, uint32_t *port_out) {
    return (int)darwin_syscall6(-16, task, 1 /* MACH_PORT_RIGHT_RECEIVE */, (uint64_t)port_out, 0, 0, 0).r0;
}
static inline int mach_msg_trap(void *msg, uint32_t opt, uint32_t send_sz, uint32_t rcv_sz, uint32_t rcv_name) {
    return (int)darwin_syscall6(-31, (uint64_t)msg, opt, send_sz, rcv_sz, rcv_name, 0).r0;
}

/* Basic string & print helpers */
static inline size_t d_strlen(const char *s) { size_t n = 0; while (s && s[n]) n++; return n; }
static inline int d_strcmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (uint8_t)*a - (uint8_t)*b; }
static inline int d_strncmp(const char *a, const char *b, size_t n) {
    for (; n; n--, a++, b++) { if (*a != *b) return (uint8_t)*a - (uint8_t)*b; if (!*a) return 0; }
    return 0;
}
static inline char *d_strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) {} return r; }
static inline void *d_memset(void *dst, int c, size_t n) { uint8_t *p = (uint8_t *)dst; while (n--) *p++ = (uint8_t)c; return dst; }
static inline void *d_memcpy(void *dst, const void *src, size_t n) { uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src; while (n--) *d++ = *s++; return dst; }

/* Compiler-emitted mem* calls under -O2 */
void *memcpy(void *d, const void *s, size_t n) { return d_memcpy(d, s, n); }
void *memset(void *d, int c, size_t n) { return d_memset(d, c, n); }

static inline void d_puts_fd(int fd, const char *s) { sys_write(fd, s, d_strlen(s)); }
static inline void d_puts(const char *s) { d_puts_fd(1, s); }
static inline void d_put_u64(uint64_t v) {
    char tmp[24], out[24]; int i = 0;
    if (v == 0) { sys_write(1, "0", 1); return; }
    while (v > 0) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
    sys_write(1, out, (size_t)i);
}
static inline void d_put_hex(uint64_t v) {
    char out[18]; out[0] = '0'; out[1] = 'x';
    for (int i = 0; i < 16; i++) out[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    sys_write(1, out, 18);
}

int main(int argc, char **argv, char **envp);

/* Entry point: x0=argc, x1=argv, x2=envp passed directly by unxnu proc_setup_exec */
__attribute__((naked, used))
void _start(void) {
    __asm__ volatile(
        "mov x9, sp\n\t"
        "and sp, x9, #0xfffffffffffffff0\n\t"
        "bl _main\n\t"
        "mov x16, #1\n\t"
        "svc #0x80\n\t"
        "brk #1"
    );
}
