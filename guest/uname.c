// SPDX-License-Identifier: MIT
#include "libdarwin.h"

int main(int argc, char **argv, char **envp) {
    (void)envp;
    int all = 0, s = 0, n = 0, r = 0, v = 0, m = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            for (int k = 1; argv[i][k]; k++) {
                char c = argv[i][k];
                if (c == 'a') all = 1;
                else if (c == 's') s = 1;
                else if (c == 'n') n = 1;
                else if (c == 'r') r = 1;
                else if (c == 'v') v = 1;
                else if (c == 'm') m = 1;
            }
        }
    }
    if (!all && !s && !n && !r && !v && !m) s = 1;

    char ostype[64] = "Darwin", host[64] = "localhost", rel[64] = "27.2.0", ver[256] = "", mach[64] = "arm64e";
    size_t l;
    l = sizeof(ostype); sys_sysctlbyname("kern.ostype", ostype, &l);
    l = sizeof(host);   sys_sysctlbyname("kern.hostname", host, &l);
    l = sizeof(rel);    sys_sysctlbyname("kern.osrelease", rel, &l);
    l = sizeof(ver);    sys_sysctlbyname("kern.version", ver, &l);
    l = sizeof(mach);   sys_sysctlbyname("hw.machine", mach, &l);

    int sp = 0;
    #define EMIT(str) do { if (sp++) d_puts(" "); d_puts(str); } while (0)
    if (all || s) EMIT(ostype);
    if (all || n) EMIT(host);
    if (all || r) EMIT(rel);
    if (all || v) EMIT(ver);
    if (all || m) EMIT(mach);
    d_puts("\n");
    return 0;
}
