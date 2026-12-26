/*
 * SPDX-License-Identifier: MIT
 */

/*
 * Ray tracing for apps: acceleration structures, and the encoder that builds them. The renderer has their memory and builds
 * them (rwa/malum_rays.h); here are their IDs, and Metal's descriptors read into its commands. Included by MalumAppMetal.m.
 */
@interface MalumAppRays : MalumAppResource @end
@implementation MalumAppRays
- (const char *)protocols { return "MTLAccelerationStructure MTLResource MTLAllocation"; }
- (NSUInteger)size { return _bytes; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){_id}; } /* what an indirect instance descriptor holds */
@end

static MalumAppRays *app_rays(MalumAppDevice *dev, NSUInteger size) {
    MalumAppRays *a = [[MalumAppRays alloc] init];
    a->_device = dev;
    a->_bytes = (size + 255) & ~255ul;
    a->_options = 2 << 4; /* private */
    a->_id = app_id();
    struct ma_rays m = {{MA_RAYS, sizeof m}, a->_id, 0};
    app_setup(&m, sizeof m);
    return a;
}

/* What the renderer will need at most: ma_rays_most() */
static MTLAccelerationStructureSizes app_rays_sizes(id desc) {
    uint64_t primitives = 0, data = 0, instances = 0;
    id all = app_o(desc, "geometryDescriptors");
    for (NSUInteger i = 0, n = [all count]; i < n; i++) {
        id g = [all objectAtIndexedSubscript:i];
        const uint64_t k = app_u(g, "triangleCount", 0) + app_u(g, "boundingBoxCount", 0);
        primitives += k;
        data += k * ((app_u(g, "primitiveDataElementSize", 0) + 15) & ~15ul) + 16; /* 16: for its function table offset */
    }
    if (!all) instances = app_u(desc, "instanceCount", app_u(desc, "maxInstanceCount", 0));
    const NSUInteger size = (NSUInteger)ma_rays_most(primitives, data, instances);
    /* no scratch memory is used, but apps make a buffer of this size, and none can have 0 bytes */
    return (MTLAccelerationStructureSizes){size, 256, 256};
}

