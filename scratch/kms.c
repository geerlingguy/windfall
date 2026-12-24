// SPDX-License-Identifier: MIT
// kms CARD WxH SECONDS: shows a gray linear picture at 60 Hz on the connected monitor, then lets the console have it back.
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#define P(x) ((uint64_t)(uintptr_t)(x))
int main(int c, char **v) {
    int fd = open(v[1], O_RDWR); unsigned w, h; if (c != 4 || fd < 0 || sscanf(v[2], "%ux%u", &w, &h) != 2) return 2;
    uint32_t conns[16], crtcs[16], encs[32], fbs[32];
    struct drm_mode_card_res r = {.connector_id_ptr = P(conns), .crtc_id_ptr = P(crtcs), .encoder_id_ptr = P(encs), .fb_id_ptr = P(fbs), .count_connectors = 16, .count_crtcs = 16, .count_encoders = 32, .count_fbs = 32};
    ioctl(fd, DRM_IOCTL_SET_MASTER, 0);
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &r)) return perror("resources"), 1;
    for (unsigned i = 0; i < r.count_connectors; ++i) {
        static struct drm_mode_modeinfo m[256]; uint32_t e[16], p[64]; uint64_t pv[64];
        struct drm_mode_get_connector k = {.connector_id = conns[i]};
        ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &k);
        if (k.connection != 1 || k.count_modes > 256) continue;
        k.modes_ptr = P(m), k.encoders_ptr = P(e), k.props_ptr = P(p), k.prop_values_ptr = P(pv);
        ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &k);
        for (unsigned j = 0; j < k.count_modes; ++j) {
            if (m[j].hdisplay != w || m[j].vdisplay != h || m[j].vrefresh != 60) continue;
            struct drm_mode_create_dumb d = {.width = w, .height = h, .bpp = 32};
            if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d)) return perror("buffer"), 1;
            struct drm_mode_map_dumb map = {.handle = d.handle}; ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map);
            void *px = mmap(0, d.size, PROT_WRITE, MAP_SHARED, fd, map.offset); if (px != MAP_FAILED) memset(px, 0x80, d.size);
            struct drm_mode_fb_cmd f = {.width = w, .height = h, .pitch = d.pitch, .bpp = 32, .depth = 24, .handle = d.handle};
            if (ioctl(fd, DRM_IOCTL_MODE_ADDFB, &f)) return perror("fb"), 1;
            struct drm_mode_crtc s = {.set_connectors_ptr = P(&conns[i]), .count_connectors = 1, .crtc_id = crtcs[0], .fb_id = f.fb_id, .mode_valid = 1, .mode = m[j]};
            if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &s)) return perror("setcrtc"), 1;
            printf("connector type %u-%u: %u %u %u %u %u %u %u %u %u flags %x, pitch %u\n", k.connector_type, k.connector_type_id, m[j].clock, m[j].hdisplay, m[j].hsync_start, m[j].hsync_end, m[j].htotal, m[j].vdisplay, m[j].vsync_start, m[j].vsync_end, m[j].vtotal, m[j].flags, d.pitch);
            fflush(stdout); sleep(atoi(v[3])); return 0;
        }
        printf("not listed; 60 Hz modes:"); for (unsigned j = 0; j < k.count_modes; ++j) if (m[j].vrefresh == 60) printf(" %ux%u@%u", m[j].hdisplay, m[j].vdisplay, m[j].clock); puts("");
    }
    return 1;
}
