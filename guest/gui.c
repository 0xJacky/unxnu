// SPDX-License-Identifier: MIT
/*
 * gui.c — Native Apple arm64e Mach-O WindowServer & Aqua Desktop Compositor (/bin/gui)
 *
 * Runs as an unmodified arm64e executable (with LC_DYLD_CHAINED_FIXUPS PAC pointers)
 * inside unkernel's kwemu on unxnu.wasm:
 *   - Maps /dev/fb0 (960x600x32bpp RGBA) via Sv48 MAP_SHARED + double-buffered backbuffer
 *   - Reads XnuInput evdev events (EV_ABS 0..32767, BTN_LEFT 0x110, EV_KEY) from /dev/input0
 *   - Composites macOS 27 ("Golden Gate") menu bar, Dock, cursor, and 4 draggable windows:
 *       1. Terminal.app (spawns real arm64e Mach-O child processes via pipe+fork+execve!)
 *       2. About UnXNU / iPhone Duo (live sysctl + _COMM_PAGE + 1-click PAC Security Audit)
 *       3. Activity Monitor (60-sample scrolling arm64e icount sparkline + PAC/CoW counters)
 *       4. Calculator.app (interactive dark-mode Aqua calculator)
 */
#include "libdarwin.h"

#define W 960
#define H 600
#define RGBA(r, g, b) (0xFF000000U | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))

/* XnuInput evdev constants (matching AFK-surf/xnulinux XnuInput.cpp) */
#define EV_SYN 0
#define EV_KEY 1
#define EV_REL 2
#define EV_ABS 3
#define ABS_X  0x00
#define ABS_Y  0x01
#define BTN_LEFT  0x110
#define BTN_RIGHT 0x111
/* Custom ASCII key event channel from browser/host: code >= 0x200 -> ASCII (code - 0x200) */
#define KEY_ASCII_BASE 0x200

/* Compact 8x8 Crisp Bitmap Font for ASCII 32..126 (row 0 = top, MSB = left) */
static const uint64_t FONT8X8[95] = {
    0x0000000000000000ULL, 0x183c3c1818001800ULL, 0x6c6c240000000000ULL, 0x6c6cfe6cfe6c6c00ULL,
    0x183e603c067c1800ULL, 0x00c6cc183066c600ULL, 0x386c3876dcce7b00ULL, 0x1818300000000000ULL,
    0x0c18303030180c00ULL, 0x30180c0c0c183000ULL, 0x00663cff3c660000ULL, 0x0018187e18180000ULL,
    0x0000000000181830ULL, 0x0000007e00000000ULL, 0x0000000000181800ULL, 0x060c183060c08000ULL,
    0x3c666e7666663c00ULL, 0x1838181818187e00ULL, 0x3c66061c30667e00ULL, 0x3c66061c06663c00ULL,
    0x0c1c3c6cfe0c0c00ULL, 0x7e607c0606663c00ULL, 0x1c30607c66663c00ULL, 0x7e66060c18181800ULL,
    0x3c66663c66663c00ULL, 0x3c66663e060c3800ULL, 0x0018180000181800ULL, 0x0018180000181830ULL,
    0x0c18306030180c00ULL, 0x00007e00007e0000ULL, 0x30180c060c183000ULL, 0x3c66060c18001800ULL,
    0x3c666e6e60623c00ULL, 0x183c66667e666600ULL, 0x7c66667c66667c00ULL, 0x3c66606060663c00ULL,
    0x786c6666666c7800ULL, 0x7e60607860607e00ULL, 0x7e60607860606000ULL, 0x3c66606e66663e00ULL,
    0x6666667e66666600ULL, 0x3c18181818183c00ULL, 0x1e0c0c0c6c6c3800ULL, 0x666c7870786c6600ULL,
    0x6060606060607e00ULL, 0xc6eefed6c6c6c600ULL, 0xc6e6f6decec6c600ULL, 0x3c66666666663c00ULL,
    0x7c66667c60606000ULL, 0x3c6666666a6c3600ULL, 0x7c66667c6c666600ULL, 0x3c66603c06663c00ULL,
    0x7e18181818181800ULL, 0x6666666666663c00ULL, 0x66666666663c1800ULL, 0xc6c6c6d6feeec600ULL,
    0xc66c38386cc6c600ULL, 0x6666663c18181800ULL, 0x7e060c1830607e00ULL, 0x3c30303030303c00ULL,
    0xc06030180c060200ULL, 0x3c0c0c0c0c0c3c00ULL, 0x10386cc600000000ULL, 0x00000000000000ffULL,
    0x30180c0000000000ULL, 0x00003c063e663e00ULL, 0x60607c6666667c00ULL, 0x00003c6660663c00ULL,
    0x06063e6666663e00ULL, 0x00003c667e603c00ULL, 0x1c36307830303000ULL, 0x00003e66663e063cULL,
    0x60607c6666666600ULL, 0x1800381818183c00ULL, 0x0c001c0c0c6c3800ULL, 0x6060666c786c6600ULL,
    0x3818181818183c00ULL, 0x0000ecfed6c6c600ULL, 0x00007c6666666600ULL, 0x00003c6666663c00ULL,
    0x00007c66667c6060ULL, 0x00003e66663e0606ULL, 0x00007c6660606000ULL, 0x00003e603c067c00ULL,
    0x30307c3030361c00ULL, 0x0000666666663e00ULL, 0x00006666663c1800ULL, 0x0000c6c6d6fe6c00ULL,
    0x0000c66c386cc600ULL, 0x00006666663e063cULL, 0x00007e0c18307e00ULL, 0x0e18187018180e00ULL,
    0x1818181818181800ULL, 0x7018180e18187000ULL, 0x76dc000000000000ULL,
};

