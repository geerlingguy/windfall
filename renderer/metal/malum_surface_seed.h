/*
 * SPDX-License-Identifier: MIT
 * An IOSurface's contents, as a number that changes with them. IOSurfaceGetSeed() goes up when a program locks the
 * surface to write, before it writes. A copy made in between would be kept, unfinished. A second count, next to it in the
 * memory that the surface's processes share, goes up at the unlock. macOS exports no call for that one, so it is read from
 * memory, and only if a surface of our own shows that it is where macOS 27.2.1 has it.
 * The includer declares the IOSurface and Objective-C calls. Used by MalumAltraMetal.m and test_surface_seed.m.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

extern int vm_read_overwrite(mach_port_t task, uintptr_t from, uintptr_t size, uintptr_t to, uintptr_t *got);

@protocol SurfaceSeedKeys
- (id)numberWithUnsignedInt:(unsigned)v;
- (void)setObject:(id)o forKey:(id)k;
@end

static ptrdiff_t gSeedImpl;
#define SEED_SHARED 0x78 /* in the client object: the shared memory */
#define SEED_LOCK 3      /* words of it */
#define SEED_UNLOCK 4

/* both counts through the kernel, which answers a wrong address with an error */
static int surface_seed_probe(void *s, uint32_t two[2]) {
    uintptr_t client = 0, shared = 0, got = 0;
    if (vm_read_overwrite(mach_task_self(), (uintptr_t)s + (uintptr_t)gSeedImpl, 8, (uintptr_t)&client, &got) || !client) return 0;
    if (vm_read_overwrite(mach_task_self(), client + SEED_SHARED, 8, (uintptr_t)&shared, &got) || !shared) return 0;
    return !vm_read_overwrite(mach_task_self(), shared + SEED_LOCK * 4, 8, (uintptr_t)two, &got);
}
static int surface_seed_check(void) {
    void *c = (void *)objc_getClass("IOSurface");
    void *impl = c ? class_getInstanceVariable((id)c, "_impl") : NULL;
    if (!impl) return 0;
    gSeedImpl = ivar_getOffset(impl);
    static const char *const key[] = {"IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerElement"};
    id d = [[objc_getClass("NSMutableDictionary") alloc] init];
    for (int i = 0; i < 3; i++)
        [d setObject:[objc_getClass("NSNumber") numberWithUnsignedInt:i < 2 ? 16 : 4]
              forKey:[objc_getClass("NSString") stringWithUTF8String:key[i]]];
    void *s = IOSurfaceCreate(d);
    [d release];
    if (!s) return 0;
    int good = 1;
    for (int i = 0; i < 2 && good; i++) {
        uint32_t was[2], in[2], out[2];
        good = surface_seed_probe(s, was) && !IOSurfaceLock(s, 0, NULL);
        if (!good) break;
        good = surface_seed_probe(s, in) && in[0] == IOSurfaceGetSeed(s);
        IOSurfaceUnlock(s, 0, NULL);
        good = good && surface_seed_probe(s, out) && in[0] == was[0] + 1 && in[1] == was[1] && out[0] == in[0] && out[1] == in[1] + 1;
    }
    CFRelease(s);
    return good;
}
/* 1 if unlocks are counted too */
static int surface_seed_both(void) {
    static int state; /* 0 not looked yet, 1 no, 2 yes */
    int n = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    if (!n) __atomic_store_n(&state, n = surface_seed_check() ? 2 : 1, __ATOMIC_RELEASE);
    return n == 2;
}
/* taken before a copy: a write that was not finished then changes it at its unlock */
static uint64_t surface_seed(void *s) {
    if (!surface_seed_both()) {
        const uint64_t n = IOSurfaceGetSeed(s);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        return n;
    }
    const char *client = *(char *const *)((const char *)s + gSeedImpl);
    const uint32_t *w = *(const uint32_t *const *)(client + SEED_SHARED);
    /* acquire: the pixels must not be read before the counts */
    return (uint64_t)__atomic_load_n(&w[SEED_UNLOCK], __ATOMIC_ACQUIRE) << 32 | __atomic_load_n(&w[SEED_LOCK], __ATOMIC_ACQUIRE);
}
