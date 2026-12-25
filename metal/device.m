/*
 * PectinPolaris: a compute-only Metal device for Polaris GPUs (RX 460,
 * Polaris 11) on PCIe1, stage 4c of the RX 460 Metal plan.
 *
 * The kernel's PectinPolarisAccelerator (kernel/windfall_accel.cpp) owns
 * the GFX ring that `sudo windfall-amdgpu gfx-init` started; this plug-in opens
 * it as any user, maps the VRAM aperture and submits indirect buffers:
 *
 *   selector 0 INFO   -> ready, VRAM bytes, VRAM MiB, VRAM MC base,
 *                        client area offset, client area bytes, last fence
 *   selector 1 SUBMIT (IB MC address, dwords) -> fence
 *   selector 2 WAIT   (fence, timeout us)
 *   memory type 0     the VRAM aperture (BAR0), write-combined
 *
 * Buffers live in the client area of the aperture. The aperture is device
 * memory to the CPU: unaligned accesses and DC ZVA (memset, memcpy) fault on
 * it, so apps never get a pointer into it. Each shared buffer has a host
 * copy that -contents returns; before a command buffer uses a buffer its copy
 * is written to VRAM with aligned stores if it changed since the two last
 * agreed (a hash tells), and the ranges the GPU wrote are read back after.
 * Private buffers have no host copy.
 *
 * Blits run the plug-in's own Metal kernels (pectin's graphics/compiler/
 * mfcs_fill_buffer.metal and mfcs_copy_bytes.metal), compiled for gfx803 by
 * pectin-aco at build time (kernels.h). Every operation is one submission
 * that the command buffer waits for: correct before fast.
 *
 * Compute pipelines compile the function's AIR with paco_compile
 * (aco, linked in as libpaco.a), once per threadgroup
 * size; see metal/README.md for what isn't supported yet.
 *
 * Built by metal/build.sh on the Mac. Until the kernel names this
 * bundle in the accelerator's MetalPluginName, tools load it directly
 * (polaris_metal_test.m).
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <libkern/OSCacheControl.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "kernels.h" /* kPolaris*Paco, kNavi*Paco: PACO files (amdgpu/paco.h) */
#include "windfall_gfx10_pm4.h"
#include "paco.h"
#include "air2nir.h"
#include "paco_compile.h"
#include "paco_texture.h"
#include "windfall_abi.h"

@interface _MTLDevice : NSObject
@end
@interface NSObject (PectinPolarisAIR)
- (id)bitcodeData; /* -[_MTLFunction bitcodeData]: the function's AIR module */
@end

/* Blocks from the app. The bundle's arm64e slice is this arm64 code
 * relabelled (graphics/metal/packaging), with no pointer authentication: in
 * an arm64e process a block's invoke pointer is signed, so it is stripped
 * (user addresses are below 2^47) before the call, as PectinMetal does. */
struct polaris_block {
    void *isa;
    int flags, reserved;
    void *invoke;
};
static void *block_invoke(id block) {
    return (void *)((uintptr_t)((struct polaris_block *)(void *)block)->invoke & 0x00007fffffffffffull);
}
static void call_block1(id block, id a) {
    if (block) ((void (*)(id, id))block_invoke(block))(block, a);
}
static void call_block2(id block, id a, id b) {
    if (block) ((void (*)(id, id, id))block_invoke(block))(block, a, b);
}
static void call_block3(id block, id a, id b, id c) {
    if (block) ((void (*)(id, id, id, id))block_invoke(block))(block, a, b, c);
}

/* Selectors these classes don't implement: answered with zeros and named on
 * stderr (once each), instead of an unrecognized-selector exception, so a
 * test run shows what Metal or an app expected. The signature comes from the
 * Metal protocol that declares the selector when there is one. */
static NSMethodSignature *polaris_signature(SEL sel, const char *const *protocols) {
    for (; protocols && *protocols; ++protocols) {
        Protocol *p = objc_getProtocol(*protocols);
        for (int required = 1; p && required >= 0; --required) {
            struct objc_method_description d = protocol_getMethodDescription(p, sel, required, YES);
            if (d.types) return [NSMethodSignature signatureWithObjCTypes:d.types];
        }
    }
    char enc[40] = "q@:";
    size_t n = 3;
    for (const char *c = sel_getName(sel); *c && n < sizeof enc - 1; ++c)
        if (*c == ':') enc[n++] = 'Q';
    enc[n] = 0;
    return [NSMethodSignature signatureWithObjCTypes:enc];
}
static void polaris_forward(id self, NSInvocation *inv) {
    const NSUInteger len = [[inv methodSignature] methodReturnLength];
    if (len && len <= 256) {
        uint8_t zero[256] = {0};
        [inv setReturnValue:zero];
    }
    static SEL seen[64];
    static unsigned count;
    const SEL sel = [inv selector];
    for (unsigned i = 0; i < count; ++i)
        if (seen[i] == sel) return;
    if (count < 64) seen[count++] = sel;
    fprintf(stderr, "PectinPolaris: -[%s %s] is not implemented; answered with zeros\n", object_getClassName(self),
            sel_getName(sel));
}
#define POLARIS_FORWARDING(...)                                                                                        \
    -(NSMethodSignature *)methodSignatureForSelector : (SEL)sel {                                                      \
        static const char *const kProtocols[] = {__VA_ARGS__, NULL};                                                   \
        NSMethodSignature *sig = [super methodSignatureForSelector:sel];                                               \
        return sig ? sig : polaris_signature(sel, kProtocols);                                                         \
    }                                                                                                                  \
    -(void)forwardInvocation : (NSInvocation *)inv { polaris_forward(self, inv); }

/* ------------------------------------------------------------------------- */
/* PM4 (gfx_v8_0.c, vid.h)                                                   */
/* ------------------------------------------------------------------------- */
static inline uint32_t pm4_type3(uint32_t op, uint32_t count) { return 3u << 30 | (count & 0x3fff) << 16 | (op & 0xff) << 8; }
static inline uint32_t pm4_compute(uint32_t op, uint32_t count) { return pm4_type3(op, count) | 1u << 1; }
enum {
    PM4_NOP = 0x10,
    PM4_DISPATCH_DIRECT = 0x15,
    PM4_SURFACE_SYNC = 0x43,
    PM4_EVENT_WRITE = 0x46,
    PM4_EVENT_WRITE_EOP = 0x47,
    PM4_SET_SH_REG = 0x76,
    PM4_SET_SH_REG_START = 0x2c00,
    mmCOMPUTE_START_X = 0x2e04,
    mmCOMPUTE_PGM_LO = 0x2e0c,
    mmCOMPUTE_PGM_RSRC1 = 0x2e12,
    mmCOMPUTE_RESOURCE_LIMITS = 0x2e15,
    mmCOMPUTE_USER_DATA_0 = 0x2e40,
};
/* TCL1, TC, TC write-back, scalar and instruction caches (emit_mem_sync in
 * amdgpu/gfx8.cpp: SURFACE_SYNC on the GFX ring). */
#define COHER_ALL (1u << 22 | 1u << 23 | 1u << 18 | 1u << 27 | 1u << 29)
/* Between dispatches of one submission only the per-CU caches (vector L1,
 * scalar K$) can be stale: L2 is shared by every CU, the CPU's writes for the
 * whole submission land before it starts (the first dispatch invalidates L2
 * for them), and the kernel's end-of-pipe fence writes L2 back for the CPU. */
#define COHER_CU (1u << 22 | 1u << 27)

/* ------------------------------------------------------------------------- */
/* Device state: one GPU per process                                         */
/* ------------------------------------------------------------------------- */
enum {
    /* Each process's own block of the client area (selector 4 ALLOC):
     * indirect buffer, the built-in kernels, the scratch arena that binding
     * tables and setBytes: data of a batch are placed in, then the staging
     * area that host copies of buffers in GPU-only VRAM pass through. */
    kIbOffset = 0,
    kIbBytes = 64u << 10,
    kCodeOffset = 64u << 10,
    kArenaOffset = 128u << 10,
    kArenaBytes = 1u << 20,
    kStageOffset = kArenaOffset + kArenaBytes,
    kStageBytes = 8u << 20,
    kPrivateBytes = kStageOffset + kStageBytes,
    /* VRAM above the CPU's aperture that the kernel hands out (ALLOC flag 1):
     * all of it but the top 16 MiB (kernel/windfall_accel.cpp) */
    kTopReserve = 16u << 20,
    /* Host-backed buffers up to this size go in the aperture when there is
     * room (the CPU copies them directly); larger ones, and read-only client
     * memory (a mmap'd model file), go above it and pass through staging. */
    kDirectMaxBytes = 32u << 20,
    kInlineBytes = 4096, /* Metal's limit for setBytes:length:atIndex: */
    kAlign = 4096,
};

typedef struct {
    struct paco_header h;
    uint64_t codeOffset; /* aperture offset */
} PolarisKernel;

static struct {
    io_connect_t conn;
    io_service_t service;
    uint64_t registryID;
    volatile uint8_t *vram;   /* aperture mapping */
    uint64_t apertureBytes;
    uint64_t vramBytes, fbMc, clientOffset, clientBytes;
    uint64_t vramTotal;       /* all VRAM; vramBytes is the aperture's share */
    uint64_t highBytes;       /* GPU-only VRAM above the aperture, 0 with an older kernel */
    uint64_t priv;            /* this process's block: IB, code, arena */
    int gfx10;                /* WF_CAP_GFX10: Navi, not Polaris */
    int gfx11;                /* WF_CAP_GFX11: Navi 32 */
    int gfx12;                /* WF_CAP_GFX12: Navi 48 */
    uint32_t abi, caps;       /* windfall_abi.h: WF_ABI_VERSION, WF_CAP_* (0 with a kernel before ABI 1) */
    char model[64];           /* the accelerator's model property */
    os_unfair_lock heapLock;  /* allocated */
    uint64_t allocated;
    os_unfair_lock gpuLock;   /* the batch and submissions */
    PolarisKernel fill, copy;
    uint64_t commitGen;       /* counts commits, for once-per-commit upload and readback */
    int ready;
} gPol = {.heapLock = OS_UNFAIR_LOCK_INIT, .gpuLock = OS_UNFAIR_LOCK_INIT};

static void polaris_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void polaris_log(const char *fmt, ...) {
    if (!getenv("PECTIN_POLARIS_TRACE")) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[PectinPolaris] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* With PECTIN_POLARIS_TRACE: on a crash, print the stack to stderr (a GUI-less
 * process over SSH gets no crash report, and lldb can't attach there). */
static void polaris_crash(int sig) {
    static const char hdr[] = "[PectinPolaris] crashed, stack:\n";
    write(2, hdr, sizeof hdr - 1);
    void *frames[64];
    const int n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, 2);
    signal(sig, SIG_DFL);
    raise(sig);
}
static void polaris_trace_crashes(void) {
    if (!getenv("PECTIN_POLARIS_TRACE")) return;
    const int sigs[] = {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE};
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; ++i) signal(sigs[i], polaris_crash);
}

/* Aligned accesses only: the aperture is device memory. */
static inline volatile uint32_t *vram32(uint64_t offset) { return (volatile uint32_t *)(gPol.vram + offset); }
static inline uint64_t vram_mc(uint64_t offset) { return gPol.fbMc + offset; }
static inline void vram_barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static uint64_t hash_bytes(const void *p, uint64_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 0x9e3779b97f4a7c15ull ^ n, i = 0;
    if (n >= 256) {
        /* four at a time: one chain waits for each multiplication, and big buffers are hashed for every commit */
        uint64_t l[4] = {h, h ^ 0xbf58476d1ce4e5b9ull, h ^ 0x94d049bb133111ebull, h ^ 0xd6e8feb86659fd93ull};
        for (; i + 4 <= n / 8; i += 4)
            for (int k = 0; k < 4; ++k) {
                uint64_t w;
                memcpy(&w, b + 8 * (i + k), 8);
                l[k] = (l[k] ^ w) * 0xff51afd7ed558ccdull;
                l[k] ^= l[k] >> 32;
            }
        for (int k = 0; k < 4; ++k) {
            h = (h ^ l[k]) * 0xff51afd7ed558ccdull;
            h ^= h >> 32;
        }
    }
    for (; i < n / 8; ++i) {
        uint64_t w;
        memcpy(&w, b + 8 * i, 8);
        h ^= w;
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    if (n & 7) {
        uint64_t w = 0;
        memcpy(&w, b + (n & ~7ull), n & 7);
        h ^= w;
        h *= 0xff51afd7ed558ccdull;
    }
    return h;
}
/* Bulk CPU access to the aperture. Each store or load instruction becomes a
 * PCIe transaction of its own (the aperture behaves as Device memory: no
 * gathering, unaligned accesses fault), so wider instructions move more per
 * round trip: 8-byte accesses gave about 70 MB/s of uploads. The width is
 * 64 bytes (four NEON registers per instruction) unless
 * PECTIN_POLARIS_BAR_BYTES says 8 or 16. */
static unsigned gBarBytes = 64;
static void bar_width_from_env(void) {
    const char *e = getenv("PECTIN_POLARIS_BAR_BYTES");
    if (e && (atoi(e) == 8 || atoi(e) == 16)) gBarBytes = (unsigned)atoi(e);
}
static inline void bar_put8(volatile uint8_t *d, const uint8_t *s) {
    uint64_t w;
    memcpy(&w, s, 8);
    *(volatile uint64_t *)d = w;
}
static inline void bar_get8(uint8_t *d, const volatile uint8_t *s) {
    const uint64_t w = *(const volatile uint64_t *)s;
    memcpy(d, &w, 8);
}
static inline void bar_put16(volatile uint8_t *d, const uint8_t *s) {
    uint64_t a, b;
    memcpy(&a, s, 8);
    memcpy(&b, s + 8, 8);
    __asm__ volatile("stp %x0, %x1, [%x2]" ::"r"(a), "r"(b), "r"(d) : "memory");
}
static inline void bar_get16(uint8_t *d, const volatile uint8_t *s) {
    uint64_t a, b;
    __asm__ volatile("ldp %x0, %x1, [%x2]" : "=r"(a), "=r"(b) : "r"(s) : "memory");
    memcpy(d, &a, 8);
    memcpy(d + 8, &b, 8);
}
static inline void bar_put64(volatile uint8_t *d, const uint8_t *s) {
    __asm__ volatile("ld1 {v28.16b, v29.16b, v30.16b, v31.16b}, [%x1]\n\t"
                     "st1 {v28.16b, v29.16b, v30.16b, v31.16b}, [%x0]"
                     ::"r"(d), "r"(s) : "v28", "v29", "v30", "v31", "memory");
}
static inline void bar_get64(uint8_t *d, const volatile uint8_t *s) {
    __asm__ volatile("ld1 {v28.16b, v29.16b, v30.16b, v31.16b}, [%x1]\n\t"
                     "st1 {v28.16b, v29.16b, v30.16b, v31.16b}, [%x0]"
                     ::"r"(d), "r"(s) : "v28", "v29", "v30", "v31", "memory");
}

/* host memory of any alignment and length (a client's, for
 * newBufferWithBytesNoCopy:) to VRAM at an 8-byte aligned offset, and back;
 * a partial last word is padded with zeros / only partly copied back */
static void vram_write_any(uint64_t offset, const void *src, uint64_t n) {
    volatile uint8_t *d = gPol.vram + offset;
    const uint8_t *b = (const uint8_t *)src;
    uint64_t i = 0;
    const unsigned w = gBarBytes;
    for (; i + 8 <= n && ((offset + i) & (w - 1)); i += 8) bar_put8(d + i, b + i);
    if (w == 64)
        for (; i + 64 <= n; i += 64) bar_put64(d + i, b + i);
    else if (w == 16)
        for (; i + 16 <= n; i += 16) bar_put16(d + i, b + i);
    for (; i + 8 <= n; i += 8) bar_put8(d + i, b + i);
    if (n & 7) {
        uint64_t last = 0;
        memcpy(&last, b + i, n & 7);
        *(volatile uint64_t *)(d + i) = last;
    }
}
static void vram_read_any(void *dst, uint64_t offset, uint64_t n) {
    const volatile uint8_t *s = gPol.vram + offset;
    uint8_t *b = (uint8_t *)dst;
    uint64_t i = 0;
    const unsigned w = gBarBytes;
    for (; i + 8 <= n && ((offset + i) & (w - 1)); i += 8) bar_get8(b + i, s + i);
    if (w == 64)
        for (; i + 64 <= n; i += 64) bar_get64(b + i, s + i);
    else if (w == 16)
        for (; i + 16 <= n; i += 16) bar_get16(b + i, s + i);
    for (; i + 8 <= n; i += 8) bar_get8(b + i, s + i);
    if (n & 7) {
        const uint64_t last = *(const volatile uint64_t *)(s + i);
        memcpy(b + i, &last, n & 7);
    }
}
/* A BAR read is a PCIe round trip per access, and one core keeps only a few in flight:
 * a large readback (llama.cpp's logits, 500 KiB a token) goes faster split over cores. */
static void vram_read_parallel(void *dst, uint64_t offset, uint64_t n) {
    static int threads = -1;
    if (threads < 0) {
        const char *e = getenv("PECTIN_POLARIS_READ_THREADS");
        threads = e ? atoi(e) : 4;
        if (threads < 1) threads = 1;
        if (threads > 8) threads = 8;
    }
    if (threads == 1 || n < (256u << 10)) {
        vram_read_any(dst, offset, n);
        return;
    }
    const uint64_t chunk = ((n + threads - 1) / threads + 63) & ~63ull;
    uint8_t *d = (uint8_t *)dst;
    dispatch_apply((size_t)threads, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
        const uint64_t a = i * chunk;
        if (a >= n) return;
        const uint64_t len = a + chunk > n ? n - a : chunk;
        vram_read_any(d + a, offset + a, len);
    });
}
/* n a multiple of 8, offset 8-byte aligned */
static void vram_write(uint64_t offset, const void *src, uint64_t n) { vram_write_any(offset, src, n); }

/* --- host memory: RAM the GPU reaches over PCIe. Uploads and readbacks go
 * through it with one GPU copy each, instead of CPU accesses across PCIe
 * (~100 MB/s on the Pi, 78 MB/s reads on the Altra).
 *   WF_CAP_HOSTALLOC (Pi 5): a contiguous region from HOSTALLOC at its bus
 *     address (gfx-init's AGP aperture). Mapped write-combined, or cacheable
 *     with PECTIN_POLARIS_HOST_CACHED=1; lines are flushed around GPU use
 *     either way: the BCM2712's PCIe doesn't snoop.
 *   WF_CAP_HOST_WINDOW (Altra): a block of the loader's host window, from
 *     ALLOC flag WF_ALLOC_HOST. With WF_CAP_COHERENT it is mapped cacheable
 *     and needs no cache maintenance: the Altra's PCIe snoops. --- */
static struct {
    volatile uint8_t *cpu; /* NULL: no host memory (an older kernel, or it failed its check) */
    uint64_t mc, bytes, index, minBytes;
    int cached, coherent;
    volatile uint8_t *window; /* the whole host window's mapping (WF_CAP_HOST_WINDOW), else NULL */
    uint64_t windowOffset;    /* ALLOC's offset of our block (WF_HOST_OFFSET + x) */
} gHost;
/* Round 26-28 (host-test): a CPU store to the "write-combined" mapping was
 * not visible to the GPU after a dsb, nor after sys_dcache_flush (a no-op on
 * arm64 macOS, whose DMA is coherent): the mapping is cacheable and the Pi's
 * PCIe doesn't snoop. Clean and invalidate by VA to the point of coherency
 * around every GPU use. */
static void dc_civac(const volatile void *p, uint64_t n) {
    const uintptr_t end = (uintptr_t)p + n;
    for (uintptr_t a = (uintptr_t)p & ~63ull; a < end; a += 64) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
#define sys_dcache_flush(p, n) (gHost.coherent ? (void)0 : dc_civac((p), (n)))
static void host_write(uint64_t offset, const void *src, uint64_t n) {
    volatile uint8_t *d = gHost.cpu + offset;
    if (gHost.cached) {
        memcpy((void *)d, src, n);
    } else {
        const uint8_t *b = (const uint8_t *)src;
        uint64_t i = 0;
        for (; i + 64 <= n; i += 64) bar_put64(d + i, b + i);
        for (; i + 8 <= n; i += 8) bar_put8(d + i, b + i);
        if (n & 7) {
            uint64_t last = 0;
            memcpy(&last, b + i, n & 7);
            *(volatile uint64_t *)(d + i) = last;
        }
    }
    sys_dcache_flush((void *)d, (size_t)((n + 7) & ~7ull));
}
static void host_read(void *dst, uint64_t offset, uint64_t n) {
    const volatile uint8_t *s = gHost.cpu + offset;
    sys_dcache_flush((void *)s, (size_t)n); /* drop lines cached before the GPU wrote */
    if (gHost.cached) {
        memcpy(dst, (const void *)s, n);
        return;
    }
    uint8_t *b = (uint8_t *)dst;
    uint64_t i = 0;
    for (; i + 64 <= n; i += 64) bar_get64(b + i, s + i);
    for (; i + 8 <= n; i += 8) bar_get8(b + i, s + i);
    if (n & 7) {
        const uint64_t last = *(const volatile uint64_t *)(s + i);
        memcpy(b + i, &last, n & 7);
    }
}

/* --- VRAM: the kernel allocates (PectinPolarisAccelerator ALLOC/FREE), so
 * processes using the GPU at once get separate ranges; a process's blocks
 * are freed when it exits. --- */
static int heap_alloc_in(uint64_t size, uint64_t flags, uint64_t *offset) {
    const uint64_t in[2] = {size, flags};
    uint64_t out = 0;
    uint32_t n = 1;
    if (IOConnectCallScalarMethod(gPol.conn, WF_SEL_ALLOC, in, 2, &out, &n) != KERN_SUCCESS) return 0;
    *offset = out;
    os_unfair_lock_lock(&gPol.heapLock);
    gPol.allocated += size;
    os_unfair_lock_unlock(&gPol.heapLock);
    return 1;
}
/* CPU-visible VRAM (in the aperture), for what this process can't do without: the kept part too when the rest is full */
static int heap_alloc(uint64_t size, uint64_t *offset) {
    return heap_alloc_in(size, WF_ALLOC_TOP, offset) || heap_alloc_in(size, 0, offset);
}
/* Anywhere but the part kept for apps' renderers, the preferred kind first; *high says which it got. */
static int heap_alloc_any(uint64_t size, int preferHigh, uint64_t *offset, int *high) {
    if (preferHigh && gPol.highBytes && heap_alloc_in(size, WF_ALLOC_HIGH, offset)) {
        *high = 1;
        return 1;
    }
    if (heap_alloc_in(size, WF_ALLOC_TOP, offset)) {
        *high = 0;
        return 1;
    }
    if (!preferHigh && gPol.highBytes && heap_alloc_in(size, WF_ALLOC_HIGH, offset)) {
        *high = 1;
        return 1;
    }
    return 0;
}
static void heap_free(uint64_t offset, uint64_t size) {
    IOConnectCallScalarMethod(gPol.conn, WF_SEL_FREE, &offset, 1, NULL, NULL);
    os_unfair_lock_lock(&gPol.heapLock);
    gPol.allocated -= size;
    os_unfair_lock_unlock(&gPol.heapLock);
}

/* --- submission ---
 * Two slots of indirect buffer + arena: while the GPU runs one command
 * buffer's submission (not waited for, see commit), the next one is recorded
 * into the other slot. A slot is reused only after its last submission's
 * fence. */
static double now_s(void);
static uint64_t gSlotIb[2], gSlotArena[2];
static uint32_t gSlotFence[2];
static int gSlot, gAsyncSlots; /* gAsyncSlots: the second slot exists */
static double gWaitAll; /* every fence wait, stats */
static volatile uint32_t gSubmitted, gCompleted; /* last fence submitted / known complete */
/* On a coherent host every submission ends by writing its own number to host memory, and waiting for it reads that
 * word: no PCIe access, and no kernel call that sleeps past the end. The word is in the page after the staging area,
 * a cache line away from the completion marker. PECTIN_POLARIS_HOST_FENCE=0: off (A/B). */
enum { kHostFenceAt = 128 };
static int gHostFenceOn;
static uint32_t gHostFenceSeq, gHostFenceIb; /* last number given out; the one in the batch being submitted, or 0 */
static struct {
    volatile uint32_t fence, seq;
} gHostFence[2]; /* per slot */
/* On a coherent host the indirect buffer and the arena are built in host memory: the CP reads the first from there,
 * and starts with a copy of the arena's used part into VRAM, where the shaders read it. Per slot kIbBytes + kArenaBytes,
 * after the page with the markers. Writing them over PCIe took a tenth of llama.cpp's time per token.
 * PECTIN_POLARIS_HOST_LISTS=0: off (A/B). */
enum { kListPrefix = 8 }; /* dwords before the batch's own: the copy, or a NOP */
static uint8_t *gHostLists; /* NULL: off */
static uint64_t gHostListsMc;
static uint32_t host_list(const uint32_t *ib, uint32_t dwords, uint64_t *mc);
static int gpu_wait(uint32_t fence);
enum { PM4_DMA_DATA = 0x50 };
static void slot_ready(void) {
    if (gSlotFence[gSlot]) gpu_wait(gSlotFence[gSlot]);
}
/* Submits dwords of ib from the current slot; returns the fence, 0 on failure. */
static uint32_t gpu_submit(const uint32_t *ib, uint32_t dwords) {
    slot_ready();
    const uint64_t ibOffset = gSlotIb[gSlot];
    uint64_t ibMc = vram_mc(ibOffset);
    if (gHostLists) dwords = host_list(ib, dwords, &ibMc);
    else vram_write_any(ibOffset, ib, 4ull * dwords);
    vram_barrier();
    const uint64_t in[2] = {ibMc, dwords};
    uint64_t fence = 0;
    uint32_t n = 1;
    kern_return_t kr = IOConnectCallScalarMethod(gPol.conn, WF_SEL_SUBMIT, in, 2, &fence, &n);
    if (kr != KERN_SUCCESS || !fence) {
        polaris_log("SUBMIT failed: 0x%x", kr);
        return 0;
    }
    __atomic_store_n(&gHostFence[gSlot].fence, 0, __ATOMIC_SEQ_CST); /* gpu_wait reads the pair without gpuLock */
    if (gHostFenceIb) {
        __atomic_store_n(&gHostFence[gSlot].seq, gHostFenceIb, __ATOMIC_SEQ_CST);
        __atomic_store_n(&gHostFence[gSlot].fence, (uint32_t)fence, __ATOMIC_SEQ_CST);
    }
    gSlotFence[gSlot] = (uint32_t)fence;
    gSubmitted = (uint32_t)fence;
    if (gAsyncSlots) gSlot ^= 1;
    return (uint32_t)fence;
}
static int gpu_fence_done(uint32_t fence) { return (int32_t)(gCompleted - fence) >= 0; }
/* Waits for a fence. No gpuLock needed: reads the fence word, or the kernel's WAIT. */
static int gpu_wait_inner(uint32_t fence);
static int gpu_wait(uint32_t fence) {
    if (!fence || gpu_fence_done(fence)) return 1;
    const double t0 = now_s();
    const int ok = gpu_wait_inner(fence);
    gWaitAll += now_s() - t0;
    return ok;
}
/* 1: the submission is done. 0: not known here (no host fence, or `seconds` passed), ask the kernel. */
static int host_fence_wait(uint32_t fence, double seconds) {
    for (int i = 0; i < 2 && gHostFenceOn; ++i) {
        const uint32_t seq = __atomic_load_n(&gHostFence[i].seq, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&gHostFence[i].fence, __ATOMIC_SEQ_CST) != fence ||
            __atomic_load_n(&gHostFence[i].seq, __ATOMIC_SEQ_CST) != seq)
            continue;
        const uint32_t *word = (const uint32_t *)(uintptr_t)(gHost.cpu + gHost.bytes + kHostFenceAt);
        const double t0 = now_s();
        for (uint64_t spins = 1;; ++spins) {
            if ((int32_t)(__atomic_load_n(word, __ATOMIC_ACQUIRE) - seq) >= 0) return 1;
            if (seconds <= 0) return 0;
            __asm__ volatile("yield");
            if (!(spins & 4095) && now_s() - t0 > seconds) return 0;
        }
    }
    return 0;
}
static int gpu_wait_inner(uint32_t fence) {
    if (host_fence_wait(fence, 5.0)) {
        if ((int32_t)(fence - gCompleted) > 0) gCompleted = fence;
        return 1;
    }
    kern_return_t kr;
    uint32_t n;
    /* One submission can hold a whole command buffer: a 3B model's 512-token
     * prompt batch runs for several seconds, so the default wait is 60 s
     * (PECTIN_POLARIS_WAIT_S overrides it). */
    static uint64_t waitUs;
    if (!waitUs) {
        const char *e = getenv("PECTIN_POLARIS_WAIT_S");
        const long s = e ? strtol(e, NULL, 10) : 0;
        waitUs = (s > 0 ? (uint64_t)s : 60) * 1000000ull;
    }
    /* The kernel's WAIT polls every 50 us for 2 ms and then sleeps in 1 ms steps, which
     * oversleeps on long command buffers. The fence word lives in gfx-init's area at the top
     * of the aperture (writeback + 192, amdgpu/gfx8.cpp), which this process
     * has mapped, so spin on it here; it is only trusted once it has matched what WAIT
     * returned. PECTIN_POLARIS_POLL=0 turns this off. */
    static volatile int poll = -1;
    static uint64_t fenceOff;
    if (poll < 0) {
        const char *e = getenv("PECTIN_POLARIS_POLL");
        poll = !e || atoi(e) ? 2 : 0;
        fenceOff = gPol.clientOffset + gPol.clientBytes + (64u << 10) + 192u;
        if (fenceOff + 4 > gPol.apertureBytes) poll = 0;
    }
    if (poll == 1) {
        const volatile uint32_t *f = (const volatile uint32_t *)(gPol.vram + fenceOff);
        const double p0 = now_s();
        for (uint64_t spins = 0;; ++spins) {
            const uint32_t now = *f;
            if ((int32_t)(now - fence) >= 0) {
                if ((int32_t)(now - gCompleted) > 0) gCompleted = now;
                return 1;
            }
            if ((spins & 1023) == 1023 && now_s() - p0 > 5.0) break; /* WAIT takes over */
        }
    }
    const uint64_t w[2] = {fence, waitUs};
    uint64_t last = 0;
    n = 1;
    const CFTimeInterval t0 = CFAbsoluteTimeGetCurrent();
    kr = IOConnectCallScalarMethod(gPol.conn, WF_SEL_WAIT, w, 2, &last, &n);
    if (kr == KERN_SUCCESS && poll == 1 && (uint32_t)last != *(const volatile uint32_t *)(gPol.vram + fenceOff))
        poll = 0; /* not the fence word after all */
    if (kr == KERN_SUCCESS && poll == 2 && (uint32_t)last == *(const volatile uint32_t *)(gPol.vram + fenceOff)) {
        poll = 1;
        polaris_log("polling the fence at aperture offset 0x%llx", (unsigned long long)fenceOff);
    }
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[PectinPolaris] WAIT for fence %llu failed after %.1f s: 0x%x\n",
                (unsigned long long)fence, CFAbsoluteTimeGetCurrent() - t0, kr);
        return 0;
    }
    if ((int32_t)((uint32_t)last - gCompleted) > 0) gCompleted = (uint32_t)last;
    if (!gpu_fence_done(fence)) gCompleted = fence;
    return 1;
}
static void gpu_wait_idle(void) { gpu_wait(gSubmitted); }
/* The CPU reads VRAM through the card's HDP, which caches. Only the kernel can invalidate that cache, and WAIT does;
 * a fence polled from here (gpu_wait_inner) does not. Without it, a small readback now and then returned what the CPU
 * had written to the same place before (llama.cpp's test-backend-ops: 1 in 5546 "sentinel mismatch").
 * PECTIN_POLARIS_HDP=0: off (A/B). */
