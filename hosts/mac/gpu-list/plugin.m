/* SPDX-License-Identifier: MIT */
/* A Metal device that is only a name: does Metal load it, and in which programs? */
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <mach-o/dyld.h>
#include <os/log.h>
#include <unistd.h>
@interface _MTLDevice : NSObject
@end
@interface GpuListDevice : _MTLDevice
@end
@implementation GpuListDevice {
    uint64_t _id;
    id _svc;
}
- (instancetype)initWithAcceleratorPort:(io_service_t)port { return [self initWithAcceleratorPort:port options:0]; }
- (instancetype)initWithAcceleratorPort:(io_service_t)port options:(uint64_t)opts {
    if (!(self = [super init])) return nil;
    char path[1024] = "?";
    uint32_t n = sizeof path;
    _NSGetExecutablePath(path, &n);
    /* As WindfallMetal does: no device for macOS's own programs. */
    if (access("/Library/GPUBundles/gpulist-all", F_OK) && (!strncmp(path, "/System/", 8) || !strncmp(path, "/usr/", 5))) {
        os_log(OS_LOG_DEFAULT, "gpulist: no device for %{public}s", path);
        [self release];
        return nil;
    }
    IORegistryEntryGetRegistryEntryID(port, &_id);
    os_log(OS_LOG_DEFAULT, "gpulist: device made in %{public}s", getprogname());
    return self;
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    const char *n = protocol_getName(p);
    return !strcmp(n, "MTLDevice") || !strcmp(n, "MTLDeviceSPI") || [super conformsToProtocol:p];
}
- (void)_setAcceleratorService:(id)svc { _svc = [svc retain]; }
- (id)_acceleratorService { return _svc; }
- (void)_purgeDevice { }
- (id)_deviceWrapper { return self; }
- (id)targetDeviceArchitecture { return [[NSClassFromString(@"MTLTargetDeviceArchitecture") new] autorelease]; }
- (NSString *)name { return @"Windfall test GPU"; }
- (NSString *)vendorName { return @"Windfall"; }
- (NSString *)familyName { return @"Test"; }
- (NSString *)productName { return [self name]; }
- (uint64_t)registryID { return _id; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return YES; }
- (BOOL)isRemovable { return YES; }
- (BOOL)hasUnifiedMemory { return NO; }
- (MTLDeviceLocation)location { return MTLDeviceLocationExternal; }
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 0; }
- (uint64_t)recommendedMaxWorkingSetSize { return 1ull << 30; }
- (BOOL)supportsFamily:(MTLGPUFamily)f { return f == MTLGPUFamilyCommon1; }
- (BOOL)supportsFeatureSet:(NSUInteger)f { return NO; }
- (uint64_t)featureProfile { return 0; }
/* Anything else that Metal asks: zero, not an exception, which would end the program (loginwindow, too). */
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
    NSMethodSignature *m = [super methodSignatureForSelector:sel];
    return m ?: [NSMethodSignature signatureWithObjCTypes:"Q@:QQQQ"];
}
- (void)forwardInvocation:(NSInvocation *)inv {
    os_log(OS_LOG_DEFAULT, "gpulist: missing %{public}s", sel_getName(inv.selector));
    uint64_t zero = 0;
    [inv setReturnValue:&zero];
}
@end
