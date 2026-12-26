// SPDX-License-Identifier: MIT
// The Foundation and CoreFoundation names device.m uses, declared by hand: the Astra builds with no Apple SDK.
#pragma once
#include <objc/objc.h>
#include <objc/runtime.h>
#include <objc/NSObject.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef double CFTimeInterval;
typedef double CFAbsoluteTime;
typedef const void *CFTypeRef;
typedef const struct __CFString *CFStringRef;
typedef const struct __CFAllocator *CFAllocatorRef;
typedef unsigned long CFTypeID;
typedef long CFIndex;
typedef uint32_t CFStringEncoding;
typedef unsigned char Boolean;
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
typedef struct _NSRange { NSUInteger location, length; } NSRange;
#define kCFStringEncodingUTF8 0x08000100u
#define CFSTR(s) ((CFStringRef)__builtin___CFStringMakeConstantString("" s ""))
#define NS_ENUM(type, name) type name; enum
#define NS_OPTIONS(type, name) type name; enum
#define API_AVAILABLE(...)
// libdispatch, in libSystem: only what device.m calls.
typedef struct dispatch_queue_s *dispatch_queue_t;
dispatch_queue_t dispatch_get_global_queue(intptr_t identifier, uintptr_t flags);
void dispatch_apply(size_t iterations, dispatch_queue_t queue, void (^block)(size_t iteration));
#define NS_RETURNS_RETAINED __attribute__((ns_returns_retained))

extern const CFAllocatorRef kCFAllocatorDefault;
CFAbsoluteTime CFAbsoluteTimeGetCurrent(void);
void CFRelease(CFTypeRef);
CFTypeID CFGetTypeID(CFTypeRef);
CFTypeID CFStringGetTypeID(void);
Boolean CFStringGetCString(CFStringRef, char *, CFIndex, CFStringEncoding);

@class NSString, NSDictionary, NSError;

@interface NSObject (WindfallFoundation)
+ (instancetype)alloc;
+ (instancetype)new;
- (instancetype)init;
- (id)copy;
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel;
- (void)forwardInvocation:(NSInvocation *)inv;
+ (BOOL)instancesRespondToSelector:(SEL)sel;
@end

@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)s;
+ (instancetype)stringWithFormat:(NSString *)fmt, ...;
- (instancetype)initWithUTF8String:(const char *)s;
@property (readonly) const char *UTF8String;
@property (readonly) NSUInteger length;
@property (readonly) NSString *stringByDeletingLastPathComponent;
- (NSString *)stringByAppendingPathComponent:(NSString *)name;
@end

static inline NSRange NSMakeRange(NSUInteger loc, NSUInteger len) { NSRange r = {loc, len}; return r; }
Class NSClassFromString(NSString *name);

@interface NSDictionary<K, V> : NSObject
+ (instancetype)dictionary;
+ (instancetype)dictionaryWithObject:(id)obj forKey:(id)key;
+ (instancetype)dictionaryWithObjects:(const id[])objs forKeys:(const id[])keys count:(NSUInteger)n;
- (V)objectForKey:(K)key;
- (V)objectForKeyedSubscript:(K)key;
@end

@interface NSError : NSObject
+ (instancetype)errorWithDomain:(NSString *)domain code:(NSInteger)code userInfo:(NSDictionary *)info;
- (instancetype)initWithDomain:(NSString *)domain code:(NSInteger)code userInfo:(NSDictionary *)info;
@property (readonly) NSString *localizedDescription;
@property (readonly) NSInteger code;
@end
extern NSString *const NSLocalizedDescriptionKey;

@interface NSData : NSObject
- (instancetype)initWithBytesNoCopy:(void *)bytes length:(NSUInteger)n freeWhenDone:(BOOL)b;
- (instancetype)initWithBytes:(const void *)bytes length:(NSUInteger)n;
- (const void *)bytes;
- (NSUInteger)length;
@end

typedef struct {
    unsigned long state;
    id __unsafe_unretained *itemsPtr;
    unsigned long *mutationsPtr;
    unsigned long extra[5];
} NSFastEnumerationState;
@protocol NSFastEnumeration
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)state objects:(id __unsafe_unretained[])buffer
                                    count:(NSUInteger)len;
@end

@interface NSArray<T> : NSObject <NSFastEnumeration>
+ (instancetype)array;
+ (instancetype)arrayWithObjects:(const id[])objs count:(NSUInteger)n;
@property (readonly) NSUInteger count;
- (T)objectAtIndex:(NSUInteger)i;
- (T)objectAtIndexedSubscript:(NSUInteger)i;
@end
@interface NSMutableArray<T> : NSArray<T>
- (instancetype)initWithCapacity:(NSUInteger)n;
- (void)addObject:(T)obj;
- (void)removeLastObject;
- (void)removeAllObjects;
@end
@interface NSMutableDictionary<K, V> : NSDictionary<K, V>
- (void)setObject:(V)obj forKey:(K)key;
- (void)setObject:(V)obj forKeyedSubscript:(K)key;
@end

@interface NSBundle : NSObject
@property (class, readonly) NSBundle *mainBundle;
+ (instancetype)bundleWithPath:(NSString *)path;
@property (readonly) NSString *bundlePath;
@property (readonly) NSString *executablePath;
- (BOOL)loadAndReturnError:(NSError **)error;
- (Class)classNamed:(NSString *)name;
- (Class)principalClass;
@end

@interface NSMethodSignature : NSObject
+ (NSMethodSignature *)signatureWithObjCTypes:(const char *)types;
@property (readonly) NSUInteger numberOfArguments;
- (const char *)getArgumentTypeAtIndex:(NSUInteger)i;
- (const char *)methodReturnType;
- (NSUInteger)methodReturnLength;
@end

@interface NSInvocation : NSObject
- (NSMethodSignature *)methodSignature;
- (SEL)selector;
- (void)getArgument:(void *)arg atIndex:(NSInteger)i;
- (void)setReturnValue:(void *)v;
@end
