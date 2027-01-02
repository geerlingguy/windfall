/*
 * SPDX-License-Identifier: MIT
 * A window's surface for OpenGL (-newGLDrawable): the front and back buffers that the kernel makes for a window.
 * The kernel side is IOGPUFamily's user client type 7; the methods and the two structures were read from macOS'
 * binaries (IOGPU.framework and the kernel). Needs a host whose accelerator passes that type on; only such a host names
 * the OpenGL layer in IOGLBundleName, and only the OpenGL layer gets a drawable. Included by MalumAppMetal.m.
 */
extern int IOServiceOpen(mach_port_t service, mach_port_t task, uint32_t type, mach_port_t *client);
extern int IOServiceClose(mach_port_t client);
extern int IOConnectCallMethod(mach_port_t client, uint32_t selector, const uint64_t *in, uint32_t nin, const void *ins,
                               size_t insSize, uint64_t *out, uint32_t *nout, void *outs, size_t *outsSize);
extern void *IOSurfaceLookupFromMachPort(mach_port_t port);
extern int mach_port_deallocate(mach_port_t task, mach_port_t name);

struct app_window_set { /* to method 1 */
    uint64_t mode;
    uint32_t surface, depth, face, level, isVolatile, fixedSource, scale, width, height, zero;
};
struct app_window_got { /* and back */
    uint64_t mode;
    uint32_t width, height, surfaceWidth, surfaceHeight;
    uint64_t rest[2];
};
_Static_assert(sizeof(struct app_window_set) == 0x30 && sizeof(struct app_window_got) == 0x28, "the kernel checks both sizes");

@interface MalumAppDrawable : NSObject {
@public
    mach_port_t _client;
    struct app_window_got _got;
}
@end
@implementation MalumAppDrawable
- (void)dealloc {
    if (_client) IOServiceClose(_client);
    [super dealloc];
}
- (NSUInteger)width { return _got.width; }
- (NSUInteger)height { return _got.height; }
- (NSUInteger)surfaceWidth { return _got.surfaceWidth; }
- (NSUInteger)surfaceHeight { return _got.surfaceHeight; }
- (NSUInteger)windowMode { return _got.mode; }
- (int)clearDrawable {
    const uint8_t zero[0x30] = {0};
    memset(&_got, 0, sizeof _got);
    return IOConnectCallMethod(_client, 0, NULL, 0, zero, sizeof zero, NULL, NULL, NULL, NULL);
}
- (int)setSwapInterval:(int)i limit:(int)l {
    const uint64_t in[2] = {(uint32_t)i, (uint32_t)l};
    return IOConnectCallMethod(_client, 3, in, 2, NULL, 0, NULL, NULL, NULL, NULL);
}
- (int)setSwapRectX:(uint32_t)x y:(uint32_t)y w:(uint32_t)w h:(uint32_t)h {
    const uint64_t in[4] = {x, y, w, h};
    return IOConnectCallMethod(_client, 2, in, 4, NULL, 0, NULL, NULL, NULL, NULL);
}
- (int)setDrawableSurface:(uint32_t)surface mode:(uint64_t)mode colorDepthMode:(uint32_t)depth face:(uint32_t)face
                    level:(uint32_t)level volatile:(uint32_t)isVolatile fixedSource:(uint32_t)fixedSource
             scaleOptions:(uint32_t)scale scaledWidth:(uint32_t)w scaledHeight:(uint32_t)h {
    const struct app_window_set in = {mode, surface, depth, face, level, isVolatile, fixedSource, scale, w, h, 0};
    struct app_window_got got;
    size_t n = sizeof got;
    memset(&got, 0, sizeof got);
    int rc = IOConnectCallMethod(_client, 1, NULL, 0, &in, sizeof in, NULL, NULL, &got, &n);
    _got = got; /* zero when it failed, as Apple's */
    if (rc) app_log("app: no window surface 0x%x for OpenGL: 0x%x", surface, rc);
    return rc;
}
- (void *)lookupIOSurfaceAtIndex:(NSUInteger)i {
    const uint64_t in = i;
    uint64_t port = 0;
    uint32_t n = 1;
    int rc = IOConnectCallMethod(_client, 5, &in, 1, NULL, 0, &port, &n, NULL, NULL);
    if (rc || !port) return app_log("app: no buffer %lu of an OpenGL window: 0x%x", i, rc), NULL;
    void *s = IOSurfaceLookupFromMachPort((mach_port_t)port); /* the caller's to release */
    mach_port_deallocate(mach_task_self(), (mach_port_t)port);
    return s;
}
@end
#ifdef WINDFALL_ADDON
/*
 * On the Pi 5, Pectin's kernel driver keeps the window's surface, and the buffers are made here. What its method takes was
 * read from Pectin (MIT): drivers/gpu/jobs.h and window_surface.cpp. In: the surface's number, a buffer (2: none), the
 * IOSurface to use for it or 0, a size to draw at or 0. Out: the surface's mode, its size, a port for the buffer or 0.
 */