static void vram_read_begin(void) {
    static int on = -1;
    if (on < 0) on = !getenv("PECTIN_POLARIS_HDP") || atoi(getenv("PECTIN_POLARIS_HDP"));
    if (!on || !gSubmitted) return;
    const uint64_t w[2] = {gCompleted, 1000};
    uint64_t last = 0;
    uint32_t n = 1;
    IOConnectCallScalarMethod(gPol.conn, WF_SEL_WAIT, w, 2, &last, &n);
}
static int gpu_submit_and_wait(const uint32_t *ib, uint32_t dwords) {
    const uint32_t fence = gpu_submit(ib, dwords);
    return fence && gpu_wait(fence);
}

/* --- batches: the operations of a command buffer go into one indirect
 * buffer, submitted when it or the arena fills up and at the end of the
 * command buffer. Holds gpuLock. --- */
static struct {
    uint32_t dw[kIbBytes / 4];
    uint32_t n, dispatches;
    uint64_t arena; /* bytes of the arena in use */
} gBatch;

static inline void ib_emit(uint32_t v) { gBatch.dw[gBatch.n++] = v; }
/* End of pipe: event, then (dataSel 1) value or (3) the 64-bit GPU clock at mc. gfx8Actions: EVENT_WRITE_EOP's cache bits */
static void ib_end_of_pipe(uint32_t event, uint32_t gfx8Actions, uint32_t dataSel, uint64_t mc, uint32_t value) {
    if (gPol.gfx10) {
        gBatch.n += (gPol.gfx12 ? wf12_release : wf10_release)(gBatch.dw + gBatch.n, event, dataSel, mc, value);
        return;
    }
    ib_emit(pm4_type3(PM4_EVENT_WRITE_EOP, 4));
    ib_emit(event | 5u << 8 | gfx8Actions); /* EVENT_INDEX 5 */
    ib_emit((uint32_t)mc);
    ib_emit(((uint32_t)(mc >> 32) & 0xffff) | dataSel << 29);
    ib_emit(value);
    ib_emit(0);
}
static void ib_sh_regs(uint32_t reg, const uint32_t *v, uint32_t count) {
    ib_emit(pm4_compute(PM4_SET_SH_REG, count));
    ib_emit(reg - PM4_SET_SH_REG_START);
    for (uint32_t i = 0; i < count; ++i) ib_emit(v[i]);
}
/* PECTIN_POLARIS_STATS: where a process's GPU time went, printed at exit */
static struct {
    double prepare, record, gpu, finish;
    uint64_t commits, submits, asyncSubmits, dispatches, uploaded, staged;
    double hashT, readT, hostT;
    uint64_t hashed, readBytes, hostUp, hostDown;
    uint64_t sharedBack, sharedSame, managedBack, managedWritten, unreadWritten, zeroFilled;
} gStats;
/* What crosses PCIe: by kind (shared readbacks: by the kernel that wrote them) and buffer size. Holds gpuLock. */
static struct CopyStat {
    char name[56];
    uint64_t length, bytes, count;
} gCopyStats[256];
static uint32_t gCopyStatCount;
static const char *gFinishName; /* the operation being finished */
static int gStatsOn;
static void note_copy(const char *name, uint64_t length, uint64_t bytes) {
    if (!gStatsOn) return;
    uint32_t i = 0;
    while (i < gCopyStatCount && (gCopyStats[i].length != length || strncmp(gCopyStats[i].name, name, sizeof gCopyStats[i].name - 1))) ++i;
    if (i == gCopyStatCount) {
        if (i == sizeof gCopyStats / sizeof gCopyStats[0]) return;
        snprintf(gCopyStats[i].name, sizeof gCopyStats[i].name, "%s", name);
        gCopyStats[i].length = length;
        ++gCopyStatCount;
    }
    gCopyStats[i].bytes += bytes;
    ++gCopyStats[i].count;
}
static int copy_stat_order(const void *a, const void *b) {
    const struct CopyStat *x = a, *y = b;
    return x->bytes < y->bytes ? 1 : x->bytes > y->bytes ? -1 : 0;
}
static void print_stats(void) {
    fprintf(stderr,
            "[PectinPolaris] %llu commits, %llu submissions, %llu dispatches; upload %.1f ms (%.1f MiB, %.1f MiB "
            "of it staged), record %.1f ms, GPU wait %.1f ms, readback %.1f ms; %llu submissions not waited for\n",
            (unsigned long long)gStats.commits, (unsigned long long)gStats.submits,
            (unsigned long long)gStats.dispatches, gStats.prepare * 1e3, gStats.uploaded / 1048576.0,
            gStats.staged / 1048576.0, gStats.record * 1e3, gStats.gpu * 1e3, gStats.finish * 1e3,
            (unsigned long long)gStats.asyncSubmits);
    fprintf(stderr, "[PectinPolaris] all fence waits %.1f ms\n", gWaitAll * 1e3);
    fprintf(stderr, "[PectinPolaris] hashing %.1f ms (%.1f MiB), readback reads %.1f ms (%.1f MiB)\n",
            gStats.hashT * 1e3, gStats.hashed / 1048576.0, gStats.readT * 1e3, gStats.readBytes / 1048576.0);
    fprintf(stderr, "[PectinPolaris] host memory: %.1f MiB up, %.1f MiB down through it, CPU copies %.1f ms\n",
            gStats.hostUp / 1048576.0, gStats.hostDown / 1048576.0, gStats.hostT * 1e3);
    fprintf(stderr, "[PectinPolaris] read back: shared %.1f MiB (%.1f MiB of it unchanged); managed %.1f MiB of the "
                    "%.1f MiB written\n",
            gStats.sharedBack / 1048576.0, gStats.sharedSame / 1048576.0, gStats.managedBack / 1048576.0,
            gStats.managedWritten / 1048576.0);
    fprintf(stderr, "[PectinPolaris] shared buffers the app never asked for: %.1f MiB written, not read back\n",
            gStats.unreadWritten / 1048576.0);
    fprintf(stderr, "[PectinPolaris] new managed buffers nobody wrote: %.1f MiB of zeros not uploaded\n",
            gStats.zeroFilled / 1048576.0);
    qsort(gCopyStats, gCopyStatCount, sizeof gCopyStats[0], copy_stat_order);
    for (uint32_t i = 0; i < gCopyStatCount && i < 24; ++i)
        fprintf(stderr, "[PectinPolaris]  copied %9.1f MiB in %6llu, buffers of %llu bytes: %s\n",
                gCopyStats[i].bytes / 1048576.0, (unsigned long long)gCopyStats[i].count,
                (unsigned long long)gCopyStats[i].length, gCopyStats[i].name);
}
static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
static uint64_t hash_bytes_timed(const void *p, uint64_t n) {
    const double t0 = now_s();
    const uint64_t h = hash_bytes(p, n);
    gStats.hashT += now_s() - t0;
    gStats.hashed += n;
    return h;
}

/* PECTIN_POLARIS_PROFILE=1 (debug): every operation is its own submission,
 * timed from submit to fence; at exit, the time per kernel. Includes one
 * submit and wait per operation (see the fill/copy rows for that cost). */
