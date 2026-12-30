/* SPDX-License-Identifier: MIT */
/* Any program that uses Metal: lists the GPUs, and gives the card a command buffer.
 *   program            once
 *   program watch FILE until FILE is there, with what Metal says when a GPU comes or goes
 *   program start|stop the stand-in's part of windfall-amdgpu */
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include "windfall_service.h"

static int hand_off(BOOL start) {
    const uint64_t in[14] = {0, start ? 1024 : 0, 0, 0x2000, 0, 0x8000000000ull, 1u << 20, 255u << 20, 12, 0x100, 0x104, 0x200, 0, 256};
    io_connect_t conn = 0;
    const io_service_t card = wf_find_accelerator();
    kern_return_t r = card ? IOServiceOpen(card, mach_task_self(), 0, &conn) : kIOReturnNoDevice;
    if (!r) r = IOConnectCallScalarMethod(conn, WF_SEL_HANDOFF, in, 14, NULL, NULL);
    printf("%s: 0x%x\n", start ? "start" : "stop", r);
    return r != 0;
}

static const char *opens(io_service_t service) {
    static char s[2][16];
    static int i;
    io_connect_t conn = 0;
    const kern_return_t r = service ? IOServiceOpen(service, mach_task_self(), 0, &conn) : kIOReturnNoDevice;
    if (!r) IOServiceClose(conn);
    snprintf(s[i ^= 1], 16, r ? "0x%x" : "yes", r);
    return s[i];
}

static void list(NSArray<id<MTLDevice>> *all) {
    int cards = 0;
    for (id<MTLDevice> d in all) {
        const BOOL card = !strcmp(object_getClassName(d), "WindfallDevice");
        cards += card;
        printf("[%s%s] ", d.name.UTF8String, d == MTLCreateSystemDefaultDevice() ? ", default" : "");
        if (!card) continue;
        id<MTLBuffer> buffer = [d newBufferWithLength:65536 options:MTLResourceStorageModePrivate];
        id<MTLCommandBuffer> commands = [[d newCommandQueue] commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit fillBuffer:buffer range:NSMakeRange(0, 65536) value:1];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        printf("command buffer %s ", commands.status == MTLCommandBufferStatusCompleted ? "done" : commands.error.description.UTF8String);
    }
    printf("cards: %d\n", cards);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (argc == 2) return hand_off(!strcmp(argv[1], "start"));
        if (argc == 3) {
            id<NSObject> observer = nil;
            list(MTLCopyAllDevicesWithObserver(&observer, ^(id<MTLDevice> d, MTLDeviceNotificationName what) {
                printf("told: %s %s\n", d.name.UTF8String, what.UTF8String);
            }));
            for (int i = 0; i < 120 && access(argv[2], F_OK); ++i)
                [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.5]];
            list(MTLCopyAllDevices());
            return 0;
        }
        list(MTLCopyAllDevices());
        printf("   sandbox: %s, opens the driver: %s, the entry: %s\n", getenv("APP_SANDBOX_CONTAINER_ID") ? "yes" : "no", opens(wf_find_accelerator()),
               opens(IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("WindfallMetalEntry"))));
    }
}
