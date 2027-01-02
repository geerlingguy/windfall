/* The Metal plug-in WindowServer loads (RavynV3DMetal.bundle; AddonDesktop.bundle on the Pi).
 *
 * It started as Malum's plug-in for the Raspberry Pi 5's V3D and keeps that one's class names. Render passes, draws,
 * compute and textures go to malum_gpud, which draws them on the Radeon; every buffer and texture here is plain memory.
 * The CPU compositor below draws the passes the renderer doesn't take. Apps get the device in MalumAppMetal.m.
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>

typedef _Bool BOOL; /* as on arm64: methods declare 'B', which callers such as objc2 check */
#define YES ((BOOL)1)
#define NO  ((BOOL)0)
#ifndef nil
#define nil ((id)0)
#endif
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;

typedef struct { NSUInteger x, y, z; } MTLOrigin;
typedef struct { NSUInteger width, height, depth; } MTLSize;
typedef struct { MTLOrigin origin; MTLSize size; } MTLRegion;
typedef struct _NSRange { NSUInteger location, length; } NSRange;
typedef struct { NSUInteger size, align; } MTLSizeAndAlign;
typedef struct MTLResourceID { uint64_t _impl; } MTLResourceID; /* named: a caller may check the type */
typedef struct { NSUInteger accelerationStructureSize, buildScratchBufferSize, refitScratchBufferSize; } MTLAccelerationStructureSizes;
typedef struct { double red, green, blue, alpha; } MTLClearColor;
typedef struct { double originX, originY, width, height, znear, zfar; } MTLViewport;
typedef struct { NSUInteger x, y, width, height; } MTLScissorRect;

#define KERN_SUCCESS 0
#define kIOMapAnywhere 0x00000001u

extern mach_port_t mach_task_self_;
#define mach_task_self() mach_task_self_
extern const char *getprogname(void);
extern char *getenv(const char *name);
extern int strcmp(const char *a, const char *b);
static inline int ravyn_has_prefix(const char *s, const char *p) {
    if (!s || !p) return 0;
    while (*p) { if (*s++ != *p++) return 0; }
    return 1;
}
extern void *malloc(size_t n);
extern void *realloc(void *p, size_t n);
extern void *calloc(size_t n, size_t sz);
extern void free(void *p);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern int memcmp(const void *a, const void *b, size_t n);
extern int printf(const char *fmt, ...);

extern kern_return_t IORegistryEntryGetRegistryEntryID(mach_port_t entry, uint64_t *entryID);
extern kern_return_t IORegistryEntryGetProperty(mach_port_t entry, const char *name, char *buffer, uint32_t *size);
extern uint32_t IOSurfaceGetID(void *surface);
extern kern_return_t IOSurfaceLock(void *surface, uint32_t options, uint32_t *seed);
extern kern_return_t IOSurfaceUnlock(void *surface, uint32_t options, uint32_t *seed);
extern void *IOSurfaceGetBaseAddress(void *surface);
extern uint32_t IOSurfaceGetSeed(void *surface);
extern void *IOSurfaceCreate(id properties);
extern size_t IOSurfaceGetWidth(void *surface);
extern size_t IOSurfaceGetHeight(void *surface);
extern size_t IOSurfaceGetBytesPerRow(void *surface);
extern size_t IOSurfaceGetBytesPerElement(void *surface);
extern size_t IOSurfaceGetBytesPerElementOfPlane(void *surface, size_t planeIndex);
extern size_t IOSurfaceGetAllocSize(void *surface);
extern size_t IOSurfaceGetPlaneCount(void *surface);
extern void *IOSurfaceGetBaseAddressOfPlane(void *surface, size_t planeIndex);
extern size_t IOSurfaceGetWidthOfPlane(void *surface, size_t planeIndex);
extern size_t IOSurfaceGetHeightOfPlane(void *surface, size_t planeIndex);
extern size_t IOSurfaceGetBytesPerRowOfPlane(void *surface, size_t planeIndex);
extern void *CFRetain(void *cf);
extern void CFRelease(void *cf);

#include "malum_gpu_proto.h"
#include "malum_frame.h"
#include "malum_pending.h"

@class NSString, NSArray, NSError, Protocol, NSMethodSignature, NSInvocation;
extern const char *protocol_getName(Protocol *p);
extern id objc_getClass(const char *name);
extern const char *sel_getName(SEL sel);
extern SEL sel_registerName(const char *name);
extern id objc_msgSend(id self, SEL op, ...);
extern const char *object_getClassName(id obj);
extern void *_os_log_default_sym __asm__("__os_log_default");
extern void _os_log_impl(void *dso, void *log, uint8_t type, const char *format, uint8_t *buf, uint32_t size);
extern char __dso_handle[];
extern int snprintf(char *str, size_t size, const char *fmt, ...);
extern int open(const char *path, int oflag, ...);
extern long write(int fd, const void *buf, size_t count);
extern int close(int fd);
extern int getpid(void);
extern size_t strlen(const char *s);
extern int mkdir(const char *path, uint16_t mode);
extern int chmod(const char *path, uint16_t mode);
extern int fchmod(int fd, uint16_t mode);

typedef struct {
    const char *dli_fname;
    void *dli_fbase;
    const char *dli_sname;
    void *dli_saddr;
} RavynDlInfo;
extern int dladdr(const void *addr, RavynDlInfo *info);

typedef struct {
    int si_signo, si_errno, si_code;
    int si_pid;
    unsigned int si_uid;
    int si_status;
    void *si_addr;
    long si_value;
    long si_band;
    unsigned long __pad[7];
} RavynSigInfo;

typedef struct {
    void (*sa_sigaction)(int, RavynSigInfo *, void *);
    unsigned int sa_mask;
    int sa_flags;
} RavynSigAction;
extern int sigaction(int sig, const RavynSigAction *act, RavynSigAction *oact);

/* Darwin arm64 ucontext_t -> mcontext64_t layout */
struct RavynArm64ThreadState {
    uint64_t x[29];
    uint64_t fp, lr, sp, pc;
    uint32_t cpsr, pad;
};
struct RavynMContext64 {
    uint64_t far;
    uint32_t esr, exc;
    struct RavynArm64ThreadState ss;
};
struct RavynUContext64 {
    int uc_onstack;
    unsigned int uc_sigmask;
    void *uc_sp;
    size_t uc_sz;
    int uc_flags;
    void *uc_link;
    size_t uc_mcsize;
    struct RavynMContext64 *uc_mcontext;
};

static void ravyn_crash_handler(int sig, RavynSigInfo *si, void *uctx) {
    int fd = open("/private/tmp/ravyn_crash.log", 0x0209, 0666);
    if (fd >= 0) {
        const char *prog = getprogname();
        if (!prog) prog = "?";
        uint64_t pc = 0, lr = 0, fp = 0, far = 0;
        uint32_t esr = 0;
        if (uctx) {
            struct RavynUContext64 *uc = (struct RavynUContext64 *)uctx;
            if (uc->uc_mcontext) {
                far = uc->uc_mcontext->far;
                esr = uc->uc_mcontext->esr;
                pc = uc->uc_mcontext->ss.pc & 0x00007FFFFFFFFFFFULL;
                lr = uc->uc_mcontext->ss.lr & 0x00007FFFFFFFFFFFULL;
                fp = uc->uc_mcontext->ss.fp & 0x00007FFFFFFFFFFFULL;
            }
        }
        char buf[384];
        RavynDlInfo dli = {0, 0, 0, 0};
        if (pc) dladdr((void *)(uintptr_t)pc, &dli);
        int n = snprintf(buf, sizeof(buf),
            "CRASH proc=%s pid=%d sig=%d code=%d addr=0x%lx far=0x%llx esr=0x%x pc=0x%llx (%s:%s+0x%lx) lr=0x%llx\n",
            prog, getpid(), sig, si ? si->si_code : 0, (unsigned long)(si ? si->si_addr : 0),
            (unsigned long long)far, esr, (unsigned long long)pc,
            dli.dli_fname ? dli.dli_fname : "?", dli.dli_sname ? dli.dli_sname : "?",
            dli.dli_saddr ? (unsigned long)((uintptr_t)pc - (uintptr_t)dli.dli_saddr) : 0UL,
            (unsigned long long)lr);
        if (n > 0) (void)write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf)));
        if (uctx && ((struct RavynUContext64 *)uctx)->uc_mcontext) {
            struct RavynArm64ThreadState *ss = &((struct RavynUContext64 *)uctx)->uc_mcontext->ss;
            uint32_t insn0 = (pc > 0x10000ULL && (pc & 3ULL) == 0ULL) ? *(const uint32_t *)(uintptr_t)pc : 0u;
            uint32_t insnp = (pc > 0x10004ULL && (pc & 3ULL) == 0ULL) ? *(const uint32_t *)(uintptr_t)(pc - 4) : 0u;
            n = snprintf(buf, sizeof(buf),
                "  regs x0=0x%llx x1=0x%llx x2=0x%llx x8=0x%llx x19=0x%llx x20=0x%llx insn[-4]=0x%08x insn[0]=0x%08x\n",
                (unsigned long long)ss->x[0], (unsigned long long)ss->x[1], (unsigned long long)ss->x[2],
                (unsigned long long)ss->x[8], (unsigned long long)ss->x[19], (unsigned long long)ss->x[20],
                insnp, insn0);
            if (n > 0) (void)write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf)));
        }
        /* Print lr symbol + up to 6 stack frames via FP chain */
        if (lr) {
            RavynDlInfo ldi = {0, 0, 0, 0};
            dladdr((void *)(uintptr_t)lr, &ldi);
            n = snprintf(buf, sizeof(buf), "  lr=0x%llx (%s:%s+0x%lx)\n",
                (unsigned long long)lr, ldi.dli_fname ? ldi.dli_fname : "?",
                ldi.dli_sname ? ldi.dli_sname : "?",
                ldi.dli_saddr ? (unsigned long)((uintptr_t)lr - (uintptr_t)ldi.dli_saddr) : 0UL);
            if (n > 0) (void)write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf)));
        }
        for (int depth = 0; depth < 6 && fp > 0x10000ULL && (fp & 7ULL) == 0ULL; ++depth) {
            uint64_t next_fp = ((const uint64_t *)(uintptr_t)fp)[0] & 0x00007FFFFFFFFFFFULL;
            uint64_t ret_pc  = ((const uint64_t *)(uintptr_t)fp)[1] & 0x00007FFFFFFFFFFFULL;
            if (!ret_pc) break;
            RavynDlInfo fdi = {0, 0, 0, 0};
            dladdr((void *)(uintptr_t)ret_pc, &fdi);
            n = snprintf(buf, sizeof(buf), "  #%d 0x%llx (%s:%s+0x%lx)\n", depth,
                (unsigned long long)ret_pc, fdi.dli_fname ? fdi.dli_fname : "?",
                fdi.dli_sname ? fdi.dli_sname : "?",
                fdi.dli_saddr ? (unsigned long)((uintptr_t)ret_pc - (uintptr_t)fdi.dli_saddr) : 0UL);
            if (n > 0) (void)write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf)));
            if (next_fp <= fp || next_fp - fp > 0x100000ULL) break;
            fp = next_fp;
        }
        close(fd);
    }
    /* SA_RESETHAND already restored default disposition; returning re-raises cleanly */
}

__attribute__((constructor))
static void ravyn_install_crash_handler(void) {
#ifdef WINDFALL_ADDON
    // HotSpot handles faults in JIT code for implicit null checks and safepoints.
    if (getenv("WINDFALL_KEEP_SIGNAL_HANDLERS")) return;
#endif
    RavynSigAction sa;
    sa.sa_sigaction = ravyn_crash_handler;
    sa.sa_mask = 0;
    sa.sa_flags = 0x0040 | 0x0004; /* SA_SIGINFO (0x40) | SA_RESETHAND (0x04) on Darwin */
    sigaction(11 /* SIGSEGV */, &sa, NULL);
    sigaction(10 /* SIGBUS  */, &sa, NULL);
    sigaction(6  /* SIGABRT */, &sa, NULL);
    sigaction(4  /* SIGILL  */, &sa, NULL);
}

static int gRavynIsWS = 0;
static int gWsLogFd = -1;
static int gWsLogLines = 0;
static int gStubLogFd = -1;
static int gStubLogLines = 0;
static int gP115LogFd = -1;
static int gP115LogLines = 0;

static void ravyn_p115_log(const char *msg) {
    if (!gRavynIsWS || gP115LogLines >= 160 || !msg) return;
    if (gP115LogFd < 0) gP115LogFd = open("/private/tmp/ravyn_p115.log", 0x0601, 0644);
    if (gP115LogFd >= 0) {
        ++gP115LogLines;
        char line[280];
        int n = snprintf(line, sizeof(line), "%s\n", msg);
        if (n > 0) (void)write(gP115LogFd, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line)));
    }
}
#define RAVYN_P115_LOG(fmt, ...) do { \
    if (gRavynIsWS && gP115LogLines < 160) { \
        char _pb[260]; \
        snprintf(_pb, sizeof(_pb), fmt, ##__VA_ARGS__); \
        ravyn_p115_log(_pb); \
    } \
} while (0)

static void ravyn_stub_file_log(const char *msg) {
    if (gStubLogLines >= 120 || !msg) return;
    if (gStubLogFd < 0) {
        gStubLogFd = open("/private/tmp/ravyn_stubs.log", 0x0209, 0666);
    }
    if (gStubLogFd >= 0) {
        ++gStubLogLines;
        const char *prog = getprogname();
        char line[256];
        int n = snprintf(line, sizeof(line), "[%s] %s\n", prog ? prog : "?", msg);
        if (n > 0) (void)write(gStubLogFd, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line)));
    }
}

/* Diagnostic logger for Dock / Wallpaper* processes -> /private/tmp/ravyn_dock_wall.log */
static int gDwFd = -1;
static int gDwLines = 0;
static int gIsDwProc = -1;

static int ravyn_is_dw_proc(void) {
    if (gIsDwProc < 0) {
        const char *p = getprogname();
        gIsDwProc = (p && (strcmp(p, "Dock") == 0 || ravyn_has_prefix(p, "Wallpaper"))) ? 1 : 0;
    }
    return gIsDwProc;
}

static void ravyn_dw_log(const char *msg) {
    if (!ravyn_is_dw_proc() || gDwLines >= 80 || !msg) return;
    if (gDwFd < 0) gDwFd = open("/private/tmp/ravyn_dock_wall.log", 0x0209 /* O_WRONLY|O_CREAT|O_APPEND */, 0644);
    if (gDwFd >= 0) {
        ++gDwLines;
        const char *p = getprogname();
        char b[256];
        int n = snprintf(b, sizeof(b), "[%s] %s\n", p ? p : "?", msg);
        if (n > 0) (void)write(gDwFd, b, (size_t)(n < (int)sizeof(b) ? n : (int)sizeof(b)));
    }
}

#define RAVYN_DW_TRACE(fmt, ...) do { \
    if (ravyn_is_dw_proc() && gDwLines < 80) { \
        char _db[224]; \
        snprintf(_db, sizeof(_db), fmt, ##__VA_ARGS__); \
        ravyn_dw_log(_db); \
    } \
} while (0)

static void ravyn_public_log(const char *msg) {
    struct __attribute__((packed)) {
        uint8_t flags;
        uint8_t count;
        uint8_t arg_desc;
        uint8_t arg_size;
        const char *str;
    } buf = { 0x02, 0x01, 0x22, 0x08, msg };
    _os_log_impl(&__dso_handle, &_os_log_default_sym, 0x00, "[RAVYN-MTL] %{public}s", (uint8_t *)&buf, sizeof(buf));
    if (gRavynIsWS && gWsLogLines < 260 && msg) {
        if (gWsLogFd < 0) {
            /* O_WRONLY (1) | O_CREAT (0x200) | O_TRUNC (0x400) on Darwin */
            gWsLogFd = open("/private/tmp/ravyn_ws_mtl.log", 0x0601, 0644);
        }
        if (gWsLogFd >= 0) {
            ++gWsLogLines;
            char line[240];
            int n = snprintf(line, sizeof(line), "%s\n", msg);
            if (n > 0) {
                if ((size_t)n > sizeof(line) - 1) n = (int)(sizeof(line) - 1);
                (void)write(gWsLogFd, line, (size_t)n);
            }
        }
    }
}

static int gRavynTraceCount = 0;
#define RAVYN_TRACE(fmt, ...) do { \
    if (gRavynTraceCount < 180) { \
        ++gRavynTraceCount; \
        char _tb[224]; \
        snprintf(_tb, sizeof(_tb), "#%d " fmt, gRavynTraceCount, ##__VA_ARGS__); \
        ravyn_public_log(_tb); \
    } \
} while (0)

@interface NSObject {
    Class isa;
}
+ (instancetype)alloc;
- (id)methodSignatureForSelector:(SEL)sel;
- (void)forwardInvocation:(id)inv;
- (instancetype)init;
- (void)dealloc;
- (instancetype)retain;
- (oneway void)release;
- (instancetype)autorelease;
- (id)copy;
- (id)performSelector:(SEL)aSelector;
- (BOOL)conformsToProtocol:(Protocol *)aProtocol;
- (BOOL)respondsToSelector:(SEL)aSelector;
@end

@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)cstr;
- (const char *)UTF8String;
@end
@interface NSObject (WindfallDisplay) /* CAWindowServerDisplay */
- (NSString *)uniqueId;
- (id)arrayWithObjects:(const id *)objects count:(NSUInteger)count; /* NSArray's */
@end

@interface NSMethodSignature : NSObject
+ (id)signatureWithObjCTypes:(const char *)types;
- (NSUInteger)methodReturnLength;
@end

@interface NSInvocation : NSObject
- (SEL)selector;
- (id)methodSignature;
- (void)setReturnValue:(void *)retLoc;
@end

/* Calls a block: RAVYN_CALL_BLOCK(block, (argument, ...), its types...). Apple's blocks are arm64e: their code's address carries a
 * signature. Code built for arm64e checks it, as any call of a block does. A call from arm64 code, also relabelled, doesn't strip it. */
#if __has_feature(ptrauth_calls)
#define RAVYN_CALL_BLOCK(blk, args, ...) ((void (^)(__VA_ARGS__))(blk)) args
#else
struct ravyn_block_literal {
    void *isa;
    int flags;
    int reserved;
    void *invoke;
    void *descriptor;
};
#define RAVYN_ARGS(...) __VA_ARGS__
#define RAVYN_CALL_BLOCK(blk, args, ...) \
    ((void (*)(void *, __VA_ARGS__))((uintptr_t)((struct ravyn_block_literal *)(blk))->invoke & 0x00007FFFFFFFFFFFULL))(blk, RAVYN_ARGS args)
#endif

static inline void ravyn_invoke_block1(id blk, id a1) {
    if (!blk) return;
    RAVYN_CALL_BLOCK(blk, (a1), id);
}

static inline void ravyn_invoke_block2(id blk, id a1, id a2) {
    if (!blk) return;
    RAVYN_CALL_BLOCK(blk, (a1, a2), id, id);
}

static int gRavynStubLogCount = 0;

static NSUInteger ravyn_bpp(NSUInteger pf) {
    switch (pf) {
        case 1: case 10: case 11: case 12: case 13: case 14: case 253:
            return 1;
        case 20: case 22: case 23: case 24: case 25: case 30: case 31: case 32: case 33: case 34: case 40: case 41: case 42: case 43:
            return 2;
        case 103: case 104: case 105: case 110: case 112: case 113: case 114: case 115: case 260: case 552: case 553:
            return 8;
        case 123: case 124: case 125:
            return 16;
        default:
            return 4;
    }
}

static id ravyn_stub_signature(SEL sel) {
    const char *name = sel ? sel_getName(sel) : "";
    char enc[32];
    enc[0] = 'q'; enc[1] = '@'; enc[2] = ':';
    int n = 3;
    if (name) {
        for (const char *p = name; *p && n < 30; ++p) {
            if (*p == ':') enc[n++] = 'Q';
        }
    }
    enc[n] = '\0';
    id cls = objc_getClass("NSMethodSignature");
    return cls ? [cls signatureWithObjCTypes:enc] : nil;
}

#define RAVYN_RESOLVE_FALLBACK \
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; } \
- (id)methodSignatureForSelector:(SEL)sel { \
    id sig = [super methodSignatureForSelector:sel]; \
    return sig ? sig : ravyn_stub_signature(sel); \
} \
- (void)forwardInvocation:(id)inv { \
    if (inv) { \
        id sig = [inv methodSignature]; \
        NSUInteger rlen = sig ? [sig methodReturnLength] : 8; \
        if (rlen > 0 && rlen <= 256) { \
            uint8_t zero[256]; \
            memset(zero, 0, rlen); \
            [inv setReturnValue:zero]; \
        } \
    } \
    if (gRavynStubLogCount < 96 && inv) { \
        ++gRavynStubLogCount; \
        SEL s = (SEL)[inv selector]; \
        char tmp[192]; \
        snprintf(tmp, sizeof(tmp), "STUB -[%s %s]", \
                 object_getClassName(self), s ? sel_getName(s) : "?"); \
        ravyn_public_log(tmp); \
        ravyn_stub_file_log(tmp); \
    } \
}

@interface _MTLDevice : NSObject
@end

/* Apple Metal descriptor selector signatures (Duck-typed from real Metal.framework objects) */
@interface NSObject (RavynMTLDescHints)
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)pixelFormat;
- (id)colorAttachments;
- (id)objectAtIndexedSubscript:(NSUInteger)idx;
- (id)texture;
- (NSUInteger)loadAction;
- (MTLClearColor)clearColor;
- (id)vertexFunction;
- (id)fragmentFunction;
- (NSString *)name;
@end

/* a frosted panel of the CPU compositor, in pixels */

typedef struct {
    float x, y, w, h;
    float radius, blurRadius;
    float tintR, tintG, tintB, tintA;
    float specStrength, pad;
} RavynGlassRect;

@class RavynV3DMTLDevice;

/* =========================================================================
 * Buffers, Textures, Library, Functions, Pipelines, States
 * ========================================================================= */
@interface RavynV3DMTLBuffer : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSUInteger _length;
    void *_contents;
    BOOL _isNoCopy;
    id _deallocator;
    NSString *_label;
}
- (instancetype)initWithDevice:(RavynV3DMTLDevice *)dev length:(NSUInteger)len;
- (instancetype)initNoCopyWithDevice:(RavynV3DMTLDevice *)dev bytes:(void *)ptr length:(NSUInteger)len deallocator:(id)dealloc;
- (void *)contents;
- (NSUInteger)length;
- (uint64_t)gpuAddress;
- (void)didModifyRange:(NSRange)range;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

#if TARGET_ALTRA
#include "malum_kept.h"
#endif
@interface RavynV3DMTLTexture : NSObject {
@public
    RavynV3DMTLDevice *_device;
    uint32_t _resSlot;
    uint64_t _resId;
    uint32_t _ioLockOpts;
    NSUInteger _width, _height, _pitch, _pixelFormat, _bytesLen;
    void *_contents;
    void *_alphaContents;
    NSUInteger _alphaPitch, _alphaLen;
    void *_iosurface;
    RavynV3DMTLBuffer *_parentBuf;
    NSUInteger _parentBufOff;
    int _srcKind;
    uint32_t _writes; /* counts changes of _contents: a large texture is sent again after one */
    float _offX, _offY;
    BOOL _hasOffOrigin;
    NSString *_label;
    uint32_t _swizzle;
    int _isView;
    id _viewParent;
    uint32_t _gpuRT, _gpuTX;
    uint64_t _gpuTok;
    uint64_t _gpuCheck; /* gGpuCheckCb or gGpuCheckPass when _contents was last hashed */
    uint32_t _gpuWrites; /* and _writes of the memory's owner */
#if TARGET_ALTRA
    uint64_t _gpuPart[16]; /* the hashes of a large one's sixteenths (malum_texel_check) */
    uint32_t _gpuSame;     /* checks in a row that found no change */
    int _tiled;            /* over a surface in Apple's compressed layout: no _contents, only malum_gpu_linear() reads it */
#endif
#if TARGET_ALTRA
    uint32_t _mips, _level; /* _level: a view of that level of _viewParent */
    uint64_t _gpuId;          /* its ID, if not its address, and its contents there (malum_kept.h) */
    struct kept_key _gpuKept;
#endif
}
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)mipmapLevelCount;
- (NSUInteger)sampleCount;
- (NSUInteger)arrayLength;
- (NSUInteger)pixelFormat;
- (NSUInteger)textureType;
- (void *)contents;
- (uint64_t)gpuResourceID;
- (void)didModifyData;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr;
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level;
@end

@interface RavynV3DMTLArgumentEncoder : NSObject {
@public
    RavynV3DMTLDevice *_device;
    RavynV3DMTLBuffer *_argBuf;
    NSUInteger _argOff;
    NSString *_label;
    uint8_t _scratch[256];
}
- (id)device;
- (NSUInteger)encodedLength;
- (NSUInteger)alignment;
- (void)setArgumentBuffer:(id)buf offset:(NSUInteger)off;
- (void)setArgumentBuffer:(id)buf startOffset:(NSUInteger)off arrayElement:(NSUInteger)el;
- (void)setBuffer:(id)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setBuffers:(const id *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)r;
- (void)setTexture:(id)tex atIndex:(NSUInteger)idx;
- (void)setTextures:(const id *)texs withRange:(NSRange)r;
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx;
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r;
- (void *)constantDataAtIndex:(NSUInteger)idx;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface RavynV3DMTLFunction : NSObject {
@public
    NSString *_name;
    uint32_t _malumLibId;
    RavynV3DMTLDevice *_device;
#if TARGET_ALTRA
    char *_gpuSpec; /* "BASE\n" and the constants' description, for MG_PIPE */
#endif
}
- (NSString *)name;
- (id)device;
- (NSUInteger)functionType;
@end

@interface RavynV3DMTLLibrary : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSString *_label;
    uint32_t _malumLibId;
}
- (id)newFunctionWithName:(NSString *)name;
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals error:(NSError **)err;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface RavynV3DMTLComputePipelineState : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSString *_fnName;
#if TARGET_ALTRA
    char *_gpuText; /* the MG_PIPE payload */
    uint32_t _gpuSent;
#endif
}
- (id)device;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (NSUInteger)threadExecutionWidth;
- (NSUInteger)staticThreadgroupMemoryLength;
@end

@interface RavynV3DMTLRenderPipelineState : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSString *_label;
    NSString *_vertName;
    NSString *_fragName;
    uint32_t _vstride[16], _vstep[16];
#if TARGET_ALTRA
    char *_gpuText; /* the MG_PIPE payload */
    uint32_t _gpuSent;
#endif
}
- (id)device;
- (NSString *)label;
@end

@interface RavynV3DMTLDepthStencilState : NSObject {
@public
    RavynV3DMTLDevice *_device;
    BOOL _depthWrite;
}
- (id)device;
@end

#if TARGET_ALTRA
@protocol MalumComputeDescriptor
- (id)computeFunction;
@end

@protocol MalumSamplerDescriptor
- (NSUInteger)sAddressMode;
- (NSUInteger)tAddressMode;
- (NSUInteger)rAddressMode;
- (NSUInteger)minFilter;
- (NSUInteger)magFilter;
- (NSUInteger)mipFilter;
- (BOOL)normalizedCoordinates;
@end
#endif

@interface RavynV3DMTLSamplerState : NSObject {
@public
    RavynV3DMTLDevice *_device;
#if TARGET_ALTRA
    uint32_t _packed; /* MG_SAMPLER() */
#endif
}
- (id)device;
@end

@interface RavynV3DMTLHeap : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSUInteger _size;
    NSUInteger _usedSize;
    NSUInteger _storageMode;
    NSUInteger _cpuCacheMode;
    NSUInteger _hazardTrackingMode;
    NSString *_label;
}
- (id)device;
- (NSUInteger)size;
- (NSUInteger)usedSize;
- (NSUInteger)currentAllocatedSize;
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment;
- (NSUInteger)storageMode;
- (NSUInteger)cpuCacheMode;
- (NSUInteger)hazardTrackingMode;
- (NSUInteger)type;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset;
- (id)newTextureWithDescriptor:(id)desc;
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)offset;
- (NSUInteger)setPurgeableState:(NSUInteger)state;
@end

@interface RavynV3DMTLFence : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSString *_label;
}
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface RavynV3DMTLEvent : NSObject {
@public
    RavynV3DMTLDevice *_device;
    uint64_t _signaledValue;
    NSString *_label;
}
- (id)device;
- (uint64_t)signaledValue;
- (void)setSignaledValue:(uint64_t)val;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

/* =========================================================================
 * Encoders, CommandBuffer, CommandQueue
 * ========================================================================= */
/* The handlers of a command buffer, copied, in the order they came. None may be dropped: QuartzCore gives each surface of a
 * frame back in a completed handler of its own, so a frame of many windows has dozens, and a lost one leaks its textures. */
struct malum_blocks {
    id *list;
    int n, room;
};
static void malum_blocks_add(struct malum_blocks *b, id block) {
    if (b->n == b->room) {
        const int room = b->room ? b->room * 2 : 16;
        id *list = (id *)realloc(b->list, (size_t)room * sizeof(id));
        if (!list) __builtin_trap();
        b->list = list;
        b->room = room;
    }
    b->list[b->n++] = [block copy];
}
/* empties b, calling each with cb unless that is nil */
static void malum_blocks_drain(struct malum_blocks *b, id cb) {
    struct malum_blocks all = *b;
    memset(b, 0, sizeof *b);
    for (int i = 0; i < all.n; ++i) {
        if (cb) ravyn_invoke_block1(all.list[i], cb);
        [all.list[i] release];
    }
    free(all.list);
}

@interface RavynV3DMTLCommandBuffer : NSObject {
@public
    RavynV3DMTLDevice *_device;
    id _queue;
    NSUInteger _status;
    NSString *_label;
    struct malum_blocks _scheduled, _completed;
    RavynV3DMTLTexture *_presentTex;
    uint32_t _gpuPresentEpoch;
    id _userDict;
}
- (id)blitCommandEncoder;
- (id)computeCommandEncoder;
- (id)renderCommandEncoderWithDescriptor:(id)desc;
- (void)commit;
- (void)waitUntilCompleted;
- (void)waitUntilScheduled;
- (NSUInteger)status;
- (double)GPUStartTime;
- (double)GPUEndTime;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (NSError *)error;
@end

@interface RavynV3DMTLBlitCommandEncoder : NSObject {
@public
    RavynV3DMTLCommandBuffer *_cb;
}
- (void)copyFromBuffer:(RavynV3DMTLBuffer *)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(RavynV3DMTLBuffer *)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size;
- (void)copyFromTexture:(RavynV3DMTLTexture *)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
              toTexture:(RavynV3DMTLTexture *)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)do_;
- (void)fillBuffer:(RavynV3DMTLBuffer *)buf range:(NSRange)range value:(uint8_t)value;
- (void)synchronizeResource:(id)res;
- (void)endEncoding;
@end

@interface RavynV3DMTLComputeCommandEncoder : NSObject {
@public
    RavynV3DMTLCommandBuffer *_cb;
    RavynV3DMTLComputePipelineState *_pso;
    RavynV3DMTLBuffer *_boundBufs[16];
    RavynV3DMTLTexture *_boundTexs[16];
#if TARGET_ALTRA
    NSUInteger _boundOffs[16];
    void *_bytes[16]; /* of setBytes: */
    uint32_t _bytesLen[16], _smp[16], _tgmem[8], _threads[3], _imageblock;
#endif
}
- (void)setComputePipelineState:(RavynV3DMTLComputePipelineState *)pso;
- (void)setBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)offset atIndex:(NSUInteger)idx;
- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setTexture:(RavynV3DMTLTexture *)tex atIndex:(NSUInteger)idx;
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx;
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg;
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg;
- (void)endEncoding;
@end

@interface RavynV3DMTLRenderCommandEncoder : NSObject {
@public
    RavynV3DMTLCommandBuffer *_cb;
    RavynV3DMTLTexture *_colorTex;
    RavynV3DMTLRenderPipelineState *_pso;
    RavynV3DMTLDepthStencilState *_dss;
    RavynV3DMTLBuffer *_vbufs[16];
    NSUInteger _voffs[16];
    RavynV3DMTLBuffer *_fbufs[16];
    NSUInteger _foffs[16];
    RavynV3DMTLTexture *_fragTex[32];
#if TARGET_ALTRA
    uint32_t _fragSmp[16];
#endif
    RavynV3DMTLTexture *_vertTex[16];
    RavynV3DMTLTexture *_usedTex[32];
    int _usedTexCount;
    uint8_t _vbytes[8][512];
    NSUInteger _vlen[8];
    BOOL _hasVbytes[8];
    uint8_t _fbytes[8][512];
    NSUInteger _flen[8];
    BOOL _hasFbytes[8];
    MTLViewport _vp;
    BOOL _hasVp;
    MTLScissorRect _scissor;
    BOOL _hasScissor;
    uint32_t _gpuEpoch;
}
- (void)setRenderPipelineState:(id)pso;
- (void)setDepthStencilState:(id)dss;
- (void)setViewport:(MTLViewport)vp;
- (void)setScissorRect:(MTLScissorRect)rc;
- (void)setCullMode:(NSUInteger)mode;
- (void)setFrontFacingWinding:(NSUInteger)winding;
- (void)setVertexBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setFragmentBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setFragmentTexture:(id)tex atIndex:(NSUInteger)idx;
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)idx;
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount;
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount instanceCount:(NSUInteger)icount;
- (void)endEncoding;
@end

@interface RavynV3DMTLCommandQueue : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSString *_label;
}
- (id)commandBuffer;
- (id)commandBufferWithUnretainedReferences;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

static struct {
    mach_port_t accelPort;
    id accelService;
    uint64_t registryID;
    uint64_t allocatedBytes;
} gDev;

@interface RavynV3DMTLArchitecture : NSObject
- (NSString *)name;
@end

@implementation RavynV3DMTLArchitecture
RAVYN_RESOLVE_FALLBACK
- (NSString *)name { return [NSString stringWithUTF8String:"applegpu_g13g"]; }
@end

@interface RavynV3DMTLDevice : _MTLDevice
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (instancetype)initWithAcceleratorPort:(mach_port_t)port options:(uint64_t)opts;
- (void)_setAcceleratorService:(id)svc;
- (id)_acceleratorService;
- (mach_port_t)acceleratorPort;
- (void)_purgeDevice;
- (NSString *)name;
- (uint64_t)registryID;
- (BOOL)hasUnifiedMemory;
- (BOOL)isLowPower;
- (BOOL)isHeadless;
- (BOOL)isRemovable;
- (uint64_t)recommendedMaxWorkingSetSize;
- (NSUInteger)maxBufferLength;
- (NSUInteger)maxThreadgroupMemoryLength;
- (NSUInteger)maxArgumentBufferSamplerCount;
- (NSUInteger)currentAllocatedSize;
- (MTLSize)maxThreadsPerThreadgroup;
- (BOOL)supportsFamily:(NSInteger)family;
- (BOOL)supportsFeatureSet:(NSUInteger)fs;
- (BOOL)supportsTextureSampleCount:(NSUInteger)count;
- (id)newCommandQueue;
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCount;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithBytes:(const void *)ptr length:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithBytesNoCopy:(void *)ptr length:(NSUInteger)length options:(NSUInteger)options deallocator:(id)dealloc;
- (id)newTextureWithDescriptor:(id)desc;
- (id)newTextureWithDescriptor:(id)desc iosurface:(void *)iosurface plane:(NSUInteger)plane;
- (id)newDefaultLibrary;
- (id)newLibraryWithSource:(NSString *)src options:(id)opts error:(NSError **)err;
- (id)newLibraryWithData:(id)data error:(NSError **)err;
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)err;
- (id)newRenderPipelineStateWithDescriptor:(id)desc error:(NSError **)err;
- (id)newDepthStencilStateWithDescriptor:(id)desc;
- (id)newSamplerStateWithDescriptor:(id)desc;
@end

/* ---- the CPU compositor ---- */
static inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

/* Real macOS-27-style Liquid Glass panel: separable multi-pass frosted Gaussian blur
 * + rounded-corner SDF mask + luminous refraction rim + translucent vibrancy blend! */