static uint32_t *g_fb = NULL;
static uint32_t *g_back = NULL;
static uint32_t *g_wall = NULL;

static inline void put_px(int x, int y, uint32_t c) {
    if ((unsigned)x < W && (unsigned)y < H) g_back[y * W + x] = c;
}

static inline uint32_t blend_rgb(uint32_t dst, uint32_t src, uint32_t alpha /* 0..256 */) {
    uint32_t ia = 256 - alpha;
    uint32_t r = (((dst & 0xff) * ia) + ((src & 0xff) * alpha)) >> 8;
    uint32_t g = ((((dst >> 8) & 0xff) * ia) + (((src >> 8) & 0xff) * alpha)) >> 8;
    uint32_t b = ((((dst >> 16) & 0xff) * ia) + (((src >> 16) & 0xff) * alpha)) >> 8;
    return RGBA(r, g, b);
}

static void fill_rect(int x, int y, int w, int h, uint32_t c) {
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > W ? W : x + w, y1 = y + h > H ? H : y + h;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = &g_back[py * W];
        for (int px = x0; px < x1; px++) row[px] = c;
    }
}

static void fill_rect_alpha(int x, int y, int w, int h, uint32_t c, uint32_t alpha) {
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > W ? W : x + w, y1 = y + h > H ? H : y + h;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = &g_back[py * W];
        for (int px = x0; px < x1; px++) row[px] = blend_rgb(row[px], c, alpha);
    }
}

static void fill_rrect(int x, int y, int w, int h, int rad, uint32_t c, uint32_t alpha) {
    int r2 = rad * rad;
    for (int dy = 0; dy < h; dy++) {
        int py = y + dy;
        if ((unsigned)py >= H) continue;
        int cy = dy < rad ? (rad - 1 - dy) : (dy >= h - rad ? dy - (h - rad) : 0);
        uint32_t *row = &g_back[py * W];
        for (int dx = 0; dx < w; dx++) {
            int px = x + dx;
            if ((unsigned)px >= W) continue;
            if (cy > 0) {
                int cx = dx < rad ? (rad - 1 - dx) : (dx >= w - rad ? dx - (w - rad) : 0);
                if (cx > 0 && cx * cx + cy * cy > r2) continue;
            }
            row[px] = alpha >= 256 ? c : blend_rgb(row[px], c, alpha);
        }
    }
}

static void stroke_rrect(int x, int y, int w, int h, uint32_t c) {
    fill_rect(x + 4, y, w - 8, 1, c);
    fill_rect(x + 4, y + h - 1, w - 8, 1, c);
    fill_rect(x, y + 4, 1, h - 8, c);
    fill_rect(x + w - 1, y + 4, 1, h - 8, c);
}

static void fill_circle(int cx, int cy, int r, uint32_t c) {
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r2) put_px(cx + dx, cy + dy, c);
        }
    }
}

static void draw_char(int x, int y, char ch, uint32_t c) {
    if (ch < 32 || ch > 126) ch = '?';
    uint64_t glyph = FONT8X8[(int)ch - 32];
    for (int row = 0; row < 8; row++) {
        uint8_t bits = (uint8_t)(glyph >> ((7 - row) * 8));
        if (!bits) continue;
        int py = y + row * 2;
        for (int col = 0; col < 8; col++) {
            if (bits & (0x80U >> col)) {
                /* Crisp 1x8x12 tall rendering: double top/mid rows slightly for 8x12 readability */
                put_px(x + col, y + row + (row >> 1), c);
                if ((row & 1) == 0) put_px(x + col, y + row + (row >> 1) + 1, c);
            }
        }
    }
}

static void draw_text(int x, int y, const char *s, uint32_t c, int max_chars) {
    int n = 0;
    while (*s && (max_chars <= 0 || n < max_chars)) {
        draw_char(x + n * 8, y, *s++, c);
        n++;
    }
}

static int fmt_u64(uint64_t v, char *out) {
    char tmp[24]; int i = 0;
    if (v == 0) { out[0] = '0'; out[1] = '\0'; return 1; }
    while (v > 0) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
    out[i] = '\0';
    return i;
}

static int fmt_i64(int64_t v, char *out) {
    if (v < 0) { out[0] = '-'; return 1 + fmt_u64((uint64_t)(-v), out + 1); }
    return fmt_u64((uint64_t)v, out);
}

/* Precompute macOS 27 Golden Gate Dusk Wallpaper once at startup */
static void build_wallpaper(void) {
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            /* Rich indigo -> deep ocean -> warm Golden Gate horizon glow */
            int r = 14 + (y * 38) / H + ((W - x) * 18) / W;
            int g = 18 + (y * 28) / H + (x * 26) / W;
            int b = 42 + ((H - y) * 58) / H + (x * 24) / W;
            /* Subtle warm radial aura near bottom-left & cyan aura top-right */
            int dx1 = x - 240, dy1 = y - 470;
            int d1 = (dx1 * dx1 + dy1 * dy1) >> 10;
            if (d1 < 90) { r += (90 - d1) / 2; g += (90 - d1) / 5; }
            int dx2 = x - 760, dy2 = y - 130;
            int d2 = (dx2 * dx2 + dy2 * dy2) >> 10;
            if (d2 < 100) { g += (100 - d2) / 3; b += (100 - d2) / 2; }
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            g_wall[y * W + x] = RGBA(r, g, b);
        }
    }
}

