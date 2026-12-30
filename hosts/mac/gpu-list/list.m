/* SPDX-License-Identifier: MIT */
/* Lists Metal's GPUs, to stdout or, as an app opened from the Finder, to the log too. */
#import <Metal/Metal.h>
#include <os/log.h>
int main(int argc, char **argv) {
    @autoreleasepool {
        NSMutableString *s = [NSMutableString string];
        for (id<MTLDevice> d in MTLCopyAllDevices())
            [s appendFormat:@"[%@ headless=%d removable=%d] ", d.name, d.headless, d.removable];
        [s appendFormat:@"default: %@", MTLCreateSystemDefaultDevice().name];
        printf("%s\n", s.UTF8String);
        os_log(OS_LOG_DEFAULT, "gpulist: %{public}s sees %{public}@", argv[0], s);
        if (argc > 1) sleep(atoi(argv[1]));
    }
}
