// SPDX-License-Identifier: MIT
// The Metal names device.m uses, declared by hand: the Astra builds with no Apple SDK.
// Enum values are those of Apple's Metal documentation (developer.apple.com/documentation/metal).
#pragma once
#include <Foundation/Foundation.h>

typedef struct { NSUInteger width, height, depth; } MTLSize;
static inline MTLSize MTLSizeMake(NSUInteger w, NSUInteger h, NSUInteger d) { MTLSize s = {w, h, d}; return s; }
typedef struct { NSUInteger x, y, z; } MTLOrigin;
static inline MTLOrigin MTLOriginMake(NSUInteger x, NSUInteger y, NSUInteger z) { MTLOrigin o = {x, y, z}; return o; }
typedef struct { MTLOrigin origin; MTLSize size; } MTLRegion;
static inline MTLRegion MTLRegionMake2D(NSUInteger x, NSUInteger y, NSUInteger w, NSUInteger h) {
    MTLRegion r = {{x, y, 0}, {w, h, 1}};
    return r;
}
typedef struct { uint8_t red, green, blue, alpha; } MTLTextureSwizzleChannels;
typedef NSUInteger MTLTextureUsage, MTLTextureType, MTLPixelFormat, MTLCompareFunction;
typedef NSUInteger MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode, MTLSamplerBorderColor;
enum { MTLTextureType2D = 2, MTLTextureType2DArray = 3, MTLTextureType3D = 7 };
enum { MTLTextureUsageShaderRead = 1, MTLTextureUsageShaderWrite = 2 };
enum { MTLPixelFormatR32Uint = 53, MTLPixelFormatRGBA8Unorm = 70, MTLPixelFormatBGRA8Unorm = 80,
       MTLPixelFormatRGBA16Float = 115, MTLPixelFormatRGBA32Float = 125 };
enum { MTLSamplerMinMagFilterNearest = 0, MTLSamplerMinMagFilterLinear = 1 };
enum { MTLSamplerAddressModeClampToEdge = 0, MTLSamplerAddressModeRepeat = 2 };
typedef uint64_t MTLTimestamp;
typedef NSUInteger MTLResourceOptions, MTLResourceUsage, MTLBarrierScope, MTLPipelineOption, MTLCPUCacheMode;
typedef NSUInteger MTLStorageMode, MTLHazardTrackingMode, MTLPurgeableState, MTLDispatchType, MTLDeviceLocation;
typedef NSUInteger MTLCommandBufferStatus, MTLCommandBufferErrorOption, MTLShaderValidation;
typedef NSInteger MTLGPUFamily;
typedef NSInteger MTLHeapType;
typedef struct { NSUInteger size, align; } MTLSizeAndAlign;
enum { MTLHeapTypeAutomatic = 0, MTLHeapTypePlacement = 1, MTLHeapTypeSparse = 2 };
enum { MTLResourceStorageModeShift = 4, MTLResourceCPUCacheModeShift = 0, MTLResourceHazardTrackingModeShift = 8 };
enum { MTLStorageModeShared = 0, MTLStorageModeManaged = 1, MTLStorageModePrivate = 2, MTLStorageModeMemoryless = 3 };
enum { MTLResourceStorageModeShared = MTLStorageModeShared << MTLResourceStorageModeShift,
       MTLResourceStorageModeManaged = MTLStorageModeManaged << MTLResourceStorageModeShift,
       MTLResourceStorageModePrivate = MTLStorageModePrivate << MTLResourceStorageModeShift };
enum { MTLHazardTrackingModeDefault = 0, MTLHazardTrackingModeUntracked = 1, MTLHazardTrackingModeTracked = 2 };
enum { MTLPurgeableStateKeepCurrent = 1, MTLPurgeableStateNonVolatile = 2, MTLPurgeableStateVolatile = 3,
       MTLPurgeableStateEmpty = 4 };
