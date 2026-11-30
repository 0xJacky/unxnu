// SPDX-License-Identifier: MIT
/*
 * dsh.c — Interactive Darwin arm64e Shell (/bin/dsh & /sbin/init)
 * Supports pipelines (cmd1 | cmd2), output redirection (> / >>), built-ins,
 * and real fork() + execve() + wait4() execution of arm64e Mach-O binaries.
 */
#include "libdarwin.h"

static int read_line(char *buf, size_t max) {
    size_t n = 0;
    while (n + 1 < max) {
        char c = 0;
        int64_t r = sys_read(0, &c, 1);
        if (r <= 0) return n > 0 ? (int)n : -1;
        if (c == '\r') c = '\n';
        if (c == 0x7f || c == '\b') {
            if (n > 0) {
                n--;
                d_puts("\b \b");
            }
            continue;
        }
        if (c == 0x03) { /* Ctrl-C */
            d_puts("^C\n");
            buf[0] = '\0';
            return 0;
        }
        sys_write(1, &c, 1);
        if (c == '\n') break;
        buf[n++] = c;
    }
    buf[n] = '\0';
    return (int)n;
}

static int split_args(char *line, char *argv[16], char **out_redir, int *append) {
    int argc = 0;
    *out_redir = NULL;
    *append = 0;
    char *p = line;
    while (*p && argc < 15) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (*p == '>') {
            *p++ = '\0';
            if (*p == '>') { *append = 1; p++; }
            while (*p == ' ' || *p == '\t') p++;
            *out_redir = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (*p) *p++ = '\0';
            continue;
        }
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '>') p++;
        if (*p == '>') continue;
        if (*p) *p++ = '\0';
    }
    argv[argc] = NULL;
    return argc;
}

static void exec_search(char *argv[16], char **envp) {
    if (argv[0][0] == '/' || argv[0][0] == '.') {
        sys_execve(argv[0], argv, envp);
    } else {
        const char *prefixes[] = { "/bin/", "/sbin/", "/usr/sbin/" };
        char full[128];
        for (int i = 0; i < 3; i++) {
            d_strcpy(full, prefixes[i]);
            d_strcpy(full + d_strlen(prefixes[i]), argv[0]);
            sys_execve(full, argv, envp);
        }
    }
    d_puts("dsh: command not found: ");
    d_puts(argv[0]);
    d_puts("\n");
    sys_exit(127);
}

