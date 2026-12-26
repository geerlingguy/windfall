// SPDX-License-Identifier: MIT
/* Indirect command buffers, part of MalumAppMetal.m: a buffer of struct ma_command, which the app's calls here and its
 * shaders write alike */
@interface MalumAppIndirect : MalumAppBuffer
- (struct ma_commands *)head;
- (NSRange)bytesOf:(NSRange)r;
- (BOOL)sameAs:(MalumAppIndirect *)o;
@end
/* As for Metal, the app keeps alive what a command names, and says what it uses */
@interface MalumAppCommand : MalumAppObject {
@public
    MalumAppIndirect *_in;
    struct ma_command *_c;
}
@end
@implementation MalumAppIndirect
- (const char *)protocols { return "MTLIndirectCommandBuffer MTLResource MTLAllocation"; }
- (struct ma_commands *)head { return (struct ma_commands *)_mem; }
- (NSUInteger)size { return [self head]->count; }
- (NSUInteger)length { return 0; } /* no app reads or writes the commands itself */
- (void *)contents { return NULL; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){_id}; } /* what a shader reads it as, too */
- (NSRange)bytesOf:(NSRange)r {
    const NSUInteger all = [self head]->count, stride = [self head]->stride;
    const NSUInteger from = r.location < all ? r.location : all, n = r.length < all - from ? r.length : all - from;
    return (NSRange){sizeof(struct ma_commands) + from * stride, n * stride};
}
- (BOOL)sameAs:(MalumAppIndirect *)o { /* apart from how many commands */
    const uint32_t *a = (const uint32_t *)_mem, *b = (const uint32_t *)o->_mem;
    return a[1] == b[1] && a[2] == b[2] && a[3] == b[3] && a[5] == b[5];
}
- (void)resetWithRange:(NSRange)r {
    NSRange b = [self bytesOf:r];
    memset(_mem + b.location, 0, b.length);
}
- (id)command:(const char *)kind at:(NSUInteger)i {
    if (i >= [self size]) return app_log("app: no command %lu in an indirect command buffer of %lu", i, [self size]), nil;
    MalumAppCommand *c = [[objc_getClass(kind) alloc] init];
    c->_device = _device;
    c->_in = [self retain];
    c->_c = (struct ma_command *)(_mem + [self bytesOf:(NSRange){i, 1}].location);
    return [c autorelease];
}
- (id)indirectRenderCommandAtIndex:(NSUInteger)i { return [self command:"MalumAppRenderCommand" at:i]; }
- (id)indirectComputeCommandAtIndex:(NSUInteger)i { return [self command:"MalumAppComputeCommand" at:i]; }
@end
static id app_indirect(MalumAppDevice *dev, id d, NSUInteger count, NSUInteger options) {
    const NSUInteger kinds = app_u(d, "commandTypes", 0);
    const int compute = (kinds & 96) != 0, mesh = (kinds & 384) != 0; /* concurrent dispatches; draws of meshes */
    const int own = !app_b(d, "inheritBuffers");
    /* the vertex, kernel or mesh function's buffers, the fragment function's and the object function's */
    NSUInteger n[3] = {app_u(d, compute ? "maxKernelBufferBindCount" : "maxVertexBufferBindCount", 0),
                       compute ? 0 : app_u(d, "maxFragmentBufferBindCount", 0), mesh ? app_u(d, "maxObjectBufferBindCount", 0) : 0};
    const NSUInteger meshes = mesh ? app_u(d, "maxMeshBufferBindCount", 0) : 0;
    if (n[0] < meshes) n[0] = meshes;
    for (int i = 0; i < 3; i++) n[i] = own ? n[i] < MA_BUFS ? n[i] : MA_BUFS : 0;
    const NSUInteger stride = sizeof(struct ma_command) + (n[0] + n[1] + n[2]) * sizeof(struct ma_pointer);
    if (!count || count > (1ul << 30) / stride) return app_log("app: no indirect command buffer of %lu commands", count), nil;
    MalumAppIndirect *b = app_buffer_of(objc_getClass("MalumAppIndirect"), dev, sizeof(struct ma_commands) + count * stride, options);
    if (b)
        *(struct ma_commands *)b->_mem = (struct ma_commands){.count = (uint32_t)count, .stride = (uint32_t)stride,
            .buffers = {(uint32_t)n[0], (uint32_t)n[1]}, .objects = (uint32_t)n[2], .inherit = (own ? 0 : MA_INHERIT_BUFFERS) |
                                                                    (app_b(d, "inheritPipelineState") ? MA_INHERIT_PIPELINE : 0)};
    return b;
}

static struct ma_pointer app_pointer(MalumAppBuffer *b, NSUInteger o, uint32_t stride) {
    if (!b) return (struct ma_pointer){0};
    return (struct ma_pointer){b->_id, {(uint32_t)o, (uint32_t)((uint64_t)o >> 32)}, stride};
}
@implementation MalumAppCommand
- (void)dealloc { [_in release]; [super dealloc]; }
- (void)reset { memset(_c, 0, [_in head]->stride); }
- (void)bind:(id)b offset:(NSUInteger)o stride:(uint32_t)t at:(NSUInteger)i of:(int)stage {
    const struct ma_commands *h = [_in head];
    const uint32_t n[3] = {h->buffers[0], h->buffers[1], h->objects}, at[3] = {0, n[0], n[0] + n[1]};
    if (i < n[stage]) _c->buf[at[stage] + i] = app_pointer(b, o, t);
}
- (void)setBarrier { _c->barrier = 1; }
- (void)clearBarrier { _c->barrier = 0; }
@end