enum { MTLDispatchTypeSerial = 0, MTLDispatchTypeConcurrent = 1 };
enum { MTLDeviceLocationBuiltIn = 0, MTLDeviceLocationSlot = 1, MTLDeviceLocationExternal = 2 };
enum { MTLCommandBufferStatusNotEnqueued = 0, MTLCommandBufferStatusEnqueued = 1, MTLCommandBufferStatusCommitted = 2,
       MTLCommandBufferStatusScheduled = 3, MTLCommandBufferStatusCompleted = 4, MTLCommandBufferStatusError = 5 };
enum { MTLCommandBufferErrorTimeout = 2, MTLCommandBufferErrorInvalidResource = 9 };
enum { MTLCommandBufferErrorOptionNone = 0 };
enum { MTLLibraryErrorCompileFailure = 3 };
enum { MTLGPUFamilyCommon1 = 3001 };
enum { MTLShaderValidationDefault = 0 };
extern NSString *const MTLCommandBufferErrorDomain;
extern NSString *const MTLLibraryErrorDomain;

@protocol MTLCommandBuffer, MTLFunction, MTLTexture;
@class MTLTextureDescriptor, MTLSamplerDescriptor, MTLHeapDescriptor, MTLComputePipelineDescriptor,
    MTLStitchedLibraryDescriptor;
typedef void (^MTLCommandBufferHandler)(id<MTLCommandBuffer>);

// The protocols, with the members pectin's test tool uses.
@protocol MTLResource <NSObject>
@property (readonly) NSString *label;
@end
@protocol MTLBuffer <MTLResource>
@property (readonly) NSUInteger length;
@property (readonly) uint64_t gpuAddress;
- (void *)contents;
- (void)didModifyRange:(NSRange)range;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow;
@end
@protocol MTLTexture <MTLResource>
@property (readonly) NSUInteger width;
@property (readonly) NSUInteger height;
@property (readonly) NSUInteger mipmapLevelCount;
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)bytesPerRow;
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level;
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice;
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type
                                         levels:(NSRange)levels slices:(NSRange)slices;
@end
@protocol MTLSamplerState <NSObject>
@end
@protocol MTLHeap <NSObject>
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset;
@end
@protocol MTLComputePipelineState <NSObject>
@property (readonly) NSUInteger maxTotalThreadsPerThreadgroup;
@property (readonly) NSUInteger threadExecutionWidth;
@property (readonly) NSUInteger staticThreadgroupMemoryLength;
@end
@protocol MTLLibrary <NSObject>
- (id<MTLFunction>)newFunctionWithName:(NSString *)name;
@end
@protocol MTLFunction <NSObject>
@property (readonly) NSString *name;
@end
@protocol MTLCommandEncoder <NSObject>
- (void)endEncoding;
@end
@protocol MTLBlitCommandEncoder <MTLCommandEncoder>
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value;
- (void)synchronizeResource:(id<MTLResource>)resource;
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst
     destinationOffset:(NSUInteger)dO size:(NSUInteger)size;
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bytesPerRow
    sourceBytesPerImage:(NSUInteger)bytesPerImage sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin;
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)dst
      destinationOffset:(NSUInteger)dO destinationBytesPerRow:(NSUInteger)bytesPerRow
    destinationBytesPerImage:(NSUInteger)bytesPerImage;
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dO;
@end
@protocol MTLComputeCommandEncoder <MTLCommandEncoder>
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state;
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index;
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index;
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg;
- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)tg;
@end
@protocol MTLCommandBuffer <NSObject>
@property (readonly) MTLCommandBufferStatus status;
@property (readonly) NSError *error;
- (id<MTLBlitCommandEncoder>)blitCommandEncoder;
- (id<MTLComputeCommandEncoder>)computeCommandEncoder;
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type;
- (void)addCompletedHandler:(MTLCommandBufferHandler)block;
- (void)enqueue;
- (void)commit;
- (void)waitUntilCompleted;
@end
@protocol MTLCommandQueue <NSObject>
- (id<MTLCommandBuffer>)commandBuffer;
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences;
@end
@protocol MTLDevice <NSObject>
@property (readonly) NSString *name;
@property (readonly) uint64_t recommendedMaxWorkingSetSize;
@property (readonly) NSUInteger maxBufferLength;
@property (readonly) BOOL isRemovable;
@property (readonly) BOOL isHeadless;
- (id<MTLCommandQueue>)newCommandQueue;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (id<MTLBuffer>)newBufferWithBytes:(const void *)p length:(NSUInteger)length options:(MTLResourceOptions)options;
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)p length:(NSUInteger)length options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *, NSUInteger))deallocator;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor;
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor;
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor;
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format;
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)descriptor;
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(id)options error:(NSError **)error;
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)error;
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                             options:(MTLPipelineOption)options
                                                          reflection:(id *)reflection error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:(NSError **)error;