static void render_liquid_glass_panel(uint32_t *fb, int W, int H, int stridePx, const RavynGlassRect *g) {
    int x0 = (int)g->x, y0 = (int)g->y, rw = (int)g->w, rh = (int)g->h;
    if (x0 < 0) { rw += x0; x0 = 0; }
    if (y0 < 0) { rh += y0; y0 = 0; }
    if (x0 + rw > W) rw = W - x0;
    if (y0 + rh > H) rh = H - y0;
    if (rw <= 4 || rh <= 4) return;

    int rad = (int)g->blurRadius;
    if (rad < 2) rad = 2;
    if (rad > 14) rad = 14;

    uint32_t *tmpA = (uint32_t *)malloc((size_t)rw * (size_t)rh * 4u);
    uint32_t *tmpB = (uint32_t *)malloc((size_t)rw * (size_t)rh * 4u);
    if (!tmpA || !tmpB) { free(tmpA); free(tmpB); return; }

    /* Copy backdrop into tmpA */
    for (int y = 0; y < rh; ++y)
        memcpy(tmpA + y * rw, fb + (y0 + y) * stridePx + x0, (size_t)rw * 4u);

    /* 2-pass separable box blur (= smooth quadratic Gaussian approximation, O(1) per pixel!) */
    for (int pass = 0; pass < 2; ++pass) {
        /* Horizontal pass: tmpA -> tmpB */
        int diam = rad * 2 + 1;
        for (int y = 0; y < rh; ++y) {
            uint32_t *src = tmpA + y * rw;
            uint32_t *dst = tmpB + y * rw;
            uint32_t sr = 0, sg = 0, sb = 0;
            for (int k = -rad; k <= rad; ++k) {
                int cx = k < 0 ? 0 : (k >= rw ? rw - 1 : k);
                uint32_t p = src[cx];
                sr += (p >> 16) & 0xff; sg += (p >> 8) & 0xff; sb += p & 0xff;
            }
            for (int x = 0; x < rw; ++x) {
                dst[x] = 0xFF000000u | ((sr / (uint32_t)diam) << 16) | ((sg / (uint32_t)diam) << 8) | (sb / (uint32_t)diam);
                int lx = x - rad; if (lx < 0) lx = 0;
                int rx = x + rad + 1; if (rx >= rw) rx = rw - 1;
                uint32_t lp = src[lx], rp = src[rx];
                sr += ((rp >> 16) & 0xff) - ((lp >> 16) & 0xff);
                sg += ((rp >> 8)  & 0xff) - ((lp >> 8)  & 0xff);
                sb += (rp & 0xff) - (lp & 0xff);
            }
        }
        /* Vertical pass: tmpB -> tmpA */
        for (int x = 0; x < rw; ++x) {
            uint32_t sr = 0, sg = 0, sb = 0;
            for (int k = -rad; k <= rad; ++k) {
                int cy = k < 0 ? 0 : (k >= rh ? rh - 1 : k);
                uint32_t p = tmpB[cy * rw + x];
                sr += (p >> 16) & 0xff; sg += (p >> 8) & 0xff; sb += p & 0xff;
            }
            for (int y = 0; y < rh; ++y) {
                tmpA[y * rw + x] = 0xFF000000u | ((sr / (uint32_t)diam) << 16) | ((sg / (uint32_t)diam) << 8) | (sb / (uint32_t)diam);
                int ty = y - rad; if (ty < 0) ty = 0;
                int by = y + rad + 1; if (by >= rh) by = rh - 1;
                uint32_t tp = tmpB[ty * rw + x], bp = tmpB[by * rw + x];
                sr += ((bp >> 16) & 0xff) - ((tp >> 16) & 0xff);
                sg += ((bp >> 8)  & 0xff) - ((tp >> 8)  & 0xff);
                sb += (bp & 0xff) - (tp & 0xff);
            }
        }
    }

    /* Composite rounded Liquid Glass card with vibrancy boost + specular Fresnel rim */
    float cr = g->radius;
    float hx = rw * 0.5f, hy = rh * 0.5f;
    float tintA = clamp01(g->tintA), invA = 1.0f - tintA;
    float tR = g->tintR * 255.0f * tintA, tG = g->tintG * 255.0f * tintA, tB = g->tintB * 255.0f * tintA;
    float specS = g->specStrength;

    for (int y = 0; y < rh; ++y) {
        uint32_t *dst = fb + (y0 + y) * stridePx + x0;
        uint32_t *blr = tmpA + y * rw;
        float dy = fabsf((float)y + 0.5f - hy) - (hy - cr);
        for (int x = 0; x < rw; ++x) {
            float dx = fabsf((float)x + 0.5f - hx) - (hx - cr);
            float ox = dx > 0.0f ? dx : 0.0f;
            float oy = dy > 0.0f ? dy : 0.0f;
            float sdf = sqrtf(ox*ox + oy*oy) + fminf(fmaxf(dx, dy), 0.0f) - cr;
            if (sdf > 0.5f) continue;

            uint32_t bp = blr[x];
            /* Slight vibrancy saturation/brightness lift + tint */
            float r = (float)((bp >> 16) & 0xff) * invA * 1.12f + tR;
            float gr = (float)((bp >> 8) & 0xff) * invA * 1.12f + tG;
            float b = (float)(bp & 0xff) * invA * 1.12f + tB;

            /* Top-left Liquid Glass specular sheen & crisp 1.5px luminous glass rim */
            float sheen = (1.0f - ((float)y / (float)rh)) * 22.0f * specS;
            r += sheen; gr += sheen; b += sheen * 1.15f;
            if (sdf > -2.2f) {
                float rim = (1.0f - fabsf(sdf + 1.0f) / 1.5f) * 140.0f * specS;
                if (rim > 0.0f) {
                    /* Brighter top/left refraction edge */
                    float dir = (y < rh / 2 || x < rw / 3) ? 1.25f : 0.55f;
                    r += rim * dir; gr += rim * dir; b += rim * dir * 1.1f;
                }
            }
            if (r > 255.0f) r = 255.0f;
            if (gr > 255.0f) gr = 255.0f;
            if (b > 255.0f) b = 255.0f;
            dst[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)gr << 8) | (uint32_t)b;
        }
    }
    free(tmpA);
    free(tmpB);
}

/* =========================================================================
 * Metal 3 Texture ResourceID Table + Multi-Format Pixel Helpers
 * ========================================================================= */
#define RAVYN_TEX_RES_MAGIC 0x5241565900000000ULL
#define RAVYN_TEX_TABLE_SZ  4096u
static RavynV3DMTLTexture * volatile gTexTable[RAVYN_TEX_TABLE_SZ];
static volatile uint32_t gTexGenSeq = 1;
static volatile int gTexLock = 0;

static inline void ravyn_tex_lock(void) {
    while (__sync_lock_test_and_set(&gTexLock, 1)) { }
}
static inline void ravyn_tex_unlock(void) {
    __sync_lock_release(&gTexLock);
}

static inline BOOL ravyn_is_cls(id obj, const char *clsName) {
    if (!obj) return NO;
    const char *cn = object_getClassName(obj);
    return cn && strcmp(cn, clsName) == 0;
}

static inline void ravyn_assign_retained(id *slot, id obj, const char *clsName) {
    id valid = (obj && (!clsName || ravyn_is_cls(obj, clsName))) ? [obj retain] : nil;
    id old = *slot;
    *slot = valid;
    if (old) [old release];
}

static uint64_t ravyn_tex_register(RavynV3DMTLTexture *tex) {
    if (!tex) return 0ULL;
    ravyn_tex_lock();
    if (tex->_resId) { uint64_t r = tex->_resId; ravyn_tex_unlock(); return r; }
    uint32_t seq = ++gTexGenSeq;
    uint32_t slot = (seq & (RAVYN_TEX_TABLE_SZ - 1u));
    if (slot == 0) slot = 1;
    uint32_t gen = (seq >> 12) & 0xFFFFFu;
    if (gen == 0) gen = 1;
    uint64_t rid = RAVYN_TEX_RES_MAGIC | ((uint64_t)gen << 12) | (uint64_t)slot;
    tex->_resSlot = slot;
    tex->_resId = rid;
    gTexTable[slot] = tex;
    ravyn_tex_unlock();
    return rid;
}

static void ravyn_tex_unregister(RavynV3DMTLTexture *tex) {
    if (!tex) return;
    ravyn_tex_lock();
    uint32_t slot = tex->_resSlot;
    if (slot && slot < RAVYN_TEX_TABLE_SZ && gTexTable[slot] == tex) {
        gTexTable[slot] = NULL;
    }
    tex->_resSlot = 0;
    tex->_resId = 0;
    ravyn_tex_unlock();
}

static RavynV3DMTLTexture *ravyn_tex_lookup_retain(uint64_t rid) {
    if ((rid & 0xFFFFFFFF00000000ULL) != RAVYN_TEX_RES_MAGIC) return NULL;
    uint32_t slot = (uint32_t)(rid & (RAVYN_TEX_TABLE_SZ - 1u));
    if (!slot) return NULL;
    RavynV3DMTLTexture *ret = NULL;
    ravyn_tex_lock();
    RavynV3DMTLTexture *t = gTexTable[slot];
    if (t && t->_resId == rid && t->_contents) {
        ret = [t retain];
    }
    ravyn_tex_unlock();
    return ret;
}

static inline float ravyn_fp16_to_f32(uint16_t h) {
    uint32_t sign = (h >> 15) & 1u;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    if (sign) return 0.0f;
    if (exp == 0u) return (float)mant * (1.0f / 16777216.0f);
    if (exp >= 31u) return 1.0f;
    union { uint32_t u; float f; } fu;
    fu.u = ((exp + 112u) << 23) | (mant << 13);
    return fu.f;
}

static inline uint32_t ravyn_fp16_to_u8(uint16_t h) {
    float v = ravyn_fp16_to_f32(h);
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    return (uint32_t)(v * 255.0f + 0.5f);
}

static inline uint32_t ravyn_xr10_to_u8(uint32_t c10) {
    int v = ((int)c10 - 384) * 255 / 510;
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint32_t)v;
}

static inline uint32_t ravyn_u8_to_xr10(uint32_t c8) {
    return 384u + ((c8 * 510u) / 255u);
}

