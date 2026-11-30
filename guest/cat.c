// SPDX-License-Identifier: MIT
#include "libdarwin.h"

static void copy_fd(int fd) {
    char buf[1024];
    while (1) {
        int64_t n = sys_read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        sys_write(1, buf, (size_t)n);
    }
}

int main(int argc, char **argv, char **envp) {
    (void)envp;
    if (argc < 2) {
        copy_fd(0);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        int fd = sys_open(argv[i], 0, 0);
        if (fd < 0) {
            d_puts("cat: "); d_puts(argv[i]); d_puts(": No such file or directory\n");
            return 1;
        }
        copy_fd(fd);
        sys_close(fd);
    }
    return 0;
}
