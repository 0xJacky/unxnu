// SPDX-License-Identifier: MIT
/*
 * unxnu_aqua_darwin.c — Real PureDarwin Dynamically-Linked Aqua Desktop Compositor (/usr/bin/unxnu-aqua)
 *
 * Links dynamically against PureDarwin's real:
 *   - /usr/lib/libSystem.B.dylib
 *   - /usr/lib/libIOKitCF.dylib
 *   - /usr/lib/libCoreFoundation.dylib
 *
 * Runs as a LaunchDaemon under real /sbin/launchd on Apple's xnu-12377 + 72 closed-source IPSW kexts (kc-apple.bin):
 *   1. Opens XnuDrm ('XNDR') via IOKit IOServiceOpen and maps XNU's 960x600x32bpp BGRA GOP scanout
 *      framebuffer (0x8055c4000) ZERO-COPY into EL0 user space via IOMemoryDescriptor!
 *   2. Walks Apple's live IORegistry (IORegistryCreateIterator on IOService plane) to inspect real
 *      closed-source IPSW kexts/services (IOMobileFramebufferLegacy/XnuDisplay, IOSurfaceRoot, APFS,
 *      AppleVPKeyStore, AppleCredentialManager, AppleImage4, AppleMobileFileIntegrity, IOHIDFamily).
 *   3. Spawns real /bin/zsh -c child processes inside the Aqua Terminal window via POSIX pipe+fork+execve!
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/wait.h>
#include <sys/sysctl.h>
#include <sys/mman.h>
#include <mach/mach.h>

/* Minimal IOKit / CoreFoundation C declarations matching libIOKitCF.dylib */
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef io_object_t io_iterator_t;
typedef io_object_t io_registry_entry_t;
typedef char io_name_t[128];
typedef uint32_t IOOptionBits;
typedef kern_return_t IOReturn;
typedef const void *CFDictionaryRef;
typedef void *CFMutableDictionaryRef;

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern io_object_t IOIteratorNext(io_iterator_t iterator);
extern kern_return_t IORegistryCreateIterator(mach_port_t mainPort, const io_name_t plane, IOOptionBits options, io_iterator_t *iterator);
extern kern_return_t IORegistryEntryGetName(io_registry_entry_t entry, io_name_t name);
extern bool IOObjectConformsTo(io_object_t object, const io_name_t className);
extern kern_return_t IOConnectCallScalarMethod(
    mach_port_t connection, uint32_t selector,
    const uint64_t *input, uint32_t inputCnt,
    uint64_t *output, uint32_t *outputCnt);

#define kIORegistryIterateRecursively 0x00000001U

#define W 960
#define H 600
/* XNU GOP scanout pixel format is BGRA8888 ("BBBBBBBBGGGGGGGGRRRRRRRR") */
#define BGRA(r, g, b) (0xFF000000U | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))

#define EV_SYN 0
#define EV_KEY 1
#define EV_REL 2
#define EV_ABS 3
#define ABS_X  0x00
#define ABS_Y  0x01
#define BTN_LEFT  0x110
#define KEY_ASCII_BASE 0x200

struct xnudrm_hdr {
    uint32_t magic;
    uint32_t op;
    uint32_t client;
    int32_t  status;
    uint64_t arg0, arg1;
    uint32_t payload_len;
    uint32_t pad;
};

struct input_ev {
    uint16_t type;
    uint16_t code;
    int32_t  value;
};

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

static volatile uint32_t *g_fb = NULL;
static uint32_t *g_back = NULL;
static uint32_t *g_wall = NULL;
static io_connect_t g_drm_conn = 0;

static inline void put_px(int x, int y, uint32_t c) {
    if ((unsigned)x < W && (unsigned)y < H) g_back[y * W + x] = c;
}

