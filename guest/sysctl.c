// SPDX-License-Identifier: MIT
#include "libdarwin.h"

static void print_key(const char *key, int is_u64, int is_u32) {
    if (is_u64) {
        uint64_t val = 0; size_t l = sizeof(val);
        if (sys_sysctlbyname(key, &val, &l) == 0) {
            d_puts(key); d_puts(": "); d_put_u64(val); d_puts("\n");
        }
    } else if (is_u32) {
        uint32_t val = 0; size_t l = sizeof(val);
        if (sys_sysctlbyname(key, &val, &l) == 0) {
            d_puts(key); d_puts(": "); d_put_u64(val); d_puts("\n");
        }
    } else {
        char buf[256]; size_t l = sizeof(buf);
        if (sys_sysctlbyname(key, buf, &l) == 0) {
            d_puts(key); d_puts(": "); d_puts(buf); d_puts("\n");
        }
    }
}

static int is_u64_key(const char *k) {
    return d_strcmp(k, "hw.pagesize") == 0 || d_strcmp(k, "hw.memsize") == 0 ||
           d_strncmp(k, "unxnu.", 6) == 0;
}
static int is_u32_key(const char *k) {
    return d_strcmp(k, "hw.ncpu") == 0 || d_strcmp(k, "hw.logicalcpu") == 0;
}

int main(int argc, char **argv, char **envp) {
    (void)envp;
    if (argc < 2 || d_strcmp(argv[1], "-a") == 0) {
        print_key("kern.ostype", 0, 0);
        print_key("kern.osrelease", 0, 0);
        print_key("kern.osproductversion", 0, 0);
        print_key("kern.hostname", 0, 0);
        print_key("kern.version", 0, 0);
        print_key("hw.machine", 0, 0);
        print_key("hw.model", 0, 0);
        print_key("machdep.cpu.brand_string", 0, 0);
        print_key("hw.ncpu", 0, 1);
        print_key("hw.pagesize", 1, 0);
        print_key("hw.memsize", 1, 0);
        print_key("unxnu.icount", 1, 0);
        print_key("unxnu.pac_signs", 1, 0);
        print_key("unxnu.pac_auths", 1, 0);
        print_key("unxnu.cow_faults", 1, 0);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        print_key(argv[i], is_u64_key(argv[i]), is_u32_key(argv[i]));
    }
    return 0;
}
