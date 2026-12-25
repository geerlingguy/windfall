// SPDX-License-Identifier: GPL-3.0-or-later
// Compile a Metal source file with one function to AIR, using the compiler in macOS (no Xcode needed).
// clang -O1 -fobjc-arc compile-air.m -framework Foundation -framework Metal -o compile-air
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

@interface NSObject (FunctionBitcode)
- (id)bitcodeData;
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) {
            fputs("usage: compile-air in.metal out.air\n", stderr);
            return 2;
        }
        NSError *error = nil;
        NSString *source = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&error];
        id<MTLDevice> device = MTLCreateSystemDefaultDevice() ?: MTLCopyAllDevices().firstObject;
        id<MTLLibrary> library = source ? [device newLibraryWithSource:source options:nil error:&error] : nil;
        if (library.functionNames.count != 1) {
            fprintf(stderr, "%s: %lu functions, expected 1: %s\n", argv[1], (unsigned long)library.functionNames.count,
                    error.description.UTF8String ?: "");
            return 1;
        }
        id function = [library newFunctionWithName:library.functionNames[0]];
        id code = [function respondsToSelector:@selector(bitcodeData)] ? [function bitcodeData] : nil;
        NSData *data = nil;
        if ([code isKindOfClass:NSData.class]) {
            data = code;
        } else if (code) { // dispatch_data_t
            const void *bytes;
            size_t size;
            dispatch_data_t whole = dispatch_data_create_map(code, &bytes, &size);
            data = [NSData dataWithBytes:bytes length:size];
            (void)whole;
        }
        if (!data.length || ![data writeToFile:@(argv[2]) atomically:NO]) {
            fprintf(stderr, "%s: no AIR\n", argv[1]);
            return 1;
        }
    }
    return 0;
}