static inline uint32_t blend_bgra(uint32_t dst, uint32_t src, uint32_t alpha) {
    uint32_t ia = 256 - alpha;
    uint32_t b = (((dst & 0xff) * ia) + ((src & 0xff) * alpha)) >> 8;
    uint32_t g = ((((dst >> 8) & 0xff) * ia) + (((src >> 8) & 0xff) * alpha)) >> 8;
    uint32_t r = ((((dst >> 16) & 0xff) * ia) + (((src >> 16) & 0xff) * alpha)) >> 8;
    return BGRA(r, g, b);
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
        for (int px = x0; px < x1; px++) row[px] = blend_bgra(row[px], c, alpha);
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
            row[px] = alpha >= 256 ? c : blend_bgra(row[px], c, alpha);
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
        for (int col = 0; col < 8; col++) {
            if (bits & (0x80U >> col)) {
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

static void build_wallpaper(void) {
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int r = 12 + (y * 46) / H + ((W - x) * 22) / W;
            int g = 20 + (y * 32) / H + (x * 30) / W;
            int b = 52 + ((H - y) * 68) / H + (x * 26) / W;
            int dx1 = x - 220, dy1 = y - 460;
            int d1 = (dx1 * dx1 + dy1 * dy1) >> 10;
            if (d1 < 95) { r += (95 - d1) / 2; g += (95 - d1) / 4; }
            int dx2 = x - 760, dy2 = y - 120;
            int d2 = (dx2 * dx2 + dy2 * dy2) >> 10;
            if (d2 < 110) { g += (110 - d2) / 3; b += (110 - d2) / 2; }
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            g_wall[y * W + x] = BGRA(r, g, b);
        }
    }
}

/* ---- Live IORegistry Discovery of Apple Closed-Source IPSW Kexts ---------- */
struct ipsw_probe {
    const char *match_cls;
    const char *label;
    int         present;
};

static struct ipsw_probe g_probes[10] = {
    { "IOMobileFramebuffer",       "IOMobileFramebuffer (IPSW)", 0 },
    { "XnuDisplay",                "XnuDisplay 960x600@120Hz",   0 },
    { "IOSurfaceRoot",             "IOSurface.kext (IPSW)",      0 },
    { "AppleAPFSScheme",           "apfs.kext v3288.41 (IPSW)",  0 },
    { "AppleVPKeyStore",           "AppleVPKeyStore (IPSW)",     0 },
    { "AppleCredentialManager",    "AppleCredentialMgr (IPSW)",  0 },
    { "AppleImage4",               "AppleImage4.kext (IPSW)",    0 },
    { "AppleMobileFileIntegrity",  "AMFI + ASP Policy (IPSW)",   0 },
    { "IOHIDEventDriver",          "IOHIDFamily + XnuInput",     0 },
    { "XnuCpuMetalAccelerator",    "XnuCpuMetal + XnuDrm",       0 },
};
static int g_total_ioservices = 0;
static char g_kern_osrelease[64] = "25.5.0";
static char g_hw_model[64] = "MacBookAir10,1";
static int g_has_apfs_sysctl = 0;

static void scan_ioregistry_and_sysctls(void) {
    size_t sz = sizeof(g_kern_osrelease) - 1;
    sysctlbyname("kern.osrelease", g_kern_osrelease, &sz, NULL, 0);
    sz = sizeof(g_hw_model) - 1;
    sysctlbyname("hw.model", g_hw_model, &sz, NULL, 0);

    char dummy[64];
    sz = sizeof(dummy);
    if (sysctlbyname("vfs.generic.apfs.fusion_elevator_throttle", dummy, &sz, NULL, 0) == 0 ||
        sysctlbyname("vfs.generic.apfs.allocated", dummy, &sz, NULL, 0) == 0) {
        g_has_apfs_sysctl = 1;
        g_probes[3].present = 1;
    }

    io_iterator_t iter = 0;
    if (IORegistryCreateIterator(0, "IOService", kIORegistryIterateRecursively, &iter) == KERN_SUCCESS && iter) {
        io_object_t obj;
        int count = 0;
        while ((obj = IOIteratorNext(iter)) != 0) {
            count++;
            io_name_t name = {0};
            IORegistryEntryGetName(obj, name);
            for (int i = 0; i < 10; i++) {
                if (g_probes[i].present) continue;
                if (strstr(name, g_probes[i].match_cls) != NULL ||
                    IOObjectConformsTo(obj, g_probes[i].match_cls)) {
                    g_probes[i].present = 1;
                }
            }
            IOObjectRelease(obj);
        }
        IOObjectRelease(iter);
        g_total_ioservices = count;
    }
    /* Also check AppleVPKeyStore via IORegistry matching */
    for (int i = 0; i < 10; i++) {
        if (!g_probes[i].present) {
            io_service_t s = IOServiceGetMatchingService(0, IOServiceMatching(g_probes[i].match_cls));
            if (s) {
                g_probes[i].present = 1;
                IOObjectRelease(s);
            }
        }
    }
}

/* ---- Window Manager ------------------------------------------------------- */
enum { WIN_TERM = 0, WIN_IPSW = 1, WIN_CALC = 2, NWINS = 3 };

struct gui_win {
    int id;
    int visible;
    int x, y, w, h;
    const char *title;
};

static struct gui_win g_wins[NWINS] = {
    { WIN_TERM, 1,  28,  44, 536, 480, "PureDarwin /bin/zsh (Real XNU 12377 + dyld)" },
    { WIN_IPSW, 1, 578,  44, 358, 316, "Apple IPSW 26B123 IORegistry (LIVE)" },
    { WIN_CALC, 1, 578, 372, 232, 162, "Quick Calc" },
};
static int g_zorder[NWINS] = { WIN_CALC, WIN_IPSW, WIN_TERM };
static int g_dragging_win = -1, g_drag_dx = 0, g_drag_dy = 0;

static void focus_win(int id) {
    g_wins[id].visible = 1;
    int pos = -1;
    for (int i = 0; i < NWINS; i++) if (g_zorder[i] == id) { pos = i; break; }
    if (pos >= 0) {
        for (int i = pos; i < NWINS - 1; i++) g_zorder[i] = g_zorder[i + 1];
        g_zorder[NWINS - 1] = id;
    }
}

/* ---- Real /bin/zsh Subprocess Terminal ------------------------------------ */
#define TERM_LINES 26
#define TERM_COLS  63
static char g_term_buf[TERM_LINES][TERM_COLS + 1];
static int g_term_cur_row = 0, g_term_cur_col = 0;
static char g_term_cmd[64];
static int g_term_cmd_len = 0;
static pid_t g_child_pid = -1;
static int g_child_rfd = -1;

static void term_newline(void) {
    g_term_cur_col = 0;
    if (g_term_cur_row < TERM_LINES - 1) {
        g_term_cur_row++;
    } else {
        for (int r = 0; r < TERM_LINES - 1; r++) memcpy(g_term_buf[r], g_term_buf[r + 1], TERM_COLS + 1);
        memset(g_term_buf[TERM_LINES - 1], 0, TERM_COLS + 1);
    }
}

static void term_append_str(const char *s, size_t n) {
    int in_esc = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (in_esc) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '~') in_esc = 0;
            continue;
        }
        if (c == '\x1b') { in_esc = 1; continue; }
        if (c == '\r') continue;
        if (c == '\t') { c = ' '; }
        if (c == '\n') { term_newline(); continue; }
        if (g_term_cur_col >= TERM_COLS) term_newline();
        g_term_buf[g_term_cur_row][g_term_cur_col++] = c;
        g_term_buf[g_term_cur_row][g_term_cur_col] = '\0';
    }
}