enum { kProfMax = 256 };
static struct {
    char name[96];
    uint64_t count;
    double total, max;
} gProf[kProfMax];
static int gProfCount;
static void prof_add(const char *name, double dt) {
    int i = 0;
    while (i < gProfCount && strcmp(gProf[i].name, name)) ++i;
    if (i == gProfCount) {
        if (gProfCount == kProfMax) return;
        snprintf(gProf[gProfCount++].name, sizeof gProf[0].name, "%s", name);
    }
    gProf[i].count++;
    gProf[i].total += dt;
    if (dt > gProf[i].max) gProf[i].max = dt;
}
static int prof_cmp(const void *a, const void *b) {
    const double x = ((const typeof(gProf[0]) *)a)->total, y = ((const typeof(gProf[0]) *)b)->total;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void print_prof(void) {
    qsort(gProf, (size_t)gProfCount, sizeof gProf[0], prof_cmp);
    double all = 0;
    for (int i = 0; i < gProfCount; ++i) all += gProf[i].total;
    fprintf(stderr, "[PectinPolaris] PROFILE %.1f ms in all\n", all * 1e3);
    for (int i = 0; i < gProfCount && i < 30; ++i)
        fprintf(stderr, "[PectinPolaris] PROFILE %8.1f ms %5.1f%% %6llu x avg %7.1f us max %7.1f us  %s\n",
                gProf[i].total * 1e3, 100 * gProf[i].total / (all > 0 ? all : 1), (unsigned long long)gProf[i].count,
                gProf[i].total / gProf[i].count * 1e6, gProf[i].max * 1e6, gProf[i].name);
}
/* PECTIN_POLARIS_PROFILE=gpu: GPU timestamps (EVENT_WRITE_EOP, BOTTOM_OF_PIPE_TS, 64-bit GPU
 * clock) after every dispatch of a batch, so a kernel's time is measured inside the batch it
 * normally runs in, without a submission per operation. The clock is the reference: 27 MHz, Navi 100 MHz. */
enum { kTsMax = 512, kTsHz = 27000000, kTsHzGfx10 = 100000000 };
static int gTsMode = -1;
static struct {
    uint32_t n;
    uint64_t at;               /* VRAM offset of the batch's timestamp slots */
    const char *name[kTsMax];  /* name of dispatch i of the batch */
} gTs;
static const char *gTsNext;    /* set by record_op before a dispatch */
static int ts_mode(void) {
    if (gTsMode < 0) {
        const char *e = getenv("PECTIN_POLARIS_PROFILE");
        gTsMode = e && !strcmp(e, "gpu");
    }
    return gTsMode;
}
static void ts_emit(uint64_t mc) {
    ib_end_of_pipe(WF10_BOTTOM_OF_PIPE_TS, 0, 3, mc, 0); /* GFX8 has the same event numbers */
}
/* Host memory completion marker: the GPU's fence lands in VRAM, and the Pi's
 * PCIe can hand the GPU's earlier writes to host RAM to the memory system
 * after the CPU has already seen that fence (round 29: a 64 KiB copy into host
 * memory read back partly stale). So after copies into host memory the batch
 * ends with an end-of-pipe write of a sequence number to host memory (after
 * the L2 writeback), and the CPU waits for that word before reading. */
static uint32_t gHostSeq;
static void host_marker_emit(uint32_t seq) {
    const uint64_t mc = gHost.mc + gHost.bytes; /* the page after the staging area */
    ib_end_of_pipe(WF10_CACHE_FLUSH_AND_INV_TS, 1u << 15 | 1u << 17, 1, mc, seq); /* TC_WB + TC_ACTION */
}
/* The last packet of a submission (see gHostFence). */
static void host_fence_emit(void) {
    gHostFenceIb = 0;
    if (!gHostFenceOn) return;
    if (!++gHostFenceSeq) ++gHostFenceSeq;
    gHostFenceIb = gHostFenceSeq;
    ib_end_of_pipe(WF10_CACHE_FLUSH_AND_INV_TS, 1u << 15 | 1u << 17, 1, gHost.mc + gHost.bytes + kHostFenceAt,
                   gHostFenceIb); /* TC_WB + TC_ACTION */
}
static int host_marker_wait(uint32_t seq) {
    volatile uint32_t *m = (volatile uint32_t *)(gHost.cpu + gHost.bytes);
    const double t0 = now_s();
    for (;;) {
        __asm__ volatile("dc civac, %0\n\tdsb sy" ::"r"(m) : "memory");
        if (*m == seq) return 1;
        if (now_s() - t0 > 2.0) {
            polaris_log("host memory marker %u never arrived (have %u)", seq, *m);
            return 0;
        }
    }
}
static void gpu_ts_after_dispatch(void) {
    if (!ts_mode() || gTs.n + 1 >= kTsMax) return;
    if (!gTs.n) {
        /* slot 0: the batch's start (after the first dispatch was queued: CP is idle before it) */
        gTs.at = gSlotArena[gSlot] + kArenaBytes - kTsMax * 8u;
    }
    gTs.name[gTs.n] = gTsNext ? gTsNext : "(dispatch)";
    ts_emit(vram_mc(gTs.at + 8u * (gTs.n + 1)));
    gTs.n++;
}
static void ts_batch_start(void) {
    if (!ts_mode()) return;
    gTs.n = 0;
    gTs.at = gSlotArena[gSlot] + kArenaBytes - kTsMax * 8u;
    ts_emit(vram_mc(gTs.at));
}
static void ts_batch_done(void) {
    if (!ts_mode() || !gTs.n) return;
    uint64_t t[kTsMax];
    vram_read_begin();
    vram_read_any(t, gTs.at, 8u * (gTs.n + 1));
    for (uint32_t i = 0; i < gTs.n; ++i)
        if (t[i + 1] >= t[i]) prof_add(gTs.name[i], (double)(t[i + 1] - t[i]) / (gPol.gfx10 ? kTsHzGfx10 : kTsHz));
    gTs.n = 0;
}
static int batch_flush(void) {
    int ok = 1;
    if (gBatch.n) {
        host_fence_emit();
        while (gBatch.n & 7) ib_emit(pm4_type3(PM4_NOP, 0x3fff));
        polaris_log("submit: %u dwords, %u dispatches", gBatch.n, gBatch.dispatches);
        const int tsSlot = gSlot;
        const double t0 = now_s();
        ok = gpu_submit_and_wait(gBatch.dw, gBatch.n);
        gStats.gpu += now_s() - t0;
        if (ok) {
            const int cur = gSlot;
            gSlot = tsSlot; /* the timestamps are in the arena of the slot just run */
            ts_batch_done();
            gSlot = cur;
        }
        gTs.n = 0;
        gStats.submits++;
        gStats.dispatches += gBatch.dispatches;
    }
    gBatch.n = gBatch.dispatches = 0;
    gBatch.arena = 0;
    return ok;
}
/* Submits the batch without waiting (the end of a command buffer whose
 * results nobody reads back now); returns its fence, or 0 if nothing was
 * submitted. *ok is 0 on a failed submission. */
static uint32_t batch_flush_async(int *ok) {
    uint32_t fence = 0;
    *ok = 1;
    if (gBatch.n) {
        host_fence_emit();
        while (gBatch.n & 7) ib_emit(pm4_type3(PM4_NOP, 0x3fff));
        polaris_log("submit (async): %u dwords, %u dispatches", gBatch.n, gBatch.dispatches);
        fence = gpu_submit(gBatch.dw, gBatch.n);
        *ok = fence != 0;
        gTs.n = 0;
        gStats.submits++;
        gStats.asyncSubmits++;
        gStats.dispatches += gBatch.dispatches;
    }
    gBatch.n = gBatch.dispatches = 0;
    gBatch.arena = 0;
    return fence;
}
/* Copies the batch to the slot's host memory, behind the copy of its arena; returns the dwords to submit. */
static uint32_t host_list(const uint32_t *ib, uint32_t dwords, uint64_t *mc) {
    const uint64_t at = (uint64_t)gSlot * (kIbBytes + kArenaBytes);
    uint32_t p[kListPrefix];
    if (gBatch.arena) {
        const uint64_t src = gHostListsMc + at + kIbBytes, dst = vram_mc(gSlotArena[gSlot]);
        p[0] = pm4_type3(PM4_DMA_DATA, 5);
        p[1] = 3u << 20 | 3u << 29 | 1u << 31; /* through L2; CP_SYNC */
        p[2] = (uint32_t)src;
        p[3] = (uint32_t)(src >> 32);
        p[4] = (uint32_t)dst;
        p[5] = (uint32_t)(dst >> 32);
        p[6] = (uint32_t)gBatch.arena;
        p[7] = pm4_type3(PM4_NOP, 0x3fff);
    } else {
        for (int i = 0; i < kListPrefix; ++i) p[i] = pm4_type3(PM4_NOP, 0x3fff);
    }
    memcpy(gHostLists + at, p, sizeof p);
    memcpy(gHostLists + at + sizeof p, ib, 4ull * dwords);
    *mc = gHostListsMc + at;
    return dwords + kListPrefix;
}
/* Room for one dispatch with arenaBytes of tables and data (each piece
 * rounded to 256 bytes). */
static int batch_reserve(uint64_t arenaBytes) {
    if (!gBatch.n && !gBatch.arena) slot_ready(); /* a fresh batch: its slot's last submission must be done */
    if (gBatch.n + 96 + kListPrefix <= kIbBytes / 4 && gBatch.arena + arenaBytes <= kArenaBytes - (ts_mode() ? kTsMax * 8u : 0u)) return 1;
    return batch_flush();
}
/* Places data in the arena; returns its MC address. */
static uint64_t arena_put(const void *data, uint32_t length) {
    const uint64_t at = gSlotArena[gSlot] + gBatch.arena;
    if (gHostLists)
        memcpy(gHostLists + (uint64_t)gSlot * (kIbBytes + kArenaBytes) + kIbBytes + gBatch.arena, data, length);
    else
        vram_write_any(at, data, length); /* pads to 8 bytes; pieces are 256-byte aligned */
    gBatch.arena += (length + 255u) & ~255u;
    return vram_mc(at);
}
static uint64_t arena_need(uint32_t length) { return (length + 255u) & ~255u; }

/* A binding table entry: VRAM (MC) address and size of the buffer at a
 * Metal [[buffer(n)]] slot. */
typedef struct {
    uint64_t addr;
    uint32_t size;
} PolarisBinding;

/* Adds a dispatch of groups[0..2] threadgroups of the code at codeOffset with
 * the given binding table (batch_reserve first, with room for the table).
 * partial[i], if not 0, is the size of the last threadgroup in dimension i
 * (dispatchThreads: with a grid that isn't a multiple of the threadgroup
 * size). */
/* Set around batch_dispatch for a dispatch that may overlap the one before
 * it (a concurrent compute encoder with no memory barrier in between): no
 * wait for the previous dispatch and no cache invalidate. */
static int gDispatchConcurrent;
/* images: the kernel's texture and sampler descriptors, by slot (NULL if it has none) */
typedef struct {
    uint32_t texture[PACO_TEXTURE_SLOTS][PACO_TEXTURE_BYTES / 4];
    uint32_t sampler[PACO_SAMPLER_SLOTS][PACO_SAMPLER_BYTES / 4];
} PolarisImages;
static uint64_t batch_dispatch(uint64_t codeOffset, const struct paco_header *h, const PolarisBinding table[PACO_TABLE_SLOTS],
                               const PolarisImages *images, const uint32_t groups[3], const uint32_t partial[3]) {
    /* only the slots the kernel declares (up to the highest): every byte goes through the BAR */
    const uint32_t slots = paco_buffer_slots(h);
    uint32_t entries[PACO_TABLE_MAX_BYTES / 4];
    for (uint32_t s = 0; s < slots; ++s) {
        entries[4 * s] = (uint32_t)table[s].addr;
        entries[4 * s + 1] = (uint32_t)(table[s].addr >> 32);
        entries[4 * s + 2] = table[s].size;
        entries[4 * s + 3] = 0;
    }
    for (uint32_t s = 0; images && s < PACO_TEXTURE_SLOTS; ++s)
        if (h->texture_mask & (1u << s))
            memcpy((uint8_t *)entries + paco_texture_offset(h, s), images->texture[s], PACO_TEXTURE_BYTES);
    for (uint32_t s = 0; images && s < PACO_SAMPLER_SLOTS; ++s)
        if (h->sampler_mask & (1u << s))
            memcpy((uint8_t *)entries + paco_sampler_offset(h, s), images->sampler[s], PACO_SAMPLER_BYTES);
    const uint64_t tableMc = arena_put(entries, images ? paco_table_bytes(h) : slots * PACO_TABLE_ENTRY_BYTES);
    if (!gHostLists) vram_barrier();
    const int first = !gBatch.dispatches;
    if (first) ts_batch_start();
    static int fullSync = -1;
    if (fullSync < 0) fullSync = getenv("PECTIN_POLARIS_FULLSYNC") != NULL; /* debug: L2 too, every dispatch */
    const int overlap = gDispatchConcurrent && !first && !fullSync && !ts_mode(); /* GPU timestamps need one at a time */
    /* debug: PECTIN_POLARIS_CONCURRENT_SKIP bits for an overlapping dispatch:
     * 1 no wait for the previous one, 2 no cache invalidate (default 3) */
    static int skip = -1;
    if (skip < 0) skip = getenv("PECTIN_POLARIS_CONCURRENT_SKIP") ? atoi(getenv("PECTIN_POLARIS_CONCURRENT_SKIP")) : 3;
    /* With async submission the previous submission may still be running when this one starts
     * (the ring does not wait between indirect buffers), so the first dispatch waits too. */
    static int submitWait = -1; /* PECTIN_POLARIS_SUBMIT_WAIT=0: off (A/B only; consecutive submissions may overlap) */
    if (submitWait < 0) submitWait = !getenv("PECTIN_POLARIS_SUBMIT_WAIT") || atoi(getenv("PECTIN_POLARIS_SUBMIT_WAIT"));
    if ((gBatch.dispatches++ || (gAsyncSlots && submitWait)) && !(overlap && (skip & 1))) {
        /* the previous dispatch finishes before this one starts (Metal's
         * serial dispatch type, or a memory barrier): EVENT_WRITE CS_PARTIAL_FLUSH */
        ib_emit(pm4_type3(PM4_EVENT_WRITE, 0));
        ib_emit(7u | 4u << 8);
    }
    if (!(overlap && (skip & 2)) && gPol.gfx10) {
        gBatch.n += wf10_acquire(gBatch.dw + gBatch.n, first || fullSync);
    } else if (!(overlap && (skip & 2))) {
        ib_emit(pm4_type3(PM4_SURFACE_SYNC, 3));
        ib_emit(first || fullSync ? COHER_ALL : COHER_CU);
        ib_emit(0xffffffff);
        ib_emit(0);
        ib_emit(0x0a);
    }
    const uint64_t pgm = vram_mc(codeOffset);
    /* COMPUTE_NUM_THREAD_*: NUM_THREAD_FULL, NUM_THREAD_PARTIAL << 16 */
    const uint32_t start[6] = {0, 0, 0, h->local[0] | partial[0] << 16, h->local[1] | partial[1] << 16,
                               h->local[2] | partial[2] << 16};
    const uint32_t pgmLo[2] = {(uint32_t)(pgm >> 8), (uint32_t)(pgm >> 40) & 0xff};
    const uint32_t rsrc[2] = {h->rsrc1, h->rsrc2};
    const uint32_t limits[6] = {0, 0xffffffff, 0xffffffff, 0, 0xffffffff, 0xffffffff};
    uint32_t user[PACO_USER_SGPRS] = {(uint32_t)tableMc, (uint32_t)(tableMc >> 32), groups[0], groups[1], groups[2]};
    for (int i = 0; i < 3; ++i) /* the grid in threads */
        user[5 + i] = partial[i] ? (groups[i] - 1) * h->local[i] + partial[i] : groups[i] * h->local[i];
    ib_sh_regs(mmCOMPUTE_START_X, start, 6);
    ib_sh_regs(mmCOMPUTE_PGM_LO, pgmLo, 2);
    ib_sh_regs(mmCOMPUTE_PGM_RSRC1, rsrc, 2);
    /* the same for every dispatch: once per submission. Rewriting
     * COMPUTE_TMPRING_SIZE / STATIC_THREAD_MGMT while an overlapping dispatch
     * still runs may disturb it (PECTIN_POLARIS_LIMITS_EVERY=1: every dispatch) */
    static int limitsEvery = -1;
    if (limitsEvery < 0) limitsEvery = getenv("PECTIN_POLARIS_LIMITS_EVERY") != NULL;
    if (first || limitsEvery) ib_sh_regs(mmCOMPUTE_RESOURCE_LIMITS, limits, 6);
    if (first && gPol.gfx10) ib_sh_regs(WF10_COMPUTE_PGM_RSRC3, &(uint32_t){0}, 1);
    ib_sh_regs(mmCOMPUTE_USER_DATA_0, user, PACO_USER_SGPRS);
    ib_emit(pm4_compute(PM4_DISPATCH_DIRECT, 3));
    ib_emit(groups[0]);
    ib_emit(groups[1]);
    ib_emit(groups[2]);
    /* COMPUTE_SHADER_EN, PARTIAL_TG_EN, FORCE_START_AT_000 */
    ib_emit(1u << 0 | (partial[0] | partial[1] | partial[2] ? 1u << 1 : 0) | 1u << 2 |
            (gPol.gfx10 ? (uint32_t)WF10_ORDER_MODE : 0u));
    gpu_ts_after_dispatch();
    return tableMc;
}

static const char *gCopyTag; /* profile name of the copies being issued (staging), else by size */
/* Adds a GPU copy of rows of length bytes between any GPU (MC) addresses of any alignment: VRAM, or host
 * memory through the GART. dstEnd and srcEnd bound the buffers they are in; rows x pitch stays below 4 GiB. */
static int batch_copy_rows(uint64_t dst, uint64_t dstEnd, uint32_t dstPitch, uint64_t src, uint64_t srcEnd,
                           uint32_t srcPitch, uint64_t length, uint32_t rows) {
    static const uint32_t kFull[3] = {0, 0, 0};
    if (!batch_reserve(arena_need(PACO_TABLE_SLOTS * PACO_TABLE_ENTRY_BYTES) + arena_need(32))) return 0;
    PolarisBinding table[PACO_TABLE_SLOTS];
    memset(table, 0, sizeof table);
    const uint64_t dw = dst & ~3ull, sw = src & ~3ull;
    /* rows start at different bytes of a word when the pitch isn't whole words */
    const uint32_t lead = rows > 1 && (dstPitch & 3) ? 3 : (uint32_t)(dst & 3);
    const uint32_t threadsPerRow = (uint32_t)((lead + length + 3) / 4), local = gPol.copy.h.local[0];
    const uint32_t params[8] = {(uint32_t)(dst & 3), (uint32_t)(src & 3), (uint32_t)length, rows,
                                dstPitch, srcPitch, threadsPerRow, 0};
    table[0] = (PolarisBinding){dw, (uint32_t)(dstEnd - dw)};
    table[1] = (PolarisBinding){sw, (uint32_t)(srcEnd - sw)};
    table[2] = (PolarisBinding){arena_put(params, sizeof params), sizeof params};
    const uint32_t groups[3] = {(threadsPerRow + local - 1) / local, rows, 1};
    if (!gCopyTag) {
        gTsNext = rows > 1 ? "(blit copy rows)" : length < (64u << 10) ? "(blit copy <64K)" : length < (1u << 20) ? "(blit copy <1M)"
                  : length < (16u << 20) ? "(blit copy <16M)" : "(blit copy >=16M)";
    } else {
        gTsNext = gCopyTag;
    }
    batch_dispatch(gPol.copy.codeOffset, &gPol.copy.h, table, NULL, groups, kFull);
    return 1;
}
/* Adds a GPU fill of length bytes from any GPU address; dstEnd bounds the buffer. */
static int batch_fill(uint64_t dst, uint64_t dstEnd, uint64_t length, uint8_t value) {
    static const uint32_t kFull[3] = {0, 0, 0};
    if (!batch_reserve(arena_need(PACO_TABLE_SLOTS * PACO_TABLE_ENTRY_BYTES) + arena_need(32))) return 0;
    PolarisBinding table[PACO_TABLE_SLOTS];
    memset(table, 0, sizeof table);
    const uint64_t word = dst & ~3ull;
    const uint32_t first = (uint32_t)(dst & 3);
    const uint64_t threads = (first + length + 3) / 4, local = gPol.fill.h.local[0];
    const uint32_t params[4] = {first, (uint32_t)length, value * 0x01010101u, 0};
    table[0] = (PolarisBinding){word, (uint32_t)(dstEnd - word)};
    table[1] = (PolarisBinding){arena_put(params, sizeof params), sizeof params};
    const uint32_t groups[3] = {(uint32_t)((threads + local - 1) / local), 1, 1};
    gTsNext = "(blit fill)";
    batch_dispatch(gPol.fill.codeOffset, &gPol.fill.h, table, NULL, groups, kFull);
    return 1;
}
static int batch_copy_mc(uint64_t dst, uint64_t dstEnd, uint64_t src, uint64_t srcEnd, uint64_t length) {
    return batch_copy_rows(dst, dstEnd, 0, src, srcEnd, 0, length, 1);
}
static int batch_copy(uint64_t dst, uint64_t dstEnd, uint64_t src, uint64_t srcEnd, uint64_t length) {
    return batch_copy_mc(vram_mc(dst), vram_mc(dstEnd), vram_mc(src), vram_mc(srcEnd), length);
}

/* PECTIN_POLARIS_WATCH=<VRAM byte offset>[:<bytes>] (debug): after every
 * command buffer, reads that VRAM range (128 KiB by default) and reports the
 * first commits that change it, with the commit's operations and the VRAM
 * addresses they bind. For finding what overwrites a buffer. Up to four
 * ranges, separated by commas. */
enum { kWatchMax = 4 };
static int gWatchInit, gWatchCount, gWatchHaveSnap, gWatchReports;
static uint64_t gWatchAt[kWatchMax], gWatchLen[kWatchMax];
static uint8_t *gWatchSnap[kWatchMax], *gWatchNow[kWatchMax];
static uint32_t gWatchUploads[kWatchMax];
static void watch_note_upload(uint64_t dst, uint64_t n) {
    for (int w = 0; w < gWatchCount; ++w)
        if (dst < gWatchAt[w] + gWatchLen[w] && dst + n > gWatchAt[w]) ++gWatchUploads[w];
}

/* --- staging: buffers above the aperture (GPU-only VRAM) are filled and
 * read through this process's staging area, one GPU copy per chunk. Hold
 * gpuLock, outside a batch. --- */
/* Host memory as an upload ring (ring_upload): new buffers' bytes are written there and copied to VRAM by a
 * dispatch queued in the same submission as their readers, with no wait. Submissions not waited for may still read
 * [0, gRingHead), so the synchronous users of host memory below wait for the GPU first while it is in use. */
static uint64_t gRingHead;
static void ring_reset(void) {
    if (gRingHead) gpu_wait_idle();
    gRingHead = 0;
}
static int ring_upload(uint64_t dst, const void *src, uint64_t n) {
    const uint64_t need = (n + 255u) & ~255ull;
    if (!gHost.cpu || !n || need > gHost.bytes / 4) return 0;
    if (gRingHead + need > gHost.bytes) { /* wrap: what the ring held has been read */
        if (!batch_flush()) return 0;
        gpu_wait_idle();
        gRingHead = 0;
    }
    const uint64_t at = gRingHead;
    watch_note_upload(dst, n);
    const double t0 = now_s();
    host_write(at, src, n);
    gStats.hostT += now_s() - t0;
    gCopyTag = "(host ring upload copy)";
    const int ok = batch_copy_mc(vram_mc(dst), vram_mc(dst + ((n + 7) & ~7ull)), gHost.mc + at, gHost.mc + at + need, n);
    gCopyTag = NULL;
    if (!ok) return 0;
    gRingHead = at + need;
    gStats.staged += n;
    gStats.hostUp += n;
    return 1;
}

static int stage_upload(uint64_t dst, const void *src, uint64_t n) {
    const uint64_t stage = gPol.priv + kStageOffset;
    watch_note_upload(dst, n);
    if (!batch_flush()) return 0;
    ring_reset();
    if (gHost.cpu) {
        for (uint64_t done = 0; done < n;) {
            const uint64_t len = n - done < gHost.bytes ? n - done : gHost.bytes;
            const double t0 = now_s();
            host_write(0, (const uint8_t *)src + done, len);
            gStats.hostT += now_s() - t0;
            gCopyTag = "(host upload copy)";
            const int ok = batch_copy_mc(vram_mc(dst + done), vram_mc(dst + done + ((len + 7) & ~7ull)), gHost.mc,
                                         gHost.mc + gHost.bytes, len) &&
                           batch_flush();
            gCopyTag = NULL;
            if (!ok) return 0;
            done += len;
        }
        gStats.staged += n;
        gStats.hostUp += n;
        return 1;
    }
    for (uint64_t done = 0; done < n;) {
        const uint64_t len = n - done < kStageBytes ? n - done : kStageBytes;
        vram_write_any(stage, (const uint8_t *)src + done, len);
        vram_barrier();
        gCopyTag = "(staged upload copy)";
        const int ok = batch_copy(dst + done, dst + done + ((len + 7) & ~7ull), stage, stage + kStageBytes, len) &&
                       batch_flush();
        gCopyTag = NULL;
        if (!ok) return 0;
        done += len;
    }
    gStats.staged += n;
    return 1;
}
static int stage_download(void *dst, uint64_t src, uint64_t n) {
    const uint64_t stage = gPol.priv + kStageOffset;
    if (!batch_flush()) return 0;
    ring_reset();
    if (gHost.cpu) {
        for (uint64_t done = 0; done < n;) {
            const uint64_t len = n - done < gHost.bytes ? n - done : gHost.bytes;
            gCopyTag = "(host readback copy)";
            const uint32_t seq = ++gHostSeq;
            int ok = batch_copy_mc(gHost.mc, gHost.mc + gHost.bytes, vram_mc(src + done),
                                   vram_mc(src + done + ((len + 7) & ~7ull)), len);
            if (ok) host_marker_emit(seq);
            ok = ok && batch_flush() && host_marker_wait(seq);
            gCopyTag = NULL;
            if (!ok) return 0;
            const double t0 = now_s();
            host_read((uint8_t *)dst + done, 0, len);
            gStats.hostT += now_s() - t0;
            done += len;
        }
        gStats.hostDown += n;
        return 1;
    }
    for (uint64_t done = 0; done < n;) {
        const uint64_t len = n - done < kStageBytes ? n - done : kStageBytes;
        gCopyTag = "(staged readback copy)";
        const int ok = batch_copy(stage, stage + kStageBytes, src + done, src + done + ((len + 7) & ~7ull), len) &&
                       batch_flush();
        gCopyTag = NULL;
        if (!ok) return 0;
        vram_read_begin();
        vram_read_any((uint8_t *)dst + done, stage, len);
        done += len;
    }
    return 1;
}

static int load_kernel(PolarisKernel *k, const uint32_t *file, size_t words, uint64_t *codeOffset) {
    if (words * 4 < sizeof(struct paco_header)) return 0;
    memcpy(&k->h, file, sizeof k->h);
    if (k->h.magic != PACO_MAGIC || k->h.version != PACO_VERSION ||
        sizeof k->h / 4 + k->h.code_dw > words)
        return 0;
    k->codeOffset = *codeOffset;
    const uint32_t *code = file + sizeof k->h / 4;
    for (uint32_t i = 0; i < k->h.code_dw; ++i) *vram32(k->codeOffset + 4u * i) = code[i];
    *codeOffset += (k->h.code_dw * 4u + 255u) & ~255u; /* COMPUTE_PGM_LO is addr >> 8 */
    return 1;
}

static void host_close(void) {
    if (gHost.window) {
        IOConnectUnmapMemory64(gPol.conn, WF_MAP_HOST_WINDOW, mach_task_self(), (mach_vm_address_t)gHost.window);
        IOConnectCallScalarMethod(gPol.conn, WF_SEL_FREE, &gHost.windowOffset, 1, NULL, NULL);
        gHost.window = NULL;
    } else {
        if (gHost.cpu)
            IOConnectUnmapMemory64(gPol.conn, (uint32_t)(WF_MAP_HOSTALLOC + gHost.index) | (gHost.cached ? WF_MAP_CACHED : 0u),
                                   mach_task_self(), (mach_vm_address_t)gHost.cpu);
        IOConnectCallScalarMethod(gPol.conn, WF_SEL_HOSTFREE, &gHost.index, 1, NULL, NULL);
    }
    gHost.cpu = NULL;
}
/* WF_CAP_HOST_WINDOW: a block of the host window; fills gHost.cpu and .mc. in: bytes wanted, down to 2 MiB. */
static kern_return_t host_window_open(uint64_t *in) {
    uint64_t win[2] = {0, 0};
    uint32_t n = 2;
    kern_return_t kr = IOConnectCallScalarMethod(gPol.conn, WF_SEL_HOST, NULL, 0, win, &n);
    if (kr != KERN_SUCCESS || !win[1]) return kr ? kr : KERN_FAILURE;
    for (; *in >= (2u << 20); *in >>= 1) {
        uint64_t a[2] = {*in, WF_ALLOC_HOST};
        n = 1;
        kr = IOConnectCallScalarMethod(gPol.conn, WF_SEL_ALLOC, a, 2, &gHost.windowOffset, &n);
        if (kr == KERN_SUCCESS) break;
    }
    if (kr != KERN_SUCCESS) return kr;
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    kr = IOConnectMapMemory64(gPol.conn, WF_MAP_HOST_WINDOW, mach_task_self(), &addr, &size, kIOMapAnywhere);
    const uint64_t at = gHost.windowOffset - WF_HOST_OFFSET;
    if (kr != KERN_SUCCESS || at + *in > size) {
        IOConnectCallScalarMethod(gPol.conn, WF_SEL_FREE, &gHost.windowOffset, 1, NULL, NULL);
        return kr ? kr : KERN_FAILURE;
    }
    gHost.window = (volatile uint8_t *)addr;
    gHost.cpu = gHost.window + at;
    gHost.mc = win[0] + at; /* the window's GPU address is its bus address (WF_HOST_PROGRAM_AGP) */
    return KERN_SUCCESS;
}
/* CP DMA (PM4 DMA_DATA, GFX7+ layout as in Mesa's si_cp_dma.c): the command
 * processor's own copy engine, in pieces of up to 1 MiB. tcl2: through the
 * GPU's L2 (DST/SRC_SEL 3), else straight to memory (0). The last piece waits
 * for its writes (CP_SYNC, write confirm); the others don't. For copies
 * across PCIe, whose 4-byte shader stores make small transactions. */
static int batch_cp_dma(uint64_t dst, uint64_t src, uint64_t length, int tcl2) {
    const uint64_t piece = 1u << 20;
    for (uint64_t done = 0; done < length;) {
        const uint64_t n = length - done < piece ? length - done : piece;
        const int last = done + n == length;
        if (!batch_reserve(0)) return 0;
        const uint32_t sel = tcl2 ? 3u : 0u;
        ib_emit(pm4_type3(PM4_DMA_DATA, 5));
        ib_emit(sel << 20 | sel << 29 | (last ? 1u << 31 : 0u)); /* ENGINE ME, DST_SEL, SRC_SEL, CP_SYNC */
        ib_emit((uint32_t)(src + done));
        ib_emit((uint32_t)((src + done) >> 32));
        ib_emit((uint32_t)(dst + done));
        ib_emit((uint32_t)((dst + done) >> 32));
        ib_emit((uint32_t)n | (last ? 0u : 1u << (gPol.gfx10 ? 31 : 21))); /* BYTE_COUNT, DISABLE_WR_CONFIRM */
        gBatch.dispatches++;
        done += n;
    }
    return 1;
}

/* PECTIN_POLARIS_HOST_PERF=1 (diagnostic): after the host memory check,
 * times the PCIe DMA paths a GPU compositor would use: GPU copies of the
 * whole host region into VRAM and back (GPU only, best of 4), and the CPU's
 * side of each (memcpy plus cache maintenance). Prints one line each. */
static void host_perf(void) {
    const uint64_t n = gHost.bytes & ~0xfffull;
    const uint64_t stage = gPol.priv + kStageOffset;
    const uint64_t vstart = stage, vend = stage + kStageBytes;
    const uint64_t len = n < kStageBytes ? n : kStageBytes;
    double up = 1e9, down = 1e9, cw = 1e9, cr = 1e9;
    uint8_t *buf = malloc(len);
    if (!buf) return;
    memset(buf, 0x5a, len);
    for (int r = 0; r < 4; ++r) {
        double t = now_s();
        if (!batch_copy_mc(vram_mc(vstart), vram_mc(vend), gHost.mc, gHost.mc + gHost.bytes, len) || !batch_flush())
            break;
        t = now_s() - t;
        if (t < up) up = t;
        const uint32_t seq = ++gHostSeq;
        t = now_s();
        int ok = batch_copy_mc(gHost.mc, gHost.mc + gHost.bytes, vram_mc(vstart), vram_mc(vend), len);
        if (ok) host_marker_emit(seq);
        if (!ok || !batch_flush() || !host_marker_wait(seq)) break;
        t = now_s() - t;
        if (t < down) down = t;
        t = now_s();
        host_write(0, buf, len);
        t = now_s() - t;
        if (t < cw) cw = t;
        t = now_s();
        host_read(buf, 0, len);
        t = now_s() - t;
        if (t < cr) cr = t;
    }
    free(buf);
    /* the same copies by CP DMA: through L2, then straight to memory */
    double cpUp[2] = {1e9, 1e9}, cpDown[2] = {1e9, 1e9};
    for (int mode = 0; mode < 2; ++mode)
        for (int r = 0; r < 3; ++r) {
            double t = now_s();
            if (!batch_cp_dma(vram_mc(vstart), gHost.mc, len, !mode) || !batch_flush()) break;
            t = now_s() - t;
            if (t < cpUp[mode]) cpUp[mode] = t;
            const uint32_t seq = ++gHostSeq;
            t = now_s();
            int ok = batch_cp_dma(gHost.mc, vram_mc(vstart), len, !mode);
            if (ok) host_marker_emit(seq);
            if (!ok || !batch_flush() || !host_marker_wait(seq)) break;
            t = now_s() - t;
            if (t < cpDown[mode]) cpDown[mode] = t;
        }
    fprintf(stderr, "PERF host CP DMA %llu KiB: via L2 host->VRAM %.0f MB/s, VRAM->host %.0f MB/s; "
                    "direct host->VRAM %.0f MB/s, VRAM->host %.0f MB/s\n",
            (unsigned long long)(len >> 10), len / cpUp[0] / 1e6, len / cpDown[0] / 1e6, len / cpUp[1] / 1e6,
            len / cpDown[1] / 1e6);
    fprintf(stderr, "PERF host DMA %llu KiB: GPU host->VRAM %.0f MB/s, VRAM->host %.0f MB/s; "
                    "CPU into host memory %.0f MB/s, out of it %.0f MB/s\n",
            (unsigned long long)(len >> 10), len / up / 1e6, len / down / 1e6, len / cw / 1e6, len / cr / 1e6);
}

/* After the built-in kernels are loaded: get host memory (PECTIN_POLARIS_HOST
 * MiB, 16 by default, 0 for none) and check the GPU reads and writes it. */
static void host_open(void) {
    const char *e = getenv("PECTIN_POLARIS_HOST");
    uint64_t mib = e ? strtoull(e, NULL, 0) : 16;
    if (!mib) return;
    if (mib > 32) mib = 32;
    const char *m = getenv("PECTIN_POLARIS_HOST_MIN"); /* smaller copies stay CPU accesses over PCIe */
    gHost.minBytes = m ? strtoull(m, NULL, 0) : (16u << 10);
    const char *c = getenv("PECTIN_POLARIS_HOST_CACHED");
    gHost.cached = c && atoi(c);
    uint64_t in = mib << 20, out[2] = {0, 0};
    kern_return_t hk = KERN_FAILURE;
    if (gPol.caps & WF_CAP_HOST_WINDOW) {
        gHost.coherent = (gPol.caps & WF_CAP_COHERENT) != 0;
        gHost.cached = 1; /* the kernel maps the window cacheable on a coherent host, else write-combined */
        if (!gHost.coherent) gHost.cached = 0;
        hk = host_window_open(&in);
        if (hk != KERN_SUCCESS) {
            fprintf(stderr, "PectinPolaris: no host memory (host window 0x%x); using PCIe CPU copies\n", hk);
            gHost.coherent = 0;
            return;
        }
    } else if (gPol.caps & WF_CAP_HOSTALLOC) {
        /* contiguous RAM: after the desktop has been up a while a big block may
         * not be free, so try smaller ones down to 2 MiB */
        for (; in >= (2u << 20); in >>= 1) {
            uint32_t n = 2;
            hk = IOConnectCallScalarMethod(gPol.conn, WF_SEL_HOSTALLOC, &in, 1, out, &n);
            if (hk == KERN_SUCCESS) break;
        }
        if (hk != KERN_SUCCESS) {
            fprintf(stderr, "PectinPolaris: no host memory (HOSTALLOC 0x%x); using PCIe CPU copies\n", hk);
            return;
        }
        gHost.index = out[1];
        mach_vm_address_t addr = 0;
        mach_vm_size_t size = 0;
        if (IOConnectMapMemory64(gPol.conn, (uint32_t)(WF_MAP_HOSTALLOC + out[1]) | (gHost.cached ? WF_MAP_CACHED : 0u),
                                 mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS ||
            size < in) {
            fprintf(stderr, "PectinPolaris: can't map host memory; using PCIe CPU copies\n");
            host_close();
            return;
        }
        gHost.cpu = (volatile uint8_t *)addr;
        gHost.mc = out[0];
    } else {
        return; /* a kernel without host memory (or before ABI 1) */
    }
    mib = in >> 20;
    const uint64_t lists = 2ull * (kIbBytes + kArenaBytes);
    const int hostLists = gHost.coherent && in >= 4 * lists &&
                          (!getenv("PECTIN_POLARIS_HOST_LISTS") || atoi(getenv("PECTIN_POLARIS_HOST_LISTS")));
    gHost.bytes = in - 4096 - (hostLists ? lists : 0); /* then a page with the completion marker, and the lists */
    /* the kernel keeps host regions between clients: a marker left by an
     * earlier process must not match one of ours */
    gHostSeq = (uint32_t)mach_absolute_time() | 1u;
    {
        const uint32_t zero[2] = {0, 0};
        host_write(gHost.bytes, zero, sizeof zero);
    }
    /* check: host -> VRAM staging (read over the BAR), then VRAM -> host */
    enum { kCheck = 64u << 10 };
    uint32_t *a = malloc(kCheck), *b = malloc(kCheck);
    int ok = a && b;
    const uint64_t stage = gPol.priv + kStageOffset;
    for (uint32_t i = 0; ok && i < kCheck / 4; ++i) a[i] = 0x9e3779b9u * (i + 1) ^ (uint32_t)(uintptr_t)a;
    if (ok) {
        host_write(0, a, kCheck);
        ok = batch_copy_mc(vram_mc(stage), vram_mc(stage + kStageBytes), gHost.mc, gHost.mc + kCheck, kCheck) &&
             batch_flush();
        if (ok) vram_read_any(b, stage, kCheck);
        uint32_t bad = 0;
        while (ok && bad < kCheck / 4 && a[bad] == b[bad]) ++bad;
        if (ok && bad < kCheck / 4) {
            fprintf(stderr, "PectinPolaris: GPU reads of host memory are wrong from word %u (0x%08x, want 0x%08x)\n",
                    bad, b[bad], a[bad]);
            ok = 0;
        }
    }
    if (ok) {
        for (uint32_t i = 0; i < kCheck / 4; ++i) a[i] = ~a[i] * 3u;
        vram_write_any(stage, a, kCheck);
        vram_barrier();
        const uint32_t seq = ++gHostSeq;
        ok = batch_copy_mc(gHost.mc + kCheck, gHost.mc + 2 * kCheck, vram_mc(stage), vram_mc(stage + kStageBytes),
                           kCheck);
        if (ok) host_marker_emit(seq);
        ok = ok && batch_flush();
        if (ok && !host_marker_wait(seq)) {
            fprintf(stderr, "PectinPolaris: the host memory completion marker never arrived\n");
            ok = 0;
        }
        if (ok) host_read(b, kCheck, kCheck);
        uint32_t bad = 0;
        while (ok && bad < kCheck / 4 && a[bad] == b[bad]) ++bad;
        if (ok && bad < kCheck / 4) {
            uint32_t nbad = 0;
            for (uint32_t i = bad; i < kCheck / 4; ++i) nbad += a[i] != b[i];
            fprintf(stderr, "PectinPolaris: GPU writes to host memory are wrong: %u of %u words, first at word %u "
                            "(0x%08x, want 0x%08x)\n", nbad, kCheck / 4, bad, b[bad], a[bad]);
            ok = 0;
        }
    }
    free(a);
    free(b);
    if (!ok) {
        fprintf(stderr, "PectinPolaris: host memory disabled; using PCIe CPU copies\n");
        host_close();
        return;
    }
    if (gHost.coherent && (!getenv("PECTIN_POLARIS_HOST_FENCE") || atoi(getenv("PECTIN_POLARIS_HOST_FENCE")))) {
        const uint32_t zero[2] = {0, 0}; /* the last process's number may still be there */
        host_write(gHost.bytes + kHostFenceAt, zero, sizeof zero);
        gHostFenceOn = 1;
    }
    if (hostLists) {
        gHostListsMc = gHost.mc + gHost.bytes + 4096;
        gHostLists = (uint8_t *)(uintptr_t)gHost.cpu + gHost.bytes + 4096;
    }
    if (getenv("PECTIN_POLARIS_STATS") || getenv("PECTIN_POLARIS_TRACE"))
        fprintf(stderr, "[PectinPolaris] host memory: %llu MiB at GPU 0x%llx (%s), checked\n", (unsigned long long)mib,
                (unsigned long long)gHost.mc, gHost.coherent ? "cached, coherent" : gHost.cached ? "cached" : "write-combined");
    if (getenv("PECTIN_POLARIS_HOST_PERF")) host_perf();
}

/* Host memory is taken on first use (a commit, or a staged upload), not at
 * open: every process that merely lists Metal devices (WindowServer, Siri,
 * Spotlight...) opens this one, and each kept a 16 MiB region for its whole
 * life, so real clients got none. Holds gpuLock, with no batch pending. */
static void host_ensure(void) {
    static int tried;
    if (tried) return;
    tried = 1;
    host_open();
}

static int polaris_open(io_service_t service) {
    if (gPol.ready) return 1;
    if (IOServiceOpen(service, mach_task_self(), 0, &gPol.conn) != KERN_SUCCESS) return 0;
    uint64_t info[9] = {0};
    uint32_t n = 9;
    if (IOConnectCallScalarMethod(gPol.conn, WF_SEL_INFO, NULL, 0, info, &n) != KERN_SUCCESS || !info[0]) {
        polaris_log("the GPU is not running; run 'sudo windfall-amdgpu gfx-init' first");
        IOServiceClose(gPol.conn);
        gPol.conn = 0;
        return 0;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(gPol.conn, WF_MAP_VRAM, mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS ||
        info[4] + info[5] > size) {
        IOServiceClose(gPol.conn);
        gPol.conn = 0;
        return 0;
    }
    gPol.vram = (volatile uint8_t *)addr;
    gPol.abi = n >= 9 ? (uint32_t)info[7] : 0;
    gPol.caps = n >= 9 ? (uint32_t)info[8] : 0;
    gPol.gfx10 = (gPol.caps & WF_CAP_GFX10) != 0;
    gPol.gfx11 = (gPol.caps & WF_CAP_GFX11) != 0;
    gPol.gfx12 = (gPol.caps & WF_CAP_GFX12) != 0;
    paco_set_gfx(gPol.gfx12 ? PACO_GFX12 : gPol.gfx11 ? PACO_GFX11 : gPol.gfx10 ? PACO_GFX10 : PACO_GFX8);
    gPol.apertureBytes = size;
    gPol.vramBytes = info[1];
    gPol.fbMc = info[3];
    gPol.clientOffset = info[4];
    gPol.clientBytes = info[5];
    gPol.vramTotal = info[2] << 20;
    /* GPU-only VRAM above the aperture, if this kernel hands it out (an
     * older one ignores the flag and returns an aperture block) */
    uint64_t probe = 0;
    const char *highEnv = getenv("PECTIN_POLARIS_HIGH"); /* 0: aperture only, for comparisons */
    if ((!highEnv || atoi(highEnv)) && gPol.vramTotal > gPol.vramBytes + kTopReserve &&
        heap_alloc_in(1u << 16, WF_ALLOC_HIGH, &probe)) {
        if (probe >= gPol.vramBytes) gPol.highBytes = gPol.vramTotal - kTopReserve - gPol.vramBytes;
        heap_free(probe, 1u << 16);
    }
    if (!heap_alloc(kPrivateBytes, &gPol.priv)) {
        fprintf(stderr, "PectinPolaris: no VRAM for the command area (a kernel without ALLOC, or VRAM is full)\n");
        IOServiceClose(gPol.conn);
        gPol.conn = 0;
        return 0;
    }
    gSlotIb[0] = gPol.priv + kIbOffset;
    gSlotArena[0] = gPol.priv + kArenaOffset;
    {
        /* the second slot (PECTIN_POLARIS_ASYNC=0: one slot, every command buffer waited for) */
        const char *e = getenv("PECTIN_POLARIS_ASYNC");
        uint64_t second = 0;
        if ((!e || atoi(e)) && heap_alloc(kIbBytes + kArenaBytes, &second)) {
            gSlotIb[1] = second;
            gSlotArena[1] = second + kIbBytes;
            gAsyncSlots = 1;
        }
    }
    uint64_t code = gPol.priv + kCodeOffset;
    if (gPol.gfx12 ? !load_kernel(&gPol.fill, kNavi4FillPaco, sizeof kNavi4FillPaco / 4, &code) ||
                         !load_kernel(&gPol.copy, kNavi4CopyPaco, sizeof kNavi4CopyPaco / 4, &code)
        : gPol.gfx11 ? !load_kernel(&gPol.fill, kNavi3FillPaco, sizeof kNavi3FillPaco / 4, &code) ||
                         !load_kernel(&gPol.copy, kNavi3CopyPaco, sizeof kNavi3CopyPaco / 4, &code)
        : gPol.gfx10 ? !load_kernel(&gPol.fill, kNaviFillPaco, sizeof kNaviFillPaco / 4, &code) ||
                         !load_kernel(&gPol.copy, kNaviCopyPaco, sizeof kNaviCopyPaco / 4, &code)
                   : !load_kernel(&gPol.fill, kPolarisFillPaco, sizeof kPolarisFillPaco / 4, &code) ||
                         !load_kernel(&gPol.copy, kPolarisCopyPaco, sizeof kPolarisCopyPaco / 4, &code)) {
        fprintf(stderr, "PectinPolaris: built-in kernels are damaged\n");
        return 0;
    }
    vram_barrier();
    gPol.service = service;
    IOObjectRetain(service);
    snprintf(gPol.model, sizeof gPol.model, "AMD Radeon Graphics");
    CFTypeRef model = IORegistryEntryCreateCFProperty(service, CFSTR("model"), kCFAllocatorDefault, 0);
    if (model && CFGetTypeID(model) == CFStringGetTypeID())
        CFStringGetCString(model, gPol.model, sizeof gPol.model, kCFStringEncodingUTF8);
    if (model) CFRelease(model);
    IORegistryEntryGetRegistryEntryID(service, &gPol.registryID);
    gPol.ready = 1;
    polaris_trace_crashes();
    bar_width_from_env();
    if (getenv("PECTIN_POLARIS_STATS")) {
        gStatsOn = 1;
        atexit(print_stats);
    }
    polaris_log("opened: VRAM %llu MiB (aperture %llu MiB), client area %llu MiB at aperture offset 0x%llx, "
                "%llu MiB GPU-only above the aperture",
                (unsigned long long)(gPol.vramTotal >> 20), (unsigned long long)(gPol.vramBytes >> 20),
                (unsigned long long)(gPol.clientBytes >> 20), (unsigned long long)gPol.clientOffset,
                (unsigned long long)(gPol.highBytes >> 20));
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Buffers                                                                   */
/* ------------------------------------------------------------------------- */
@class PectinPolarisDevice;

@interface PectinPolarisBuffer : NSObject {
@public
    id _device;
    NSString *_label;
    uint8_t *_host;      /* host copy (shared and managed); NULL for private */
    uint64_t _hostBytes; /* bytes of _host: _allocLength, or _length for a client's memory */
    id _deallocator;     /* newBufferWithBytesNoCopy: _host is the client's; this block (or nil) frees it */
    BOOL _clientHost;    /* newBufferWithBytesNoCopy: _host is the client's, never freed here */
    BOOL _readOnlyHost;  /* ...and mapped read-only (a mmap'd file): it can't change, so no rehashing */
    uint64_t _length, _allocLength, _offset; /* VRAM offset */
    BOOL _high;          /* above the aperture: the CPU reaches it only through staging */
    NSUInteger _options;
    uint64_t _syncedHash; /* hash of the host copy when it last matched VRAM */
    BOOL _synced;
    uint64_t _preparedGen, _writtenGen; /* commits that uploaded it / that the GPU wrote it in */
    uint64_t _readGen, _writeOnlyGen; /* a commit that reads it / that only writes it (no upload) */
    uint64_t _writtenStart, _writtenEnd;
    id _heapOwner;       /* the heap it was made from (retained): its usedSize counts this buffer */
    BOOL _placed;        /* a part of that heap's own VRAM block (and its host copy), at _heapOffset */
    PectinPolarisBuffer *_block; /* that block, if it has a host copy; not retained: the heap keeps it */
    uint64_t *_chunkHash; /* of a shared heap's block, per kChunk: the host copy's hash when it last matched VRAM, */
    uint8_t *_chunkSynced; /* and whether it did. Its buffers may overlap, so they can't keep their own */
    BOOL _aliasable;     /* makeAliasable: no longer counted */
    uint64_t _heapOffset;
    /* MTLStorageModeManaged: the app says what it changed (didModifyRange:) and what it wants to read
     * (synchronizeResource:), so nothing is hashed, and nothing is read back unasked. */
    BOOL _managed;
    BOOL _managedNew;    /* not uploaded yet: all of it goes */
    BOOL _asked;         /* its -contents were asked for; under gDirtyLock */
    struct { uint64_t start, end; } *_dirty; /* the CPU's changes since the last upload; under gDirtyLock */
    uint32_t _dirtyCount, _dirtyCap;
    uint64_t _gpuStart, _gpuEnd; /* what the GPU wrote since the last readback */
    /* A shared buffer whose -contents nobody has called: the CPU can't see its memory, so it stays on the card. On a
     * heap's block it covers every buffer in it. Goes to NO under gpuLock, or under gDirtyLock before first GPU use. */
    BOOL _unread;
    BOOL _gpuUsed;       /* a command buffer has used it; under gDirtyLock */
    BOOL _vramSet;       /* its first contents are in VRAM */
    BOOL _hostSet;     /* newBufferWithBytes: _host isn't zeros */
}
- (void)gpuWroteFrom:(uint64_t)start to:(uint64_t)end;
@end
static os_unfair_lock gDirtyLock = OS_UNFAIR_LOCK_INIT;
static void heap_owner_uncount(id heap, uint64_t bytes);
enum { kChunk = 65536 };

/* The CPU's n bytes to VRAM, once the GPU is idle. */
static int upload_bytes(uint64_t offset, BOOL high, const uint8_t *host, uint64_t n) {
    if (high || (gHost.cpu && n >= gHost.minBytes)) {
        if (!stage_upload(offset, host, n)) {
            polaris_log("staged upload of %llu bytes failed", (unsigned long long)n);
            return 0;
        }
    } else {
        watch_note_upload(offset, n);
        vram_write_any(offset, host, n);
        vram_barrier();
    }
    gStats.uploaded += n;
    return 1;
}
/* Uploads the chunks of a shared heap's block that [start, end) touches and the CPU changed. */
static void block_upload(PectinPolarisBuffer *b, uint64_t start, uint64_t end) {
    BOOL idle = NO;
    for (uint64_t c = start / kChunk; c * kChunk < end; ++c) {
        const uint64_t at = c * kChunk, n = MIN((uint64_t)kChunk, b->_hostBytes - at);
        const uint64_t h = hash_bytes_timed(b->_host + at, n);
        if (b->_chunkSynced[c] && h == b->_chunkHash[c]) continue;
        if (!idle) gpu_wait_idle(); /* a command buffer still running may read the old contents */
        idle = YES;
        b->_chunkSynced[c] = (uint8_t)upload_bytes(b->_offset + at, b->_high, b->_host + at, n);
        b->_chunkHash[c] = h;
    }
}
/* [start, end) of the block was read back after the GPU wrote it (ok: whether that worked). */
static void block_read_back(PectinPolarisBuffer *b, uint64_t start, uint64_t end, BOOL ok) {
    for (uint64_t c = start / kChunk; c * kChunk < end; ++c) {
        const uint64_t at = c * kChunk, n = MIN((uint64_t)kChunk, b->_hostBytes - at);
        if (!ok) {
            b->_chunkSynced[c] = 0;
            continue;
        }
        const uint64_t h = hash_bytes_timed(b->_host + at, n);
        if (h == b->_chunkHash[c]) gStats.sharedSame += MIN(end, at + n) - MAX(start, at);
        b->_chunkHash[c] = h;
    }
}

/* --- managed buffers --- */
static BOOL managed_on(void) { /* PECTIN_POLARIS_MANAGED=0: treat them as shared, for comparisons */
    static int on = -1;
    if (on < 0) on = !getenv("PECTIN_POLARIS_MANAGED") || atoi(getenv("PECTIN_POLARIS_MANAGED"));
    return on != 0;
}
static void managed_init(PectinPolarisBuffer *b) {
    const NSUInteger mode = (b->_options >> MTLResourceStorageModeShift) & 0xf;
    b->_managed = b->_managedNew = b->_host && mode == MTLStorageModeManaged && managed_on();
}
/* The CPU changed [start, end). Ranges are only joined where they touch: the host copy between two of them may be older
 * than what the GPU wrote there. */
static void managed_dirty(PectinPolarisBuffer *b, uint64_t start, uint64_t end) {
    if (end > b->_hostBytes) end = b->_hostBytes;
    if (end <= start) return;
    os_unfair_lock_lock(&gDirtyLock);
    if (b->_dirtyCount && start <= b->_dirty[b->_dirtyCount - 1].end && end >= b->_dirty[b->_dirtyCount - 1].start) {
        b->_dirty[b->_dirtyCount - 1].start = MIN(start, b->_dirty[b->_dirtyCount - 1].start);
        b->_dirty[b->_dirtyCount - 1].end = MAX(end, b->_dirty[b->_dirtyCount - 1].end);
    } else {
        if (b->_dirtyCount == b->_dirtyCap) {
            b->_dirtyCap = b->_dirtyCap ? b->_dirtyCap * 2 : 4;
            b->_dirty = realloc(b->_dirty, b->_dirtyCap * sizeof *b->_dirty);
        }
        b->_dirty[b->_dirtyCount].start = start;
        b->_dirty[b->_dirtyCount++].end = end;
    }
    os_unfair_lock_unlock(&gDirtyLock);
}
static int private_write(PectinPolarisBuffer *b, uint64_t offset, const void *src, uint64_t n);
static int private_read(PectinPolarisBuffer *b, uint64_t offset, void *dst, uint64_t n);
/* Part of an 8-byte word, once the GPU is idle: the rest of the word stays as it is in VRAM. */
static int managed_upload_part(PectinPolarisBuffer *b, uint64_t start, uint64_t end) {
    uint8_t word[8];
    if (!private_read(b, start & ~7ull, word, 8)) return 0;
    memcpy(word + (start & 7), b->_host + start, end - start);
    return private_write(b, start & ~7ull, word, 8);
}
static int managed_upload_range(PectinPolarisBuffer *b, uint64_t start, uint64_t end) {
    int ok = 1;
    if (start & 7) {
        const uint64_t stop = MIN(end, (start + 7) & ~7ull);
        ok = managed_upload_part(b, start, stop);
        start = stop;
    }
    const uint64_t whole = end == b->_hostBytes ? end : end & ~7ull;
    if (ok && whole > start) {
        ok = upload_bytes(b->_offset + start, b->_high, b->_host + start, whole - start);
        start = whole;
    }
    if (ok && end > start) ok = managed_upload_part(b, start, end);
    return ok;
}
/* Before the GPU uses the buffer. Holds gpuLock. */
static void managed_upload(PectinPolarisBuffer *b, BOOL fresh) {
    os_unfair_lock_lock(&gDirtyLock);
    const uint32_t count = b->_dirtyCount;
    __typeof__(b->_dirty) ranges = b->_dirty;
    b->_dirty = NULL;
    b->_dirtyCount = b->_dirtyCap = 0;
    const BOOL zeros = fresh && b->_managedNew && !b->_asked && !b->_hostSet && !b->_clientHost && !count;
    os_unfair_lock_unlock(&gDirtyLock);
    if (zeros) {
        /* nobody can have written the host copy (MPSGraph's result buffers): no need to send its zeros over PCIe */
        b->_managedNew = !batch_fill(vram_mc(b->_offset), vram_mc(b->_offset + b->_allocLength), b->_allocLength, 0);
        gStats.zeroFilled += b->_allocLength;
    } else if (b->_managedNew) {
        note_copy("up, managed, new", b->_length, b->_hostBytes);
        if (fresh && gHost.cpu && (b->_high || b->_hostBytes >= gHost.minBytes) &&
            ring_upload(b->_offset, b->_host, b->_hostBytes)) {
            gStats.uploaded += b->_hostBytes;
            b->_managedNew = NO;
        } else {
            if (!fresh) gpu_wait_idle();
            b->_managedNew = !upload_bytes(b->_offset, b->_high, b->_host, b->_hostBytes);
        }
    } else if (count) {
        gpu_wait_idle(); /* a command buffer still running may read the old contents */
        for (uint32_t i = 0; i < count; ++i) {
            note_copy("up, managed, changed", b->_length, ranges[i].end - ranges[i].start);
            if (!managed_upload_range(b, ranges[i].start, ranges[i].end)) managed_dirty(b, ranges[i].start, ranges[i].end);
        }
    }
    free(ranges);
}
/* The host copy gets what the GPU wrote. Holds gpuLock. */
static void managed_read_back(PectinPolarisBuffer *b) {
    const uint64_t start = b->_gpuStart, end = b->_gpuEnd;
    if (end <= start) return;
    managed_upload(b, NO); /* the range may cover bytes the CPU changed since: they mustn't be lost */
    b->_gpuStart = b->_gpuEnd = 0;
    gpu_wait_idle(); /* an earlier command buffer that wrote it may still be running */
    [b gpuWroteFrom:start to:end];
}

/* --- shared buffers nobody has asked the contents of --- */
static BOOL unread_on(void) { /* PECTIN_POLARIS_UNREAD=0: read them back like any other, for comparisons */
    static int on = -1;
    if (on < 0) on = !getenv("PECTIN_POLARIS_UNREAD") || atoi(getenv("PECTIN_POLARIS_UNREAD"));
    return on != 0;
}
/* The buffer whose _unread counts: a heap's block, or b itself. */
static PectinPolarisBuffer *unread_root(PectinPolarisBuffer *b) { return b->_block ? b->_block : b; }
/* A command buffer is about to use b: whether it is still unread, which then only -contents under gpuLock changes. */
static BOOL unread_use(PectinPolarisBuffer *b) {
    PectinPolarisBuffer *root = unread_root(b);
    os_unfair_lock_lock(&gDirtyLock);
    root->_gpuUsed = YES;
    const BOOL unread = root->_unread;
    os_unfair_lock_unlock(&gDirtyLock);
    return unread;
}
/* First GPU use of an unread buffer: VRAM gets its initial bytes, zeros mostly. Queued before the commit's work. */
static void unread_prepare(PectinPolarisBuffer *b) {
    if (b->_vramSet) return;
    if (!b->_hostSet) {
        b->_vramSet = batch_fill(vram_mc(b->_offset), vram_mc(b->_offset + b->_allocLength), b->_allocLength, 0) != 0;
    } else if (gHost.cpu && (b->_high || b->_hostBytes >= gHost.minBytes) && ring_upload(b->_offset, b->_host, b->_hostBytes)) {
        gStats.uploaded += b->_hostBytes;
        b->_vramSet = YES;
    } else {
        b->_vramSet = upload_bytes(b->_offset, b->_high, b->_host, b->_hostBytes) != 0;
    }
}
/* The host copy catches up, and is kept in step from now on. Holds gpuLock, outside a batch. */
static void unread_take(PectinPolarisBuffer *b) {
    PectinPolarisBuffer *root = unread_root(b);
    if (!root->_unread) return;
    const uint64_t start = root->_gpuStart, end = root->_gpuEnd;
    root->_gpuStart = root->_gpuEnd = 0;
    if (end > start) {
        gpu_wait_idle();
        [root gpuWroteFrom:start to:end];
    }
    __atomic_store_n(&root->_unread, NO, __ATOMIC_RELEASE);
}

/* Read-only client memory above the aperture (a mmap'd model), for
 * PECTIN_POLARIS_VERIFY. Holds gpuLock or is set up before any commit. */
enum { kVerifyMax = 64 };
static PectinPolarisBuffer *gVerifyBufs[kVerifyMax];
static void verify_forget(PectinPolarisBuffer *b) {
    for (int i = 0; i < kVerifyMax; ++i)
        if (gVerifyBufs[i] == b) gVerifyBufs[i] = nil;
}

static id new_texture_on_buffer(PectinPolarisBuffer *b, MTLTextureDescriptor *desc, NSUInteger offset, NSUInteger bytesPerRow);

@implementation PectinPolarisBuffer
- (void)dealloc {
    if (_readOnlyHost && _high) { /* only those are in gVerifyBufs */
        os_unfair_lock_lock(&gPol.gpuLock);
        verify_forget(self);
        os_unfair_lock_unlock(&gPol.gpuLock);
    }
    if (!_placed) { /* else the heap's block goes with the heap */
        gpu_wait_idle(); /* the GPU may still use the block */
        heap_free(_offset, _allocLength);
    }
    if (_deallocator) {
        ((void (*)(id, void *, NSUInteger))block_invoke(_deallocator))(_deallocator, _host, (NSUInteger)_length);
        [_deallocator release];
    } else if (!_clientHost && !_placed) {
        free(_host);
    }
    free(_chunkHash);
    free(_chunkSynced);
    free(_dirty);
    if (_heapOwner && !_aliasable) heap_owner_uncount(_heapOwner, _allocLength);
    [_heapOwner release];
    [_label release];
    [_device release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    const char *n = protocol_getName(p);
    if (!strcmp(n, "MTLBuffer") || !strcmp(n, "MTLResource") || !strcmp(n, "MTLAllocation")) return YES;
    return [super conformsToProtocol:p];
}
- (void *)contents {
    if (!_host) return NULL;
    if (_managed) {
        os_unfair_lock_lock(&gDirtyLock);
        _asked = YES;
        os_unfair_lock_unlock(&gDirtyLock);
        return _host;
    }
    PectinPolarisBuffer *root = unread_root(self);
    if (!__atomic_load_n(&root->_unread, __ATOMIC_ACQUIRE)) return _host;
    os_unfair_lock_lock(&gDirtyLock);
    const BOOL used = root->_gpuUsed;
    if (!used) __atomic_store_n(&root->_unread, NO, __ATOMIC_RELEASE);
    os_unfair_lock_unlock(&gDirtyLock);
    if (used) {
        os_unfair_lock_lock(&gPol.gpuLock);
        unread_take(root);
        os_unfair_lock_unlock(&gPol.gpuLock);
    }
    return _host;
}
- (NSUInteger)length { return (NSUInteger)_length; }
- (uint64_t)gpuAddress { return vram_mc(_offset); }
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label {
    [_label release];
    _label = [label copy];
}
- (NSUInteger)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options >> MTLResourceStorageModeShift) & 0xf); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)(_options & 0xf); }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (NSUInteger)allocatedSize { return (NSUInteger)_allocLength; }
- (id)heap { return _heapOwner; }
- (id)iosurface { return nil; }
- (NSUInteger)iosurfacePlane { return 0; }
- (NSUInteger)heapOffset { return (NSUInteger)_heapOffset; }
- (BOOL)isAliasable { return _aliasable; }
- (void)makeAliasable {
    if (!_heapOwner || _aliasable) return;
    _aliasable = YES;
    heap_owner_uncount(_heapOwner, _allocLength);
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    return new_texture_on_buffer(self, desc, offset, bytesPerRow);
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)didModifyRange:(NSRange)range {
    if (_managed) managed_dirty(self, range.location, range.location + range.length);
    else _synced = NO;
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers { }

/* Before the GPU reads or writes the buffer, once per commit: VRAM gets the
 * host copy if it changed since they last matched. */
- (void)prepareForGPU {
    if (!_host || _preparedGen == gPol.commitGen) return;
    const BOOL fresh = !_preparedGen; /* no command buffer has used it yet */
    _preparedGen = gPol.commitGen;
    if (_managed) {
        managed_upload(self, fresh);
        return;
    }
    const BOOL unread = unread_use(self);
    if (unread) {
        unread_prepare(unread_root(self));
        return;
    }
    if (_block) {
        block_upload(_block, _heapOffset, _heapOffset + _hostBytes);
        return;
    }
    if (_readGen != gPol.commitGen) {
        /* only written (whole 8-byte words, by blits): nothing of the host
         * copy is needed in VRAM; the written range is read back after */
        _writeOnlyGen = gPol.commitGen;
        return;
    }
    if (_synced && _readOnlyHost) return;
    const uint64_t h = hash_bytes_timed(_host, _hostBytes);
    if (_synced && h == _syncedHash) return;
    if (!fresh) gpu_wait_idle(); /* a command buffer still running may read the old contents */
    static int ringOk = -1; /* PECTIN_POLARIS_RING=0: new buffers' uploads wait for the GPU as before (A/B) */
    if (ringOk < 0) ringOk = !getenv("PECTIN_POLARIS_RING") || atoi(getenv("PECTIN_POLARIS_RING"));
    if (fresh && ringOk && gHost.cpu && (_high || _hostBytes >= gHost.minBytes) && ring_upload(_offset, _host, _hostBytes)) {
        /* queued: copied by the GPU just before this commit's work */
        gStats.uploaded += _hostBytes;
    } else if (!upload_bytes(_offset, _high, _host, _hostBytes)) {
        return;
    }
    note_copy("up, shared", _length, _hostBytes);
    _syncedHash = h;
    _synced = YES;
}
/* An operation of this commit writes [start, end). */
- (void)willWriteFrom:(uint64_t)start to:(uint64_t)end {
    if (!_host || end <= start) return;
    if (_managed) {
        gStats.managedWritten += end - start;
        if (_gpuEnd <= _gpuStart) _gpuStart = start, _gpuEnd = end;
        else _gpuStart = MIN(_gpuStart, start), _gpuEnd = MAX(_gpuEnd, end);
        return;
    }
    PectinPolarisBuffer *root = unread_root(self);
    if (root->_unread) {
        const uint64_t at = _block ? _heapOffset : 0;
        gStats.unreadWritten += end - start;
        if (root->_gpuEnd <= root->_gpuStart) root->_gpuStart = at + start, root->_gpuEnd = at + end;
        else root->_gpuStart = MIN(root->_gpuStart, at + start), root->_gpuEnd = MAX(root->_gpuEnd, at + end);
        return;
    }
    if (_writtenGen != gPol.commitGen) {
        _writtenGen = gPol.commitGen;
        _writtenStart = start;
        _writtenEnd = end;
    }
    if (start < _writtenStart) _writtenStart = start;
    if (end > _writtenEnd) _writtenEnd = end;
}
/* After the commit's last submission: the host copy reads back what it wrote. */
- (void)finishCommit {
    if (_writtenGen != gPol.commitGen || _writtenEnd <= _writtenStart) return;
    const uint64_t start = _writtenStart, end = _writtenEnd;
    _writtenEnd = _writtenStart = 0;
    [self gpuWroteFrom:start to:end];
}
/* After the GPU wrote [start, end): the host copy reads it back. */
- (void)gpuWroteFrom:(uint64_t)start to:(uint64_t)end {
    if (!_host || end <= start) return;
    start &= ~7ull;
    end = (end + 7) & ~7ull;
    if (end > _hostBytes) end = _hostBytes;
    if (end <= start) return;
    PectinPolarisBuffer *block = _block ? _block : _chunkHash ? self : nil; /* a heap's block, or part of it */
    const uint64_t blockAt = _block ? _heapOffset : 0;
    if (_high || (gHost.cpu && end - start >= gHost.minBytes)) {
        if (!stage_download(_host + start, _offset + start, end - start)) {
            polaris_log("staged readback of %llu bytes failed", (unsigned long long)(end - start));
            _synced = NO;
            if (_managed) _gpuStart = start, _gpuEnd = end;
            if (block) block_read_back(block, blockAt + start, blockAt + end, NO);
            return;
        }
    } else {
        const double t0 = now_s();
        vram_read_begin();
        vram_read_parallel(_host + start, _offset + start, end - start);
        gStats.readT += now_s() - t0;
        gStats.readBytes += end - start;
    }
    if (_managed) {
        gStats.managedBack += end - start;
        note_copy("back, managed", _length, end - start);
        return;
    }
    gStats.sharedBack += end - start;
    note_copy(gFinishName ? gFinishName : "back, shared, first -contents", _length, end - start);
    if (block) {
        block_read_back(block, blockAt + start, blockAt + end, YES);
        return;
    }
    if (_writeOnlyGen == gPol.commitGen) {
        /* VRAM outside the written range never got the host copy */
        _synced = NO;
        return;
    }
    const uint64_t h = hash_bytes_timed(_host, _hostBytes);
    if (_synced && h == _syncedHash) gStats.sharedSame += end - start;
    _syncedHash = h;
    _synced = YES;
}
POLARIS_FORWARDING("MTLBuffer", "MTLResource")
@end

/* Whether any page of [p, p + n) is mapped writable in this process (llama.cpp
 * wraps its read-only mmap of the model file with newBufferWithBytesNoCopy:;
 * hashing 100+ MiB of it before every commit cost most of the time). */
static BOOL host_range_writable(const void *p, uint64_t n) {
    mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)p;
    const mach_vm_address_t end = a + n;
    while (a < end) {
        mach_vm_address_t r = a;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &r, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count,
                           &obj) != KERN_SUCCESS || r > a)
            return YES; /* unknown: assume it can change */
        if (info.protection & VM_PROT_WRITE) return YES;
        a = r + size;
    }
    return NO;
}

