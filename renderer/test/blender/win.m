// SPDX-License-Identifier: GPL-3.0-or-later
// Inserted into Blender's window by window.sh. Cycles, which asks for all devices, gets the compute device of the bundle in
// WINDFALL_SIDE, under the name in WINDFALL_NAME. The window keeps the installed graphics device, with the card's name from WINDOW_NAME; with WINDOW_BARYCENTRIC=1
// that device says it has barycentric coordinates, for a renderer that has them behind a plug-in that says no
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <dlfcn.h>
#import <objc/message.h>
#import <objc/runtime.h>
static NSString *cycles(id self, SEL s);
static id<MTLDevice> side(void) {
  static id<MTLDevice> dev; static dispatch_once_t once;
  dispatch_once(&once, ^{ NSError *e = nil; NSBundle *b = [NSBundle bundleWithPath:@(getenv("WINDFALL_SIDE"))];
    if (![b loadAndReturnError:&e]) { fprintf(stderr, "side: %s\n", e.description.UTF8String); exit(9); }
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("WindfallAccelerator"));
    typedef id (*Init)(__attribute__((ns_consumed)) id, SEL, io_service_t) __attribute__((ns_returns_retained));
    dev = ((Init)objc_msgSend)([(__bridge Class)dlsym(dlopen(b.executablePath.UTF8String, RTLD_NOW | RTLD_NOLOAD), "OBJC_CLASS_$_WindfallDevice") alloc], @selector(initWithAcceleratorPort:), s);
    fprintf(stderr, "side: %s from %s\n", dev.name.UTF8String, b.executablePath.UTF8String); if (!dev) exit(9);
    if (getenv("WINDFALL_NAME")) class_replaceMethod(object_getClass(dev), @selector(name), (IMP)cycles, "@@:"); });
  return dev; }
static NSArray<id<MTLDevice>> *all(void) __attribute__((ns_returns_retained));
static NSArray<id<MTLDevice>> *all(void) { return [[NSArray alloc] initWithObjects:side(), nil]; }
static BOOL yes(id self, SEL s) { return YES; }
static NSString *card(id self, SEL s) { return @(getenv("WINDOW_NAME")); }
static NSString *cycles(id self, SEL s) { return @(getenv("WINDFALL_NAME")); }
static id<MTLDevice> def(void) __attribute__((ns_returns_retained));
static id<MTLDevice> def(void) {
  static id<MTLDevice> d; static dispatch_once_t once;
  dispatch_once(&once, ^{ d = MTLCreateSystemDefaultDevice(); fprintf(stderr, "window: macOS's default is %s, %s\n", d.name.UTF8String, class_getName(object_getClass(d)));
    for (id<MTLDevice> x in MTLCopyAllDevices()) { fprintf(stderr, "window: listed: %s, %s\n", x.name.UTF8String, class_getName(object_getClass(x)));
      if (strstr(class_getName(object_getClass(x)), "MalumApp")) d = x; }
    fprintf(stderr, "window: %s, %s\n", d.name.UTF8String, class_getName(object_getClass(d)));
    if (getenv("WINDOW_BARYCENTRIC")) class_replaceMethod(object_getClass(d), @selector(supportsShaderBarycentricCoordinates), (IMP)yes, "B@:");
    if (getenv("WINDOW_NAME")) class_replaceMethod(object_getClass(d), @selector(name), (IMP)card, "@@:"); });
  return d; }
__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *a, *b; } swaps[] = {{all, MTLCopyAllDevices}, {def, MTLCreateSystemDefaultDevice}};
__attribute__((constructor)) static void lines(void) { setvbuf(stdout, NULL, _IOLBF, 0); }
