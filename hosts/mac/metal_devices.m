/* SPDX-License-Identifier: MIT */
/*
 * Lists Windfall's card in a program's Metal on a stock Mac. Metal finds a GPU through its kernel driver, which a driver
 * extension isn't, so this library adds the device to what MTLCopyAllDevices returns:
 *   DYLD_INSERT_LIBRARIES=windfall-metal-devices.dylib PROGRAM       ("windfall-mac run" does it)
 * WINDFALL_DEFAULT_DEVICE=1 also makes it the system default device. macOS ignores the variable for its own programs
 * and for apps signed with the hardened runtime.
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <pthread.h>
#include "windfall_service.h"

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static __thread bool tStarting; /* the device's own start must see Metal's list, not this one */
static id<MTLDevice> gDevice;
static bool gTried;

static id<MTLDevice> start_device(void) {
    Dl_info self;
    if (!dladdr((const void *)&start_device, &self)) return nil;
    NSString *here = @(self.dli_fname).stringByResolvingSymlinksInPath.stringByDeletingLastPathComponent;
    NSBundle *bundle = [NSBundle bundleWithPath:[here stringByAppendingPathComponent:@"WindfallMetal.bundle"]];
    NSError *err = nil;
    if (!bundle || ![bundle loadAndReturnError:&err]) {
        fprintf(stderr, "windfall: could not load WindfallMetal.bundle beside %s: %s\n", self.dli_fname,
                err ? err.localizedDescription.UTF8String : "it is not there");
        return nil;
    }
    Class cls = NSClassFromString(@"WindfallDevice");
    const io_service_t service = wf_find_accelerator();
    if (!cls || !service) {
        fprintf(stderr, "windfall: no card has the driver\n");
        return nil;
    }
    id<MTLDevice> dev = ((id (*)(id, SEL, io_service_t))objc_msgSend)([cls alloc], @selector(initWithAcceleratorPort:), service);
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
            gDevice = start_device();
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
    if (!dev || [all containsObject:dev]) return all;
    if (!all) return @[ dev ];
    return card_is_default() ? [@[ dev ] arrayByAddingObjectsFromArray:all] : [all arrayByAddingObject:dev];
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