/* preferHigh: GPU-only VRAM above the aperture first (private buffers, big
 * or read-only host-backed ones), else the aperture first. */
static PectinPolarisBuffer *new_buffer(id device, NSUInteger length, NSUInteger options, int preferHigh) {
    if (!length || !gPol.ready) return nil;
    const uint64_t alloc = ((uint64_t)length + kAlign - 1) & ~(uint64_t)(kAlign - 1);
    uint64_t offset = 0;
    int high = 0;
    if (!heap_alloc_any(alloc, preferHigh, &offset, &high)) return nil;
    PectinPolarisBuffer *b = [[PectinPolarisBuffer alloc] init];
    b->_device = [device retain];
    b->_length = length;
    b->_allocLength = alloc;
    b->_offset = offset;
    b->_high = (BOOL)high;
    b->_options = options;
    const NSUInteger mode = (options >> MTLResourceStorageModeShift) & 0xf;
    if (mode != MTLStorageModePrivate) {
        b->_host = calloc(1, alloc);
        b->_hostBytes = alloc;
        if (!b->_host) {
            [b release];
            return nil;
        }
    }
    managed_init(b);
    b->_unread = b->_host && !b->_managed && unread_on();
    return b;
}

/* ------------------------------------------------------------------------- */
/* Textures and samplers                                                     */
/* ------------------------------------------------------------------------- */
/* A texture is rows of texels in a buffer (aco/paco_texture.c): one of its own in GPU-only VRAM, or the app's
 * (newTextureWithDescriptor:offset:bytesPerRow: of a buffer). Kernels reach it through a hardware descriptor made
 * here. Textures of their own have no host copy, whatever their storage mode: the CPU only gets at their texels
 * through replaceRegion: and getBytes:, which copy them. */
