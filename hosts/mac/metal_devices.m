/* SPDX-License-Identifier: MIT */
/*
 * Lists Windfall's card in one program's Metal on a stock Mac: this library adds the device to what MTLCopyAllDevices returns.
 * ("windfall-mac list on" puts it in the list of every app, through Metal itself.)
 *   DYLD_INSERT_LIBRARIES=windfall-metal-devices.dylib PROGRAM       ("windfall-mac run" does it)
 * WINDFALL_3D=1 adds the device that also draws instead (AddonDesktop.bundle, with the renderer that "windfall-mac draw"
 * starts); with WINDFALL_BOTH=1 too, the list has both, for a program that draws with one and computes with the other (Blender).
 * WINDFALL_DEFAULT_DEVICE=1 also makes it the system default device. macOS ignores the variable for its own programs;
 * with System Integrity Protection off, apps signed with the hardened runtime take it (Geekbench 7 does).
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include "windfall_service.h"

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static __thread bool tStarting; /* the device's own start must see Metal's list, not this one */
static id<MTLDevice> gDevice, gCompute; /* gCompute: only with WINDFALL_BOTH */
static bool gTried;

/* A window's surfaces are in Apple's compressed format while framebufferOnly is on, which only Apple's GPUs can use. */
static void (*gSetDevice)(CAMetalLayer *, SEL, id<MTLDevice>), (*gSetOnly)(CAMetalLayer *, SEL, BOOL);
static void set_only(CAMetalLayer *self, SEL sel, BOOL only) {
    gSetOnly(self, sel, only && (!gDevice || self.device != gDevice));
}
static void set_device(CAMetalLayer *self, SEL sel, id<MTLDevice> dev) {
    gSetDevice(self, sel, dev);
    if (dev && dev == gDevice) self.framebufferOnly = NO;
}
static void plain_surfaces(void) {
    gSetOnly = (void (*)(CAMetalLayer *, SEL, BOOL))method_setImplementation(
        class_getInstanceMethod([CAMetalLayer class], @selector(setFramebufferOnly:)), (IMP)set_only);
    gSetDevice = (void (*)(CAMetalLayer *, SEL, id<MTLDevice>))method_setImplementation(
        class_getInstanceMethod([CAMetalLayer class], @selector(setDevice:)), (IMP)set_device);
}

static bool is_plugin(id<MTLDevice> dev) { return !strcmp(object_getClassName(dev), "WindfallDevice"); }

typedef id (*AppDevice)(mach_port_t) NS_RETURNS_RETAINED;
/* an init takes over the object it is sent to, and returns one that the caller owns: without this ARC releases a refused one twice */
typedef id (*Init)(__attribute__((ns_consumed)) id, SEL, io_service_t) __attribute__((ns_returns_retained));

static id<MTLDevice> start_device(bool draws) {
    Dl_info self;
    if (!dladdr((const void *)&start_device, &self)) return nil;
    NSString *here = @(self.dli_fname).stringByResolvingSymlinksInPath.stringByDeletingLastPathComponent;
    const io_service_t service = wf_find_accelerator();
    if (!service) {
        fprintf(stderr, "windfall: no card has the driver\n");
        return nil;
    }
    if (draws) {
        NSString *path = [here stringByAppendingPathComponent:@"AddonDesktop.bundle/Contents/MacOS/AddonDesktop"];
        void *addon = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
        const AppDevice make = addon ? (AppDevice)dlsym(addon, "addon_app_device") : NULL;
        if (!make) fprintf(stderr, "windfall: no 3D here: %s\n", dlerror());
        id<MTLDevice> dev = make ? make(service) : nil; /* it keeps the port */
        if (make && !dev) fprintf(stderr, "windfall: the renderer doesn't answer (its log: /tmp/windfall-3d.log)\n");
        if (dev) plain_surfaces();
        return dev;
    }
    for (id<MTLDevice> listed in MTLCopyAllDevices()) /* "windfall-mac list on": a second one would be another client of the card */
        if (is_plugin(listed)) {
            IOObjectRelease(service);
            return listed;
        }
    NSBundle *bundle = [NSBundle bundleWithPath:[here stringByAppendingPathComponent:@"WindfallMetal.bundle"]];
    NSError *err = nil;
    if (!bundle || ![bundle loadAndReturnError:&err]) {
        fprintf(stderr, "windfall: could not load WindfallMetal.bundle beside %s: %s\n", self.dli_fname,
                err ? err.localizedDescription.UTF8String : "it is not there");
        return nil;
    }
    Class cls = NSClassFromString(@"WindfallDevice");
    if (!cls) return nil;
    id<MTLDevice> dev = ((Init)objc_msgSend)([cls alloc], @selector(initWithAcceleratorPort:), service);
    IOObjectRelease(service);
    if (!dev) fprintf(stderr, "windfall: the card is not started (windfall-mac start VBIOS)\n");
    return dev;
}

static id<MTLDevice> card(void) {
    if (tStarting) return nil;
    pthread_mutex_lock(&gLock);
    if (!gTried) {
        gTried = tStarting = true;
        @autoreleasepool {
            const bool draws = getenv("WINDFALL_3D");
            gDevice = start_device(draws);
            if (draws && gDevice && getenv("WINDFALL_BOTH")) gCompute = start_device(false);
        }
        tStarting = false;
    }
    pthread_mutex_unlock(&gLock);
    return gDevice;
}

static bool card_is_default(void) {
    const char *v = getenv("WINDFALL_DEFAULT_DEVICE");
    return v && atoi(v);
}

static NSArray<id<MTLDevice>> *with_card(NSArray<id<MTLDevice>> *all) {
    id<MTLDevice> dev = card();
    if (!dev) return all;
    NSMutableArray<id<MTLDevice>> *list = [NSMutableArray array];
    for (id<MTLDevice> other in all) /* the card once: with "draw", without the device that doesn't */
        if (other != dev && !is_plugin(other)) [list addObject:other];
    [list insertObject:dev atIndex:card_is_default() ? 0 : list.count];
    if (gCompute) [list addObject:gCompute];
    return list;
}

static NSArray<id<MTLDevice>> *copy_all_devices(void) NS_RETURNS_RETAINED {
    return with_card(MTLCopyAllDevices());
}

static NSArray<id<MTLDevice>> *copy_all_devices_with_observer(id<NSObject> __strong *observer,
                                                              MTLDeviceNotificationHandler handler) NS_RETURNS_RETAINED {
    return with_card(MTLCopyAllDevicesWithObserver(observer, handler));
}

static id<MTLDevice> create_default_device(void) NS_RETURNS_RETAINED {
    id<MTLDevice> dev = card_is_default() ? card() : nil;
    return dev ? dev : MTLCreateSystemDefaultDevice();
}

/* dyld gives every other image the first function for the second. */
__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void *ours, *metals;
} kInterpose[] = {
    {(const void *)copy_all_devices, (const void *)MTLCopyAllDevices},
    {(const void *)copy_all_devices_with_observer, (const void *)MTLCopyAllDevicesWithObserver},
    {(const void *)create_default_device, (const void *)MTLCreateSystemDefaultDevice},
};