@end
id<MTLDevice> MTLCreateSystemDefaultDevice(void);
NSArray *MTLCopyAllDevices(void);

// Descriptors: device.m reads them, windfall_metal_test.m creates them.
@interface MTLHeapDescriptor : NSObject
@property NSUInteger size;
@property MTLStorageMode storageMode;
@property MTLCPUCacheMode cpuCacheMode;
@property MTLHazardTrackingMode hazardTrackingMode;
@property MTLHeapType type;
@end
@interface MTLTextureDescriptor : NSObject
@property NSUInteger width;
@property NSUInteger height;
@property NSUInteger depth;
@property NSUInteger arrayLength;
@property NSUInteger mipmapLevelCount;
@property NSUInteger sampleCount;
@property MTLPixelFormat pixelFormat;
@property MTLTextureType textureType;
@property MTLTextureUsage usage;
@property MTLStorageMode storageMode;
@property MTLResourceOptions resourceOptions;
@property MTLTextureSwizzleChannels swizzle;
@end
@interface MTLSamplerDescriptor : NSObject
@property MTLSamplerMinMagFilter minFilter;
@property MTLSamplerMinMagFilter magFilter;
@property MTLSamplerMipFilter mipFilter;
@property NSUInteger maxAnisotropy;
@property MTLSamplerAddressMode sAddressMode;
@property MTLSamplerAddressMode tAddressMode;
@property MTLSamplerAddressMode rAddressMode;
@property MTLSamplerBorderColor borderColor;
@property BOOL normalizedCoordinates;
@property float lodMinClamp;
@property float lodMaxClamp;
@property MTLCompareFunction compareFunction;
@property (copy) NSString *label;
@end
@interface MTLLinkedFunctions : NSObject
@property(nonatomic, copy) NSArray *functions;
@property(nonatomic, copy) NSArray *privateFunctions;
@end
@interface MTLComputePipelineDescriptor : NSObject
@property(nonatomic, retain) id computeFunction;
@property(nonatomic, copy) MTLLinkedFunctions *linkedFunctions;
- (NSString *)label;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
@end
@interface MTLFunctionStitchingInputNode : NSObject
- (instancetype)initWithArgumentIndex:(NSUInteger)argument;
@end
@interface MTLFunctionStitchingFunctionNode : NSObject
- (instancetype)initWithName:(NSString *)name arguments:(NSArray *)arguments
         controlDependencies:(NSArray *)controlDependencies;
@end
@interface MTLFunctionStitchingGraph : NSObject
- (instancetype)initWithFunctionName:(NSString *)functionName nodes:(NSArray *)nodes
                          outputNode:(MTLFunctionStitchingFunctionNode *)outputNode attributes:(NSArray *)attributes;
@end
@interface MTLStitchedLibraryDescriptor : NSObject
@property(nonatomic, copy) NSArray *functionGraphs;
@property(nonatomic, copy) NSArray *functions;
@end