@interface PectinPolarisTexture : NSObject {
@public
    id _device;
    NSString *_label;
    PectinPolarisBuffer *_buf;      /* retained */
    uint64_t _base;                 /* offset of the texture in _buf */
    struct paco_texture_layout _layout;
    struct paco_texture_view _view;
    uint32_t _desc[PACO_TEXTURE_BYTES / 4];
    NSUInteger _options, _usage, _bytesPerRow; /* _bytesPerRow: of a texture on a buffer, else 0 */
    PectinPolarisTexture *_parent;  /* a view's (retained) */
    NSUInteger _parentLevel, _parentSlice;
}
@end

static uint32_t mip_size(uint32_t size, uint32_t level) { return size >> level ? size >> level : 1; }
static int is_cube(uint32_t type) { return type == PACO_TEX_CUBE || type == PACO_TEX_CUBE_ARRAY; }

/* The layout a descriptor asks for; NO with the reason in err if there is none. */
static BOOL texture_layout(MTLTextureDescriptor *desc, NSUInteger bytesPerRow, struct paco_texture_layout *l, char *err,
                           size_t errlen) {
    const NSUInteger n[6] = {[desc width], [desc height], [desc depth], [desc arrayLength], [desc mipmapLevelCount], bytesPerRow};
    for (int i = 0; i < 6; ++i)
        if (n[i] > (i == 5 ? UINT32_MAX : 65536)) {
            snprintf(err, errlen, "texture size out of range");
            return NO;
        }
    if ([desc sampleCount] > 1) {
        snprintf(err, errlen, "multisample textures are not supported");
        return NO;
    }
    memset(l, 0, sizeof *l);
    l->format = (uint32_t)[desc pixelFormat];
    l->type = (uint32_t)[desc textureType];
    l->width = (uint32_t)n[0];
    l->height = (uint32_t)n[1];
    l->depth = (uint32_t)n[2];
    l->layers = (uint32_t)n[3] * (is_cube(l->type) ? 6 : 1);
    l->levels = (uint32_t)n[4];
    return paco_texture_layout(l, (uint32_t)bytesPerRow, err, errlen);
}

/* A texture at base in buf (retained), or nil. */
static PectinPolarisTexture *new_texture_at(id device, MTLTextureDescriptor *desc, const struct paco_texture_layout *l,
                                            PectinPolarisBuffer *buf, uint64_t base) {
    PectinPolarisTexture *t = [[PectinPolarisTexture alloc] init];
    t->_device = [device retain];
    t->_buf = [buf retain];
    t->_base = base;
    t->_layout = *l;
    t->_options = (NSUInteger)[desc resourceOptions];
    t->_usage = (NSUInteger)[desc usage];
    const MTLTextureSwizzleChannels z = [desc swizzle];
    t->_view = (struct paco_texture_view){.format = l->format, .type = l->type, .levels = l->levels, .layers = l->layers,
                                          .swizzle = {z.red, z.green, z.blue, z.alpha}};
    if (!paco_texture_descriptor(l, &t->_view, vram_mc(buf->_offset + base), t->_desc)) {
        fprintf(stderr, "PectinPolaris: no descriptor for a texture of format %u, type %u\n", l->format, l->type);
        [t release];
        return nil;
    }
    return t;
}
static id new_texture_on_buffer(PectinPolarisBuffer *b, MTLTextureDescriptor *desc, NSUInteger offset, NSUInteger bytesPerRow) {
    struct paco_texture_layout l;
    char err[200] = "";
    if (!desc || !bytesPerRow || !texture_layout(desc, bytesPerRow, &l, err, sizeof err)) {
        fprintf(stderr, "PectinPolaris: texture on a buffer: %s\n", err[0] ? err : "no descriptor or bytesPerRow");
        return nil;
    }
    if (offset % PACO_TEX_BASE_ALIGN || offset > b->_length || l.size > b->_length - offset) {
        fprintf(stderr, "PectinPolaris: texture on a buffer: %llu bytes at %lu of %llu don't fit or aren't %d-byte aligned\n",
                (unsigned long long)l.size, (unsigned long)offset, (unsigned long long)b->_length, PACO_TEX_BASE_ALIGN);
        return nil;
    }
    PectinPolarisTexture *t = new_texture_at(b->_device, desc, &l, b, offset);
    if (!t) return nil;
    t->_options = b->_options;
    t->_bytesPerRow = bytesPerRow;
    return t;
}

/* Byte offset in the texture's buffer of texel (x, y) of a slice; slice counts array layers, cube faces, or the planes
 * of a 3D texture, from the view's first. */
static uint64_t texture_at(const PectinPolarisTexture *t, NSUInteger slice, NSUInteger level, uint64_t x, uint64_t y) {
    const uint32_t l = t->_view.first_level + (uint32_t)level;
    return t->_base + t->_layout.level[l].offset + (t->_view.first_layer + slice) * t->_layout.level[l].slice_bytes +
           y * t->_layout.level[l].pitch + x * t->_layout.bpp;
}
static uint32_t texture_pitch(const PectinPolarisTexture *t, NSUInteger level) {
    return t->_layout.level[t->_view.first_level + level].pitch;
}
static MTLSize texture_size(const PectinPolarisTexture *t, NSUInteger level) {
    const uint32_t l = t->_view.first_level + (uint32_t)level;
    return MTLSizeMake(mip_size(t->_layout.width, l), mip_size(t->_layout.height, l), mip_size(t->_layout.depth, l));
}
/* Whether a region is inside a level; says so on stderr if not. */
static BOOL texture_has(const PectinPolarisTexture *t, NSUInteger slice, NSUInteger level, MTLOrigin o, MTLSize s) {
    if (t && level < t->_view.levels && slice < t->_view.layers) {
        const MTLSize n = texture_size(t, level);
        if (o.x <= n.width && s.width <= n.width - o.x && o.y <= n.height && s.height <= n.height - o.y &&
            o.z <= n.depth && s.depth <= n.depth - o.z)
            return YES;
    }
    fprintf(stderr, "PectinPolaris: texture region %lu,%lu,%lu %lux%lux%lu of slice %lu, level %lu is outside the texture\n",
            (unsigned long)o.x, (unsigned long)o.y, (unsigned long)o.z, (unsigned long)s.width, (unsigned long)s.height,
            (unsigned long)s.depth, (unsigned long)slice, (unsigned long)level);
    return NO;
}

/* The CPU's copies to and from a buffer without a host copy, which the GPU isn't using. Hold gpuLock; offset
 * 8-byte aligned. */
static int private_write(PectinPolarisBuffer *b, uint64_t offset, const void *src, uint64_t n) {
    if (b->_high || (gHost.cpu && n >= gHost.minBytes)) return stage_upload(b->_offset + offset, src, n);
    vram_write_any(b->_offset + offset, src, n);
    vram_barrier();
    return 1;
}
static int private_read(PectinPolarisBuffer *b, uint64_t offset, void *dst, uint64_t n) {
    if (b->_high || (gHost.cpu && n >= gHost.minBytes)) return stage_download(dst, b->_offset + offset, n);
    vram_read_begin();
    vram_read_parallel(dst, b->_offset + offset, n);
    return 1;
}

/* replaceRegion: and getBytes: */
static BOOL texture_cpu_copy(PectinPolarisTexture *t, MTLRegion r, NSUInteger level, NSUInteger slice, void *bytes,
                             NSUInteger bytesPerRow, NSUInteger bytesPerImage, BOOL write) {
    if (!bytes || !r.size.width || !r.size.height || !r.size.depth || !texture_has(t, slice, level, r.origin, r.size)) return NO;
    const uint64_t rowBytes = (uint64_t)r.size.width * t->_layout.bpp, skip = (uint64_t)r.origin.x * t->_layout.bpp;
    const uint32_t pitch = texture_pitch(t, level);
    PectinPolarisBuffer *b = t->_buf;
    if (write && b->_readOnlyHost) return NO;
    /* whole rows go at once; the texels around a narrower region are read first and written back */
    const BOOL whole = r.size.width == texture_size(t, level).width;
    const NSUInteger maxRows = pitch < kStageBytes ? kStageBytes / pitch : 1;
    uint8_t *tmp = b->_host ? NULL : malloc((r.size.height < maxRows ? r.size.height : maxRows) * (uint64_t)pitch);
    if (!b->_host && !tmp) return NO;
    BOOL ok = YES;
    os_unfair_lock_lock(&gPol.gpuLock);
    host_ensure();
    gpu_wait_idle();
    unread_take(b);
    if (b->_managed) managed_read_back(b); /* so whole rows of the host copy are current */
    for (NSUInteger z = 0; z < r.size.depth && ok; ++z) {
        for (NSUInteger y = 0; y < r.size.height && ok; y += maxRows) {
            const NSUInteger rows = r.size.height - y < maxRows ? r.size.height - y : maxRows;
            const uint64_t at = texture_at(t, slice + r.origin.z + z, level, 0, r.origin.y + y);
            uint8_t *texels = b->_host ? b->_host + at : tmp;
            if (tmp && (!write || !whole)) ok = private_read(b, at, tmp, rows * (uint64_t)pitch);
            for (NSUInteger i = 0; i < rows && ok; ++i) {
                uint8_t *app = (uint8_t *)bytes + z * bytesPerImage + (y + i) * bytesPerRow, *row = texels + i * (uint64_t)pitch + skip;
                if (write) memcpy(row, app, rowBytes);
                else memcpy(app, row, rowBytes);
            }
            if (tmp && write && ok) ok = private_write(b, at, tmp, rows * (uint64_t)pitch);
            if (b->_managed && write) managed_dirty(b, at, at + (rows - 1) * (uint64_t)pitch + skip + rowBytes);
        }
    }
    os_unfair_lock_unlock(&gPol.gpuLock);
    free(tmp);
    if (!ok) fprintf(stderr, "PectinPolaris: copying a texture region %s the CPU failed\n", write ? "from" : "to");
    return ok;
}

@implementation PectinPolarisTexture
- (void)dealloc {
    [_buf release];
    [_parent release];
    [_label release];
    [_device release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    const char *n = protocol_getName(p);
    if (!strcmp(n, "MTLTexture") || !strcmp(n, "MTLResource") || !strcmp(n, "MTLAllocation")) return YES;
    return [super conformsToProtocol:p];
}
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label {
    [_label release];
    _label = [label copy];
}
- (NSUInteger)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options >> MTLResourceStorageModeShift) & 0xf); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)(_options & 0xf); }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (NSUInteger)allocatedSize { return (NSUInteger)_buf->_allocLength; }
- (id)heap { return _buf->_heapOwner; }
- (NSUInteger)heapOffset { return (NSUInteger)_buf->_heapOffset; }
- (BOOL)isAliasable { return _buf->_aliasable; }
- (void)makeAliasable { [_buf makeAliasable]; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (id)rootResource { return _parent ? (id)_parent : _bytesPerRow ? (id)_buf : nil; }
- (id)parentTexture { return _parent; }
- (NSUInteger)parentRelativeLevel { return _parentLevel; }
- (NSUInteger)parentRelativeSlice { return _parentSlice; }
- (id)buffer { return _bytesPerRow ? _buf : nil; }
- (NSUInteger)bufferOffset { return _bytesPerRow ? (NSUInteger)_base : 0; }
- (NSUInteger)bufferBytesPerRow { return _bytesPerRow; }
- (id)iosurface { return nil; }
- (NSUInteger)iosurfacePlane { return 0; }
- (NSUInteger)textureType { return _view.type; }
- (NSUInteger)pixelFormat { return _view.format; }
- (NSUInteger)width { return texture_size(self, 0).width; }
- (NSUInteger)height { return texture_size(self, 0).height; }
- (NSUInteger)depth { return texture_size(self, 0).depth; }
- (NSUInteger)mipmapLevelCount { return _view.levels; }
- (NSUInteger)sampleCount { return 1; }
- (NSUInteger)arrayLength { return is_cube(_view.type) ? _view.layers / 6 : _view.layers; }
- (MTLTextureUsage)usage { return (MTLTextureUsage)_usage; }
- (BOOL)isShareable { return NO; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)allowGPUOptimizedContents { return NO; }
- (NSInteger)compressionType { return 0; }
- (BOOL)isSparse { return NO; }
- (NSUInteger)firstMipmapInTail { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }
- (MTLTextureSwizzleChannels)swizzle {
    return (MTLTextureSwizzleChannels){_view.swizzle[0], _view.swizzle[1], _view.swizzle[2], _view.swizzle[3]};
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage {
    texture_cpu_copy(self, region, level, slice, (void *)bytes, bytesPerRow, bytesPerImage, YES);
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)bytesPerRow {
    texture_cpu_copy(self, region, level, 0, (void *)bytes, bytesPerRow, bytesPerRow * region.size.height, YES);
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    texture_cpu_copy(self, region, level, slice, bytes, bytesPerRow, bytesPerImage, NO);
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    texture_cpu_copy(self, region, level, 0, bytes, bytesPerRow, bytesPerRow * region.size.height, NO);
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format textureType:(NSUInteger)type levels:(NSRange)levels
                             slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)z {
    struct paco_texture_view v = {.format = (uint32_t)format, .type = (uint32_t)type, .swizzle = {z.red, z.green, z.blue, z.alpha}};
    PectinPolarisTexture *t = nil;
    if (levels.location <= _view.levels && levels.length <= _view.levels - levels.location &&
        slices.location <= _view.layers && slices.length <= _view.layers - slices.location) {
        v.first_level = _view.first_level + (uint32_t)levels.location;
        v.levels = (uint32_t)levels.length;
        v.first_layer = _view.first_layer + (uint32_t)slices.location;
        v.layers = (uint32_t)slices.length;
        t = [[PectinPolarisTexture alloc] init];
        if (paco_texture_descriptor(&_layout, &v, vram_mc(_buf->_offset + _base), t->_desc)) {
            t->_device = [_device retain];
            t->_buf = [_buf retain];
            t->_base = _base;
            t->_layout = _layout;
            t->_view = v;
            t->_options = _options;
            t->_usage = _usage;
            t->_bytesPerRow = _bytesPerRow;
            t->_parent = [self retain];
            t->_parentLevel = levels.location;
            t->_parentSlice = slices.location;
            return t;
        }
        [t release];
    }
    fprintf(stderr, "PectinPolaris: no view of a format %u, type %u texture as format %lu, type %lu\n", _view.format, _view.type,
            (unsigned long)format, (unsigned long)type);
    return nil;
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format textureType:(NSUInteger)type levels:(NSRange)levels slices:(NSRange)slices {
    return [self newTextureViewWithPixelFormat:format textureType:type levels:levels slices:slices swizzle:[self swizzle]];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format {
    return [self newTextureViewWithPixelFormat:format textureType:_view.type levels:NSMakeRange(0, _view.levels)
                                        slices:NSMakeRange(0, _view.layers)];
}
POLARIS_FORWARDING("MTLTexture", "MTLResource")
@end

@interface PectinPolarisSampler : NSObject {
@public
    id _device;
    NSString *_label;
    struct paco_sampler _state;
}
@end
@implementation PectinPolarisSampler
- (void)dealloc {
    [_label release];
    [_device release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    if (!strcmp(protocol_getName(p), "MTLSamplerState")) return YES;
    return [super conformsToProtocol:p];
}
- (id)device { return _device; }
- (NSString *)label { return _label; }
POLARIS_FORWARDING("MTLSamplerState")
@end

/* MTLHeap (MPSGraph allocates through heaps). A placement heap of private storage is a block of VRAM, and what is made
 * in it lies at the offset the app gives, so resources can share memory. Any other heap is a budget: each buffer or
 * texture is its own allocation, as from the device, and counts against the heap's size until it is freed or made
 * aliasable. */
@interface PectinPolarisHeap : NSObject {
@public
    id _device;
    NSString *_label;
    uint64_t _size;
    volatile uint64_t _used;
    NSUInteger _options; /* storage and CPU cache mode, as resource options */
    MTLHazardTrackingMode _hazard;
    MTLHeapType _type;
    PectinPolarisBuffer *_block; /* the memory of a placement heap, else nil: buffers that overlap share it */
}
@end
static void heap_owner_uncount(id heap, uint64_t bytes) {
    PectinPolarisHeap *h = heap;
    __atomic_fetch_sub(&h->_used, bytes, __ATOMIC_RELAXED);
}
/* length bytes of a heap; offset: where in a placement heap, or NSUIntegerMax. hostCopy: whether shared memory needs
 * its host copy (buffers do, textures don't). */
static PectinPolarisBuffer *heap_take_quiet(PectinPolarisHeap *h, uint64_t length, NSUInteger options, NSUInteger offset, BOOL hostCopy) {
    const uint64_t alloc = (length + kAlign - 1) & ~(uint64_t)(kAlign - 1);
    const BOOL placed = offset != NSUIntegerMax;
    if (!length || length > h->_size) return nil;
    if (placed ? offset > h->_size - length || offset % PACO_TEX_BASE_ALIGN
               : alloc > h->_size - MIN(h->_size, __atomic_load_n(&h->_used, __ATOMIC_RELAXED)))
        return nil;
    /* the heap's storage mode wins over the options' */
    const NSUInteger kMode = (NSUInteger)0xf << MTLResourceStorageModeShift;
    const NSUInteger opts = (options & ~kMode) | (h->_options & kMode);
    PectinPolarisBuffer *b;
    /* a texture has no host copy to keep in step with the block's, so in a shared heap it gets memory of its own */
    if (placed && h->_block && (hostCopy || !h->_block->_host)) {
        b = [[PectinPolarisBuffer alloc] init];
        b->_device = [h->_device retain];
        b->_length = length;
        b->_allocLength = MIN(alloc, h->_size - offset);
        b->_offset = h->_block->_offset + offset;
        b->_high = h->_block->_high;
        b->_placed = YES;
        if (h->_block->_host) {
            b->_host = h->_block->_host + offset;
            b->_hostBytes = b->_allocLength;
            b->_block = h->_block;
        }
    } else {
        const BOOL host = hostCopy && (opts & kMode) != MTLResourceStorageModePrivate;
        b = new_buffer(h->_device, (NSUInteger)length, host ? opts : MTLResourceStorageModePrivate,
                       !host || length > kDirectMaxBytes);
        if (!b) return nil;
    }
    b->_options = opts;
    b->_heapOffset = placed ? offset : 0;
    b->_heapOwner = [h retain];
    __atomic_fetch_add(&h->_used, b->_allocLength, __ATOMIC_RELAXED);
    return b;
}
static PectinPolarisBuffer *heap_take(PectinPolarisHeap *h, uint64_t length, NSUInteger options, NSUInteger offset, BOOL hostCopy) {
    PectinPolarisBuffer *b = heap_take_quiet(h, length, options, offset, hostCopy);
    if (!b)
        fprintf(stderr, "PectinPolaris: heap of %llu bytes (type %ld, options 0x%lx, %llu used): no room for %llu at %lld\n",
                (unsigned long long)h->_size, (long)h->_type, (unsigned long)h->_options,
                (unsigned long long)__atomic_load_n(&h->_used, __ATOMIC_RELAXED), (unsigned long long)length,
                offset == NSUIntegerMax ? -1ll : (long long)offset);
    return b;
}
/* A texture of the device (heap nil) or of a heap. */
static PectinPolarisTexture *new_texture(id device, PectinPolarisHeap *heap, MTLTextureDescriptor *desc, NSUInteger offset) {
    struct paco_texture_layout l;
    char err[200] = "no descriptor";
    if (!desc || !gPol.ready || !texture_layout(desc, 0, &l, err, sizeof err)) {
        fprintf(stderr, "PectinPolaris: texture: %s\n", err);
        return nil;
    }
    PectinPolarisBuffer *b = heap ? heap_take(heap, l.size, (NSUInteger)[desc resourceOptions], offset, NO)
                                  : new_buffer(device, (NSUInteger)l.size, MTLResourceStorageModePrivate, 1);
    if (!b) return nil;
    PectinPolarisTexture *t = new_texture_at(device, desc, &l, b, 0);
    if (t && heap) t->_options = b->_options;
    [b release];
    return t;
}
@implementation PectinPolarisHeap
- (void)dealloc {
    [_block release];
    [_label release];
    [_device release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    const char *n = protocol_getName(p);
    if (!strcmp(n, "MTLHeap") || !strcmp(n, "MTLAllocation")) return YES;
    return [super conformsToProtocol:p];
}
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label {
    [_label release];
    _label = [label copy];
}
- (NSUInteger)size { return (NSUInteger)_size; }
- (NSUInteger)usedSize { return (NSUInteger)__atomic_load_n(&_used, __ATOMIC_RELAXED); }
- (NSUInteger)currentAllocatedSize { return (NSUInteger)_size; }
- (NSUInteger)allocatedSize { return (NSUInteger)_size; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    (void)alignment;
    const uint64_t used = __atomic_load_n(&_used, __ATOMIC_RELAXED);
    return used < _size ? (NSUInteger)(_size - used) : 0;
}
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options >> MTLResourceStorageModeShift) & 0xf); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)(_options & 0xf); }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazard; }
- (MTLResourceOptions)resourceOptions { return (MTLResourceOptions)_options; }
- (MTLHeapType)type { return _type; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return heap_take(self, length, options, NSUIntegerMax, YES);
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    return heap_take(self, length, options, offset, YES);
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)desc { return new_texture(_device, self, desc, NSUIntegerMax); }
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    return new_texture(_device, self, desc, offset);
}
POLARIS_FORWARDING("MTLHeap", "MTLAllocation")
@end

/* ------------------------------------------------------------------------- */
/* Command queue, command buffer, blit encoder                               */
/* ------------------------------------------------------------------------- */
typedef enum { OpFill, OpCopy, OpCopyRows, OpDispatch, OpSync } PolarisOpKind;
struct PolarisDispatch;
typedef struct {
    PolarisOpKind kind;
    PectinPolarisBuffer *dst, *src; /* retained */
    uint64_t dstOffset, srcOffset, length;
    uint32_t rows, dstPitch, srcPitch; /* OpCopyRows: rows of length bytes */
    uint8_t value;
    struct PolarisDispatch *dispatch; /* OpDispatch: owned */
} PolarisOp;
static void free_dispatch(struct PolarisDispatch *d);

@interface PectinPolarisCommandQueue : NSObject {
@public
    id _device;
    NSString *_label;
    /* Command buffers run in the order they were enqueued (or committed, if
     * never enqueued), as on any Metal queue, even when the app commits them
     * from several threads in another order (llama.cpp does). */
    pthread_mutex_t _orderLock;
    pthread_cond_t _orderCond;
    uint64_t _lastSeq, _doneSeq;
}
@end

@interface PectinPolarisCommandBuffer : NSObject {
@public
    PectinPolarisCommandQueue *_queue;
    NSString *_label;
    PolarisOp *_ops;
    uint32_t _opCount, _opCap;
    NSMutableArray *_completedHandlers, *_scheduledHandlers;
    MTLCommandBufferStatus _status;
    NSError *_error;
    BOOL _encoding, _encodeFailed;
    CFTimeInterval _gpuStart, _gpuEnd;
    uint64_t _seq; /* place in the queue's order; 0 until enqueued */
    uint32_t _fence; /* submitted and not waited for (commit): complete once this fence passes */
    BOOL _pending;
    NSMutableDictionary *_userDictionary; /* MPS keeps per-command-buffer state here (made on first use) */
}
- (void)addOp:(PolarisOp)op;
@end

@interface PectinPolarisBlitEncoder : NSObject {
@public
    PectinPolarisCommandBuffer *_cb; /* not retained: the command buffer outlives encoding */
    NSString *_label;
}
@end

static CFTimeInterval host_seconds(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom * 1e-9;
}