/* ---- Window Manager State ------------------------------------------------- */
enum { WIN_TERM = 0, WIN_ABOUT = 1, WIN_MON = 2, WIN_CALC = 3, NWINS = 4 };

struct gui_win {
    int id;
    int visible;
    int x, y, w, h;
    const char *title;
};

static struct gui_win g_wins[NWINS] = {
    { WIN_TERM,  1,  36,  48, 530, 350, "Terminal - dsh (arm64e Mach-O)" },
    { WIN_ABOUT, 1, 584,  48, 344, 240, "About UnXNU / iPhone Duo" },
    { WIN_MON,   1, 584, 304, 344, 222, "Activity Monitor (kwemu)" },
    { WIN_CALC,  0, 340, 120, 232, 300, "Calculator" },
};
static int g_zorder[NWINS] = { WIN_MON, WIN_ABOUT, WIN_CALC, WIN_TERM }; /* last = top */
static int g_dragging_win = -1;
static int g_drag_dx = 0, g_drag_dy = 0;

static void focus_win(int id) {
    g_wins[id].visible = 1;
    int pos = -1;
    for (int i = 0; i < NWINS; i++) if (g_zorder[i] == id) { pos = i; break; }
    if (pos >= 0) {
        for (int i = pos; i < NWINS - 1; i++) g_zorder[i] = g_zorder[i + 1];
        g_zorder[NWINS - 1] = id;
    }
}

/* ---- GUI Terminal Child Process & Scrollback State ------------------------ */
#define TERM_LINES 18
#define TERM_COLS  62
static char g_term_buf[TERM_LINES][TERM_COLS + 1];
static int g_term_cur_row = 0, g_term_cur_col = 0;
static char g_term_cmd[64];
static int g_term_cmd_len = 0;
static int g_child_pid = -1;
static int g_child_pipe_rfd = -1;
static char **g_saved_envp = NULL;

static void term_newline(void) {
    g_term_cur_col = 0;
    if (g_term_cur_row < TERM_LINES - 1) {
        g_term_cur_row++;
    } else {
        for (int r = 0; r < TERM_LINES - 1; r++) d_memcpy(g_term_buf[r], g_term_buf[r + 1], TERM_COLS + 1);
        d_memset(g_term_buf[TERM_LINES - 1], 0, TERM_COLS + 1);
    }
}

static void term_append_str(const char *s, size_t n) {
    int in_esc = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (in_esc) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) in_esc = 0;
            continue;
        }
        if (c == '\x1b') { in_esc = 1; continue; }
        if (c == '\r') continue;
        if (c == '\n') { term_newline(); continue; }
        if (g_term_cur_col >= TERM_COLS) term_newline();
        g_term_buf[g_term_cur_row][g_term_cur_col++] = c;
        g_term_buf[g_term_cur_row][g_term_cur_col] = '\0';
    }
}

static void term_clear(void) {
    d_memset(g_term_buf, 0, sizeof(g_term_buf));
    g_term_cur_row = 0;
    g_term_cur_col = 0;
}

static void term_spawn_cmd(const char *cmdline) {
    if (g_child_pid > 0) return; /* wait for current command */
    term_append_str("$ ", 2);
    term_append_str(cmdline, d_strlen(cmdline));
    term_newline();

    if (d_strcmp(cmdline, "clear") == 0) {
        term_clear();
        return;
    }

    int pfd[2];
    if (sys_pipe(pfd) < 0) {
        term_append_str("pipe failed\n", 12);
        return;
    }
    int pid = sys_fork();
    if (pid == 0) {
        sys_close(pfd[0]);
        sys_dup2(pfd[1], 1);
        sys_dup2(pfd[1], 2);
        sys_close(pfd[1]);

        /* Parse simple args */
        char local[128];
        d_strcpy(local, cmdline);
        char *argv[12];
        int argc = 0;
        char *p = local;
        while (*p && argc < 11) {
            while (*p == ' ') p++;
            if (!*p) break;
            argv[argc++] = p;
            while (*p && *p != ' ') p++;
            if (*p) *p++ = '\0';
        }
        argv[argc] = NULL;
        if (argc == 0) sys_exit(0);

        if (argv[0][0] == '/') sys_execve(argv[0], argv, g_saved_envp);
        const char *pfxs[] = { "/bin/", "/sbin/", "/usr/sbin/" };
        char full[128];
        for (int i = 0; i < 3; i++) {
            d_strcpy(full, pfxs[i]);
            d_strcpy(full + d_strlen(pfxs[i]), argv[0]);
            sys_execve(full, argv, g_saved_envp);
        }
        d_puts("unknown command: "); d_puts(argv[0]); d_puts("\n");
        sys_exit(127);
    } else if (pid > 0) {
        sys_close(pfd[1]);
        sys_fcntl(pfd[0], 4 /* F_SETFL */, 0x0004 /* O_NONBLOCK */);
        g_child_pid = pid;
        g_child_pipe_rfd = pfd[0];
    } else {
        sys_close(pfd[0]);
        sys_close(pfd[1]);
    }
}

