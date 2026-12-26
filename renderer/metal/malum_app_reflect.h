/*
 * SPDX-License-Identifier: MIT
 * A pipeline's reflection: what its functions' arguments are, by name, down to the members of structs. VFX (Weather's
 * clouds) binds by it. The renderer reads it from the AIR (MA_REFLECT). Included by MalumAppMetal.m.
 */
@interface MTLType : NSObject @end
@interface MTLStructType : MTLType @end
@interface MTLStructMember : NSObject @end
@interface MTLArrayType : MTLType @end
@interface MTLPointerType : MTLType @end
@interface MTLTextureReferenceType : MTLType @end
@interface MTLRenderPipelineReflection : NSObject @end
@interface MTLComputePipelineReflection : NSObject @end

/* a type and what belongs to it; `t` is the object's own copy of the renderer's node */
#define APP_REFLECT_TYPE(name, base) \
    @interface name : base { @public struct ma_node _t; id _inner; } @end \
    @implementation name \
    RAVYN_RESOLVE_FALLBACK \
    - (void)dealloc { [_inner release]; [super dealloc]; } \
    - (NSUInteger)dataType { return _t.type; }

#define APP_DATA_STRUCT 1u
#define APP_DATA_ARRAY 2u
#define APP_DATA_TEXTURE 58u
#define APP_DATA_POINTER 60u
#define APP_KIND_PAYLOAD 34u
#define APP_KIND_ATTRIBUTE 0xffffu
/* _inner of a node with that data type */
#define APP_INNER(type_) (_t.type == (type_) ? _inner : nil)

/* _inner: its members */
static BOOL app_member_holds_resources(id member);
APP_REFLECT_TYPE(MalumAppStructType, MTLStructType)
- (id)members { return _inner; }
- (BOOL)holdsResources {
    for (NSUInteger i = 0; i < [_inner count]; i++)
        if (app_member_holds_resources([_inner objectAtIndex:i])) return YES;
    return NO;
}
- (id)memberByName:(NSString *)n {
    const char *want = [n UTF8String];
    for (NSUInteger i = 0; want && i < [_inner count]; i++) {
        id m = [_inner objectAtIndex:i];
        if (!strcmp([[m name] UTF8String], want)) return m;
    }
    return nil;
}
@end
APP_REFLECT_TYPE(MalumAppTextureType, MTLTextureReferenceType)
- (NSUInteger)textureType { return _t.texture_type; }
- (NSUInteger)textureDataType { return _t.texture_data; }
- (NSUInteger)access { return _t.access; }
- (BOOL)isDepthTexture { return _t.depth ? YES : NO; }
@end
/* textures, buffers and the like, or a struct that holds some */
static BOOL app_holds_resources(id inner, const struct ma_node *n) {
    static const uint32_t kinds[] = {APP_DATA_TEXTURE, 59, APP_DATA_POINTER, 78, 79, 80, 115, 116, 117, 118};
    for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++)
        if (n->type == kinds[i]) return YES;
    return [inner holdsResources];
}
/* _t is the element's or pointee's node with, for an array or pointer, that node's own fields in _of */
@interface MalumAppArrayType : MTLArrayType { @public struct ma_node _t, _of; id _inner; } @end
@implementation MalumAppArrayType
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { [_inner release]; [super dealloc]; }
- (NSUInteger)dataType { return APP_DATA_ARRAY; }
- (NSUInteger)arrayLength { return _of.count; }
- (NSUInteger)stride { return _of.index_stride && app_holds_resources(_inner, &_t) ? 0 : _of.stride; } /* as Metal says it */
- (BOOL)holdsResources { return app_holds_resources(_inner, &_t); }
- (NSUInteger)argumentIndexStride { return _of.index_stride; }
- (NSUInteger)elementType { return _t.type; }
- (id)elementStructType { return APP_INNER(APP_DATA_STRUCT); }
- (id)elementArrayType { return APP_INNER(APP_DATA_ARRAY); }
- (id)elementTextureReferenceType { return APP_INNER(APP_DATA_TEXTURE); }
- (id)elementPointerType { return APP_INNER(APP_DATA_POINTER); }
@end
@interface MalumAppPointerType : MTLPointerType { @public struct ma_node _t, _of; id _inner; } @end
@implementation MalumAppPointerType
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { [_inner release]; [super dealloc]; }
- (NSUInteger)dataType { return APP_DATA_POINTER; }
- (NSUInteger)access { return _of.access; }
- (NSUInteger)alignment { return _of.align; }
- (NSUInteger)dataSize { return _of.size; }
- (BOOL)elementIsArgumentBuffer { return _of.argument_buffer ? YES : NO; }
- (NSUInteger)elementType { return _t.type; }
- (id)elementStructType { return APP_INNER(APP_DATA_STRUCT); }
- (id)elementArrayType { return APP_INNER(APP_DATA_ARRAY); }
@end
@interface MalumAppStructMember : MTLStructMember { @public struct ma_node _t; id _inner, _name; } @end
@implementation MalumAppStructMember
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { [_inner release]; [_name release]; [super dealloc]; }
- (NSString *)name { return _name; }
- (NSUInteger)offset { return _t.offset; }
- (NSUInteger)dataType { return _t.type; }
- (NSUInteger)argumentIndex { return _t.index; }
- (id)structType { return APP_INNER(APP_DATA_STRUCT); }
- (id)arrayType { return APP_INNER(APP_DATA_ARRAY); }
- (id)textureReferenceType { return APP_INNER(APP_DATA_TEXTURE); }
- (id)pointerType { return APP_INNER(APP_DATA_POINTER); }
- (id)tensorReferenceType { return nil; }
@end
static BOOL app_member_holds_resources(id member) {
    const MalumAppStructMember *m = member;
    return app_holds_resources(m->_inner, &m->_t);
}
/* the member with that [[id(n)]] in an argument buffer, looked for in the structs and arrays inside it too, the object of
 * its type, and where it is */