static inline uint32_t ravyn_read_px_bgra_a(const uint8_t *row, const uint8_t *alphaRow, NSUInteger x, NSUInteger pf) {
    NSUInteger bpp = ravyn_bpp(pf);
    if (bpp == 1) {
        /* A8Unorm (1) or R8Unorm (10/11): white premultiplied by alpha/coverage */
        uint32_t v = row[x];
        return (v << 24) | (v << 16) | (v << 8) | v;
    }
    if (bpp == 2) {
        /* RG8Unorm (30/31): QuartzCore luminance+alpha */
        const uint8_t *p = row + (x << 1);
        uint32_t l = p[0], a = p[1];
        return (a << 24) | (l << 16) | (l << 8) | l;
    }
    if (bpp == 8) {
        const uint16_t *p = (const uint16_t *)(row + (x << 3));
        uint32_t r, g, b, a;
        if (pf == 115u) {
            /* WindowServer's RGBA16Float surfaces are tagged with the sRGB transfer function: the halves already
             * hold gamma-encoded values (ravyn_write_px_from_bgra stores u8/255 unchanged). Encoding again here
             * brightened every read-modify-write until the desktop washed out to white. */
            r = ravyn_fp16_to_u8(p[0]);
            g = ravyn_fp16_to_u8(p[1]);
            b = ravyn_fp16_to_u8(p[2]);
            a = ravyn_fp16_to_u8(p[3]);
        } else if (pf == 552u || pf == 553u) {
            /* BGRA10_XR / BGRA10_XR_sRGB: 4x16b with 10-bit XR in bits [15:6] */
            b = ravyn_xr10_to_u8(p[0] >> 6);
            g = ravyn_xr10_to_u8(p[1] >> 6);
            r = ravyn_xr10_to_u8(p[2] >> 6);
            a = ravyn_xr10_to_u8(p[3] >> 6);
        } else {
            r = p[0] >> 8; g = p[1] >> 8; b = p[2] >> 8; a = p[3] >> 8;
        }
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    uint32_t p = ((const uint32_t *)row)[x];
    if (pf == 70u || pf == 71u) {
        uint32_t r = p & 0xffu, g = (p >> 8) & 0xffu, b = (p >> 16) & 0xffu, a = p >> 24;
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    if (pf == 550u || pf == 551u || pf == 554u || pf == 555u) {
        /* RGB10A8_2P_XR10 (550/551) & BGR10_XR (554/555): 32-bit packed 10:10:10 XR (B[9:0], G[19:10], R[29:20]) */
        uint32_t a = 255u;
        if (pf == 550u || pf == 551u) {
            if (alphaRow) {
                a = alphaRow[x];
                if (a == 0u) return 0u;
            } else if (p == 0u) {
                return 0u;
            }
        }
        uint32_t b = ravyn_xr10_to_u8(p & 0x3ffu);
        uint32_t g = ravyn_xr10_to_u8((p >> 10) & 0x3ffu);
        uint32_t r = ravyn_xr10_to_u8((p >> 20) & 0x3ffu);
        if ((pf == 550u || pf == 551u) && !alphaRow && r < 4u && g < 4u && b < 4u) return 0u;
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    if (pf == 94u) {
        uint32_t b = (p >> 2) & 0xffu, g = (p >> 12) & 0xffu, r = (p >> 22) & 0xffu, a = ((p >> 30) & 3u) * 85u;
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    if (pf == 90u) {
        uint32_t r = (p >> 2) & 0xffu, g = (p >> 12) & 0xffu, b = (p >> 22) & 0xffu, a = ((p >> 30) & 3u) * 85u;
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    return p; /* BGRA8Unorm (80/81) */
}

static inline uint32_t ravyn_read_px_bgra(const uint8_t *row, NSUInteger x, NSUInteger pf) {
    return ravyn_read_px_bgra_a(row, NULL, x, pf);
}

static inline void ravyn_write_px_from_bgra(uint8_t *row, NSUInteger x, NSUInteger pf, uint32_t bgra) {
    NSUInteger bpp = ravyn_bpp(pf);
    if (bpp == 1) { row[x] = (uint8_t)(bgra >> 24); return; }
    if (bpp == 2) { uint8_t *p = row + (x << 1); p[0] = (uint8_t)((bgra >> 16) & 0xffu); p[1] = (uint8_t)(bgra >> 24); return; }
    if (bpp == 8) {
        uint16_t *p = (uint16_t *)(row + (x << 3));
        uint32_t c[4] = { (bgra >> 16) & 0xffu, (bgra >> 8) & 0xffu, bgra & 0xffu, (bgra >> 24) & 0xffu };
        if (pf == 115u) {
            for (int k = 0; k < 4; ++k) {
                if (c[k] == 0u) p[k] = 0u;
                else if (c[k] >= 255u) p[k] = 0x3c00u;
                else {
                    union { float f; uint32_t u; } fu;
                    fu.f = (float)c[k] * (1.0f / 255.0f);
                    int he = (int)((fu.u >> 23) & 0xffu) - 112;
                    p[k] = (he <= 0) ? 0u : (uint16_t)(((uint32_t)he << 10) | ((fu.u >> 13) & 0x3ffu));
                }
            }
        } else if (pf == 552u || pf == 553u) {
            p[0] = (uint16_t)(ravyn_u8_to_xr10(c[2]) << 6);
            p[1] = (uint16_t)(ravyn_u8_to_xr10(c[1]) << 6);
            p[2] = (uint16_t)(ravyn_u8_to_xr10(c[0]) << 6);
            p[3] = (uint16_t)(ravyn_u8_to_xr10(c[3]) << 6);
        } else {
            for (int k = 0; k < 4; ++k) p[k] = (uint16_t)(c[k] * 257u);
        }
        return;
    }
    if (pf == 70u || pf == 71u) {
        uint32_t r = (bgra >> 16) & 0xffu, g = (bgra >> 8) & 0xffu, b = bgra & 0xffu, a = bgra >> 24;
        ((uint32_t *)row)[x] = (a << 24) | (b << 16) | (g << 8) | r;
        return;
    }
    if (pf == 550u || pf == 551u || pf == 554u || pf == 555u) {
        if ((pf == 550u || pf == 551u) && (bgra >> 24) == 0u) {
            ((uint32_t *)row)[x] = 0u;
            return;
        }
        uint32_t b = ravyn_u8_to_xr10(bgra & 0xffu);
        uint32_t g = ravyn_u8_to_xr10((bgra >> 8) & 0xffu);
        uint32_t r = ravyn_u8_to_xr10((bgra >> 16) & 0xffu);
        ((uint32_t *)row)[x] = (r << 20) | (g << 10) | b;
        return;
    }
    ((uint32_t *)row)[x] = bgra;
}

static NSUInteger ravyn_sample_nz(RavynV3DMTLTexture *tex) {
    if (!tex || !tex->_contents || !tex->_width || !tex->_height || !tex->_pitch || !tex->_bytesLen) return 0;
    NSUInteger bpp = ravyn_bpp(tex->_pixelFormat);
    if (bpp != 1 && bpp != 2 && bpp != 4 && bpp != 8) return 0;
    NSUInteger nz = 0;
    NSUInteger maxRows = tex->_bytesLen / tex->_pitch;
    NSUInteger H = tex->_height < maxRows ? tex->_height : maxRows;
    NSUInteger maxCols = tex->_pitch / bpp;
    NSUInteger W = tex->_width < maxCols ? tex->_width : maxCols;
    if (!W || !H) return 0;
    NSUInteger yStep = H > 24 ? (H / 24) : 1;
    NSUInteger xStep = W > 24 ? (W / 24) : 1;
    const uint8_t *base = (const uint8_t *)tex->_contents;
    const uint8_t *aBase = (const uint8_t *)tex->_alphaContents;
    for (NSUInteger y = 0; y < H; y += yStep) {
        const uint8_t *row = base + y * tex->_pitch;
        const uint8_t *aRow = (aBase && (y * tex->_alphaPitch + W <= tex->_alphaLen)) ? (aBase + y * tex->_alphaPitch) : NULL;
        for (NSUInteger x = 0; x < W; x += xStep) {
            uint32_t px = ravyn_read_px_bgra_a(row, aRow, x, tex->_pixelFormat);
            if (px & 0x00ffffffu) ++nz;
        }
        /* Also sample right desktop icon margin (e.g. Macintosh HD at x=1822..1886) */
        if (W >= 1024) {
            NSUInteger rx = W - 64;
            uint32_t px = ravyn_read_px_bgra_a(row, aRow, rx, tex->_pixelFormat);
            if (px & 0x00ffffffu) ++nz;
        }
    }
    return nz;
}

static inline uint32_t ravyn_bilerp_bgra(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11,
                                         uint32_t fx, uint32_t fy) {
    /* fx, fy in [0..256] */
    uint32_t ifx = 256u - fx, ify = 256u - fy;
    uint32_t w00 = (ifx * ify) >> 8;
    uint32_t w10 = (fx  * ify) >> 8;
    uint32_t w01 = (ifx * fy)  >> 8;
    uint32_t w11 = (fx  * fy)  >> 8;
    uint32_t b = ((c00 & 0xffu) * w00 + (c10 & 0xffu) * w10 + (c01 & 0xffu) * w01 + (c11 & 0xffu) * w11 + 128u) >> 8;
    uint32_t g = (((c00 >> 8) & 0xffu) * w00 + ((c10 >> 8) & 0xffu) * w10 + ((c01 >> 8) & 0xffu) * w01 + ((c11 >> 8) & 0xffu) * w11 + 128u) >> 8;
    uint32_t r = (((c00 >> 16) & 0xffu) * w00 + ((c10 >> 16) & 0xffu) * w10 + ((c01 >> 16) & 0xffu) * w01 + ((c11 >> 16) & 0xffu) * w11 + 128u) >> 8;
    uint32_t a = (((c00 >> 24) & 0xffu) * w00 + ((c10 >> 24) & 0xffu) * w10 + ((c01 >> 24) & 0xffu) * w01 + ((c11 >> 24) & 0xffu) * w11 + 128u) >> 8;
    if (b > 255u) b = 255u; if (g > 255u) g = 255u; if (r > 255u) r = 255u; if (a > 255u) a = 255u;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static void ravyn_blit_tex_clipped(uint8_t *dstBase, NSUInteger dstPitch, NSUInteger dstLen,
                                   NSUInteger dstW, NSUInteger dstH, NSUInteger dstPf,
                                   NSUInteger dx, NSUInteger dy, NSUInteger dw, NSUInteger dh,
                                   NSUInteger clipX0, NSUInteger clipY0, NSUInteger clipX1, NSUInteger clipY1,
                                   const uint8_t *srcBase, NSUInteger srcPitch, NSUInteger srcLen,
                                   const uint8_t *alphaBase, NSUInteger alphaPitch, NSUInteger alphaLen,
                                   NSUInteger srcW, NSUInteger srcH, NSUInteger srcPf,
                                   BOOL alphaBlend) {
    if (!dstBase || !srcBase || !dw || !dh || !srcW || !srcH || !dstPitch || !srcPitch) return;
    NSUInteger dstBpp = ravyn_bpp(dstPf);
    NSUInteger srcBpp = ravyn_bpp(srcPf);
    if ((dstBpp != 1 && dstBpp != 2 && dstBpp != 4 && dstBpp != 8) ||
        (srcBpp != 1 && srcBpp != 2 && srcBpp != 4 && srcBpp != 8)) return;
    NSUInteger maxDstCols = dstPitch / dstBpp;
    NSUInteger maxSrcCols = srcPitch / srcBpp;
    if (dstW > maxDstCols) dstW = maxDstCols;
    if (srcW > maxSrcCols) srcW = maxSrcCols;
    NSUInteger maxSrcRows = srcLen / srcPitch;
    if (srcH > maxSrcRows) srcH = maxSrcRows;
    NSUInteger maxDstRows = dstLen / dstPitch;
    if (dstH > maxDstRows) dstH = maxDstRows;
    if (!dstW || !dstH || !srcW || !srcH) return;

    /* Intersect layer rect [dx, dx+dw) x [dy, dy+dh) with clip rect [clipX0, clipX1) x [clipY0, clipY1) and dst bounds */
    NSUInteger x0 = dx > clipX0 ? dx : clipX0;
    NSUInteger y0 = dy > clipY0 ? dy : clipY0;
    NSUInteger x1 = (dx + dw) < clipX1 ? (dx + dw) : clipX1;
    NSUInteger y1 = (dy + dh) < clipY1 ? (dy + dh) : clipY1;
    if (x1 > dstW) x1 = dstW;
    if (y1 > dstH) y1 = dstH;
    if (x0 >= x1 || y0 >= y1) return;

    NSUInteger cw = x1 - x0;
    BOOL sameSize = (srcW == dw && srcH == dh);
    BOOL fast4 = (dstBpp == 4 && srcBpp == 4 && dstPf == 80u && (srcPf == 80u || srcPf == 81u) && !alphaBase);

    if (sameSize) {
        NSUInteger sx0 = x0 - dx;
        for (NSUInteger y = y0; y < y1; ++y) {
            NSUInteger sy = y - dy;
            if (sy >= srcH) break;
            const uint8_t *sRow = srcBase + sy * srcPitch;
            const uint8_t *aRow = (alphaBase && (sy * alphaPitch + sx0 + cw <= alphaLen)) ? (alphaBase + sy * alphaPitch) : NULL;
            uint8_t *dRow = dstBase + y * dstPitch;
            if (fast4 && !alphaBlend) {
                memcpy((uint32_t *)dRow + x0, (const uint32_t *)sRow + sx0, cw << 2);
            } else if (fast4 && alphaBlend) {
                const uint32_t *sr = (const uint32_t *)sRow + sx0;
                uint32_t *dr = (uint32_t *)dRow + x0;
                for (NSUInteger i = 0; i < cw; ++i) {
                    uint32_t sp = sr[i];
                    uint32_t a = sp >> 24;
                    if (a == 255u) {
                        dr[i] = sp;
                    } else if (a > 0u) {
                        uint32_t dp = dr[i];
                        uint32_t ia = 255u - a;
                        uint32_t b = (sp & 0xffu) + (((dp & 0xffu) * ia) >> 8);
                        uint32_t g = ((sp >> 8) & 0xffu) + ((((dp >> 8) & 0xffu) * ia) >> 8);
                        uint32_t r = ((sp >> 16) & 0xffu) + ((((dp >> 16) & 0xffu) * ia) >> 8);
                        uint32_t oa = a + ((((dp >> 24) & 0xffu) * ia) >> 8);
                        if (b > 255u) b = 255u; if (g > 255u) g = 255u; if (r > 255u) r = 255u; if (oa > 255u) oa = 255u;
                        dr[i] = (oa << 24) | (r << 16) | (g << 8) | b;
                    }
                }
            } else {
                for (NSUInteger i = 0; i < cw; ++i) {
                    NSUInteger sx = sx0 + i;
                    if (sx >= srcW) break;
                    uint32_t sp = ravyn_read_px_bgra_a(sRow, aRow, sx, srcPf);
                    if (!alphaBlend) {
                        ravyn_write_px_from_bgra(dRow, x0 + i, dstPf, sp);
                    } else {
                        uint32_t a = sp >> 24;
                        if (a == 255u) {
                            ravyn_write_px_from_bgra(dRow, x0 + i, dstPf, sp);
                        } else if (a > 0u) {
                            uint32_t dp = ravyn_read_px_bgra(dRow, x0 + i, dstPf);
                            uint32_t ia = 255u - a;
                            uint32_t b = (sp & 0xffu) + (((dp & 0xffu) * ia) >> 8);
                            uint32_t g = ((sp >> 8) & 0xffu) + ((((dp >> 8) & 0xffu) * ia) >> 8);
                            uint32_t r = ((sp >> 16) & 0xffu) + ((((dp >> 16) & 0xffu) * ia) >> 8);
                            uint32_t oa = a + ((((dp >> 24) & 0xffu) * ia) >> 8);
                            if (b > 255u) b = 255u; if (g > 255u) g = 255u; if (r > 255u) r = 255u; if (oa > 255u) oa = 255u;
                            ravyn_write_px_from_bgra(dRow, x0 + i, dstPf, (oa << 24) | (r << 16) | (g << 8) | b);
                        }
                    }
                }
            }
        }
        return;
    }

    /* Scaled path: crisp 2x2 bilinear interpolation (preserves thin font stems & Retina icon edges!) */
    uint64_t stepX16 = ((uint64_t)srcW << 16) / dw;
    uint64_t stepY16 = ((uint64_t)srcH << 16) / dh;
    for (NSUInteger y = y0; y < y1; ++y) {
        int64_t cy16 = (int64_t)((y - dy) * stepY16 + (stepY16 >> 1)) - 32768LL;
        if (cy16 < 0) cy16 = 0;
        NSUInteger sy0 = (NSUInteger)(cy16 >> 16);
        NSUInteger sy1 = sy0 + 1;
        uint32_t fy = (uint32_t)((cy16 >> 8) & 0xffu);
        if (sy0 >= srcH) { sy0 = srcH - 1; sy1 = sy0; fy = 0; }
        else if (sy1 >= srcH) { sy1 = srcH - 1; }
        const uint8_t *sRow0 = srcBase + sy0 * srcPitch;
        const uint8_t *sRow1 = srcBase + sy1 * srcPitch;
        const uint8_t *aRow0 = (alphaBase && (sy0 * alphaPitch + srcW <= alphaLen)) ? (alphaBase + sy0 * alphaPitch) : NULL;
        const uint8_t *aRow1 = (alphaBase && (sy1 * alphaPitch + srcW <= alphaLen)) ? (alphaBase + sy1 * alphaPitch) : NULL;
        uint8_t *dRow = dstBase + y * dstPitch;

        for (NSUInteger x = x0; x < x1; ++x) {
            int64_t cx16 = (int64_t)((x - dx) * stepX16 + (stepX16 >> 1)) - 32768LL;
            if (cx16 < 0) cx16 = 0;
            NSUInteger sx0 = (NSUInteger)(cx16 >> 16);
            NSUInteger sx1 = sx0 + 1;
            uint32_t fx = (uint32_t)((cx16 >> 8) & 0xffu);
            if (sx0 >= srcW) { sx0 = srcW - 1; sx1 = sx0; fx = 0; }
            else if (sx1 >= srcW) { sx1 = srcW - 1; }

            uint32_t c00, c10, c01, c11;
            if (fast4) {
                const uint32_t *r0 = (const uint32_t *)sRow0;
                const uint32_t *r1 = (const uint32_t *)sRow1;
                c00 = r0[sx0]; c10 = r0[sx1]; c01 = r1[sx0]; c11 = r1[sx1];
            } else {
                c00 = ravyn_read_px_bgra_a(sRow0, aRow0, sx0, srcPf);
                c10 = ravyn_read_px_bgra_a(sRow0, aRow0, sx1, srcPf);
                c01 = ravyn_read_px_bgra_a(sRow1, aRow1, sx0, srcPf);
                c11 = ravyn_read_px_bgra_a(sRow1, aRow1, sx1, srcPf);
            }
            uint32_t sp = ravyn_bilerp_bgra(c00, c10, c01, c11, fx, fy);
            if (!alphaBlend) {
                if (fast4) ((uint32_t *)dRow)[x] = sp;
                else ravyn_write_px_from_bgra(dRow, x, dstPf, sp);
            } else {
                uint32_t a = sp >> 24;
                if (a == 255u) {
                    if (fast4) ((uint32_t *)dRow)[x] = sp;
                    else ravyn_write_px_from_bgra(dRow, x, dstPf, sp);
                } else if (a > 0u) {
                    uint32_t dp = fast4 ? ((uint32_t *)dRow)[x] : ravyn_read_px_bgra(dRow, x, dstPf);
                    uint32_t ia = 255u - a;
                    uint32_t b = (sp & 0xffu) + (((dp & 0xffu) * ia) >> 8);
                    uint32_t g = ((sp >> 8) & 0xffu) + ((((dp >> 8) & 0xffu) * ia) >> 8);
                    uint32_t r = ((sp >> 16) & 0xffu) + ((((dp >> 16) & 0xffu) * ia) >> 8);
                    uint32_t oa = a + ((((dp >> 24) & 0xffu) * ia) >> 8);
                    if (b > 255u) b = 255u; if (g > 255u) g = 255u; if (r > 255u) r = 255u; if (oa > 255u) oa = 255u;
                    uint32_t out = (oa << 24) | (r << 16) | (g << 8) | b;
                    if (fast4) ((uint32_t *)dRow)[x] = out;
                    else ravyn_write_px_from_bgra(dRow, x, dstPf, out);
                }
            }
        }
    }
}

static void ravyn_fill_rect_bgra(RavynV3DMTLTexture *dst, NSUInteger dx, NSUInteger dy, NSUInteger dw, NSUInteger dh, uint32_t bgra, BOOL alphaBlend) {
    if (!dst || !dst->_contents || !dst->_pitch || !dst->_bytesLen || !dw || !dh || dst->_ioLockOpts == 1u) return;
    NSUInteger dstBpp = ravyn_bpp(dst->_pixelFormat);
    if (dstBpp != 1 && dstBpp != 2 && dstBpp != 4 && dstBpp != 8) return;
    if (dx >= dst->_width || dy >= dst->_height) return;
    if (dx + dw > dst->_width) dw = dst->_width - dx;
    if (dy + dh > dst->_height) dh = dst->_height - dy;
    NSUInteger maxCols = dst->_pitch / dstBpp;
    if (dx + dw > maxCols) dw = (maxCols > dx) ? (maxCols - dx) : 0;
    if (!dw) return;
    uint32_t a = bgra >> 24;
    if (alphaBlend && a == 0u) return;
    uint8_t *base = (uint8_t *)dst->_contents;
    for (NSUInteger y = 0; y < dh; ++y) {
        NSUInteger dRowOff = (dy + y) * dst->_pitch;
        if (dRowOff + (dx + dw) * dstBpp > dst->_bytesLen) break;
        uint8_t *dRow = base + dRowOff;
        for (NSUInteger x = 0; x < dw; ++x) {
            if (!alphaBlend || a == 255u) {
                ravyn_write_px_from_bgra(dRow, dx + x, dst->_pixelFormat, bgra);
            } else {
                uint32_t dp = ravyn_read_px_bgra(dRow, dx + x, dst->_pixelFormat);
                uint32_t ia = 255u - a;
                uint32_t b = (bgra & 0xffu) + (((dp & 0xffu) * ia) >> 8);
                uint32_t g = ((bgra >> 8) & 0xffu) + ((((dp >> 8) & 0xffu) * ia) >> 8);
                uint32_t r = ((bgra >> 16) & 0xffu) + ((((dp >> 16) & 0xffu) * ia) >> 8);
                uint32_t oa = a + ((((dp >> 24) & 0xffu) * ia) >> 8);
                if (b > 255u) b = 255u; if (g > 255u) g = 255u; if (r > 255u) r = 255u; if (oa > 255u) oa = 255u;
                ravyn_write_px_from_bgra(dRow, dx + x, dst->_pixelFormat, (oa << 24) | (r << 16) | (g << 8) | b);
            }
        }
    }
}

/* =========================================================================
 * Objective-C Implementations
 * ========================================================================= */
@implementation RavynV3DMTLBuffer
RAVYN_RESOLVE_FALLBACK
- (instancetype)initWithDevice:(RavynV3DMTLDevice *)dev length:(NSUInteger)len {
    self = [super init];
    if (!self) return nil;
    _device = dev; _length = len ? len : 4096;
    /* Fast cacheable host-coherent RAM (safe for unaligned SIMD/CoreAnimation access) */
    _contents = calloc(1, _length);
    if (!_contents) { [self release]; return nil; }
    gDev.allocatedBytes += _length;
    return self;
}
- (instancetype)initNoCopyWithDevice:(RavynV3DMTLDevice *)dev bytes:(void *)ptr length:(NSUInteger)len deallocator:(id)dealloc {
    self = [super init];
    if (!self) return nil;
    _device = dev; _length = len; _contents = ptr; _isNoCopy = YES;
    _deallocator = dealloc ? [dealloc copy] : nil;
    return self;
}
- (void)dealloc {
    if (_isNoCopy) {
        if (_deallocator) {
            RAVYN_CALL_BLOCK(_deallocator, (_contents, _length), void *, NSUInteger);
            [_deallocator release];
            _deallocator = nil;
        }
        _contents = NULL;
    } else if (_contents) {
        free(_contents); _contents = NULL;
    }
    if (_label) [_label release];
    [super dealloc];
}
- (void *)contents { return _contents; }
- (NSUInteger)length { return _length; }
- (uint64_t)gpuAddress { return (uint64_t)(uintptr_t)_contents; }
- (void)didModifyRange:(NSRange)range { (void)range; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLBuffer") == 0 || strcmp(pn, "MTLResource") == 0 || strcmp(pn, "MTLBufferSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (id)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return _length; }
- (NSUInteger)storageMode { return 0; }
- (NSUInteger)cpuCacheMode { return 0; }
- (NSUInteger)protectionOptions { return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (NSUInteger)setPurgeableState:(NSUInteger)s { return s; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (id)newLinearTextureWithDescriptor:(id)desc offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    (void)bpi;
    return [self newTextureWithDescriptor:desc offset:off bytesPerRow:bpr];
}
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr {
    NSUInteger w = desc ? [desc width] : 64;
    NSUInteger h = desc ? [desc height] : 64;
    NSUInteger pf = desc ? [desc pixelFormat] : 80;
    if (!w) w = 1; if (!h) h = 1;
    NSUInteger bpp = ravyn_bpp(pf);
    NSUInteger pitch = bpr ? bpr : ((w * bpp + 63) & ~63UL);
    RavynV3DMTLTexture *tex = [[RavynV3DMTLTexture alloc] init];
    tex->_device = _device;
    tex->_width = w; tex->_height = h; tex->_pitch = pitch; tex->_pixelFormat = pf;
    tex->_bytesLen = (off < _length) ? (_length - off) : 0;
    if (_contents && off < _length && pitch * h <= tex->_bytesLen) {
        tex->_parentBuf = [self retain];
        tex->_parentBufOff = off;
        tex->_contents = (uint8_t *)_contents + off;
        tex->_bytesLen = pitch * h;
    } else {
        tex->_contents = calloc(1, pitch * h ? pitch * h : 4096);
        tex->_bytesLen = pitch * h;
    }
    ravyn_tex_register(tex);
    return tex;
}
@end

static void malum_gpu_tex_release(RavynV3DMTLTexture *tex);
#if TARGET_ALTRA
static void malum_gpu_fetch(RavynV3DMTLTexture *t);
#endif

/* The CPU changed the texture's memory, which a view shares with its parent. Call it after the change: a draw on another
 * thread may have sent half of it. */
static void malum_wrote(RavynV3DMTLTexture *t) {
    while (t->_isView && t->_viewParent) t = (RavynV3DMTLTexture *)t->_viewParent;
    __sync_add_and_fetch(&t->_writes, 1);
}

@implementation RavynV3DMTLTexture
RAVYN_RESOLVE_FALLBACK
- (void)dealloc {
    if (_gpuRT || _gpuTX) malum_gpu_tex_release(self);
    ravyn_tex_unregister(self);
    if (_isView) {
        [_viewParent release];
        _viewParent = nil;
        [super dealloc];
        return;
    }
#if TARGET_ALTRA
    if (_iosurface && !_tiled) IOSurfaceUnlock(_iosurface, _ioLockOpts, NULL);
    if (_iosurface) {
#else
    if (_iosurface) { IOSurfaceUnlock(_iosurface, _ioLockOpts, NULL);
#endif
        CFRelease(_iosurface); _iosurface = NULL; }
    else if (_parentBuf) { [_parentBuf release]; _parentBuf = nil; _contents = NULL; }
    else if (_contents) { free(_contents); _contents = NULL; }
    if (_label) [_label release];
    [super dealloc];
}
- (uint64_t)gpuResourceID { return ravyn_tex_register(self); }
- (void)didModifyData { }
- (void *)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return 0; }
- (NSUInteger)storageMode { return 0; /* MTLStorageModeShared */ }
- (NSUInteger)cpuCacheMode { return 0; }
- (NSUInteger)usage { return 0x1F; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable { }
- (BOOL)isShareable { return _iosurface != NULL; }
- (id)parentTexture { return nil; }
- (id)buffer { return _parentBuf; }
- (NSUInteger)bufferOffset { return _parentBufOff; }
- (NSUInteger)bufferBytesPerRow { return _pitch; }
- (id)rootResource { return self; }
- (id)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return _bytesLen; }
- (NSUInteger)bytesPerRow { return _pitch; }
- (NSUInteger)protectionOptions { return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (NSUInteger)setPurgeableState:(NSUInteger)s { return s; }
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf { (void)pf; return [self retain]; }
#if TARGET_ALTRA
/* One level as a texture: its pixels are only in the daemon */
- (id)malumLevel:(NSUInteger)level swizzle:(uint32_t)sw {
    RavynV3DMTLTexture *root = _level ? (RavynV3DMTLTexture *)_viewParent : self;
    level += _level;
    if (!level || level >= root->_mips) return [self retain];
    RavynV3DMTLTexture *v = [[RavynV3DMTLTexture alloc] init];
    v->_device = _device;
    v->_width = root->_width >> level ? root->_width >> level : 1;
    v->_height = root->_height >> level ? root->_height >> level : 1;
    v->_pixelFormat = root->_pixelFormat; /* the view's own format is not supported */
    v->_swizzle = sw;
    v->_level = (uint32_t)level;
    v->_isView = 1;
    v->_viewParent = [root retain];
    return v;
}
#endif
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf textureType:(NSUInteger)tt levels:(NSRange)lv slices:(NSRange)sl {
#if TARGET_ALTRA
    if (gRavynIsWS && lv.location) return [self malumLevel:lv.location swizzle:0];
#endif
    (void)pf; (void)tt; (void)lv; (void)sl; return [self retain];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf textureType:(NSUInteger)tt levels:(NSRange)lv slices:(NSRange)sl swizzle:(uint32_t)sw {
    (void)tt;
    (void)lv;
    (void)sl;
#if TARGET_ALTRA
    if (gRavynIsWS && lv.location) return [self malumLevel:lv.location swizzle:sw];
#endif
    if (!sw || sw == 0x05040302u) return [self retain];
    /* A swizzled view shares this texture's memory and remembers the swizzle: CoreAnimation reads an RG8 mask through (r,r,r,g) */
    RavynV3DMTLTexture *v = [[RavynV3DMTLTexture alloc] init];
    v->_device = _device;
    v->_width = _width;
    v->_height = _height;
    v->_pitch = _pitch;
    v->_bytesLen = _bytesLen;
    v->_pixelFormat = pf ? pf : _pixelFormat;
    v->_contents = _contents;
    v->_alphaContents = _alphaContents;
    v->_alphaPitch = _alphaPitch;
    v->_alphaLen = _alphaLen;
    v->_swizzle = sw;
    v->_isView = 1;
    v->_viewParent = [self retain];
    return v;
}
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return 1; }
#if TARGET_ALTRA
- (NSUInteger)mipmapLevelCount { return gRavynIsWS && _mips ? _mips : 1; }
#else
- (NSUInteger)mipmapLevelCount { return 1; }
#endif
- (NSUInteger)sampleCount { return 1; }
- (NSUInteger)arrayLength { return 1; }
- (NSUInteger)pixelFormat { return _pixelFormat; }
- (NSUInteger)textureType { return 2; /* MTLTextureType2D */ }
- (void *)contents { return _contents; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLTexture") == 0 || strcmp(pn, "MTLResource") == 0 || strcmp(pn, "MTLTextureSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    (void)slice; (void)bpi;
    [self replaceRegion:region mipmapLevel:level withBytes:bytes bytesPerRow:bpr];
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr {
    if (gRavynIsWS && _width == 128 && _height == 128 && _pixelFormat == 115u) {
        const uint16_t *u = (const uint16_t *)bytes;
        RAVYN_P115_LOG("repReg tex=%p lv=%lu reg=(%lu,%lu,%lu,%lu) bpr=%lu pit=%lu h=(%04x,%04x,%04x,%04x)",
                       self, (unsigned long)level, (unsigned long)region.origin.x, (unsigned long)region.origin.y,
                       (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)bpr, (unsigned long)_pitch,
                       u ? u[0] : 0u, u ? u[1] : 0u, u ? u[2] : 0u, u ? u[3] : 0u);
    }
    if (level > 0) return; /* Only populate base mip level 0 so smaller mipmaps never stomp top-left */
    if (!_contents || !bytes || !_pitch || !_bytesLen) return;
    _srcKind |= 1;
    RAVYN_DW_TRACE("repReg tex=%lux%lu(p%lu,pit=%lu) reg=(%lu,%lu,%lu,%lu) bpr=%lu",
                   (unsigned long)_width, (unsigned long)_height, (unsigned long)_pixelFormat, (unsigned long)_pitch,
                   (unsigned long)region.origin.x, (unsigned long)region.origin.y,
                   (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)bpr);
    NSUInteger bpp = ravyn_bpp(_pixelFormat);
    NSUInteger xOff = region.origin.x * bpp;
    if (xOff >= _pitch) return;
    NSUInteger n = region.size.width * bpp;
    if (bpr && n > bpr) n = bpr;
    if (xOff + n > _pitch) n = _pitch - xOff;
    for (NSUInteger y = 0; y < region.size.height && (region.origin.y + y) < _height; ++y) {
        NSUInteger dstOff = (region.origin.y + y) * _pitch + xOff;
        if (dstOff + n > _bytesLen) break;
        uint8_t *dst = (uint8_t *)_contents + dstOff;
        const uint8_t *src = (const uint8_t *)bytes + y * (bpr ? bpr : n);
        memcpy(dst, src, n);
    }
    malum_wrote(self);
}
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    (void)bpi; (void)slice;
    [self getBytes:dst bytesPerRow:bpr fromRegion:region mipmapLevel:level];
}
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    (void)level;
    if (!_contents || !dst || !_pitch || !_bytesLen) return;
#if TARGET_ALTRA
    if (gRavynIsWS) malum_gpu_fetch(self);
#endif
    NSUInteger bpp = ravyn_bpp(_pixelFormat);
    NSUInteger xOff = region.origin.x * bpp;
    if (xOff >= _pitch) return;
    NSUInteger n = region.size.width * bpp;
    if (bpr && n > bpr) n = bpr;
    if (xOff + n > _pitch) n = _pitch - xOff;
    for (NSUInteger y = 0; y < region.size.height && (region.origin.y + y) < _height; ++y) {
        NSUInteger srcOff = (region.origin.y + y) * _pitch + xOff;
        if (srcOff + n > _bytesLen) break;
        const uint8_t *src = (const uint8_t *)_contents + srcOff;
        uint8_t *out = (uint8_t *)dst + y * (bpr ? bpr : n);
        memcpy(out, src, n);
    }
}
@end

/* Shader capture (diagnostic). The plug-in has no Metal compiler yet: whatever a caller passes to
 * newLibraryWith* is dropped and the built-in library answers. To build a real front end (AIR to NIR,
 * then V3D) we need those libraries, so each distinct one is kept in /private/tmp/malum_shaders
 * (deduplicated by hash, 128 MB at most per process), and index.txt lists every library, function and
 * render pipeline with the process that asked. Nothing here changes what is drawn. */
@protocol MalumShaderBytes
- (const void *)bytes;
- (NSUInteger)length;
- (id)path;
@end
#define MALUM_SHADER_DIR "/private/tmp/malum_shaders"
static uint32_t gShaderLibSeq = 0;
static uint64_t gShaderDumpBytes = 0;
static int gShaderIndexLines = 0;

static void malum_shader_dir(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    (void)mkdir(MALUM_SHADER_DIR, 0777);
    (void)chmod(MALUM_SHADER_DIR, 0777);
}

static void malum_shader_index(const char *line) {
    if (gShaderIndexLines >= 6000 || !line) return;
    malum_shader_dir();
    /* O_WRONLY | O_APPEND | O_CREAT on Darwin */
    int fd = open(MALUM_SHADER_DIR "/index.txt", 0x0209, 0666);
    if (fd < 0) return;
    (void)fchmod(fd, 0666);
    char b[420];
    int n = snprintf(b, sizeof(b), "%d %s %s\n", getpid(), getprogname(), line);
    if (n > 0) {
        if ((size_t)n > sizeof(b) - 1) n = (int)(sizeof(b) - 1);
        (void)write(fd, b, (size_t)n);
    }
    close(fd);
    ++gShaderIndexLines;
}

/* Write one text blob to /private/tmp/malum_shaders/<prefix>_<name>.txt, once (O_WRONLY|O_CREAT|O_EXCL), as one write so threads
 * cannot interleave it the way the segmented index lines were. */
static void malum_dump_text(const char *prefix, const char *name, const char *text) {
    if (!prefix || !name || !text) return;
    malum_shader_dir();
    char path[200];
    size_t k = (size_t)snprintf(path, sizeof(path), MALUM_SHADER_DIR "/%s_", prefix);
    for (const char *p = name; *p && k + 6 < sizeof(path); ++p)
        path[k++] =
            ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')
                ? *p
                : '-';
    path[k++] = '.';
    path[k++] = 't';
    path[k++] = 'x';
    path[k++] = 't';
    path[k] = 0;
    int fd = open(path, 0x0A01, 0666);
    if (fd < 0) return;
    (void)fchmod(fd, 0666);
    size_t n = strlen(text);
    if (n > 60000u) n = 60000u;
    (void)write(fd, text, n);
    close(fd);
}

/* The parts of a render pipeline descriptor the Metal-over-Gallium library needs, read field by field. -[desc description]
 * is not used: it messages the function objects, which are ours, and an unrecognized selector there aborts WindowServer. */
static unsigned long malum_msg_ul(id o, const char *sel) {
    SEL s = sel_registerName(sel);
    if (!o || ![o respondsToSelector:s]) return 0xFFFFFFFFul;
    return ((unsigned long (*)(id, SEL))objc_msgSend)(o, s);
}
#if TARGET_ALTRA
static void malum_dump_pso(id desc, const char *label, uint32_t *vstride, uint32_t *vstep, char *buf, size_t cap) {
#else
static void malum_dump_pso(id desc, const char *label, uint32_t *vstride, uint32_t *vstep) {
    char buf[3000];
    const size_t cap = sizeof(buf);
#endif
    size_t k = (size_t)snprintf(buf, cap, "label %s\n", label);
    id cas = [desc respondsToSelector:@selector(colorAttachments)]
                 ? [desc performSelector:@selector(colorAttachments)]
                 : nil;
    for (unsigned i = 0; i < 8 && cas && k + 300 < cap; ++i) {
        id ca = ((id (*)(id, SEL, unsigned long))objc_msgSend)(
            cas, sel_registerName("objectAtIndexedSubscript:"), (unsigned long)i);
        unsigned long pf = malum_msg_ul(ca, "pixelFormat");
        if (pf == 0ul || pf == 0xFFFFFFFFul) continue;
        k += (size_t)snprintf(
            buf + k, cap - k,
            "color %u fmt=%lu blend=%lu op=%lu aop=%lu srgb=%lu drgb=%lu salpha=%lu dalpha=%lu mask=%lu\n", i,
            pf, malum_msg_ul(ca, "isBlendingEnabled"), malum_msg_ul(ca, "rgbBlendOperation"),
            malum_msg_ul(ca, "alphaBlendOperation"), malum_msg_ul(ca, "sourceRGBBlendFactor"),
            malum_msg_ul(ca, "destinationRGBBlendFactor"), malum_msg_ul(ca, "sourceAlphaBlendFactor"),
            malum_msg_ul(ca, "destinationAlphaBlendFactor"), malum_msg_ul(ca, "writeMask"));
    }
    k += (size_t)snprintf(buf + k, cap - k, "depth fmt=%lu stencil fmt=%lu samples=%lu\n",
                          malum_msg_ul(desc, "depthAttachmentPixelFormat"),
                          malum_msg_ul(desc, "stencilAttachmentPixelFormat"),
                          malum_msg_ul(desc, "rasterSampleCount"));
    id vd = [desc respondsToSelector:@selector(vertexDescriptor)]
                ? [desc performSelector:@selector(vertexDescriptor)]
                : nil;
    if (vd) {
        id attrs =
            [vd respondsToSelector:@selector(attributes)] ? [vd performSelector:@selector(attributes)] : nil;
        id lays = [vd respondsToSelector:@selector(layouts)] ? [vd performSelector:@selector(layouts)] : nil;
        for (unsigned i = 0; i < 31 && attrs && k + 120 < cap; ++i) {
            id a = ((id (*)(id, SEL, unsigned long))objc_msgSend)(
                attrs, sel_registerName("objectAtIndexedSubscript:"), (unsigned long)i);
            unsigned long f = malum_msg_ul(a, "format");
            if (f == 0ul || f == 0xFFFFFFFFul) continue;
            k += (size_t)snprintf(buf + k, cap - k, "attr %u fmt=%lu off=%lu buf=%lu\n", i, f,
                                  malum_msg_ul(a, "offset"), malum_msg_ul(a, "bufferIndex"));
        }
        for (unsigned i = 0; i < 31 && lays && k + 120 < cap; ++i) {
            id l = ((id (*)(id, SEL, unsigned long))objc_msgSend)(
                lays, sel_registerName("objectAtIndexedSubscript:"), (unsigned long)i);
            unsigned long st = malum_msg_ul(l, "stride");
            if (st == 0ul || st == 0xFFFFFFFFul) continue;
            if (vstride && i < 16) {
                vstride[i] = (uint32_t)st;
                vstep[i] = (uint32_t)malum_msg_ul(l, "stepFunction");
            }
            k += (size_t)snprintf(buf + k, cap - k, "layout %u stride=%lu step=%lu rate=%lu\n", i, st,
                                  malum_msg_ul(l, "stepFunction"), malum_msg_ul(l, "stepRate"));
        }
    }
    malum_dump_text("pso", label, buf);
}

static uint64_t malum_fnv64(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* Logs one library (and keeps its bytes when there are any); returns the id the index uses for it. */
static uint32_t malum_shader_capture(const char *kind, const void *bytes, size_t len, const char *what) {
    uint32_t id = ++gShaderLibSeq;
    char line[360];
    if (bytes && len) {
        uint64_t h = malum_fnv64((const uint8_t *)bytes, len);
        if (gShaderDumpBytes + len <= (128ULL << 20)) {
            char path[128];
            snprintf(path, sizeof(path), MALUM_SHADER_DIR "/%s_%016llx.bin", kind, (unsigned long long)h);
            malum_shader_dir();
            /* O_WRONLY | O_CREAT | O_EXCL: the first process to see a library writes it */
            int fd = open(path, 0x0A01, 0644);
            if (fd >= 0) {
                const uint8_t *q = (const uint8_t *)bytes;
                size_t left = len;
                while (left) {
                    long w = write(fd, q, left);
                    if (w <= 0) break;
                    q += w;
                    left -= (size_t)w;
                }
                (void)fchmod(fd, 0644);
                close(fd);
                gShaderDumpBytes += len;
            }
        }
        snprintf(line, sizeof(line), "lib L%u %s len=%lu hash=%016llx %s", id, kind, (unsigned long)len,
                 (unsigned long long)h, what ? what : "");
    } else {
        snprintf(line, sizeof(line), "lib L%u %s %s", id, kind, what ? what : "");
    }
    malum_shader_index(line);
    return id;
}

static uint32_t malum_shader_capture_data(const char *kind, id data, const char *what) {
    const void *b = NULL;
    size_t n = 0;
    if (data && [data respondsToSelector:@selector(bytes)] && [data respondsToSelector:@selector(length)]) {
        b = [(id<MalumShaderBytes>)data bytes];
        n = (size_t)[(id<MalumShaderBytes>)data length];
    }
    return malum_shader_capture(kind, b, n, what ? what : (data ? object_getClassName(data) : "nil"));
}

static const char *malum_url_path(id url) {
    if (!url) return "nil";
    if ([url respondsToSelector:@selector(path)]) {
        id p = [(id<MalumShaderBytes>)url path];
        if (p && [p respondsToSelector:@selector(UTF8String)]) {
            const char *c = [(NSString *)p UTF8String];
            if (c) return c;
        }
    }
    return object_getClassName(url);
}

/* Function constants (diagnostic). CoreAnimation specializes a few uber-shaders of QuartzCore's library
 * (fixed_vert_*, fixed_frag_*) with MTLFunctionConstantValues; the names it asks for (TimgXhfcu_Isrc ...)
 * are only labels. MTLFunctionConstantValues has no public getter, so its three setters are wrapped in
 * WindowServer and what each object was given is kept here, then written to the index with the base
 * function name when the specialized function is asked for. */
typedef void (*MalumIMP)(void);
extern void *class_getInstanceMethod(id cls, SEL sel);
extern void *class_getInstanceVariable(id cls, const char *name);
extern ptrdiff_t ivar_getOffset(void *ivar);
#include "malum_surface_seed.h"
extern MalumIMP method_setImplementation(void *m, MalumIMP imp);
extern MalumIMP method_getImplementation(void *m);
extern const char *method_getTypeEncoding(void *m);

typedef struct {
    int32_t index; /* -1: set by name */
    uint16_t type; /* MTLDataType */
    uint8_t size;
    uint8_t bytes[16];
    char name[48];
} MalumFC;
typedef struct {
    id obj;
    uint32_t n;
    MalumFC c[64];
} MalumFCSet;
static MalumFCSet gFC[96];
static uint32_t gFCNext = 0;

static unsigned malum_mtl_type_size(NSUInteger t) {
    if (t >= 3 && t <= 6) return 4u * (unsigned)(t - 2);    /* float..float4 */
    if (t >= 16 && t <= 19) return 2u * (unsigned)(t - 15); /* half..half4 */
    if (t >= 29 && t <= 32) return 4u * (unsigned)(t - 28); /* int..int4 */
    if (t >= 33 && t <= 36) return 4u * (unsigned)(t - 32); /* uint..uint4 */
    if (t >= 37 && t <= 40) return 2u * (unsigned)(t - 36); /* short */
    if (t >= 41 && t <= 44) return 2u * (unsigned)(t - 40); /* ushort */
    if (t >= 45 && t <= 48) return (unsigned)(t - 44);      /* char */
    if (t >= 49 && t <= 52) return (unsigned)(t - 48);      /* uchar */
    if (t >= 53 && t <= 56) return (unsigned)(t - 52);      /* bool */
    if (t >= 81 && t <= 84) return 8u * (unsigned)(t - 80); /* long */
    if (t >= 85 && t <= 88) return 8u * (unsigned)(t - 84); /* ulong */
    return 4u;
}

static MalumFCSet *malum_fc_set(id obj, int create) {
    for (uint32_t i = 0; i < 96u; ++i) {
        uint32_t k = (gFCNext + 95u - i) % 96u; /* newest first: an address can be reused */
        if (gFC[k].obj == obj) return &gFC[k];
    }
    if (!create) return NULL;
    MalumFCSet *e = &gFC[gFCNext];
    gFCNext = (gFCNext + 1u) % 96u;
    e->obj = obj;
    e->n = 0;
    return e;
}

static void malum_fc_record(id obj, const void *val, NSUInteger type, int32_t index, const char *name) {
    MalumFCSet *e = malum_fc_set(obj, 1);
    MalumFC *c = NULL;
    for (uint32_t i = 0; i < e->n; ++i) {
        if (index >= 0 ? e->c[i].index == index
                       : (e->c[i].index < 0 && name && strcmp(e->c[i].name, name) == 0)) {
            c = &e->c[i];
            break;
        }
    }
    if (!c) {
        if (e->n >= 64u) return;
        c = &e->c[e->n++];
    }
    unsigned sz = malum_mtl_type_size(type);
    if (sz > 16u) sz = 16u;
    c->index = index;
    c->type = (uint16_t)type;
    c->size = (uint8_t)sz;
    for (unsigned i = 0; i < 16u; ++i)
        c->bytes[i] = (val && i < sz) ? ((const uint8_t *)val)[i] : 0u;
    c->name[0] = 0;
    if (name) snprintf(c->name, sizeof(c->name), "%s", name);
}

/* [0] MTLFunctionConstantValues, [1] MTLFunctionConstantValuesInternal (Metal hands out the subclass, which
 * overrides the setters). An object of either class calls the original of its own class: the hook looks the
 * class up by name, so a subclass that inherits a setter still reaches the base class's original. */
typedef void (*MalumFCAtIndexFn)(id, SEL, const void *, NSUInteger, NSUInteger);
typedef void (*MalumFCWithNameFn)(id, SEL, const void *, NSUInteger, id);
typedef void (*MalumFCRangeFn)(id, SEL, const void *, NSUInteger, NSRange);
static MalumFCAtIndexFn gOrigFCAtIndex[2];
static MalumFCWithNameFn gOrigFCWithName[2];
static MalumFCRangeFn gOrigFCRange[2];
static int gFCInternalOverrides[3]; /* per selector: the Internal class has its own implementation */

static int malum_fc_slot(id self, int sel) {
    const char *cn = object_getClassName(self);
    return (gFCInternalOverrides[sel] && cn && strcmp(cn, "MTLFunctionConstantValuesInternal") == 0) ? 1 : 0;
}
static void malum_fc_at_index(id self, SEL cmd, const void *val, NSUInteger type, NSUInteger index) {
    malum_fc_record(self, val, type, (int32_t)index, NULL);
    MalumFCAtIndexFn f = gOrigFCAtIndex[malum_fc_slot(self, 0)];
    if (f) f(self, cmd, val, type, index);
}
static void malum_fc_with_name(id self, SEL cmd, const void *val, NSUInteger type, id name) {
    const char *n =
        (name && [name respondsToSelector:@selector(UTF8String)]) ? [(NSString *)name UTF8String] : NULL;
    malum_fc_record(self, val, type, -1, n ? n : "?");
    MalumFCWithNameFn f = gOrigFCWithName[malum_fc_slot(self, 1)];
    if (f) f(self, cmd, val, type, name);
}
static void malum_fc_range(id self, SEL cmd, const void *vals, NSUInteger type, NSRange r) {
    unsigned sz = malum_mtl_type_size(type);
    for (NSUInteger i = 0; vals && i < r.length; ++i)
        malum_fc_record(self, (const uint8_t *)vals + i * sz, type, (int32_t)(r.location + i), NULL);
    MalumFCRangeFn f = gOrigFCRange[malum_fc_slot(self, 2)];
    if (f) f(self, cmd, vals, type, r);
}

static void malum_install_fc_hooks(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    id base = objc_getClass("MTLFunctionConstantValues");
    id internal = objc_getClass("MTLFunctionConstantValuesInternal");
    if (!base) {
        malum_shader_index("fc hooks: no MTLFunctionConstantValues");
        return;
    }
    SEL sels[3] = {@selector(setConstantValue:type:atIndex:), @selector(setConstantValue:type:withName:),
                   @selector(setConstantValues:type:withRange:)};
    MalumIMP hooks[3] = {(MalumIMP)malum_fc_at_index, (MalumIMP)malum_fc_with_name, (MalumIMP)malum_fc_range};
    void *mb[3], *mi[3];
    for (int k = 0; k < 3; ++k) {
        mb[k] = class_getInstanceMethod(base, sels[k]);
        mi[k] = internal ? class_getInstanceMethod(internal, sels[k]) : NULL;
        /* the subclass's own method only when it differs from the base class's (else it is inherited) */
        gFCInternalOverrides[k] = (mi[k] && mi[k] != mb[k]) ? 1 : 0;
    }
    for (int k = 0; k < 3; ++k) {
        MalumIMP ob = mb[k] ? method_setImplementation(mb[k], hooks[k]) : NULL;
        MalumIMP oi = gFCInternalOverrides[k] ? method_setImplementation(mi[k], hooks[k]) : NULL;
        if (k == 0) {
            gOrigFCAtIndex[0] = (MalumFCAtIndexFn)ob;
            gOrigFCAtIndex[1] = (MalumFCAtIndexFn)oi;
        }
        if (k == 1) {
            gOrigFCWithName[0] = (MalumFCWithNameFn)ob;
            gOrigFCWithName[1] = (MalumFCWithNameFn)oi;
        }
        if (k == 2) {
            gOrigFCRange[0] = (MalumFCRangeFn)ob;
            gOrigFCRange[1] = (MalumFCRangeFn)oi;
        }
    }
    char line[160];
    snprintf(line, sizeof(line), "fc hooks: base=%d/%d/%d internal=%s overrides=%d/%d/%d", mb[0] != NULL,
             mb[1] != NULL, mb[2] != NULL, internal ? "yes" : "no", gFCInternalOverrides[0],
             gFCInternalOverrides[1], gFCInternalOverrides[2]);
    malum_shader_index(line);
}

/* One "spec" line per specialization, then one "c" line per constant: index (or -1 and the name),
 * MTLDataType, and the value's bytes in hex. */
#if TARGET_ALTRA
/* The lines of one specialization must stay together: WindowServer builds them on several threads. */
static void malum_log_spec_lines(uint32_t lib, id base, id spec, id vals);
static void malum_log_spec(uint32_t lib, id base, id spec, id vals) {
    static int lock;
    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
    malum_log_spec_lines(lib, base, spec, vals);
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
}
static void malum_log_spec_lines(uint32_t lib, id base, id spec, id vals) {
#else
static void malum_log_spec(uint32_t lib, id base, id spec, id vals) {
#endif
    if (!lib) return;
    const char *b =
        (base && [base respondsToSelector:@selector(UTF8String)]) ? [(NSString *)base UTF8String] : NULL;
    const char *sp =
        (spec && [spec respondsToSelector:@selector(UTF8String)]) ? [(NSString *)spec UTF8String] : NULL;
    MalumFCSet *e = vals ? malum_fc_set(vals, 0) : NULL;
    char line[300];
    snprintf(line, sizeof(line), "spec L%u base=%s name=%s vals=%s n=%u", lib, b ? b : "-", sp ? sp : "-",
             vals ? object_getClassName(vals) : "nil", e ? e->n : 0u);
    malum_shader_index(line);
    if (vals && (!e || e->n == 0u) && [vals respondsToSelector:@selector(description)]) {
        id d = [vals performSelector:@selector(description)];
        const char *ds =
            (d && [d respondsToSelector:@selector(UTF8String)]) ? [(NSString *)d UTF8String] : NULL;
        if (ds) {
            malum_dump_text("spec", sp ? sp : (b ? b : "x"), ds);
            /* one line per 280 bytes, newlines flattened */
            size_t dl = strlen(ds);
            for (size_t off = 0; off < dl && off < 4200u; off += 280u) {
                char seg[300];
                size_t k = 0;
                for (size_t q = off; q < dl && q < off + 280u; ++q)
                    seg[k++] = (ds[q] == '\n') ? '|' : ds[q];
                seg[k] = 0;
                snprintf(line, sizeof(line), "d %s", seg);
                malum_shader_index(line);
            }
        }
    }
    for (uint32_t i = 0; e && i < e->n; ++i) {
        char hex[40];
        unsigned k = 0;
        for (unsigned j = 0; j < e->c[i].size && k + 2 < sizeof(hex); ++j)
            k += (unsigned)snprintf(hex + k, sizeof(hex) - k, "%02x", e->c[i].bytes[j]);
        hex[k] = 0;
        snprintf(line, sizeof(line), "c %d %u %s %s", e->c[i].index, e->c[i].type, hex,
                 e->c[i].name[0] ? e->c[i].name : "-");
        malum_shader_index(line);
    }
}

@implementation RavynV3DMTLFunction
RAVYN_RESOLVE_FALLBACK
#if TARGET_ALTRA
- (void)dealloc { if (_name) [_name release]; free(_gpuSpec); [super dealloc]; }
#else
- (void)dealloc { if (_name) [_name release]; [super dealloc]; }
#endif
- (NSString *)name { return _name; }
- (NSString *)label { return _name; }
- (void)setLabel:(NSString *)label { (void)label; }
- (id)device { return _device; }
- (NSUInteger)functionType {
    const char *s = _name ? [_name UTF8String] : NULL;
    if (s) {
        for (const char *p = s; *p; ++p) {
            if (p[0] == 'v' && p[1] == 'e' && p[2] == 'r' && p[3] == 't') return 1; /* Vertex */
            if (p[0] == 'f' && p[1] == 'r' && p[2] == 'a' && p[3] == 'g') return 2; /* Fragment */
        }
    }
    return 3; /* Kernel */
}
- (NSUInteger)patchType { return 0; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSUInteger)options { return 0; }
- (id)vertexAttributes { id c = objc_getClass("NSArray"); return c ? [c performSelector:@selector(array)] : nil; }
- (id)stageInputAttributes { id c = objc_getClass("NSArray"); return c ? [c performSelector:@selector(array)] : nil; }
- (id)functionConstantsDictionary { id c = objc_getClass("NSDictionary"); return c ? [c performSelector:@selector(dictionary)] : nil; }
- (id)newArgumentEncoderWithBufferIndex:(NSUInteger)idx {
    (void)idx;
    RavynV3DMTLArgumentEncoder *ae = [[RavynV3DMTLArgumentEncoder alloc] init];
    ae->_device = _device;
    return ae;
}
- (const void *)bitCodeHash {
    static uint8_t h[32] = { 0x52, 0x41, 0x56, 0x59, 0x4E, 0x33, 0x44, 0x01 };
    return h;
}
@end

#if TARGET_ALTRA
static id malum_fn_spec(id fn, id base, id vals) {
    const char *b = base ? [(NSString *)base UTF8String] : NULL;
    id d = (vals && [vals respondsToSelector:@selector(description)]) ? [vals performSelector:@selector(description)] : nil;
    const char *c = (d && [d respondsToSelector:@selector(UTF8String)]) ? [(NSString *)d UTF8String] : "";
    if (!fn || !b || !c) return fn;
    size_t n = strlen(b) + strlen(c) + 2;
    char *t = (char *)malloc(n);
    if (!t) return fn;
    snprintf(t, n, "%s\n%s", b, c);
    free(((RavynV3DMTLFunction *)fn)->_gpuSpec);
    ((RavynV3DMTLFunction *)fn)->_gpuSpec = t;
    return fn;
}
#define MALUM_FN(fn, base, vals) malum_fn_spec(fn, base, vals)
#else
#define MALUM_FN(fn, base, vals) (fn)
#endif

@implementation RavynV3DMTLLibrary
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)newFunctionWithName:(NSString *)name {
    RavynV3DMTLFunction *fn = [[RavynV3DMTLFunction alloc] init];
    fn->_device = _device;
    fn->_name = name ? [name retain] : [[NSString stringWithUTF8String:"kernel_main"] retain];
    fn->_malumLibId = _malumLibId;
    if (_malumLibId) {
        char line[300];
        const char *n = [fn->_name UTF8String];
        snprintf(line, sizeof(line), "fn L%u %s", _malumLibId, n ? n : "?");
        malum_shader_index(line);
    }
    return fn;
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals error:(NSError **)err {
    if (err) *err = nil;
    malum_log_spec(_malumLibId, name, nil, vals);
    return MALUM_FN([self newFunctionWithName:name], name, vals);
}
- (void)newFunctionWithName:(NSString *)name constantValues:(id)vals completionHandler:(void (^)(id, NSError *))handler {
    (void)vals;
    id fn = MALUM_FN([self newFunctionWithName:name], name, vals);
    if (handler) ravyn_invoke_block2((id)handler, fn, nil);
    if (fn) [fn release];
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals pipelineLibrary:(id)pl error:(NSError **)err {
    (void)pl;
    if (err) *err = nil;
    malum_log_spec(_malumLibId, name, nil, vals);
    return MALUM_FN([self newFunctionWithName:name], name, vals);
}
- (void)newFunctionWithName:(NSString *)name constantValues:(id)vals pipelineLibrary:(id)pl completionHandler:(void (^)(id, NSError *))handler {
    (void)vals; (void)pl;
    id fn = MALUM_FN([self newFunctionWithName:name], name, vals);
    if (handler) ravyn_invoke_block2((id)handler, fn, nil);
    if (fn) [fn release];
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals functionCache:(id)fc specializedName:(NSString *)sname error:(NSError **)err {
    (void)fc;
    if (err) *err = nil;
    malum_log_spec(_malumLibId, name, sname, vals);
    return MALUM_FN([self newFunctionWithName:(sname ? sname : name)], name, vals);
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals options:(NSUInteger)opts error:(NSError **)err {
    (void)opts;
    if (err) *err = nil;
    malum_log_spec(_malumLibId, name, nil, vals);
    return MALUM_FN([self newFunctionWithName:name], name, vals);
}
- (id)newFunctionWithDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    NSString *nm = nil;
    if (desc && [desc respondsToSelector:@selector(specializedName)]) nm = [desc performSelector:@selector(specializedName)];
    if (!nm && desc && [desc respondsToSelector:@selector(name)]) nm = [desc performSelector:@selector(name)];
    if (desc) {
        id base = [desc respondsToSelector:@selector(name)] ? [desc performSelector:@selector(name)] : nil;
        id sp = [desc respondsToSelector:@selector(specializedName)]
                    ? [desc performSelector:@selector(specializedName)]
                    : nil;
        id cv = [desc respondsToSelector:@selector(constantValues)]
                    ? [desc performSelector:@selector(constantValues)]
                    : nil;
        malum_log_spec(_malumLibId, base, sp, cv);
#if TARGET_ALTRA
        return malum_fn_spec([self newFunctionWithName:nm], base, cv);
#endif
    }
    return [self newFunctionWithName:nm];
}
- (void)newFunctionWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    NSError *err = nil;
    id fn = [self newFunctionWithDescriptor:desc error:&err];
    if (handler) ravyn_invoke_block2((id)handler, fn, err);
    if (fn) [fn release];
}
- (id)newIntersectionFunctionWithDescriptor:(id)desc error:(NSError **)err {
    return [self newFunctionWithDescriptor:desc error:err];
}
- (void)newIntersectionFunctionWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    [self newFunctionWithDescriptor:desc completionHandler:handler];
}
- (id)newExternFunctionWithName:(NSString *)name { return [self newFunctionWithName:name]; }
- (id)functionNames { id c = objc_getClass("NSArray"); return c ? [c performSelector:@selector(array)] : nil; }
- (NSInteger)type { return 0; }
- (NSString *)installName { return nil; }
- (BOOL)shaderValidationEnabled { return NO; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLLibrary") == 0 || strcmp(pn, "MTLLibrarySPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

@interface RavynV3DMTLBinaryArchive : NSObject { @public RavynV3DMTLDevice *_device; NSString *_label; } @end
@implementation RavynV3DMTLBinaryArchive
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLBinaryArchive") == 0 || strcmp(pn, "MTLBinaryArchiveSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(id)d error:(NSError **)e { (void)d; if (e) *e = nil; return YES; }
- (BOOL)addComputePipelineFunctionsWithDescriptor:(id)d error:(NSError **)e { (void)d; if (e) *e = nil; return YES; }
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(id)d error:(NSError **)e { (void)d; if (e) *e = nil; return YES; }
- (BOOL)addFunctionWithDescriptor:(id)d library:(id)l error:(NSError **)e { (void)d; (void)l; if (e) *e = nil; return YES; }
- (BOOL)serializeToURL:(id)u error:(NSError **)e { (void)u; if (e) *e = nil; return YES; }
@end

@interface RavynV3DMTLPipelineLibrary : NSObject { @public RavynV3DMTLDevice *_device; NSString *_label; } @end
@implementation RavynV3DMTLPipelineLibrary
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLPipelineLibrary") == 0 || strcmp(pn, "MTLPipelineLibrarySPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (id)pipelineNames { id c = objc_getClass("NSArray"); return c ? [c performSelector:@selector(array)] : nil; }
- (BOOL)disableRunTimeCompilation { return NO; }
- (void)setDisableRunTimeCompilation:(BOOL)v { (void)v; }
- (id)newRenderPipelineStateWithName:(NSString *)n options:(NSUInteger)o reflection:(id *)r error:(NSError **)e {
    (void)n; (void)o; if (r) *r = nil; if (e) *e = nil;
    RavynV3DMTLRenderPipelineState *pso = [[RavynV3DMTLRenderPipelineState alloc] init];
    pso->_device = _device;
    return pso;
}
- (id)newComputePipelineStateWithName:(NSString *)n options:(NSUInteger)o reflection:(id *)r error:(NSError **)e {
    (void)n; (void)o; if (r) *r = nil; if (e) *e = nil;
    RavynV3DMTLComputePipelineState *pso = [[RavynV3DMTLComputePipelineState alloc] init];
    pso->_device = _device;
    return pso;
}
- (id)newRenderPipelineDescriptorWithName:(NSString *)n error:(NSError **)e {
    (void)n; if (e) *e = nil;
    id c = objc_getClass("MTLRenderPipelineDescriptor");
    return c ? [[c alloc] init] : nil;
}
- (id)newComputePipelineDescriptorWithName:(NSString *)n error:(NSError **)e {
    (void)n; if (e) *e = nil;
    id c = objc_getClass("MTLComputePipelineDescriptor");
    return c ? [[c alloc] init] : nil;
}
@end

@implementation RavynV3DMTLComputePipelineState
RAVYN_RESOLVE_FALLBACK
- (void)dealloc {
#if TARGET_ALTRA
    free(_gpuText);
#endif
    [super dealloc];
}
- (id)device { return _device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && strcmp(pn, "MTLComputePipelineState") == 0) return YES;
    return [super conformsToProtocol:aProtocol];
}
@end

@implementation RavynV3DMTLArgumentEncoder
RAVYN_RESOLVE_FALLBACK
- (void)dealloc {
    if (_argBuf) [_argBuf release];
    if (_label) [_label release];
    [super dealloc];
}
- (id)device { return _device; }
- (NSUInteger)encodedLength { return 512; }
- (NSUInteger)alignment { return 8; }
- (void)setArgumentBuffer:(id)buf offset:(NSUInteger)off {
    ravyn_assign_retained((id *)&_argBuf, buf, "RavynV3DMTLBuffer");
    _argOff = off;
}
- (void)setArgumentBuffer:(id)buf startOffset:(NSUInteger)off arrayElement:(NSUInteger)el {
    [self setArgumentBuffer:buf offset:off + el * 512];
}
- (void)setBuffer:(id)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (!_argBuf || !_argBuf->_contents) return;
    NSUInteger pos = _argOff + idx * 8;
    if (pos + 8 > _argBuf->_length) return;
    uint64_t val = buf ? ([(RavynV3DMTLBuffer *)buf gpuAddress] + off) : 0ULL;
    memcpy((uint8_t *)_argBuf->_contents + pos, &val, 8);
}
- (void)setBuffers:(const id *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setBuffer:(bufs ? bufs[i] : nil) offset:(offs ? offs[i] : 0) atIndex:r.location + i];
}
- (void)setTexture:(id)tex atIndex:(NSUInteger)idx {
    if (!_argBuf || !_argBuf->_contents) return;
    NSUInteger pos = _argOff + idx * 8;
    if (pos + 8 > _argBuf->_length) return;
    uint64_t rid = tex ? [(RavynV3DMTLTexture *)tex gpuResourceID] : 0ULL;
    memcpy((uint8_t *)_argBuf->_contents + pos, &rid, 8);
}
- (void)setTextures:(const id *)texs withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setTexture:(texs ? texs[i] : nil) atIndex:r.location + i];
}
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx {
    if (!_argBuf || !_argBuf->_contents) return;
    NSUInteger pos = _argOff + idx * 8;
    if (pos + 8 > _argBuf->_length) return;
    uint64_t val = s ? 1ULL : 0ULL;
    memcpy((uint8_t *)_argBuf->_contents + pos, &val, 8);
}
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setSamplerState:(s ? s[i] : nil) atIndex:r.location + i];
}
- (void *)constantDataAtIndex:(NSUInteger)idx {
    if (_argBuf && _argBuf->_contents) {
        NSUInteger pos = _argOff + idx * 8;
        if (pos + 8 <= _argBuf->_length) return (uint8_t *)_argBuf->_contents + pos;
    }
    return _scratch;
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

@implementation RavynV3DMTLRenderPipelineState
RAVYN_RESOLVE_FALLBACK
- (void)dealloc {
    if (_label) [_label release];
    if (_vertName) [_vertName release];
    if (_fragName) [_fragName release];
#if TARGET_ALTRA
    free(_gpuText);
#endif
    [super dealloc];
}
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLRenderPipelineState") == 0 || strcmp(pn, "MTLRenderPipelineStateSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
@end

@implementation RavynV3DMTLDepthStencilState
RAVYN_RESOLVE_FALLBACK
- (id)device { return _device; }
@end

@implementation RavynV3DMTLSamplerState
RAVYN_RESOLVE_FALLBACK
- (id)device { return _device; }
@end

@implementation RavynV3DMTLHeap
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (NSUInteger)size { return _size ? _size : (64UL * 1024UL * 1024UL); }
- (NSUInteger)usedSize { return _usedSize; }
- (NSUInteger)currentAllocatedSize { return _size ? _size : _usedSize; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    (void)alignment;
    return (_size > _usedSize) ? (_size - _usedSize) : (16UL * 1024UL * 1024UL);
}
- (NSUInteger)storageMode { return _storageMode; }
- (NSUInteger)cpuCacheMode { return _cpuCacheMode; }
- (NSUInteger)hazardTrackingMode { return _hazardTrackingMode; }
- (NSUInteger)protectionOptions { return 0; }
- (NSUInteger)type { return 0; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options {
    _usedSize += length;
    return [_device newBufferWithLength:length options:options];
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset {
    (void)offset;
    return [self newBufferWithLength:length options:options];
}
- (id)newTextureWithDescriptor:(id)desc { return [_device newTextureWithDescriptor:desc]; }
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)offset { (void)offset; return [_device newTextureWithDescriptor:desc]; }
- (NSUInteger)setPurgeableState:(NSUInteger)state { return state; }
@end

@implementation RavynV3DMTLFence
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLFence") == 0 || strcmp(pn, "MTLFenceSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

@implementation RavynV3DMTLEvent
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (uint64_t)signaledValue { return _signaledValue; }
- (void)setSignaledValue:(uint64_t)val { _signaledValue = val; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

#if TARGET_ALTRA
static int malum_gpu_copy(RavynV3DMTLTexture *src, NSUInteger sl, MTLOrigin so, MTLSize sz, RavynV3DMTLTexture *dst,
                          NSUInteger dl, MTLOrigin d);
static void malum_gpu_mips(RavynV3DMTLTexture *t);
#endif

@implementation RavynV3DMTLBlitCommandEncoder
RAVYN_RESOLVE_FALLBACK
- (void)copyFromBuffer:(RavynV3DMTLBuffer *)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(RavynV3DMTLBuffer *)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size {
    if (!src || !dst || !size || !_cb) return;
    if (src->_contents && dst->_contents && srcOff < src->_length && dstOff < dst->_length) {
        NSUInteger n = size;
        if (srcOff + n > src->_length) n = src->_length - srcOff;
        if (dstOff + n > dst->_length) n = dst->_length - dstOff;
        memcpy((uint8_t *)dst->_contents + dstOff, (const uint8_t *)src->_contents + srcOff, n);
    }
}
#if TARGET_ALTRA
- (void)generateMipmapsForTexture:(RavynV3DMTLTexture *)t {
    if (gRavynIsWS && ravyn_is_cls(t, "RavynV3DMTLTexture") && t->_mips > 1) malum_gpu_mips(t);
}
#endif
- (void)copyFromTexture:(RavynV3DMTLTexture *)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
              toTexture:(RavynV3DMTLTexture *)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)do_ {
    (void)ss; (void)sl; (void)ds;
#if TARGET_ALTRA
    if (gRavynIsWS && malum_gpu_copy(src, sl, so, sz, dst, dl, do_)) return;
#endif
    if (dl > 0) return; /* Ignore mipmap level > 0 copies so level 0 stays intact */
    if (!src || !dst || !_cb) return;
    NSUInteger w = sz.width ? sz.width : src->_width;
    NSUInteger h = sz.height ? sz.height : src->_height;
    if (gRavynIsWS && dst->_width == 128 && dst->_height == 128 && dst->_pixelFormat == 115u) {
        RAVYN_P115_LOG("copyTex dst=%p dl=%lu src=%p(%lux%lu,p%lu,io=%p) so=(%lu,%lu) sz=(%lu,%lu) do=(%lu,%lu)",
                       dst, (unsigned long)dl, src, (unsigned long)src->_width, (unsigned long)src->_height,
                       (unsigned long)src->_pixelFormat, src->_iosurface,
                       (unsigned long)so.x, (unsigned long)so.y, (unsigned long)sz.width, (unsigned long)sz.height,
                       (unsigned long)do_.x, (unsigned long)do_.y);
    }
    if (!src->_contents || !dst->_contents || !src->_pitch || !dst->_pitch) return;
    dst->_srcKind |= 4;
    NSUInteger bpp = ravyn_bpp(dst->_pixelFormat);
    NSUInteger sx = so.x * bpp, dx = do_.x * bpp;
    if (sx >= src->_pitch || dx >= dst->_pitch) return;
    NSUInteger rowBytes = w * bpp;
    if (sx + rowBytes > src->_pitch) rowBytes = src->_pitch - sx;
    if (dx + rowBytes > dst->_pitch) rowBytes = dst->_pitch - dx;
    for (NSUInteger y = 0; y < h && (so.y + y) < src->_height && (do_.y + y) < dst->_height; ++y) {
        NSUInteger sOff = (so.y + y) * src->_pitch + sx;
        NSUInteger dOff = (do_.y + y) * dst->_pitch + dx;
        if (sOff + rowBytes > src->_bytesLen || dOff + rowBytes > dst->_bytesLen) break;
        memcpy((uint8_t *)dst->_contents + dOff, (const uint8_t *)src->_contents + sOff, rowBytes);
    }
    malum_wrote(dst);
    if (dst->_iosurface && dst->_width >= 640 && dst->_height >= 400 &&
        (ravyn_bpp(dst->_pixelFormat) == 4 || ravyn_bpp(dst->_pixelFormat) == 8) && !_cb->_presentTex) {
        _cb->_presentTex = [dst retain];
    }
    if (gRavynIsWS) {
        RAVYN_TRACE("blitTex %lux%lu(pf=%lu,nz=%lu) -> %lux%lu(pf=%lu,io=%p)",
                    (unsigned long)src->_width, (unsigned long)src->_height, (unsigned long)src->_pixelFormat,
                    (unsigned long)ravyn_sample_nz(src),
                    (unsigned long)dst->_width, (unsigned long)dst->_height, (unsigned long)dst->_pixelFormat,
                    dst->_iosurface);
    }
}
- (void)copyFromBuffer:(RavynV3DMTLBuffer *)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)sbpr sourceBytesPerImage:(NSUInteger)sbpi
            sourceSize:(MTLSize)sz toTexture:(RavynV3DMTLTexture *)dst
      destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
     destinationOrigin:(MTLOrigin)do_ {
    (void)sbpi; (void)ds;
    if (dl > 0) return; /* Ignore mipmap level > 0 uploads so level 0 stays intact */
    if (!ravyn_is_cls(src, "RavynV3DMTLBuffer") || !ravyn_is_cls(dst, "RavynV3DMTLTexture")) return;
    if (gRavynIsWS && dst->_width == 128 && dst->_height == 128 && dst->_pixelFormat == 115u) {
        const uint16_t *u = (const uint16_t *)((const uint8_t *)src->_contents + srcOff);
        RAVYN_P115_LOG("copyBuf dst=%p dl=%lu srcOff=%lu sbpr=%lu sz=(%lu,%lu) do=(%lu,%lu) h=(%04x,%04x,%04x,%04x)",
                       dst, (unsigned long)dl, (unsigned long)srcOff, (unsigned long)sbpr,
                       (unsigned long)sz.width, (unsigned long)sz.height, (unsigned long)do_.x, (unsigned long)do_.y,
                       u[0], u[1], u[2], u[3]);
    }
    if (!src->_contents || !dst->_contents || dst->_ioLockOpts == 1u || !dst->_pitch || srcOff >= src->_length) return;
    dst->_srcKind |= 2;
    NSUInteger bpp = ravyn_bpp(dst->_pixelFormat);
    NSUInteger rowBytes = sz.width * bpp;
    NSUInteger srcPitch = sbpr ? sbpr : rowBytes;
    NSUInteger dxOff = do_.x * bpp;
    if (dxOff >= dst->_pitch) return;
    if (dxOff + rowBytes > dst->_pitch) rowBytes = dst->_pitch - dxOff;
    if (rowBytes > srcPitch) rowBytes = srcPitch;
    for (NSUInteger y = 0; y < sz.height && (do_.y + y) < dst->_height; ++y) {
        NSUInteger sOff = srcOff + y * srcPitch;
        NSUInteger dOff = (do_.y + y) * dst->_pitch + dxOff;
        if (sOff + rowBytes > src->_length || dOff + rowBytes > dst->_bytesLen) break;
        memcpy((uint8_t *)dst->_contents + dOff, (const uint8_t *)src->_contents + sOff, rowBytes);
    }
    malum_wrote(dst);
}
- (void)copyFromBuffer:(RavynV3DMTLBuffer *)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)sbpr sourceBytesPerImage:(NSUInteger)sbpi
            sourceSize:(MTLSize)sz toTexture:(RavynV3DMTLTexture *)dst
      destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
     destinationOrigin:(MTLOrigin)do_ options:(NSUInteger)opts {
    (void)opts;
    [self copyFromBuffer:src sourceOffset:srcOff sourceBytesPerRow:sbpr sourceBytesPerImage:sbpi
              sourceSize:sz toTexture:dst destinationSlice:ds destinationLevel:dl destinationOrigin:do_];
}
- (void)copyFromTexture:(RavynV3DMTLTexture *)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
               toBuffer:(RavynV3DMTLBuffer *)dst destinationOffset:(NSUInteger)dstOff
 destinationBytesPerRow:(NSUInteger)dbpr destinationBytesPerImage:(NSUInteger)dbpi {
    (void)ss; (void)sl; (void)dbpi;
    if (!ravyn_is_cls(src, "RavynV3DMTLTexture") || !ravyn_is_cls(dst, "RavynV3DMTLBuffer")) return;
    if (!src->_contents || !dst->_contents || !src->_pitch || dstOff >= dst->_length) return;
#if TARGET_ALTRA
    if (gRavynIsWS) malum_gpu_fetch(src);
#endif
    NSUInteger bpp = ravyn_bpp(src->_pixelFormat);
    NSUInteger rowBytes = sz.width * bpp;
    NSUInteger dstPitch = dbpr ? dbpr : rowBytes;
    NSUInteger sxOff = so.x * bpp;
    if (sxOff >= src->_pitch) return;
    if (sxOff + rowBytes > src->_pitch) rowBytes = src->_pitch - sxOff;
    if (rowBytes > dstPitch) rowBytes = dstPitch;
    for (NSUInteger y = 0; y < sz.height && (so.y + y) < src->_height; ++y) {
        NSUInteger sOff = (so.y + y) * src->_pitch + sxOff;
        NSUInteger dOff = dstOff + y * dstPitch;
        if (sOff + rowBytes > src->_bytesLen || dOff + rowBytes > dst->_length) break;
        memcpy((uint8_t *)dst->_contents + dOff, (const uint8_t *)src->_contents + sOff, rowBytes);
    }
}
- (void)copyFromTexture:(RavynV3DMTLTexture *)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
               toBuffer:(RavynV3DMTLBuffer *)dst destinationOffset:(NSUInteger)dstOff
 destinationBytesPerRow:(NSUInteger)dbpr destinationBytesPerImage:(NSUInteger)dbpi options:(NSUInteger)opts {
    (void)opts;
    [self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:sz
                 toBuffer:dst destinationOffset:dstOff destinationBytesPerRow:dbpr destinationBytesPerImage:dbpi];
}
- (void)fillBuffer:(RavynV3DMTLBuffer *)buf range:(NSRange)range value:(uint8_t)value {
    if (!buf || !buf->_contents) return;
    memset((uint8_t *)buf->_contents + range.location, value, range.length);
    [buf didModifyRange:range];
}
- (void)synchronizeResource:(id)res {
    if ([res respondsToSelector:@selector(didModifyRange:)]) {
        NSRange r = {0, 0}; [res didModifyRange:r];
    }
}
- (void)endEncoding { }
@end

#if TARGET_ALTRA
static void malum_gpu_compute(RavynV3DMTLComputeCommandEncoder *e, MTLSize grid, MTLSize tg);
#endif

@implementation RavynV3DMTLComputeCommandEncoder
RAVYN_RESOLVE_FALLBACK
- (void)dealloc {
    if (_pso) [_pso release];
    for (int i = 0; i < 16; ++i) {
        if (_boundBufs[i]) [_boundBufs[i] release];
        if (_boundTexs[i]) [_boundTexs[i] release];
#if TARGET_ALTRA
        free(_bytes[i]);
#endif
    }
    [super dealloc];
}
- (void)setComputePipelineState:(RavynV3DMTLComputePipelineState *)pso {
    ravyn_assign_retained((id *)&_pso, pso, "RavynV3DMTLComputePipelineState");
}
- (void)setBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)offset atIndex:(NSUInteger)idx {
    (void)offset;
    if (idx < 16) ravyn_assign_retained((id *)&_boundBufs[idx], buf, "RavynV3DMTLBuffer");
#if TARGET_ALTRA
    if (idx < 16) {
        _boundOffs[idx] = offset;
        _bytesLen[idx] = 0;
    }
#endif
}
#if TARGET_ALTRA
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)idx {
    if (idx < 16) _boundOffs[idx] = offset;
}
#else
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)idx { (void)offset; (void)idx; }
#endif
- (void)setBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setBuffer:(b ? b[i] : nil) offset:(o ? o[i] : 0) atIndex:r.location + i];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
#if TARGET_ALTRA
    void *copy = idx < 16 && bytes && len && len <= 65536 ? malloc(len) : NULL;
    if (copy) {
        memcpy(copy, bytes, len);
        free(_bytes[idx]);
        _bytes[idx] = copy;
        _bytesLen[idx] = (uint32_t)len;
    }