static int poll_child_output(void) {
    if (g_child_pipe_rfd < 0) return 0;
    int changed = 0;
    char buf[512];
    while (1) {
        int64_t n = sys_read(g_child_pipe_rfd, buf, sizeof(buf));
        if (n > 0) {
            term_append_str(buf, (size_t)n);
            changed = 1;
        } else {
            break;
        }
    }
    int st = 0;
    int w = sys_wait4(g_child_pid, &st, 1 /* WNOHANG */);
    if (w == g_child_pid || w < 0) {
        sys_close(g_child_pipe_rfd);
        g_child_pipe_rfd = -1;
        g_child_pid = -1;
        changed = 1;
    }
    return changed;
}

/* ---- Calculator State ----------------------------------------------------- */
static int64_t g_calc_acc = 0;
static int64_t g_calc_cur = 0;
static char g_calc_op = 0;
static int g_calc_fresh = 1;

static void calc_press(char k) {
    if (k >= '0' && k <= '9') {
        if (g_calc_fresh) { g_calc_cur = 0; g_calc_fresh = 0; }
        if (g_calc_cur < 999999999LL) g_calc_cur = g_calc_cur * 10 + (k - '0');
    } else if (k == 'C') {
        g_calc_acc = 0; g_calc_cur = 0; g_calc_op = 0; g_calc_fresh = 1;
    } else if (k == 'N') {
        g_calc_cur = -g_calc_cur;
    } else if (k == '%') {
        g_calc_cur /= 100;
    } else {
        if (!g_calc_fresh && g_calc_op) {
            if (g_calc_op == '+') g_calc_acc += g_calc_cur;
            else if (g_calc_op == '-') g_calc_acc -= g_calc_cur;
            else if (g_calc_op == '*') g_calc_acc *= g_calc_cur;
            else if (g_calc_op == '/') g_calc_acc = g_calc_cur ? (g_calc_acc / g_calc_cur) : 0;
            g_calc_cur = g_calc_acc;
        } else {
            g_calc_acc = g_calc_cur;
        }
        g_calc_op = (k == '=') ? 0 : k;
        g_calc_fresh = 1;
    }
}

/* ---- Activity Monitor Sparkline History ----------------------------------- */
#define HIST_N 48
static uint32_t g_icount_hist[HIST_N];
static uint64_t g_prev_icount = 0;
static char g_sys_model[64] = "iPhoneDuo1,1";
static char g_sys_ver[64] = "27.2.1";
static uint64_t g_stat_icount = 0, g_stat_psign = 0, g_stat_pauth = 0, g_stat_cow = 0;

static void sample_telemetry(void) {
    size_t l = 8;
    sys_sysctlbyname("unxnu.icount", &g_stat_icount, &l);
    l = 8; sys_sysctlbyname("unxnu.pac_signs", &g_stat_psign, &l);
    l = 8; sys_sysctlbyname("unxnu.pac_auths", &g_stat_pauth, &l);
    l = 8; sys_sysctlbyname("unxnu.cow_faults", &g_stat_cow, &l);
    uint64_t delta = g_prev_icount ? (g_stat_icount - g_prev_icount) : 0;
    g_prev_icount = g_stat_icount;
    for (int i = 0; i < HIST_N - 1; i++) g_icount_hist[i] = g_icount_hist[i + 1];
    uint32_t scaled = (uint32_t)(delta >> 11);
    if (scaled > 68) scaled = 68;
    if (scaled < 4) scaled = 4;
    g_icount_hist[HIST_N - 1] = scaled;
}

/* ---- Window Renderers ----------------------------------------------------- */
static void draw_window_chrome(const struct gui_win *w, int is_focused) {
    /* Soft drop shadow */
    fill_rrect(w->x + 6, w->y + 8, w->w, w->h, 10, RGBA(0, 0, 0), is_focused ? 120 : 75);
    /* Window body */
    fill_rrect(w->x, w->y, w->w, w->h, 10, RGBA(20, 23, 34), 238);
    /* Title bar */
    fill_rrect(w->x, w->y, w->w, 28, 10, is_focused ? RGBA(34, 39, 56) : RGBA(26, 30, 44), 255);
    fill_rect(w->x, w->y + 20, w->w, 8, is_focused ? RGBA(34, 39, 56) : RGBA(26, 30, 44));
    fill_rect(w->x, w->y + 28, w->w, 1, RGBA(52, 60, 86));
    stroke_rrect(w->x, w->y, w->w, w->h, is_focused ? RGBA(78, 92, 132) : RGBA(48, 56, 80));

    /* macOS Traffic Lights */
    fill_circle(w->x + 16, w->y + 14, 5, is_focused ? RGBA(255, 95, 86)  : RGBA(80, 85, 100));
    fill_circle(w->x + 34, w->y + 14, 5, is_focused ? RGBA(255, 189, 46) : RGBA(80, 85, 100));
    fill_circle(w->x + 52, w->y + 14, 5, is_focused ? RGBA(39, 201, 63)  : RGBA(80, 85, 100));

    int tlen = (int)d_strlen(w->title);
    int tx = w->x + (w->w - tlen * 8) / 2;
    if (tx < w->x + 68) tx = w->x + 68;
    draw_text(tx, w->y + 8, w->title, is_focused ? RGBA(232, 236, 246) : RGBA(142, 150, 172), 48);
}