@interface MalumAppRenderCommand : MalumAppCommand @end
@implementation MalumAppRenderCommand
- (const char *)protocols { return "MTLIndirectRenderCommand"; }
- (void)setRenderPipelineState:(MalumAppPipeline *)p { _c->pipe = p ? p->_id : 0; }
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bind:b offset:o stride:0 at:i of:0]; }
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o attributeStride:(NSUInteger)t atIndex:(NSUInteger)i {
    [self bind:b offset:o stride:app_stride(t) at:i of:0];
}
- (void)setFragmentBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bind:b offset:o stride:0 at:i of:1]; }
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)ic
          baseInstance:(NSUInteger)bi {
    _c->kind = MA_PRIMITIVES;
    _c->draw.prim = (uint32_t)p;
    _c->draw.start = (uint32_t)s;
    _c->draw.count = (uint32_t)n;
    _c->draw.instances = (uint32_t)ic;
    _c->draw.base_instance = (uint32_t)bi;
}
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)n indexType:(NSUInteger)t indexBuffer:(id)b
            indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)ic baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    [self drawPrimitives:p vertexStart:0 vertexCount:n instanceCount:ic baseInstance:bi];
    _c->kind = MA_INDEXED;
    _c->draw.base_vertex = (uint32_t)bv;
    _c->draw.wide = (uint32_t)t;
    _c->indices = app_pointer(b, o, 0);
}
- (void)drawPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id)b patchIndexBufferOffset:(NSUInteger)o
      instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi tessellationFactorBuffer:(id)f tessellationFactorBufferOffset:(NSUInteger)fo
    tessellationFactorBufferInstanceStride:(NSUInteger)fs {
    const float scale = 1;
    [self drawPrimitives:n vertexStart:s vertexCount:c instanceCount:ic baseInstance:bi];
    _c->kind = MA_PATCH;
    _c->draw.base_vertex = (uint32_t)fs;
    memcpy(&_c->draw.wide, &scale, 4);
    _c->patch_indices = app_pointer(b, o, 0);
    _c->factors = app_pointer(f, fo, 0);
}
- (void)drawIndexedPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id)b
    patchIndexBufferOffset:(NSUInteger)o controlPointIndexBuffer:(id)x controlPointIndexBufferOffset:(NSUInteger)xo
             instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi tessellationFactorBuffer:(id)f
    tessellationFactorBufferOffset:(NSUInteger)fo tessellationFactorBufferInstanceStride:(NSUInteger)fs {
    [self drawPatches:n patchStart:s patchCount:c patchIndexBuffer:b patchIndexBufferOffset:o instanceCount:ic baseInstance:bi
        tessellationFactorBuffer:f tessellationFactorBufferOffset:fo tessellationFactorBufferInstanceStride:fs];
    _c->kind = MA_INDEXED_PATCH;
    _c->indices = app_pointer(x, xo, 0);
}
- (void)setMeshBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bind:b offset:o stride:0 at:i of:0]; }
- (void)setObjectBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bind:b offset:o stride:0 at:i of:2]; }
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { if (i < 8) _c->tgmem[i] = (uint32_t)n; }
- (void)meshes:(uint32_t)kind of:(MTLSize)g object:(MTLSize)o mesh:(MTLSize)m {
    const NSUInteger v[9] = {g.width, g.height, g.depth, o.width, o.height, o.depth, m.width, m.height, m.depth};
    for (int i = 0; i < 3; i++) {
        _c->mesh.grid[i] = (uint32_t)v[i];
        _c->mesh.object_size[i] = (uint32_t)v[3 + i];
        _c->mesh.mesh_size[i] = (uint32_t)v[6 + i];
    }
    _c->kind = kind;
}
- (void)drawMeshThreadgroups:(MTLSize)g threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m {
    [self meshes:MA_MESH_THREADGROUPS of:g object:o mesh:m];
}
- (void)drawMeshThreads:(MTLSize)t threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m {
    [self meshes:MA_MESH_THREADS of:t object:o mesh:m];
}
@end

@interface MalumAppComputeCommand : MalumAppCommand @end
@implementation MalumAppComputeCommand
- (const char *)protocols { return "MTLIndirectComputeCommand"; }
- (void)setComputePipelineState:(MalumAppPipeline *)p { _c->pipe = p ? p->_id : 0; }
- (void)setKernelBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bind:b offset:o stride:0 at:i of:0]; }
- (void)setKernelBuffer:(id)b offset:(NSUInteger)o attributeStride:(NSUInteger)t atIndex:(NSUInteger)i {
    [self bind:b offset:o stride:app_stride(t) at:i of:0];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { if (i < 8) _c->tgmem[i] = (uint32_t)n; }
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h { _c->imageblock = (uint32_t)(w | h << 16); }
- (void)setStageInRegion:(MTLRegion)r { app_region(_c->region, r); }
- (void)dispatch:(uint32_t)kind of:(MTLSize)g by:(MTLSize)s {
    _c->kind = kind;
    _c->dispatch.grid[0] = (uint32_t)g.width;
    _c->dispatch.grid[1] = (uint32_t)g.height;
    _c->dispatch.grid[2] = (uint32_t)g.depth;
    _c->dispatch.size[0] = (uint32_t)s.width;
    _c->dispatch.size[1] = (uint32_t)s.height;
    _c->dispatch.size[2] = (uint32_t)s.depth;
}
- (void)concurrentDispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)s { [self dispatch:MA_THREADGROUPS of:g by:s]; }
- (void)concurrentDispatchThreads:(MTLSize)t threadsPerThreadgroup:(MTLSize)s { [self dispatch:MA_THREADS of:t by:s]; }
@end
