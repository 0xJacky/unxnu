// SPDX-License-Identifier: MIT
/*
 * fb_fast.c — 64x64 Dirty-Tile Encoder (UXF2, memcmp diff) & ARM64 NEON BGRA->RGBA Swizzler
 * Compiles inside the arm64 Linux VM as /opt/xnulinux/libfb_fast.so:
 *   gcc -O3 -mcpu=native -shared -fPIC scripts/fb_fast.c -o /opt/xnulinux/libfb_fast.so
 */
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define UNXNU_HAVE_NEON 1
#else
#define UNXNU_HAVE_NEON 0
#endif
#include <stddef.h>
#include <stdint.h>
#include <string.h>

uint64_t fb_hash_and_swizzle(const uint8_t *bgra, uint8_t *rgba, size_t npix, uint64_t prev_crc) {
    const uint64_t *w64 = (const uint64_t *)bgra;
    size_t nwords = npix >> 1;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < nwords; i += 4) {
        h ^= w64[i];
        h *= 0x100000001b3ULL;
    }
    if (h == 0) h = 1;
    if (h == prev_crc) return h;

    size_t i = 0;
#if UNXNU_HAVE_NEON
    uint8x16_t ff = vdupq_n_u8(0xff);
    for (; i + 16 <= npix; i += 16) {
        uint8x16x4_t px = vld4q_u8(bgra + i * 4);
        uint8x16_t tmp = px.val[0];
        px.val[0] = px.val[2];
        px.val[2] = tmp;
        px.val[3] = ff;
        vst4q_u8(rgba + i * 4, px);
    }
#endif
    for (; i < npix; i++) {
        rgba[i * 4 + 0] = bgra[i * 4 + 2];
        rgba[i * 4 + 1] = bgra[i * 4 + 1];
        rgba[i * 4 + 2] = bgra[i * 4 + 0];
        rgba[i * 4 + 3] = 0xff;
    }
    return h;
}

static inline void swizzle_row_neon(const uint8_t *src, uint8_t *dst, uint32_t tw) {
    uint32_t x = 0;
#if UNXNU_HAVE_NEON
    uint8x16_t ff = vdupq_n_u8(0xff);
    for (; x + 16 <= tw; x += 16) {
        uint8x16x4_t px = vld4q_u8(src + x * 4);
        uint8x16_t tmp = px.val[0];
        px.val[0] = px.val[2];
        px.val[2] = tmp;
        px.val[3] = ff;
        vst4q_u8(dst + x * 4, px);
    }
#endif
    for (; x < tw; x++) {
        dst[x * 4 + 0] = src[x * 4 + 2];
        dst[x * 4 + 1] = src[x * 4 + 1];
        dst[x * 4 + 2] = src[x * 4 + 0];
        dst[x * 4 + 3] = 0xff;
    }
}

size_t fb_encode_uxf2(const uint8_t *cur_bgra, uint8_t *prev_bgra, int has_prev,
                      uint32_t w, uint32_t h, uint8_t *out_uxf2) {
    const size_t stride = (size_t)w * 4;
    uint8_t *p = out_uxf2 + 16;
    uint32_t tile_count = 0;

    for (uint32_t ty = 0; ty < h; ty += 64) {
        uint32_t th = (h - ty < 64) ? (h - ty) : 64;
        for (uint32_t tx = 0; tx < w; tx += 64) {
            uint32_t tw = (w - tx < 64) ? (w - tx) : 64;
            const size_t row_bytes = (size_t)tw * 4;
            const size_t base_off = (size_t)ty * stride + (size_t)tx * 4;

            if (has_prev) {
                int dirty = 0;
                for (uint32_t r = 0; r < th; r++) {
                    const size_t roff = base_off + (size_t)r * stride;
                    if (memcmp(cur_bgra + roff, prev_bgra + roff, row_bytes) != 0) {
                        dirty = 1;
                        break;
                    }
                }
                if (!dirty) continue;
            }

            uint16_t hdr[4] = { (uint16_t)tx, (uint16_t)ty, (uint16_t)tw, (uint16_t)th };
            memcpy(p, hdr, 8);
            p += 8;

            for (uint32_t r = 0; r < th; r++) {
                const size_t roff = base_off + (size_t)r * stride;
                if (prev_bgra) memcpy(prev_bgra + roff, cur_bgra + roff, row_bytes);
                swizzle_row_neon(cur_bgra + roff, p, tw);
                p += row_bytes;
            }
            tile_count++;
        }
    }

    if (has_prev && tile_count == 0) {
        return 0;
    }

    memcpy(out_uxf2, "UXF2", 4);
    uint16_t wh[2] = { (uint16_t)w, (uint16_t)h };
    memcpy(out_uxf2 + 4, wh, 4);
    memcpy(out_uxf2 + 8, &tile_count, 4);
    uint32_t kf = has_prev ? 0u : 1u;
    memcpy(out_uxf2 + 12, &kf, 4);
    return (size_t)(p - out_uxf2);
}