static void term_clear(void) {
    memset(g_term_buf, 0, sizeof(g_term_buf));
    g_term_cur_row = 0;
    g_term_cur_col = 0;
}

static void term_spawn_zsh(const char *cmdline) {
    if (g_child_pid > 0) return;
    term_append_str("# ", 2);
    term_append_str(cmdline, strlen(cmdline));
    term_newline();

    if (strcmp(cmdline, "clear") == 0) {
        term_clear();
        return;
    }

    int pfd[2];
    if (pipe(pfd) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1);
        setenv("HOME", "/var/root", 1);
        setenv("TERM", "dumb", 1);
        execl("/bin/zsh", "zsh", "-c", cmdline, (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        close(pfd[1]);
        int fl = fcntl(pfd[0], F_GETFL, 0);
        fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
        g_child_pid = pid;
        g_child_rfd = pfd[0];
    } else {
        close(pfd[0]);
        close(pfd[1]);
    }
}

static int poll_child(void) {
    if (g_child_rfd < 0) return 0;
    int changed = 0;
    char buf[512];
    for (;;) {
        ssize_t n = read(g_child_rfd, buf, sizeof(buf));
        if (n > 0) {
            term_append_str(buf, (size_t)n);
            changed = 1;
        } else {
            break;
        }
    }
    int st = 0;
    pid_t w = waitpid(g_child_pid, &st, WNOHANG);
    if (w == g_child_pid || w < 0) {
        close(g_child_rfd);
        g_child_rfd = -1;
        g_child_pid = -1;
        changed = 1;
    }
    return changed;
}

/* ---- Compact Calculator --------------------------------------------------- */
static int64_t g_calc_val = 272;
static void calc_action(int idx) {
    if (idx == 0) g_calc_val += 1;
    else if (idx == 1) g_calc_val *= 2;
    else if (idx == 2) g_calc_val = 42;
    else if (idx == 3) g_calc_val = 0;
}

/* ---- Rendering ------------------------------------------------------------ */
static void draw_window_chrome(const struct gui_win *w, int is_focused) {
    fill_rrect(w->x + 6, w->y + 8, w->w, w->h, 10, BGRA(0, 0, 0), is_focused ? 125 : 80);
    fill_rrect(w->x, w->y, w->w, w->h, 10, BGRA(18, 22, 34), 240);
    fill_rrect(w->x, w->y, w->w, 28, 10, is_focused ? BGRA(34, 41, 60) : BGRA(25, 30, 44), 255);
    fill_rect(w->x, w->y + 20, w->w, 8, is_focused ? BGRA(34, 41, 60) : BGRA(25, 30, 44));
    fill_rect(w->x, w->y + 28, w->w, 1, BGRA(56, 66, 94));
    stroke_rrect(w->x, w->y, w->w, w->h, is_focused ? BGRA(82, 102, 148) : BGRA(48, 58, 82));

    fill_circle(w->x + 16, w->y + 14, 5, is_focused ? BGRA(255, 95, 86)  : BGRA(80, 85, 100));
    fill_circle(w->x + 34, w->y + 14, 5, is_focused ? BGRA(255, 189, 46) : BGRA(80, 85, 100));
    fill_circle(w->x + 52, w->y + 14, 5, is_focused ? BGRA(39, 201, 63)  : BGRA(80, 85, 100));

    int tlen = (int)strlen(w->title);
    int tx = w->x + (w->w - tlen * 8) / 2;
    if (tx < w->x + 66) tx = w->x + 66;
    draw_text(tx, w->y + 8, w->title, is_focused ? BGRA(235, 240, 252) : BGRA(150, 160, 184), 38);
}

static const char *TERM_CHIPS[5] = { "uname -a", "ls -la /", "launchctl list | head -n 10", "df -h", "clear" };
static const char *TERM_CHIP_LABELS[5] = { "uname -a", "ls -la /", "launchctl", "df -h", "clear" };

static void render_term_win(const struct gui_win *w, int focused) {
    draw_window_chrome(w, focused);
    fill_rect(w->x + 1, w->y + 29, w->w - 2, 26, BGRA(14, 17, 26));
    int cx = w->x + 10;
    for (int i = 0; i < 5; i++) {
        int bw = (int)strlen(TERM_CHIP_LABELS[i]) * 8 + 14;
        fill_rrect(cx, w->y + 33, bw, 18, 4, BGRA(32, 44, 68), 255);
        draw_text(cx + 7, w->y + 36, TERM_CHIP_LABELS[i], BGRA(110, 210, 255), 16);
        cx += bw + 6;
    }
    fill_rect(w->x + 1, w->y + 55, w->w - 2, 1, BGRA(40, 48, 70));

    fill_rect(w->x + 4, w->y + 56, w->w - 8, w->h - 84, BGRA(9, 11, 17));
    int ty = w->y + 62;
    for (int r = 0; r <= g_term_cur_row && r < TERM_LINES; r++) {
        uint32_t col = BGRA(218, 226, 242);
        if (g_term_buf[r][0] == '#') col = BGRA(74, 222, 128);
        draw_text(w->x + 10, ty + r * 15, g_term_buf[r], col, TERM_COLS);
    }

    int iy = w->y + w->h - 24;
    fill_rect(w->x + 4, iy - 4, w->w - 8, 24, BGRA(14, 18, 28));
    if (g_child_pid > 0) {
        draw_text(w->x + 10, iy + 2, "[Executing real PureDarwin /bin/zsh process...]", BGRA(251, 191, 36), 52);
    } else {
        draw_text(w->x + 10, iy + 2, "root@puredarwin# ", BGRA(52, 211, 153), 18);
        draw_text(w->x + 10 + 17 * 8, iy + 2, g_term_cmd, BGRA(242, 246, 255), 44);
        if (focused) fill_rect(w->x + 10 + (17 + g_term_cmd_len) * 8, iy + 1, 7, 13, BGRA(56, 189, 248));
    }
}

static void render_ipsw_win(const struct gui_win *w, int focused) {
    draw_window_chrome(w, focused);
    char sub[64];
    snprintf(sub, sizeof(sub), "Kernel %s | IOService nodes: %d", g_kern_osrelease, g_total_ioservices);
    draw_text(w->x + 14, w->y + 36, sub, BGRA(125, 211, 252), 42);
    fill_rect(w->x + 12, w->y + 52, w->w - 24, 1, BGRA(44, 54, 78));

    for (int i = 0; i < 10; i++) {
        int ry = w->y + 60 + i * 24;
        int ok = g_probes[i].present;
        fill_rrect(w->x + 14, ry, 44, 17, 4, ok ? BGRA(16, 118, 78) : BGRA(68, 52, 32), 255);
        draw_text(w->x + 20, ry + 3, ok ? "LIVE" : "STUB", BGRA(255, 255, 255), 4);
        draw_text(w->x + 66, ry + 3, g_probes[i].label, ok ? BGRA(226, 234, 248) : BGRA(148, 158, 180), 35);
    }
}

static void render_calc_win(const struct gui_win *w, int focused) {
    draw_window_chrome(w, focused);
    fill_rrect(w->x + 14, w->y + 38, w->w - 28, 38, 6, BGRA(10, 12, 18), 255);
    char disp[32];
    snprintf(disp, sizeof(disp), "%lld", (long long)g_calc_val);
    int dl = (int)strlen(disp);
    draw_text(w->x + w->w - 22 - dl * 8, w->y + 51, disp, BGRA(245, 248, 255), 22);

    static const char *btns[4] = { "+1", "x2", "42", "CLR" };
    for (int i = 0; i < 4; i++) {
        int bx = w->x + 14 + i * 52;
        int by = w->y + 88;
        fill_rrect(bx, by, 46, 32, 6, i == 3 ? BGRA(190, 62, 62) : BGRA(38, 92, 156), 255);
        int bl = (int)strlen(btns[i]);
        draw_text(bx + (46 - bl * 8) / 2, by + 10, btns[i], BGRA(255, 255, 255), 4);
    }
    draw_text(w->x + 14, w->y + 134, "Zero-Copy XnuDrm 0x8055c4000", BGRA(138, 150, 178), 26);
}

static void render_menubar_and_dock(void) {
    fill_rect_alpha(0, 0, W, 26, BGRA(10, 14, 24), 220);
    fill_rect(0, 26, W, 1, BGRA(52, 64, 92));
    fill_circle(16, 13, 5, BGRA(52, 211, 153));
    draw_text(28, 7, "Apple XNU 12377", BGRA(255, 255, 255), 16);
    draw_text(164, 7, "IPSW kc-apple.bin  Finder  IOKit  Terminal", BGRA(156, 198, 248), 44);

    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    char clk[32];
    snprintf(clk, sizeof(clk), "%02d:%02d:%02d UTC", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    draw_text(W - 244, 7, g_hw_model, BGRA(52, 211, 153), 16);
    draw_text(W - 106, 7, clk, BGRA(235, 240, 252), 12);

    int dw = 440, dh = 44, dx = (W - dw) / 2, dy = H - 50;
    fill_rrect(dx, dy, dw, dh, 12, BGRA(16, 20, 32), 220);
    stroke_rrect(dx, dy, dw, dh, BGRA(68, 82, 118));

    static const char *dlbls[4] = { "zsh Term", "IPSW Kexts", "Quick Calc", "Rescan IO" };
    static const uint32_t dcols[4] = { BGRA(30, 58, 95), BGRA(16, 135, 96), BGRA(217, 119, 6), BGRA(124, 58, 237) };
    for (int i = 0; i < 4; i++) {
        int ix = dx + 14 + i * 106;
        fill_rrect(ix, dy + 6, 94, 32, 8, dcols[i], 240);
        int ll = (int)strlen(dlbls[i]);
        draw_text(ix + (94 - ll * 8) / 2, dy + 16, dlbls[i], BGRA(255, 255, 255), 12);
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
                put_px(mx + c, my + r, edge ? BGRA(12, 16, 26) : BGRA(255, 255, 255));
            }
        }
    }
}