static const char *TERM_CHIPS[5] = { "uname -a", "pactest", "ls -la /bin", "ps", "clear" };

static void render_term_win(const struct gui_win *w, int focused) {
    draw_window_chrome(w, focused);
    /* Quick command bar inside Terminal window */
    fill_rect(w->x + 1, w->y + 29, w->w - 2, 26, RGBA(15, 18, 27));
    int cx = w->x + 10;
    for (int i = 0; i < 5; i++) {
        int bw = (int)d_strlen(TERM_CHIPS[i]) * 8 + 14;
        fill_rrect(cx, w->y + 33, bw, 18, 4, RGBA(32, 42, 64), 255);
        draw_text(cx + 7, w->y + 36, TERM_CHIPS[i], RGBA(110, 205, 255), 20);
        cx += bw + 6;
    }
    fill_rect(w->x + 1, w->y + 55, w->w - 2, 1, RGBA(40, 46, 68));

    /* Terminal body */
    fill_rect(w->x + 4, w->y + 56, w->w - 8, w->h - 60, RGBA(9, 11, 17));
    int ty = w->y + 62;
    for (int r = 0; r <= g_term_cur_row && r < TERM_LINES; r++) {
        uint32_t col = RGBA(218, 226, 240);
        if (g_term_buf[r][0] == '$') col = RGBA(86, 224, 154);
        else if (g_term_buf[r][0] == '[') col = RGBA(104, 198, 255);
        draw_text(w->x + 12, ty + r * 14, g_term_buf[r], col, TERM_COLS);
    }

    /* Active input line at bottom of terminal */
    int iy = w->y + w->h - 24;
    fill_rect(w->x + 4, iy - 4, w->w - 8, 24, RGBA(14, 18, 28));
    if (g_child_pid > 0) {
        draw_text(w->x + 12, iy + 2, "[Running child arm64e Mach-O process...]", RGBA(251, 191, 36), 50);
    } else {
        draw_text(w->x + 12, iy + 2, "root@unxnu# ", RGBA(52, 211, 153), 16);
        draw_text(w->x + 12 + 12 * 8, iy + 2, g_term_cmd, RGBA(240, 244, 255), 48);
        if (focused) fill_rect(w->x + 12 + (12 + g_term_cmd_len) * 8, iy + 1, 7, 13, RGBA(56, 189, 248));
    }
}

static void render_about_win(const struct gui_win *w, int focused) {
    draw_window_chrome(w, focused);
    /* Glowing chip emblem */
    fill_rrect(w->x + 20, w->y + 44, 58, 58, 12, RGBA(28, 36, 58), 255);
    stroke_rrect(w->x + 20, w->y + 44, 58, 58, RGBA(56, 189, 248));
    draw_text(w->x + 33, w->y + 60, "A20", RGBA(56, 189, 248), 4);
    draw_text(w->x + 33, w->y + 76, "PRO", RGBA(220, 230, 250), 4);

    draw_text(w->x + 92, w->y + 46, "macOS 27.2 Golden Gate", RGBA(242, 245, 255), 28);
    draw_text(w->x + 92, w->y + 64, "UnXNU Wasm64 + kwemu arm64e", RGBA(138, 150, 178), 28);
    draw_text(w->x + 92, w->y + 82, "Board: ", RGBA(138, 150, 178), 10);
    draw_text(w->x + 92 + 7 * 8, w->y + 82, g_sys_model, RGBA(52, 211, 153), 20);

    fill_rect(w->x + 20, w->y + 114, w->w - 40, 1, RGBA(44, 52, 76));
    draw_text(w->x + 20, w->y + 126, "ISA      : Apple arm64e (FEAT_PAuth)", RGBA(205, 214, 234), 38);
    draw_text(w->x + 20, w->y + 144, "MMU      : Dual Sv48 TTBR1+TTBR0 CoW", RGBA(205, 214, 234), 38);
    draw_text(w->x + 20, w->y + 162, "CommPage : ", RGBA(205, 214, 234), 12);
    draw_text(w->x + 20 + 11 * 8, w->y + 162, (const char *)0x0000000fffffc000ULL, RGBA(56, 189, 248), 15);

    /* Action button: Run PAC + CoW Security Audit */
    fill_rrect(w->x + 20, w->y + 190, w->w - 40, 32, 7, RGBA(28, 92, 138), 255);
    draw_text(w->x + 48, w->y + 200, "Run PAC + CoW Security Audit", RGBA(255, 255, 255), 32);
}