#endif
}
- (void)setTexture:(RavynV3DMTLTexture *)tex atIndex:(NSUInteger)idx {
    if (idx < 16) ravyn_assign_retained((id *)&_boundTexs[idx], tex, "RavynV3DMTLTexture");
}
- (void)setTextures:(const id *)t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setTexture:(t ? t[i] : nil) atIndex:r.location + i];
}
#if TARGET_ALTRA
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx {
    if (idx < 16) _smp[idx] = s ? ((RavynV3DMTLSamplerState *)s)->_packed : 0;
}
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i) [self setSamplerState:(s ? s[i] : nil) atIndex:r.location + i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx < 8) _tgmem[idx] = (uint32_t)len;
}
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h {
    _imageblock = (uint32_t)(w & 0xffff) | (uint32_t)(h & 0xffff) << 16;
}
#else
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx { (void)s; (void)idx; }
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r { (void)s; (void)r; }
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)idx { (void)len; (void)idx; }
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h { (void)w; (void)h; }
#endif
- (void)useResource:(id)r usage:(NSUInteger)u { (void)r; (void)u; }
- (void)useResources:(const id *)r count:(NSUInteger)c usage:(NSUInteger)u { (void)r; (void)c; (void)u; }
- (void)useHeap:(id)h { (void)h; }
- (void)memoryBarrierWithScope:(NSUInteger)s { (void)s; }
- (void)memoryBarrierWithResources:(const id *)r count:(NSUInteger)c { (void)r; (void)c; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (void)setLabel:(NSString *)s { (void)s; }
- (NSString *)label { return nil; }
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg {
    if (!_cb || !_pso) return;
    malum_gpu_compute(self, grid, tg);
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg {
    MTLSize grid = {
        (threads.width  + (tg.width  ? tg.width  : 1) - 1) / (tg.width  ? tg.width  : 1),
        (threads.height + (tg.height ? tg.height : 1) - 1) / (tg.height ? tg.height : 1),
        (threads.depth  + (tg.depth  ? tg.depth  : 1) - 1) / (tg.depth  ? tg.depth  : 1)
    };
#if TARGET_ALTRA
    _threads[0] = (uint32_t)threads.width;
    _threads[1] = (uint32_t)threads.height;
    _threads[2] = (uint32_t)threads.depth;
#endif
    [self dispatchThreadgroups:grid threadsPerThreadgroup:tg];
#if TARGET_ALTRA
    _threads[0] = _threads[1] = _threads[2] = 0;
#endif
}
- (void)endEncoding { }
@end

@implementation RavynV3DMTLRenderCommandEncoder
RAVYN_RESOLVE_FALLBACK
- (void)dealloc {
    if (_colorTex) [_colorTex release];
    if (_pso) [_pso release];
    if (_dss) [_dss release];
    for (int i = 0; i < 16; ++i) {
        if (_vbufs[i]) [_vbufs[i] release];
        if (_fbufs[i]) [_fbufs[i] release];
        if (_vertTex[i]) [_vertTex[i] release];
    }
    for (int i = 0; i < 32; ++i) {
        if (_fragTex[i]) [_fragTex[i] release];
        if (_usedTex[i]) [_usedTex[i] release];
    }
    [super dealloc];
}
- (void)setRenderPipelineState:(id)pso { ravyn_assign_retained((id *)&_pso, pso, "RavynV3DMTLRenderPipelineState"); }
- (void)setDepthStencilState:(id)dss { ravyn_assign_retained((id *)&_dss, dss, "RavynV3DMTLDepthStencilState"); }
- (void)setViewport:(MTLViewport)vp { _vp = vp; _hasVp = YES; }
- (void)setScissorRect:(MTLScissorRect)rc { _scissor = rc; _hasScissor = YES; }
- (void)setCullMode:(NSUInteger)mode { (void)mode; }
- (void)setFrontFacingWinding:(NSUInteger)winding { (void)winding; }
- (void)setVertexBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < 16) {
        ravyn_assign_retained((id *)&_vbufs[idx], buf, "RavynV3DMTLBuffer");
        _voffs[idx] = off;
        if (idx < 8) _hasVbytes[idx] = NO;
    }
}
- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < 16) _voffs[idx] = off;
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx < 8 && bytes && len) {
        NSUInteger c = len > 512 ? 512 : len;
        memcpy(_vbytes[idx], bytes, c);
        _vlen[idx] = c;
        _hasVbytes[idx] = YES;
        ravyn_assign_retained((id *)&_vbufs[idx], nil, NULL);
    }
}
- (void)setFragmentBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < 16) {
        ravyn_assign_retained((id *)&_fbufs[idx], buf, "RavynV3DMTLBuffer");
        _foffs[idx] = off;
        if (idx < 8) _hasFbytes[idx] = NO;
    }
}
- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < 16) _foffs[idx] = off;
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx < 8 && bytes && len) {
        NSUInteger c = len > 512 ? 512 : len;
        memcpy(_fbytes[idx], bytes, c);
        _flen[idx] = c;
        _hasFbytes[idx] = YES;
        ravyn_assign_retained((id *)&_fbufs[idx], nil, NULL);
    }
}
- (void)setFragmentTexture:(id)tex atIndex:(NSUInteger)idx {
    if (idx < 32) ravyn_assign_retained((id *)&_fragTex[idx], tex, "RavynV3DMTLTexture");
}
#if TARGET_ALTRA
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)idx {
    if (idx < 16) _fragSmp[idx] = s ? ((RavynV3DMTLSamplerState *)s)->_packed : 0;
}
/* QuartzCore sets most textures with this private call. */
- (void)setFragmentTexture:(id)tex atTextureIndex:(NSUInteger)ti samplerState:(id)s atSamplerIndex:(NSUInteger)si {
    [self setFragmentTexture:tex atIndex:ti];
    [self setFragmentSamplerState:s atIndex:si];
}
#else
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)idx { (void)s; (void)idx; }
#endif

static RavynV3DMTLTexture *ravyn_scan_buf_for_tex_retain(const uint8_t *p, NSUInteger len, RavynV3DMTLTexture *exclude, NSUInteger *outNz) {
    if (!p || len < 8) return NULL;
    if (len > 4096) len = 4096;
    RavynV3DMTLTexture *fallback = NULL;
    for (NSUInteger off = 0; off + 8 <= len; off += 8) {
        uint64_t val = 0;
        memcpy(&val, p + off, 8);
        RavynV3DMTLTexture *t = ravyn_tex_lookup_retain(val);
        if (!t) continue;
        if (t != exclude && t->_width >= 2 && t->_height >= 2) {
            NSUInteger nz = ravyn_sample_nz(t);
            if (nz > 0) {
                if (fallback) [fallback release];
                if (outNz) *outNz = nz;
                return t;
            }
            if (!fallback) { fallback = t; continue; }
        }
        [t release];
    }
    if (outNz) *outNz = 0;
    return fallback;
}

static BOOL ravyn_try_extract_color(const uint8_t *p, NSUInteger len, uint32_t *outBgra) {
    if (!p || len < 16) return NO;
    const float *f = (const float *)p;
    NSUInteger maxOff = (len > 64 ? 64 : len) / 4;
    for (NSUInteger i = 0; i + 4 <= maxOff; i += 4) {
        float r = f[i], g = f[i+1], b = f[i+2], a = f[i+3];
        if (r >= 0.0f && r <= 1.01f && g >= 0.0f && g <= 1.01f &&
            b >= 0.0f && b <= 1.01f && a >= 0.05f && a <= 1.01f &&
            (r + g + b) > 0.02f) {
            /* Reject 2D affine/identity matrix rows such as (1,0,0,1), (0,1,0,1), (0,0,1,1) */
            if ((r > 0.98f && g < 0.02f && b < 0.02f) ||
                (g > 0.98f && r < 0.02f && b < 0.02f) ||
                (b > 0.98f && r < 0.02f && g < 0.02f)) continue;
            uint32_t R = (uint32_t)(clamp01(r) * 255.0f);
            uint32_t G = (uint32_t)(clamp01(g) * 255.0f);
            uint32_t B = (uint32_t)(clamp01(b) * 255.0f);
            uint32_t A = (uint32_t)(clamp01(a) * 255.0f);
            *outBgra = (A << 24) | (R << 16) | (G << 8) | B;
            return YES;
        }
    }
    return NO;
}

/* Try to decode a 2D axis-aligned quad bounding box from vertex stream (pixel coords or NDC).
 * Requires all 4 corners to form a real axis-aligned rectangle (2 corners at minX/maxX and minY/maxY)
 * so transform/uniform buffers are never mistaken for vertex streams. */
static BOOL ravyn_try_extract_quad_rect(const uint8_t *p, NSUInteger len, NSUInteger dstW, NSUInteger dstH,
                                        NSUInteger *ox, NSUInteger *oy, NSUInteger *ow, NSUInteger *oh) {
    if (!p || len < 32 || !dstW || !dstH) return NO;
    const float *f = (const float *)p;
    static const int strides[4] = { 4, 2, 6, 8 };
    for (int s = 0; s < 4; ++s) {
        int st = strides[s];
        if ((NSUInteger)(st * 4 * 4) > len) continue;
        float xs[4], ys[4];
        float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
        BOOL ok = YES;
        for (int v = 0; v < 4; ++v) {
            float x = f[v * st + 0], y = f[v * st + 1];
            if (!(x == x) || !(y == y) || fabsf(x) > 16384.0f || fabsf(y) > 16384.0f) { ok = NO; break; }
            xs[v] = x; ys[v] = y;
            if (x < minX) minX = x; if (x > maxX) maxX = x;
            if (y < minY) minY = y; if (y > maxY) maxY = y;
        }
        if (!ok) continue;
        float epsX = (maxX - minX) * 0.02f + 0.001f;
        float epsY = (maxY - minY) * 0.02f + 0.001f;
        int nMinX = 0, nMaxX = 0, nMinY = 0, nMaxY = 0;
        for (int v = 0; v < 4; ++v) {
            if (fabsf(xs[v] - minX) <= epsX) ++nMinX;
            else if (fabsf(xs[v] - maxX) <= epsX) ++nMaxX;
            if (fabsf(ys[v] - minY) <= epsY) ++nMinY;
            else if (fabsf(ys[v] - maxY) <= epsY) ++nMaxY;
        }
        if (nMinX != 2 || nMaxX != 2 || nMinY != 2 || nMaxY != 2) continue;
        /* Case A: Pixel coordinates [0..dstW, 0..dstH] */
        if (minX >= -2.0f && maxX <= (float)dstW + 2.0f && minY >= -2.0f && maxY <= (float)dstH + 2.0f &&
            (maxX - minX) >= 4.0f && (maxY - minY) >= 4.0f) {
            int x0 = (int)(minX < 0 ? 0 : minX), y0 = (int)(minY < 0 ? 0 : minY);
            int x1 = (int)(maxX > (float)dstW ? (float)dstW : maxX);
            int y1 = (int)(maxY > (float)dstH ? (float)dstH : maxY);
            if (x1 > x0 && y1 > y0) {
                *ox = (NSUInteger)x0; *oy = (NSUInteger)y0;
                *ow = (NSUInteger)(x1 - x0); *oh = (NSUInteger)(y1 - y0);
                return YES;
            }
        }
        /* Case B: NDC coordinates [-1..1, -1..1] */
        if (minX >= -1.05f && maxX <= 1.05f && minY >= -1.05f && maxY <= 1.05f &&
            (maxX - minX) >= 0.01f && (maxY - minY) >= 0.01f && (minX < -0.01f || minY < -0.01f)) {
            int x0 = (int)((minX * 0.5f + 0.5f) * (float)dstW);
            int x1 = (int)((maxX * 0.5f + 0.5f) * (float)dstW);
            int y0 = (int)((0.5f - maxY * 0.5f) * (float)dstH);
            int y1 = (int)((0.5f - minY * 0.5f) * (float)dstH);
            if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
            if (x1 > (int)dstW) x1 = (int)dstW; if (y1 > (int)dstH) y1 = (int)dstH;
            if (x1 - x0 >= 4 && y1 - y0 >= 4) {
                *ox = (NSUInteger)x0; *oy = (NSUInteger)y0;
                *ow = (NSUInteger)(x1 - x0); *oh = (NSUInteger)(y1 - y0);
                return YES;
            }
        }
    }
    return NO;
}

- (void)_ravynComposite2D:(BOOL)isIndexed count:(NSUInteger)cnt {
#if TARGET_ALTRA
    /* This guess at what a draw does left green and magenta noise on the desktop when the renderer was missing or gave up
     * (m14-580-9, m14-580-25). The last frame, or black, stays instead. */
    if (gRavynIsWS && !gGpuOff) return;
#endif
    if (!_colorTex || !_colorTex->_contents || _colorTex->_ioLockOpts == 1u) return;
    RavynV3DMTLTexture *src = NULL;
    BOOL srcRetained = NO;
    NSUInteger srcNz = 0;
    const char *via = "none";
    uint32_t ftexMask = 0;

    /* 1. Check QuartzCore primary slot _fragTex[3] first (skipping only 32x32 BGRA8 blue-noise LUTs),
     * then scan all bound fragment textures [0..31] preferring IOSurface/largest-area real textures. */
    RavynV3DMTLTexture *fallback = NULL;
    uint64_t bestScore = 0;
    for (int i = 0; i < 32; ++i) {
        RavynV3DMTLTexture *t = _fragTex[i];
        if (!t) continue;
        ftexMask |= (1u << i);
    }
    RavynV3DMTLTexture *t3 = _fragTex[3];
    if (t3 && t3 != _colorTex && t3->_contents && t3->_width >= 2 && t3->_height >= 2 &&
        !(t3->_width == 32 && t3->_height == 32 && t3->_pixelFormat == 80 && !t3->_iosurface)) {
        NSUInteger nz3 = ravyn_sample_nz(t3);
        if (nz3 > 0) {
            src = t3; srcNz = nz3; via = "ftex3";
        } else {
            fallback = t3;
        }
    }
    if (!src) {
        for (int i = 0; i < 32; ++i) {
            RavynV3DMTLTexture *t = _fragTex[i];
            if (!t || t == _colorTex || !t->_contents || t->_width < 2 || t->_height < 2) continue;
            if (t->_width == 32 && t->_height == 32 && t->_pixelFormat == 80 && !t->_iosurface) continue;
            NSUInteger nz = ravyn_sample_nz(t);
            if (nz > 0) {
                uint64_t area = (uint64_t)t->_width * (uint64_t)t->_height;
                uint64_t score = area + (t->_iosurface ? (1ULL << 40) : 0ULL);
                if (score > bestScore) {
                    bestScore = score;
                    src = t;
                    srcNz = nz;
                    via = "ftex";
                }
            } else if (!fallback) {
                fallback = t;
            }
        }
    }

    /* 2. Check Metal 3 argument buffers / fragment bytes for gpuResourceID handles */
    if (!src) {
        for (int i = 0; i < 8; ++i) {
            if (_hasFbytes[i] && _flen[i] >= 8) {
                NSUInteger nz = 0;
                RavynV3DMTLTexture *t = ravyn_scan_buf_for_tex_retain(_fbytes[i], _flen[i], _colorTex, &nz);
                if (t && nz > 0) { src = t; srcRetained = YES; srcNz = nz; via = "fbytes"; break; }
                if (t) [t release];
            }
        }
    }
    if (!src) {
        for (int i = 0; i < 16; ++i) {
            if (_fbufs[i] && _fbufs[i]->_contents && _foffs[i] < _fbufs[i]->_length) {
                NSUInteger nz = 0;
                RavynV3DMTLTexture *t = ravyn_scan_buf_for_tex_retain(
                    (const uint8_t *)_fbufs[i]->_contents + _foffs[i],
                    _fbufs[i]->_length - _foffs[i], _colorTex, &nz);
                if (t && nz > 0) { src = t; srcRetained = YES; srcNz = nz; via = "fbuf"; break; }
                if (t) [t release];
            }
        }
    }

    /* 3. Check useResource: / useResources: textures */
    if (!src) {
        for (int i = 0; i < _usedTexCount; ++i) {
            RavynV3DMTLTexture *t = _usedTex[i];
            if (!t || t == _colorTex || !t->_contents || t->_width < 2 || t->_height < 2) continue;
            NSUInteger nz = ravyn_sample_nz(t);
            if (nz > 0) { src = t; srcNz = nz; via = "used"; break; }
            if (!fallback) fallback = t;
        }
    }

    /* 4. Check vertex textures [0..15] */
    if (!src) {
        for (int i = 0; i < 16; ++i) {
            RavynV3DMTLTexture *t = _vertTex[i];
            if (!t || t == _colorTex || !t->_contents || t->_width < 2 || t->_height < 2) continue;
            NSUInteger nz = ravyn_sample_nz(t);
            if (nz > 0) { src = t; srcNz = nz; via = "vtex"; break; }
            if (!fallback) fallback = t;
        }
    }
    if (!src && fallback) { src = fallback; via = "blk"; }

    /* Collect vertex/fragment slot bitmasks & first non-empty slot floats */
    uint32_t vbm = 0, fbm = 0;
    const uint8_t *vFirst = NULL; NSUInteger vFirstLen = 0;
    const uint8_t *fFirst = NULL; NSUInteger fFirstLen = 0;
    for (int i = 0; i < 16; ++i) {
        if (i < 8 && _hasVbytes[i]) {
            vbm |= (1u << (16 + i));
            if (!vFirst) { vFirst = _vbytes[i]; vFirstLen = _vlen[i]; }
        } else if (_vbufs[i] && _vbufs[i]->_contents && _voffs[i] < _vbufs[i]->_length) {
            vbm |= (1u << i);
            if (!vFirst) { vFirst = (const uint8_t *)_vbufs[i]->_contents + _voffs[i]; vFirstLen = _vbufs[i]->_length - _voffs[i]; }
        }
        if (i < 8 && _hasFbytes[i]) {
            fbm |= (1u << (16 + i));
            if (!fFirst) { fFirst = _fbytes[i]; fFirstLen = _flen[i]; }
        } else if (_fbufs[i] && _fbufs[i]->_contents && _foffs[i] < _fbufs[i]->_length) {
            fbm |= (1u << i);
            if (!fFirst) { fFirst = (const uint8_t *)_fbufs[i]->_contents + _foffs[i]; fFirstLen = _fbufs[i]->_length - _foffs[i]; }
        }
    }

    /* Compute clip rect from _scissor (NEVER use _scissor as the layer destination rect!) */
    NSUInteger clipX0 = 0, clipY0 = 0, clipX1 = _colorTex->_width, clipY1 = _colorTex->_height;
    if (_hasScissor && _scissor.width > 0 && _scissor.height > 0) {
        if (_scissor.x > clipX0) clipX0 = _scissor.x;
        if (_scissor.y > clipY0) clipY0 = _scissor.y;
        if (_scissor.x + _scissor.width  < clipX1) clipX1 = _scissor.x + _scissor.width;
        if (_scissor.y + _scissor.height < clipY1) clipY1 = _scissor.y + _scissor.height;
    }

    NSUInteger dx = 0, dy = 0, dw = _colorTex->_width, dh = _colorTex->_height;
    if (_hasVp && _vp.width > 0.5 && _vp.height > 0.5) {
        dx = (NSUInteger)_vp.originX; dy = (NSUInteger)_vp.originY;
        dw = (NSUInteger)_vp.width;   dh = (NSUInteger)_vp.height;
    }

    /* Try refining destination rect from actual 2D vertex quad coordinates!
     * Prefer full-surface 1:1 blit when src matches dst dimensions exactly, and scan
     * slots 0, 2..15 before slot 1 (QuartzCore stores transform/uniforms in slot 1). */
    NSUInteger qx = 0, qy = 0, qw = 0, qh = 0;
    BOOL gotQuad = NO;
    if (!(src && src->_width == _colorTex->_width && src->_height == _colorTex->_height)) {
        static const int vOrder[16] = { 0, 2, 3, 4, 5, 6, 7, 1, 8, 9, 10, 11, 12, 13, 14, 15 };
        for (int k = 0; k < 16 && !gotQuad; ++k) {
            int i = vOrder[k];
            if (i < 8 && _hasVbytes[i]) {
                gotQuad = ravyn_try_extract_quad_rect(_vbytes[i], _vlen[i], _colorTex->_width, _colorTex->_height, &qx, &qy, &qw, &qh);
            } else if (_vbufs[i] && _vbufs[i]->_contents && _voffs[i] < _vbufs[i]->_length) {
                gotQuad = ravyn_try_extract_quad_rect((const uint8_t *)_vbufs[i]->_contents + _voffs[i],
                                                      _vbufs[i]->_length - _voffs[i], _colorTex->_width, _colorTex->_height, &qx, &qy, &qw, &qh);
            }
        }
    }
    if (gotQuad && src && src->_width <= 64 && src->_height <= 64 &&
        (qw > src->_width * 3 || qh > src->_height * 3)) {
        gotQuad = NO;
    }
    /* Extract QuartzCore per-layer origin from vertex buffer slot 1:
     * QuartzCore binds (originX, originY, z, 1.0) in CoreGraphics bottom-up coordinates
     * at _vbufs[1] (e.g. MenuBar=(0,1050,0,1), AppleLogo=(918,489,-1,1), Progress=(843,90,0,1)).
     * For offscreen targets (e.g. 448x256 NotificationCenter backing store), the initial
     * !src Xhfc pass carries the screen-space origin (_offX,_offY), and subsequent sublayers
     * carry full-screen coordinates that must be converted to local target coordinates. */
    const char *fn = (_pso && _pso->_fragName) ? [_pso->_fragName UTF8String] : "-";
    BOOL isOffscreen = (_colorTex->_width < 1024 || _colorTex->_height < 700);
    const uint8_t *v1Ptr = NULL; NSUInteger v1Len = 0;
    if (_hasVbytes[1]) { v1Ptr = _vbytes[1]; v1Len = _vlen[1]; }
    else if (_vbufs[1] && _vbufs[1]->_contents && _voffs[1] < _vbufs[1]->_length) {
        v1Ptr = (const uint8_t *)_vbufs[1]->_contents + _voffs[1];
        v1Len = _vbufs[1]->_length - _voffs[1];
    }

    BOOL gotOrigin = NO;
    NSUInteger origX = 0, origY = 0;
    if (v1Ptr && v1Len >= 16) {
        const float *f1 = (const float *)v1Ptr;
        float ox = f1[0], oy = f1[1], oz = f1[2], ow = f1[3];
        if ((ox == ox) && (oy == oy) && (oz == oz) && (ow == ow) &&
            fabsf(ow - 1.0f) < 0.05f && fabsf(oz) <= 4.0f &&
            ox >= -64.0f && ox <= 2048.0f && oy >= -64.0f && oy <= 1200.0f) {
            if (isOffscreen && !src && fn && (strcmp(fn, "Xhfc") == 0 || strcmp(fn, "Xhfcx") == 0)) {
                _colorTex->_offX = ox;
                _colorTex->_offY = oy;
                _colorTex->_hasOffOrigin = YES;
                ravyn_fill_rect_bgra(_colorTex, 0, 0, _colorTex->_width, _colorTex->_height, 0x00000000u, NO);
            }
            float lx = (isOffscreen && _colorTex->_hasOffOrigin) ? (ox - _colorTex->_offX) : ox;
            float ly = (isOffscreen && _colorTex->_hasOffOrigin) ? (oy - _colorTex->_offY) : oy;
            if (lx >= -4.0f && lx <= (float)_colorTex->_width + 4.0f &&
                ly >= -4.0f && ly <= (float)_colorTex->_height + 4.0f) {
                origX = lx < 0.0f ? 0UL : (NSUInteger)lx;
                origY = ly < 0.0f ? 0UL : (NSUInteger)ly;
                gotOrigin = YES;
            }
        }
    }


    if (gotQuad) {
        dx = qx; dy = qy; dw = qw; dh = qh;
    } else if (src && src->_width && src->_height &&
               (src->_width < _colorTex->_width || src->_height < _colorTex->_height)) {
        dw = src->_width < _colorTex->_width ? src->_width : _colorTex->_width;
        dh = src->_height < _colorTex->_height ? src->_height : _colorTex->_height;
        if (src->_width == _colorTex->_width && src->_height >= 20 && src->_height <= 48 &&
            (!gotOrigin || origY == 0)) {
            /* Full-width top Menu Bar surface (e.g. 1920x30) sits at y=0 */
            dx = 0; dy = 0;
        } else if (!isOffscreen && gotOrigin && origY <= 14 && dh <= 32 && dw <= 200 &&
                   (src->_pixelFormat == 1u || (src->_width <= 48 && src->_height <= 32))) {
            /* Individual Menu Bar glyphs/icons (A8 text + status icons) use top-down origY (0..14) */
            dx = origX; dy = origY;
        } else if (gotOrigin && src->_width == 128 && src->_height == 128 &&
                   origY >= 10 && origY <= 30 && _colorTex->_width >= 1024) {
            /* 2x Retina 128x128 Dock app icons render into 64x64 slots spaced 68px apart */
            dw = 64; dh = 64;
            dx = origX;
            dy = (_colorTex->_height >= origY + dh) ? (_colorTex->_height - origY - dh) : 0UL;
        } else if (isOffscreen && gotOrigin && src->_width == 64 && src->_height == 64 &&
                   fn && (ravyn_has_prefix(fn, "TimgXhfc_IsrcFbx") || strcmp(fn, "Xghfc") == 0)) {
            /* 2x Retina 64x64 notification card icons render at 38x38 next to the text */
            dw = 38; dh = 38;
            dx = origX;
            dy = (_colorTex->_height >= origY + dh) ? (_colorTex->_height - origY - dh) : 0UL;
        } else if (gotOrigin) {
            dx = origX;
            /* Convert CoreGraphics bottom-up originY to top-down framebuffer Y */
            dy = (_colorTex->_height >= origY + dh) ? (_colorTex->_height - origY - dh) : 0UL;
        } else if (src->_width == _colorTex->_width && src->_height < _colorTex->_height) {
            dx = 0; dy = 0;
        } else if (!_hasScissor && !_hasVp) {
            dx = (_colorTex->_width - dw) >> 1;
            dy = (_colorTex->_height - dh) >> 1;
        }
    }

    int vi[4] = {0, 0, 0, 0}, fi[4] = {0, 0, 0, 0};
    if (vFirst && vFirstLen >= 16) {
        const float *fp = (const float *)vFirst;
        for (int k = 0; k < 4; ++k) vi[k] = (int)(fp[k] * 100.0f);
    }
    if (fFirst && fFirstLen >= 16) {
        const float *fp = (const float *)fFirst;
        for (int k = 0; k < 4; ++k) fi[k] = (int)(fp[k] * 100.0f);
    }

    RAVYN_DW_TRACE("draw fn=%.18s dst=%lux%lu(p%lu,io=%p) src=%lux%lu(p%lu,nz=%lu,%s) r=(%lu,%lu,%lu,%lu)",
                   fn ? fn : "-", (unsigned long)_colorTex->_width, (unsigned long)_colorTex->_height,
                   (unsigned long)_colorTex->_pixelFormat, _colorTex->_iosurface,
                   src ? (unsigned long)src->_width : 0UL, src ? (unsigned long)src->_height : 0UL,
                   src ? (unsigned long)src->_pixelFormat : 0UL, (unsigned long)srcNz, via,
                   (unsigned long)dx, (unsigned long)dy, (unsigned long)dw, (unsigned long)dh);
    if (gRavynIsWS) {
        RAVYN_TRACE("%s c=%lu fn=%.18s dst=%lux%lu src=%lux%lu(p%lu,nz=%lu,%s) m=0x%x vb=0x%x fb=0x%x r=(%lu,%lu,%lu,%lu) q=%u o=%u v=(%d,%d,%d,%d) f=(%d,%d,%d,%d)",
                    isIndexed ? "drawIdx" : "drawPri", (unsigned long)cnt, fn ? fn : "-",
                    (unsigned long)_colorTex->_width, (unsigned long)_colorTex->_height,
                    src ? (unsigned long)src->_width : 0UL, src ? (unsigned long)src->_height : 0UL,
                    src ? (unsigned long)src->_pixelFormat : 0UL, (unsigned long)srcNz, via,
                    ftexMask, vbm, fbm,
                    (unsigned long)dx, (unsigned long)dy, (unsigned long)dw, (unsigned long)dh,
                    gotQuad ? 1u : 0u, gotOrigin ? 1u : 0u,
                    vi[0], vi[1], vi[2], vi[3], fi[0], fi[1], fi[2], fi[3]);
        if ((_colorTex->_width == 128 && _colorTex->_height == 128 && _colorTex->_pixelFormat == 115u) ||
            (_colorTex->_width == 448 && _colorTex->_height == 256)) {
            RAVYN_P115_LOG("draw dst=%p(%lux%lu) fn=%.16s src=%p(%lux%lu,p%lu,nz=%lu,%s,sk=%d,io=%u) r=(%lu,%lu,%lu,%lu) sc=(%lu,%lu,%lu,%lu) q=%u o=%u v1=(%d,%d,%d,%d)",
                           _colorTex, (unsigned long)_colorTex->_width, (unsigned long)_colorTex->_height,
                           fn ? fn : "-", src,
                           src ? (unsigned long)src->_width : 0UL, src ? (unsigned long)src->_height : 0UL,
                           src ? (unsigned long)src->_pixelFormat : 0UL, (unsigned long)srcNz, via,
                           src ? src->_srcKind : 0, (src && src->_iosurface) ? 1u : 0u,
                           (unsigned long)dx, (unsigned long)dy, (unsigned long)dw, (unsigned long)dh,
                           (unsigned long)clipX0, (unsigned long)clipY0, (unsigned long)(clipX1 - clipX0), (unsigned long)(clipY1 - clipY0),
                           gotQuad ? 1u : 0u, gotOrigin ? 1u : 0u, vi[0], vi[1], vi[2], vi[3]);
        }
    }

    /* Skip QuartzCore 32x32 BGRA8 blue-noise/dither LUTs, glass_background UV normal maps,
     * unexecuted TmuaBpld backdrop-blur / TdkfBvcm SDF shadow passes, unpositioned offscreen
     * sublayer passes, and unpositioned p550 desktop widget skeletons at (0..10, 0..10). */
    BOOL skipTinyLut = (src && !src->_iosurface && src->_width == 32 && src->_height == 32 &&
                        src->_pixelFormat == 80u && (_colorTex->_width >= 128 || _colorTex->_height >= 128));
    BOOL isGlassBg = (fn && (ravyn_has_prefix(fn, "glass_backgrou") ||
                             ravyn_has_prefix(fn, "TmuaBpld") ||
                             ravyn_has_prefix(fn, "TdkfBvcm")));
    BOOL skipUnposOff = (isOffscreen && !gotOrigin && !gotQuad && src &&
                         (src->_width < _colorTex->_width || src->_height < _colorTex->_height));
    BOOL skipUnposWidget = (!isOffscreen && src &&
                            ((src->_width == 164 || src->_width == 180 || src->_width == 344 || src->_width == 360) &&
                             (src->_height == 164 || src->_height == 180 || src->_height == 344 || src->_height == 360)) &&
                            (!gotOrigin || (origX <= 12 && origY <= 12)));
    /* Render real frosted Liquid Glass backdrop for Dock container (TcimXhfc_Isrc 1920x128/1536x128 nz=0 at origX>=100, origY=0) */
    BOOL isDockGlass = (!isOffscreen && fn && strcmp(fn, "TcimXhfc_Isrc") == 0 && src &&
                        src->_height == 128 && src->_width >= 1024 && srcNz == 0 &&
                        gotOrigin && origX >= 100 && origY == 0 && _colorTex->_pixelFormat == 80u);
    if (isDockGlass) {
        RavynGlassRect gr;
        gr.x = (float)origX - 4.0f;
        gr.y = (float)_colorTex->_height - 90.0f;
        gr.w = (float)_colorTex->_width - 2.0f * gr.x;
        gr.h = 84.0f;
        gr.radius = 24.0f;
        gr.blurRadius = 10.0f;
        gr.tintR = 0.85f; gr.tintG = 0.88f; gr.tintB = 0.94f; gr.tintA = 0.16f;
        gr.specStrength = 0.45f;
        render_liquid_glass_panel((uint32_t *)_colorTex->_contents, (int)_colorTex->_width, (int)_colorTex->_height,
                                  (int)(_colorTex->_pitch >> 2), &gr);
    } else if (isGlassBg || skipUnposOff || skipUnposWidget) {
        /* Skip raw UV refraction normal map LUT, unexecuted blur/SDF passes & unpositioned offscreen/widget draws */
    } else if (src && src->_contents && srcNz > 0 && !skipTinyLut) {
        if (!isOffscreen && fn && ravyn_has_prefix(fn, "TmuaXhfc_Isrc") &&
            src->_width == 448 && (src->_height == 192 || src->_height == 256) &&
            _colorTex->_pixelFormat == 80u) {
            /* Subtle Liquid Glass card backdrop blurring real wallpaper behind NotificationCenter banner */
            RavynGlassRect nr;
            nr.x = (float)dx + 59.0f;
            nr.y = (float)dy + 42.0f;
            nr.w = 288.0f;
            nr.h = 72.0f;
            nr.radius = 16.0f;
            nr.blurRadius = 10.0f;
            nr.tintR = 0.12f; nr.tintG = 0.15f; nr.tintB = 0.22f; nr.tintA = 0.38f;
            nr.specStrength = 0.35f;
            render_liquid_glass_panel((uint32_t *)_colorTex->_contents, (int)_colorTex->_width, (int)_colorTex->_height,
                                      (int)(_colorTex->_pitch >> 2), &nr);
        }
        ravyn_blit_tex_clipped((uint8_t *)_colorTex->_contents, _colorTex->_pitch, _colorTex->_bytesLen,
                               _colorTex->_width, _colorTex->_height, _colorTex->_pixelFormat,
                               dx, dy, dw, dh, clipX0, clipY0, clipX1, clipY1,
                               (const uint8_t *)src->_contents, src->_pitch, src->_bytesLen,
                               (const uint8_t *)src->_alphaContents, src->_alphaPitch, src->_alphaLen,
                               src->_width, src->_height, src->_pixelFormat, YES);
    } else if (!src && fn && (strcmp(fn, "Xhfc") == 0 || strcmp(fn, "Xhfcx") == 0) &&
               _colorTex->_width >= 1024 && _colorTex->_height >= 700 &&
               dw == _colorTex->_width && dh == _colorTex->_height &&
               (!gotOrigin || (origX == 0 && origY == 0))) {
        /* Respect scissor clipping and extract real fill color (no fake hardcoded gradient!) */
        uint32_t fillBgra = 0xFF000000u;
        if (fFirst && fFirstLen >= 16) (void)ravyn_try_extract_color(fFirst, fFirstLen, &fillBgra);
        NSUInteger fx0 = dx > clipX0 ? dx : clipX0;
        NSUInteger fy0 = dy > clipY0 ? dy : clipY0;
        NSUInteger fx1 = (dx + dw) < clipX1 ? (dx + dw) : clipX1;
        NSUInteger fy1 = (dy + dh) < clipY1 ? (dy + dh) : clipY1;
        if (fx0 < fx1 && fy0 < fy1) {
            ravyn_fill_rect_bgra(_colorTex, fx0, fy0, fx1 - fx0, fy1 - fy0, fillBgra, NO);
        }
    }
    if (srcRetained && src) [src release];
}

