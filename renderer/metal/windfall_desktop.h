/* SPDX-License-Identifier: MIT
 * windfall_desktop.h - the renderer's WindowServer device for a host whose own Metal plug-in stays the default
 * (Pectin and Malum on the Pi). Included at the end of MalumAltraMetal.m.
 *
 * The host's plug-in calls addon_desktop_device() (include/addon_slot.h) when WindowServer asks it for a device, and carries on with its
 * own when that returns nil: the desktop is switched off, the renderer didn't start, or WindowServer keeps dying. */
#define WF_DESKTOP_ON "/Library/GPUBundles/windfall-desktop.on" /* installed by renderer/desktop/windfall-desktop */
#define WF_DESKTOP_STARTS "/private/tmp/windfall-ws-starts"
#define WF_DESKTOP_WAIT_NS 45000000000ull /* gfx-init and the renderer's start, on a boot */
#define WF_DESKTOP_AGAIN_NS 300000000000ull
#define WF_DESKTOP_TRIES 3u

static int wf_exists(const char *path) {
    int fd = open(path, 0 /* O_RDONLY */, 0);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

/* the renderer has made its files and reads requests */
static int wf_renderer_runs(void) {
    if (!wf_exists(MG_READY)) return 0;
    int fd = open(MG_REQ, 1 /* O_WRONLY */ | MG_NONBLOCK, 0); /* fails without a reader */
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

/* Too many starts, each within five minutes of the one before: WindowServer dies with this device. */
static int wf_keeps_dying(void) {
    struct {
        uint64_t at, n;
    } s = {0, 0};
    const uint64_t now = clock_gettime_nsec_np(MG_CLOCK_MONOTONIC);
    int fd = open(WF_DESKTOP_STARTS, 0 /* O_RDONLY */, 0);
    if (fd >= 0) {
        if (read(fd, &s, sizeof s) != (long)sizeof s) s.at = s.n = 0;
        close(fd);
    }
    if (now < s.at || now - s.at > WF_DESKTOP_AGAIN_NS) s.n = 0; /* also a file from before a reboot */
    s.at = now;
    s.n++;
    fd = open(WF_DESKTOP_STARTS, 0x0601 /* O_WRONLY | O_CREAT | O_TRUNC */, 0644);
    if (fd >= 0) {
        write(fd, &s, sizeof s);
        close(fd);
    }
    return s.n > WF_DESKTOP_TRIES;
}

__attribute__((visibility("default"))) id addon_desktop_device(mach_port_t port) {
    if (!wf_exists(WF_DESKTOP_ON)) {
        if (*__error() != 2 /* ENOENT */) ravyn_public_log("windfall: cannot read " WF_DESKTOP_ON);
        return nil;
    }
    if (wf_keeps_dying()) {
        ravyn_public_log("windfall: WindowServer started too often with the renderer; using the host's own device");
        return nil;
    }
    const uint64_t from = clock_gettime_nsec_np(MG_CLOCK_MONOTONIC);
    while (!wf_renderer_runs()) {
        if (clock_gettime_nsec_np(MG_CLOCK_MONOTONIC) - from > WF_DESKTOP_WAIT_NS) {
            ravyn_public_log("windfall: the renderer didn't start; using the host's own device");
            return nil;
        }
        poll(NULL, 0, 100);
    }
    char b[96];
    snprintf(b, sizeof b, "windfall: the renderer draws the desktop (waited %llu ms)",
             (unsigned long long)((clock_gettime_nsec_np(MG_CLOCK_MONOTONIC) - from) / 1000000u));
    ravyn_public_log(b);
    return [[RavynV3DMTLDevice alloc] initWithAcceleratorPort:port options:0];
}

/* The same for any other program that ADDON_APPS_LIST names: a renderer of its own on the card (MalumAppMetal.m) */
__attribute__((visibility("default"))) id addon_app_device(mach_port_t port) { return malum_app_device(port); }
