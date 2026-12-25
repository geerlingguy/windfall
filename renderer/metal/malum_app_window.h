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
static id app_drawable(mach_port_t accelerator) {
    if (!app_opengl()) return nil;
    mach_port_t client = 0;
    int rc = IOServiceOpen(accelerator, mach_task_self(), 7, &client);
    if (rc) return app_log("app: the kernel has no OpenGL windows: 0x%x", rc), nil;
    MalumAppDrawable *d = [[MalumAppDrawable alloc] init];
    d->_client = client;
    return d;
}