static void run_single_or_pipe(char *cmd, char **envp) {
    /* Check for pipeline '|' */
    char *pipe_pos = NULL;
    for (char *p = cmd; *p; p++) {
        if (*p == '|') { pipe_pos = p; break; }
    }

    if (pipe_pos) {
        *pipe_pos = '\0';
        char *left = cmd;
        char *right = pipe_pos + 1;
        int pfd[2];
        if (sys_pipe(pfd) < 0) { d_puts("dsh: pipe failed\n"); return; }

        int pid1 = sys_fork();
        if (pid1 == 0) {
            sys_close(pfd[0]);
            sys_dup2(pfd[1], 1);
            sys_close(pfd[1]);
            char *argv[16], *redir = NULL; int app = 0;
            if (split_args(left, argv, &redir, &app) > 0) exec_search(argv, envp);
            sys_exit(0);
        }
        int pid2 = sys_fork();
        if (pid2 == 0) {
            sys_close(pfd[1]);
            sys_dup2(pfd[0], 0);
            sys_close(pfd[0]);
            char *argv[16], *redir = NULL; int app = 0;
            if (split_args(right, argv, &redir, &app) > 0) exec_search(argv, envp);
            sys_exit(0);
        }
        sys_close(pfd[0]);
        sys_close(pfd[1]);
        int st = 0;
        sys_wait4(pid1, &st, 0);
        sys_wait4(pid2, &st, 0);
        return;
    }

    char *argv[16], *redir = NULL;
    int append = 0;
    int argc = split_args(cmd, argv, &redir, &append);
    if (argc == 0) return;

    /* Built-ins */
    if (d_strcmp(argv[0], "exit") == 0 || d_strcmp(argv[0], "poweroff") == 0 || d_strcmp(argv[0], "halt") == 0) {
        sys_exit(0);
    }
    if (d_strcmp(argv[0], "cd") == 0) {
        const char *target = argc > 1 ? argv[1] : "/";
        if (sys_chdir(target) < 0) { d_puts("cd: no such directory: "); d_puts(target); d_puts("\n"); }
        return;
    }
    if (d_strcmp(argv[0], "pwd") == 0) {
        char cwd[128];
        if (sys_getcwd(cwd, sizeof(cwd)) == 0) { d_puts(cwd); d_puts("\n"); }
        return;
    }
    if (d_strcmp(argv[0], "clear") == 0) {
        d_puts("\x1b[2J\x1b[H");
        return;
    }
    if (d_strcmp(argv[0], "help") == 0) {
        d_puts("UnXNU Darwin arm64e Shell (dsh) built-ins & Mach-O tools:\n"
               "  uname [-a]          Darwin kernel & arm64e hardware info\n"
               "  sysctl [-a | key]   Query XNU / kwemu / PAC / CoW counters\n"
               "  pactest             Run 5-part arm64e PAC + CoW fork + Mach IPC test suite\n"
               "  ls [-la] [dir]      List Darwin VFS directory\n"
               "  cat <file>          Print file (e.g. /System/SystemVersion.plist)\n"
               "  ps                  List active Darwin tasks & memory frames\n"
               "  echo ... [> file]   Print text or redirect to VFS file\n"
               "  cmd1 | cmd2         Execute Mach-O pipeline via Darwin pipe()+fork()\n"
               "  cd / pwd / clear / exit\n");
        return;
    }
    if (d_strcmp(argv[0], "echo") == 0 && !redir) {
        for (int i = 1; i < argc; i++) {
            if (i > 1) d_puts(" ");
            d_puts(argv[i]);
        }
        d_puts("\n");
        return;
    }

    int pid = sys_fork();
    if (pid == 0) {
        if (redir) {
            int flags = 0x0201 /* O_WRONLY | O_CREAT */ | (append ? 0x0008 : 0x0400);
            int fd = sys_open(redir, flags, 0644);
            if (fd < 0) { d_puts("dsh: cannot open redirect file\n"); sys_exit(1); }
            sys_dup2(fd, 1);
            sys_close(fd);
        }
        if (d_strcmp(argv[0], "echo") == 0) {
            for (int i = 1; i < argc; i++) {
                if (i > 1) d_puts(" ");
                d_puts(argv[i]);
            }
            d_puts("\n");
            sys_exit(0);
        }
        exec_search(argv, envp);
    } else if (pid > 0) {
        int st = 0;
        sys_wait4(pid, &st, 0);
    } else {
        d_puts("dsh: fork failed\n");
    }
}

int main(int argc, char **argv, char **envp) {
    (void)argc; (void)argv;
    if (sys_getpid() == 1) {
        int fd = sys_open("/etc/motd", 0, 0);
        if (fd >= 0) {
            char buf[512];
            int64_t n = sys_read(fd, buf, sizeof(buf));
            if (n > 0) sys_write(1, buf, (size_t)n);
            sys_close(fd);
        }
    }

    char line[256];
    char cwd[128];
    char host[64] = "darwin";
    size_t hlen = sizeof(host);
    sys_sysctlbyname("kern.hostname", host, &hlen);
    /* Trim .local for prompt */
    for (int i = 0; host[i]; i++) if (host[i] == '.') { host[i] = '\0'; break; }

    while (1) {
        if (sys_getcwd(cwd, sizeof(cwd)) < 0) d_strcpy(cwd, "/");
        d_puts("\x1b[1;32mroot@");
        d_puts(host);
        d_puts("\x1b[0m:\x1b[1;34m");
        d_puts(cwd);
        d_puts("\x1b[0m# ");
        int n = read_line(line, sizeof(line));
        if (n < 0) break;
        if (n == 0) continue;
        /* Support ';' separated commands on one line */
        char *cur = line;
        while (cur && *cur) {
            char *semi = NULL;
            for (char *q = cur; *q; q++) if (*q == ';') { semi = q; break; }
            if (semi) *semi = '\0';
            run_single_or_pipe(cur, envp);
            cur = semi ? semi + 1 : NULL;
        }
    }
    return 0;
}