@implementation PectinPolarisBlitEncoder
- (void)dealloc {
    [_label release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    const char *n = protocol_getName(p);
    if (!strcmp(n, "MTLBlitCommandEncoder") || !strcmp(n, "MTLCommandEncoder")) return YES;
    return [super conformsToProtocol:p];
}
- (id)device { return _cb->_queue->_device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label {
    [_label release];
    _label = [label copy];
}
/* The blit kernels take 32-bit lengths: longer fills and copies go in pieces. llama.cpp clears its KV cache with one fill,
 * 4 GiB for a 131072-token context, which cleared nothing. */
enum { kBlitPiece = 1u << 30 };
- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value {
    PectinPolarisBuffer *b = buffer;
    if (!b || !range.length || range.location + range.length > b->_length) return;
    for (NSUInteger at = 0; at < range.length; at += kBlitPiece)
        [_cb addOp:(PolarisOp){.kind = OpFill, .dst = [b retain], .dstOffset = range.location + at,
                               .length = range.length - at < kBlitPiece ? range.length - at : kBlitPiece, .value = value}];
}
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so toBuffer:(id)dst destinationOffset:(NSUInteger)dO
                  size:(NSUInteger)size {
    PectinPolarisBuffer *s = src, *d = dst;
    if (!s || !d || !size || so + size > s->_length || dO + size > d->_length) return;
    for (NSUInteger at = 0; at < size; at += kBlitPiece)
        [_cb addOp:(PolarisOp){.kind = OpCopy, .dst = [d retain], .src = [s retain], .dstOffset = dO + at, .srcOffset = so + at,
                               .length = size - at < kBlitPiece ? size - at : kBlitPiece}];
}
/* Rows of bytes between two buffers, in pieces whose offsets stay well inside the copy kernel's 32 bits. */
- (void)copyRows:(uint64_t)rows of:(uint64_t)rowBytes from:(PectinPolarisBuffer *)src at:(uint64_t)so pitch:(uint64_t)srcPitch
              to:(PectinPolarisBuffer *)dst at:(uint64_t)dO pitch:(uint64_t)dstPitch {
    const uint64_t pitch = srcPitch > dstPitch ? srcPitch : dstPitch;
    const uint64_t most = pitch > (1u << 30) ? 1 : pitch ? (1u << 30) / pitch : rows;
    for (uint64_t at = 0; at < rows; at += most) {
        const uint64_t n = rows - at < most ? rows - at : most;
        [_cb addOp:(PolarisOp){.kind = OpCopyRows, .dst = [dst retain], .src = [src retain], .dstOffset = dO + at * dstPitch,
                               .srcOffset = so + at * srcPitch, .length = rowBytes, .rows = (uint32_t)n,
                               .dstPitch = n > 1 ? (uint32_t)dstPitch : 0, .srcPitch = n > 1 ? (uint32_t)srcPitch : 0}];
    }
}
/* A texture region to or from a buffer. */
- (void)copyTexture:(PectinPolarisTexture *)t slice:(NSUInteger)slice level:(NSUInteger)level origin:(MTLOrigin)o
               size:(MTLSize)size buffer:(PectinPolarisBuffer *)b offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
      bytesPerImage:(NSUInteger)bytesPerImage toTexture:(BOOL)toTexture {
    if (!size.width || !size.height || !size.depth) return;
    if (!b || !texture_has(t, slice, level, o, size)) {
        _cb->_encodeFailed = YES;
        return;
    }
    const uint64_t rowBytes = (uint64_t)size.width * t->_layout.bpp;
    const uint64_t last = (uint64_t)(size.depth - 1) * bytesPerImage + (uint64_t)(size.height - 1) * bytesPerRow + rowBytes;
    if (offset > b->_length || last > b->_length - offset) {
        fprintf(stderr, "PectinPolaris: blit between a texture and a buffer: %llu bytes at %lu are outside the buffer's %llu\n",
                (unsigned long long)last, (unsigned long)offset, (unsigned long long)b->_length);
        _cb->_encodeFailed = YES;
        return;
    }
    const uint32_t pitch = texture_pitch(t, level);
    for (NSUInteger z = 0; z < size.depth; ++z) {
        const uint64_t at = texture_at(t, slice + o.z + z, level, o.x, o.y), bat = offset + (uint64_t)z * bytesPerImage;
        if (toTexture) [self copyRows:size.height of:rowBytes from:b at:bat pitch:bytesPerRow to:t->_buf at:at pitch:pitch];
        else [self copyRows:size.height of:rowBytes from:t->_buf at:at pitch:pitch to:b at:bat pitch:bytesPerRow];
    }
}
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bytesPerRow
    sourceBytesPerImage:(NSUInteger)bytesPerImage sourceSize:(MTLSize)size toTexture:(id)dst
       destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin {
    [self copyTexture:dst slice:slice level:level origin:origin size:size buffer:src offset:so bytesPerRow:bytesPerRow
        bytesPerImage:bytesPerImage toTexture:YES];
}
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bytesPerRow
    sourceBytesPerImage:(NSUInteger)bytesPerImage sourceSize:(MTLSize)size toTexture:(id)dst
       destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
                options:(NSUInteger)options {
    (void)options; /* depth and stencil parts of combined formats, which there are none of */
    [self copyTexture:dst slice:slice level:level origin:origin size:size buffer:src offset:so bytesPerRow:bytesPerRow
        bytesPerImage:bytesPerImage toTexture:YES];
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin
             sourceSize:(MTLSize)size toBuffer:(id)dst destinationOffset:(NSUInteger)dO
    destinationBytesPerRow:(NSUInteger)bytesPerRow destinationBytesPerImage:(NSUInteger)bytesPerImage {
    [self copyTexture:src slice:slice level:level origin:origin size:size buffer:dst offset:dO bytesPerRow:bytesPerRow
        bytesPerImage:bytesPerImage toTexture:NO];
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin
             sourceSize:(MTLSize)size toBuffer:(id)dst destinationOffset:(NSUInteger)dO
    destinationBytesPerRow:(NSUInteger)bytesPerRow destinationBytesPerImage:(NSUInteger)bytesPerImage options:(NSUInteger)options {
    (void)options;
    [self copyTexture:src slice:slice level:level origin:origin size:size buffer:dst offset:dO bytesPerRow:bytesPerRow
        bytesPerImage:bytesPerImage toTexture:NO];
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so
             sourceSize:(MTLSize)size toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)dO {
    PectinPolarisTexture *s = src, *d = dst;
    if (!size.width || !size.height || !size.depth) return;
    if (!texture_has(s, ss, sl, so, size) || !texture_has(d, ds, dl, dO, size) || s->_layout.bpp != d->_layout.bpp) {
        _cb->_encodeFailed = YES;
        return;
    }
    for (NSUInteger z = 0; z < size.depth; ++z)
        [self copyRows:size.height of:(uint64_t)size.width * s->_layout.bpp
                  from:s->_buf at:texture_at(s, ss + so.z + z, sl, so.x, so.y) pitch:texture_pitch(s, sl)
                    to:d->_buf at:texture_at(d, ds + dO.z + z, dl, dO.x, dO.y) pitch:texture_pitch(d, dl)];
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)slices levelCount:(NSUInteger)levels {
    const MTLOrigin zero = {0, 0, 0};
    for (NSUInteger l = 0; l < levels; ++l)
        for (NSUInteger i = 0; i < slices; ++i) {
            const MTLSize size = src && sl + l < ((PectinPolarisTexture *)src)->_view.levels ? texture_size(src, sl + l)
                                                                                             : MTLSizeMake(1, 1, 1);
            [self copyFromTexture:src sourceSlice:ss + i sourceLevel:sl + l sourceOrigin:zero sourceSize:size toTexture:dst
                 destinationSlice:ds + i destinationLevel:dl + l destinationOrigin:zero];
        }
}
- (void)copyFromTexture:(id)src toTexture:(id)dst {
    PectinPolarisTexture *s = src, *d = dst;
    if (!s || !d) return;
    /* the levels of the larger texture that the other one's largest matches, and on */
    NSUInteger sl = 0, dl = 0;
    while (sl + 1 < s->_view.levels && texture_size(s, sl).width > texture_size(d, 0).width) ++sl;
    while (dl + 1 < d->_view.levels && texture_size(d, dl).width > texture_size(s, 0).width) ++dl;
    [self copyFromTexture:s sourceSlice:0 sourceLevel:sl toTexture:d destinationSlice:0 destinationLevel:dl
               sliceCount:MIN(s->_view.layers, d->_view.layers) levelCount:MIN(s->_view.levels - sl, d->_view.levels - dl)];
}
- (void)generateMipmapsForTexture:(id)t {
    (void)t;
    fprintf(stderr, "PectinPolaris: generateMipmapsForTexture: is not supported\n");
    _cb->_encodeFailed = YES;
}
/* Only managed buffers wait for it; textures of their own are read from VRAM by getBytes:. */
- (void)synchronizeResource:(id)resource {
    PectinPolarisBuffer *b = [resource isKindOfClass:[PectinPolarisTexture class]] ? ((PectinPolarisTexture *)resource)->_buf
                                                                                   : resource;
    if (b && b->_managed) [_cb addOp:(PolarisOp){.kind = OpSync, .dst = [b retain]}];
}
- (void)synchronizeTexture:(id)t slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)slice;
    (void)level;
    [self synchronizeResource:t];
}
- (void)optimizeContentsForGPUAccess:(id)t slice:(NSUInteger)slice level:(NSUInteger)level { (void)t; (void)slice; (void)level; }
- (void)optimizeContentsForCPUAccess:(id)t slice:(NSUInteger)slice level:(NSUInteger)level { (void)t; (void)slice; (void)level; }
- (void)optimizeContentsForGPUAccess:(id)resource { (void)resource; }
- (void)optimizeContentsForCPUAccess:(id)resource { (void)resource; }
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup { }
- (void)updateFence:(id)fence { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
- (void)endEncoding { _cb->_encoding = NO; }
POLARIS_FORWARDING("MTLBlitCommandEncoder", "MTLCommandEncoder")
@end

/* ------------------------------------------------------------------------- */
/* Compute pipelines                                                         */
/* ------------------------------------------------------------------------- */
/* paco_compile fixes the threadgroup size, so a pipeline keeps one compiled
 * variant per threadgroup size it is dispatched with. */
enum { kMaxVariants = 32, kMaxLds = 65536 };
typedef struct {
    struct paco_header h;
    uint32_t tgLen[PACO_MAX_TG_BUFFERS]; /* setThreadgroupMemoryLength: lengths it was compiled for */
    uint64_t codeOffset, codeBytes; /* heap allocation */
} PolarisVariant;

static pthread_mutex_t gCompileLock = PTHREAD_MUTEX_INITIALIZER; /* paco_compile isn't thread-safe */

@interface PectinPolarisComputePipeline : NSObject {
@public
    id _device;
    NSString *_label;
    NSData *_air;
    struct mf_air_linked_function *_linked; /* the descriptor's linkedFunctions, copied */
    uint32_t _linkedCount;
    char *_name;
    PolarisVariant _variants[kMaxVariants];
    uint32_t _variantCount;
    NSUInteger _maxThreads;
    uint32_t _lds;
    uint32_t _tgMask; /* [[threadgroup(n)]] buffer arguments */
}
@end

/* VRAM for a variant's code, filled: in the CPU's aperture, or (when buffers filled it: Geekbench) above it
 * through staging. */
static int code_alloc(PolarisVariant *v, const struct paco_kernel *k) {
    if (heap_alloc(v->codeBytes, &v->codeOffset)) {
        for (uint32_t i = 0; i < k->h.code_dw; ++i) *vram32(v->codeOffset + 4u * i) = k->code[i];
        vram_barrier();
        return 1;
    }
    if (!gPol.highBytes || !heap_alloc_in(v->codeBytes, WF_ALLOC_HIGH, &v->codeOffset)) return 0;
    os_unfair_lock_lock(&gPol.gpuLock);
    host_ensure();
    const int ok = stage_upload(v->codeOffset, k->code, (uint64_t)k->h.code_dw * 4u);
    os_unfair_lock_unlock(&gPol.gpuLock);
    if (!ok) heap_free(v->codeOffset, v->codeBytes);
    return ok;
}

/* Copies a compiled kernel into VRAM as the pipeline's next variant (under gCompileLock). NULL with a
 * reason in err if it can't run. */
static const PolarisVariant *install_variant(PectinPolarisComputePipeline *p, const struct paco_kernel *k,
                                             const uint32_t *tgLen, CFTimeInterval t0, char *err, size_t errlen) {
    const uint32_t *l = k->h.local;
    PolarisVariant v = {.h = k->h, .codeBytes = ((uint64_t)k->h.code_dw * 4 + kAlign - 1) & ~(uint64_t)(kAlign - 1)};
    if (tgLen) memcpy(v.tgLen, tgLen, sizeof v.tgLen);
    p->_tgMask = k->tg_mask;
    if (k->h.scratch_bytes_per_wave) {
        snprintf(err, errlen, "%s needs %u bytes of scratch per wave (register spills or a private array); "
                 "scratch memory is not supported yet", p->_name, k->h.scratch_bytes_per_wave);
    } else if (k->h.lds_bytes > kMaxLds) {
        snprintf(err, errlen, "%s uses %u bytes of threadgroup memory, more than %d", p->_name, k->h.lds_bytes,
                 kMaxLds);
    } else if (p->_variantCount == kMaxVariants) {
        snprintf(err, errlen, "%s: more than %d threadgroup sizes", p->_name, kMaxVariants);
    } else if (!code_alloc(&v, k)) {
        snprintf(err, errlen, "%s: out of VRAM for the kernel's code", p->_name);
    } else {
        p->_variants[p->_variantCount] = v;
        polaris_log("compiled %s for %ux%ux%u: %u dwords, %u SGPRs, %u VGPRs, %u bytes LDS, %.1f ms", p->_name,
                    l[0], l[1], l[2], k->h.code_dw, k->h.num_sgprs, k->h.num_vgprs, k->h.lds_bytes,
                    (CFAbsoluteTimeGetCurrent() - t0) * 1e3);
        return &p->_variants[p->_variantCount++];
    }
    return NULL;
}

static void dump_file(const char *path, const void *bytes, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(bytes, 1, n, f);
    fclose(f);
}

/* The variant for a threadgroup size, compiled on first use. NULL with a
 * reason in err if it doesn't compile. */
static const PolarisVariant *pipeline_variant(PectinPolarisComputePipeline *p, const uint32_t local[3],
                                              const uint32_t *tgLenIn, char *err, size_t errlen) {
    pthread_mutex_lock(&gCompileLock);
    /* only the kernel's own threadgroup buffers matter, rounded as laid out */
    uint32_t tgLen[PACO_MAX_TG_BUFFERS] = {0};
    for (uint32_t i = 0; tgLenIn && i < PACO_MAX_TG_BUFFERS; ++i)
        if (p->_tgMask & (1u << i)) tgLen[i] = (tgLenIn[i] + 15u) & ~15u;
    const PolarisVariant *found = NULL;
    for (uint32_t i = 0; i < p->_variantCount && !found; ++i)
        if (!memcmp(p->_variants[i].h.local, local, sizeof(uint32_t) * 3) &&
            !memcmp(p->_variants[i].tgLen, tgLen, sizeof tgLen))
            found = &p->_variants[i];
    if (found || p->_variantCount == kMaxVariants) {
        if (!found) snprintf(err, errlen, "%s: more than %d threadgroup sizes", p->_name, kMaxVariants);
        pthread_mutex_unlock(&gCompileLock);
        return found;
    }
    if (!p->_air) {
        snprintf(err, errlen, "%s is compiled for %ux1x1 threads only", p->_name, p->_variants[0].h.local[0]);
        pthread_mutex_unlock(&gCompileLock);
        return NULL;
    }
    struct paco_kernel k = {0};
    const CFTimeInterval t0 = CFAbsoluteTimeGetCurrent();
    polaris_log("compiling %s for %ux%ux%u", p->_name, local[0], local[1], local[2]);
    const unsigned l[3] = {local[0], local[1], local[2]};
    /* PECTIN_POLARIS_DUMP=substring (debug): prints the code of matching kernels as hex words */
    const char *dump = getenv("PECTIN_POLARIS_DUMP");
    /* PECTIN_POLARIS_DUMP_IR=1 with it: also NIR and ACO's code, on stdout */
    const bool ir = dump && strstr(p->_name, dump) && getenv("PECTIN_POLARIS_DUMP_IR");
    /* and its AIR, for pectin-aco, also if it doesn't compile: PECTIN_POLARIS_DUMP_AIR=directory */
    const char *dir = dump && strstr(p->_name, dump) ? getenv("PECTIN_POLARIS_DUMP_AIR") : NULL;
    if (dir) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s-%ux%ux%u-tg%u.air", dir, p->_name, l[0], l[1], l[2], tgLen[0]);
        dump_file(path, [p->_air bytes], [p->_air length]);
        for (uint32_t i = 0; i < p->_linkedCount; ++i) {
            snprintf(path, sizeof path, "%s/%s-linked%u-%s.air", dir, p->_name, i, p->_linked[i].name);
            dump_file(path, p->_linked[i].bitcode, p->_linked[i].size);
        }
    }
    if (paco_compile_linked([p->_air bytes], [p->_air length], p->_name, p->_linked, p->_linkedCount, l, tgLen, ir, ir,
                            &k, err, errlen)) {
        if (dump && strstr(p->_name, dump)) {
            fprintf(stderr, "[PectinPolaris] DUMP %s %ux%ux%u rsrc1 0x%08x rsrc2 0x%08x, %u dwords\n", p->_name, l[0], l[1],
                    l[2], k.h.rsrc1, k.h.rsrc2, k.h.code_dw);
            for (uint32_t i = 0; i < k.h.code_dw; i += 8) {
                fprintf(stderr, "[PectinPolaris] CODE");
                for (uint32_t j = i; j < i + 8 && j < k.h.code_dw; ++j) fprintf(stderr, " %08x", k.code[j]);
                fprintf(stderr, "\n");
            }
        }
        found = install_variant(p, &k, tgLen, t0, err, errlen);
    }
    paco_kernel_free(&k);
    pthread_mutex_unlock(&gCompileLock);
    return found;
}

@implementation PectinPolarisComputePipeline
- (void)dealloc {
    gpu_wait_idle();
    for (uint32_t i = 0; i < _variantCount; ++i) heap_free(_variants[i].codeOffset, _variants[i].codeBytes);
    for (uint32_t i = 0; i < _linkedCount; ++i) {
        free((void *)_linked[i].name);
        free((void *)_linked[i].bitcode);
    }
    free(_linked);
    free(_name);
    [_air release];
    [_label release];
    [_device release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    if (!strcmp(protocol_getName(p), "MTLComputePipelineState")) return YES;
    return [super conformsToProtocol:p];
}
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _maxThreads; }
/* SIMD-groups are 32 threads, as Metal code expects; a GCN wave holds two
 * (paco_compile's lower_simd32) */
- (NSUInteger)threadExecutionWidth { return 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return _lds; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { (void)d; return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDefault; }
POLARIS_FORWARDING("MTLComputePipelineState")
@end

static NSError *library_error(const char *msg) {
    NSDictionary *info = @{NSLocalizedDescriptionKey : [NSString stringWithUTF8String:msg]};
    return [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:info];
}

/* Keeps the visible functions a pipeline links, for the variants compiled later. One without AIR stops the
 * pipeline only if the kernel calls it. */
static void copy_linked_functions(PectinPolarisComputePipeline *p, id linked) {
    NSArray *lists[2] = {[linked functions], [linked privateFunctions]};
    const NSUInteger n = [lists[0] count] + [lists[1] count];
    if (!n || !(p->_linked = calloc(n, sizeof *p->_linked))) return;
    for (int k = 0; k < 2; ++k)
        for (NSUInteger i = 0; i < [lists[k] count]; ++i) {
            id fn = [lists[k] objectAtIndex:i];
            NSString *nm = [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
            id bc = [fn respondsToSelector:@selector(bitcodeData)] ? [fn bitcodeData] : nil;
            if (!nm) continue;
            struct mf_air_linked_function *f = &p->_linked[p->_linkedCount++];
            f->name = strdup([nm UTF8String]);
            void *copy = [bc length] ? malloc([bc length]) : NULL;
            if (copy) {
                memcpy(copy, [bc bytes], [bc length]);
                f->bitcode = copy;
                f->size = [bc length];
            } else {
                polaris_log("linked function %s (%s) has no AIR", f->name, object_getClassName(fn));
            }
        }
}

/* A pipeline for an AIR kernel function, compiled for 64x1x1 to check it
 * (and to size maxTotalThreadsPerThreadgroup); other sizes compile when
 * dispatched. linked: the descriptor's linkedFunctions, or nil. descMax: its maxTotalThreadsPerThreadgroup, or 0. */
static PectinPolarisComputePipeline *new_compute_pipeline(id device, id fn, id linked, NSString *label,
                                                          NSUInteger descMax, NSError **error) {
    char err[400] = "";
    NSString *nm = fn && [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
    id bc = fn && [fn respondsToSelector:@selector(bitcodeData)] ? [fn bitcodeData] : nil;
    if (!nm || !bc || ![bc length]) {
        snprintf(err, sizeof err, "compute pipeline: function %s (%s) has no AIR", nm ? [nm UTF8String] : "?",
                 fn ? object_getClassName(fn) : "nil");
        if (error) *error = library_error(err);
        return nil;
    }
    PectinPolarisComputePipeline *p = [[PectinPolarisComputePipeline alloc] init];
    p->_device = [device retain];
    p->_label = [label copy];
    p->_air = [[NSData alloc] initWithBytes:[bc bytes] length:[bc length]];
    p->_name = strdup([nm UTF8String]);
    copy_linked_functions(p, linked);
    static const uint32_t kProbe[3] = {64, 1, 1};
    const PolarisVariant *v = pipeline_variant(p, kProbe, NULL, err, sizeof err);
    if (!v) {
        fprintf(stderr, "PectinPolaris: %s\n", err);
        for (uint32_t i = 0; i < p->_linkedCount; ++i)
            fprintf(stderr, "PectinPolaris:   links %s (%zu bytes of AIR)\n", p->_linked[i].name, p->_linked[i].size);
        if (error) *error = library_error(err);
        [p release];
        return nil;
    }
    /* GCN: 256 VGPRs and 800 SGPRs per SIMD lane/SIMD, 4 SIMDs per CU, at
     * most 10 waves per SIMD; a threadgroup runs on one CU. */
    const uint32_t vgprs = v->h.num_vgprs ? (v->h.num_vgprs + 3) & ~3u : 4;
    const uint32_t sgprs = v->h.num_sgprs ? (v->h.num_sgprs + 7) & ~7u : 8;
    uint32_t waves = 256 / vgprs;
    if (800 / sgprs < waves) waves = 800 / sgprs;
    if (waves > 10) waves = 10;
    NSUInteger max = (NSUInteger)waves * 4 * 64;
    if (max > 1024) max = 1024;
    if (descMax && descMax < max) max = descMax;
    p->_maxThreads = max;
    p->_lds = v->h.lds_bytes;
    return p;
}

/* A dispatch as encoded: the pipeline variant, grid, and what each Metal
 * buffer slot held. */
enum { kSlots = 31 };
struct PolarisDispatch {
    PectinPolarisComputePipeline *pso; /* retained */
    const PolarisVariant *variant;
    uint32_t groups[3], partial[3];
    PectinPolarisBuffer *buf[kSlots]; /* retained */
    uint64_t off[kSlots];
    uint8_t *bytes[kSlots];           /* setBytes: copies */
    uint32_t len[kSlots];
    PectinPolarisTexture *tex[PACO_TEXTURE_SLOTS]; /* retained; only those the kernel uses */
    PolarisImages *images; /* NULL if the kernel uses no textures */
    uint64_t tableMc; /* binding table of the last recording (debug output) */
    BOOL concurrent;  /* may overlap the dispatch before it (concurrent encoder, no barrier between) */
};
static void free_dispatch(struct PolarisDispatch *d) {
    if (!d) return;
    for (uint32_t i = 0; i < kSlots; ++i) {
        [d->buf[i] release];
        free(d->bytes[i]);
    }
    for (uint32_t i = 0; i < PACO_TEXTURE_SLOTS; ++i) [d->tex[i] release];
    free(d->images);
    [d->pso release];
    free(d);
}

/* Uploads what a dispatch reads; holds gpuLock. */
static void prepare_dispatch(const PolarisOp *op) {
    for (uint32_t s = 0; s < kSlots; ++s) [op->dispatch->buf[s] prepareForGPU];
    for (uint32_t s = 0; s < PACO_TEXTURE_SLOTS; ++s)
        if (op->dispatch->tex[s]) [op->dispatch->tex[s]->_buf prepareForGPU];
}
/* Adds the dispatch to the batch; holds gpuLock. */
static int record_dispatch(const PolarisOp *op) {
    static const uint32_t kNone[3] = {0, 0, 0};
    const struct PolarisDispatch *d = op->dispatch;
    uint64_t need = arena_need(d->images ? PACO_TABLE_MAX_BYTES : PACO_TABLE_SLOTS * PACO_TABLE_ENTRY_BYTES);
    for (uint32_t s = 0; s < kSlots; ++s)
        if (!d->buf[s] && d->bytes[s]) need += arena_need(d->len[s]);
    if (!batch_reserve(need)) return 0;
    PolarisBinding table[PACO_TABLE_SLOTS];
    memset(table, 0, sizeof table);
    for (uint32_t s = 0; s < kSlots; ++s) {
        if (d->buf[s]) {
            table[s] = (PolarisBinding){vram_mc(d->buf[s]->_offset + d->off[s]), (uint32_t)(d->buf[s]->_length - d->off[s])};
            /* Read back only what the kernel may store to: a read-only
             * slot can be the client's read-only memory (llama.cpp wraps
             * its mmap'd model file with newBufferWithBytesNoCopy:). */
            if (d->variant->h.write_mask & (1u << s)) [d->buf[s] willWriteFrom:d->off[s] to:d->buf[s]->_length];
        } else if (d->bytes[s]) {
            table[s] = (PolarisBinding){arena_put(d->bytes[s], d->len[s]), d->len[s]};
        }
    }
    for (uint32_t s = 0; s < PACO_TEXTURE_SLOTS; ++s) {
        const PectinPolarisTexture *t = d->tex[s];
        if (t && (d->variant->h.texture_write_mask & (1u << s))) [t->_buf willWriteFrom:t->_base to:t->_base + t->_layout.size];
    }
    const uint32_t *partial = d->partial[0] | d->partial[1] | d->partial[2] ? d->partial : kNone;
    gTsNext = d->pso->_name;
    /* debug: PECTIN_POLARIS_CONCURRENT_ONLY=name,name: only a dispatch of a
     * kernel whose name contains one of these may overlap, and only one
     * that also matched before it */
    static const char *only = (const char *)-1;
    static int prevMatched;
    if (only == (const char *)-1) only = getenv("PECTIN_POLARIS_CONCURRENT_ONLY");
    int overlap = d->concurrent;
    if (only) {
        int match = 0;
        for (const char *p = only; *p && !match;) {
            const char *e = strchr(p, ',');
            const size_t n = e ? (size_t)(e - p) : strlen(p);
            if (n && n < 64) {
                char w[64];
                memcpy(w, p, n);
                w[n] = 0;
                match = strstr(d->pso->_name, w) != NULL;
            }
            p += n + (e ? 1 : 0);
        }
        overlap = overlap && match && prevMatched;
        prevMatched = match;
    }
    /* debug: PECTIN_POLARIS_CONCURRENT_LOG=N prints the first N overlapping pairs */
    static int logLeft = -1;
    static const char *prevName;
    if (logLeft < 0) logLeft = getenv("PECTIN_POLARIS_CONCURRENT_LOG") ? atoi(getenv("PECTIN_POLARIS_CONCURRENT_LOG")) : 0;
    static char prevSlots[256];
    if (logLeft > 0) { /* formatting the addresses for every dispatch took 6% of llama.cpp's time per token */
        char slots[256];
        int sl = 0;
        slots[0] = 0;
        for (uint32_t s = 0; s < 6 && sl < 200; ++s)
            sl += snprintf(slots + sl, sizeof slots - sl, " %u:%llx", s, (unsigned long long)table[s].addr);
        if (overlap) {
            logLeft--;
            fprintf(stderr, "[PectinPolaris] overlap %s [%s] -> %s [%s] groups %ux%ux%u local %ux%ux%u\n",
                    prevName ? prevName : "?", prevSlots, d->pso->_name, slots, d->groups[0], d->groups[1], d->groups[2],
                    d->variant->h.local[0], d->variant->h.local[1], d->variant->h.local[2]);
        }
        prevName = d->pso->_name;
        memcpy(prevSlots, slots, sizeof slots);
    }
    gDispatchConcurrent = overlap;
    ((struct PolarisDispatch *)d)->tableMc = batch_dispatch(d->variant->codeOffset, &d->variant->h, table, d->images, d->groups, partial);
    gDispatchConcurrent = 0;
    return 1;
}

@interface PectinPolarisComputeEncoder : NSObject {
@public
    PectinPolarisCommandBuffer *_cb; /* not retained, as the blit encoder */
    NSString *_label;
    PectinPolarisComputePipeline *_pso;
    PectinPolarisBuffer *_buf[kSlots];
    uint64_t _off[kSlots];
    uint8_t *_bytes[kSlots];
    uint32_t _len[kSlots];
    uint32_t _tgLen[PACO_MAX_TG_BUFFERS];
    PectinPolarisTexture *_tex[PACO_TEXTURE_SLOTS];
    struct paco_sampler _smp[PACO_SAMPLER_SLOTS]; /* zeros: none, nearest and clamped to the edge */
    BOOL _concurrent; /* MTLDispatchTypeConcurrent */
    BOOL _overlapOK;  /* the next dispatch may overlap the previous one (no barrier since) */
}
@end

@implementation PectinPolarisComputeEncoder
- (void)dealloc {
    for (uint32_t i = 0; i < kSlots; ++i) {
        [_buf[i] release];
        free(_bytes[i]);
    }
    for (uint32_t i = 0; i < PACO_TEXTURE_SLOTS; ++i) [_tex[i] release];
    [_pso release];
    [_label release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    const char *n = protocol_getName(p);
    if (!strcmp(n, "MTLComputeCommandEncoder") || !strcmp(n, "MTLCommandEncoder")) return YES;
    return [super conformsToProtocol:p];
}
- (id)device { return _cb->_queue->_device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label {
    [_label release];
    _label = [label copy];
}
- (MTLDispatchType)dispatchType { return _concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial; }
- (void)setComputePipelineState:(id)pso {
    [_pso release];
    _pso = [pso retain];
}
- (void)clearSlot:(NSUInteger)i {
    [_buf[i] release];
    _buf[i] = nil;
    free(_bytes[i]);
    _bytes[i] = NULL;
    _len[i] = 0;
    _off[i] = 0;
}
- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= kSlots) return;
    [buffer retain];
    [self clearSlot:index];
    _buf[index] = buffer;
    _off[index] = offset;
}
- (void)setBuffers:(const id __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:buffers[i] offset:offsets ? offsets[i] : 0 atIndex:range.location + i];
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < kSlots) _off[index] = offset;
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= kSlots || !bytes || !length || length > kInlineBytes) return;
    [self clearSlot:index];
    _bytes[index] = malloc(length);
    memcpy(_bytes[index], bytes, length);
    _len[index] = (uint32_t)length;
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index < PACO_MAX_TG_BUFFERS) _tgLen[index] = length > kMaxLds ? kMaxLds + 1u : (uint32_t)length;
}
- (void)setTexture:(id)texture atIndex:(NSUInteger)index {
    if (index >= PACO_TEXTURE_SLOTS) {
        if (texture) fprintf(stderr, "PectinPolaris: texture index %lu: only %u are supported\n", (unsigned long)index, PACO_TEXTURE_SLOTS);
        return;
    }
    [texture retain];
    [_tex[index] release];
    _tex[index] = texture;
}
- (void)setTextures:(const id __unsafe_unretained *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index {
    if (index >= PACO_SAMPLER_SLOTS) return;
    if (sampler) _smp[index] = ((PectinPolarisSampler *)sampler)->_state;
    else memset(&_smp[index], 0, sizeof _smp[index]);
}
- (void)setSamplerState:(id)sampler lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)index {
    [self setSamplerState:sampler atIndex:index];
    if (index >= PACO_SAMPLER_SLOTS || !sampler) return;
    _smp[index].lod_min = lo;
    _smp[index].lod_max = hi;
}
- (void)setSamplerStates:(const id __unsafe_unretained *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setSamplerStates:(const id __unsafe_unretained *)samplers lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi
               withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setSamplerState:samplers[i] lodMinClamp:lo[i] lodMaxClamp:hi[i] atIndex:range.location + i];
}
/* groups: threadgroups per dimension; partial: threads in the last
 * threadgroup of a dimension when it is smaller, else 0. */
