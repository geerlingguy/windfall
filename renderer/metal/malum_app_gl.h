/*
 * SPDX-License-Identifier: MIT
 * OpenGL on the app device: Apple's AppleMetalOpenGLRenderer turns OpenGL into Metal. Its functions carry a program and
 * a state record in place of AIR; Apple's own compiler plug-in makes AIR of the two. Its pipelines are asked for a
 * reflection, which tells it where the plug-in put each texture and buffer. Included by MalumAppMetal.m.
 */
extern void *dlopen(const char *path, int mode);
extern void *dlsym(void *handle, const char *name);
extern void objc_setAssociatedObject(id o, const void *key, id v, uintptr_t policy);
extern id objc_getAssociatedObject(id o, const void *key);

@interface NSObject (MalumAppGLHints)
+ (id)dataWithBytes:(const void *)p length:(NSUInteger)n;
+ (id)array;
- (void)addObject:(id)o;
@end

/* only the OpenGL layer gets these answers, so other programs see no change */
static int app_opengl(void) {
    static int on;
    if (!on)
        on = dlopen("/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer",
                    0x11 /* RTLD_LAZY | RTLD_NOLOAD */) != NULL;
    return on;
}

/* an argument of a shader, as MTLArgument */
@interface MalumAppGLArgument : MalumAppObject {
@public
    NSUInteger _type, _index; /* MTLArgumentType */
    int _isDepth;
}
@end
@implementation MalumAppGLArgument
- (const char *)protocols { return "MTLBinding"; }
- (NSString *)name { return _label; }
- (BOOL)isActive { return YES; }
- (BOOL)isUsed { return YES; }
- (BOOL)isArgument { return YES; }
- (NSUInteger)type { return _type; }
- (NSUInteger)index { return _index; }
- (NSUInteger)arrayLength { return 1; }
- (BOOL)isDepthTexture { return _isDepth ? YES : NO; }
- (NSUInteger)textureDataType { return 3; } /* MTLDataTypeFloat: the layer's shaders read nothing else */
- (NSUInteger)bufferDataType { return 45; } /* MTLDataTypeUChar */
- (id)bufferStructType { return nil; }
@end

@interface MalumAppGLReflection : MalumAppObject {
@public
    id _args[2], _ret[2]; /* of the vertex and the fragment function */
}
@end
@implementation MalumAppGLReflection
- (void)dealloc {
    for (int i = 0; i < 2; i++) [_args[i] release], [_ret[i] release];
    [super dealloc];
}
- (id)vertexArguments { return _args[0]; }
- (id)fragmentArguments { return _args[1]; }
- (id)vertexPluginReturnData { return _ret[0]; }
- (id)fragmentPluginReturnData { return _ret[1]; }
- (id)performanceStatistics { return nil; }
@end

static char gGlAir, gGlArgs, gGlRet; /* keys: what a function was translated to */
static AppLock gGlLock;