static void render_mon_win(const struct gui_win *w, int focused) {
    draw_window_chrome(w, focused);
    draw_text(w->x + 16, w->y + 38, "arm64e Instructions / Frame", RGBA(148, 160, 188), 32);

    /* Sparkline box */
    int gx = w->x + 16, gy = w->y + 56, gw = w->w - 32, gh = 76;
    fill_rrect(gx, gy, gw, gh, 6, RGBA(11, 14, 22), 255);
    stroke_rrect(gx, gy, gw, gh, RGBA(38, 46, 68));
    for (int i = 0; i < HIST_N; i++) {
        int bh = (int)g_icount_hist[i];
        int bx = gx + 6 + i * 6;
        if (bx + 4 < gx + gw - 4) {
            fill_rect(bx, gy + gh - 4 - bh, 4, bh, RGBA(56, 189, 248));
        }
    }

    char nb[24];
    draw_text(w->x + 16, w->y + 144, "Retired :", RGBA(148, 160, 188), 10);
    fmt_u64(g_stat_icount, nb);
    draw_text(w->x + 96, w->y + 144, nb, RGBA(238, 242, 252), 18);

    draw_text(w->x + 16, w->y + 164, "PAC Sign:", RGBA(148, 160, 188), 10);
    fmt_u64(g_stat_psign, nb);
    draw_text(w->x + 96, w->y + 164, nb, RGBA(52, 211, 153), 10);

    draw_text(w->x + 184, w->y + 164, "Auth:", RGBA(148, 160, 188), 6);
    fmt_u64(g_stat_pauth, nb);
    draw_text(w->x + 232, w->y + 164, nb, RGBA(52, 211, 153), 10);

    draw_text(w->x + 16, w->y + 184, "Sv48 CoW:", RGBA(148, 160, 188), 10);
    fmt_u64(g_stat_cow, nb);
    draw_text(w->x + 96, w->y + 184, nb, RGBA(251, 191, 36), 10);
    draw_text(w->x + 150, w->y + 184, "pages copied", RGBA(148, 160, 188), 14);
}

static const char CALC_KEYS[16] = {
    'C', 'N', '%', '/',
    '7', '8', '9', '*',
    '4', '5', '6', '-',
    '1', '2', '3', '+'
};

static void render_calc_win(const struct gui_win *w, int focused) {
    draw_window_chrome(w, focused);
    /* Display */
    fill_rrect(w->x + 14, w->y + 38, w->w - 28, 44, 6, RGBA(10, 12, 18), 255);
    char disp[24];
    int dl = fmt_i64(g_calc_cur, disp);
    draw_text(w->x + w->w - 22 - dl * 8, w->y + 54, disp, RGBA(245, 248, 255), 20);

    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            char k = CALC_KEYS[r * 4 + c];
            int bx = w->x + 14 + c * 52;
            int by = w->y + 92 + r * 40;
            uint32_t bg = (c == 3) ? RGBA(234, 138, 36) : (r == 0 ? RGBA(56, 62, 82) : RGBA(36, 42, 60));
            fill_rrect(bx, by, 46, 34, 6, bg, 255);
            char lbl[4] = { k == 'N' ? '~' : k, '\0', 0, 0 };
            draw_text(bx + 19, by + 11, lbl, RGBA(255, 255, 255), 2);
        }
    }
    /* Bottom row: 0 and = */
    fill_rrect(w->x + 14, w->y + 252, 98, 34, 6, RGBA(36, 42, 60), 255);
    draw_text(w->x + 58, w->y + 263, "0", RGBA(255, 255, 255), 1);
    fill_rrect(w->x + 118, w->y + 252, 98, 34, 6, RGBA(56, 189, 248), 255);
    draw_text(w->x + 163, w->y + 263, "=", RGBA(10, 14, 22), 1);
}

/* ---- Top Menu Bar, Bottom Dock & Cursor ----------------------------------- */
static const char *DOCK_LABELS[6] = { "Terminal", "About", "Monitor", "Calc", "PAC Audit", "TTY Shell" };
static const uint32_t DOCK_COLORS[6] = {
    RGBA(30, 41, 59), RGBA(37, 99, 235), RGBA(16, 185, 129),
    RGBA(234, 138, 36), RGBA(139, 92, 246), RGBA(220, 68, 68)
};

static void render_menubar_and_dock(void) {
    /* Menu bar */
    fill_rect_alpha(0, 0, W, 26, RGBA(12, 15, 24), 215);
    fill_rect(0, 26, W, 1, RGBA(46, 54, 78));
    fill_circle(16, 13, 5, RGBA(56, 189, 248));
    draw_text(28, 7, "UnXNU", RGBA(255, 255, 255), 6);

    int top_id = g_zorder[NWINS - 1];
    const char *app = top_id == WIN_TERM ? "Terminal" : top_id == WIN_ABOUT ? "System Info" :
                      top_id == WIN_MON  ? "Activity Monitor" : "Calculator";
    draw_text(84, 7, app, RGBA(120, 210, 255), 20);
    draw_text(228, 7, "File  Edit  View  Window  Help", RGBA(175, 184, 206), 32);

    /* Right status: model + UTC HH:MM:SS */
    int sec = sys_gettimeofday_sec();
    int hh = (sec / 3600) % 24, mm = (sec / 60) % 60, ss = sec % 60;
    char clk[32];
    clk[0] = (char)('0' + hh / 10); clk[1] = (char)('0' + hh % 10); clk[2] = ':';
    clk[3] = (char)('0' + mm / 10); clk[4] = (char)('0' + mm % 10); clk[5] = ':';
    clk[6] = (char)('0' + ss / 10); clk[7] = (char)('0' + ss % 10); clk[8] = '\0';
    draw_text(W - 220, 7, g_sys_model, RGBA(52, 211, 153), 16);
    draw_text(W - 82, 7, clk, RGBA(232, 236, 246), 8);

    /* Bottom Dock */
    int dw = 548, dh = 48, dx = (W - dw) / 2, dy = H - 56;
    fill_rrect(dx, dy, dw, dh, 14, RGBA(18, 22, 34), 215);
    stroke_rrect(dx, dy, dw, dh, RGBA(64, 76, 110));

    for (int i = 0; i < 6; i++) {
        int ix = dx + 12 + i * 88;
        int iy = dy + 7;
        fill_rrect(ix, iy, 80, 34, 8, DOCK_COLORS[i], 235);
        int ll = (int)d_strlen(DOCK_LABELS[i]);
        draw_text(ix + (80 - ll * 8) / 2, iy + 11, DOCK_LABELS[i], RGBA(255, 255, 255), 10);
        if (i < 4 && g_wins[i].visible) {
            fill_circle(ix + 40, dy + dh - 3, 2, RGBA(255, 255, 255));
        }
    }
}