enum { PI_WINDOW_SURFACE = 23, PI_WINDOW_BUFFERS = 2 };
struct app_pi_window { uint32_t mode, w, h, port; };
static mach_port_t gPiWindows; /* the connection for it */
static int app_pi_window(uint32_t surface, uint64_t buffer, uint32_t io, uint32_t size, struct app_pi_window *w) {
    const uint64_t in[4] = {surface, buffer, io, size};
    uint64_t out[3] = {0, 0, 0};
    uint32_t n = 3;
    const int rc = IOConnectCallMethod(gPiWindows, PI_WINDOW_SURFACE, in, 4, NULL, 0, out, &n, NULL, NULL);
    *w = (struct app_pi_window){(uint32_t)out[0], out[1] & 0xffff, out[1] >> 16 & 0xffff, (uint32_t)out[2]};
    return rc;
}
static void *app_pi_buffer(const struct app_pi_window *w) {
    /* color depths of a surface's mode, as in IOGPUFamily */
    static const struct { uint32_t depth, format, bytes; } kinds[] = {
        {3, '1555', 2}, {4, 'BGRA', 4}, {11, 'l64r', 8}, {12, 'RGhA', 8}, {13, 'RGfA', 16}, {15, 'l10r', 4}};
    static const char *const key[] = {"IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerElement", "IOSurfacePixelFormat"};
    for (unsigned k = 0; k < sizeof kinds / sizeof *kinds; k++) {
        if (kinds[k].depth != (w->mode & 15)) continue;
        const NSUInteger val[] = {w->w, w->h, kinds[k].bytes, kinds[k].format};
        id d = [objc_getClass("NSMutableDictionary") dictionary];
        for (int i = 0; i < 4; i++) [d setObject:[objc_getClass("NSNumber") numberWithUnsignedLong:val[i]] forKey:app_str(key[i])];
        return IOSurfaceCreate(d);
    }
    return app_log("app: no OpenGL window of mode 0x%x", w->mode), NULL;
}
@interface MalumAppPiDrawable : MalumAppDrawable { @public uint32_t _surface; } @end
@implementation MalumAppPiDrawable
- (int)clearDrawable { _surface = 0; memset(&_got, 0, sizeof _got); return 0; }
/* SkyLight shows the buffers through a layer, which waits for the display */
- (int)setSwapInterval:(int)i limit:(int)l { (void)i; (void)l; return 0; }
- (int)setSwapRectX:(uint32_t)x y:(uint32_t)y w:(uint32_t)w h:(uint32_t)h { (void)x; (void)y; (void)w; (void)h; return 0; }
- (int)setDrawableSurface:(uint32_t)surface mode:(uint64_t)mode colorDepthMode:(uint32_t)depth face:(uint32_t)face
                    level:(uint32_t)level volatile:(uint32_t)isVolatile fixedSource:(uint32_t)fixedSource
             scaleOptions:(uint32_t)scale scaledWidth:(uint32_t)w scaledHeight:(uint32_t)h {
    (void)mode; (void)face; (void)level; (void)isVolatile; (void)scale;
    if (!surface) return [self clearDrawable];
    struct app_pi_window now;
    const uint32_t size = fixedSource && w && h && w < 65536 && h < 65536 ? w | h << 16 : 0;
    const int rc = app_pi_window(surface, PI_WINDOW_BUFFERS, 0, size, &now);
    if (rc) return app_log("app: no window surface 0x%x for OpenGL: 0x%x", surface, rc), rc;
    if (depth != ~0u && depth != (now.mode & 15)) return (int)0xe00002bc; /* it asks for the surface's own, and then again */
    _surface = surface;
    _got.mode = now.mode;
    _got.width = _got.surfaceWidth = now.w, _got.height = _got.surfaceHeight = now.h;
    return 0;
}
- (void *)lookupIOSurfaceAtIndex:(NSUInteger)i { /* the caller's to release */
    struct app_pi_window now;
    if (!_surface || i >= PI_WINDOW_BUFFERS || app_pi_window(_surface, i, 0, 0, &now)) return NULL;
    if (!now.port) { /* not made yet */
        void *made = app_pi_buffer(&now);
        const int rc = made ? app_pi_window(_surface, i, IOSurfaceGetID(made), 0, &now) : -1;
        if (made) CFRelease(made);
        if (rc || !now.port) return app_log("app: no buffer %lu of an OpenGL window: 0x%x", i, rc), NULL;
    }
    void *s = IOSurfaceLookupFromMachPort((mach_port_t)now.port);
    mach_port_deallocate(mach_task_self(), (mach_port_t)now.port);
    if (s) app_window_buffer(IOSurfaceGetID(s)); /* its frames stay on the card */
    return s;
}
@end
/* whether that accelerator is Pectin's */
static int app_pi_windows(mach_port_t accelerator) {
    static AppLock lock;
    char name[64] = "";
    uint32_t size = sizeof name - 1;
    if (IORegistryEntryGetProperty(accelerator, "IOClass", name, &size) || !ravyn_has_prefix(name, "PectinV3DAccelerator")) return 0;
    os_unfair_lock_lock(&lock);
    const int rc = gPiWindows ? 0 : IOServiceOpen(accelerator, mach_task_self(), 0, &gPiWindows);
    os_unfair_lock_unlock(&lock);
    if (rc) app_log("app: no connection for OpenGL windows: 0x%x", rc);
    return !rc;
}
#endif
static id app_drawable(mach_port_t accelerator) {
    if (!app_opengl()) return nil;
#ifdef WINDFALL_ADDON
    if (app_pi_windows(accelerator)) return [[MalumAppPiDrawable alloc] init];
#endif
    mach_port_t client = 0;
    int rc = IOServiceOpen(accelerator, mach_task_self(), 7, &client);
    if (rc) return app_log("app: the kernel has no OpenGL windows: 0x%x", rc), nil;
    MalumAppDrawable *d = [[MalumAppDrawable alloc] init];
    d->_client = client;
    return d;
}
