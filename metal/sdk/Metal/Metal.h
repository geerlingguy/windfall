// SPDX-License-Identifier: MIT
// The Metal names device.m uses, declared by hand: the Astra builds with no Apple SDK.
// Enum values are those of Apple's Metal documentation (developer.apple.com/documentation/metal).
#pragma once
#include <Foundation/Foundation.h>

typedef struct { NSUInteger width, height, depth; } MTLSize;
static inline MTLSize MTLSizeMake(NSUInteger w, NSUInteger h, NSUInteger d) { MTLSize s = {w, h, d}; return s; }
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

@protocol MTLCommandBuffer, MTLFunction;
typedef void (^MTLCommandBufferHandler)(id<MTLCommandBuffer>);

// The protocols, with the members pectin's test tool uses.
@protocol MTLResource <NSObject>
@property (readonly) NSString *label;
@end
@protocol MTLBuffer <MTLResource>
@property (readonly) NSUInteger length;
@property (readonly) uint64_t gpuAddress;
- (void *)contents;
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
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst
     destinationOffset:(NSUInteger)dO size:(NSUInteger)size;
@end
@protocol MTLComputeCommandEncoder <MTLCommandEncoder>
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state;
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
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
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(id)options error:(NSError **)error;
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)error;
@end
id<MTLDevice> MTLCreateSystemDefaultDevice(void);
NSArray *MTLCopyAllDevices(void);

// Descriptors device.m only reads; it never creates one.
@interface MTLHeapDescriptor : NSObject
- (NSUInteger)size;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (MTLHeapType)type;
@end
@interface MTLTextureDescriptor : NSObject
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)arrayLength;
@end
@interface MTLComputePipelineDescriptor : NSObject
- (id)computeFunction;
- (NSString *)label;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
@end