static void handle_mouse_down(int mx, int my) {
    int dw = 440, dh = 44, dx = (W - dw) / 2, dy = H - 50;
    if (mx >= dx && mx < dx + dw && my >= dy && my < dy + dh) {
        int slot = (mx - (dx + 14)) / 106;
        if (slot >= 0 && slot < 3) focus_win(slot);
        else if (slot == 3) { scan_ioregistry_and_sysctls(); focus_win(WIN_IPSW); }
        return;
    }

    for (int zi = NWINS - 1; zi >= 0; zi--) {
        int id = g_zorder[zi];
        struct gui_win *w = &g_wins[id];
        if (!w->visible) continue;
        if (mx >= w->x && mx < w->x + w->w && my >= w->y && my < w->y + w->h) {
            focus_win(id);
            if (my < w->y + 28 && mx >= w->x + 8 && mx <= w->x + 24) {
                w->visible = 0;
                return;
            }
            if (my < w->y + 28) {
                g_dragging_win = id;
                g_drag_dx = mx - w->x;
                g_drag_dy = my - w->y;
                return;
            }
            if (id == WIN_TERM && my >= w->y + 31 && my <= w->y + 53) {
                int cx = w->x + 10;
                for (int i = 0; i < 5; i++) {
                    int bw = (int)strlen(TERM_CHIP_LABELS[i]) * 8 + 14;
                    if (mx >= cx && mx <= cx + bw) {
                        term_spawn_zsh(TERM_CHIPS[i]);
                        return;
                    }
                    cx += bw + 6;
                }
            } else if (id == WIN_CALC && my >= w->y + 88 && my <= w->y + 120) {
                for (int i = 0; i < 4; i++) {
                    int bx = w->x + 14 + i * 52;
                    if (mx >= bx && mx < bx + 46) {
                        calc_action(i);
                        return;
                    }
                }
            }
            return;
        }
    }
}