static const uint16_t CURSOR_MASK[14] = {
    0x8000, 0xc000, 0xe000, 0xf000, 0xf800, 0xfc00, 0xfe00,
    0xff00, 0xff80, 0xfc00, 0xdc00, 0x8e00, 0x0e00, 0x0600
};

static void draw_cursor(int mx, int my) {
    for (int r = 0; r < 14; r++) {
        uint16_t bits = CURSOR_MASK[r];
        for (int c = 0; c < 11; c++) {
            if (bits & (0x8000U >> c)) {
                int edge = (c == 0 || r == 0 || !(bits & (0x8000U >> (c + 1))));
                put_px(mx + c, my + r, edge ? RGBA(15, 20, 30) : RGBA(255, 255, 255));
            }
        }
    }
}

/* ---- Hit Testing & Mouse Click Handling ----------------------------------- */
static int g_want_exit_tty = 0;

static void handle_mouse_down(int mx, int my) {
    /* 1. Check Dock click first */
    int dw = 548, dh = 48, dx = (W - dw) / 2, dy = H - 56;
    if (mx >= dx && mx < dx + dw && my >= dy && my < dy + dh) {
        int slot = (mx - (dx + 12)) / 88;
        if (slot >= 0 && slot < 4) {
            focus_win(slot);
        } else if (slot == 4) {
            focus_win(WIN_TERM);
            term_spawn_cmd("pactest");
        } else if (slot == 5) {
            g_want_exit_tty = 1;
        }
        return;
    }

    /* 2. Check windows front-to-back */
    for (int zi = NWINS - 1; zi >= 0; zi--) {
        int id = g_zorder[zi];
        struct gui_win *w = &g_wins[id];
        if (!w->visible) continue;
        if (mx >= w->x && mx < w->x + w->w && my >= w->y && my < w->y + w->h) {
            focus_win(id);
            /* Red close traffic light */
            if (my < w->y + 28 && mx >= w->x + 8 && mx <= w->x + 24) {
                w->visible = 0;
                return;
            }
            /* Title bar drag */
            if (my < w->y + 28) {
                g_dragging_win = id;
                g_drag_dx = mx - w->x;
                g_drag_dy = my - w->y;
                return;
            }
            /* Window-specific interior controls */
            if (id == WIN_TERM && my >= w->y + 31 && my <= w->y + 53) {
                int cx = w->x + 10;
                for (int i = 0; i < 5; i++) {
                    int bw = (int)d_strlen(TERM_CHIPS[i]) * 8 + 14;
                    if (mx >= cx && mx <= cx + bw) {
                        term_spawn_cmd(TERM_CHIPS[i]);
                        return;
                    }
                    cx += bw + 6;
                }
            } else if (id == WIN_ABOUT && mx >= w->x + 20 && mx <= w->x + w->w - 20 &&
                       my >= w->y + 190 && my <= w->y + 222) {
                focus_win(WIN_TERM);
                term_spawn_cmd("pactest");
                return;
            } else if (id == WIN_CALC) {
                for (int r = 0; r < 4; r++) {
                    for (int c = 0; c < 4; c++) {
                        int bx = w->x + 14 + c * 52, by = w->y + 92 + r * 40;
                        if (mx >= bx && mx < bx + 46 && my >= by && my < by + 34) {
                            calc_press(CALC_KEYS[r * 4 + c]);
                            return;
                        }
                    }
                }
                if (my >= w->y + 252 && my < w->y + 286) {
                    if (mx >= w->x + 14 && mx < w->x + 112) calc_press('0');
                    else if (mx >= w->x + 118 && mx < w->x + 216) calc_press('=');
                }
            }
            return;
        }
    }
}

static void handle_ascii_key(char ch) {
    int top_id = g_zorder[NWINS - 1];
    if (top_id == WIN_CALC && g_wins[WIN_CALC].visible) {
        if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '*' || ch == '/' || ch == '=' || ch == 'C')
            calc_press(ch);
        else if (ch == '\n' || ch == '\r') calc_press('=');
        else if (ch == 'c') calc_press('C');
        return;
    }
    focus_win(WIN_TERM);
    if (g_child_pid > 0) return;
    if (ch == '\n' || ch == '\r') {
        g_term_cmd[g_term_cmd_len] = '\0';
        if (g_term_cmd_len > 0) {
            char copy[64];
            d_strcpy(copy, g_term_cmd);
            g_term_cmd_len = 0;
            g_term_cmd[0] = '\0';
            term_spawn_cmd(copy);
        }
    } else if (ch == 0x7f || ch == '\b') {
        if (g_term_cmd_len > 0) g_term_cmd[--g_term_cmd_len] = '\0';
    } else if (ch >= 32 && ch <= 126 && g_term_cmd_len < 58) {
        g_term_cmd[g_term_cmd_len++] = ch;
        g_term_cmd[g_term_cmd_len] = '\0';
    }
}

