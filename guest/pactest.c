// SPDX-License-Identifier: MIT
/*
 * pactest.c — Hardware-level arm64e FEAT_PAuth + Sv48 CoW fork + _COMM_PAGE + Mach IPC Suite
 * Compiled with Xcode `clang -arch arm64e -Wl,-fixup_chains`.
 */
#include "libdarwin.h"

typedef uint64_t (*op_fn)(uint64_t, uint64_t);

__attribute__((noinline))
static uint64_t mul_add(uint64_t a, uint64_t b) {
    return a * b + 7;
}

/* Relocated via LC_DYLD_CHAINED_FIXUPS auth-rebase (Key IA)! */
static volatile op_fn g_dispatch = mul_add;

struct mach_ping_msg {
    uint32_t msgh_bits;
    uint32_t msgh_size;
    uint32_t msgh_remote_port;
    uint32_t msgh_local_port;
    uint32_t msgh_voucher_port;
    int32_t  msgh_id;
    uint64_t magic_payload;
};

int main(int argc, char **argv, char **envp) {
    (void)argc; (void)argv; (void)envp;
    d_puts("\x1b[1;36m=== UnXNU arm64e + Sv48 + Mach Kernel Verification Suite ===\x1b[0m\n");

    /* 1. Chained Fixups + BLRAAZ / PACIBSP / RETAB */
    uint64_t r1 = g_dispatch(6, 7);
    d_puts("[1/5] LC_DYLD_CHAINED_FIXUPS + BLRAAZ call: 6*7+7 = ");
    d_put_u64(r1);
    if (r1 != 49) { d_puts(" [FAIL]\n"); return 1; }
    d_puts(" \x1b[32m[PASS]\x1b[0m\n");

    /* 2. Explicit PACIA / AUTIA / PACDZA / LDRAA / XPACI */
    uint64_t secret_slot = 0x20261129cafebabeULL;
    uint64_t dptr = (uint64_t)&secret_slot;
    uint64_t mod = 0x123456789abcdef0ULL;
    uint64_t signed_i = (uint64_t)&mul_add;
    __asm__ volatile("xpaci %0" : "+r"(signed_i));
    uint64_t clean_i = signed_i;
    __asm__ volatile("pacia %0, %1" : "+r"(signed_i) : "r"(mod));
    uint64_t stripped_i = signed_i;
    __asm__ volatile("xpaci %0" : "+r"(stripped_i));
    uint64_t authed_i = signed_i;
    __asm__ volatile("autia %0, %1" : "+r"(authed_i) : "r"(mod));

    uint64_t signed_d = dptr;
    __asm__ volatile("pacdza %0" : "+r"(signed_d));
    uint64_t loaded_val = 0;
    __asm__ volatile("ldraa %0, [%1]" : "=r"(loaded_val) : "r"(signed_d));

    d_puts("[2/5] PACIA/AUTIA/LDRAA: clean=");
    d_put_hex(clean_i);
    d_puts(" signed=");
    d_put_hex(signed_i);
    if (signed_i == clean_i || stripped_i != clean_i || authed_i != clean_i || loaded_val != secret_slot) {
        d_puts(" [FAIL]\n");
        return 2;
    }
    d_puts(" \x1b[32m[PASS]\x1b[0m\n");

    /* 3. Intentional PAC Pointer Forgery Attack inside fork()ed child */
    d_puts("[3/5] PAC Forgery Trap Test (flipping bit 49 of signed function ptr in child)...\n");
    int tpid = sys_fork();
    if (tpid == 0) {
        uint64_t forged = signed_i ^ (1ULL << 49);
        /* Authenticate with wrong PAC tag -> poisons pointer -> jump triggers EXC_BAD_ACCESS! */
        __asm__ volatile(
            "autia %0, %1\n\t"
            "br %0"
            : "+r"(forged)
            : "r"(mod)
        );
        sys_exit(0); /* Should never reach here! */
    }
    int tst = 0;
    sys_wait4(tpid, &tst, 0);
    int exit_code = (tst >> 8) & 0xff;
    d_puts("      Child terminated with code ");
    d_put_u64((uint64_t)exit_code);
    if (exit_code != 139) { d_puts(" [FAIL: expected 139 SIGSEGV]\n"); return 3; }
    d_puts(" (EXC_BAD_ACCESS caught!) \x1b[32m[PASS]\x1b[0m\n");

    /* 4. Sv48 Copy-on-Write fork() isolation test */
    volatile uint64_t *shared_page = (volatile uint64_t *)sys_mmap_anon(4096);
    shared_page[0] = 0xcafebabe11111111ULL;
    uint64_t cow_before = 0; size_t cl = 8;
    sys_sysctlbyname("unxnu.cow_faults", &cow_before, &cl);
    int cpid = sys_fork();
    if (cpid == 0) {
        shared_page[0] = 0xdeadbeef22222222ULL;
        sys_exit(shared_page[0] == 0xdeadbeef22222222ULL ? 42 : 1);
    }
    int cst = 0;
    sys_wait4(cpid, &cst, 0);
    uint64_t cow_after = 0; cl = 8;
    sys_sysctlbyname("unxnu.cow_faults", &cow_after, &cl);
    d_puts("[4/5] Sv48 CoW fork(): parent=");
    d_put_hex(shared_page[0]);
    d_puts(" cow_faults=");
    d_put_u64(cow_before); d_puts("->"); d_put_u64(cow_after);
    if (shared_page[0] != 0xcafebabe11111111ULL || ((cst >> 8) & 0xff) != 42 || cow_after <= cow_before) {
        d_puts(" [FAIL]\n");
        return 4;
    }
    d_puts(" \x1b[32m[PASS]\x1b[0m\n");

    /* 5. Apple _COMM_PAGE + Mach IPC Port Message Passing */
    const char *comm_sig = (const char *)0x0000000fffffc000ULL;
    uint8_t ncpus = *(const uint8_t *)(0x0000000fffffc000ULL + 0x022);
    uint32_t port = 0;
    mach_port_allocate_rcv(mach_task_self(), &port);
    int mpid = sys_fork();
    if (mpid == 0) {
        struct mach_ping_msg msg;
        d_memset(&msg, 0, sizeof(msg));
        msg.msgh_size = sizeof(msg);
        msg.msgh_remote_port = port;
        msg.msgh_id = 0x2026;
        msg.magic_payload = 0x41464b5f554e4b52ULL; /* 'AFK_UNKR' */
        int kr = mach_msg_trap(&msg, 1 /* MACH_SEND_MSG */, sizeof(msg), 0, 0);
        sys_exit(kr == 0 ? 0 : 1);
    }
    int mst = 0;
    sys_wait4(mpid, &mst, 0);
    struct mach_ping_msg rmsg;
    d_memset(&rmsg, 0, sizeof(rmsg));
    int rkr = mach_msg_trap(&rmsg, 2 /* MACH_RCV_MSG */, 0, sizeof(rmsg), port);
    d_puts("[5/5] _COMM_PAGE (\"");
    sys_write(1, comm_sig, 15);
    d_puts("\", ncpu="); d_put_u64(ncpus);
    d_puts(") + Mach IPC msg_id="); d_put_hex((uint64_t)rmsg.msgh_id);
    if (rkr != 0 || rmsg.msgh_id != 0x2026 || rmsg.magic_payload != 0x41464b5f554e4b52ULL) {
        d_puts(" [FAIL]\n");
        return 5;
    }
    d_puts(" \x1b[32m[PASS]\x1b[0m\n");
    d_puts("\x1b[1;32mALL 5 HARDWARE/KERNEL SUBSYSTEM TESTS PASSED ON WASM64!\x1b[0m\n");
    return 0;
}