static void handle_ascii_key(char ch) {
    focus_win(WIN_TERM);
    if (g_child_pid > 0) return;
    if (ch == '\n' || ch == '\r') {
        g_term_cmd[g_term_cmd_len] = '\0';
        if (g_term_cmd_len > 0) {
            char copy[64];
            strcpy(copy, g_term_cmd);
            g_term_cmd_len = 0;
            g_term_cmd[0] = '\0';
            term_spawn_zsh(copy);
        }
    } else if (ch == 0x7f || ch == '\b') {
        if (g_term_cmd_len > 0) g_term_cmd[--g_term_cmd_len] = '\0';
    } else if (ch >= 32 && ch <= 126 && g_term_cmd_len < 44) {
        g_term_cmd[g_term_cmd_len++] = ch;
        g_term_cmd[g_term_cmd_len] = '\0';
    }
}

static void composite_frame(int mx, int my) {
    memcpy(g_back, g_wall, W * H * 4);
    for (int zi = 0; zi < NWINS; zi++) {
        int id = g_zorder[zi];
        if (!g_wins[id].visible) continue;
        int top = (zi == NWINS - 1);
        if (id == WIN_TERM) render_term_win(&g_wins[id], top);
        else if (id == WIN_IPSW) render_ipsw_win(&g_wins[id], top);
        else if (id == WIN_CALC) render_calc_win(&g_wins[id], top);
    }
    render_menubar_and_dock();
    draw_cursor(mx, my);
    memcpy((void *)g_fb, g_back, W * H * 4);
}