/* dlsym's pointers carry a signature in an arm64e process, which a call from arm64 code does not strip */
static void *app_gl_sym(void *lib, const char *name) {
    void *p = lib ? dlsym(lib, name) : NULL;
    if (!p) app_log("app: OpenGL's translator has no %s", name);
    return (void *)((uintptr_t)p & 0x00007FFFFFFFFFFFull);
}
static struct {
    int state; /* 0 not looked for, 1 there, -1 missing */
    void *(*context)(void), *(*translate)(void *, const void *, size_t, const void *, size_t, void **, size_t *);
    void (*context_free)(void *), (*module_free)(void *), (*buffer_free)(void *), (*text_free)(char *);
    char *(*print)(void *);
    void *(*bitcode)(void *);
    const char *(*start)(void *);
    size_t (*size)(void *);
} gGl;
static int app_gl_load(void) {
    if (gGl.state) return gGl.state > 0;
    gGl.state = -1;
    void *l = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib", 2);
    void *p = dlopen("/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32023.dylib", 2);
    void (*start)(void) = app_gl_sym(p, "oglCodeGenServiceInitialize");
    gGl.translate = app_gl_sym(p, "oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData");
    gGl.context = app_gl_sym(l, "LLVMContextCreate");
    gGl.context_free = app_gl_sym(l, "LLVMContextDispose");
    gGl.module_free = app_gl_sym(l, "LLVMDisposeModule");
    gGl.buffer_free = app_gl_sym(l, "LLVMDisposeMemoryBuffer");
    gGl.text_free = app_gl_sym(l, "LLVMDisposeMessage");
    gGl.print = app_gl_sym(l, "LLVMPrintModuleToString");
    gGl.bitcode = app_gl_sym(l, "LLVMWriteBitcodeToMemoryBuffer");
    gGl.start = app_gl_sym(l, "LLVMGetBufferStart");
    gGl.size = app_gl_sym(l, "LLVMGetBufferSize");
    if (!start || !gGl.translate || !gGl.context || !gGl.context_free || !gGl.module_free || !gGl.buffer_free ||
        !gGl.text_free || !gGl.print || !gGl.bitcode || !gGl.start || !gGl.size)
        return 0;
    start();
    gGl.state = 1;
    return 1;
}
static const char *app_gl_find(const char *p, const char *end, const char *what) {
    size_t n = strlen(what);
    for (; p + n <= end; p++)
        if (!memcmp(p, what, n)) return p + n;
    return NULL;
}
/* the arguments in a module's text, such as  !7 = !{i32 2, !"air.texture", !"air.location_index", i32 0, ... */
static id app_gl_arguments(const char *text) {
    static const struct { const char *kind; NSUInteger type; } kinds[] = {
        {"!\"air.buffer\"", 0}, {"!\"air.texture\"", 2}, {"!\"air.sampler\"", 3}};
    id list = [objc_getClass("NSMutableArray") array];
    for (const char *p = text; *p;) {
        const char *end = p;
        while (*end && *end != '\n') end++;
        for (unsigned k = 0; *p == '!' && k < 3; k++) {
            if (!app_gl_find(p, end, kinds[k].kind)) continue;
            const char *at = app_gl_find(p, end, "!\"air.location_index\", i32 "), *name = app_gl_find(p, end, "!\"air.arg_name\", !\"");
            const char *type = app_gl_find(p, end, "!\"air.arg_type_name\", !\"");
            if (!at || !name) break;
            MalumAppGLArgument *a = [[MalumAppGLArgument alloc] init];
            a->_type = kinds[k].type;
            for (; *at >= '0' && *at <= '9'; at++) a->_index = a->_index * 10 + (NSUInteger)(*at - '0');
            char s[128];
            size_t n = 0;
            while (name < end && *name != '"' && n < sizeof s - 1) s[n++] = *name++;
            s[n] = 0;
            a->_label = [app_str(s) copy];
            a->_isDepth = type && app_gl_find(type, type + 5 < end ? type + 5 : end, "depth") != NULL;
            [list addObject:a];
            [a release];
            break;
        }
        p = *end ? end + 1 : end;
    }
    return list;
}
/* a function's AIR; the OpenGL layer's is made on first use and kept with the function */
static id app_air(id fn) {
    id ir, state = app_o(fn, "pluginData");
    if (!state || (uint32_t)app_u(fn, "bitcodeType", 0) != 1 || !(ir = app_o(fn, "bitcodeDataInternal"))) return app_o(fn, "bitcodeData");
    os_unfair_lock_lock(&gGlLock);
    id air = objc_getAssociatedObject(fn, &gGlAir);
    if (!air && app_gl_load()) {
        void *ret = NULL, *cx = gGl.context();
        size_t n = 0;
        void *m = gGl.translate(cx, [ir bytes], [ir length], [state bytes], [state length], &ret, &n);
        if (m) {
            id data = objc_getClass("NSData");
            char *text = gGl.print(m);
            void *b = gGl.bitcode(m);
            air = [data dataWithBytes:gGl.start(b) length:gGl.size(b)];
            objc_setAssociatedObject(fn, &gGlArgs, app_gl_arguments(text), 0x301 /* OBJC_ASSOCIATION_RETAIN */);
            if (ret && n) objc_setAssociatedObject(fn, &gGlRet, [data dataWithBytes:ret length:n], 0x301);
            objc_setAssociatedObject(fn, &gGlAir, air, 0x301);
            gGl.text_free(text);
            gGl.buffer_free(b);
            gGl.module_free(m);
        } else app_log("app: OpenGL's translator refused a shader");
        gGl.context_free(cx);
    }
    os_unfair_lock_unlock(&gGlLock);
    return air;
}
/* what the OpenGL layer needs to know of a pipeline that was just made; nil for other pipelines */
static id app_gl_reflection(MalumAppDevice *dev, id desc) {
    id fn[2] = {app_o(desc, "vertexFunction"), app_o(desc, "fragmentFunction")};
    MalumAppGLReflection *r = nil;
    for (int i = 0; i < 2; i++) {
        id args = fn[i] ? objc_getAssociatedObject(fn[i], &gGlArgs) : nil;
        if (!args) continue;
        if (!r) r = [[[MalumAppGLReflection alloc] init] autorelease], r->_device = dev;
        r->_args[i] = [args retain];
        r->_ret[i] = [objc_getAssociatedObject(fn[i], &gGlRet) retain];
    }
    return r;
}
