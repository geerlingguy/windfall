/* SPDX-License-Identifier: MIT */
/* malum_vga.h - frames for a second screen the CPU fills (the Altra's BMC VGA). The card copies each frame to host
 * memory after WindowServer has its reply, and the kernel shows the newest one (windfall_abi.h, VGA), so nothing here
 * waits for the copy. Part of malum_gpud.c. */
#pragma once
unsigned ac_windfall_vga_alloc(uint64_t bytes); /* ac_windfall_drm.c */
int ac_windfall_vga_show(unsigned name, unsigned w, unsigned h, unsigned pitch, unsigned *held);

#define VGA_BUFFERS 3 /* one being read, one just given, one to write */
static struct {
    struct rwa_texture *t[VGA_BUFFERS];
    unsigned name[VGA_BUFFERS], w, h, pitch, held;
    int newest, off; /* off: this kernel has no VGA call, or it failed */
} vga = {.newest = -1};
static struct tex *vga_due; /* the frame just presented, not copied yet */

/* 1 when frames of e's size can go this way */
static int vga_setup(const struct tex *e) {
    char why[300] = "";
    if (vga.off) return 0;
    if (vga.t[0] && vga.w == e->w && vga.h == e->h) return 1;
    unsigned held;
    if (ac_windfall_vga_show(0, 0, 0, 0, &held)) { /* also ends the reading of the last mode's buffers */
        printf("VGA: the kernel takes no frames, so WindowServer gets copies\n");
        vga.off = 1;
        return 0;
    }
    if (vga.t[0]) {
        finish();
        for (int i = 0; i < VGA_BUFFERS; i++)
            if (vga.t[i]) rwa_texture_destroy(vga.t[i]);
        memset(vga.t, 0, sizeof vga.t);
        if (rwa_finish(dev, why, sizeof why)) printf("VGA: %s\n", why);
    }
    vga.w = e->w, vga.h = e->h, vga.pitch = (e->w * 4 + 255) & ~255u, vga.held = 0, vga.newest = -1;
    const unsigned step = (unsigned)(((uint64_t)vga.pitch * e->h + (1u << 20) - 1) >> 20); /* MiB */
    const unsigned at = ac_windfall_vga_alloc((uint64_t)step * VGA_BUFFERS << 20);
    struct rwa_texture_shape sh = {.pixel_format = 80, /* BGRA8Unorm, as the scanout buffers */
                                   .type = 2, .width = e->w, .height = e->h, .depth = 1, .array_length = 1,
                                   .mip_levels = 1, .sample_count = 1, .usage = 1 | 4};
    for (unsigned i = 0; i < VGA_BUFFERS; i++) {
        vga.name[i] = at + i * step;
        vga.t[i] = at ? rwa_texture_from_surface(dev, &sh, (int)vga.name[i], 0, vga.pitch, why, sizeof why) : NULL;
        if (!vga.t[i]) {
            printf("VGA: no buffers of %u MiB in host memory: %s\n", step, why);
            vga.off = 1;
            return 0;
        }
    }
    printf("VGA: the card copies %ux%u frames to host memory\n", e->w, e->h);
    return 1;
}

static void vga_send(struct tex *e) {
    char why[300] = "";
    int i = 0;
    while (i == vga.newest || vga.name[i] == vga.held) i++; /* the kernel may read those two */
    unsigned o[3] = {0, 0, 0}, sz[3] = {e->w, e->h, 1};
    if (rwa_texture_copy(e->t, 0, 0, o, sz, vga.t[i], 0, 0, o, why, sizeof why)) {
        printf("VGA: %s\n", why);
        return;
    }
    rwa_submit(dev);
    inflight = 1;
    if (ac_windfall_vga_show(vga.name[i], e->w, e->h, vga.pitch, &vga.held)) {
        printf("VGA: the kernel refused a frame\n");
        vga.off = 1;
        return;
    }
    vga.newest = i;
}