/* ---- Project Malum: GPU daemon client -------------------------------------------------------------------------------
 * Render passes, draws and sampled textures go to malum_gpud over two FIFOs. The daemon returns damaged pixels at present.
 * Disconnected passes use the CPU compositor. /private/tmp/malum_nogpu disables the daemon for this process. */
extern long read(int, void *, size_t);
extern void *mmap(void *, size_t, int, int, int, long);
extern int munmap(void *, size_t);
extern int *__error(void);
extern int kill(int pid, int sig);
extern int fcntl(int, int, ...);
extern int poll(void *, unsigned, int);
extern uint64_t clock_gettime_nsec_np(int);
#if TARGET_ALTRA
extern void dispatch_apply(size_t iterations, void *queue, void (^block)(size_t));
#endif
struct mg_pollfd {
    int fd;
    short events, revents;
};
struct mg_lock {
    uint32_t opaque;
};
extern void os_unfair_lock_lock(struct mg_lock *);
extern void os_unfair_lock_unlock(struct mg_lock *);

/* The freestanding build has no Darwin SDK headers. */
enum {
    MG_NONBLOCK = 4,
    MG_SETNOSIGPIPE = 73,
    MG_CLOCK_MONOTONIC = 6,
    MG_POLLIN = 1,
    MG_POLLOUT = 4,
    MG_POLLHUP = 16,
    MG_FIONREAD = 0x4004667f,
    MG_EINTR = 4,
    MG_EPIPE = 32,
    MG_EAGAIN = 35,
    MG_ETIMEDOUT = 60,
    MG_EPROTO = 100
};

static uint64_t malum_gpu_id(RavynV3DMTLTexture *t) {
#if TARGET_ALTRA
    if (t->_level) return (uint64_t)(uintptr_t)t->_viewParent | t->_level;
    if (t->_gpuId) return t->_gpuId;
#endif
    return (uint64_t)(uintptr_t)t;
}
static int gGpuFd = -1, gGpuWr = -1; /* replies (MG_REP) and requests (MG_REQ) */
static struct mg_lock gGpuLock;
static int gGpuOff;
static uint32_t gGpuEpoch, gGpuSeq, gGpuTry, gGpuCaps;
#if TARGET_ALTRA
extern int os_sync_wait_on_address_with_timeout(void *a, uint64_t value, size_t size, uint32_t flags, uint32_t clock,
                                                uint64_t timeout_ns);
extern int os_sync_wake_by_address_all(void *a, size_t size, uint32_t flags);
static struct mg_ring *gRing; /* MG_RING while the daemon takes requests through it */
static uint64_t gRingHead;
static int gRingBad; /* it could not be mapped: offer only the FIFO from now on */
#endif
#if TARGET_ALTRA
static uint8_t gSame[32][MG_SAME_MAX]; /* each draw slot's last bytes sent (MG_SAME) */
static uint32_t gSameLen[32], gSameEpoch;
#endif
static uint64_t gGpuNextTry, gGpuHelloDeadline;
#if TARGET_ALTRA
/* A renderer that is alive may be compiling shaders, up to 6 s each on the CPU, and a frame given up stays wrong on screen.
 * One that has gone ends the wait: see malum_gpu_gone(). */
#define MALUM_GPU_PATIENCE 120000000000ull
#else
#define MALUM_GPU_PATIENCE 20000000000ull
#endif
static const uint8_t *gGpuFb;
#if TARGET_ALTRA
static const struct mg_sizes_ent *gGpuSizes; /* MG_SIZES, mapped once: the sizes are the shaders', so they never go stale */
/* the bytes a draw of `label` sends of constant buffer `i` (fragment or vertex): what its shader can read, else `guess` */
static size_t malum_gpu_size(uint64_t key, int frag, int i, size_t guess) {
    if (!gGpuSizes || !key) return guess;
    for (unsigned j = 0; j < MG_SIZES_N; j++) {
        const struct mg_sizes_ent *e = &gGpuSizes[(key + j) % MG_SIZES_N];
        uint64_t k = __atomic_load_n(&e->key, __ATOMIC_ACQUIRE);
        if (!k) return guess;
        if (k != key) continue;
        size_t n = frag ? e->fb[i] : e->vb[i];
        n = (n + 15) & ~(size_t)15; /* whole vec4s: drivers bound constant reads by 16 bytes */
        return n && n < guess ? n : guess;
    }
    return guess;
}
#endif
static uint8_t *gGpuBuf;
static size_t gGpuBufCap;
static unsigned gGpuStat[4];

static void malum_gpu_lock(void) {
    os_unfair_lock_lock(&gGpuLock);
}
static void malum_gpu_unlock(void) {
    os_unfair_lock_unlock(&gGpuLock);
}

static uint64_t malum_gpu_now(void) {
    return clock_gettime_nsec_np(MG_CLOCK_MONOTONIC);
}

static void malum_gpu_drop(void) {
    int saved = *__error();
    if (gGpuFd >= 0) close(gGpuFd);
    if (gGpuWr >= 0) close(gGpuWr);
    if (gGpuFb) munmap((void *)gGpuFb, MG_FB_SIZE);
#if TARGET_ALTRA
    if (gRing) munmap(gRing, MG_RING_SIZE);
    gRing = NULL;
#endif
    gGpuFd = gGpuWr = -1;
    gGpuFb = NULL;
    gGpuCaps = 0;
    *__error() = saved;
}

#if TARGET_ALTRA
/* Darwin's struct stat on arm64 */
struct mg_stat {
    int32_t dev;
    uint16_t mode, nlink;
    uint64_t ino;
    uint8_t rest[128];
};
extern int fstat(int, struct mg_stat *);
extern int stat(const char *, struct mg_stat *);
extern int select(int, void *, void *, void *, void *);
extern int ioctl(int, unsigned long, ...);
/* Whether the renderer this side talks to has gone. The next one makes new FIFOs as it starts; without a next one, wait
 * 10 s for it (since: when this wait first saw the end, 0 before), as what is drawn meanwhile would be lost. macOS's poll()
 * doesn't tell that a FIFO's last writer has gone, select() does: readable with nothing to read. */
static int malum_gpu_gone(uint64_t *since) {
    struct mg_stat ours, now;
    if (gGpuFd < 0) return 0;
    if (!fstat(gGpuFd, &ours) && !stat(MG_REP, &now) && (ours.ino != now.ino || ours.dev != now.dev)) return 1;
    uint32_t set[32] = {0};
    int64_t zero[2] = {0}; /* struct timeval */
    int bytes = 0;
    if (gGpuFd >= 1024) return 0;
    set[gGpuFd / 32] = 1u << gGpuFd % 32;
    if (select(gGpuFd + 1, set, NULL, NULL, zero) != 1 || ioctl(gGpuFd, MG_FIONREAD, &bytes) || bytes) {
        *since = 0;
        return 0;
    }
    if (!*since) *since = malum_gpu_now();
    return malum_gpu_now() - *since >= 10000000000ull;
}
#endif

static int malum_gpu_wait(int fd, short events, uint64_t deadline) {
#if TARGET_ALTRA
    uint64_t since = 0;
#endif
    for (;;) {
        uint64_t now = malum_gpu_now();
        if (now >= deadline) {
            *__error() = MG_ETIMEDOUT;
            return -1;
        }
        int ms = (int)((deadline - now + 999999) / 1000000);
#if TARGET_ALTRA
        /* poll() sleeps through the renderer's end: look now and then */
        if (ms > 250) ms = 250;
#endif
        struct mg_pollfd p = {fd, events, 0};
        int n = poll(&p, 1, ms);
        if (n < 0 && *__error() == MG_EINTR) continue;
#if TARGET_ALTRA
        if (n == 0) {
            if (!malum_gpu_gone(&since)) continue;
            *__error() = MG_EPIPE;
            return -1;
        }
#endif
        if (n > 0 && (p.revents & (events | MG_POLLHUP))) return 0;
        if (n >= 0) *__error() = n ? MG_EPIPE : MG_ETIMEDOUT;
        return -1;
    }
}

#if TARGET_ALTRA
static void malum_gpu_ring_wake(uint32_t *wait, uint32_t *seq) {
    if (!__atomic_load_n(wait, __ATOMIC_SEQ_CST)) return;
    __atomic_store_n(wait, 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(seq, 1, __ATOMIC_SEQ_CST);
    os_sync_wake_by_address_all(seq, 4, 1 /* shared */);
}

static int malum_gpu_ring_put(const uint8_t *q, size_t n) {
    struct mg_ring *r = gRing;
    uint8_t *data = (uint8_t *)r + MG_RING_HDR;
    uint64_t deadline = malum_gpu_now() + MALUM_GPU_PATIENCE, since = 0;
    while (n) {
        uint64_t t = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
        size_t room = MG_RING_DATA - (size_t)(gRingHead - t);
        if (!room) {
            uint32_t seq = __atomic_load_n(&r->wr_seq, __ATOMIC_ACQUIRE);
            __atomic_store_n(&r->wr_wait, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&r->tail, __ATOMIC_SEQ_CST) != t) continue;
            if (malum_gpu_now() >= deadline) {
                *__error() = MG_ETIMEDOUT;
                malum_gpu_drop();
                return -1;
            }
            os_sync_wait_on_address_with_timeout(&r->wr_seq, seq, 4, 1 /* shared */, 32 /* mach absolute */, 100000000);
            if (malum_gpu_gone(&since)) {
                *__error() = MG_EPIPE;
                malum_gpu_drop();
                return -1;
            }
            continue;
        }
        size_t off = (size_t)(gRingHead % MG_RING_DATA), k = n < room ? n : room;
        if (k > MG_RING_DATA - off) k = MG_RING_DATA - off;
        memcpy(data + off, q, k);
        q += k;
        n -= k;
        gRingHead += k;
        __atomic_store_n(&r->head, gRingHead, __ATOMIC_SEQ_CST);
        malum_gpu_ring_wake(&r->rd_wait, &r->rd_seq); /* before any wait for room: the reader may sleep on an empty ring */
    }
    return 0;
}
#endif

static int malum_gpu_wr(const void *p, size_t n) {
    const uint8_t *q = p;
#if TARGET_ALTRA
    if (gRing) return malum_gpu_ring_put(q, n);
#endif
    uint64_t deadline = gGpuHelloDeadline ? gGpuHelloDeadline : malum_gpu_now() + MALUM_GPU_PATIENCE;
    while (n) {
        if (malum_gpu_wait(gGpuWr, MG_POLLOUT, deadline)) {
            malum_gpu_drop();
            return -1;
        }
        long w = write(gGpuWr, q, n > (1u << 20) ? (1u << 20) : n);
        if (w < 0 && (*__error() == MG_EAGAIN || *__error() == MG_EINTR)) continue;
        if (w <= 0) {
            malum_gpu_drop();
            return -1;
        }
        q += w;
        n -= (size_t)w;
    }
    return 0;
}

static int malum_gpu_rd(void *p, size_t n) {
    uint8_t *q = p;
    uint64_t deadline = gGpuHelloDeadline ? gGpuHelloDeadline : malum_gpu_now() + MALUM_GPU_PATIENCE;
    while (n) {
        if (malum_gpu_wait(gGpuFd, MG_POLLIN, deadline)) {
            malum_gpu_drop();
            return -1;
        }
        long r = read(gGpuFd, q, n);
        if (r < 0 && (*__error() == MG_EAGAIN || *__error() == MG_EINTR)) continue;
        /* The daemon may still be opening its reply writer during HELLO. */
        if (r == 0 && gGpuHelloDeadline) {
            poll(NULL, 0, 5);
            continue;
        }
        if (r <= 0) {
            if (r == 0) *__error() = MG_EPIPE;
            malum_gpu_drop();
            return -1;
        }
        q += r;
        n -= (size_t)r;
    }
    return 0;
}

static int malum_gpu_msg(uint32_t type, const void *a, size_t alen, const void *b, size_t blen) {
    struct mg_hdr h = {MG_MAGIC, type, (uint32_t)(alen + blen), ++gGpuSeq};
    if (malum_gpu_wr(&h, sizeof h)) return -1;
    if (alen && malum_gpu_wr(a, alen)) return -1;
    if (blen && malum_gpu_wr(b, blen)) return -1;
    return 0;
}

#if TARGET_ALTRA
static struct kept gKept;
static uint32_t gKeptEpoch, gKeptFound; /* found: textures not sent, since the last "gpu present" line */
/* A picture in another process's memory, which only WindowServer draws with */
static int malum_gpu_keeps(const RavynV3DMTLTexture *t) {
    return (gGpuCaps & MG_CAP_KEEP) && t->_parentBuf && t->_parentBuf->_isNoCopy && !t->_isView && !t->_level && t->_gpuRT != gGpuEpoch;
}
static void malum_gpu_keep_less(size_t more) {
    for (uint64_t id; (id = kept_drop(&gKept, more));) malum_gpu_msg(MG_TEX_RELEASE, &id, sizeof id, NULL, 0);
}
/* 1: the texture has gone, but the renderer keeps its picture */
static int malum_gpu_keep(RavynV3DMTLTexture *t) {
    if (!t->_gpuId || t->_gpuTX != gGpuEpoch || gKeptEpoch != gGpuEpoch || !malum_gpu_keeps(t)) return 0;
    malum_gpu_keep_less(t->_gpuKept.len);
    return kept_put(&gKept, &t->_gpuKept, t->_gpuId);
}
#endif
static void malum_gpu_tex_release(RavynV3DMTLTexture *tex) {
    malum_gpu_lock();
#if TARGET_ALTRA
    if (malum_gpu_keep(tex)) {
        malum_gpu_unlock();
        return;
    }
#endif
    if ((gGpuCaps & MG_CAP_TEX_RELEASE) && (tex->_gpuRT == gGpuEpoch || tex->_gpuTX == gGpuEpoch)) {
        uint64_t id = malum_gpu_id(tex);
        malum_gpu_msg(MG_TEX_RELEASE, &id, sizeof id, NULL, 0);
    }
    malum_gpu_unlock();
}

static int malum_gpu_reply(struct mg_reply *r) {
    struct mg_hdr h;
    if (malum_gpu_rd(&h, sizeof h)) return -1;
    if (h.magic != MG_MAGIC || h.type != MG_REPLY || h.len != sizeof *r || h.seq != gGpuSeq) {
        *__error() = MG_EPROTO;
        malum_gpu_drop();
        return -1;
    }
    return malum_gpu_rd(r, sizeof *r);
}

static unsigned gGpuFails;
static void malum_gpu_fail(const char *what, int err) {
    if (gGpuFails++ >= 8) return;
    char b[128];
    snprintf(b, sizeof b, "gpu daemon: %s failed, errno %d (try %u)", what, err, gGpuTry);
    ravyn_public_log(b);
}

/* Called under the transport lock at pass and present boundaries. */
static int malum_gpu_ready(void) {
    if (gGpuFd >= 0) return 1;
    if (gGpuOff || !gRavynIsWS) return 0;
#if TARGET_ALTRA && !defined(WINDFALL_ADDON)
    /* At boot the renderer may start after WindowServer, whose first draws would be lost (addon_desktop_device() waits
     * for the add-on) */
    static int waited;
    if (!waited) {
        waited = 1;
        const uint64_t from = malum_gpu_now();
        int fd;
        while ((fd = open(MG_READY, 0 /* O_RDONLY */, 0)) < 0 && malum_gpu_now() - from < 45000000000ull) poll(NULL, 0, 100);
        if (fd >= 0) close(fd);
        char w[96];
        snprintf(w, sizeof w, "gpu daemon %s after %llu ms", fd >= 0 ? "ready" : "missing",
                 (unsigned long long)((malum_gpu_now() - from) / 1000000u));
        ravyn_public_log(w);
    }
#endif
    uint64_t now = malum_gpu_now();
    if (now < gGpuNextTry) return 0;
    gGpuNextTry = now + 500000000ull;
    ++gGpuTry;
    int nf = open("/private/tmp/malum_nogpu", 0, 0);
    if (nf >= 0) {
        close(nf);
        gGpuOff = 1;
        return 0;
    }
    /* Open the reply reader first so both old and new daemons can open their reply writer. */
    int rf = open(MG_REP, 0 /* O_RDONLY */ | MG_NONBLOCK, 0);
    if (rf < 0) {
        malum_gpu_fail("open " MG_REP, *__error());
        return 0;
    }
    int wf = open(MG_REQ, 1 /* O_WRONLY */ | MG_NONBLOCK, 0);
    if (wf < 0) {
        malum_gpu_fail("open " MG_REQ, *__error());
        close(rf);
        return 0;
    }
    gGpuFd = rf;
    gGpuWr = wf;
    if (fcntl(wf, MG_SETNOSIGPIPE, 1) < 0) {
        malum_gpu_fail("disable SIGPIPE", *__error());
        malum_gpu_drop();
        return 0;
    }
    struct mg_reply rep;
    gGpuHelloDeadline = now + 250000000ull;
    uint32_t caps = MG_CAP_TEX_RELEASE
#if TARGET_ALTRA
                    | MG_CAP_SAME | MG_CAP_FRAMES | MG_CAP_VIDEO | MG_CAP_KEEP | (gRingBad ? 0 : MG_CAP_RING)
#endif
        ;
    int hok = malum_gpu_msg(MG_HELLO, &caps, sizeof caps, NULL, 0) == 0 && malum_gpu_reply(&rep) == 0 &&
              rep.status == 0;
    gGpuHelloDeadline = 0;
    if (!hok) {
        malum_gpu_fail("hello", *__error());
        malum_gpu_drop();
        return 0;
    }
    int ff = open(MG_FB, 0 /* O_RDONLY */, 0);
    if (ff >= 0) {
        void *m = mmap(NULL, MG_FB_SIZE, 1 /* PROT_READ */, 1 /* MAP_SHARED */, ff, 0);
        if (m != (void *)-1) gGpuFb = m;
        int saved = *__error();
        close(ff);
        *__error() = saved;
    }
#if TARGET_ALTRA
    if (!gGpuSizes) {
        int sf = open(MG_SIZES, 0 /* O_RDONLY */, 0);
        if (sf >= 0) {
            void *m = mmap(NULL, MG_SIZES_SIZE, 1 /* PROT_READ */, 1 /* MAP_SHARED */, sf, 0);
            if (m != (void *)-1) gGpuSizes = m;
            close(sf);
        }
    }
#endif
    if (!gGpuFb) {
        malum_gpu_fail("map " MG_FB, *__error());
        malum_gpu_drop();
        return 0;
    }
    gGpuCaps = rep.draws & caps;
#if TARGET_ALTRA
    if (gGpuCaps & MG_CAP_RING) {
        int rf = open(MG_RING, 2 /* O_RDWR */, 0);
        void *m = rf >= 0 ? mmap(NULL, MG_RING_SIZE, 3 /* PROT_READ | PROT_WRITE */, 1 /* MAP_SHARED */, rf, 0) : (void *)-1;
        int saved = *__error();
        if (rf >= 0) close(rf);
        if (m == (void *)-1) { /* the daemon waits on the ring now: start again without it */
            gRingBad = 1;
            malum_gpu_fail("map " MG_RING, saved);
            malum_gpu_drop();
            return 0;
        }
        gRing = m;
        gRingHead = __atomic_load_n(&gRing->head, __ATOMIC_ACQUIRE);
    }
#endif
    if (++gGpuEpoch == 0) ++gGpuEpoch;
    char b[96];
    snprintf(b, sizeof b, "gpu daemon connected (epoch %u, requests through %s)", gGpuEpoch,
             gGpuCaps & MG_CAP_RING ? "shared memory" : "the FIFO");
    ravyn_public_log(b);
    return 1;
}

/* counts command buffers begun and ended; on buffers' textures also render passes */
static uint64_t gGpuCheckCb = 1, gGpuCheckPass = 1;
static void malum_gpu_check_again(uint64_t *which) { __atomic_add_fetch(which, 1, __ATOMIC_RELAXED); }

