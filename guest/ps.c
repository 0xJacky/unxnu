// SPDX-License-Identifier: MIT
#include "libdarwin.h"

int main(int argc, char **argv, char **envp) {
    (void)argc; (void)argv; (void)envp;
    char buf[1024];
    int64_t n = sys_ps_snapshot(buf, sizeof(buf));
    if (n > 0) sys_write(1, buf, (size_t)n);
    return 0;
}
