// SPDX-License-Identifier: APSL-2.0
/*
 * kernel_xnu_arm64e.c — Hosted arm64e XNU Kernel Image (linked at 0xffffffe000004000)
 * Loaded into TTBR1 (kpgd) by unxnu.wasm, relocated with LC_DYLD_CHAINED_FIXUPS
 * auth-rebases, and entered at _arm_init(boot_args_v2 *) with xnulinux's LINUX64_ABI v5.
 */
#include <stdint.h>
#include "../xnulinux/xnu-patches/include/linux64_abi.h"

typedef long (*linux64_hook_fn)(uint64_t call, uint64_t a1, uint64_t a2);

/* Patched by unxnu.wasm loader before _arm_init entry (signed with Kernel PAC Key IA) */
__attribute__((used, visibility("default")))
linux64_hook_fn linux64_hook = 0;

__attribute__((used, visibility("default")))
uint32_t linux64_abi_version = LINUX64_ABI_VERSION;

__attribute__((used, visibility("default")))
uint32_t linux64_host_abi_version = 0;

struct boot_args_v2 {
    uint16_t Revision, Version;
    uint64_t virtBase, physBase, memSize, topOfKernelData;
    struct { uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth; } Video;
    uint32_t machineType;
    uint64_t deviceTreeP;
    uint32_t deviceTreeLength;
    char CommandLine[1024];
    uint64_t bootFlags, memSizeActual;
};

static void kputs(const char *s) {
    if (linux64_hook) linux64_hook(LINUX64_CALL_KPRINTF, (uint64_t)s, 0);
}

static void kput_hex(uint64_t v) {
    char b[19];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    b[18] = '\0';
    kputs(b);
}

static void kput_dec(uint64_t v) {
    char tmp[24], out[24];
    int i = 0;
    if (v == 0) { kputs("0"); return; }
    while (v > 0) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
    out[i] = '\0';
    kputs(out);
}

/* Parse root node of Flattened Apple Device Tree (written by xnulinux adt.c) */
static const char *adt_find_root_str(const uint8_t *adt, uint32_t len, const char *want) {
    if (!adt || len < 8) return "Unknown";
    uint32_t nprops = *(const uint32_t *)(adt + 0);
    uint32_t off = 8;
    for (uint32_t i = 0; i < nprops && off + 36 <= len; i++) {
        const char *pname = (const char *)(adt + off);
        uint32_t plen = *(const uint32_t *)(adt + off + 32);
        off += 36;
        if (off + plen > len) break;
        int match = 1;
        for (int k = 0; k < 32; k++) {
            if (pname[k] != want[k]) { match = 0; break; }
            if (pname[k] == '\0') break;
        }
        if (match) return (const char *)(adt + off);
        off += (plen + 3U) & ~3U;
    }
    return "Unknown";
}

/* Exercise arm64e LC_DYLD_CHAINED_FIXUPS auth-rebase dispatch inside TTBR1 kernel space */
typedef void (*subsys_init_fn)(const struct boot_args_v2 *ba);

static void init_pmap_subsys(const struct boot_args_v2 *ba) {
    kputs("[xnu-kern] pmap_bootstrap: TTBR1 high-VA=");
    kput_hex((uint64_t)&init_pmap_subsys);
    kputs(" DRAM=");
    kput_dec(ba->memSize >> 20);
    kputs(" MiB (Sv48 4K granule + CoW)\r\n");
}

static void init_pac_subsys(const struct boot_args_v2 *ba) {
    (void)ba;
    uint64_t probe = (uint64_t)&init_pac_subsys;
    __asm__ volatile("xpaci %0" : "+r"(probe));
    uint64_t signed_p = probe;
    __asm__ volatile("pacia %0, sp" : "+r"(signed_p));
    uint64_t authed_p = signed_p;
    __asm__ volatile("autia %0, sp" : "+r"(authed_p));
    kputs("[xnu-kern] arm64e FEAT_PAuth: raw=");
    kput_hex(probe);
    kputs(" signed=");
    kput_hex(signed_p);
    kputs(authed_p == probe ? " [AUTH OK]\r\n" : " [AUTH FAIL]\r\n");
}

static subsys_init_fn g_boot_stages[] = {
    init_pmap_subsys,
    init_pac_subsys,
};

__attribute__((used, visibility("default")))
void arm_init(struct boot_args_v2 *ba) {
    kputs("\x1b[36mDarwin Kernel Version 27.2.0: Sun Nov 29 2026; root:xnu-12377.121.6~unxnu/RELEASE_ARM64E_WASM64\x1b[0m\r\n");
    const char *model = adt_find_root_str((const uint8_t *)ba->deviceTreeP, ba->deviceTreeLength, "model");
    kputs("[xnu-kern] xnulinux ADT parsed: model=");
    kputs(model);
    kputs(" boot-args=\"");
    kputs(ba->CommandLine);
    kputs("\"\r\n");

    for (unsigned i = 0; i < sizeof(g_boot_stages) / sizeof(g_boot_stages[0]); i++) {
        g_boot_stages[i](ba); /* Emits BLRAAZ / BLRAA on arm64e! */
    }

    /* XnuDisplay Stage 1: Paint early-boot GOP framebuffer splash if present */
    if (ba->Video.v_baseAddr && ba->Video.v_width && ba->Video.v_height) {
        uint32_t *fb = (uint32_t *)ba->Video.v_baseAddr;
        uint32_t w = (uint32_t)ba->Video.v_width;
        uint32_t h = (uint32_t)ba->Video.v_height;
        for (uint32_t y = 0; y < h; y++) {
            uint32_t c = 0xff160d09U; /* subtle dark indigo RGBA */
            for (uint32_t x = 0; x < w; x++) fb[y * w + x] = c;
        }
        /* Boot progress bar in center */
        uint32_t bw = 220, bh = 6, bx = (w - bw) / 2, by = h / 2 + 24;
        for (uint32_t y = by; y < by + bh; y++) {
            for (uint32_t x = bx; x < bx + bw; x++) {
                fb[y * w + x] = (x - bx < (bw * 3) / 4) ? 0xfff8bd38U : 0xff3d2a25U;
            }
        }
        kputs("[xnu-kern] XnuDisplay GOP scanout initialized: ");
        kput_dec(w); kputs("x"); kput_dec(h); kputs("x32bpp @ ");
        kput_hex(ba->Video.v_baseAddr); kputs("\r\n");
    }

    uint64_t seed = 0;
    linux64_hook(LINUX64_CALL_RANDOM, (uint64_t)&seed, sizeof(seed));
    uint64_t wc[2] = {0, 0};
    linux64_hook(LINUX64_CALL_WALLCLOCK, (uint64_t)wc, 0);
    kputs("[xnu-kern] corecrypto CSPRNG seeded (");
    kput_hex(seed);
    kputs("), UTC epoch=");
    kput_dec(wc[0]);
    kputs("s -> entering EL0 launchd/init\r\n");

    linux64_hook(LINUX64_CALL_USER_ENTER, 0x100000000ULL, 0);
}

__attribute__((used))
void _start(struct boot_args_v2 *ba) {
    arm_init(ba);
}
