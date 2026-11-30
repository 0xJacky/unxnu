// SPDX-License-Identifier: MIT
#include "libdarwin.h"

static void list_path(const char *path, int long_fmt) {
    struct darwin_stat64 st;
    if (sys_stat64(path, &st) < 0) {
        d_puts("ls: "); d_puts(path); d_puts(": No such file or directory\n");
        return;
    }
    if ((st.st_mode & 0170000) != 0040000) {
        d_puts(path); d_puts("\n");
        return;
    }
    int fd = sys_open(path, 0, 0);
    if (fd < 0) return;
    uint8_t buf[2048];
    uint64_t pos = 0;
    while (1) {
        int64_t n = sys_getdirentries64(fd, buf, sizeof(buf), &pos);
        if (n <= 0) break;
        size_t off = 0;
        while (off < (size_t)n) {
            struct darwin_dirent64 *de = (struct darwin_dirent64 *)(buf + off);
            if (de->d_reclen == 0) break;
            if (long_fmt) {
                char full[256];
                size_t pl = d_strlen(path);
                d_strcpy(full, path);
                if (pl > 1) { full[pl] = '/'; full[pl + 1] = '\0'; }
                d_strcpy(full + d_strlen(full), de->d_name);
                struct darwin_stat64 est;
                uint64_t sz = 0;
                if (sys_stat64(full, &est) == 0) sz = (uint64_t)est.st_size;
                d_puts(de->d_type == 4 ? "drwxr-xr-x  " : (de->d_type == 2 ? "crw-rw-rw-  " : "-rwxr-xr-x  "));
                /* Right-align size to 7 chars */
                char sb[16]; int si = 0;
                if (sz == 0) sb[si++] = '0';
                while (sz > 0) { sb[si++] = (char)('0' + (sz % 10)); sz /= 10; }
                for (int pad = 0; pad < 7 - si; pad++) d_puts(" ");
                while (si--) sys_write(1, &sb[si], 1);
                d_puts("  ");
                d_puts(de->d_name);
                if (de->d_type == 4) d_puts("/");
                d_puts("\n");
            } else {
                d_puts(de->d_name);
                if (de->d_type == 4) d_puts("/");
                d_puts("  ");
            }
            off += de->d_reclen;
        }
    }
    if (!long_fmt) d_puts("\n");
    sys_close(fd);
}

int main(int argc, char **argv, char **envp) {
    (void)envp;
    int long_fmt = 0;
    const char *target = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            for (int k = 1; argv[i][k]; k++) if (argv[i][k] == 'l') long_fmt = 1;
        } else {
            target = argv[i];
        }
    }
    char cwd[128];
    if (!target) {
        if (sys_getcwd(cwd, sizeof(cwd)) < 0) d_strcpy(cwd, "/");
        target = cwd;
    }
    list_path(target, long_fmt);
    return 0;
}