static uint64_t malum_gpu_hash(const void *p, size_t n) {
    const uint64_t *w = (const uint64_t *)p;
    uint64_t h = 0x9e3779b97f4a7c15ull;
    for (size_t i = 0; i < n / 8; i++) {
        h ^= w[i];
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    return h;
}
#include "malum_texel_hash.h"
#if TARGET_ALTRA
static uint32_t gHashN, gHashBig[3]; /* checks since the last "gpu present" line; the largest one's size and format */
static uint64_t gHashBytes, gHashNs;
/* As malum_texel_hash, but large textures on several cores. One of over 1 MiB that has not changed in 60 checks, such as a
 * wallpaper (32 MiB at 4K, 2.6 cores' time in every frame), is checked a sixteenth at a time: a change then shows within
 * 16 checks. */
static uint64_t malum_texel_check(RavynV3DMTLTexture *t) {
    enum { PARTS = 16, PIECES = 8 /* of a part */ };
    const uint8_t *p = (const uint8_t *)t->_contents;
    const size_t n = t->_bytesLen;
    const uint64_t t0 = malum_gpu_now();
    size_t read = n;
    uint64_t r;
    if (n <= (1u << 20)) {
        r = malum_texel_hash(p, n);
    } else {
        uint64_t sum[PARTS * PIECES], *s = sum;
        const size_t piece = (n / (PARTS * PIECES) + 64u) & ~(size_t)63u;
        const int some = t->_gpuTX == gGpuEpoch && t->_gpuSame >= 60u;
        const size_t first = some ? t->_gpuSame % PARTS : 0, parts = some ? 1 : PARTS;
        const size_t pieces = parts * PIECES, jobs = malum_texel_jobs(pieces * piece);
        void (^job)(size_t) = ^(size_t j) {
            for (size_t i = j * pieces / jobs; i < (j + 1) * pieces / jobs; i++) {
                const size_t at = (first * PIECES + i) * piece;
                s[i] = at < n ? malum_texel_hash(p + at, n - at < piece ? n - at : piece) : 0;
            }
        };
        if (jobs > 1) dispatch_apply(jobs, NULL, job);
        else job(0);
        for (size_t i = 0; i < parts; i++) t->_gpuPart[first + i] = malum_texel_hash(sum + i * PIECES, PIECES * sizeof sum[0]);
        r = malum_texel_hash(t->_gpuPart, sizeof t->_gpuPart);
        t->_gpuSame = t->_gpuTX == gGpuEpoch && t->_gpuTok == r ? t->_gpuSame + 1u : 0;
        if (some) read = PIECES * piece;
    }
    gHashNs += malum_gpu_now() - t0;
    if (n > (size_t)gHashBig[0] * gHashBig[1] * 4u)
        gHashBig[0] = (uint32_t)t->_width, gHashBig[1] = (uint32_t)t->_height, gHashBig[2] = (uint32_t)t->_pixelFormat;
    ++gHashN, gHashBytes += read;
    return r;
}
#else
#define malum_texel_check(t) malum_texel_hash((t)->_contents, (t)->_bytesLen)
#endif

/* make sure the daemon has t, either as a target it rendered or as texture contents of the moment; 1 target, 2 texture, 0 no */
#if TARGET_ALTRA
#include "malum_ycbcr.h"
extern uint32_t IOSurfaceGetPixelFormat(void *surface);
extern int32_t IOSurfaceGetUseCount(void *surface);
extern void *IOSurfaceCopyValue(void *surface, void *key);
static int malum_has_suffix(const char *s, const char *p) {
    size_t n = strlen(s), m = strlen(p);
    return n >= m && strcmp(s + n - m, p) == 0;
}
static int malum_has_prefix(const char *s, const char *p) {
    while (s && *p && *s == *p) ++s, ++p;
    return !*p;
}
/* A two-plane video IOSurface as RGB10A2 (10-bit) or BGRA8 (8-bit), malloc'd; NULL for others. */
static uint32_t *malum_gpu_ycbcr(RavynV3DMTLTexture *t) {
    void *io = t->_iosurface;
    const NSUInteger mtl = t->_pixelFormat;
    if (mtl != 505 && mtl != 500 && mtl != 502 && mtl != 503) return NULL;
    if (!io || IOSurfaceGetPlaneCount(io) != 2) return NULL;
    uint32_t pf = IOSurfaceGetPixelFormat(io);
    id mx = (id)IOSurfaceCopyValue(io, (void *)[NSString stringWithUTF8String:"IOSurfaceYCbCrMatrix"]);
    const char *ms = (mx && [mx respondsToSelector:@selector(UTF8String)]) ? [(NSString *)mx UTF8String] : NULL;
    float kr = .2126f, kb = .0722f;
    if (mtl != 505 && !ms) { kr = .299f; kb = .114f; } /* Apple's default for 8-bit surfaces */
    if (malum_has_prefix(ms, "ITU_R_601")) { kr = .299f; kb = .114f; }
    if (malum_has_prefix(ms, "ITU_R_2020")) { kr = .2627f; kb = .0593f; }
    char b[160];
    snprintf(b, sizeof b, "video texture format %lu %lux%lu surface format %08x matrix %s",
             (unsigned long)mtl, (unsigned long)t->_width, (unsigned long)t->_height, pf, ms ? ms : "(none)");
    ravyn_public_log(b);
    uint32_t *out = (uint32_t *)malloc(t->_width * t->_height * 4);
    if (out && mtl != 505) /* '420f', '422f' and '444f' are full range */
        malum_ycbcr8_to_bgra8(out, t->_width, t->_height, IOSurfaceGetBaseAddressOfPlane(io, 0),
                              IOSurfaceGetBytesPerRowOfPlane(io, 0), IOSurfaceGetBaseAddressOfPlane(io, 1),
                              IOSurfaceGetBytesPerRowOfPlane(io, 1), mtl != 503, mtl == 500, (pf & 0xff) == 'f', kr, kb);
    else if (out) /* 'xf20' is full range, 'x420' video range */
        malum_ycbcr10_to_rgb10a2(out, t->_width, t->_height, IOSurfaceGetBaseAddressOfPlane(io, 0),
                                 IOSurfaceGetBytesPerRowOfPlane(io, 0), IOSurfaceGetBaseAddressOfPlane(io, 1),
                                 IOSurfaceGetBytesPerRowOfPlane(io, 1), pf == 0x78663230u, kr, kb);
    if (mx) CFRelease(mx);
    return out;
}
#endif

#if TARGET_ALTRA
/* makes the daemon's copy the texture's only one, with all its levels */
static int malum_gpu_own(RavynV3DMTLTexture *t) {
    RavynV3DMTLTexture *root = t->_level ? (RavynV3DMTLTexture *)t->_viewParent : t;
    if (root->_gpuRT != gGpuEpoch) {
        struct mg_pass m;
        memset(&m, 0, sizeof m);
        m.id = malum_gpu_id(root);
        m.w = (uint32_t)root->_width;
        m.h = (uint32_t)root->_height;
        m.fmt = (uint32_t)root->_pixelFormat;
        m.pitch = (uint32_t)root->_pitch;
        m.load = 1;
        m.pad = root->_mips;
        size_t n = root->_pitch * root->_height;
        if (root->_contents && n <= root->_bytesLen && n <= MG_TEX_MAX) m.init_len = (uint32_t)n;
        if (malum_gpu_msg(MG_PASS, &m, sizeof m, root->_contents, m.init_len)) return 0;
        root->_gpuRT = gGpuEpoch;
    }
    t->_gpuRT = gGpuEpoch;
    return 1;
}
#endif

#if TARGET_ALTRA
extern int os_sync_wait_on_address_with_timeout(void *a, uint64_t value, size_t size, uint32_t flags, uint32_t clock, uint64_t ns);
/* the program that still writes to this surface, or 0 (malum_pending.h) */
static int32_t malum_gpu_pends(void *io) {
    static id key;
    if (!key) key = [[NSString stringWithUTF8String:MALUM_PENDING_KEY] retain];
    id v = (id)IOSurfaceCopyValue(io, key);
    if (!v) return 0;
    int32_t pid = 0;
    if ([v isKindOfClass:objc_getClass("NSData")] && [v length] == sizeof pid) memcpy(&pid, [v bytes], sizeof pid);
    CFRelease(v);
    return pid;
}
/* Until such a surface has its picture; 1 if it was still on its way */
static int malum_gpu_wait_pending(void *io) {
    static struct malum_patience patience;
    static struct { unsigned n, lost; double sum, most; } told;
    const double t0 = (double)malum_gpu_now() / 1e6;
    if (!malum_patience_waits(&patience, t0)) return 0;
    const int32_t pid = malum_gpu_pends(io);
    if (pid <= 0 || (kill(pid, 0) && *__error() == 3 /* ESRCH */)) return 0;
    double took = 0;
    int came = 0;
    while (!came && took < MALUM_PENDING_MS) {
        uint32_t nothing = 0;
        os_sync_wait_on_address_with_timeout(&nothing, 0, 4, 0, 32, 200000); /* nobody wakes it: 0.2 ms */
        came = !malum_gpu_pends(io);
        took = (double)malum_gpu_now() / 1e6 - t0;
    }
    malum_patience_after(&patience, t0 + took, came);
    told.n++, told.lost += !came, told.sum += took;
    if (took > told.most) told.most = took;
    if (told.n == 600) {
        char b[160];
        snprintf(b, sizeof b, "windfall: waited 600 times for a picture of an OpenGL window: %.1f ms on average, %.1f at most, %u not in time",
                 told.sum / told.n, told.most, told.lost);
        ravyn_public_log(b);
        memset(&told, 0, sizeof told);
    }
    return 1;
}
/* An app's frame that is still on the card, whose surface has old texels: 1 when it went to the renderer, 0 when the
 * surface's own are to go, -1 for an error */
static int malum_gpu_frame(RavynV3DMTLTexture *t) {
    static id key;
    if (!(gGpuCaps & MG_CAP_FRAMES)) return 0;
    if (!key) key = [[NSString stringWithUTF8String:MALUM_FRAME_KEY] retain];
    id v = (id)IOSurfaceCopyValue(t->_iosurface, key);
    if (!v) return 0;
    struct malum_frame f = {0};
    if ([v isKindOfClass:objc_getClass("NSData")] && [v length] == sizeof f) memcpy(&f, [v bytes], sizeof f);
    CFRelease(v);
    /* its renderer has gone, and its memory with it: the old texels are all there is */
    if (!f.at || (kill((int)f.pid, 0) && *__error() == 3 /* ESRCH */)) return 0;
    /* written to since, maybe as another page's picture. Smaller: the app is about to say that it changed (app_shown) */
    if (f.seed && f.seed - IOSurfaceGetSeed(t->_iosurface) > 4 && !malum_gpu_pends(t->_iosurface)) return 0;
    struct mg_frame m;
    memset(&m, 0, sizeof m);
    m.id = malum_gpu_id(t);
    m.w = (uint32_t)t->_width;
    m.h = (uint32_t)t->_height;
    m.fmt = (uint32_t)t->_pixelFormat;
    m.pitch = f.pitch;
    m.sw = t->_swizzle;
    const uint32_t texel = malum_frame_texel(m.fmt);
    const int fits = texel && texel == malum_frame_texel(f.format) && m.w <= f.w && m.h <= f.h;
    m.at = fits ? f.at : 0;
    if (malum_gpu_msg(MG_FRAME, &m, sizeof m, NULL, 0)) return -1;
    return fits;
}
#endif

#if TARGET_ALTRA
/* A surface that isn't rows of texels, but Apple's compressed layout: a type that begins with '&', or more rows than memory */
static int malum_surface_tiled(void *io) {
    if (IOSurfaceGetPixelFormat(io) >> 24 == '&') return 1;
    const size_t planes = IOSurfaceGetPlaneCount(io), len = IOSurfaceGetAllocSize(io);
    if (!planes) return len && IOSurfaceGetBytesPerRow(io) * IOSurfaceGetHeight(io) > len;
    for (size_t i = 0; i < planes; i++)
        if (len && IOSurfaceGetBytesPerRowOfPlane(io, i) * IOSurfaceGetHeightOfPlane(io, i) > len) return 1;
    return 0;
}

/* Its picture as BGRA8, valid until the next call, made by the Mac's own hardware: only hosts/mac-desktop has this function,
 * and only its library in this process. NULL without it, or for a single plane of a picture. */
extern void *dlsym(void *handle, const char *name);
static const void *malum_gpu_linear(RavynV3DMTLTexture *t, void *io, size_t *pitch) {
    static const void *(*make)(void *, size_t *);
    static int looked;
    if (!looked) {
        make = (const void *(*)(void *, size_t *))dlsym((void *)-2l /* RTLD_DEFAULT */, "windfall_linear_surface");
        looked = 1;
    }
    const void *px = make && ravyn_bpp(t->_pixelFormat) > 2 ? make(io, pitch) : NULL;
    static uint32_t logged;
    if (!px && logged < 20) {
        ++logged;
        char b[160];
        snprintf(b, sizeof b, "windfall: a compressed surface stays black: type %08x, format %lu, %lux%lu", IOSurfaceGetPixelFormat(io),
                 (unsigned long)t->_pixelFormat, (unsigned long)t->_width, (unsigned long)t->_height);
        ravyn_public_log(b);
    }
    return px;
}

/* A whole video picture as 4:2:0, a third of the bytes; the renderer makes RGB of it. 1 when it went there, 0 when it has to go
 * another way, -1 for an error. windfall_video_surface is beside the function above. */
static int malum_gpu_video(RavynV3DMTLTexture *t, void *io) {
    static int (*make)(void *, struct mg_video *, const void *[2]);
    static int looked;
    if (!(gGpuCaps & MG_CAP_VIDEO) || ravyn_bpp(t->_pixelFormat) <= 2 || (t->_swizzle && t->_swizzle != 0x05040302u)) return 0;
    if (!looked) {
        make = (int (*)(void *, struct mg_video *, const void *[2]))dlsym((void *)-2l, "windfall_video_surface");
        looked = 1;
    }
    struct mg_video m;
    memset(&m, 0, sizeof m);
    const void *planes[2];
    if (!make || !make(io, &m, planes) || m.w != t->_width || m.h != t->_height) return 0;
    m.id = malum_gpu_id(t);
    const size_t y = (size_t)m.ypitch * m.h, c = (size_t)m.cpitch * ((m.h + 1) / 2);
    if (y + c > MG_TEX_MAX) return 0;
    struct mg_hdr h = {MG_MAGIC, MG_VIDEO, (uint32_t)(sizeof m + y + c), ++gGpuSeq};
    return malum_gpu_wr(&h, sizeof h) || malum_gpu_wr(&m, sizeof m) || malum_gpu_wr(planes[0], y) || malum_gpu_wr(planes[1], c) ? -1 : 1;
}

/* as malum_gpu_texture */
static int malum_gpu_tiled(RavynV3DMTLTexture *t, void *io) {
    const uint64_t tok = surface_seed(io);
    if (t->_gpuTX == gGpuEpoch && t->_gpuTok == tok) return 2;
    const int video = malum_gpu_video(t, io);
    if (video < 0) return 0;
    if (video) goto sent;
    struct mg_tex m;
    memset(&m, 0, sizeof m);
    m.id = malum_gpu_id(t);
    m.w = (uint32_t)t->_width;
    m.h = (uint32_t)t->_height;
    m.fmt = 80;
    m.sw = t->_swizzle;
    size_t pitch = 0;
    const void *px = malum_gpu_linear(t, io, &pitch);
    void *black = NULL;
    if (!px) {
        pitch = t->_width * 4;
        px = black = calloc(t->_height, pitch);
    }
    int bad = !px || pitch * t->_height > MG_TEX_MAX;
    if (!bad) {
        m.pitch = (uint32_t)pitch;
        m.len = (uint32_t)(pitch * t->_height);
        bad = malum_gpu_msg(MG_TEX, &m, sizeof m, px, m.len);
    }
    free(black);
    if (bad) return 0;
sent:
    t->_gpuTX = gGpuEpoch;
    t->_gpuTok = tok;
    ++gGpuStat[0];
    return 2;
}
#endif

#if TARGET_ALTRA
#include "malum_xr_alpha.h"
/* such a texture's texels with the alpha of its second plane: malloc'd, or NULL if every texel is opaque or there is no such plane */
static uint64_t *malum_gpu_alpha(const RavynV3DMTLTexture *t) {
    const size_t w = t->_width, h = t->_height;
    if ((t->_pixelFormat != 550u && t->_pixelFormat != 551u) || !t->_alphaContents || !w || !h || t->_alphaPitch < w ||
        t->_pitch < w * 4 || (h - 1) * t->_alphaPitch + w > t->_alphaLen || (h - 1) * t->_pitch + w * 4 > t->_bytesLen || w * h * 8 > MG_TEX_MAX)
        return NULL;
    if (malum_xr_solid(t->_alphaContents, t->_alphaPitch, w, h)) return NULL;
    uint64_t *out = malloc(w * h * 8);
    if (out) malum_xr_with_alpha(out, t->_contents, t->_pitch, t->_alphaContents, t->_alphaPitch, w, h);
    return out;
}
#endif

static int malum_gpu_texture(RavynV3DMTLTexture *t) {
#if TARGET_ALTRA
    if (t->_level) return malum_gpu_own(t);
#endif
    if (t->_gpuRT == gGpuEpoch) return 1;
#if TARGET_ALTRA
    RavynV3DMTLTexture *over = t;
    while (over->_isView && over->_viewParent) over = (RavynV3DMTLTexture *)over->_viewParent;
    if (over->_tiled) return malum_gpu_tiled(t, over->_iosurface);
#endif
#if TARGET_ALTRA
    if (!t->_contents || !t->_bytesLen || t->_bytesLen > MG_TEX_MAX) return 0;
#else
    if (!t->_contents || !t->_bytesLen || t->_bytesLen > (48u << 20)) return 0;
#endif
    RavynV3DMTLTexture *root = t; /* a view reads its parent's memory */
    while (root->_isView && root->_viewParent) root = (RavynV3DMTLTexture *)root->_viewParent;
    uint64_t tok;
    /* Hashed once per command buffer: the wallpaper's texture in every draw took 94% of WindowServer's time. An app may
     * write to a buffer without a call, and to another part of it for the next pass: once per pass. */
    const uint64_t check = __atomic_load_n(root->_parentBuf ? &gGpuCheckPass : &gGpuCheckCb, __ATOMIC_RELAXED);
    const uint32_t writes = __atomic_load_n(&root->_writes, __ATOMIC_ACQUIRE);
    if (t->_iosurface) {
        tok = surface_seed(t->_iosurface);
#if TARGET_ALTRA
        if ((t->_gpuTX != gGpuEpoch || t->_gpuTok != tok) && malum_gpu_wait_pending(t->_iosurface)) tok = surface_seed(t->_iosurface);
#endif
#if TARGET_ALTRA
    } else if (malum_gpu_keeps(t)) { /* once per command buffer, however many passes: nothing here writes to it */
        const uint64_t cb = __atomic_load_n(&gGpuCheckCb, __ATOMIC_RELAXED);
        if (t->_gpuTX == gGpuEpoch && t->_gpuCheck == cb && t->_gpuWrites == writes) return 2;
        if (gKeptEpoch != gGpuEpoch) kept_forget(&gKept), gKeptEpoch = gGpuEpoch;
        const uint64_t from = malum_gpu_now();
        struct kept_key key = {{0, 0}, (uint32_t)t->_width, (uint32_t)t->_height, (uint32_t)t->_pixelFormat, (uint32_t)t->_pitch, t->_swizzle, (uint32_t)t->_bytesLen};
        kept_hash(t->_contents, t->_bytesLen, key.hash);
        gHashNs += malum_gpu_now() - from, ++gHashN, gHashBytes += t->_bytesLen;
        tok = key.hash[0];
        int here = t->_gpuTX == gGpuEpoch && kept_same(&t->_gpuKept, &key);
        if (!here) {
            (void)malum_gpu_keep(t); /* its old picture, which draws may still wait for: not written over */
            if (gGpuFd < 0) return 0;
            const uint64_t id = kept_take(&gKept, &key);
            here = id != 0, gKeptFound += here;
            t->_gpuId = id ? id : kept_new_id(&gKept);
            t->_gpuKept = key;
            t->_gpuTX = here ? gGpuEpoch : 0;
        }
        if (here) {
            t->_gpuTok = tok, t->_gpuCheck = cb, t->_gpuWrites = writes;
            return 2;
        }
#endif
    } else if (t->_bytesLen <= (1u << 20) || root->_parentBuf) { /* a buffer changes without a call to the texture */
        if (t->_gpuTX == gGpuEpoch && t->_gpuCheck == check && t->_gpuWrites == writes) return 2;
        tok = malum_texel_check(t);
    } else
        tok = (uint64_t)writes | (2ull << 40);
    if (t->_gpuTX == gGpuEpoch && t->_gpuTok == tok) {
        t->_gpuCheck = check;
        t->_gpuWrites = writes;
        return 2;
    }
    struct mg_tex m;
    memset(&m, 0, sizeof m);
    m.id = malum_gpu_id(t);
    m.w = (uint32_t)t->_width;
    m.h = (uint32_t)t->_height;
    m.fmt = (uint32_t)t->_pixelFormat;
    m.pitch = (uint32_t)t->_pitch;
    m.sw = t->_swizzle;
    m.len = (uint32_t)t->_bytesLen;
#if TARGET_ALTRA
    const int framed = t->_iosurface ? malum_gpu_frame(t) : 0;
    if (framed < 0) return 0;
    uint32_t *rgb = framed ? NULL : malum_gpu_ycbcr(t);
    if (rgb) {
        m.fmt = t->_pixelFormat == 505 ? 90 : 80;
        m.pitch = m.w * 4;
        m.len = m.pitch * m.h;
    }
    uint64_t *clear = framed || rgb ? NULL : malum_gpu_alpha(t);
    if (clear) {
        m.fmt += 2;
        m.pitch = m.w * 8;
        m.len = m.pitch * m.h;
    }
    int bad = !framed && malum_gpu_msg(MG_TEX, &m, sizeof m, clear ? (const void *)clear : rgb ? (const void *)rgb : t->_contents, m.len);
    free(rgb);
    free(clear);
    if (bad) return 0;
#else
    if (malum_gpu_msg(MG_TEX, &m, sizeof m, t->_contents, t->_bytesLen)) return 0;
#endif
    t->_gpuTX = gGpuEpoch;
    t->_gpuTok = tok;
#if TARGET_ALTRA
    t->_gpuCheck = malum_gpu_keeps(t) ? __atomic_load_n(&gGpuCheckCb, __ATOMIC_RELAXED) : check;
#else
    t->_gpuCheck = check;
#endif
    t->_gpuWrites = writes;
    ++gGpuStat[0];
    return 2;
}

/* a render pass begins; 1 when the daemon is taking this encoder */
static uint32_t malum_gpu_pass(RavynV3DMTLTexture *tex, NSUInteger load, double r, double g, double b,
                               double a) {
    if (!tex) return 0;
    malum_gpu_check_again(&gGpuCheckPass);
    malum_gpu_lock();
    if (!malum_gpu_ready()) {
        malum_gpu_unlock();
        return 0;
    }
#if TARGET_ALTRA
    if (tex->_level && !malum_gpu_own(tex)) {
        malum_gpu_unlock();
        return 0;
    }
#endif
    struct mg_pass m;
    memset(&m, 0, sizeof m);
#if TARGET_ALTRA
    m.pad = tex->_mips;
#endif
    m.id = malum_gpu_id(tex);
    m.w = (uint32_t)tex->_width;
    m.h = (uint32_t)tex->_height;
    m.fmt = (uint32_t)tex->_pixelFormat;
    m.pitch = (uint32_t)tex->_pitch;
    m.load = (uint32_t)load;
    m.clear[0] = (float)r;
    m.clear[1] = (float)g;
    m.clear[2] = (float)b;
    m.clear[3] = (float)a;
    const void *init = NULL;
    if (tex->_gpuRT != gGpuEpoch && load == 1 && tex->_contents &&
        tex->_pitch * tex->_height <= tex->_bytesLen && tex->_pitch * tex->_height <= (64u << 20)) {
        init = tex->_contents;
        m.init_len = (uint32_t)(tex->_pitch * tex->_height);
    }
    int ok = gGpuFd >= 0 && malum_gpu_msg(MG_PASS, &m, sizeof m, init, m.init_len) == 0;
    uint32_t epoch = ok ? gGpuEpoch : 0;
    if (epoch) tex->_gpuRT = epoch;
    malum_gpu_unlock();
    return epoch;
}

static unsigned malum_gpu_maxindex(RavynV3DMTLBuffer *ib, NSUInteger ibo, NSUInteger count,
                                   NSUInteger itype) {
    unsigned mx = 0;
    if (!ib || !ib->_contents) return 0;
    if (itype == 0) {
        const uint16_t *p = (const uint16_t *)((const uint8_t *)ib->_contents + ibo);
        for (NSUInteger i = 0; i < count; i++)
            if (p[i] > mx) mx = p[i];
    } else {
        const uint32_t *p = (const uint32_t *)((const uint8_t *)ib->_contents + ibo);
        for (NSUInteger i = 0; i < count; i++)
            if (p[i] > mx) mx = p[i];
    }
    return mx;
}

/* one draw; 1 when the daemon has it (the CPU compositor must then skip it) */
#if TARGET_ALTRA
#define malum_gpu_draw malum_gpu_draw_try
#endif
static int malum_gpu_draw(RavynV3DMTLRenderCommandEncoder *e, NSUInteger prim, NSUInteger start,
                          NSUInteger count, int indexed, NSUInteger itype, RavynV3DMTLBuffer *ib,
                          NSUInteger ibo, NSUInteger inst, long bv) {
    if (!e || !e->_gpuEpoch || !e->_colorTex || !e->_pso || !e->_pso->_label) return 0;
    const char *label = [e->_pso->_label UTF8String];
    if (!label) return 0;
    malum_gpu_lock();
    if (gGpuFd < 0 || e->_gpuEpoch != gGpuEpoch || e->_colorTex->_gpuRT != gGpuEpoch) {
        malum_gpu_unlock();
        return 0;
    }
#if TARGET_ALTRA
    if (e->_pso->_gpuText && e->_pso->_gpuSent != gGpuEpoch) {
        if (malum_gpu_msg(MG_PIPE, e->_pso->_gpuText, strlen(e->_pso->_gpuText), NULL, 0)) {
            malum_gpu_unlock();
            return 0;
        }
        e->_pso->_gpuSent = gGpuEpoch;
    }
#endif
    struct mg_draw m;
    memset(&m, 0, sizeof m);
    snprintf(m.label, sizeof m.label, "%s", label);
    m.rt_id = malum_gpu_id(e->_colorTex);
    m.prim = (uint32_t)prim;
    m.start = (uint32_t)start;
    m.count = (uint32_t)count;
    m.indexed = (uint32_t)indexed;
    m.itype = (uint32_t)itype;
    m.inst = (uint32_t)(inst ? inst : 1);
    m.base_vertex = (int32_t)bv;
    if (e->_hasVp) {
        m.has_vp = 1;
        m.vp[0] = (float)e->_vp.originX;
        m.vp[1] = (float)e->_vp.originY;
        m.vp[2] = (float)e->_vp.width;
        m.vp[3] = (float)e->_vp.height;
        m.vp[4] = (float)e->_vp.znear;
        m.vp[5] = (float)e->_vp.zfar;
    }
    if (e->_hasScissor) {
        m.has_sc = 1;
        m.sc[0] = (uint32_t)e->_scissor.x;
        m.sc[1] = (uint32_t)e->_scissor.y;
        m.sc[2] = (uint32_t)e->_scissor.width;
        m.sc[3] = (uint32_t)e->_scissor.height;
    }
    for (int i = 0; i < 32; i++) {
        RavynV3DMTLTexture *t = e->_fragTex[i];
        if (!t) continue;
        int k = malum_gpu_texture(t);
        if (gGpuFd < 0) {
            malum_gpu_unlock();
            return 0;
        }
        if (k) {
            m.ft_kind[i] = (uint32_t)k;
            m.ft_id[i] = malum_gpu_id(t);
        }
    }
#if TARGET_ALTRA
    memcpy(m.fs_state, e->_fragSmp, sizeof m.fs_state);
#endif
    unsigned maxidx = 0;
    if (indexed) maxidx = malum_gpu_maxindex(ib, ibo, count, itype);
    /* the bytes each bound buffer is read for: a vertex stream's exactly, a constant buffer's as far as 4 KB */
    struct {
        const uint8_t *p;
        uint32_t n;
    } vb[16], fb[16];
    size_t total = 0;
#if TARGET_ALTRA
    const uint64_t skey = label ? mg_label_key(label) : 0;
#endif
    for (int i = 0; i < 16; i++) {
        vb[i].p = NULL;
        vb[i].n = 0;
        fb[i].p = NULL;
        fb[i].n = 0;
        if (i < 8 && e->_hasVbytes[i] && e->_vlen[i]) {
            vb[i].p = e->_vbytes[i];
            vb[i].n = (uint32_t)e->_vlen[i];
        } else if (e->_vbufs[i] && e->_vbufs[i]->_contents && e->_vbufs[i]->_length > e->_voffs[i]) {
            size_t rem = e->_vbufs[i]->_length - e->_voffs[i], need = rem < 4096 ? rem : 4096;
#if TARGET_ALTRA
            need = malum_gpu_size(skey, 0, i, need);
#endif
            uint32_t stride = e->_pso->_vstride[i], step = e->_pso->_vstep[i];
            if (stride) {
                size_t verts = step == 2 ? (size_t)(inst ? inst : 1)
                               : indexed ? (size_t)maxidx + 1 + (bv > 0 ? (size_t)bv : 0)
                                         : start + count;
                need = (size_t)stride * verts;
                if (need > rem) need = rem;
                if (need > (8u << 20)) need = 8u << 20;
            }
            vb[i].p = (const uint8_t *)e->_vbufs[i]->_contents + e->_voffs[i];
            vb[i].n = (uint32_t)need;
        }
        if (i < 8 && e->_hasFbytes[i] && e->_flen[i]) {
            fb[i].p = e->_fbytes[i];
            fb[i].n = (uint32_t)e->_flen[i];
        } else if (e->_fbufs[i] && e->_fbufs[i]->_contents && e->_fbufs[i]->_length > e->_foffs[i]) {
            size_t rem = e->_fbufs[i]->_length - e->_foffs[i];
            fb[i].p = (const uint8_t *)e->_fbufs[i]->_contents + e->_foffs[i];
#if TARGET_ALTRA
            size_t cap = i == 7 && malum_has_suffix(label, "_Xghfc") ? MG_TABLE_MAX : 4096;
            /* the 77% filter of scaled iPad apps (Home) reads 16 x 16 x 12 half weights; cut off, it draws black dots.
             * The generic shader has every filter and draws until the filter's own pipeline is ready. */
            if (i == 8 && malum_has_suffix(label, "_Xghfc")) cap = 6144;
            for (const char *l = label; i == 8 && l && *l; l++)
                if (malum_has_prefix(l, "F77")) cap = 6144;
            fb[i].n = (uint32_t)malum_gpu_size(skey, 1, i, rem < cap ? rem : cap);
#else
            fb[i].n = (uint32_t)(rem < 4096 ? rem : 4096);
#endif
        }
        m.vb_len[i] = vb[i].n;
        m.fb_len[i] = fb[i].n;
        total += vb[i].n + fb[i].n;
    }
    const uint8_t *ibp = NULL;
    if (indexed && ib && ib->_contents) {
        size_t isz = itype == 0 ? 2 : 4;
        if (ibo + count * isz <= ib->_length) {
            ibp = (const uint8_t *)ib->_contents + ibo;
            m.ib_len = (uint32_t)(count * isz);
            total += m.ib_len;
        }
    }
    if (indexed && !ibp) {
        malum_gpu_unlock();
        return 0;
    }
#if TARGET_ALTRA
    /* Core Animation binds the same constants to draw after draw: send each slot's bytes only when they change. A
     * frame of Safari is ~230 draws of ~40 KB, and the FIFO holds 64 KB, so WindowServer waited on the copy. */
    if (gSameEpoch != gGpuEpoch) {
        memset(gSameLen, 0, sizeof gSameLen);
        gSameEpoch = gGpuEpoch;
    }
    for (int k = 0; k < 32 && (gGpuCaps & MG_CAP_SAME); k++) {
        const uint8_t *p = k < 16 ? vb[k].p : fb[k - 16].p;
        uint32_t n = k < 16 ? vb[k].n : fb[k - 16].n, *len = k < 16 ? &m.vb_len[k] : &m.fb_len[k - 16];
        if (!n || n > MG_SAME_MAX) continue;
        if (gSameLen[k] == n && !memcmp(gSame[k], p, n)) {
            *len = n | MG_SAME;
            total -= n;
            if (k < 16) vb[k].n = 0;
            else fb[k - 16].n = 0;
        } else {
            memcpy(gSame[k], p, n);
            gSameLen[k] = n;
        }
    }
#endif
    size_t need = sizeof(struct mg_hdr) + sizeof m + total;
    if (need > gGpuBufCap) {
        free(gGpuBuf);
        gGpuBuf = (uint8_t *)malloc(need + (need >> 1));
        gGpuBufCap = gGpuBuf ? need + (need >> 1) : 0;
        if (!gGpuBuf) {
#if TARGET_ALTRA
            gSameEpoch = 0; /* not sent: the daemon does not have these bytes */
#endif
            malum_gpu_unlock();
            return 0;
        }
    }
    uint8_t *w = gGpuBuf;
    struct mg_hdr h = {MG_MAGIC, MG_DRAW, (uint32_t)(sizeof m + total), ++gGpuSeq};
    memcpy(w, &h, sizeof h);
    w += sizeof h;
    memcpy(w, &m, sizeof m);
    w += sizeof m;
    for (int i = 0; i < 16; i++)
        if (vb[i].n) {
            memcpy(w, vb[i].p, vb[i].n);
            w += vb[i].n;
        }
    for (int i = 0; i < 16; i++)
        if (fb[i].n) {
            memcpy(w, fb[i].p, fb[i].n);
            w += fb[i].n;
        }
    if (m.ib_len) {
        memcpy(w, ibp, m.ib_len);
        w += m.ib_len;
    }
    int rc = malum_gpu_wr(gGpuBuf, need);
    ++gGpuStat[1];
    malum_gpu_unlock();
    return rc == 0;
}
#if TARGET_ALTRA
#undef malum_gpu_draw
/* WindowServer never repeats a lost draw, so say when one does not reach the daemon */
static int malum_gpu_draw(RavynV3DMTLRenderCommandEncoder *e, NSUInteger prim, NSUInteger start,
                          NSUInteger count, int indexed, NSUInteger itype, RavynV3DMTLBuffer *ib,
                          NSUInteger ibo, NSUInteger inst, long bv) {
    if (malum_gpu_draw_try(e, prim, start, count, indexed, itype, ib, ibo, inst, bv)) return 1;
    static uint32_t lost;
    uint32_t n = __sync_add_and_fetch(&lost, 1);
    if (gRavynIsWS && (n <= 40 || n % 1000 == 0)) {
        char b[200];
        const char *l = e && e->_pso && e->_pso->_label ? [e->_pso->_label UTF8String] : NULL;
        snprintf(b, sizeof b, "gpu draw lost #%u: %s target %lux%lu epoch %u/%u", n, l ? l : "(no label)",
                 e && e->_colorTex ? (unsigned long)e->_colorTex->_width : 0UL,
                 e && e->_colorTex ? (unsigned long)e->_colorTex->_height : 0UL, e ? e->_gpuEpoch : 0, gGpuEpoch);
        ravyn_public_log(b);
    }
    return 0;
}
#endif

#if TARGET_ALTRA
/* the CPU wants a texture the daemon drew: its pixels, to _contents */
static void malum_gpu_fetch(RavynV3DMTLTexture *t) {
    size_t row = t->_width * ravyn_bpp(t->_pixelFormat);
    if (!t->_contents || !t->_gpuRT || row > MG_FB_STRIDE || row > t->_pitch || t->_height > MG_FB_ROWS ||
        t->_pitch * t->_height > t->_bytesLen)
        return;
    malum_gpu_lock();
    if (gGpuFd >= 0 && t->_gpuRT == gGpuEpoch) {
        struct mg_present p;
        memset(&p, 0, sizeof p);
        p.id = malum_gpu_id(t);
        p.w = p.dw = (uint32_t)t->_width;
        p.h = p.dh = (uint32_t)t->_height;
        struct mg_reply r;
        int ok = malum_gpu_msg(MG_PRESENT, &p, sizeof p, NULL, 0) == 0 && malum_gpu_reply(&r) == 0 && !r.status;
        for (size_t y = 0; ok && y < t->_height; y++)
            memcpy((uint8_t *)t->_contents + y * t->_pitch, gGpuFb + y * MG_FB_STRIDE, row);
        static uint32_t count;
        if (count++ < 20) {
            char b[120];
            snprintf(b, sizeof b, "gpu fetch %lux%lu/%lu: %s", (unsigned long)t->_width, (unsigned long)t->_height,
                     (unsigned long)t->_pixelFormat, ok ? "ok" : "failed");
            ravyn_public_log(b);
        }
    }
    malum_gpu_unlock();
}

/* whose pixels are the daemon's to make: nothing on the CPU wrote them */
static int malum_gpu_made(RavynV3DMTLTexture *t) {
    return t->_level || (!t->_iosurface && !t->_parentBuf && !(t->_srcKind & 3));
}

static int malum_gpu_compute_try(RavynV3DMTLComputeCommandEncoder *e, MTLSize grid, MTLSize tg) {
    RavynV3DMTLComputePipelineState *p = e->_pso;
    const char *name = p->_fnName ? [p->_fnName UTF8String] : NULL;
    if (!name || !p->_gpuText || !malum_gpu_ready()) return 0;
    if (p->_gpuSent != gGpuEpoch) {
        if (malum_gpu_msg(MG_PIPE, p->_gpuText, strlen(p->_gpuText), NULL, 0)) return 0;
        p->_gpuSent = gGpuEpoch;
    }
    struct mg_compute m;
    memset(&m, 0, sizeof m);
    snprintf(m.name, sizeof m.name, "%s", name);
    m.groups[0] = (uint32_t)grid.width;
    m.groups[1] = (uint32_t)grid.height;
    m.groups[2] = (uint32_t)grid.depth;
    m.size[0] = (uint32_t)tg.width;
    m.size[1] = (uint32_t)tg.height;
    m.size[2] = (uint32_t)tg.depth;
    memcpy(m.threads, e->_threads, sizeof m.threads);
    memcpy(m.tgmem, e->_tgmem, sizeof m.tgmem);
    m.imageblock = e->_imageblock;
    memcpy(m.smp, e->_smp, sizeof m.smp);
    for (int i = 0; i < 16; i++) {
        RavynV3DMTLTexture *t = e->_boundTexs[i];
        if (!t) continue;
        if (malum_gpu_made(t) ? malum_gpu_own(t) : malum_gpu_texture(t)) m.tex[i] = malum_gpu_id(t);
        if (gGpuFd < 0) return 0;
    }
    const void *p_[16];
    size_t total = 0;
    for (int i = 0; i < 16; i++) {
        RavynV3DMTLBuffer *b = e->_boundBufs[i];
        p_[i] = NULL;
        if (e->_bytesLen[i]) {
            p_[i] = e->_bytes[i];
            m.buf_len[i] = e->_bytesLen[i];
        } else if (b && b->_contents && b->_length > e->_boundOffs[i]) {
            size_t rem = b->_length - e->_boundOffs[i];
            p_[i] = (const uint8_t *)b->_contents + e->_boundOffs[i];
            m.buf_len[i] = (uint32_t)(rem < 65536 ? rem : 65536);
        }
        total += m.buf_len[i];
    }
    struct mg_hdr h = {MG_MAGIC, MG_COMPUTE, (uint32_t)(sizeof m + total), ++gGpuSeq};
    if (malum_gpu_wr(&h, sizeof h) || malum_gpu_wr(&m, sizeof m)) return 0;
    for (int i = 0; i < 16; i++)
        if (m.buf_len[i] && malum_gpu_wr(p_[i], m.buf_len[i])) return 0;
    return 1;
}

static void malum_gpu_compute(RavynV3DMTLComputeCommandEncoder *e, MTLSize grid, MTLSize tg) {
    malum_gpu_lock();
    int ok = malum_gpu_compute_try(e, grid, tg);
    malum_gpu_unlock();
    static uint32_t count;
    uint32_t n = __sync_add_and_fetch(&count, 1);
    if (ok && n > 60) return;
    if (!ok && n > 2000) return;
    char b[400];
    int k = snprintf(b, sizeof b, "gpu compute #%u %s: %s groups %lux%lu of %lux%lu", n, ok ? "sent" : "LOST",
                     e->_pso->_fnName ? [e->_pso->_fnName UTF8String] : "(no name)", (unsigned long)grid.width,
                     (unsigned long)grid.height, (unsigned long)tg.width, (unsigned long)tg.height);
    for (int i = 0; i < 16 && k < (int)sizeof b - 60; i++) {
        RavynV3DMTLTexture *t = e->_boundTexs[i];
        if (t)
            k += snprintf(b + k, sizeof b - (size_t)k, " t%d=%lux%lu/%lu.%u%s", i, (unsigned long)t->_width,
                          (unsigned long)t->_height, (unsigned long)t->_pixelFormat, t->_level,
                          malum_gpu_made(t) ? "" : "c");
    }
    ravyn_public_log(b);
}

/* a copy whose source the daemon drew; 1 when it has it */
static int malum_gpu_copy(RavynV3DMTLTexture *src, NSUInteger sl, MTLOrigin so, MTLSize sz, RavynV3DMTLTexture *dst,
                          NSUInteger dl, MTLOrigin d) {
    if (!src || !dst) return 0;
    RavynV3DMTLTexture *sv = [src malumLevel:sl swizzle:0], *dv = [dst malumLevel:dl swizzle:0];
    int ok = 0;
    malum_gpu_lock();
    RavynV3DMTLTexture *sr = sv->_level ? (RavynV3DMTLTexture *)sv->_viewParent : sv;
    if (malum_gpu_ready() && (sr->_gpuRT == gGpuEpoch || dv->_level) && sv->_level == sl + src->_level &&
        dv->_level == dl + dst->_level && malum_gpu_texture(sv) && malum_gpu_own(dv)) {
        struct mg_copy m = {malum_gpu_id(sv),      malum_gpu_id(dv),
                            (uint32_t)so.x,        (uint32_t)so.y,
                            (uint32_t)d.x,         (uint32_t)d.y,
                            (uint32_t)(sz.width ? sz.width : sv->_width),
                            (uint32_t)(sz.height ? sz.height : sv->_height)};
        ok = malum_gpu_msg(MG_COPY, &m, sizeof m, NULL, 0) == 0;
    }
    malum_gpu_unlock();
    static uint32_t count;
    if (ok && __sync_add_and_fetch(&count, 1) <= 40) {
        char b[200];
        snprintf(b, sizeof b, "gpu copy %lux%lu/%lu.%u to %lux%lu/%lu.%u", (unsigned long)sv->_width,
                 (unsigned long)sv->_height, (unsigned long)sv->_pixelFormat, sv->_level, (unsigned long)dv->_width,
                 (unsigned long)dv->_height, (unsigned long)dv->_pixelFormat, dv->_level);
        ravyn_public_log(b);
    }
    [sv release];
    [dv release];
    return ok;
}

/* the smaller levels from the largest: Core Animation takes the average color behind Contacts' boxes from the last one */
static void malum_gpu_mips(RavynV3DMTLTexture *t) {
    int ok = 0;
    malum_gpu_lock();
    if (malum_gpu_ready() && malum_gpu_own(t)) {
        uint64_t id = malum_gpu_id(t);
        ok = malum_gpu_msg(MG_MIPS, &id, sizeof id, NULL, 0) == 0;
    }
    malum_gpu_unlock();
    static uint32_t count;
    if (__sync_add_and_fetch(&count, 1) <= 20) {
        char b[120];
        snprintf(b, sizeof b, "gpu mipmaps of %lux%lu/%lu, %u levels: %s", (unsigned long)t->_width, (unsigned long)t->_height,
                 (unsigned long)t->_pixelFormat, t->_mips, ok ? "sent" : "LOST");
        ravyn_public_log(b);
    }
}
#endif

/* the frame is done: the daemon finishes, and the pixels that changed are copied to the scanout framebuffer; 1 when that happened */
#if TARGET_ALTRA
extern void IOSurfaceSetValue(void *surface, void *key, void *value);
extern void IOSurfaceRemoveValue(void *surface, void *key);
/* Which of WindowServer's two display framebuffers this is. The renderer copies each of its frames into an RX 460
 * scanout buffer neither framebuffer holds (MALUM_GPU_SCANOUT) and says which; the tag tells the display driver
 * which buffer to show when it swaps this framebuffer to the screen. */
static uint32_t gScanoutTag[2] = {~0u, ~0u}, gScanoutCopied[2];
static void malum_scanout_tag(RavynV3DMTLTexture *tex, uint32_t fb, uint32_t slot, int copied) {
    if (!fb || fb > 2 || slot > 3) return;
    /* the frame is in the surface too, for a second screen (without MALUM_GPU_SCANOUT_ONLY) */
    if (slot && copied && !gScanoutCopied[fb - 1]) {
        gScanoutCopied[fb - 1] = 1;
        IOSurfaceSetValue(tex->_iosurface, (void *)[NSString stringWithUTF8String:"MalumScanoutCopied"],
                          (void *)[NSString stringWithUTF8String:"1"]);
    }
    if (gScanoutTag[fb - 1] == slot - 1) return;
    gScanoutTag[fb - 1] = slot - 1;
    if (!slot) { /* this renderer has no scanout buffers: the driver shows the framebuffer itself */
        IOSurfaceRemoveValue(tex->_iosurface, (void *)[NSString stringWithUTF8String:"MalumScanoutSlot"]);
        return;
    }
    char v[2] = {(char)('0' + slot - 1), 0};
    IOSurfaceSetValue(tex->_iosurface, (void *)[NSString stringWithUTF8String:"MalumScanoutSlot"],
                      (void *)[NSString stringWithUTF8String:v]);
}
/* QuartzCore names its display surfaces "CA Framebuffer", or "CA Transient Framebuffer" while a display reconfigures */
static int malum_is_framebuffer(void *io) {
    id v = (id)IOSurfaceCopyValue(io, (void *)[NSString stringWithUTF8String:"IOSurfaceName"]);
    const char *n = (v && [v respondsToSelector:@selector(UTF8String)]) ? [(NSString *)v UTF8String] : NULL;
    const int yes = n && (strcmp(n, "CA Framebuffer") == 0 || strcmp(n, "CA Transient Framebuffer") == 0);
    if (v) CFRelease((void *)v);
    return yes;
}
#if __has_feature(ptrauth_calls)
#define MALUM_STOCK_MAC 1 /* the add-on for one (hosts/mac-desktop), built with Apple's compiler */
/* There a real display's surfaces have that name, and a virtual one's "NAME Framebuffer". None is tagged, because no display
 * driver looks: the renderer only has to know that this is a whole screen (malum_direct.h). It takes 8 bits and half floats */
static uint32_t malum_mac_screen(RavynV3DMTLTexture *tex) {
    static int test = -1;
    if (test < 0) test = getenv("WINDFALL_DESKTOP_TEST") != NULL;
    if (test) return 3;
    id v = (id)IOSurfaceCopyValue(tex->_iosurface, (void *)[NSString stringWithUTF8String:"IOSurfaceName"]);
    const char *n = (v && [v respondsToSelector:@selector(UTF8String)]) ? [(NSString *)v UTF8String] : NULL;
    static const char kEnd[] = " Framebuffer";
    const size_t len = n ? strlen(n) : 0;
    const int named = len >= sizeof kEnd - 1 && !strcmp(n + len - (sizeof kEnd - 1), kEnd);
    const int screen = named && (tex->_pixelFormat == 80u || tex->_pixelFormat == 81u || tex->_pixelFormat == 115u);
    static uint32_t told[16], count;
    const uint32_t sid = IOSurfaceGetID(tex->_iosurface);
    unsigned i = 0;
    while (i < count && told[i] != sid) i++;
    if (i == count && count < 16) {
        char b[160];
        told[count++] = sid;
        snprintf(b, sizeof b, "surface %u, %lux%lu, format %lu, \"%.60s\": %s", sid, (unsigned long)tex->_width, (unsigned long)tex->_height,
                 (unsigned long)tex->_pixelFormat, n ? n : "", screen ? "a screen" : named ? "a screen in a format that isn't shown directly" : "not a screen");
        ravyn_public_log(b);
    }
    if (v) CFRelease((void *)v);
    return screen ? 3 : 0;
}
#endif
#ifdef MALUM_STOCK_MAC
/* WindowServer draws a picture in one or more command buffers and then calls -[CAWindowServerDisplay
 * finishExternalUpdate:withFlags:debugInfo:] (its subclass for virtual displays inherits it). Only then is the picture whole, so
 * that is when the renderer hears of it (MG_WHOLE), and before the display shows it */
static uint32_t gWholeDue; /* the surface of the last present of a screen that the card may show, until then */
static uint64_t gWholeSize; /* its width << 32 | height */
static uint32_t gPresented; /* of any large present */
typedef BOOL (*MalumFinishFn)(id, SEL, void *, uint32_t, uint64_t);
static MalumFinishFn gOrigFinish;
/* whether 200 places all over it have the same texels: 1, 0, or -1 if it can't tell */
static int malum_one_color(void *io) {
    if (IOSurfaceLock(io, 1u, NULL) != KERN_SUCCESS) return -1;
    const uint8_t *px = IOSurfaceGetBaseAddress(io);
    const size_t pitch = IOSurfaceGetBytesPerRow(io), h = IOSurfaceGetHeight(io), len = IOSurfaceGetAllocSize(io);
    int one = px && pitch >= 64 && h >= 16 && pitch * h <= len ? 1 : -1;
    const uint8_t *first = px;
    for (size_t i = 0; one == 1 && i < 200; i++) /* a 10-bit format's black isn't zero */
        if (memcmp(first, px + (i * 37 % h) * pitch + (i * 53 % (pitch / 8)) * 8, 8)) one = 0;
    IOSurfaceUnlock(io, 1u, NULL);
    return one;
}
/* WindowServer holds the display's lock until the original returns, so displayedSurface stays until then: it is the picture before
 * this one. Asking for it makes WindowServer draw the next one whole: only the first pictures of each display, and one in 600 */
static BOOL malum_finish_update(id self, SEL cmd, void *update, uint32_t flags, uint64_t info) {
    static struct { uint32_t display, n, drawn; uint64_t size; } seen[8];
    const uint32_t display = ((uint32_t (*)(id, SEL))objc_msgSend)(self, @selector(displayId));
    unsigned at = 0;
    while (at < 7 && seen[at].display && seen[at].display != display) at++;
    if (seen[at].display != display) seen[at].n = seen[at].drawn = 0, seen[at].size = 0;
    seen[at].display = display;
    const uint32_t n = seen[at].n++, drawn = __atomic_load_n(&gPresented, __ATOMIC_RELAXED);
    char b[240] = "";
    if (n < 12 || n % 600 == 0) {
        void *io = ((void *(*)(id, SEL))objc_msgSend)(self, @selector(displayedSurface));
        if (io) {
            const size_t w = IOSurfaceGetWidth(io), h = IOSurfaceGetHeight(io);
            seen[at].size = (uint64_t)w << 32 | h;
            snprintf(b, sizeof b, "display %u, picture %u: shows surface %u, %ux%u, type %08x, seed %u, use %d, one color %d; drawn then %u, now %u; flags %x",
                     display, n, IOSurfaceGetID(io), (unsigned)w, (unsigned)h, IOSurfaceGetPixelFormat(io), IOSurfaceGetSeed(io),
                     (int)IOSurfaceGetUseCount(io), malum_one_color(io), seen[at].drawn, drawn, flags);
        } else {
            snprintf(b, sizeof b, "display %u, picture %u: shows nothing; drawn then %u, now %u; flags %x", display, n, seen[at].drawn, drawn, flags);
        }
    }
    seen[at].drawn = drawn;
    const uint32_t due = __atomic_load_n(&gWholeDue, __ATOMIC_SEQ_CST);
    /* another display's end isn't this picture's */
    if (due && (!seen[at].size || seen[at].size == __atomic_load_n(&gWholeSize, __ATOMIC_SEQ_CST))) {
        const uint32_t surface = __atomic_exchange_n(&gWholeDue, 0u, __ATOMIC_SEQ_CST);
        malum_gpu_lock();
        if (surface && gGpuFd >= 0) malum_gpu_msg(MG_WHOLE, &surface, sizeof surface, NULL, 0);
        malum_gpu_unlock();
    }
    const BOOL ok = gOrigFinish(self, cmd, update, flags, info);
    if (b[0]) ravyn_public_log(b);
    return ok;
}
static void malum_install_finish_hook(void) {
    static int done;
    if (done) return;
    done = 1;
    id cls = objc_getClass("CAWindowServerDisplay");
    void *m = cls ? class_getInstanceMethod(cls, @selector(finishExternalUpdate:withFlags:debugInfo:)) : NULL;
    const char *types = m ? method_getTypeEncoding(m) : NULL;
    const int same = types && !strcmp(types, "B36@0:8^v16I24Q28");
    if (same) {
        gOrigFinish = (MalumFinishFn)method_getImplementation(m);
        method_setImplementation(m, (MalumIMP)malum_finish_update);
    }
    char b[160];
    snprintf(b, sizeof b, "finished pictures: %s (%.60s)", same ? "WindowServer says when" : "unknown, the monitor waits instead", types ? types : "no such method");
    ravyn_public_log(b);
}
#endif
#if TARGET_ALTRA
/* Mirrored displays, where a card draws the desktop on the Pi or the Altra: QuartzCore copies the picture to the second display with a hardware
 * scaler that there isn't, and stops WindowServer if the sizes differ. So it isn't told of the mirroring: `windfall-nvidia serve`
 * is, and shows the first display's frames on the second one's monitor too. */
#include "../../include/windfall_desktop.h"
extern int strncmp(const char *, const char *, size_t);
static uint32_t gFollows[WF_DESKTOP_DISPLAYS]; /* as wf_desktop has it */
static struct wf_desktop *gFollowsFile;
static uint64_t gFollowsNode;
static int gFollowsBusy;
static void malum_follows_tell(int look) {
    if (__atomic_exchange_n(&gFollowsBusy, 1, __ATOMIC_ACQUIRE)) return; /* the next frame does it */
    struct mg_stat now;
    if (look && (stat(WF_DESKTOP_PATH, &now) || now.ino != gFollowsNode)) { /* serve makes a new file each time that it starts */
        if (gFollowsFile) munmap(gFollowsFile, sizeof *gFollowsFile);
        gFollowsFile = NULL, gFollowsNode = 0;
        const int fd = open(WF_DESKTOP_PATH, 2 /* O_RDWR */, 0);
        if (fd >= 0) {
            void *m = fstat(fd, &now) ? (void *)-1 : mmap(NULL, sizeof *gFollowsFile, 3 /* PROT_READ | PROT_WRITE */, 1 /* MAP_SHARED */, fd, 0);
            close(fd);
            struct wf_desktop *const f = m == (void *)-1 ? NULL : m;
            if (f && __atomic_load_n(&f->magic, __ATOMIC_SEQ_CST) == WF_DESKTOP_MAGIC && f->version == WF_DESKTOP_VERSION) gFollowsFile = f, gFollowsNode = now.ino;
            else if (f) munmap(f, sizeof *f);
        }
    }
    for (int i = 0; gFollowsFile && i < WF_DESKTOP_DISPLAYS; i++)
        __atomic_store_n(&gFollowsFile->follows[i], __atomic_load_n(&gFollows[i], __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
    __atomic_store_n(&gFollowsBusy, 0, __ATOMIC_RELEASE);
}
/* The host's number of a display, or -1: Pectin puts it at the end of the unique ID, the Altra's display driver in the ninth byte */
static int malum_display_number(id display) {
#ifdef WINDFALL_ADDON
    static const char kId[] = "52415659-4E50-4935-4449-53504C41593";
    const char *const s = [display respondsToSelector:@selector(uniqueId)] ? [[display uniqueId] UTF8String] : NULL;
    if (!s || strncmp(s, kId, sizeof kId - 1)) return -1;
    const int n = s[sizeof kId - 1] - '0';
    return n >= 0 && n < WF_DESKTOP_DISPLAYS && !s[sizeof kId] ? n : -1;
#else
    static const char kId[] = "4D414C55-4D48-444D-4";
    const char *const s = [display respondsToSelector:@selector(uniqueId)] ? [[display uniqueId] UTF8String] : NULL;
    if (!s || strncmp(s, kId, sizeof kId - 1)) return -1;
    const char c = s[sizeof kId - 1]; /* 9, A, B, C */
    return c == '9' ? 0 : c >= 'A' && c <= 'C' ? c - 'A' + 1 : -1;
#endif
}
typedef void (*MalumCloneFn)(id, SEL, id);
typedef void (*MalumCloneOptionsFn)(id, SEL, id, id);
typedef void (*MalumClonesFn)(id, SEL);
static MalumCloneFn gOrigAddClone, gOrigRemoveClone;
static MalumCloneOptionsFn gOrigAddCloneOptions;
static MalumClonesFn gOrigRemoveClones;
typedef id (*MalumAskFn)(id, SEL);
static MalumAskFn gOrigClones, gOrigCloneMaster;
static id gCloneOf[WF_DESKTOP_DISPLAYS][2]; /* by gFollows' index: the display that follows, and the one it shows */
static int malum_unfollow(int at) {
    if (at < 0 || !__atomic_exchange_n(&gFollows[at], 0u, __ATOMIC_SEQ_CST)) return 0;
    for (int k = 0; k < 2; k++) [gCloneOf[at][k] autorelease], gCloneOf[at][k] = nil;
    char b[64];
    snprintf(b, sizeof b, "mirroring: display %d is on its own", at);
    ravyn_public_log(b);
    return 1;
}
#ifdef WINDFALL_ADDON
/* For mirroring by QuartzCore, Pectin has it copy and enlarge the pictures on the card. It then also draws a display's smaller
 * sizes into a layer first, and that isn't a framebuffer: the monitor's picture would freeze. So only while it does mirror. */
extern id dispatch_queue_create(const char *label, id attr);
extern void dispatch_async(id queue, void (^block)(void));
static int gQuartzMirrors;
static void malum_quartz_set(int on) {
    const char *(*const name)(unsigned) = (const char *(*)(unsigned))dlsym((void *)-2l, "CAGetDebugOptionEnvVariableName");
    void (*const set)(unsigned, unsigned) = (void (*)(unsigned, unsigned))dlsym((void *)-2l, "CASetDebugOption");
    static const struct { unsigned number; const char *name; } option[] = {{183, "CA_FORCE_COPY_SURFACE_GPU"}, {195, "CA_DISABLE_DISPLAY_SCALING"}};
    for (int i = 0; i < 2; i++) {
        const char *const is = name && set ? name(option[i].number) : NULL;
        if (!is || strcmp(is, option[i].name)) return ravyn_public_log("QuartzCore's settings for mirroring are unknown");
    }
    for (int i = 0; i < 2; i++) set(option[i].number, (unsigned)on);
    ravyn_public_log(on ? "mirroring: QuartzCore enlarges pictures" : "mirroring: the displays enlarge pictures");
}
/* Not at once: a setting locks every display, and QuartzCore has locked the one whose frame it commits or whose clones it changes */
static void malum_quartz_scales(int on) {
    static id queue;
    if (!queue) queue = dispatch_queue_create("org.windfall.mirroring", nil);
    gQuartzMirrors = on;
    dispatch_async(queue, ^{ malum_quartz_set(on); });
}
#endif
static int malum_follow(id self, id clone) { /* 1: done here */
    const int to = malum_display_number(self), at = malum_display_number(clone);
#ifdef WINDFALL_ADDON
    const int ours = to >= 0 && at >= 0 && to != at && (to > 1 || at > 1); /* one of them is on the card */
#else
    const int ours = to >= 0 && at >= 0 && to != at; /* all are */
#endif
    char b[96];
    snprintf(b, sizeof b, "mirroring: display %d shows display %d%s", at, to, ours ? "" : ", by QuartzCore");
    ravyn_public_log(b);
#ifdef WINDFALL_ADDON
    if (!ours && !gQuartzMirrors) malum_quartz_scales(1); /* until the next start */
#endif
    if (!ours) return 0;
    malum_unfollow(at);
    if (__atomic_load_n(&gFollows[to], __ATOMIC_SEQ_CST) == (uint32_t)at + 1u) malum_unfollow(to); /* the other way round now */
    gCloneOf[at][0] = [clone retain], gCloneOf[at][1] = [self retain];
    __atomic_store_n(&gFollows[at], (uint32_t)to + 1u, __ATOMIC_SEQ_CST);
    malum_follows_tell(1);
    return 1;
}
static void malum_add_clone(id self, SEL cmd, id clone) {
    if (!malum_follow(self, clone)) gOrigAddClone(self, cmd, clone);
}
static void malum_add_clone_options(id self, SEL cmd, id clone, id options) {
    if (!malum_follow(self, clone)) gOrigAddCloneOptions(self, cmd, clone, options);
}
static void malum_remove_clone(id self, SEL cmd, id clone) {
    if (!malum_unfollow(malum_display_number(clone))) return gOrigRemoveClone(self, cmd, clone);
    malum_follows_tell(1);
}
static void malum_remove_clones(id self, SEL cmd) {
    const int to = malum_display_number(self);
    for (int i = 0; to >= 0 && i < WF_DESKTOP_DISPLAYS; i++)
        if (__atomic_load_n(&gFollows[i], __ATOMIC_SEQ_CST) == (uint32_t)to + 1u) malum_unfollow(i);
    malum_follows_tell(1);
    gOrigRemoveClones(self, cmd);
}
/* WindowServer asks these before it takes a clone away */
static void malum_clone_asked(const char *what, int display) {
    static int n;
    if (n >= 12) return;
    n++;
    char b[80];
    snprintf(b, sizeof b, "mirroring: asked for %s of display %d", what, display);
    ravyn_public_log(b);
}
static id malum_clones(id self, SEL cmd) {
    const int to = malum_display_number(self);
    id all[WF_DESKTOP_DISPLAYS];
    NSUInteger n = 0;
    for (int i = 0; to >= 0 && i < WF_DESKTOP_DISPLAYS; i++)
        if (__atomic_load_n(&gFollows[i], __ATOMIC_SEQ_CST) == (uint32_t)to + 1u) all[n++] = gCloneOf[i][0];
    if (!n) return gOrigClones(self, cmd);
    malum_clone_asked("the clones", to);
    return [objc_getClass("NSArray") arrayWithObjects:all count:n];
}
static id malum_clone_master(id self, SEL cmd) {
    const int at = malum_display_number(self);
    if (at < 0 || !__atomic_load_n(&gFollows[at], __ATOMIC_SEQ_CST)) return gOrigCloneMaster(self, cmd);
    malum_clone_asked("the master", at);
    return gCloneOf[at][1];
}
static void malum_install_clone_hooks(void) {
    static int done;
    if (done) return;
    done = 1;
    id cls = objc_getClass("CAWindowServerDisplay");
    const struct { SEL sel; const char *types; } want[6] = {
        {@selector(addClone:), "v24@0:8@16"}, {@selector(addClone:options:), "v32@0:8@16@24"},
        {@selector(removeClone:), "v24@0:8@16"}, {@selector(removeAllClones), "v16@0:8"},
        {@selector(clones), "@16@0:8"}, {@selector(cloneMaster), "@16@0:8"}};
    void *m[6];
    int same = cls != NULL;
    for (int i = 0; same && i < 6; i++) {
        m[i] = class_getInstanceMethod(cls, want[i].sel);
        const char *const types = m[i] ? method_getTypeEncoding(m[i]) : NULL;
        same = types && !strcmp(types, want[i].types);
    }
    if (same) {
        gOrigAddClone = (MalumCloneFn)method_getImplementation(m[0]);
        gOrigAddCloneOptions = (MalumCloneOptionsFn)method_getImplementation(m[1]);
        gOrigRemoveClone = (MalumCloneFn)method_getImplementation(m[2]);
        gOrigRemoveClones = (MalumClonesFn)method_getImplementation(m[3]);
        gOrigClones = (MalumAskFn)method_getImplementation(m[4]);
        gOrigCloneMaster = (MalumAskFn)method_getImplementation(m[5]);
        method_setImplementation(m[0], (MalumIMP)malum_add_clone);
        method_setImplementation(m[1], (MalumIMP)malum_add_clone_options);
        method_setImplementation(m[2], (MalumIMP)malum_remove_clone);
        method_setImplementation(m[3], (MalumIMP)malum_remove_clones);
        method_setImplementation(m[4], (MalumIMP)malum_clones);
        method_setImplementation(m[5], (MalumIMP)malum_clone_master);
    }
    ravyn_public_log(same ? "mirroring: Windfall does it" : "mirroring: QuartzCore does it, its methods are unknown");
}
#endif
static uint32_t malum_scanout_slot(RavynV3DMTLTexture *tex) {
    static uint32_t ids[2], last;
    if (!tex->_iosurface || tex->_width < 640 || tex->_height < 480 ||
        (uint64_t)tex->_width * tex->_height * 4u > (32u << 20)) /* the renderer's buffers are at most this large */
        return 0;
#ifdef MALUM_STOCK_MAC
    return malum_mac_screen(tex);
#endif
    static int test = -1; /* desktop.sh try: the one screen there is */
    if (test < 0) test = getenv("WINDFALL_DESKTOP_TEST") != NULL;
    /* A virtual display's framebuffers are half-float, and no other screen-sized target is. A real display's (Pectin
     * reports one to WindowServer) are BGRA8, as backdrops are: those go by name. */
    if (!test && tex->_pixelFormat != 115u && (tex->_pixelFormat != 80u || !malum_is_framebuffer(tex->_iosurface))) return 0;
    /* a display mode this small is rare, and half-float layers of the size are not */
    if (tex->_pixelFormat == 115u && (tex->_width < 1024 || tex->_height < 700) && !malum_is_framebuffer(tex->_iosurface)) return 0;
    const uint32_t sid = IOSurfaceGetID(tex->_iosurface);
    uint32_t s;
    if (ids[0] == sid) {
        s = 0;
    } else if (ids[1] == sid) {
        s = 1;
    } else { /* a new framebuffer replaces the one not presented last */
        s = !ids[0] ? 0 : !ids[1] ? 1 : last ^ 1u;
        ids[s] = sid;
        static uint32_t known[16], next; /* several displays have more than two framebuffers, which take turns here */
        int seen = 0;
        for (int i = 0; i < 16; i++) seen |= known[i] == sid;
        if (!seen) known[next++ % 16u] = sid;
        char b[96];
        snprintf(b, sizeof b, "scanout slot %u: surface %u, %lux%lu", s, sid, (unsigned long)tex->_width,
                 (unsigned long)tex->_height);
        if (!seen) ravyn_public_log(b);
        gScanoutTag[s] = ~0u;
        gScanoutCopied[s] = 0;
    }
    last = s;
    return s + 1;
}
#endif

static int malum_gpu_present(RavynV3DMTLTexture *tex, uint32_t epoch) {
    malum_gpu_lock();
    if (!malum_gpu_ready() || !epoch || epoch != gGpuEpoch || tex->_gpuRT != epoch) {
        malum_gpu_unlock();
        return 0;
    }
    int ok = 0;
    struct mg_present p;
    memset(&p, 0, sizeof p);
    p.id = malum_gpu_id(tex);
    p.w = (uint32_t)tex->_width;
    p.h = (uint32_t)tex->_height;
    struct mg_reply r;
#if TARGET_ALTRA
    p.slot = malum_scanout_slot(tex);
    p.surface = tex->_iosurface ? IOSurfaceGetID(tex->_iosurface) : 0;
    static uint32_t presents;
#ifdef WINDFALL_ADDON
    if (!presents && !gQuartzMirrors) malum_quartz_scales(0); /* Pectin has changed it since it made the device */
#endif
    if (presents++ % 32u == 0) malum_follows_tell(1);
#ifndef WINDFALL_ADDON
    if (p.slot) { /* the Altra's display driver tells Windfall which surface it swapped in, and can't ask for its ID */
        char number[12];
        snprintf(number, sizeof number, "%u", p.surface);
        IOSurfaceSetValue(tex->_iosurface, (void *)[NSString stringWithUTF8String:"MalumSurfaceID"], (void *)[NSString stringWithUTF8String:number]);
    }
#endif
    static uint64_t tWait, tCopy, tGap, tLast; /* microseconds over the last 20 presents */
    uint64_t t0 = malum_gpu_now() / 1000u;
#endif
    if (gGpuFd >= 0 && malum_gpu_msg(MG_PRESENT, &p, sizeof p, NULL, 0) == 0 && malum_gpu_reply(&r) == 0 &&
        r.status == 0) {
#if TARGET_ALTRA
        malum_scanout_tag(tex, p.slot, r.slot, r.w != 0);
        /* a draw refused: perhaps for want of a texture that is not there after all, so all are sent again */
        gKept.now += r.refused ? KEPT_FRAMES + 1u : 1u;
        malum_gpu_keep_less(0);
#ifdef MALUM_STOCK_MAC
        __atomic_store_n(&gPresented, p.surface, __ATOMIC_RELAXED);
        if (p.slot) {
            __atomic_store_n(&gWholeSize, (uint64_t)p.w << 32 | p.h, __ATOMIC_SEQ_CST);
            __atomic_store_n(&gWholeDue, p.surface, __ATOMIC_SEQ_CST);
        }
#endif
#endif
        size_t bpp = (tex->_pixelFormat == 115u || tex->_pixelFormat == 113u) ? 8 : 4;
        uint32_t x1 = r.x + r.w, y1 = r.y + r.h;
        if (x1 > tex->_width) x1 = (uint32_t)tex->_width;
        if (y1 > tex->_height) y1 = (uint32_t)tex->_height;
#if TARGET_ALTRA
        uint64_t t1 = malum_gpu_now() / 1000u;
        if (tex->_contents && r.x < x1 && (size_t)x1 * bpp <= MG_FB_STRIDE &&
            (size_t)(y1 - 1) * tex->_pitch + (size_t)x1 * bpp <= tex->_bytesLen) {
            /* a full half-float screen is 16 MB: one core copies it in several ms, bands of rows on many cores in one */
            uint8_t *dst = (uint8_t *)tex->_contents;
            size_t pitch = tex->_pitch, off = (size_t)r.x * bpp, n = (size_t)(x1 - r.x) * bpp;
            uint32_t y0 = r.y, rows = y1 - r.y, band = 64u;
            /* 550/551: alpha is in a plane of its own, which the renderer doesn't send. A display's hardware blends with it: a Mac's
             * 4K monitor stayed black but for the pointer. A display's picture is opaque, any other's texels where they were drawn */
            uint8_t *alpha = (tex->_pixelFormat == 550u || tex->_pixelFormat == 551u) && y1 <= tex->_height &&
                                     (size_t)(y1 - 1) * tex->_alphaPitch + x1 <= tex->_alphaLen ? (uint8_t *)tex->_alphaContents : NULL;
            const size_t alphaPitch = tex->_alphaPitch;
            const uint32_t ax0 = r.x, ax1 = x1;
            const int opaque = alpha && malum_is_framebuffer(tex->_iosurface);
            dispatch_apply((rows + band - 1u) / band, NULL, ^(size_t k) { /* NULL: DISPATCH_APPLY_AUTO */
                uint32_t a = y0 + (uint32_t)k * band, b = a + band < y1 ? a + band : y1;
                for (uint32_t y = a; y < b; y++)
                    memcpy(dst + (size_t)y * pitch + off, gGpuFb + (size_t)y * MG_FB_STRIDE + off, n);
                for (uint32_t y = a; alpha && y < b; y++) {
                    uint8_t *to = alpha + (size_t)y * alphaPitch;
                    const uint32_t *px = (const uint32_t *)(gGpuFb + (size_t)y * MG_FB_STRIDE);
                    if (opaque) memset(to + ax0, 0xff, ax1 - ax0);
                    else for (uint32_t x = ax0; x < ax1; x++) to[x] = px[x] ? 0xff : 0;
                }
            });
        }
        uint64_t t2 = malum_gpu_now() / 1000u;
        tWait += t1 - t0;
        tCopy += t2 - t1;
        if (tLast) tGap += t0 - tLast;
        tLast = t2;
#else
        if (tex->_contents && r.x < x1 && (size_t)x1 * bpp <= MG_FB_STRIDE &&
            (size_t)(y1 - 1) * tex->_pitch + (size_t)x1 * bpp <= tex->_bytesLen)
            for (uint32_t y = r.y; y < y1; y++)
                memcpy((uint8_t *)tex->_contents + (size_t)y * tex->_pitch + (size_t)r.x * bpp,
                       gGpuFb + (size_t)y * MG_FB_STRIDE + (size_t)r.x * bpp, (size_t)(x1 - r.x) * bpp);
#endif
        ok = 1;
        if (((++gGpuStat[2]) % 20) == 1) {
#if TARGET_ALTRA
            char b[420];
            /* wait: the renderer finishing the frame; copy: into the drawable; gap: WindowServer between presents */
            snprintf(b, sizeof b, "gpu present #%u rect %u,%u %ux%u draws %u ok %u refused %u texsent %u; avg us wait %llu copy %llu gap %llu; texture checks %u, %llu KiB, %llu us, largest %ux%u format %u; found %u; surface %u, %ux%u format %lu",
                     gGpuStat[2], r.x, r.y, r.w, r.h, r.draws, r.drawn, r.refused, gGpuStat[0],
                     (unsigned long long)tWait / 20u, (unsigned long long)tCopy / 20u, (unsigned long long)tGap / 20u,
                     gHashN / 20u, (unsigned long long)gHashBytes / 20480u, (unsigned long long)gHashNs / 20000u, gHashBig[0],
                     gHashBig[1], gHashBig[2], gKeptFound / 20u, p.surface, p.w, p.h, (unsigned long)tex->_pixelFormat);
            tWait = tCopy = tGap = 0;
            gHashN = gKeptFound = 0, gHashBytes = gHashNs = 0, gHashBig[0] = gHashBig[1] = 0;
#else
            char b[160];
            snprintf(b, sizeof b, "gpu present #%u rect %u,%u %ux%u draws %u ok %u refused %u texsent %u",
                     gGpuStat[2], r.x, r.y, r.w, r.h, r.draws, r.drawn, r.refused, gGpuStat[0]);
#endif
            ravyn_public_log(b);
        }
    } else {
        ravyn_public_log("gpu present failed; falling back");
    }
    malum_gpu_unlock();
    return ok;
}
/* ---- end GPU daemon client ---- */

- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount {
    [self drawPrimitives:primType vertexStart:vstart vertexCount:vcount instanceCount:1];
}
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount instanceCount:(NSUInteger)icount {
    if (malum_gpu_draw(self, primType, vstart, vcount, 0, 0, nil, 0, icount, 0)) return;
    [self _ravynComposite2D:NO count:vcount];
}
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount instanceCount:(NSUInteger)icount baseInstance:(NSUInteger)bi {
    (void)bi;
    [self drawPrimitives:primType vertexStart:vstart vertexCount:vcount instanceCount:icount];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt indexCount:(NSUInteger)ic indexType:(NSUInteger)it indexBuffer:(id)ib indexBufferOffset:(NSUInteger)ibo {
    (void)pt;
    if (malum_gpu_draw(self, pt, 0, ic, 1, it,
                       (ib && ravyn_is_cls(ib, "RavynV3DMTLBuffer") ? (RavynV3DMTLBuffer *)ib : nil), ibo, 1,
                       0))
        return;
    [self _ravynComposite2D:YES count:ic];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt indexCount:(NSUInteger)ic indexType:(NSUInteger)it indexBuffer:(id)ib indexBufferOffset:(NSUInteger)ibo instanceCount:(NSUInteger)inst {
    (void)inst;
    if (malum_gpu_draw(self, pt, 0, ic, 1, it,
                       (ib && ravyn_is_cls(ib, "RavynV3DMTLBuffer") ? (RavynV3DMTLBuffer *)ib : nil), ibo,
                       inst, 0))
        return;
    [self _ravynComposite2D:YES count:ic];
}
- (void)drawIndexedPrimitives:(NSUInteger)pt indexCount:(NSUInteger)ic indexType:(NSUInteger)it indexBuffer:(id)ib indexBufferOffset:(NSUInteger)ibo instanceCount:(NSUInteger)inst baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    (void)inst; (void)bv; (void)bi;
    if (malum_gpu_draw(self, pt, 0, ic, 1, it,
                       (ib && ravyn_is_cls(ib, "RavynV3DMTLBuffer") ? (RavynV3DMTLBuffer *)ib : nil), ibo,
                       inst, (long)bv))
        return;
    [self _ravynComposite2D:YES count:ic];
}
- (void)setLabel:(NSString *)lbl { (void)lbl; }
- (NSString *)label { return nil; }
#if TARGET_ALTRA
static void malum_multi_log(const char *what, NSUInteger c) {
    static uint32_t n;
    char b[80];
    if (c < 2 || __sync_add_and_fetch(&n, 1) > 20) return;
    snprintf(b, sizeof b, "%s count %lu: only the first is used", what, (unsigned long)c);
    ravyn_public_log(b);
}
#else
#define malum_multi_log(what, c) ((void)0)
#endif
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)c { malum_multi_log("scissors", c); if (r && c) { _scissor = r[0]; _hasScissor = YES; } }
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)c { malum_multi_log("viewports", c); if (v && c) { _vp = v[0]; _hasVp = YES; } }
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a { (void)r; (void)g; (void)b; (void)a; }
- (void)setDepthBias:(float)db slopeScale:(float)ss clamp:(float)cl { (void)db; (void)ss; (void)cl; }
- (void)setTriangleFillMode:(NSUInteger)m { (void)m; }
- (void)setDepthClipMode:(NSUInteger)m { (void)m; }
- (void)setStencilReferenceValue:(uint32_t)v { (void)v; }
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b { (void)f; (void)b; }
- (void)setVertexBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i) [self setVertexBuffer:(b ? b[i] : nil) offset:(o ? o[i] : 0) atIndex:r.location + i];
}
- (void)setFragmentBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i) [self setFragmentBuffer:(b ? b[i] : nil) offset:(o ? o[i] : 0) atIndex:r.location + i];
}
- (void)setFragmentTextures:(const id *)t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i) [self setFragmentTexture:(t ? t[i] : nil) atIndex:r.location + i];
}
#if TARGET_ALTRA
- (void)setFragmentSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i) [self setFragmentSamplerState:(s ? s[i] : nil) atIndex:r.location + i];
}
#else
- (void)setFragmentSamplerStates:(const id *)s withRange:(NSRange)r { (void)s; (void)r; }
#endif
- (void)setVertexTexture:(id)t atIndex:(NSUInteger)idx {
    if (idx < 16) ravyn_assign_retained((id *)&_vertTex[idx], t, "RavynV3DMTLTexture");
}
- (void)setVertexTextures:(const id *)t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i) [self setVertexTexture:(t ? t[i] : nil) atIndex:r.location + i];
}
- (void)setVertexSamplerState:(id)s atIndex:(NSUInteger)idx { (void)s; (void)idx; }
- (void)setVertexSamplerStates:(const id *)s withRange:(NSRange)r { (void)s; (void)r; }
- (void)_recordUsedResource:(id)res {
    if (!res || _usedTexCount >= 32) return;
    if (ravyn_is_cls(res, "RavynV3DMTLTexture")) {
        RavynV3DMTLTexture *t = (RavynV3DMTLTexture *)res;
        for (int i = 0; i < _usedTexCount; ++i) if (_usedTex[i] == t) return;
        _usedTex[_usedTexCount++] = [t retain];
    }
}
- (void)useResource:(id)res usage:(NSUInteger)u { (void)u; [self _recordUsedResource:res]; }
- (void)useResource:(id)res usage:(NSUInteger)u stages:(NSUInteger)st { (void)u; (void)st; [self _recordUsedResource:res]; }
- (void)useResources:(const id *)res count:(NSUInteger)c usage:(NSUInteger)u {
    (void)u;
    if (!res) return;
    for (NSUInteger i = 0; i < c; ++i) [self _recordUsedResource:res[i]];
}
- (void)useResources:(const id *)res count:(NSUInteger)c usage:(NSUInteger)u stages:(NSUInteger)st {
    (void)u; (void)st;
    if (!res) return;
    for (NSUInteger i = 0; i < c; ++i) [self _recordUsedResource:res[i]];
}
- (void)useHeap:(id)h { (void)h; }
- (void)useHeap:(id)h stages:(NSUInteger)st { (void)h; (void)st; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (void)endEncoding {
    RAVYN_TRACE("endEnc tex=%p", _colorTex);
    if (_colorTex && !_gpuEpoch) malum_wrote(_colorTex); /* the CPU drew it */
}
@end

@implementation RavynV3DMTLCommandBuffer
RAVYN_RESOLVE_FALLBACK
- (void)dealloc {
    malum_blocks_drain(&_scheduled, nil);
    malum_blocks_drain(&_completed, nil);
    if (_label) [_label release];
    if (_presentTex) { [_presentTex release]; _presentTex = nil; }
    if (_userDict) { [_userDict release]; _userDict = nil; }
    [super dealloc];
}
- (id)userDictionary {
    if (!_userDict) {
        id cls = objc_getClass("NSMutableDictionary");
        if (cls) _userDict = [[cls alloc] init];
    }
    return _userDict;
}
- (NSUInteger)errorOptions { return 0; }
- (void)setErrorOptions:(NSUInteger)o { (void)o; }
- (id)blitCommandEncoder {
    RAVYN_TRACE("blitEnc");
    RavynV3DMTLBlitCommandEncoder *e = [[RavynV3DMTLBlitCommandEncoder alloc] init];
    e->_cb = self;
    return [e autorelease];
}
- (id)blitCommandEncoderWithDescriptor:(id)desc { (void)desc; return [self blitCommandEncoder]; }
- (id)computeCommandEncoder {
    RavynV3DMTLComputeCommandEncoder *e = [[RavynV3DMTLComputeCommandEncoder alloc] init];
    e->_cb = self;
    return [e autorelease];
}
- (id)computeCommandEncoderWithDescriptor:(id)desc { (void)desc; return [self computeCommandEncoder]; }
- (id)computeCommandEncoderWithDispatchType:(NSUInteger)dt { (void)dt; return [self computeCommandEncoder]; }
static int gRavynCommitLog = 0;

- (id)renderCommandEncoderWithDescriptor:(id)desc {
    RavynV3DMTLRenderCommandEncoder *e = [[RavynV3DMTLRenderCommandEncoder alloc] init];
    e->_cb = self;
    if (desc && [desc respondsToSelector:@selector(colorAttachments)]) {
        id atts = [desc colorAttachments];
        id att0 = atts ? [atts objectAtIndexedSubscript:0] : nil;
        if (att0 && [att0 respondsToSelector:@selector(texture)]) {
            id rawTex = [att0 texture];
            ravyn_assign_retained((id *)&e->_colorTex, rawTex, "RavynV3DMTLTexture");
            RavynV3DMTLTexture *tex = e->_colorTex;
            {
                NSUInteger la_ = [att0 respondsToSelector:@selector(loadAction)] ? [att0 loadAction] : 2;
                MTLClearColor cc_ = [att0 respondsToSelector:@selector(clearColor)]
                                        ? [att0 clearColor]
                                        : (MTLClearColor){0, 0, 0, 0};
                if (gRavynIsWS)
                    e->_gpuEpoch = malum_gpu_pass(tex, la_, cc_.red, cc_.green, cc_.blue, cc_.alpha);
            }
            if (tex && tex->_iosurface && tex->_width >= 640 && tex->_height >= 400 &&
                (ravyn_bpp(tex->_pixelFormat) == 4 || ravyn_bpp(tex->_pixelFormat) == 8)) {
                if (_presentTex) [_presentTex release];
                _presentTex = [tex retain];
                _gpuPresentEpoch = e->_gpuEpoch;
            }
            if (gRavynIsWS && tex && tex->_width == 128 && tex->_height == 128 && tex->_pixelFormat == 115u) {
                NSUInteger la = [att0 respondsToSelector:@selector(loadAction)] ? [att0 loadAction] : 2;
                MTLClearColor cc = [att0 respondsToSelector:@selector(clearColor)] ? [att0 clearColor] : (MTLClearColor){0,0,0,0};
                RAVYN_P115_LOG("renderEnc tex=%p load=%lu cc=(%d,%d,%d,%d)",
                               tex, (unsigned long)la, (int)(cc.red*100), (int)(cc.green*100), (int)(cc.blue*100), (int)(cc.alpha*100));
            }
            RAVYN_TRACE("renderEnc tex=%p %lux%lu pf=%lu p=%lu len=%lu io=%p",
                        tex, tex ? (unsigned long)tex->_width : 0UL, tex ? (unsigned long)tex->_height : 0UL,
                        tex ? (unsigned long)tex->_pixelFormat : 0UL, tex ? (unsigned long)tex->_pitch : 0UL,
                        tex ? (unsigned long)tex->_bytesLen : 0UL, tex ? tex->_iosurface : NULL);
            if (tex && tex->_contents && tex->_pitch && tex->_bytesLen) {
                tex->_srcKind |= 8;
                NSUInteger loadAct = [att0 respondsToSelector:@selector(loadAction)] ? [att0 loadAction] : 2;
                MTLClearColor cc = [att0 respondsToSelector:@selector(clearColor)] ? [att0 clearColor] : (MTLClearColor){0.05, 0.08, 0.16, 1.0};
                uint32_t bgra = ((uint32_t)(clamp01((float)cc.alpha) * 255.0f) << 24) |
                                ((uint32_t)(clamp01((float)cc.red)   * 255.0f) << 16) |
                                ((uint32_t)(clamp01((float)cc.green) * 255.0f) << 8)  |
                                ((uint32_t)(clamp01((float)cc.blue)  * 255.0f));
                NSUInteger bpp = ravyn_bpp(tex->_pixelFormat);
                if (!e->_gpuEpoch && loadAct == 2 /* MTLLoadActionClear */) {
                    RAVYN_TRACE("renderEnc clear bpp=%lu bgra=0x%x", (unsigned long)bpp, bgra);
                    RAVYN_DW_TRACE("renderEnc clear %lux%lu(p%lu,io=%p) bgra=0x%08x",
                                   (unsigned long)tex->_width, (unsigned long)tex->_height,
                                   (unsigned long)tex->_pixelFormat, tex->_iosurface, bgra);
                    if (bpp == 4 || bpp == 8) {
                        ravyn_fill_rect_bgra(tex, 0, 0, tex->_width, tex->_height, bgra, NO);
                    } else {
                        NSUInteger clen = tex->_height * tex->_pitch;
                        if (clen > tex->_bytesLen) clen = tex->_bytesLen;
                        memset(tex->_contents, 0, clen);
                    }
                    RAVYN_TRACE("renderEnc clear OK");
                }
            }
        }
    }
    return [e autorelease];
}
- (void)enqueue { RAVYN_TRACE("cb enqueue"); if (_status < 1) _status = 1; }
- (void)addScheduledHandler:(void (^)(id))block {
    RAVYN_TRACE("cb addSched blk=%p st=%lu", block, (unsigned long)_status);
    if (!block) return;
    if (_status >= 3) { ravyn_invoke_block1((id)block, self); return; }
    malum_blocks_add(&_scheduled, (id)block);
}
- (void)addCompletedHandler:(void (^)(id))block {
    RAVYN_TRACE("cb addDone blk=%p st=%lu", block, (unsigned long)_status);
    if (!block) return;
    if (_status >= 4) { ravyn_invoke_block1((id)block, self); return; }
    malum_blocks_add(&_completed, (id)block);
}
- (void)addCommittedHandler:(void (^)(id))block { [self addCompletedHandler:block]; }
/* Swift's `await scheduled()` and `await completed()` */
- (void)__waitUntilScheduledAsync:(void (^)(id))block { [self addScheduledHandler:block]; }
- (void)__waitUntilCompletedAsync:(void (^)(id))block { [self addCompletedHandler:block]; }
- (void)encodeSignalEvent:(id)ev value:(uint64_t)val {
    RAVYN_TRACE("cb sigEv ev=%p val=%llu", ev, (unsigned long long)val);
    if (ev && strcmp(object_getClassName(ev), "RavynV3DMTLEvent") == 0) {
        ((RavynV3DMTLEvent *)ev)->_signaledValue = val;
    }
}
- (void)encodeWaitForEvent:(id)ev value:(uint64_t)val { RAVYN_TRACE("cb waitEv ev=%p val=%llu", ev, (unsigned long long)val); }
- (void)presentDrawable:(id)drawable { RAVYN_TRACE("cb present d=%p", drawable); }
- (void)presentDrawable:(id)drawable atTime:(double)t { (void)drawable; (void)t; }
- (void)presentDrawable:(id)drawable afterMinimumDuration:(double)d { (void)drawable; (void)d; }
- (void)commitAndWaitUntilSubmitted { [self commit]; }
- (void)commit {
    [self retain];
    malum_gpu_check_again(&gGpuCheckCb);
    malum_gpu_check_again(&gGpuCheckPass);
    int logIdx = (gRavynCommitLog < 8) ? ++gRavynCommitLog : 0;
    if (logIdx) {
        char tmp[128];
        snprintf(tmp, sizeof(tmp), "commit #%d start sched=%d done=%d", logIdx, _scheduled.n, _completed.n);
        ravyn_public_log(tmp);
    }
    /* No framebuffer of our own: the display driver scans out the texture, so the daemon's pixels must land there. */
    if (gRavynIsWS && _presentTex) {
        malum_gpu_present(_presentTex, _gpuPresentEpoch);
        /* a new unlock seed tells the display driver this surface has a new frame; it skips swaps of an unchanged one */
        if (_presentTex->_iosurface && _presentTex->_ioLockOpts == 0u) {
            IOSurfaceUnlock(_presentTex->_iosurface, 0u, NULL);
            IOSurfaceLock(_presentTex->_iosurface, 0u, NULL);
        }
    }
    _status = 3;
    malum_blocks_drain(&_scheduled, self);
    _status = 4;
    malum_blocks_drain(&_completed, self);
    if (logIdx) {
        char tmp[96];
        snprintf(tmp, sizeof(tmp), "commit #%d OK", logIdx);
        ravyn_public_log(tmp);
    }
    [self release];
}
- (void)waitUntilScheduled { }
- (void)waitUntilCompleted { }
- (NSUInteger)status { return _status; }
- (NSUInteger)protectionOptions { return 0; }
- (void)setProtectionOptions:(NSUInteger)o { (void)o; } /* set on every one: too often for the fallback */
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (double)kernelStartTime { return 0.0; }
- (double)kernelEndTime { return 0.0; }
- (double)GPUStartTime { return 0.0; }
- (double)GPUEndTime { return 0.0; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLCommandBuffer") == 0 || strcmp(pn, "MTLCommandBufferSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (id)commandQueue { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (NSError *)error { return nil; }
@end

@implementation RavynV3DMTLCommandQueue
RAVYN_RESOLVE_FALLBACK
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)commandBuffer {
    malum_gpu_check_again(&gGpuCheckCb);
    malum_gpu_check_again(&gGpuCheckPass);
    RavynV3DMTLCommandBuffer *cb = [[RavynV3DMTLCommandBuffer alloc] init];
    cb->_device = _device; cb->_queue = self; cb->_status = 0;
    return [cb autorelease];
}
- (id)commandBufferWithDescriptor:(id)desc { (void)desc; return [self commandBuffer]; }
- (id)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (BOOL)setGPUPriority:(NSUInteger)p { (void)p; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)p offset:(unsigned short)off { (void)p; (void)off; return YES; }
- (NSUInteger)getGPUPriority { return 2; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p { (void)p; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p offset:(unsigned short)off { (void)p; (void)off; return YES; }
- (NSUInteger)getBackgroundGPUPriority { return 2; }
- (void)setSubmissionQueue:(id)q { (void)q; }
- (void)setCompletionQueue:(id)q { (void)q; }
- (void)setSkipRender:(BOOL)s { (void)s; }
- (BOOL)skipRender { return NO; }
- (void)finish { }
- (NSUInteger)maxCommandBufferCount { return 64; }
- (id)device { return _device; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLCommandQueue") == 0 || strcmp(pn, "MTLCommandQueueSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

#if TARGET_ALTRA
#include "MalumAppMetal.m"
#endif

@implementation RavynV3DMTLDevice
RAVYN_RESOLVE_FALLBACK
- (instancetype)initWithAcceleratorPort:(mach_port_t)port { return [self initWithAcceleratorPort:port options:0]; }
- (instancetype)initWithAcceleratorPort:(mach_port_t)port options:(uint64_t)opts {
    (void)opts;
    const char *prog = getprogname();
    if (prog && strcmp(prog, "WindowServer") == 0) {
        if (getenv("RAVYN_NO_METAL_WS")) { return nil; }
        gRavynIsWS = 1;
        malum_install_fc_hooks();
#ifdef MALUM_STOCK_MAC
        malum_install_finish_hook();
#endif
#if TARGET_ALTRA
        malum_install_clone_hooks();
#endif
#if TARGET_ALTRA
    } else {
        return malum_app_device(port);
    }
#else
    } else if (!getenv("RAVYN_METAL_APP") && !getenv("MALUM_METAL_APP")) {
        /* Let client apps use macOS's native CPU CoreGraphics / CoreImage software renderers!
         * Do NOT call [self release] before [super init], as -[_MTLDevice dealloc] calls dispatch_release() on NULL ivars. */
        return nil;
    }
#endif
    self = [super init];
    if (!self) return nil;
    gDev.accelPort = port;
    IORegistryEntryGetRegistryEntryID(port, &gDev.registryID);
    return self;
}
- (void)_setAcceleratorService:(id)svc { gDev.accelService = svc; }
- (id)_acceleratorService { return gDev.accelService; }
- (mach_port_t)acceleratorPort { return gDev.accelPort; }
- (void)_purgeDevice { }
- (NSUInteger)featureProfile { return 10001; }
- (void)initFeatureQueries { }
- (id)architecture {
    static RavynV3DMTLArchitecture *sArch = nil;
    if (!sArch) sArch = [[RavynV3DMTLArchitecture alloc] init];
    return sArch;
}
- (NSString *)vendorName { return [NSString stringWithUTF8String:"Broadcom"]; }
- (NSString *)familyName { return [NSString stringWithUTF8String:"VideoCore VII"]; }
- (NSString *)productName { return [NSString stringWithUTF8String:"Broadcom VideoCore VII (V3D 7.1.7)"]; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return YES; }
- (NSUInteger)readWriteTextureSupport { return 1; }
- (NSUInteger)argumentBuffersSupport { return 1; }
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (NSUInteger)maxArgumentBufferSamplerCount { return 96; }
- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
- (BOOL)areBarycentricCoordsSupported { return NO; }
- (BOOL)isBCTextureCompressionSupported { return NO; }
- (NSUInteger)location { return 0; }
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 0; }
- (uint64_t)peerGroupID { return 0; }
- (uint32_t)peerCount { return 0; }
- (uint32_t)peerIndex { return 0; }
- (id)counterSets { return nil; }
- (BOOL)supportsCounterSampling:(NSUInteger)pt { (void)pt; return NO; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsNonUniformThreadgroupSize { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return NO; }
- (BOOL)supportsPullModelInterpolation { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)supportsFunctionPointers { return NO; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (void)dealloc { [super dealloc]; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLDevice") == 0 || strcmp(pn, "MTLDeviceSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)name { return [NSString stringWithUTF8String:"Broadcom VideoCore VII (V3D 7.1.7)"]; }
- (uint64_t)registryID { return gDev.registryID ? gDev.registryID : 0x27127107ULL; }
- (BOOL)hasUnifiedMemory { return YES; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (uint64_t)recommendedMaxWorkingSetSize { return 4ULL * 1024ULL * 1024ULL * 1024ULL; }
- (NSUInteger)maxBufferLength { return 256UL * 1024UL * 1024UL; }
- (NSUInteger)currentAllocatedSize { return (NSUInteger)gDev.allocatedBytes; }
- (MTLSize)maxThreadsPerThreadgroup { MTLSize s = {1024, 1024, 1024}; return s; }
- (BOOL)supportsFamily:(NSInteger)family {
    if (family >= 1001 && family <= 1004) return YES; /* Apple1 .. Apple4 */
    if (family >= 2001 && family <= 2002) return YES; /* Mac1 .. Mac2 */
    if (family >= 3001 && family <= 3003) return YES; /* Common1 .. Common3 */
    return NO;
}
- (BOOL)supportsFeatureSet:(NSUInteger)fs { (void)fs; return YES; }
- (BOOL)supportsTextureSampleCount:(NSUInteger)count { return count == 1 || count == 4; }
- (id)newCommandQueue { return [self newCommandQueueWithMaxCommandBufferCount:64]; }
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCount {
    (void)maxCount;
    RavynV3DMTLCommandQueue *q = [[RavynV3DMTLCommandQueue alloc] init];
    q->_device = self;
    return q;
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options {
    (void)options;
    return [[RavynV3DMTLBuffer alloc] initWithDevice:self length:length];
}
- (id)newBufferWithBytes:(const void *)ptr length:(NSUInteger)length options:(NSUInteger)options {
    RavynV3DMTLBuffer *b = [self newBufferWithLength:length options:options];
    if (b && ptr && length) {
        memcpy(b->_contents, ptr, length);
        NSRange r = {0, length}; [b didModifyRange:r];
    }
    return b;
}
- (id)newBufferWithBytesNoCopy:(void *)ptr length:(NSUInteger)length options:(NSUInteger)options deallocator:(id)dealloc {
    (void)options;
    if (!ptr || !length) return [self newBufferWithLength:(length ? length : 4096) options:options];
    return [[RavynV3DMTLBuffer alloc] initNoCopyWithDevice:self bytes:ptr length:length deallocator:dealloc];
}
- (id)newTextureWithDescriptor:(id)desc {
    NSUInteger w = 256, h = 256, pf = 80;
    if (desc) { w = [desc width]; h = [desc height]; pf = [desc pixelFormat]; }
    if (!w) w = 1; if (!h) h = 1;
    NSUInteger bpp = ravyn_bpp(pf);
    NSUInteger pitch = ((w * bpp) + 63) & ~63UL;
    NSUInteger bytes = pitch * h;
    RAVYN_TRACE("newTex %lux%lu pf=%lu bpp=%lu", (unsigned long)w, (unsigned long)h, (unsigned long)pf, (unsigned long)bpp);
    RavynV3DMTLTexture *tex = [[RavynV3DMTLTexture alloc] init];
    tex->_device = self;
    tex->_width = w; tex->_height = h; tex->_pitch = pitch; tex->_pixelFormat = pf; tex->_bytesLen = bytes;
#if TARGET_ALTRA
    NSUInteger full = 1;
    while ((w | h) >> full) full++;
    tex->_mips = (uint32_t)[desc mipmapLevelCount];
    if (tex->_mips > full) tex->_mips = (uint32_t)full;
    if (tex->_mips > MG_LEVELS) tex->_mips = MG_LEVELS;
#endif
    tex->_contents = calloc(1, bytes ? bytes : 4096);
    if (!tex->_contents) { [tex release]; return nil; }
    ravyn_tex_register(tex);
    return tex;
}
- (id)newTextureWithDescriptor:(id)desc iosurface:(void *)iosurface plane:(NSUInteger)plane {
    (void)plane;
    if (!iosurface) return [self newTextureWithDescriptor:desc];
    uint32_t sid = IOSurfaceGetID(iosurface);
    /* Direct zero-copy userspace IOSurface mapping (plus lazy V3D MMU import via Selector 8
     * in ravyn_tex_ensure_gpu_va) so both CPU and VideoCore VII share physical RAM zero-copy! */
    CFRetain(iosurface);
#if TARGET_ALTRA
    if (malum_surface_tiled(iosurface)) {
        const int one = plane < IOSurfaceGetPlaneCount(iosurface);
        RavynV3DMTLTexture *tiled = [[RavynV3DMTLTexture alloc] init];
        tiled->_device = self;
        tiled->_iosurface = iosurface;
        tiled->_tiled = 1;
        tiled->_ioLockOpts = 1u; /* nothing here writes it */
        tiled->_srcKind |= 16;
        tiled->_pixelFormat = desc ? [desc pixelFormat] : 80;
        tiled->_width = one ? IOSurfaceGetWidthOfPlane(iosurface, plane) : IOSurfaceGetWidth(iosurface);
        tiled->_height = one ? IOSurfaceGetHeightOfPlane(iosurface, plane) : IOSurfaceGetHeight(iosurface);
        ravyn_tex_register(tiled);
        return tiled;
    }
#endif
    uint32_t lockOpts = 0u;
    kern_return_t lkr = IOSurfaceLock(iosurface, 0u, NULL);
    if (lkr != KERN_SUCCESS) {
        lockOpts = 1u; /* kIOSurfaceLockReadOnly */
        lkr = IOSurfaceLock(iosurface, lockOpts, NULL);
    }
    if (lkr != KERN_SUCCESS) {
        CFRelease(iosurface);
        return [self newTextureWithDescriptor:desc];
    }
    size_t pCnt = IOSurfaceGetPlaneCount(iosurface);
    void *base = NULL;
    size_t sw = 0, sh = 0, sp = 0;
    size_t slen = IOSurfaceGetAllocSize(iosurface);
    if (pCnt > 0 && plane < pCnt) {
        base = IOSurfaceGetBaseAddressOfPlane(iosurface, plane);
        sw = IOSurfaceGetWidthOfPlane(iosurface, plane);
        sh = IOSurfaceGetHeightOfPlane(iosurface, plane);
        sp = IOSurfaceGetBytesPerRowOfPlane(iosurface, plane);
    } else {
        base = IOSurfaceGetBaseAddress(iosurface);
        sw = IOSurfaceGetWidth(iosurface);
        sh = IOSurfaceGetHeight(iosurface);
        sp = IOSurfaceGetBytesPerRow(iosurface);
    }
    if (!base || !sw || !sh) {
        IOSurfaceUnlock(iosurface, lockOpts, NULL);
        CFRelease(iosurface);
        return [self newTextureWithDescriptor:desc];
    }
    RavynV3DMTLTexture *tex = [[RavynV3DMTLTexture alloc] init];
    tex->_device = self;
    tex->_iosurface = iosurface;
    tex->_ioLockOpts = lockOpts;
    tex->_contents = base;
    tex->_srcKind |= 16;
    tex->_pixelFormat = desc ? [desc pixelFormat] : 80;
    NSUInteger bpp = ravyn_bpp(tex->_pixelFormat);
    tex->_width = sw; tex->_height = sh; tex->_pitch = sp ? sp : sw * bpp;
    tex->_bytesLen = (pCnt > 1) ? (tex->_pitch * sh) : (slen ? slen : tex->_pitch * sh);
    /* Map real Plane-1 8-bit alpha channel for 2-plane RGB10A8_2P_XR10 (pf=550/551) IOSurfaces */
    if (pCnt >= 2 && plane == 0 && (tex->_pixelFormat == 550u || tex->_pixelFormat == 551u)) {
        void *aBase = IOSurfaceGetBaseAddressOfPlane(iosurface, 1);
        size_t aW = IOSurfaceGetWidthOfPlane(iosurface, 1);
        size_t aH = IOSurfaceGetHeightOfPlane(iosurface, 1);
        size_t aP = IOSurfaceGetBytesPerRowOfPlane(iosurface, 1);
        if (aBase && aW == sw && aH == sh && aP >= sw) {
            tex->_alphaContents = aBase;
            tex->_alphaPitch = aP;
            tex->_alphaLen = aP * aH;
        }
    }
    ravyn_tex_register(tex);
    if (gRavynIsWS) {
        NSUInteger ioNz = ravyn_sample_nz(tex);
        RAVYN_TRACE("newTexIO sid=%u %lux%lu pf=%lu p=%lu ro=%u nz=%lu",
                    sid, (unsigned long)sw, (unsigned long)sh, (unsigned long)tex->_pixelFormat,
                    (unsigned long)tex->_pitch, lockOpts, (unsigned long)ioNz);
        if (sw >= 1024 && sh >= 700) {
            RAVYN_P115_LOG("newTexIO sid=%u %lux%lu pf=%lu p=%lu pCnt=%lu ro=%u nz=%lu",
                           sid, (unsigned long)sw, (unsigned long)sh, (unsigned long)tex->_pixelFormat,
                           (unsigned long)tex->_pitch, (unsigned long)pCnt, lockOpts, (unsigned long)ioNz);
        }
    }
    return tex;
}
- (id)newTextureWithDescriptor:(id)desc iosurface:(void *)iosurface plane:(NSUInteger)plane slice:(NSUInteger)slice {
    (void)slice;
    return [self newTextureWithDescriptor:desc iosurface:iosurface plane:plane];
}
- (id)newSharedTextureWithDescriptor:(id)desc { return [self newTextureWithDescriptor:desc]; }
- (id)newSharedTextureWithHandle:(id)h { (void)h; return [self newTextureWithDescriptor:nil]; }
- (id)newDefaultLibrary {
    RavynV3DMTLLibrary *lib = [[RavynV3DMTLLibrary alloc] init];
    lib->_device = self;
    return lib;
}
/* KNOWN LIMITATION: there is no MSL/metallib compiler in this plugin yet. Every library is
 * the built-in one, whatever source or data the caller passes, and compute pipelines made
 * from it run the built-in kernels selected by function name. WindowServer depends on this
 * returning a library, so it still does, but it says so in the log instead of pretending. */
static void ravyn_warn_stub_library(void) {
    static int warned = 0;
    if (!warned) {
        warned = 1;
        ravyn_public_log(
            "newLibraryWith*: caller's shader code ignored; using the built-in RavynV3D library");
    }
}
static RavynV3DMTLLibrary *malum_tag_library(RavynV3DMTLLibrary *lib, uint32_t id) {
    if (lib) lib->_malumLibId = id;
    return lib;
}
- (id)newLibraryWithSource:(NSString *)src options:(id)opts error:(NSError **)err {
    (void)opts;
    if (err) *err = nil;
    ravyn_warn_stub_library();
    const char *c = src ? [src UTF8String] : NULL;
    uint32_t id = malum_shader_capture("msl", c, c ? strlen(c) : 0, "source");
    return malum_tag_library([self newDefaultLibrary], id);
}
- (id)newLibraryWithData:(id)data error:(NSError **)err {
    if (err) *err = nil;
    ravyn_warn_stub_library();
    return malum_tag_library([self newDefaultLibrary], malum_shader_capture_data("air", data, NULL));
}
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)err {
    if (err) *err = nil;
    RavynV3DMTLComputePipelineState *pso = [[RavynV3DMTLComputePipelineState alloc] init];
    pso->_device = self;
    if (fn && [fn respondsToSelector:@selector(name)]) {
        NSString *nm = [fn name];
        if (nm) pso->_fnName = [nm retain];
#if TARGET_ALTRA
        const char *kn = nm ? [nm UTF8String] : NULL;
        if (kn && strcmp(object_getClassName(fn), "RavynV3DMTLFunction") == 0) {
            const char *ks = ((RavynV3DMTLFunction *)fn)->_gpuSpec;
            if (!ks) ks = kn; /* no constants: its own name is the base */
            size_t n = strlen(kn) + strlen(ks) + 16;
            pso->_gpuText = (char *)malloc(n);
            if (pso->_gpuText) snprintf(pso->_gpuText, n, "stage k %s %s\n", kn, ks);
        }
#endif
    }
    return pso;
}
- (id)newRenderPipelineStateWithDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    RavynV3DMTLRenderPipelineState *pso = [[RavynV3DMTLRenderPipelineState alloc] init];
    pso->_device = self;
    if (desc) {
        if ([desc respondsToSelector:@selector(label)]) {
            NSString *lbl = [desc performSelector:@selector(label)];
            if (lbl) pso->_label = [lbl retain];
        }
        if ([desc respondsToSelector:@selector(vertexFunction)]) {
            id vf = [desc vertexFunction];
            if (vf && [vf respondsToSelector:@selector(name)]) {
                NSString *vn = [vf name];
                if (vn) pso->_vertName = [vn retain];
            }
        }
        if ([desc respondsToSelector:@selector(fragmentFunction)]) {
            id ff = [desc fragmentFunction];
            if (ff && [ff respondsToSelector:@selector(name)]) {
                NSString *fn = [ff name];
                if (fn) pso->_fragName = [fn retain];
            }
        }
        {
            id vf = [desc respondsToSelector:@selector(vertexFunction)] ? [desc vertexFunction] : nil;
            id ff = [desc respondsToSelector:@selector(fragmentFunction)] ? [desc fragmentFunction] : nil;
            uint32_t vl = (vf && strcmp(object_getClassName(vf), "RavynV3DMTLFunction") == 0)
                              ? ((RavynV3DMTLFunction *)vf)->_malumLibId
                              : 0u;
            uint32_t fl = (ff && strcmp(object_getClassName(ff), "RavynV3DMTLFunction") == 0)
                              ? ((RavynV3DMTLFunction *)ff)->_malumLibId
                              : 0u;
            const char *ln = pso->_label ? [pso->_label UTF8String] : NULL;
            const char *vn = pso->_vertName ? [pso->_vertName UTF8String] : NULL;
            const char *fn = pso->_fragName ? [pso->_fragName UTF8String] : NULL;
            char line[360];
            snprintf(line, sizeof(line), "pso label=%s v=L%u:%s f=L%u:%s", ln ? ln : "-", vl, vn ? vn : "-",
                     fl, fn ? fn : "-");
            malum_shader_index(line);
#if TARGET_ALTRA
            char st[3000];
            malum_dump_pso(desc, ln ? ln : "unlabeled", pso->_vstride, pso->_vstep, st, sizeof st);
            char made[160];
            if (!ln && vn && fn) { /* SkyLight's pipelines have no label; the daemon finds pipelines by it */
                snprintf(made, sizeof made, "%.60s+%.60s.%016llx", vn, fn,
                         (unsigned long long)malum_gpu_hash(st, strlen(st) & ~7ul));
                pso->_label = [[NSString stringWithUTF8String:made] retain];
                ln = made;
                malum_dump_pso(desc, ln, pso->_vstride, pso->_vstep, st, sizeof st);
            }
            const char *vs = vl ? ((RavynV3DMTLFunction *)vf)->_gpuSpec : NULL;
            const char *fs = fl ? ((RavynV3DMTLFunction *)ff)->_gpuSpec : NULL;
            if (ln && vn && fn) {
                if (!vs) vs = vn; /* no constants: the function's own name is the base */
                if (!fs) fs = fn;
                size_t n = strlen(vn) + strlen(fn) + strlen(vs) + strlen(fs) + strlen(st) + 32;
                pso->_gpuText = (char *)malloc(n);
                if (pso->_gpuText) snprintf(pso->_gpuText, n, "stage v %s %s\nstage f %s %s\n%s", vn, vs, fn, fs, st);
            }
#else
            malum_dump_pso(desc, ln ? ln : "unlabeled", pso->_vstride, pso->_vstep);
#endif
        }
    }
    return pso;
}
- (id)newDepthStencilStateWithDescriptor:(id)desc {
    (void)desc;
    RavynV3DMTLDepthStencilState *dss = [[RavynV3DMTLDepthStencilState alloc] init];
    dss->_device = self; dss->_depthWrite = YES;
    return dss;
}
- (id)newSamplerStateWithDescriptor:(id)desc {
    (void)desc;
    RavynV3DMTLSamplerState *s = [[RavynV3DMTLSamplerState alloc] init];
    s->_device = self;
#if TARGET_ALTRA
    id<MalumSamplerDescriptor> d = desc;
    if (d)
        s->_packed = MG_SAMPLER([d sAddressMode], [d tAddressMode], [d rAddressMode], [d minFilter], [d magFilter],
                                [d mipFilter], [d normalizedCoordinates]);
#endif
    return s;
}
- (id)newHeapWithDescriptor:(id)desc {
    RavynV3DMTLHeap *h = [[RavynV3DMTLHeap alloc] init];
    h->_device = self;
    if (desc) {
        if ([desc respondsToSelector:@selector(size)]) h->_size = (NSUInteger)[desc performSelector:@selector(size)];
        if ([desc respondsToSelector:@selector(storageMode)]) h->_storageMode = (NSUInteger)[desc performSelector:@selector(storageMode)];
        if ([desc respondsToSelector:@selector(cpuCacheMode)]) h->_cpuCacheMode = (NSUInteger)[desc performSelector:@selector(cpuCacheMode)];
    }
    return h;
}
- (id)newFence {
    RavynV3DMTLFence *f = [[RavynV3DMTLFence alloc] init];
    f->_device = self;
    return f;
}
- (id)newEvent {
    RavynV3DMTLEvent *e = [[RavynV3DMTLEvent alloc] init];
    e->_device = self;
    return e;
}
- (id)newSharedEvent { return [self newEvent]; }
- (id)newSharedEventWithHandle:(id)h { (void)h; return [self newEvent]; }
/* WindowServer's picture-is-ready event for a display. It makes one only for a device of the family Apple7, which this isn't: a
 * real IOSurfaceSharedEvent would have to be signaled */
- (id)newSharedEventWithMachPort:(mach_port_t)p {
    static int told;
    if (!told++) ravyn_public_log("a shared event that nothing signals: a display may wait for it");
    (void)p;
    return [self newEvent];
}
/* macOS 27 WindowServer / SkyLight / CompositorMetal / QuartzCore SPIs */
- (BOOL)supportPriorityBand { return NO; }
- (BOOL)supportDynamicAttributeStride { return NO; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (BOOL)supportRayTracing { return NO; }
- (BOOL)supportsBufferWithIOSurface { return YES; }
- (BOOL)supportsSRGBwrites { return YES; }
- (BOOL)supportsBGR10A2 { return YES; }
- (BOOL)supportsP3DisplaySpace { return YES; }
- (BOOL)isFramebufferReadSupported { return YES; }
- (BOOL)isFloat32FilteringSupported { return YES; }
- (BOOL)supportsTextureSwizzle { return YES; }
- (id)deviceWrapper { return self; }
- (id)originalObject { return self; }
- (id)newCommandQueueWithDescriptor:(id)desc { (void)desc; return [self newCommandQueue]; }
- (NSUInteger)linearTextureAlignmentBytes { return 64; }
- (NSUInteger)deviceLinearTextureAlignmentBytes { return 64; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 64; }
- (NSUInteger)linearTextureArrayAlignmentBytes { return 64; }
- (NSUInteger)linearTextureArrayAlignmentSlice { return 64; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(NSUInteger)pf { (void)pf; return 64; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)pf { (void)pf; return 64; }
- (NSUInteger)maxTextureWidth1D { return 16384; }
- (NSUInteger)maxTextureWidth2D { return 16384; }
- (NSUInteger)maxTextureHeight2D { return 16384; }
- (NSUInteger)maxTextureWidth3D { return 2048; }
- (NSUInteger)maxTextureHeight3D { return 2048; }
- (NSUInteger)maxTextureDepth3D { return 2048; }
- (NSUInteger)maxTextureDimensionCube { return 16384; }
- (NSUInteger)maxTextureLayers { return 2048; }
- (NSUInteger)maxTextureBufferWidth { return 65536; }
- (NSUInteger)maxColorAttachments { return 8; }
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)desc {
    NSUInteger w = desc ? [desc width] : 256;
    NSUInteger h = desc ? [desc height] : 256;
    if (!w) w = 1; if (!h) h = 1;
    NSUInteger sz = (((w * 4) + 63) & ~63UL) * h;
    MTLSizeAndAlign r = { sz ? sz : 4096, 64 };
    return r;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)len options:(NSUInteger)opts {
    (void)opts;
    MTLSizeAndAlign r = { (len + 63) & ~63UL, 64 };
    return r;
}
- (id)newDefaultLibraryWithBundle:(id)b error:(NSError **)err {
    (void)b; if (err) *err = nil; return [self newDefaultLibrary];
}
- (id)newLibraryWithFile:(NSString *)path error:(NSError **)err {
    if (err) *err = nil;
    const char *c = path ? [path UTF8String] : NULL;
    return malum_tag_library([self newDefaultLibrary], malum_shader_capture("file", NULL, 0, c ? c : "nil"));
}
- (id)newLibraryWithURL:(id)url error:(NSError **)err {
    if (err) *err = nil;
    return malum_tag_library([self newDefaultLibrary],
                             malum_shader_capture("url", NULL, 0, malum_url_path(url)));
}
- (id)newLibraryWithStitchedDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    return malum_tag_library(
        [self newDefaultLibrary],
        malum_shader_capture("stitched", NULL, 0, desc ? object_getClassName(desc) : "nil"));
}
- (id)newRenderPipelineStateWithDescriptor:(id)desc options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    (void)opts; if (refl) *refl = nil;
    return [self newRenderPipelineStateWithDescriptor:desc error:err];
}
- (void)newRenderPipelineStateWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    NSError *err = nil;
    id pso = [self newRenderPipelineStateWithDescriptor:desc error:&err];
    if (handler) ravyn_invoke_block2((id)handler, pso, err);
    if (pso) [pso release];
}
- (id)newComputePipelineStateWithFunction:(id)fn options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    (void)opts; if (refl) *refl = nil;
    return [self newComputePipelineStateWithFunction:fn error:err];
}
- (id)newBufferWithIOSurface:(void *)surf {
    size_t sz = surf ? IOSurfaceGetAllocSize(surf) : 65536;
    if (!sz) sz = 65536;
    return [self newBufferWithLength:sz options:0];
}
- (id)newTextureWithDescriptor:(id)desc iosurface:(void *)iosurface plane:(NSUInteger)plane slice:(NSUInteger)slice options:(NSUInteger)opts {
    (void)slice; (void)opts;
    return [self newTextureWithDescriptor:desc iosurface:iosurface plane:plane];
}
/* Complete macOS 27 CoreAnimation / QuartzCore / SkyLight library, archive & pipeline SPIs */
- (id)newLibraryWithDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    return malum_tag_library([self newDefaultLibrary],
                             malum_shader_capture("desc", NULL, 0, desc ? object_getClassName(desc) : "nil"));
}
- (id)newLibraryWithDescriptorSPI:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    return malum_tag_library(
        [self newDefaultLibrary],
        malum_shader_capture("descspi", NULL, 0, desc ? object_getClassName(desc) : "nil"));
}
- (void)newLibraryWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    (void)desc; id lib = [self newDefaultLibrary];
    if (handler) ravyn_invoke_block2((id)handler, lib, nil);
    if (lib) [lib release];
}
- (void)newLibraryWithSource:(NSString *)src options:(id)opts completionHandler:(void (^)(id, NSError *))handler {
    (void)src; (void)opts; id lib = [self newDefaultLibrary];
    if (handler) ravyn_invoke_block2((id)handler, lib, nil);
    if (lib) [lib release];
}
- (void)newLibraryWithStitchedDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    (void)desc; id lib = [self newDefaultLibrary];
    if (handler) ravyn_invoke_block2((id)handler, lib, nil);
    if (lib) [lib release];
}
- (id)newLibraryWithStitchedDescriptorSPI:(id)desc error:(NSError **)err { (void)desc; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithCIFilters:(id)f imageFilterFunctionInfo:(const void *)i error:(NSError **)err { (void)f; (void)i; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithCIFiltersForComputePipeline:(id)f imageFilterFunctionInfo:(const void *)i error:(NSError **)err { (void)f; (void)i; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithImageFilterFunctionsSPI:(id)f imageFilterFunctionInfo:(const void *)i error:(NSError **)err { (void)f; (void)i; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithDAG:(id)d functions:(id)f error:(NSError **)err { (void)d; (void)f; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithGraphs:(id)g functions:(id)f error:(NSError **)err { (void)g; (void)f; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithGraphsSPI:(id)g functions:(id)f error:(NSError **)err { (void)g; (void)f; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newLibraryWithMPSGraphPackageURL:(id)u name:(id)n error:(NSError **)err { (void)u; (void)n; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newBinaryArchiveWithDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    {
        id url =
            (desc && [desc respondsToSelector:@selector(url)]) ? [desc performSelector:@selector(url)] : nil;
        (void)malum_shader_capture("archive", NULL, 0, url ? malum_url_path(url) : "no-url");
    }
    RavynV3DMTLBinaryArchive *a = [[RavynV3DMTLBinaryArchive alloc] init];
    a->_device = self;
    return a;
}
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)err {
    (void)path; if (err) *err = nil;
    RavynV3DMTLPipelineLibrary *pl = [[RavynV3DMTLPipelineLibrary alloc] init];
    pl->_device = self;
    return pl;
}
- (id)newDynamicLibrary:(id)lib error:(NSError **)err { (void)lib; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newDynamicLibrary:(id)lib computeDescriptor:(id)d error:(NSError **)err { (void)lib; (void)d; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newDynamicLibraryWithURL:(id)u error:(NSError **)err { (void)u; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newDynamicLibraryWithURL:(id)u options:(NSUInteger)o error:(NSError **)err { (void)u; (void)o; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newDynamicLibraryFromURL:(id)u error:(NSError **)err { (void)u; if (err) *err = nil; return [self newDefaultLibrary]; }
- (id)newDynamicLibraryWithDescriptor:(id)d error:(NSError **)err { (void)d; if (err) *err = nil; return [self newDefaultLibrary]; }
- (void)newRenderPipelineStateWithDescriptor:(id)desc options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))handler {
    (void)opts; NSError *err = nil;
    id pso = [self newRenderPipelineStateWithDescriptor:desc error:&err];
    if (handler) {
        RAVYN_CALL_BLOCK(handler, (pso, nil, err), id, id, id);
    }
    if (pso) [pso release];
}
- (id)newRenderPipelineStateWithTileDescriptor:(id)desc error:(NSError **)err { return [self newRenderPipelineStateWithDescriptor:desc error:err]; }
- (id)newRenderPipelineStateWithTileDescriptor:(id)desc options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    (void)opts; if (refl) *refl = nil; return [self newRenderPipelineStateWithDescriptor:desc error:err];
}
- (void)newRenderPipelineStateWithTileDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    [self newRenderPipelineStateWithDescriptor:desc completionHandler:handler];
}
- (void)newRenderPipelineStateWithTileDescriptor:(id)desc options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))handler {
    [self newRenderPipelineStateWithDescriptor:desc options:opts completionHandler:handler];
}
- (id)newRenderPipelineStateWithMeshDescriptor:(id)desc error:(NSError **)err { return [self newRenderPipelineStateWithDescriptor:desc error:err]; }
- (id)newRenderPipelineStateWithMeshDescriptor:(id)desc options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    (void)opts; if (refl) *refl = nil; return [self newRenderPipelineStateWithDescriptor:desc error:err];
}
- (id)newRenderPipelineWithDescriptor:(id)desc vertexVariant:(void *)vv fragmentVariant:(void *)fv errorMessage:(id *)em {
    (void)vv; (void)fv; if (em) *em = nil; return [self newRenderPipelineStateWithDescriptor:desc error:NULL];
}
- (id)newRenderPipelineWithTileDescriptor:(id)desc tileVariant:(void *)tv errorMessage:(id *)em {
    (void)tv; if (em) *em = nil; return [self newRenderPipelineStateWithDescriptor:desc error:NULL];
}
#if TARGET_ALTRA
#define MALUM_KERNEL_OF(d) ([(d) respondsToSelector:@selector(computeFunction)] ? [(id<MalumComputeDescriptor>)(d) computeFunction] : nil)
#else
#define MALUM_KERNEL_OF(d) ((void)(d), (id)nil)
#endif
- (id)newComputePipelineStateWithDescriptor:(id)desc error:(NSError **)err {
    return [self newComputePipelineStateWithFunction:MALUM_KERNEL_OF(desc) error:err];
}
- (id)newComputePipelineStateWithDescriptor:(id)desc options:(NSUInteger)opts reflection:(id *)refl error:(NSError **)err {
    (void)opts; if (refl) *refl = nil; return [self newComputePipelineStateWithFunction:MALUM_KERNEL_OF(desc) error:err];
}
- (void)newComputePipelineStateWithDescriptor:(id)desc completionHandler:(void (^)(id, NSError *))handler {
    NSError *err = nil;
    id pso = [self newComputePipelineStateWithFunction:MALUM_KERNEL_OF(desc) error:&err];
    if (handler) ravyn_invoke_block2((id)handler, pso, err);
    if (pso) [pso release];
}
- (void)newComputePipelineStateWithDescriptor:(id)desc options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))handler {
    (void)opts; NSError *err = nil;
    id pso = [self newComputePipelineStateWithFunction:MALUM_KERNEL_OF(desc) error:&err];
    if (handler) {
        RAVYN_CALL_BLOCK(handler, (pso, nil, err), id, id, id);
    }
    if (pso) [pso release];
}
- (void)newComputePipelineStateWithFunction:(id)fn completionHandler:(void (^)(id, NSError *))handler {
    NSError *err = nil;
    id pso = [self newComputePipelineStateWithFunction:fn error:&err];
    if (handler) ravyn_invoke_block2((id)handler, pso, err);
    if (pso) [pso release];
}
- (void)newComputePipelineStateWithFunction:(id)fn options:(NSUInteger)opts completionHandler:(void (^)(id, id, NSError *))handler {
    (void)opts; NSError *err = nil;
    id pso = [self newComputePipelineStateWithFunction:fn error:&err];
    if (handler) {
        RAVYN_CALL_BLOCK(handler, (pso, nil, err), id, id, id);
    }
    if (pso) [pso release];
}
- (id)newComputePipelineWithDescriptor:(id)desc variant:(void *)v errorMessage:(id *)em {
    (void)desc; (void)v; if (em) *em = nil; return [self newComputePipelineStateWithFunction:nil error:NULL];
}
- (id)newArgumentEncoderWithArguments:(id)args {
    (void)args;
    RavynV3DMTLArgumentEncoder *ae = [[RavynV3DMTLArgumentEncoder alloc] init];
    ae->_device = self;
    return ae;
}
- (id)newFunctionWithGLIR:(void *)ir functionType:(NSUInteger)ft { (void)ir; (void)ft; return [[self newDefaultLibrary] newFunctionWithName:nil]; }
- (id)newFunctionWithGLCoreIR:(void *)ir functionType:(NSUInteger)ft { (void)ir; (void)ft; return [[self newDefaultLibrary] newFunctionWithName:nil]; }
- (id)newFunctionWithGLESIR:(void *)ir functionType:(NSUInteger)ft { (void)ir; (void)ft; return [[self newDefaultLibrary] newFunctionWithName:nil]; }
- (id)newFunctionWithIR:(void *)ir { (void)ir; return [[self newDefaultLibrary] newFunctionWithName:nil]; }
@end

#ifdef WINDFALL_ADDON
#include "windfall_desktop.h"
#endif
