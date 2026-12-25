// SPDX-License-Identifier: MIT
// Prints what Metal says about the arguments of app_reflection.metal's pipelines, one line each, to compare our device
// with an Apple GPU. With DIR, each function's AIR goes there too.
// app_reflection.txt is what macOS 15 said on a virtual machine of GitHub's ("Apple Paravirtual device").
// Usage: test_app_reflection app_reflection.metal [DIR]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static void show_type(id t, int depth);
static void show_struct(MTLStructType *s, int depth) {
    for (MTLStructMember *m in s.members) {
        printf("%*s.%s offset %lu index %lu type %lu", depth * 2, "", m.name.UTF8String, m.offset, m.argumentIndex, m.dataType);
        id t = m.structType ?: m.arrayType ?: m.pointerType ?: (id)m.textureReferenceType;
        show_type(t, depth + 1);
    }
}
static void show_type(id t, int depth) {
    if (!t) printf("\n");
    else if ([t isKindOfClass:[MTLStructType class]]) printf(" struct\n"), show_struct(t, depth);
    else if ([t isKindOfClass:[MTLArrayType class]]) {
        MTLArrayType *a = t;
        printf(" array of %lu, stride %lu, index stride %lu, type %lu", a.arrayLength, a.stride, a.argumentIndexStride, a.elementType);
        show_type(a.elementStructType ?: a.elementArrayType ?: a.elementPointerType ?: (id)a.elementTextureReferenceType, depth);
    } else if ([t isKindOfClass:[MTLPointerType class]]) {
        MTLPointerType *p = t;
        printf(" pointer access %lu align %lu size %lu set %d, type %lu", p.access, p.alignment, p.dataSize,
               p.elementIsArgumentBuffer, p.elementType);
        show_type(p.elementStructType ?: (id)p.elementArrayType, depth);
    } else {
        MTLTextureReferenceType *x = t;
        printf(" texture type %lu data %lu access %lu depth %d\n", x.textureType, x.textureDataType, x.access, x.isDepthTexture);
    }
}
static void show(const char *what, NSArray *list) {
    printf("%s\n", what);
    NSArray *sorted = [list sortedArrayUsingComparator:^(id<MTLBinding> a, id<MTLBinding> b) {
        return [@(a.type * 1000 + a.index) compare:@(b.type * 1000 + b.index)];
    }];
    for (id<MTLBinding> b in sorted) {
        printf(" %s kind %ld index %lu access %lu used %d argument %d", b.name.UTF8String, (long)b.type, b.index, b.access,
               b.isUsed, b.isArgument);
        if (b.type == MTLBindingTypeBuffer) {
            id<MTLBufferBinding> x = (id)b;
            printf(" align %lu size %lu type %lu", x.bufferAlignment, x.bufferDataSize, x.bufferDataType);
            if (x.bufferPointerType) printf(" ->"), show_type(x.bufferPointerType, 2);
            else printf("\n");
            if (x.bufferStructType) printf("  struct, %lu members\n", x.bufferStructType.members.count);
        } else if (b.type == MTLBindingTypeTexture) {
            id<MTLTextureBinding> x = (id)b;
            printf(" type %lu data %lu depth %d array %lu\n", x.textureType, x.textureDataType, x.isDepthTexture, x.arrayLength);
        } else if (b.type == MTLBindingTypeThreadgroupMemory) {
            id<MTLThreadgroupBinding> x = (id)b;
            printf(" align %lu size %lu\n", x.threadgroupMemoryAlignment, x.threadgroupMemoryDataSize);
        } else printf("\n");
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *e = nil;
        NSString *src = argc > 1 ? [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&e] : nil;
        id<MTLLibrary> lib = src ? [dev newLibraryWithSource:src options:nil error:&e] : nil;
        if (!lib) return fprintf(stderr, "no library: %s\n", e.description.UTF8String), 1;
        fprintf(stderr, "device: %s\n", dev.name.UTF8String);
        const MTLPipelineOption all = MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;
        for (int extra = 0; extra < 2; extra++) {
            MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
            bool with = extra;
            int count = 3;
            [v setConstantValue:&with type:MTLDataTypeBool atIndex:0];
            [v setConstantValue:&count type:MTLDataTypeInt atIndex:1];
            id<MTLFunction> f[3];
            const char *names[] = {"refl_vertex", "refl_fragment", "refl_kernel"};
            for (int i = 0; i < 3; i++) {
                if (!(f[i] = [lib newFunctionWithName:@(names[i]) constantValues:v error:&e]))
                    return fprintf(stderr, "%s: %s\n", names[i], e.description.UTF8String), 1;
                if (argc > 2 && [(id)f[i] respondsToSelector:@selector(bitcodeData)])
                    [(NSData *)[(id)f[i] performSelector:@selector(bitcodeData)]
                        writeToFile:[NSString stringWithFormat:@"%s/%s-%d.air", argv[2], names[i], extra] atomically:NO];
            }
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = f[0];
            d.fragmentFunction = f[1];
            d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
            MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
            vd.attributes[0].format = MTLVertexFormatFloat3;
            vd.attributes[1].format = MTLVertexFormatFloat2;
            vd.attributes[1].offset = 12;
            vd.attributes[4].format = MTLVertexFormatFloat4;
            vd.attributes[4].bufferIndex = 1;
            vd.layouts[0].stride = 20;
            vd.layouts[1].stride = 16;
            d.vertexDescriptor = vd;
            MTLRenderPipelineReflection *r = nil;
            if (![dev newRenderPipelineStateWithDescriptor:d options:all reflection:&r error:&e])
                return fprintf(stderr, "render pipeline: %s\n", e.description.UTF8String), 1;
            printf("== extra %d\n", extra);
            show("vertex", r.vertexBindings);
            show("fragment", r.fragmentBindings);
            MTLComputePipelineReflection *c = nil;
            if (![dev newComputePipelineStateWithFunction:f[2] options:all reflection:&c error:&e])
                return fprintf(stderr, "compute pipeline: %s\n", e.description.UTF8String), 1;
            show("kernel", c.bindings);
            for (NSUInteger o = 0; o < 4; o++) {
                r = nil;
                [dev newRenderPipelineStateWithDescriptor:d options:o reflection:&r error:&e];
                printf("options %lu: %s", o, r ? "a reflection" : "none");
                id<MTLBufferBinding> b = nil;
                for (id<MTLBinding> x in r.fragmentBindings)
                    if (x.type == MTLBindingTypeBuffer && x.index == 0) b = (id)x;
                printf(", struct %s, encoder %lu\n", b.bufferStructType ? "yes" : "no",
                       b ? [dev newArgumentEncoderWithBufferBinding:b].encodedLength : 0);
            }
            static const struct { NSUInteger index, type, length, align; } lists[2][12] = {
                {{0, 3}, {1, 3}, {10, 60}, {20, 58}, {33, 60}, {34, 58}},
                {{0, 58}, {2, 5}, {3, 53}, {4, 18, 3}, {8, 15}, {9, 3, 5}, {20, 58, 2}, {30, 45, 0, 64}, {31, 34}, {32, 20}},
            };
            for (int l = 0; l < 2; l++) {
                NSMutableArray *list = [NSMutableArray new];
                for (int i = 0; i < 12 && lists[l][i].type; i++) {
                    MTLArgumentDescriptor *a = [MTLArgumentDescriptor argumentDescriptor];
                    a.index = lists[l][i].index;
                    a.dataType = lists[l][i].type;
                    a.arrayLength = lists[l][i].length;
                    a.constantBlockAlignment = lists[l][i].align;
                    [list addObject:a];
                }
                id<MTLArgumentEncoder> enc = [dev newArgumentEncoderWithArguments:list];
                id<MTLBuffer> buf = [dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
                [enc setArgumentBuffer:buf offset:0];
                printf("described %d: length %lu align %lu, values", l, enc.encodedLength, enc.alignment);
                for (int i = 0; i < 12 && lists[l][i].type; i++)
                    if (lists[l][i].type != 58 && lists[l][i].type != 60)
                        printf(" %lu at %ld", lists[l][i].index, (long)((char *)[enc constantDataAtIndex:lists[l][i].index] - (char *)buf.contents));
                printf("\n");
            }
            for (NSUInteger set = 0; set < 2; set++) { /* where the values are that an encoder hands out */
                static const NSUInteger values[2][9] = {{6, 31, 42, 52, 66, 92}, {2, 3, 7, 10, 16}};
                id<MTLArgumentEncoder> enc = [f[1] newArgumentEncoderWithBufferIndex:set];
                id<MTLBuffer> buf = [dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
                [enc setArgumentBuffer:buf offset:0];
                printf("encoder %lu: length %lu align %lu, values", set, enc.encodedLength, enc.alignment);
                for (int i = 0; i < 9 && values[set][i]; i++)
                    printf(" %lu at %ld", values[set][i], (long)((char *)[enc constantDataAtIndex:values[set][i]] - (char *)buf.contents));
                printf("\n");
            }
        }
    }
    return 0;
}
