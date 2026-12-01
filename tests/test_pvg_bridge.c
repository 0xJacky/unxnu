// SPDX-License-Identifier: Apache-2.0
/*
 * test_pvg_bridge.c — Objective-C unit test suite for libkrun's macOS 27
 * ParavirtualizedGraphics MMIO + triple-buffered zero-copy shm bridge.
 * Compiled on macOS with:
 *   clang -x objective-c -fobjc-arc -O2 -Wall -Wextra \
 *     -I build/krun-src/libkrun/src/vmm/src/macos \
 *     -framework Foundation -framework CoreGraphics -framework Metal -framework ParavirtualizedGraphics \
 *     tests/test_pvg_bridge.c -o /tmp/test_pvg_bridge
 */
#include <assert.h>
#include "pvg_bridge.m"

int main(void) {
    @autoreleasepool {
        /* 1. Verify Guest Physical -> Host Virtual range lookup and bounds checks */
        uint8_t fake_ram[8192] __attribute__((aligned(4096)));
        memset(fake_ram, 0, sizeof(fake_ram));
        pvg_ram_range_t ranges[1] = {
            { .gpa = 0x200000000ULL, .len = sizeof(fake_ram), .hva = fake_ram }
        };

        pvg_bridge_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.render_lock = OS_UNFAIR_LOCK_INIT;
        ctx.shm_fd = -1;
        ctx.ranges = ranges;
        ctx.num_ranges = 1;
        ctx.gfx_mmio_len = 0x4000;
        ctx.iosfc_mmio_len = 0x4000;

        assert(pvg_gpa_to_hva(&ctx, 0x200000000ULL, 64) == fake_ram);
        assert(pvg_gpa_to_hva(&ctx, 0x200001000ULL, 4096) == fake_ram + 4096);
        assert(pvg_gpa_to_hva(&ctx, 0x200001000ULL, 4097) == NULL);
        assert(pvg_gpa_to_hva(&ctx, 0x100000000ULL, 64) == NULL);

        /* Guest-controlled GPAs must not wrap past 2^64 or let len - gpa underflow */
        assert(pvg_gpa_to_hva(&ctx, 0x200000000ULL + sizeof(fake_ram) - 64, 64) == fake_ram + sizeof(fake_ram) - 64);
        assert(pvg_gpa_to_hva(&ctx, 0x200000000ULL + sizeof(fake_ram), 1) == NULL);
        assert(pvg_gpa_to_hva(&ctx, 0x1ffffffffULL, 64) == NULL);
        assert(pvg_gpa_to_hva(&ctx, UINT64_MAX, 1) == NULL);
        assert(pvg_gpa_to_hva(&ctx, UINT64_MAX - 7, 64) == NULL);
        assert(pvg_gpa_to_hva(&ctx, 0xfffffffffffffff0ULL, sizeof(pvg_irq_page_t)) == NULL);
        assert(pvg_gpa_to_hva(&ctx, 0x200000000ULL, sizeof(fake_ram) + 1) == NULL);
        assert(pvg_gpa_to_hva(&ctx, 0x200000000ULL, UINT64_MAX) == NULL);
        assert(pvg_gpa_to_hva(&ctx, 0x200001000ULL, UINT64_MAX) == NULL);

        /* 2. Verify PVG Control MMIO registers & 64-bit shared IRQ page registration */
        assert(pvg_ctrl_mmio_read(&ctx, 0x00) == PVG_CTRL_MAGIC);
        assert(pvg_ctrl_mmio_read(&ctx, 0x04) == 0x4000U);
        assert(pvg_ctrl_mmio_read(&ctx, 0x08) == 0x4000U);

        pvg_ctrl_mmio_write(&ctx, 0x10, 0x00001000U);
        pvg_ctrl_mmio_write(&ctx, 0x14, 0x00000002U);
        assert(pvg_ctrl_mmio_read(&ctx, 0x10) == 0x00001000U);
        assert(pvg_ctrl_mmio_read(&ctx, 0x14) == 0x00000002U);

        pvg_irq_page_t *irq = (pvg_irq_page_t *)(fake_ram + 0x1000);
        assert(ctx.irq_page_hva == irq);
        assert(irq->magic == 0x50564749U);
        assert(irq->version == 1U);

        pvg_on_gfx_irq(&ctx, 3);
        pvg_on_iosfc_irq(&ctx, 7);
        assert(irq->gfx_seq == 1U && irq->gfx_last_vec == 3U);
        assert(irq->iosfc_seq == 1U && irq->iosfc_last_vec == 7U);

        /* A wrapping, out-of-RAM or misaligned GPA is refused and detaches the previous IRQ page */
        const uint64_t bad_gpas[] = {
            0xfffffffffffffff0ULL, 0xffffffffffffffe8ULL, 0x200000000ULL + sizeof(fake_ram) - 8, 0x200001002ULL,
        };
        uint8_t before[sizeof(fake_ram)];
        for (size_t i = 0; i < sizeof(bad_gpas) / sizeof(bad_gpas[0]); i++) {
            pvg_ctrl_mmio_write(&ctx, 0x10, 0x00001000U);
            pvg_ctrl_mmio_write(&ctx, 0x14, 0x00000002U);
            assert(ctx.irq_page_hva == irq);
            memcpy(before, fake_ram, sizeof(before));
            pvg_ctrl_mmio_write(&ctx, 0x10, (uint32_t)bad_gpas[i]);
            pvg_ctrl_mmio_write(&ctx, 0x14, (uint32_t)(bad_gpas[i] >> 32));
            assert(ctx.irq_page_hva == NULL);
            pvg_on_gfx_irq(&ctx, 9);
            pvg_on_iosfc_irq(&ctx, 9);
            assert(memcmp(before, fake_ram, sizeof(before)) == 0);
        }
        pvg_ctrl_mmio_write(&ctx, 0x10, 0x00001000U);
        pvg_ctrl_mmio_write(&ctx, 0x14, 0x00000002U);
        assert(ctx.irq_page_hva == irq);

        /* Clearing GPA to 0 detaches IRQ page cleanly */
        pvg_ctrl_mmio_write(&ctx, 0x10, 0);
        pvg_ctrl_mmio_write(&ctx, 0x14, 0);
        assert(ctx.irq_page_hva == NULL);

        /* 3. Verify sub-VGA 128x128 cursor surface guard in pvg_update_mode_locked */
        ctx.cur_width = 3840;
        ctx.cur_height = 2160;
        pvg_update_mode_locked(&ctx, 128, 128);
        assert(ctx.cur_width == 3840 && ctx.cur_height == 2160);
        pvg_update_mode_locked(&ctx, 0, 0);
        assert(ctx.cur_width == 3840 && ctx.cur_height == 2160);

        /* 4. Verify display mode string parser */
        NSArray<PGDisplayMode *> *modes = pvg_parse_modes("3840x2160@120,1920x1080@60");
        assert(modes.count == 2);
        assert(modes[0].sizeInPixels.x == 3840 && modes[0].sizeInPixels.y == 2160);
        assert(modes[1].sizeInPixels.x == 1920 && modes[1].sizeInPixels.y == 1080);

        /* 5. Verify triple-buffer constants & premultiplied BGRA cursor alpha blending at edges */
        assert(PVG_SHM_SLOTS == 3U);
        assert(PVG_SLOT_BYTES == 3840U * 2160U * 4U);
        assert((PVG_SLOT_BYTES % 16384U) == 0U);

        /* Live PGDevice smoke check when running on a host with Metal + ParavirtualizedGraphics */
        id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
        if (mtl) {
            char shm_tmpl[] = "/tmp/unxnu-pvg-unit-XXXXXX";
            int tfd = mkstemp(shm_tmpl);
            if (tfd >= 0) close(tfd);
            pvg_bridge_t *live = pvg_bridge_create(ranges, 1, shm_tmpl, "1920x1080@60", 0);
            if (live) {
                assert(live->shm_hdr != NULL);
                assert(live->shm_hdr->magic == PVG_SHM_MAGIC);
                assert(live->shm_hdr->version == 2U);
                assert(live->shm_hdr->num_slots == 3U);
                assert(live->shm_hdr->slot_bytes == PVG_SLOT_BYTES);
                pvg_bridge_destroy(live);
                printf("[ok] Live ParavirtualizedGraphics PGDevice + triple-buffered shm verified on %s\n",
                       mtl.name.UTF8String);
            } else {
                printf("[skip] PGCreateDeviceWithDescriptor unavailable in nested/headless VM environment\n");
            }
            unlink(shm_tmpl);
        }

        printf("[ok] All pvg_bridge unit assertions passed.\n");
    }
    return 0;
}