static int app_reflect_find(MalumAppStructType *s, NSUInteger id_, struct ma_node *found, id *type, NSUInteger *at);
static int app_reflect_find_in(id inner, const struct ma_node *n, NSUInteger id_, struct ma_node *found, id *type, NSUInteger *at) {
    if (n->type == APP_DATA_STRUCT) return app_reflect_find(inner, id_, found, type, at);
    if (n->type == APP_DATA_ARRAY) {
        MalumAppArrayType *a = inner;
        NSUInteger ids = a->_of.index_stride, i = ids ? id_ / ids : a->_of.count, inside = 0;
        if (i >= a->_of.count || !app_reflect_find_in(a->_inner, &a->_t, id_ - i * ids, found, type, &inside)) return 0;
        *at += i * (a->_of.stride ? a->_of.stride : 8) + inside;
        return 1;
    }
    if (id_) return 0;
    *found = *n;
    *type = inner;
    return 1;
}
static int app_reflect_find(MalumAppStructType *s, NSUInteger id_, struct ma_node *found, id *type, NSUInteger *at) {
    id members = [s members];
    for (NSUInteger i = 0; i < [members count]; i++) {
        MalumAppStructMember *m = [members objectAtIndex:i];
        NSUInteger inside = 0;
        if (id_ < m->_t.index || !app_reflect_find_in(m->_inner, &m->_t, id_ - m->_t.index, found, type, &inside)) continue;
        *at += m->_t.offset + inside;
        return 1;
    }
    return 0;
}
/* an argument: MTLBinding with the methods of all its kinds, and the older MTLArgument's */
@interface MalumAppBinding : MalumAppObject { @public struct ma_node _t; id _inner; int _implied; } @end
@implementation MalumAppBinding
- (const char *)protocols {
    return _t.kind == 0 ? "MTLBinding MTLBufferBinding" : _t.kind == 1 ? "MTLBinding MTLThreadgroupBinding" :
           _t.kind == 2 ? "MTLBinding MTLTextureBinding" :
           _t.kind == APP_KIND_PAYLOAD ? "MTLBinding MTLObjectPayloadBinding" : "MTLBinding";
}
- (void)dealloc { [_inner release]; [super dealloc]; }
- (NSString *)name { return _label; }
- (NSUInteger)type { return _t.kind; }
- (NSUInteger)index { return _t.index; } /* a payload's is 0xffffffff, as Metal has it */
- (NSUInteger)access { return _t.access; }
- (BOOL)isUsed { return _t.used ? YES : NO; }
- (BOOL)isActive { return [self isUsed]; }
- (BOOL)isArgument { return _implied ? NO : YES; }
- (NSUInteger)arrayLength { return _t.count; }
- (NSUInteger)bufferAlignment { return _t.align; }
- (NSUInteger)bufferDataSize { return _t.size; }
- (NSUInteger)bufferDataType { return _t.type == APP_DATA_POINTER ? [_inner elementType] : 0; }
- (id)bufferStructType { return _t.type == APP_DATA_POINTER ? [_inner elementStructType] : nil; }
- (id)bufferPointerType { return APP_INNER(APP_DATA_POINTER); }
- (NSUInteger)threadgroupMemoryAlignment { return _t.align; }
- (NSUInteger)threadgroupMemoryDataSize { return _t.size; }
- (NSUInteger)objectPayloadAlignment { return _t.align; }
- (NSUInteger)objectPayloadDataSize { return _t.size; }
- (NSUInteger)textureType { return _t.texture_type; }
- (NSUInteger)textureDataType { return _t.texture_data; }
- (BOOL)isDepthTexture { return _t.depth ? YES : NO; }
@end