static int poll_drm_events(struct input_ev *out_evs, int max_evs) {
    struct {
        struct xnudrm_hdr hdr;
        struct input_ev   evs[32];
    } msg;
    memset(&msg, 0, sizeof(msg));
    msg.hdr.magic = 0x4d52444eU; /* 'NDRM' */
    msg.hdr.op    = 3U;          /* XNUDRM_IOCTL */
    msg.hdr.arg0  = 0x554e5801ULL;

    uint64_t in_sc[4] = {
        (uint64_t)(uintptr_t)&msg.hdr,
        sizeof(msg.hdr),
        (uint64_t)(uintptr_t)&msg,
        sizeof(msg)
    };
    uint64_t out_len = 0;
    uint32_t out_cnt = 1;
    if (IOConnectCallScalarMethod(g_drm_conn, 0 /* doCall */, in_sc, 4, &out_len, &out_cnt) != KERN_SUCCESS)
        return 0;
    if (out_len <= sizeof(struct xnudrm_hdr)) return 0;
    int cnt = (int)((out_len - sizeof(struct xnudrm_hdr)) / sizeof(struct input_ev));
    if (cnt > max_evs) cnt = max_evs;
    if (cnt > 0) memcpy(out_evs, msg.evs, (size_t)cnt * sizeof(struct input_ev));
    return cnt;
}