- (void)encodeGroups:(const uint32_t[3])groups partial:(const uint32_t[3])partial local:(MTLSize)tg {
    char err[400] = "";
    const uint32_t local[3] = {(uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth};
    const PolarisVariant *v = NULL;
    if (!_pso) {
        snprintf(err, sizeof err, "dispatch without a compute pipeline state");
    } else if (!local[0] || !local[1] || !local[2] || (NSUInteger)local[0] * local[1] * local[2] > _pso->_maxThreads) {
        snprintf(err, sizeof err, "%s: threadgroup %ux%ux%u is outside 1..%lu threads", _pso->_name, local[0],
                 local[1], local[2], (unsigned long)_pso->_maxThreads);
    } else {
        v = pipeline_variant(_pso, local, _tgLen, err, sizeof err);
    }
    if (!groups[0] || !groups[1] || !groups[2]) return; /* an empty grid does nothing */
    if (!v) {
        fprintf(stderr, "PectinPolaris: %s\n", err);
        _cb->_encodeFailed = YES;
        return;
    }
    struct PolarisDispatch *d = calloc(1, sizeof *d);
    d->pso = [_pso retain];
    d->variant = v;
    memcpy(d->groups, groups, sizeof d->groups);
    memcpy(d->partial, partial, sizeof d->partial);
    d->concurrent = _overlapOK; /* never the encoder's first dispatch */
    _overlapOK = _concurrent;
    for (uint32_t i = 0; i < kSlots; ++i) {
        d->buf[i] = [_buf[i] retain];
        d->off[i] = _off[i];
        if (_bytes[i]) {
            d->bytes[i] = malloc(_len[i]);
            memcpy(d->bytes[i], _bytes[i], _len[i]);
            d->len[i] = _len[i];
        }
    }
    if (v->h.texture_mask) {
        d->images = calloc(1, sizeof *d->images);
        for (uint32_t i = 0; i < PACO_TEXTURE_SLOTS; ++i) {
            if (!(v->h.texture_mask & (1u << i))) continue;
            d->tex[i] = [_tex[i] retain];
            if (_tex[i]) memcpy(d->images->texture[i], _tex[i]->_desc, sizeof _tex[i]->_desc);
            else paco_null_texture_descriptor(d->images->texture[i]);
        }
        for (uint32_t i = 0; i < PACO_SAMPLER_SLOTS; ++i)
            if (v->h.sampler_mask & (1u << i)) paco_sampler_descriptor(&_smp[i], d->images->sampler[i]);
    }
    [_cb addOp:(PolarisOp){.kind = OpDispatch, .dispatch = d}];
}
- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)tg {
    const uint32_t g[3] = {(uint32_t)groups.width, (uint32_t)groups.height, (uint32_t)groups.depth};
    const uint32_t none[3] = {0, 0, 0};
    [self encodeGroups:g partial:none local:tg];
}
- (void)dispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg {
    if (!tg.width || !tg.height || !tg.depth) {
        const uint32_t none[3] = {0, 0, 0}, one[3] = {1, 1, 1};
        [self encodeGroups:one partial:none local:tg];
        return;
    }
    const NSUInteger n[3] = {grid.width, grid.height, grid.depth}, l[3] = {tg.width, tg.height, tg.depth};
    uint32_t g[3], partial[3] = {0, 0, 0};
    BOOL uneven = NO;
    for (int i = 0; i < 3; ++i) {
        g[i] = (uint32_t)((n[i] + l[i] - 1) / l[i]);
        uneven |= n[i] % l[i] != 0;
    }
    /* With PARTIAL_TG_EN every dimension's last threadgroup takes its size
     * from NUM_THREAD_PARTIAL, so a dimension that divides evenly gets the
     * full size there (as RADV's unaligned dispatch). */
    for (int i = 0; i < 3 && uneven; ++i) partial[i] = (uint32_t)(n[i] % l[i] ? n[i] % l[i] : l[i]);
    [self encodeGroups:g partial:partial local:tg];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    (void)scope;
    _overlapOK = NO;
}
- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)r count:(NSUInteger)n {
    (void)r;
    (void)n;
    _overlapOK = NO;
}
- (void)useResource:(id)r usage:(MTLResourceUsage)u { (void)r; (void)u; }
- (void)useResources:(const id __unsafe_unretained *)r count:(NSUInteger)n usage:(MTLResourceUsage)u {
    (void)r; (void)n; (void)u;
}
- (void)useHeap:(id)h { (void)h; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (void)updateFence:(id)fence { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup { }
- (void)endEncoding { _cb->_encoding = NO; }
POLARIS_FORWARDING("MTLComputeCommandEncoder", "MTLCommandEncoder")
@end


/* Uploads what an operation reads or writes in part. Holds gpuLock. */
/* Marks the buffers an operation reads (before any prepare_op of the commit):
 * dispatch bindings always count as read; a blit destination doesn't when it
 * covers whole 8-byte words (the readback granule). */
static void mark_reads(const PolarisOp *op) {
    const uint64_t gen = gPol.commitGen;
    if (op->kind == OpSync) return;
    if (op->kind == OpDispatch) {
        for (uint32_t s = 0; s < kSlots; ++s)
            if (op->dispatch->buf[s]) op->dispatch->buf[s]->_readGen = gen;
        for (uint32_t s = 0; s < PACO_TEXTURE_SLOTS; ++s)
            if (op->dispatch->tex[s]) op->dispatch->tex[s]->_buf->_readGen = gen;
        return;
    }
    if (op->src) op->src->_readGen = gen;
    if (op->dst && (op->kind == OpCopyRows || ((op->dstOffset | op->length) & 7))) op->dst->_readGen = gen;
}
static void prepare_op(const PolarisOp *op) {
    if (op->kind == OpSync) return;
    if (op->kind == OpDispatch) {
        prepare_dispatch(op);
        return;
    }
    [op->src prepareForGPU];
    [op->dst prepareForGPU];
}

/* Adds one operation to the batch. Holds gpuLock. */
static int record_op(const PolarisOp *op) {
    if (op->kind == OpDispatch) return record_dispatch(op);
    if (op->kind == OpSync) return 1; /* finish_op */
    if (op->kind == OpFill) {
        const uint64_t at = op->dst->_offset + op->dstOffset;
        if (!batch_fill(vram_mc(at), vram_mc(op->dst->_offset + op->dst->_allocLength), op->length, (uint8_t)op->value)) return 0;
    } else if (op->kind == OpCopyRows) {
        const PectinPolarisBuffer *d = op->dst, *s = op->src;
        if (!batch_copy_rows(vram_mc(d->_offset + op->dstOffset), vram_mc(d->_offset + d->_allocLength), op->dstPitch,
                             vram_mc(s->_offset + op->srcOffset), vram_mc(s->_offset + s->_allocLength), op->srcPitch,
                             op->length, op->rows))
            return 0;
        [op->dst willWriteFrom:op->dstOffset to:op->dstOffset + (uint64_t)(op->rows - 1) * op->dstPitch + op->length];
        return 1;
    } else if (!batch_copy(op->dst->_offset + op->dstOffset, op->dst->_offset + op->dst->_allocLength,
                           op->src->_offset + op->srcOffset, op->src->_offset + op->src->_allocLength, op->length)) {
        return 0;
    }
    [op->dst willWriteFrom:op->dstOffset to:op->dstOffset + op->length];
    return 1;
}

/* Reads back what the commit wrote. Holds gpuLock. */
static void finish_op(const PolarisOp *op) {
    if (op->kind == OpSync) {
        managed_read_back(op->dst);
        return;
    }
    gFinishName = op->kind == OpDispatch ? op->dispatch->pso->_name : op->kind == OpFill ? "(blit fill)" : "(blit copy)";
    if (op->kind == OpDispatch) {
        for (uint32_t s = 0; s < kSlots; ++s) [op->dispatch->buf[s] finishCommit];
        for (uint32_t s = 0; s < PACO_TEXTURE_SLOTS; ++s)
            if (op->dispatch->tex[s]) [op->dispatch->tex[s]->_buf finishCommit];
    } else {
        [op->dst finishCommit];
    }
    gFinishName = NULL;
}

/* Debug output: the VRAM range each buffer slot of a dispatch binds. */
static void print_slots(const struct PolarisDispatch *d) {
    for (uint32_t s = 0; s < kSlots; ++s) {
        PectinPolarisBuffer *b = d->buf[s];
        if (!b) continue;
        fprintf(stderr, "[PectinPolaris]   slot %u%s: VRAM 0x%llx (buffer 0x%llx-0x%llx%s)\n", s,
                (d->variant->h.write_mask & (1u << s)) ? " writes" : "", (unsigned long long)(b->_offset + d->off[s]),
                (unsigned long long)b->_offset, (unsigned long long)(b->_offset + b->_allocLength), b->_high ? ", high" : "");
    }
    for (uint32_t s = 0; s < PACO_TEXTURE_SLOTS; ++s) {
        const PectinPolarisTexture *t = d->tex[s];
        if (!t) continue;
        fprintf(stderr, "[PectinPolaris]   texture %u%s: VRAM 0x%llx, %llu bytes, format %u, type %u, %ux%ux%u\n", s,
                (d->variant->h.texture_write_mask & (1u << s)) ? " writes" : "",
                (unsigned long long)(t->_buf->_offset + t->_base), (unsigned long long)t->_layout.size, t->_view.format,
                t->_view.type, t->_layout.width, t->_layout.height, t->_layout.depth);
    }
}
static void print_op(uint32_t i, const PolarisOp *op) {
    if (op->kind == OpFill) {
        fprintf(stderr, "[PectinPolaris]  op %u fill VRAM 0x%llx, %llu bytes\n", i,
                (unsigned long long)(op->dst->_offset + op->dstOffset), (unsigned long long)op->length);
    } else if (op->kind == OpCopy || op->kind == OpCopyRows) {
        fprintf(stderr, "[PectinPolaris]  op %u copy to VRAM 0x%llx from 0x%llx, %llu bytes, %u rows\n", i,
                (unsigned long long)(op->dst->_offset + op->dstOffset),
                (unsigned long long)(op->src->_offset + op->srcOffset), (unsigned long long)op->length,
                op->kind == OpCopyRows ? op->rows : 1);
    } else if (op->kind == OpSync) {
        fprintf(stderr, "[PectinPolaris]  op %u synchronize VRAM 0x%llx\n", i, (unsigned long long)op->dst->_offset);
    } else {
        const struct PolarisDispatch *d = op->dispatch;
        fprintf(stderr, "[PectinPolaris]  op %u %s grid %ux%ux%u local %ux%ux%u\n", i, d->pso->_name, d->groups[0],
                d->groups[1], d->groups[2], d->variant->h.local[0], d->variant->h.local[1], d->variant->h.local[2]);
        print_slots(d);
    }
}

/* PECTIN_POLARIS_WATCH: see watch_note_upload. Holds gpuLock. */
/* opIndex >= 0: called right after that operation ran on its own. */
static void watch_check(const PolarisOp *ops, uint32_t count, int opIndex) {
    if (!gWatchInit) {
        gWatchInit = 1;
        const char *e = getenv("PECTIN_POLARIS_WATCH");
        while (e && *e && gWatchCount < kWatchMax) {
            char *end = NULL;
            const uint64_t at = strtoull(e, &end, 0) & ~7ull;
            uint64_t len = (end && *end == ':') ? strtoull(end + 1, &end, 0) : (128u << 10);
            len = (len + 7) & ~7ull;
            if (len > kStageBytes) len = kStageBytes;
            const int w = gWatchCount;
            gWatchSnap[w] = malloc(len);
            gWatchNow[w] = malloc(len);
            if (!gWatchSnap[w] || !gWatchNow[w] || !len) break;
            gWatchAt[w] = at;
            gWatchLen[w] = len;
            ++gWatchCount;
            fprintf(stderr, "[PectinPolaris] WATCH %d: VRAM 0x%llx, %llu bytes\n", w, (unsigned long long)at,
                    (unsigned long long)len);
            e = (end && *end == ',') ? end + 1 : NULL;
        }
    }
    if (!gWatchCount || gWatchReports >= 12) return;
    /* the binding tables as the GPU read them, before the reads below reuse the arena */
    static uint32_t tables[24][PACO_TABLE_SLOTS * 4];
    /* op i's table is tables[i], or tables[0] with opIndex */
    for (uint32_t i = opIndex >= 0 ? (uint32_t)opIndex : 0; i < count && (opIndex >= 0 ? i == (uint32_t)opIndex : i < 24); ++i)
        if (ops[i].kind == OpDispatch && ops[i].dispatch->tableMc)
            vram_read_any(tables[opIndex >= 0 ? 0 : i], ops[i].dispatch->tableMc - gPol.fbMc, sizeof tables[0]);
    int any = 0, printedOps = 0;
    for (int w = 0; w < gWatchCount; ++w) {
        const uint32_t uploads = gWatchUploads[w];
        gWatchUploads[w] = 0;
        if (gWatchAt[w] >= gPol.vramBytes) {
            if (!stage_download(gWatchNow[w], gWatchAt[w], gWatchLen[w])) return;
        } else {
            vram_read_begin();
            vram_read_any(gWatchNow[w], gWatchAt[w], gWatchLen[w]);
        }
        if (!gWatchHaveSnap) {
            memcpy(gWatchSnap[w], gWatchNow[w], gWatchLen[w]);
            continue;
        }
        uint64_t first = UINT64_MAX, last = 0, changed = 0;
        for (uint64_t i = 0; i < gWatchLen[w]; ++i) {
            if (gWatchSnap[w][i] == gWatchNow[w][i]) continue;
            if (first == UINT64_MAX) first = i;
            last = i;
            ++changed;
        }
        if (!changed) continue;
        any = 1;
        fprintf(stderr, "[PectinPolaris] WATCH %d changed in commit %llu (%u ops)%s: %llu bytes in +0x%llx..+0x%llx%s\n", w,
                (unsigned long long)gPol.commitGen, count, opIndex >= 0 ? ", by the op below" : "",
                (unsigned long long)changed, (unsigned long long)first, (unsigned long long)last,
                uploads ? ", an upload covered it" : "");
        const uint64_t at = first & ~15ull;
        fprintf(stderr, "[PectinPolaris]   was:");
        for (uint64_t i = at; i < at + 32 && i < gWatchLen[w]; ++i) fprintf(stderr, " %02x", gWatchSnap[w][i]);
        fprintf(stderr, "\n[PectinPolaris]   now:");
        for (uint64_t i = at; i < at + 32 && i < gWatchLen[w]; ++i) fprintf(stderr, " %02x", gWatchNow[w][i]);
        fprintf(stderr, "\n");
        memcpy(gWatchSnap[w], gWatchNow[w], gWatchLen[w]);
        if (uploads || printedOps) continue;
        printedOps = 1;
        for (uint32_t i = opIndex >= 0 ? (uint32_t)opIndex : 0; i < count && i < (opIndex >= 0 ? (uint32_t)opIndex + 1 : 24); ++i) {
            print_op(i, &ops[i]);
            if (ops[i].kind != OpDispatch || !ops[i].dispatch->tableMc) continue;
            fprintf(stderr, "[PectinPolaris]   table at MC 0x%llx as the GPU read it:",
                    (unsigned long long)ops[i].dispatch->tableMc);
            const uint32_t *tb = tables[opIndex >= 0 ? 0 : i];
            for (uint32_t t = 0; t < PACO_TABLE_SLOTS; ++t)
                if (tb[4 * t] | tb[4 * t + 1])
                    fprintf(stderr, " [%u] 0x%x%08x+0x%x", t, tb[4 * t + 1], tb[4 * t], tb[4 * t + 2]);
            fprintf(stderr, "\n");
        }
    }
    gWatchHaveSnap = 1;
    if (any) ++gWatchReports;
}

/* PECTIN_POLARIS_VERIFY=N (debug): every N command buffers, reads back all
 * read-only client memory above the aperture (llama.cpp's mmap'd model) and
 * compares it with the client's bytes; nothing on the GPU should ever write
 * it. Reports the ranges that differ. Slow (~70 MB/s). Holds gpuLock. */
static void verify_check(void) {
    static int every = -1;
    if (every < 0) {
        const char *e = getenv("PECTIN_POLARIS_VERIFY");
        every = e ? atoi(e) : 0;
    }
    if (every <= 0 || gPol.commitGen % (uint64_t)every) return;
    static uint8_t *tmp;
    if (!tmp) tmp = malloc(kStageBytes);
    if (!tmp) return;
    const double t0 = now_s();
    uint64_t checked = 0, bad = 0;
    int reports = 0;
    for (int i = 0; i < kVerifyMax; ++i) {
        PectinPolarisBuffer *b = gVerifyBufs[i];
        if (!b || !b->_synced) continue;
        const uint64_t n = b->_hostBytes & ~7ull;
        for (uint64_t at = 0; at < n; at += kStageBytes) {
            const uint64_t len = n - at < kStageBytes ? n - at : kStageBytes;
            if (!stage_download(tmp, b->_offset + at, len)) return;
            checked += len;
            if (!memcmp(tmp, b->_host + at, len)) continue;
            for (uint64_t j = 0; j < len; j += 64) {
                const uint64_t m = len - j < 64 ? len - j : 64;
                if (!memcmp(tmp + j, b->_host + at + j, m)) continue;
                uint64_t k = j;
                while (k + 64 <= len && memcmp(tmp + k, b->_host + at + k, 64)) k += 64;
                bad += k - j;
                if (reports++ < 8) {
                    fprintf(stderr, "[PectinPolaris] VERIFY commit %llu: VRAM 0x%llx-0x%llx differs (buffer +0x%llx)\n",
                            (unsigned long long)gPol.commitGen, (unsigned long long)(b->_offset + at + j),
                            (unsigned long long)(b->_offset + at + k), (unsigned long long)(at + j));
                    fprintf(stderr, "[PectinPolaris]   vram:");
                    for (uint64_t x = j; x < j + 16; ++x) fprintf(stderr, " %02x", tmp[x]);
                    fprintf(stderr, "\n[PectinPolaris]   host:");
                    for (uint64_t x = j; x < j + 16; ++x) fprintf(stderr, " %02x", b->_host[at + x]);
                    fprintf(stderr, "\n");
                }
                j = k;
            }
        }
    }
    fprintf(stderr, "[PectinPolaris] VERIFY commit %llu: %llu MiB checked, %llu bytes differ (%.1f s)\n",
            (unsigned long long)gPol.commitGen, (unsigned long long)(checked >> 20), (unsigned long long)bad,
            now_s() - t0);
}

/* PECTIN_POLARIS_NANCHECK=1: after each command buffer, scans the first MiB
 * each dispatch stored to for NaN/Inf floats and names the first few
 * dispatches that made any (kernel, grid, setBytes arguments). Slow; for
 * finding a kernel that goes wrong on real data. Holds gpuLock. */
static int gNanCheck = -1, gNanReports;
static void nan_check_op(const PolarisOp *op) {
    if (gNanCheck < 0) gNanCheck = getenv("PECTIN_POLARIS_NANCHECK") != NULL;
    if (!gNanCheck || op->kind != OpDispatch || gNanReports >= 6) return;
    const struct PolarisDispatch *d = op->dispatch;
    static uint32_t *tmp;
    if (!tmp) tmp = malloc(1u << 20);
    for (uint32_t s = 0; s < kSlots && tmp; ++s) {
        PectinPolarisBuffer *b = d->buf[s];
        if (!b || !(d->variant->h.write_mask & (1u << s)) || d->off[s] >= b->_length) continue;
        uint64_t n = b->_length - d->off[s];
        if (n > (1u << 20)) n = 1u << 20;
        n &= ~7ull;
        const uint64_t at = b->_offset + d->off[s];
        if (!n || (at & 7)) continue;
        if (b->_high ? !stage_download(tmp, at, n) : (vram_read_begin(), vram_read_any(tmp, at, n), 0)) continue;
        uint32_t bad = 0, first = 0;
        for (uint32_t i = 0; i < n / 4; ++i)
            if ((tmp[i] & 0x7f800000u) == 0x7f800000u && !bad++) first = i;
        if (!bad) continue;
        ++gNanReports;
        fprintf(stderr, "[PectinPolaris] NaN/Inf: %s grid %ux%ux%u local %ux%ux%u, slot %u: %u of %llu words, first at %u\n",
                d->pso->_name, d->groups[0], d->groups[1], d->groups[2], d->variant->h.local[0], d->variant->h.local[1],
                d->variant->h.local[2], s, bad, (unsigned long long)(n / 4), first);
        for (uint32_t a = 0; a < kSlots; ++a) {
            if (!d->bytes[a]) continue;
            fprintf(stderr, "[PectinPolaris]   setBytes slot %u (%u bytes):", a, d->len[a]);
            for (uint32_t w = 0; w < d->len[a] / 4 && w < 24; ++w) fprintf(stderr, " %x", ((const uint32_t *)d->bytes[a])[w]);
            fprintf(stderr, "\n");
        }
        print_slots(d);
        fprintf(stderr, "[PectinPolaris]   bad word ranges:");
        uint32_t ranges = 0;
        for (uint32_t i = 0; i < n / 4 && ranges < 40; ++i) {
            if ((tmp[i] & 0x7f800000u) != 0x7f800000u) continue;
            uint32_t j = i;
            while (j + 1 < n / 4 && (tmp[j + 1] & 0x7f800000u) == 0x7f800000u) ++j;
            fprintf(stderr, " %u-%u(%08x)", i, j, tmp[i]);
            ++ranges;
            i = j;
        }
        fprintf(stderr, "\n");
    }
}

/* Whether finishing the operation reads anything back (a host copy the GPU wrote in this commit). */
static int buf_needs_finish(PectinPolarisBuffer *b) {
    return b && b->_host && b->_writtenGen == gPol.commitGen && b->_writtenEnd > b->_writtenStart;
}
static int op_needs_finish(const PolarisOp *op) {
    if (op->kind == OpSync) return op->dst->_gpuEnd > op->dst->_gpuStart;
    if (op->kind == OpDispatch) {
        for (uint32_t s = 0; s < kSlots; ++s)
            if (buf_needs_finish(op->dispatch->buf[s])) return 1;
        for (uint32_t s = 0; s < PACO_TEXTURE_SLOTS; ++s)
            if (op->dispatch->tex[s] && buf_needs_finish(op->dispatch->tex[s]->_buf)) return 1;
        return 0;
    }
    return buf_needs_finish(op->dst);
}

/* the command buffer's turn on its queue: wait for every one enqueued before it */
static void queue_take_seq(PectinPolarisCommandBuffer *cb) {
    PectinPolarisCommandQueue *q = cb->_queue;
    pthread_mutex_lock(&q->_orderLock);
    if (!cb->_seq) cb->_seq = ++q->_lastSeq;
    pthread_mutex_unlock(&q->_orderLock);
}
static void queue_wait_turn(PectinPolarisCommandBuffer *cb) {
    PectinPolarisCommandQueue *q = cb->_queue;
    pthread_mutex_lock(&q->_orderLock);
    while (q->_doneSeq + 1 != cb->_seq) pthread_cond_wait(&q->_orderCond, &q->_orderLock);
    pthread_mutex_unlock(&q->_orderLock);
}
static void queue_done_turn(PectinPolarisCommandBuffer *cb) {
    PectinPolarisCommandQueue *q = cb->_queue;
    pthread_mutex_lock(&q->_orderLock);
    q->_doneSeq = cb->_seq;
    pthread_cond_broadcast(&q->_orderCond);
    pthread_mutex_unlock(&q->_orderLock);
}

@implementation PectinPolarisCommandBuffer
- (void)dealloc {
    if (_pending) gpu_wait(_fence); /* its buffers stay retained until the GPU is done */
    if (_seq && _status == MTLCommandBufferStatusEnqueued) {
        /* enqueued but never committed: let the ones after it run */
        queue_wait_turn(self);
        queue_done_turn(self);
    }
    for (uint32_t i = 0; i < _opCount; ++i) {
        [_ops[i].dst release];
        [_ops[i].src release];
        free_dispatch(_ops[i].dispatch);
    }
    free(_ops);
    [_completedHandlers release];
    [_scheduledHandlers release];
    [_error release];
    [_label release];
    [_userDictionary release];
    [_queue release];
    [super dealloc];
}
/* MPSCommandBuffer forwards only what the command buffer it wraps responds to (Geekbench's GPU run asked) */
- (NSMutableDictionary *)userDictionary {
    if (!_userDictionary) _userDictionary = [[NSMutableDictionary alloc] init];
    return _userDictionary;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (NSUInteger)protectionOptions { return 0; }
- (BOOL)conformsToProtocol:(Protocol *)p {
    if (!strcmp(protocol_getName(p), "MTLCommandBuffer")) return YES;
    return [super conformsToProtocol:p];
}
- (void)addOp:(PolarisOp)op {
    if (_opCount == _opCap) {
        _opCap = _opCap ? _opCap * 2 : 16;
        _ops = realloc(_ops, _opCap * sizeof(PolarisOp));
    }
    _ops[_opCount++] = op;
}
- (id)device { return _queue->_device; }
- (id)commandQueue { return _queue; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label {
    [_label release];
    _label = [label copy];
}
- (BOOL)retainedReferences { return YES; }
/* A command buffer submitted without waiting: done once its fence passes. */
- (void)settle {
    if (!_pending) return;
    if (!gpu_wait(_fence)) {
        _error = [[NSError alloc] initWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorTimeout
                                        userInfo:nil];
        _status = MTLCommandBufferStatusError;
    } else {
        _status = MTLCommandBufferStatusCompleted;
    }
    _gpuEnd = host_seconds();
    _pending = NO;
}
- (MTLCommandBufferStatus)status {
    /* an app may poll this and never wait */
    if (_pending && (gpu_fence_done(_fence) || host_fence_wait(_fence, 0))) [self settle];
    return _status;
}
- (NSError *)error {
    [self settle];
    return _error;
}
- (MTLCommandBufferErrorOption)errorOptions { return MTLCommandBufferErrorOptionNone; }
- (CFTimeInterval)GPUStartTime { return _gpuStart; }
- (CFTimeInterval)GPUEndTime {
    [self settle]; /* a deferred command buffer has none before that */
    return _gpuEnd;
}
- (CFTimeInterval)kernelStartTime { return _gpuStart; }
- (CFTimeInterval)kernelEndTime { return [self GPUEndTime]; }
- (id)logs { return nil; }
- (id)blitCommandEncoder {
    if (_status > MTLCommandBufferStatusEnqueued || _encoding) return nil; /* enqueue, then encode, is allowed */
    PectinPolarisBlitEncoder *e = [[PectinPolarisBlitEncoder alloc] init];
    e->_cb = self;
    _encoding = YES;
    return [e autorelease];
}
- (id)blitCommandEncoderWithDescriptor:(id)desc { (void)desc; return [self blitCommandEncoder]; }
- (id)computeCommandEncoder {
    if (_status > MTLCommandBufferStatusEnqueued || _encoding) return nil; /* enqueue, then encode, is allowed */
    PectinPolarisComputeEncoder *e = [[PectinPolarisComputeEncoder alloc] init];
    e->_cb = self;
    _encoding = YES;
    return [e autorelease];
}
/* Concurrent: with PECTIN_POLARIS_CONCURRENT=1, dispatches between memory
 * barriers may overlap on the GPU. Off by default: two overlapping
 * kernel_rope_norm_f32 dispatches with disjoint data gave wrong results
 * (rounds 50-54; not caches, limits registers or the shader; cause unknown),
 * for about 5% on token generation. */
- (id)computeCommandEncoderWithDispatchType:(MTLDispatchType)t {
    PectinPolarisComputeEncoder *e = [self computeCommandEncoder];
    static int allow = -1;
    if (allow < 0) {
        const char *v = getenv("PECTIN_POLARIS_CONCURRENT");
        allow = v && atoi(v) != 0;
    }
    if (e && t == MTLDispatchTypeConcurrent && allow) e->_concurrent = YES;
    return e;
}
- (id)computeCommandEncoderWithDescriptor:(id)desc { (void)desc; return [self computeCommandEncoder]; }
- (id)renderCommandEncoderWithDescriptor:(id)desc { (void)desc; return nil; }
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (!_scheduledHandlers) _scheduledHandlers = [[NSMutableArray alloc] init];
    id copy = [block copy];
    [_scheduledHandlers addObject:copy];
    [copy release];
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!_completedHandlers) _completedHandlers = [[NSMutableArray alloc] init];
    id copy = [block copy];
    [_completedHandlers addObject:copy];
    [copy release];
}
- (void)enqueue {
    if (_status != MTLCommandBufferStatusNotEnqueued) return;
    queue_take_seq(self);
    _status = MTLCommandBufferStatusEnqueued;
}
- (void)encodeSignalEvent:(id)event value:(uint64_t)value { (void)event; (void)value; }
- (void)encodeWaitForEvent:(id)event value:(uint64_t)value { (void)event; (void)value; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup { }
/* Runs the operations in order, now: every operation waits for the GPU, so
 * the command buffer is complete when commit returns. */
- (void)commit {
    if (_status > MTLCommandBufferStatusEnqueued) return;
    queue_take_seq(self);
    _status = MTLCommandBufferStatusCommitted;
    [self retain];
    queue_wait_turn(self);
    _status = MTLCommandBufferStatusScheduled;
    for (id h in _scheduledHandlers) call_block1(h, self); /* the app's code: it may call -contents, which takes gpuLock */
    os_unfair_lock_lock(&gPol.gpuLock);
    host_ensure();
    _gpuStart = host_seconds();
    /* Upload once, record every operation (one submission, or more when the
     * indirect buffer or the arena fills), wait, then read back once. */
    ++gPol.commitGen;
    int ok = !_encodeFailed;
    const double t0 = now_s();
    for (uint32_t i = 0; i < _opCount && ok; ++i) mark_reads(&_ops[i]);
    for (uint32_t i = 0; i < _opCount && ok; ++i) prepare_op(&_ops[i]);
    vram_barrier();
    const double t1 = now_s();
    const double gpu0 = gStats.gpu;
    /* PECTIN_POLARIS_WATCH: each operation is its own submission, checked after it */
    const int watchOps = gWatchCount > 0 && getenv("PECTIN_POLARIS_WATCH_OPS");
    static int profile = -1;
    if (profile < 0) {
        profile = getenv("PECTIN_POLARIS_PROFILE") != NULL && !ts_mode();
        if (profile || ts_mode()) atexit(print_prof);
    }
    for (uint32_t i = 0; i < _opCount && ok; ++i) {
        ok = record_op(&_ops[i]);
        if (ok && profile) {
            const double p0 = now_s();
            ok = batch_flush();
            prof_add(_ops[i].kind == OpDispatch ? _ops[i].dispatch->pso->_name
                     : _ops[i].kind == OpFill   ? "(blit fill)"
                     : _ops[i].kind == OpSync   ? "(synchronize)"
                                                : "(blit copy)",
                     now_s() - p0);
        }
        if (ok && watchOps) {
            ok = batch_flush();
            if (ok) watch_check(_ops, _opCount, (int)i);
        }
    }
    /* Submitted without waiting when nothing of it is read back now: the CPU
     * records the next command buffer while the GPU runs this one. */
    static int asyncOk = -1;
    if (asyncOk < 0)
        asyncOk = gAsyncSlots && !getenv("PECTIN_POLARIS_VERIFY") && !getenv("PECTIN_POLARIS_NANCHECK") &&
                  !gWatchCount;
    BOOL deferred = NO;
    if (ok && asyncOk && !profile && !watchOps && !ts_mode() && !_completedHandlers.count) {
        int needFinish = 0;
        for (uint32_t i = 0; i < _opCount && !needFinish; ++i) needFinish = op_needs_finish(&_ops[i]);
        if (!needFinish) {
            _fence = batch_flush_async(&ok);
            deferred = ok && _fence;
        }
    }
    if (deferred) {
        /* nothing to do now */
    } else if (ok) {
        ok = batch_flush();
    } else {
        gBatch.n = gBatch.dispatches = 0;
        gBatch.arena = 0;
    }
    const double t2 = now_s();
    const double gpuRecord = gStats.gpu - gpu0; /* waits inside recording (not the readbacks after t2) */
    if (deferred) {
        gStats.prepare += t1 - t0;
        gStats.record += (t2 - t1) - gpuRecord;
        gStats.commits++;
        _pending = YES;
        os_unfair_lock_unlock(&gPol.gpuLock);
        queue_done_turn(self);
        [self release];
        return;
    }
    for (uint32_t i = 0; i < _opCount && ok; ++i) finish_op(&_ops[i]);
    for (uint32_t i = 0; i < _opCount && ok; ++i) nan_check_op(&_ops[i]);
    if (ok && !watchOps) watch_check(_ops, _opCount, -1);
    if (ok) verify_check();
    gStats.prepare += t1 - t0;
    gStats.record += (t2 - t1) - gpuRecord;
    gStats.finish += now_s() - t2;
    gStats.commits++;
    _gpuEnd = host_seconds();
    os_unfair_lock_unlock(&gPol.gpuLock);
    queue_done_turn(self);
    if (!ok) {
        _error = [[NSError alloc] initWithDomain:MTLCommandBufferErrorDomain
                                            code:_encodeFailed ? MTLCommandBufferErrorInvalidResource
                                                               : MTLCommandBufferErrorTimeout
                                        userInfo:nil];
        _status = MTLCommandBufferStatusError;
    } else {
        _status = MTLCommandBufferStatusCompleted;
    }
    for (id h in _completedHandlers) call_block1(h, self);
    [self release];
}
- (void)waitUntilScheduled { }
- (void)waitUntilCompleted { [self settle]; }
POLARIS_FORWARDING("MTLCommandBuffer")
@end

@implementation PectinPolarisCommandQueue
- (instancetype)init {
    if ((self = [super init])) {
        pthread_mutex_init(&_orderLock, NULL);
        pthread_cond_init(&_orderCond, NULL);
    }
    return self;
}
- (void)dealloc {
    pthread_cond_destroy(&_orderCond);
    pthread_mutex_destroy(&_orderLock);
    [_label release];
    [_device release];
    [super dealloc];
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    if (!strcmp(protocol_getName(p), "MTLCommandQueue")) return YES;
    return [super conformsToProtocol:p];
}
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label {
    [_label release];
    _label = [label copy];
}
- (id)commandBuffer {
    PectinPolarisCommandBuffer *cb = [[PectinPolarisCommandBuffer alloc] init];
    cb->_queue = [self retain];
    return [cb autorelease];
}
- (id)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (id)commandBufferWithDescriptor:(id)desc { (void)desc; return [self commandBuffer]; }
- (void)insertDebugCaptureBoundary { }
POLARIS_FORWARDING("MTLCommandQueue")
@end

/* ------------------------------------------------------------------------- */
/* Device                                                                    */
/* ------------------------------------------------------------------------- */
/* -[MTLDevice architecture]: not an Apple GPU. */
@interface PectinPolarisArchitecture : NSObject
@end
@implementation PectinPolarisArchitecture
- (NSString *)name { return @"amd_gfx803"; }
POLARIS_FORWARDING("MTLArchitecture")
@end

/* -[MTLDevice compiler]: Metal's back-end compiler object. Pipelines don't go
 * through it here; whatever Metal asks it is answered with nothing. */
@interface PectinPolarisCompiler : NSObject {
@public
    id _device; /* not retained: the device lives as long as the process */
}
@end
@implementation PectinPolarisCompiler
- (id)device { return _device; }
- (uint64_t)compilerFlags { return 0; }
POLARIS_FORWARDING("MTLCompiler")
@end

/* Apple's own programs (icon services, the Dock, Safari, ...) get no device: their frameworks take any device they
 * find, then need textures and render pipelines this compute-only device lacks, and icon services crashed with it
 * (boot 58). PECTIN_POLARIS_SYSTEM=1 lists it there anyway, =0 hides it everywhere. */
extern int _NSGetExecutablePath(char *buf, uint32_t *bufsize);
static int polaris_for_this_process(void) {
    const char *e = getenv("PECTIN_POLARIS_SYSTEM");
    if (e) return e[0] == '1';
    char path[1024];
    uint32_t n = sizeof path;
    if (_NSGetExecutablePath(path, &n)) return 1;
    static const char *const kApple[] = {"/System/", "/usr/bin/", "/usr/sbin/", "/usr/libexec/", "/bin/", "/sbin/"};
    for (size_t i = 0; i < sizeof kApple / sizeof kApple[0]; ++i)
        if (!strncmp(path, kApple[i], strlen(kApple[i]))) return 0;
    return 1;
}

@interface PectinPolarisDevice : _MTLDevice {
    id _polarisService;
}
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
- (instancetype)initWithAcceleratorPort:(io_service_t)port options:(uint64_t)opts;
@end

@implementation PectinPolarisDevice
- (instancetype)initWithAcceleratorPort:(io_service_t)port { return [self initWithAcceleratorPort:port options:0]; }
- (instancetype)initWithAcceleratorPort:(io_service_t)port options:(uint64_t)opts {
    /* Not before [super init]: -[_MTLDevice dealloc] expects its ivars set up. */
    self = [super init];
    if (!self) return nil;
    (void)opts;
    /* WindowServer draws through the renderer's Metal device (renderer/metal), never this one. */
    if (!strcmp(getprogname(), "WindowServer") || !polaris_for_this_process() || !polaris_open(port)) {
        [self release];
        return nil;
    }
    return self;
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    const char *n = protocol_getName(p);
    if (!strcmp(n, "MTLDevice") || !strcmp(n, "MTLDeviceSPI")) return YES;
    return [super conformsToProtocol:p];
}
- (io_service_t)acceleratorPort { return gPol.service; }
/* MTLIOAccelService hands the device its service object after init. */
- (void)_setAcceleratorService:(id)svc {
    [svc retain];
    [_polarisService release];
    _polarisService = svc;
}
- (id)_acceleratorService { return _polarisService; }
- (void)_purgeDevice { }
- (NSString *)name { return [NSString stringWithUTF8String:gPol.model]; }
- (NSString *)vendorName { return @"AMD"; }
/* Metal asserts when this is nil (+[MTLLoader sliceIDForDevice:...], as RenderBox loads its binary archive); an empty
 * architecture is enough there. */
- (id)targetDeviceArchitecture { return [[NSClassFromString(@"MTLTargetDeviceArchitecture") new] autorelease]; }
- (NSString *)familyName { return @"Polaris"; }
- (NSString *)productName { return [self name]; }
- (uint64_t)registryID { return gPol.registryID; }
/* MTLCopyDeviceForRegistryID returns this; VFX (Weather, Memoji) crashes when it is nil. */
- (id)_deviceWrapper { return self; }
- (BOOL)hasUnifiedMemory { return NO; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return YES; }
- (BOOL)isRemovable { return YES; }
- (MTLDeviceLocation)location { return MTLDeviceLocationExternal; }
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 985000000ull; /* PCIe Gen3 x1 */ }
- (uint64_t)peerGroupID { return 0; }
- (uint32_t)peerCount { return 0; }
- (uint32_t)peerIndex { return 0; }
- (uint64_t)recommendedMaxWorkingSetSize { return gPol.highBytes + gPol.clientBytes - wf_reserve(gPol.clientBytes) - kPrivateBytes; }
- (uint64_t)dedicatedMemorySize { return gPol.vramTotal; }
- (NSUInteger)currentAllocatedSize { return (NSUInteger)gPol.allocated; }
- (NSUInteger)maxBufferLength {
    const uint64_t direct = gPol.clientBytes - wf_reserve(gPol.clientBytes) - kPrivateBytes;
    return (NSUInteger)(gPol.highBytes > direct ? gPol.highBytes : direct);
}
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }
- (NSUInteger)maxThreadgroupMemoryLength { return kMaxLds; }
- (BOOL)supportsFamily:(MTLGPUFamily)family { return family == MTLGPUFamilyCommon1; }
- (BOOL)supportsFeatureSet:(NSUInteger)fs { (void)fs; return NO; }
- (BOOL)supportsTextureSampleCount:(NSUInteger)count { return count == 1; }
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsFunctionPointers { return NO; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return NO; }
- (BOOL)supportsCounterSampling:(NSUInteger)pt { (void)pt; return NO; }
- (id)counterSets { return nil; }
- (void)sampleTimestamps:(MTLTimestamp *)cpu gpuTimestamp:(MTLTimestamp *)gpu {
    const uint64_t ns = (uint64_t)(host_seconds() * 1e9);
    if (cpu) *cpu = ns;
    if (gpu) *gpu = ns;
}
/* Libraries come from _MTLDevice (Apple's front end makes AIR); pipelines
 * compile that AIR with paco_compile. */
- (NSUInteger)featureProfile { return 10001; /* not an Apple GPU (see graphics/metal/device.m) */ }
- (void)initFeatureQueries { }
- (id)architecture {
    static PectinPolarisArchitecture *sArch;
    if (!sArch) {
        PectinPolarisArchitecture *a = [[PectinPolarisArchitecture alloc] init];
        if (!__sync_bool_compare_and_swap(&sArch, nil, a)) [a release];
    }
    return sArch;
}
- (id)compiler {
    static PectinPolarisCompiler *sCompiler;
    if (!sCompiler) {
        PectinPolarisCompiler *c = [[PectinPolarisCompiler alloc] init];
        c->_device = self;
        if (!__sync_bool_compare_and_swap(&sCompiler, nil, c)) [c release];
    }
    return sCompiler;
}
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)err {
    return new_compute_pipeline(self, fn, nil, nil, 0, err);
}
- (id)newComputePipelineStateWithFunction:(id)fn options:(MTLPipelineOption)opts reflection:(id *)refl
                                    error:(NSError **)err {
    (void)opts;
    if (refl) *refl = nil;
    return new_compute_pipeline(self, fn, nil, nil, 0, err);
}
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc options:(MTLPipelineOption)opts
                                 reflection:(id *)refl error:(NSError **)err {
    (void)opts;
    if (refl) *refl = nil;
    return new_compute_pipeline(self, [desc computeFunction], [desc linkedFunctions], [desc label],
                                [desc maxTotalThreadsPerThreadgroup], err);
}
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc error:(NSError **)err {
    return [self newComputePipelineStateWithDescriptor:desc options:0 reflection:NULL error:err];
}
- (void)newComputePipelineStateWithFunction:(id)fn completionHandler:(void (^)(id, NSError *))handler {
    NSError *err = nil;
    id p = new_compute_pipeline(self, fn, nil, nil, 0, &err);
    call_block2((id)handler, p, err);
    [p release];
}
- (void)newComputePipelineStateWithFunction:(id)fn options:(MTLPipelineOption)opts
                          completionHandler:(void (^)(id, id, NSError *))handler {
    (void)opts;
    NSError *err = nil;
    id p = new_compute_pipeline(self, fn, nil, nil, 0, &err);
    call_block3((id)handler, p, nil, err);
    [p release];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc options:(MTLPipelineOption)opts
                            completionHandler:(void (^)(id, id, NSError *))handler {
    NSError *err = nil;
    id p = [self newComputePipelineStateWithDescriptor:desc options:opts reflection:NULL error:&err];
    call_block3((id)handler, p, nil, err);
    [p release];
}
- (id)newCommandQueue {
    PectinPolarisCommandQueue *q = [[PectinPolarisCommandQueue alloc] init];
    q->_device = [self retain];
    return q;
}
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)n { (void)n; return [self newCommandQueue]; }
static int is_private(NSUInteger options) {
    return ((options >> MTLResourceStorageModeShift) & 0xf) == MTLStorageModePrivate;
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return new_buffer(self, length, options, is_private(options) || length > kDirectMaxBytes);
}
/* The client's memory is the buffer's contents, so it is uploaded before
 * and read back after the GPU uses it, like any host copy. */