/* the renderer's answer, checked before anything follows an index in it */
struct app_reflected {
    const struct ma_node *node;
    const char *names;
    uint32_t nodes, bytes;
};
static id app_reflect_string(const struct app_reflected *r, uint32_t at) { return app_str(at < r->bytes ? r->names + at : ""); }
static id app_reflect_inner(const struct app_reflected *r, const struct ma_node *n, int depth);
/* what `n` holds or points to, for the _t and _inner of an array's or pointer's object */
static id app_reflect_child(const struct app_reflected *r, const struct ma_node *n, struct ma_node *t, int depth) {
    if (!n->child || n->child >= r->nodes) return nil;
    *t = r->node[n->child];
    return app_reflect_inner(r, t, depth + 1);
}
/* the object that describes a node's type: nil for a plain value. The caller owns it */
static id app_reflect_inner(const struct app_reflected *r, const struct ma_node *n, int depth) {
    if (depth > 64) return nil;
    if (n->type == APP_DATA_STRUCT && n->child) {
        MalumAppStructType *s = [[MalumAppStructType alloc] init];
        s->_t = *n;
        id list = [objc_getClass("NSMutableArray") array];
        for (uint32_t i = n->child, left = r->nodes; i && i < r->nodes && left; i = r->node[i].next, left--) {
            MalumAppStructMember *m = [[MalumAppStructMember alloc] init];
            m->_t = r->node[i];
            m->_name = [app_reflect_string(r, m->_t.name) copy];
            m->_inner = app_reflect_inner(r, &r->node[i], depth + 1);
            [list addObject:m];
            [m release];
        }
        s->_inner = [list copy];
        return s;
    }
    if (n->type == APP_DATA_ARRAY) {
        MalumAppArrayType *a = [[MalumAppArrayType alloc] init];
        a->_of = *n;
        a->_inner = app_reflect_child(r, n, &a->_t, depth);
        return a;
    }
    if (n->type == APP_DATA_POINTER) {
        MalumAppPointerType *p = [[MalumAppPointerType alloc] init];
        p->_of = *n;
        p->_inner = app_reflect_child(r, n, &p->_t, depth);
        return p;
    }
    if (n->type == APP_DATA_TEXTURE) {
        MalumAppTextureType *t = [[MalumAppTextureType alloc] init];
        t->_t = *n;
        return t;
    }
    return nil;
}
/* the buffers that a function's [[stage_in]] is read from, which Metal lists as arguments too, numbered in their order */
static void app_reflect_streams(MalumAppDevice *dev, const struct app_reflected *r, id vd, const char *prefix, id list) {
    id at = app_o(vd, "attributes"), la = app_o(vd, "layouts");
    uint32_t used = 0, number = 0;
    for (uint32_t i = r->node[0].next, left = r->nodes; at && i && i < r->nodes && left; i = r->node[i].next, left--) {
        const struct ma_node *n = &r->node[i];
        if (n->kind != APP_KIND_ATTRIBUTE || !n->used || n->index > 30) continue;
        id a = [at objectAtIndexedSubscript:n->index];
        NSUInteger b = app_u(a, "bufferIndex", 0);
        if (app_u(a, "format", 0) && b < 31) used |= 1u << b;
    }
    for (uint32_t b = 0; b < 31; b++) {
        if (!(used >> b & 1)) continue;
        MalumAppBinding *x = [[MalumAppBinding alloc] init];
        MalumAppPointerType *p = [[MalumAppPointerType alloc] init];
        char name[32];
        snprintf(name, sizeof name, "%s.%u", prefix, number++);
        x->_device = dev;
        x->_implied = 1;
        x->_label = [app_str(name) copy];
        x->_t = (struct ma_node){.type = APP_DATA_POINTER, .index = b, .used = 1, .count = 1, .align = 4,
                                 .size = (uint32_t)app_u([la objectAtIndexedSubscript:b], "stride", 0)};
        p->_of = x->_t;
        p->_t.type = APP_DATA_STRUCT;
        x->_inner = p;
        [list addObject:x];
        [x release];
    }
}
/* the arguments of a function as MTLBindings; vd: its vertex or stage input descriptor. nil without a function or an answer */
static id app_bindings(MalumAppDevice *dev, id fn, id vd) {
    id bc = app_o(fn, "bitcodeData"), list = nil;
    const char *name = [[fn name] UTF8String];
    size_t n = [bc length], len = 0;
    char err[500] = "no AIR";
    uint8_t *reply = NULL;
    if (!fn) return nil;
    if (n) {
        struct ma_args *m = calloc(1, sizeof *m + n + 8);
        m->h = (struct ma_cmd){MA_REFLECT, (uint32_t)(sizeof *m + n)};
        m->code_len = (uint32_t)n;
        snprintf(m->name, sizeof m->name, "%s", name ? name : "");
        memcpy(m + 1, [bc bytes], n);
        os_unfair_lock_lock(&gApp.lock);
        if (app_request((const uint8_t *)m, (m->h.len + 7u) & ~7u)) snprintf(err, sizeof err, "the renderer is gone");
        else if (gApp.ctl->status) snprintf(err, sizeof err, "%s", gApp.ctl->err);
        else if ((len = gApp.ctl->out_len) <= MA_DATA_SIZE && (reply = malloc(len))) memcpy(reply, gApp.data, len);
        os_unfair_lock_unlock(&gApp.lock);
        free(m);
    }
    const struct ma_reflected *h = (const struct ma_reflected *)reply;
    if (h && len >= sizeof *h && h->nodes && h->names && h->nodes <= len / sizeof(struct ma_node) &&
        sizeof *h + h->nodes * sizeof(struct ma_node) + h->names == len && !reply[len - 1]) {
        struct app_reflected r = {(const struct ma_node *)(h + 1), (const char *)((const struct ma_node *)(h + 1) + h->nodes),
                                  h->nodes, h->names};
        list = [objc_getClass("NSMutableArray") array];
        if (vd) app_reflect_streams(dev, &r, vd, [fn functionType] == 3 ? "stageInBuffer" : "vertexBuffer", list);
        for (uint32_t i = r.node[0].next, left = r.nodes; i && i < r.nodes && left; i = r.node[i].next, left--) {
            if (r.node[i].kind == APP_KIND_ATTRIBUTE) continue;
            MalumAppBinding *b = [[MalumAppBinding alloc] init];
            b->_device = dev;
            b->_t = r.node[i];
            b->_label = [app_reflect_string(&r, b->_t.name) copy];
            b->_inner = app_reflect_inner(&r, &r.node[i], 0);
            [list addObject:b];
            [b release];
        }
    } else app_log("app: no reflection of %s: %s", name ? name : "?", reply ? "a reply that makes no sense" : err);
    free(reply);
    return list;
}