@interface MalumAppBuild : MalumAppEncoder @end
@implementation MalumAppBuild
- (const char *)protocols { return "MTLAccelerationStructureCommandEncoder MTLCommandEncoder"; }
- (struct ma_bind)from:(id)desc buffer:(const char *)buffer offset:(const char *)offset {
    MalumAppBuffer *b = app_o(desc, buffer);
    [_cb keep:b wrote:0];
    return (struct ma_bind){b ? b->_id : 0, 0, b ? app_u(desc, offset, 0) : 0};
}
/* false for a geometry that is not supported */
- (int)geometry:(id)g into:(struct ma_rays_geometry *)to {
    const int boxes = [g respondsToSelector:sel_registerName("boundingBoxBuffer")];
    if (!boxes && ![g respondsToSelector:sel_registerName("vertexBuffer")]) {
        app_log("app: an acceleration structure of %s is not supported", object_getClassName(g));
        return 0;
    }
    memset(to, 0, sizeof *to);
    to->boxes = (uint32_t)boxes;
    to->opaque = (uint32_t)app_b(g, "opaque");
    to->count = (uint32_t)app_u(g, boxes ? "boundingBoxCount" : "triangleCount", 0);
    to->stride = (uint32_t)app_u(g, boxes ? "boundingBoxStride" : "vertexStride", 0);
    to->vertices = boxes ? [self from:g buffer:"boundingBoxBuffer" offset:"boundingBoxBufferOffset"]
                         : [self from:g buffer:"vertexBuffer" offset:"vertexBufferOffset"];
    to->data = [self from:g buffer:"primitiveDataBuffer" offset:"primitiveDataBufferOffset"];
    to->data_stride = (uint32_t)app_u(g, "primitiveDataStride", 0);
    to->data_size = (uint32_t)app_u(g, "primitiveDataElementSize", 0);
    to->table_offset = (uint32_t)app_u(g, "intersectionFunctionTableOffset", 0);
    if (boxes) return 1;
    to->format = (uint32_t)app_u(g, "vertexFormat", 30);
    to->index_wide = app_u(g, "indexType", 0) == 1;
    to->indices = [self from:g buffer:"indexBuffer" offset:"indexBufferOffset"];
    to->transform = [self from:g buffer:"transformationMatrixBuffer" offset:"transformationMatrixBufferOffset"];
    if (to->transform.id && app_u(g, "transformationMatrixLayout", 0)) {
        app_log("app: an acceleration structure with row-major matrices is not supported");
        return 0;
    }
    return 1;
}
- (void)buildAccelerationStructure:(MalumAppRays *)a descriptor:(id)desc scratchBuffer:(id)s scratchBufferOffset:(NSUInteger)so {
    (void)s; (void)so;
    if (!a || !desc) return;
    id geometries = app_o(desc, "geometryDescriptors"), list = app_o(desc, "instancedAccelerationStructures");
    const int instances = [desc respondsToSelector:sel_registerName("instanceDescriptorBuffer")];
    if (app_o(desc, "instanceCountBuffer")) {
        app_log("app: an acceleration structure whose number of instances is in a buffer is not supported");
        return;
    }
    if (instances && app_u(desc, "instanceTransformationMatrixLayout", 0)) {
        app_log("app: an acceleration structure with row-major matrices is not supported");
        return;
    }
    const NSUInteger n = [instances ? list : geometries count];
    const size_t each = instances ? sizeof(uint32_t) : sizeof(struct ma_rays_geometry), bytes = (sizeof(struct ma_rays_build) + n * each + 7) & ~7ul;
    struct ma_rays_build *m = calloc(1, bytes);
    if (!m) return;
    m->h = (struct ma_cmd){MA_RAYS_BUILD, (uint32_t)bytes};
    m->id = a->_id;
    m->kind = instances ? MA_RAYS_INSTANCES : MA_RAYS_GEOMETRIES;
    m->count = (uint32_t)n;
    int ok = 1;
    if (instances) {
        const struct ma_bind at = [self from:desc buffer:"instanceDescriptorBuffer" offset:"instanceDescriptorBufferOffset"];
        m->buffer = at.id;
        m->offset = at.offset;
        m->instances = (uint32_t)app_u(desc, "instanceCount", 0);
        m->type = (uint32_t)app_u(desc, "instanceDescriptorType", 0);
        m->stride = (uint32_t)app_u(desc, "instanceDescriptorStride", 0);
        for (NSUInteger i = 0; i < n; i++) {
            MalumAppRays *b = [list objectAtIndexedSubscript:i];
            ((uint32_t *)(m + 1))[i] = b->_id;
            [_cb keep:b wrote:0];
        }
    } else
        for (NSUInteger i = 0; i < n && ok; i++)
            ok = [self geometry:[geometries objectAtIndexedSubscript:i] into:(struct ma_rays_geometry *)(m + 1) + i];
    if (ok) {
        [_cb keep:a wrote:1];
        [_cb put:m size:bytes];
    }
    free(m);
}
/* built anew: the renderer has no refit, and a build gives rays at least as good a structure */
- (void)refitAccelerationStructure:(MalumAppRays *)a descriptor:(id)desc destination:(MalumAppRays *)to scratchBuffer:(id)s
               scratchBufferOffset:(NSUInteger)so {
    [self buildAccelerationStructure:to ? to : a descriptor:desc scratchBuffer:s scratchBufferOffset:so];
}
- (void)refitAccelerationStructure:(id)a descriptor:(id)desc destination:(id)to scratchBuffer:(id)s scratchBufferOffset:(NSUInteger)so
                           options:(NSUInteger)o {
    (void)o; /* vertices, and primitive data: both are read again */
    [self refitAccelerationStructure:a descriptor:desc destination:to scratchBuffer:s scratchBufferOffset:so];
}
- (void)copyAccelerationStructure:(MalumAppRays *)a toAccelerationStructure:(MalumAppRays *)to {
    if (!a || !to) return;
    struct ma_rays_copy m = {{MA_RAYS_COPY, sizeof m}, a->_id, to->_id};
    [_cb keep:a wrote:0];
    [_cb keep:to wrote:1];
    [_cb put:&m size:sizeof m];
}
- (void)copyAndCompactAccelerationStructure:(id)a toAccelerationStructure:(id)to { [self copyAccelerationStructure:a toAccelerationStructure:to]; }
- (void)writeCompactedAccelerationStructureSize:(MalumAppRays *)a toBuffer:(MalumAppBuffer *)b offset:(NSUInteger)o sizeDataType:(NSUInteger)t {
    if (!a || !b) return;
    struct ma_rays_size m = {{MA_RAYS_SIZE, sizeof m}, a->_id, b->_id, o, t == 85, 0}; /* MTLDataTypeULong; or UInt */
    [_cb keep:a wrote:0];
    [_cb keep:b wrote:1];
    [_cb put:&m size:sizeof m];
}
- (void)writeCompactedAccelerationStructureSize:(id)a toBuffer:(id)b offset:(NSUInteger)o {
    [self writeCompactedAccelerationStructureSize:a toBuffer:b offset:o sizeDataType:33];
}
@end