int main(void) {
    /* Wait for XnuDrm IOService to register */
    io_service_t svc = 0;
    for (int tries = 0; tries < 50 && !svc; tries++) {
        svc = IOServiceGetMatchingService(0, IOServiceMatching("XnuDrm"));
        if (!svc) usleep(100000);
    }
    if (!svc) return 1;

    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0x584e4452U /* 'XNDR' */, &g_drm_conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || !g_drm_conn) return 2;

    uint64_t map_in[2]  = { 0xfb00ULL, (uint64_t)(W * H * 4) };
    uint64_t map_out[2] = { 0, 0 };
    uint32_t map_cnt    = 2;
    kr = IOConnectCallScalarMethod(g_drm_conn, 1 /* doMap */, map_in, 2, map_out, &map_cnt);
    if (kr != KERN_SUCCESS || !map_out[0]) return 3;

    g_fb   = (volatile uint32_t *)(uintptr_t)map_out[0];
    g_back = (uint32_t *)malloc(W * H * 4);
    g_wall = (uint32_t *)malloc(W * H * 4);
    if (!g_back || !g_wall) return 4;

    build_wallpaper();
    scan_ioregistry_and_sysctls();

    const char *banner =
        "Apple IPSW kc-apple.bin + PureDarwin Aqua Compositor\n"
        "Zero-Copy IOKit IOMemoryDescriptor GOP @ 960x600x32bpp\n";
    term_append_str(banner, strlen(banner));
    term_spawn_zsh("uname -a");

    int mx = W / 2, my = H / 2;
    int btn_down = 0;
    uint32_t tick = 0;

    for (;;) {
        int dirty = (tick == 0);
        struct input_ev evs[32];
        int n = poll_drm_events(evs, 32);
        for (int i = 0; i < n; i++) {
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
                    if (dw->y > H - 78) dw->y = H - 78;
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

        if (poll_child()) dirty = 1;
        if ((tick & 31U) == 0) dirty = 1; /* refresh clock once per ~1.2s */

        if (dirty) composite_frame(mx, my);

        tick++;
        usleep(dirty ? 16000 : 38000);
    }
    return 0;
}