static void composite_frame(int mx, int my) {
    /* 1. Copy cached dusk wallpaper */
    d_memcpy(g_back, g_wall, W * H * 4);

    /* 2. Draw visible windows in Z-order */
    for (int zi = 0; zi < NWINS; zi++) {
        int id = g_zorder[zi];
        if (!g_wins[id].visible) continue;
        int is_top = (zi == NWINS - 1);
        if (id == WIN_TERM) render_term_win(&g_wins[id], is_top);
        else if (id == WIN_ABOUT) render_about_win(&g_wins[id], is_top);
        else if (id == WIN_MON) render_mon_win(&g_wins[id], is_top);
        else if (id == WIN_CALC) render_calc_win(&g_wins[id], is_top);
    }

    /* 3. Menu bar, Dock & Cursor */
    render_menubar_and_dock();
    draw_cursor(mx, my);

    /* 4. Present backbuffer into /dev/fb0 */
    d_memcpy(g_fb, g_back, W * H * 4);
}

int main(int argc, char **argv, char **envp) {
    (void)argc; (void)argv;
    g_saved_envp = envp;

    int fb_fd = sys_open("/dev/fb0", 2 /* O_RDWR */, 0);
    if (fb_fd < 0) {
        d_puts("WindowServer: cannot open /dev/fb0\n");
        return 1;
    }
    int in_fd = sys_open("/dev/input0", 0 /* O_RDONLY */, 0);

    g_fb = (uint32_t *)sys_mmap_shared(fb_fd, W * H * 4);
    g_back = (uint32_t *)sys_mmap_anon(W * H * 4);
    g_wall = (uint32_t *)sys_mmap_anon(W * H * 4);
    if (g_fb == (uint32_t *)-1 || g_back == (uint32_t *)-1 || g_wall == (uint32_t *)-1) {
        d_puts("WindowServer: mmap failed\n");
        return 1;
    }

    size_t ml = sizeof(g_sys_model);
    sys_sysctlbyname("hw.model", g_sys_model, &ml);
    size_t vl = sizeof(g_sys_ver);
    sys_sysctlbyname("kern.osproductversion", g_sys_ver, &vl);

    build_wallpaper();
    const char *welcome =
        "UnXNU Aqua WindowServer (arm64e Mach-O + Sv48 /dev/fb0)\n"
        "Click chips above, type commands, or drag windows!\n";
    term_append_str(welcome, d_strlen(welcome));
    /* Run initial uname -a inside GUI Terminal on launch */
    term_spawn_cmd("uname -a");

    d_puts("[WindowServer] Aqua Desktop Compositor online (960x600x32bpp RGBA, XnuInput evdev active)\r\n");

    int mx = W / 2, my = H / 2;
    int btn_down = 0;
    uint32_t tick = 0;

    while (!g_want_exit_tty) {
        int dirty = (tick == 0);

        /* Poll XnuInput evdev stream */
        if (in_fd >= 0) {
            struct xnu_input_event evs[32];
            int64_t bytes = sys_read(in_fd, evs, sizeof(evs));
            int count = (int)(bytes / 8);
            for (int i = 0; i < count; i++) {
                uint16_t t = evs[i].type, code = evs[i].code;
                int32_t val = evs[i].value;
                if (t == EV_ABS) {
                    if (code == ABS_X) { mx = (val * (W - 1)) / 32767; dirty = 1; }
                    else if (code == ABS_Y) { my = (val * (H - 1)) / 32767; dirty = 1; }
                    if (g_dragging_win >= 0 && btn_down) {
                        struct gui_win *dw = &g_wins[g_dragging_win];
                        dw->x = mx - g_drag_dx;
                        dw->y = my - g_drag_dy;
                        if (dw->y < 27) dw->y = 27;
                        if (dw->y > H - 84) dw->y = H - 84;
                    }
                } else if (t == EV_KEY) {
                    if (code == BTN_LEFT) {
                        if (val && !btn_down) {
                            btn_down = 1;
                            handle_mouse_down(mx, my);
                            dirty = 1;
                        } else if (!val) {
                            btn_down = 0;
                            g_dragging_win = -1;
                        }
                    } else if (code >= KEY_ASCII_BASE && val == 1) {
                        handle_ascii_key((char)(code - KEY_ASCII_BASE));
                        dirty = 1;
                    }
                }
            }
        }

        if (poll_child_output()) dirty = 1;

        if ((tick & 7) == 0) {
            sample_telemetry();
            dirty = 1;
        }

        if (dirty) {
            composite_frame(mx, my);
        }

        tick++;
        sys_vsync_wait(16);
    }

    if (sys_getpid() == 1) {
        char *sh_argv[2] = { "/bin/dsh", NULL };
        sys_execve("/bin/dsh", sh_argv, envp);
    }
    return 0;
}