@interface MalumAppRenderReflection : MTLRenderPipelineReflection { @public id _args[5]; } @end /* vertex, fragment, tile, object, mesh */
@implementation MalumAppRenderReflection
RAVYN_RESOLVE_FALLBACK
- (void)dealloc {
    for (int i = 0; i < 5; i++) [_args[i] release];
    [super dealloc];
}
- (id)vertexBindings { return _args[0]; }
- (id)fragmentBindings { return _args[1]; }
- (id)tileBindings { return _args[2]; }
- (id)vertexArguments { return _args[0]; }
- (id)fragmentArguments { return _args[1]; }
- (id)tileArguments { return _args[2]; }
- (id)objectBindings { return _args[3]; }
- (id)meshBindings { return _args[4]; }
- (id)performanceStatistics { return nil; }
@end
@interface MalumAppComputeReflection : MTLComputePipelineReflection { @public id _args; } @end
@implementation MalumAppComputeReflection
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { [_args release]; [super dealloc]; }
- (id)bindings { return _args; }
- (id)arguments { return _args; }
- (id)performanceStatistics { return nil; }
@end
#define APP_WANTS_REFLECTION(options) ((options) != 0) /* as Metal has it, whatever the option */
/* of a pipeline made from the descriptor `d`; nil when nothing can be said */
static id app_render_reflection(MalumAppDevice *dev, id d, NSUInteger options) {
    if (!APP_WANTS_REFLECTION(options)) return nil;
    MalumAppRenderReflection *r = [[[MalumAppRenderReflection alloc] init] autorelease];
    static const char *const stages[] = {"vertexFunction", "fragmentFunction", "tileFunction", "objectFunction", "meshFunction"};
    for (int i = 0; i < 5; i++) {
        id fn = app_o(d, stages[i]), list = app_bindings(dev, fn, i ? nil : app_o(d, "vertexDescriptor"));
        if (fn && !list) return nil;
        r->_args[i] = list ? [list copy] : [[objc_getClass("NSArray") alloc] init]; /* no stage: no bindings */
    }
    return r;
}
static id app_compute_reflection(MalumAppDevice *dev, id fn, id input, NSUInteger options) {
    id args = APP_WANTS_REFLECTION(options) ? app_bindings(dev, fn, input) : nil;
    if (!args) return nil;
    MalumAppComputeReflection *r = [[[MalumAppComputeReflection alloc] init] autorelease];
    r->_args = [args copy];
    return r;
}