- (id)newBufferWithBytesNoCopy:(void *)ptr length:(NSUInteger)length options:(MTLResourceOptions)options
                   deallocator:(id)deallocator {
    const NSUInteger mode = (options >> MTLResourceStorageModeShift) & 0xf;
    if (!ptr || mode == MTLStorageModePrivate) return nil;
    const BOOL readOnly = !host_range_writable(ptr, length);
    PectinPolarisBuffer *b = new_buffer(self, length, MTLResourceStorageModePrivate, readOnly || length > kDirectMaxBytes);
    if (!b) return nil;
    b->_options = options;
    b->_host = ptr;
    b->_hostBytes = length;
    b->_clientHost = YES;
    b->_readOnlyHost = readOnly;
    managed_init(b);
    b->_deallocator = [deallocator copy];
    if (readOnly && b->_high) {
        os_unfair_lock_lock(&gPol.gpuLock);
        for (int i = 0; i < kVerifyMax; ++i)
            if (!gVerifyBufs[i]) {
                gVerifyBufs[i] = b; /* not retained: dealloc takes it out */
                break;
            }
        os_unfair_lock_unlock(&gPol.gpuLock);
    }
    return b;
}
- (id)newBufferWithBytes:(const void *)ptr length:(NSUInteger)length options:(MTLResourceOptions)options {
    PectinPolarisBuffer *b = new_buffer(self, length, options, is_private(options) || length > kDirectMaxBytes);
    if (!b) return nil;
    if (b->_host) {
        memcpy(b->_host, ptr, length);
        b->_hostSet = YES;
    } else if (b->_high) {
        os_unfair_lock_lock(&gPol.gpuLock);
        host_ensure();
        const int ok = stage_upload(b->_offset, ptr, length);
        os_unfair_lock_unlock(&gPol.gpuLock);
        if (!ok) {
            [b release];
            return nil;
        }
    } else {
        /* private: straight to VRAM through a padded copy */
        uint8_t *tmp = calloc(1, b->_allocLength);
        if (!tmp) {
            [b release];
            return nil;
        }
        memcpy(tmp, ptr, length);
        vram_write(b->_offset, tmp, b->_allocLength);
        vram_barrier();
        free(tmp);
    }
    return b;
}
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)desc {
    if (!desc || ![desc size] || !gPol.ready) return nil;
    PectinPolarisHeap *h = [[PectinPolarisHeap alloc] init];
    h->_device = [self retain];
    h->_size = ([desc size] + kAlign - 1) & ~(uint64_t)(kAlign - 1);
    h->_options = (NSUInteger)[desc storageMode] << MTLResourceStorageModeShift | (NSUInteger)[desc cpuCacheMode];
    h->_hazard = [desc respondsToSelector:@selector(hazardTrackingMode)] ? [desc hazardTrackingMode]
                                                                         : MTLHazardTrackingModeTracked;
    h->_type = [desc respondsToSelector:@selector(type)] ? [desc type] : MTLHeapTypeAutomatic;
    if (h->_type == MTLHeapTypePlacement) {
        const BOOL priv = [desc storageMode] == MTLStorageModePrivate;
        h->_block = new_buffer(self, (NSUInteger)h->_size, h->_options, priv || h->_size > kDirectMaxBytes);
        if (h->_block && h->_block->_host) {
            const size_t chunks = (size_t)((h->_block->_hostBytes + kChunk - 1) / kChunk);
            h->_block->_chunkHash = calloc(chunks, sizeof *h->_block->_chunkHash);
            h->_block->_chunkSynced = calloc(chunks, 1);
        }
        if (!h->_block || (h->_block->_host && (!h->_block->_chunkHash || !h->_block->_chunkSynced))) {
            fprintf(stderr, "PectinPolaris: no memory for a heap of %llu bytes\n", (unsigned long long)h->_size);
            [h release];
            return nil;
        }
    }
    return h;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    (void)options;
    return (MTLSizeAndAlign){((NSUInteger)length + kAlign - 1) & ~(NSUInteger)(kAlign - 1), kAlign};
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    struct paco_texture_layout l;
    char err[200] = "no descriptor";
    if (!desc || !texture_layout(desc, 0, &l, err, sizeof err)) {
        fprintf(stderr, "PectinPolaris: texture: %s\n", err);
        return (MTLSizeAndAlign){0, 0};
    }
    return (MTLSizeAndAlign){(NSUInteger)((l.size + kAlign - 1) & ~(uint64_t)(kAlign - 1)), kAlign};
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)desc { return new_texture(self, nil, desc, NSUIntegerMax); }
- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    if (!desc) return nil;
    PectinPolarisSampler *s = [[PectinPolarisSampler alloc] init];
    s->_device = [self retain];
    s->_label = [[desc label] copy];
    s->_state = (struct paco_sampler){
        .min_linear = [desc minFilter] != 0,
        .mag_linear = [desc magFilter] != 0,
        .mip = (uint8_t)[desc mipFilter],
        .address = {(uint8_t)[desc sAddressMode], (uint8_t)[desc tAddressMode], (uint8_t)[desc rAddressMode]},
        .border = (uint8_t)[desc borderColor],
        .compare = (uint8_t)[desc compareFunction],
        .max_aniso = (uint8_t)MIN([desc maxAnisotropy], 16),
        .unnormalized = ![desc normalizedCoordinates],
        .lod_min = [desc lodMinClamp],
        .lod_max = [desc lodMaxClamp],
    };
    return s;
}
/* Metal's validation ends a program that builds a mesh pipeline if a count of 1 isn't supported */
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count == 1; }
/* Not supported. Callers that check for a method before they call it (Rust's objc2) end the program without these. */
- (id)newIndirectCommandBufferWithDescriptor:(id)desc maxCommandCount:(NSUInteger)count options:(NSUInteger)options {
    (void)desc, (void)count, (void)options;
    return nil;
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type pixelFormat:(NSUInteger)format sampleCount:(NSUInteger)samples
                          sparsePageSize:(NSInteger)page {
    (void)type, (void)format, (void)samples, (void)page;
    return MTLSizeMake(0, 0, 0);
}
/* offset and bytesPerRow of a texture on a buffer: 64 texels, and 256 bytes */
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(NSUInteger)format { return paco_linear_pitch_align((uint32_t)format); }
- (NSUInteger)readWriteTextureSupport { return 2; /* MTLReadWriteTextureTier2: kernels load any format from its descriptor */ }
- (NSUInteger)maxTextureWidth1D { return 16384; }
- (NSUInteger)maxTextureWidth2D { return 16384; }
- (NSUInteger)maxTextureHeight2D { return 16384; }
- (NSUInteger)maxTextureWidth3D { return 2048; }
- (NSUInteger)maxTextureHeight3D { return 2048; }
- (NSUInteger)maxTextureDepth3D { return 2048; }
- (NSUInteger)maxTextureDimensionCube { return 16384; }
- (NSUInteger)maxTextureLayers { return 2048; }
- (NSUInteger)maxComputeBuffers { return kSlots; }
- (NSUInteger)maxComputeTextures { return PACO_TEXTURE_SLOTS; }
- (NSUInteger)maxComputeSamplers { return PACO_SAMPLER_SLOTS; }
/* Metal enumerates this device in every process that lists devices: a
 * selector it lacks is answered with zeros and named on stderr rather than
 * raising. */
POLARIS_FORWARDING("MTLDevice", "MTLDeviceSPI")
@end
