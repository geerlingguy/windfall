/* SPDX-License-Identifier: MIT
 * malum_surface_seed.h on a real IOSurface, on a Mac or the Astra:
 *   clang -w -fno-objc-arc -framework Foundation -framework IOSurface -Irenderer/metal -o t renderer/test/test_surface_seed.m && ./t
 * A copy made while a program writes must count as old once the write is over. */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <objc/runtime.h>
#include <mach/mach.h>
#include <stdio.h>
#include "malum_surface_seed.h"

static int bad;
static void check(const char *what, int ok) { printf("%s: %s\n", what, ok ? "PASS" : "FAIL"); bad |= !ok; }

int main(void) {
    @autoreleasepool {
        IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef)@{@"IOSurfaceWidth": @64, @"IOSurfaceHeight": @64, @"IOSurfaceBytesPerElement": @4});
        const int both = surface_seed_both();
        printf("unlocks are counted: %s\n", both ? "yes" : "no, only locks");
        const uint64_t rest = surface_seed(s);
        IOSurfaceLock(s, 0, NULL);
        const uint64_t during = surface_seed(s);
        IOSurfaceUnlock(s, 0, NULL);
        const uint64_t after = surface_seed(s);
        check("a write changes it", rest != after);
        if (both) check("a copy made during the write is old after it", during != after);
        IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
        check("reading doesn't", surface_seed(s) == after);
        IOSurfaceRef other = IOSurfaceLookup(IOSurfaceGetID(s)); /* the same surface by its number */
        if (other) check("the same for a second reference", surface_seed(other) == after);
        const int n = 10000000;
        uint64_t sum = 0, t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (int i = 0; i < n; i++) sum += surface_seed(s);
        printf("%.1f ns a call%s\n", (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t) / n, sum ? "" : " ");
    }
    return bad;
}
