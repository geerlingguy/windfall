// SPDX-License-Identifier: MIT
/* Part of MalumAppMetal.m: tables of visible and of intersection functions. A table is a buffer of 8-byte handles, each 1 + the function's place among
 * the functions linked into its pipeline (radeonsi/air-functions.patch), 0 for none. */
@interface MalumAppHandle : MalumAppObject { @public uint64_t _place; NSUInteger _type; NSString *_name; } @end
@implementation MalumAppHandle
- (const char *)protocols { return "MTLFunctionHandle"; }
- (void)dealloc { [_name release]; [super dealloc]; }
- (NSString *)name { return _name; }
- (NSUInteger)functionType { return _type; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){_place}; }
@end

@interface MalumAppTable : MalumAppBuffer @end
@implementation MalumAppTable
- (const char *)protocols { return "MTLVisibleFunctionTable MTLResource MTLAllocation"; }
- (void)setFunction:(MalumAppHandle *)h atIndex:(NSUInteger)i {
    if (i < _len / 8) ((uint64_t *)_mem)[i] = h ? h->_place : 0;
}
- (void)setFunctions:(const id *)h withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setFunction:h[i] atIndex:r.location + i];
}
@end

/* its buffers are members of it as of an argument buffer (radeonsi/air-tables.patch) */
#define APP_TABLE_BUFFERS 31
@interface MalumAppIntersections : MalumAppTable { @public id _bound[APP_TABLE_BUFFERS]; } @end
@implementation MalumAppIntersections
- (const char *)protocols { return "MTLIntersectionFunctionTable MTLResource MTLAllocation"; }
- (void)dealloc {
    for (int i = 0; i < APP_TABLE_BUFFERS; i++) [_bound[i] release];
    [super dealloc];
}
- (void)setBuffer:(MalumAppBuffer *)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (i >= APP_TABLE_BUFFERS) return;
    id old = _bound[i];
    _bound[i] = [b retain];
    [old release];
    struct ma_encode m = {{MA_ENCODE, sizeof m}, _id, (uint32_t)i, 0, b ? b->_id : 0, 0, b ? o : 0};
    app_setup(&m, sizeof m);
}
- (void)setBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setBuffer:b[i] offset:o[i] atIndex:r.location + i];
}
- (void)setVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self setBuffer:t offset:0 atIndex:i]; }
- (void)setVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setBuffer:t[i] offset:0 atIndex:r.location + i];
}
/* no function: the search takes the triangle as it is */
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(NSUInteger)s atIndex:(NSUInteger)i { (void)s; [self setFunction:nil atIndex:i]; }
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(NSUInteger)s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setOpaqueTriangleIntersectionFunctionWithSignature:s atIndex:r.location + i];
}
@end
