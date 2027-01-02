/*
 * SPDX-License-Identifier: MIT
 * The Metal device that apps get (WindowServer has its own, in MalumAltraMetal.m, which includes this file).
 * Libraries and functions are Apple's: _MTLDevice makes them, and each function carries its AIR. Everything else is
 * recorded into a byte stream and run by a renderer process of the app's own (rwa/malum_appd.c, malum_app_proto.h).
 * Learned from pectin's device.m (MIT): leaving libraries to the base class, the compiler object that answers the
 * reflection of stitchable functions, and which limits CoreImage reads.
 */
#include "malum_app_proto.h"
#include "malum_frame.h"
#include "malum_app_rates.h"
#include "malum_app_journal.h"

typedef struct mg_lock AppLock;
extern uint32_t notify_register_check(const char *name, int *token);
extern uint32_t notify_set_state(int token, uint64_t state);
extern uint32_t notify_get_state(int token, uint64_t *state);
extern uint32_t notify_post(const char *name);
extern int os_sync_wait_on_address_with_timeout(void *a, uint64_t value, size_t size, uint32_t flags, uint32_t clock,
                                                uint64_t ns);
extern int os_sync_wake_by_address_all(void *a, size_t size, uint32_t flags);
extern int kill(int pid, int sig);
extern int *__error(void);
extern long read(int fd, void *buf, size_t n);
extern void *realloc(void *p, size_t n);
extern void *pthread_self(void);
extern int pthread_main_np(void);
extern id dispatch_queue_create(const char *label, id attr);
extern void dispatch_async(id queue, void (^block)(void));
extern struct dispatch_queue_s _dispatch_main_q;
extern void dispatch_sync(id queue, void (^block)(void));
extern uint64_t dispatch_time(uint64_t when, int64_t ns);
extern void dispatch_after(uint64_t when, id queue, void (^block)(void));
extern id dispatch_data_create(const void *p, size_t n, id queue, id destructor);
extern void *IOSurfaceCreate(id properties);
extern uint32_t IOSurfaceGetPixelFormat(void *surface);
extern BOOL IOSurfaceIsInUse(void *surface);
extern long CFGetRetainCount(const void *o);
extern void *IOSurfaceCopyValue(void *surface, void *key);
extern void IOSurfaceSetValue(void *surface, void *key, void *value);
extern void IOSurfaceRemoveValue(void *surface, void *key);

@interface NSObject (MalumAppHints)
+ (id)numberWithUnsignedLong:(NSUInteger)v;
+ (id)numberWithBool:(BOOL)v;
+ (id)dictionary;
+ (id)dictionaryWithObject:(id)o forKey:(id)k;
+ (id)errorWithDomain:(id)domain code:(NSInteger)code userInfo:(id)info;
+ (id)instanceMethodSignatureForSelector:(SEL)sel;
- (void)setObject:(id)o forKey:(id)k;
- (NSUInteger)count;
- (id)objectAtIndex:(NSUInteger)i;
- (const void *)bytes;
- (id)initWithBytes:(const void *)p length:(NSUInteger)n;
- (NSUInteger)length;
- (id)bitcodeData;
- (void)present;
- (id)dispatchQueue;
- (BOOL)isKindOfClass:(id)c;
@end

static double app_now(void) { return (double)clock_gettime_nsec_np(8) / 1e9; }
static void app_log(const char *fmt, ...) {
    static int n;
    if (++n > 400) return;
    char b[512];
    extern int vsnprintf(char *s, size_t n, const char *fmt, __builtin_va_list ap);
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    ravyn_public_log(b);
}
/* WebKit draws WebGL only for a Mac2 device. That family promises more than works here, so other programs don't see it.
 * A page's shader that never ends stops the whole desktop: the file turns WebGL off */
static int app_webgl(void) {
    static int on = -1;
    if (on < 0) {
        const char *prog = getprogname();
        int fd = prog && !strcmp(prog, "com.apple.WebKit.GPU") ? open("/Library/GPUBundles/malum-no-webgl", 0) : 0;
        on = fd < 0;
        if (fd > 0) close(fd);
    }
    return on;
}
/* Godot's Metal renderer needs an Apple GPU: it counts down from Apple 9 to the newest family there is, without end when
 * there is none. Known by that and by a class of its own, as games made with Godot have names of theirs. Its Vulkan
 * renderer must not see one: MoltenVK, which counts up, then uses what only Apple's GPUs do, and the window stays black */
static BOOL app_apple_family(NSInteger f) {
    static NSInteger last;
    static BOOL godot;
    if (f == 5001) return godot; /* Metal 3, for argument buffers without encoders */
    if (f < 1001 || f > 1009) return NO;
    if (f == 1007 && last == 1008 && objc_getClass("GodotApplication")) godot = YES;
    last = f == 1009 || (f == 1008 && last == 1009) ? f : 0;
    return godot && f <= 1007;
}
/* Chess draws with Metal only for an Apple2 GPU, and else with OpenGL: on a stock Mac with the Mac's own GPU, and on the Pi 5 its
 * window stays white. Apple's image filters that it blurs its reflections with want an Apple1 */
static BOOL app_chess_family(NSInteger f) {
#ifdef WINDFALL_ADDON
    const char *prog = getprogname();
    return (f == 1001 || f == 1002) && prog && !strcmp(prog, "Chess");
#else
    return (void)f, NO;
#endif
}
/* Blender's window opens only on a Mac2 device. Mac1 has it use more than 31 textures at a time */
static BOOL app_blender_family(NSInteger f) {
    const char *prog = getprogname();
    return (f == 2001 || f == 2002) && prog && !strcmp(prog, "Blender");
}
/* To find out what a program needs: WINDFALL_APP_FAMILIES=2002,5001 has it see these families too, and tells of each one that it asks
 * for. They promise more than works here, so it is only for tests */
static BOOL app_test_family(NSInteger f, BOOL known) {
    static const char *const none = "-", *families; /* read once: ANGLE asks twice for every draw */
    if (!families) families = getenv("WINDFALL_APP_FAMILIES") ? getenv("WINDFALL_APP_FAMILIES") : none;
    const char *p = families;
    if (p == none) return known;
    BOOL listed = NO;
    while (*p && !listed) {
        NSInteger v = 0;
        while (*p >= '0' && *p <= '9') v = v * 10 + *p++ - '0';
        listed = v == f;
        if (*p) p++;
    }
    char b[96];
    const int n = snprintf(b, sizeof b, "windfall: asked for GPU family %ld: %s\n", (long)f,
                           known ? "yes" : listed ? "yes, by WINDFALL_APP_FAMILIES" : "no");
    (void)!write(2, b, (size_t)n);
    return known || listed;
}
/* a property of one of Metal's descriptors, which may lack it */
static NSUInteger app_u(id o, const char *name, NSUInteger otherwise) {
    SEL s = sel_registerName(name);
    return o && [o respondsToSelector:s] ? ((NSUInteger (*)(id, SEL))objc_msgSend)(o, s) : otherwise;
}
static NSUInteger app_b(id o, const char *name) {
    SEL s = sel_registerName(name);
    return o && [o respondsToSelector:s] && ((BOOL (*)(id, SEL))objc_msgSend)(o, s) ? 1 : 0;
}
static id app_o(id o, const char *name) {
    SEL s = sel_registerName(name);
    return o && [o respondsToSelector:s] ? ((id (*)(id, SEL))objc_msgSend)(o, s) : nil;
}
static float app_f(id o, const char *name, float otherwise) {
    SEL s = sel_registerName(name);
    return o && [o respondsToSelector:s] ? ((float (*)(id, SEL))objc_msgSend)(o, s) : otherwise;
}
static MTLSize app_size(id o, const char *name) {
    SEL s = sel_registerName(name);
    return o && [o respondsToSelector:s] ? ((MTLSize (*)(id, SEL))objc_msgSend)(o, s) : (MTLSize){0, 0, 0};
}
static id app_str(const char *s) { return [objc_getClass("NSString") stringWithUTF8String:s]; }
static id app_error(const char *domain, NSInteger code, const char *msg) {
    id info = [objc_getClass("NSDictionary") dictionaryWithObject:app_str(msg) forKey:app_str("NSLocalizedDescription")];
    return [objc_getClass("NSError") errorWithDomain:app_str(domain) code:code userInfo:info];
}
/* a command buffer's: out of memory (8) is one that ANGLE lives with */
static id app_failed(const char *why) {
    const char *at = why;
    while (*at && !ravyn_has_prefix(at, MA_NO_TEXTURE)) at++;
    return app_error("MTLCommandBufferErrorDomain", *at ? 8 : 1, why);
}
static uint32_t app_bpp(NSUInteger pf) {
    if (pf == 250 || pf == 240 || pf == 241 || pf == 26 || pf == 576 || pf == 577) return 2;
    if (pf == 116) return 8; /* RGBA16Bfloat */
    return (uint32_t)ravyn_bpp(pf);
}
/* a format's blocks, 1x1 for one that isn't compressed; false for a format we don't know the size of */
static int app_block(NSUInteger pf, struct ma_block *b) {
    if (ma_compressed((uint32_t)pf, b)) return 1;
    *b = (struct ma_block){1, 1, app_bpp(pf)};
    if (b->bytes != 4) return 1;
    switch (pf) { /* ravyn_bpp says 4 for every format it doesn't know */
    case 53: case 54: case 55: case 60: case 62: case 63: case 64: case 65: case 70: case 71: case 72: case 73: case 74:
    case 80: case 81: case 90: case 91: case 92: case 93: case 94: case 252: case 255: case 262: case 550: case 551:
    case 554: case 555: case 66: case 84: case 85: case 578: case 579: case 586:
        return 1;
    }
    return 0;
}
static NSUInteger app_texel_bytes(NSUInteger pf, NSUInteger w, NSUInteger h) {
    struct ma_block b;
    app_block(pf, &b);
    return (w + b.w - 1) / b.w * ((h + b.h - 1) / b.h) * b.bytes;
}

/* ---- the renderer ---- */
struct app_span { size_t at, len; int used; };
struct app_arena {
    uint8_t *p;
    size_t size;
    uint32_t id;
    struct app_span *span;
    unsigned spans, room;
    struct app_arena *next;
};
static struct {
    AppLock lock;     /* everything below, and the control surface; held while the renderer works */
    uint32_t asking;  /* threads that wait for it */
    AppLock mem_lock; /* the arenas */
    AppLock setup_lock; /* the setup bytes, which an app adds to while the renderer works; no other lock is taken inside */
    int state;        /* 0 not tried, 1 connected, -1 gone */
    struct ma_ctl *ctl;
    uint8_t *data;
    uint32_t seq;
    uint8_t *setup; /* objects made and freed since the last request; they go first */
    size_t setup_len, setup_room;
    struct app_arena *arenas;
    struct ma_journal journal; /* what the renderer has, for the next one if it crashes */
    uint32_t later;   /* the last number for later results that a renderer gave out */
    int hello;        /* MA_HELLO's token */
    uint32_t sid;     /* the control surface's */
} gApp;
/* After a crash, the app gets another renderer: this many in APP_AGAIN_S seconds, as what crashed it may come again in each frame.
 * The numbers in from..to were a dead renderer's, and their results never come. */
enum { APP_AGAIN = 3, APP_AGAIN_S = 60, APP_LOST = 8 };
static struct { uint32_t from, to; } gAppLost[APP_LOST]; /* atomic, as results are waited for without the lock */
static uint32_t gAppCrashes;
static uint32_t gAppNextId;
static uint32_t gAppCommits; /* command buffers that the app has committed */
/* The renderer's tables have a place for every ID up to the highest, so they are used again, the one freed longest ago first.
 * Some rest: a shader that still names what is gone finds nothing there for a while, as before. */
enum { APP_IDS_REST = 1024 };
static struct { uint32_t *id, first, count, room; } gAppFree; /* a ring; under setup_lock */
static uint32_t app_id(void) {
    uint32_t id = 0;
    os_unfair_lock_lock(&gApp.setup_lock);
    if (gAppFree.count > APP_IDS_REST) {
        id = gAppFree.id[gAppFree.first];
        gAppFree.first = (gAppFree.first + 1) % gAppFree.room;
        gAppFree.count--;
    }
    os_unfair_lock_unlock(&gApp.setup_lock);
    return id ? id : __atomic_add_fetch(&gAppNextId, 1, __ATOMIC_RELAXED);
}
/* once its MA_FREE is among the setup bytes: whatever takes the ID next comes after that */
static void app_id_free(uint32_t id) {
    os_unfair_lock_lock(&gApp.setup_lock);
    if (gAppFree.count == gAppFree.room) {
        const uint32_t room = gAppFree.room * 2 + 4096;
        uint32_t *ids = malloc(room * sizeof *ids);
        if (ids) {
            for (uint32_t i = 0; i < gAppFree.count; i++) ids[i] = gAppFree.id[(gAppFree.first + i) % gAppFree.room];
            free(gAppFree.id);
            gAppFree.id = ids;
            gAppFree.room = room;
            gAppFree.first = 0;
        }
    }
    if (gAppFree.count < gAppFree.room) gAppFree.id[(gAppFree.first + gAppFree.count++) % gAppFree.room] = id;
    os_unfair_lock_unlock(&gApp.setup_lock);
}

static void *app_surface(size_t rows, uint32_t *sid) {
    static const char *const key[] = {"IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerElement", "IOSurfaceBytesPerRow"};
    const NSUInteger val[] = {MA_ROW / 4, rows, 4, MA_ROW};
    id d = [objc_getClass("NSMutableDictionary") dictionary];
    for (int i = 0; i < 4; i++) [d setObject:[objc_getClass("NSNumber") numberWithUnsignedLong:val[i]] forKey:app_str(key[i])];
    [d setObject:[objc_getClass("NSNumber") numberWithBool:YES] forKey:app_str("IOSurfaceIsGlobal")]; /* a number is ignored */
    void *s = IOSurfaceCreate(d);
    if (!s || IOSurfaceGetBytesPerRow(s) != MA_ROW) return NULL;
    *sid = IOSurfaceGetID(s);
    return IOSurfaceGetBaseAddress(s);
}
static int app_daemon_runs(void) {
    int token;
    uint64_t v = 0;
    return !notify_register_check(MA_READY, &token) && !notify_get_state(token, &v) && v == 1;
}
/* until a renderer has the control surface; what ma_ctl.claimed was then, 2 if one has */
static uint32_t app_claim(struct ma_ctl *c, uint32_t sid) {
    for (int i = 0; i < 40 && c->claimed < 2; i++) {
        if (i % 4 == 0 && !c->claimed) {
            notify_set_state(gApp.hello, sid);
            notify_post(MA_HELLO);
        }
        uint32_t seen = c->claimed;
        if (seen < 2) os_sync_wait_on_address_with_timeout(&c->claimed, seen, 4, 1, 32, 250000000);
    }
    const uint32_t claimed = __atomic_load_n(&c->claimed, __ATOMIC_ACQUIRE);
    if (claimed != 2 && __atomic_exchange_n(&c->claimed, MA_NO_RENDERER, __ATOMIC_ACQ_REL) != 2) return claimed; /* so none starts for us later */
    return 2;
}
static int app_connect(void) {
    if (gApp.state) return gApp.state;
    gApp.state = -1;
    uint32_t sid = 0;
    struct ma_ctl *c = app_surface(MA_CTL_ROWS, &sid);
    if (!c) return app_log("app: no shared memory"), -1;
    c->version = MA_VERSION;
    c->pid = (uint32_t)getpid();
    __atomic_store_n(&c->magic, MA_MAGIC, __ATOMIC_RELEASE);
    if (notify_register_check(MA_HELLO, &gApp.hello)) return app_log("app: no notifications"), -1;
    const uint32_t claimed = app_claim(c, sid);
    if (claimed != 2) return app_log("app: no renderer (claimed %u)", claimed), -1;
    gApp.ctl = c;
    gApp.sid = sid;
    gApp.data = (uint8_t *)c + MA_DATA;
    app_log("app: renderer %u, surface %u", c->server, sid);
    return gApp.state = 1;
}
/* what differs between a card and llvmpipe: starts the renderer if none runs yet */
static BOOL app_on_card(void) {
    os_unfair_lock_lock(&gApp.lock);
    const BOOL card = app_connect() > 0 && gApp.ctl->card;
    os_unfair_lock_unlock(&gApp.lock);
    return card;
}
static int app_gone(const struct ma_ctl *c) {
    return kill((int)__atomic_load_n(&c->server, __ATOMIC_ACQUIRE), 0) && *__error() == 3; /* ESRCH */
}
/* What is in gApp.data, done by this renderer: 0, or -1 when it has ended */
static int app_send(size_t len) {
    struct ma_ctl *c = gApp.ctl;
    c->len = (uint32_t)len;
    __atomic_store_n(&c->req, ++gApp.seq, __ATOMIC_RELEASE);
    os_sync_wake_by_address_all(&c->req, 4, 1);
    uint32_t r;
    while ((r = __atomic_load_n(&c->rep, __ATOMIC_ACQUIRE)) != gApp.seq) {
        os_sync_wait_on_address_with_timeout(&c->rep, r, 4, 1, 32, 500000000);
        if (app_gone(c) && __atomic_load_n(&c->rep, __ATOMIC_ACQUIRE) != gApp.seq) return -1;
    }
    if (c->later) gApp.later = c->later;
    return 0;
}
/* The renderer has ended: another one, which is told what this one had. 0, or -1 for good */
static int app_renew(void) {
    static double when[APP_AGAIN];
    struct ma_ctl *c = gApp.ctl;
    do {
        const double began = app_now();
        double *oldest = &when[gAppCrashes % APP_AGAIN];
        if (*oldest && began - *oldest < APP_AGAIN_S) {
            app_log("app: the renderer ended %d times in %.0f s, no other one", APP_AGAIN + 1, began - *oldest);
            break;
        }
        *oldest = began;
        const uint32_t n = gAppCrashes++, came = __atomic_load_n(&c->came, __ATOMIC_ACQUIRE);
        app_log("app: the renderer %u ended", c->server);
        __atomic_store_n(&gAppLost[n % APP_LOST].from, came, __ATOMIC_RELAXED);
        __atomic_store_n(&gAppLost[n % APP_LOST].to, gApp.later, __ATOMIC_RELEASE);
        __atomic_store_n(&c->came, gApp.later, __ATOMIC_RELEASE); /* the next one counts on from here */
        os_sync_wake_by_address_all(&c->came, 4, 1);
        c->rep = gApp.seq; /* it must not do the last request again */
        c->frames = c->later = 0;
        __atomic_store_n(&c->claimed, 0, __ATOMIC_RELEASE);
        if (app_claim(c, gApp.sid) != 2) break;
        struct ma_journal_at at = {0};
        size_t len;
        int rc = 0;
        while (!rc && (len = ma_journal_again(&gApp.journal, &at, gApp.data, MA_DATA_SIZE))) rc = app_send(len);
        if (!rc) {
            app_log("app: renderer %u took over after %.0f ms, with %lu objects in %lu KB", c->server, (app_now() - began) * 1e3,
                    gApp.journal.count, gApp.journal.bytes >> 10);
            return 0;
        }
    } while (1);
    gApp.state = -1;
    return -1;
}
/* For tests: a program that starts with WINDFALL_APP_CRASH set, and sets it to "next", has the next request crash the renderer */
static size_t app_crash(void) {
    static int test = -1;
    const char *now = test ? getenv("WINDFALL_APP_CRASH") : NULL;
    if (test < 0) test = now != NULL;
    if (!now || strcmp(now, "next")) return 0;
    extern int setenv(const char *name, const char *value, int over);
    setenv("WINDFALL_APP_CRASH", "done", 1);
    *(struct ma_cmd *)gApp.data = (struct ma_cmd){MA_CRASH, sizeof(struct ma_cmd)};
    return sizeof(struct ma_cmd);
}
/* one request, with the lock held; 0, or -1 when the renderer could not do it */
static int app_request(const uint8_t *b, size_t len) {
    if (app_connect() < 0) return -1;
    for (int tries = ma_journal_repeats(((const struct ma_cmd *)b)->type) ? 2 : 1; tries; tries--) {
        if (app_gone(gApp.ctl) && app_renew()) return -1; /* since the last request, so this one isn't why */
        const size_t crash = app_crash();
        memcpy(gApp.data + crash, b, len);
        if (app_send(len + crash)) continue;
        /* a refused pipeline comes alone */
        if (!gApp.ctl->status || ((((const struct ma_cmd *)b)->len + 7ul) & ~7ul) < len) ma_journal_request(&gApp.journal, b, len);
        return 0;
    }
    app_log("app: the renderer ended during a request that starts with command %u", ((const struct ma_cmd *)b)->type);
    return -1;
}
static void app_setup(const void *cmd, size_t len) {
    os_unfair_lock_lock(&gApp.setup_lock);
    size_t need = gApp.setup_len + ((len + 7) & ~7ul);
    if (need > gApp.setup_room) {
        gApp.setup_room = need * 2 + 4096;
        gApp.setup = realloc(gApp.setup, gApp.setup_room);
    }
    memcpy(gApp.setup + gApp.setup_len, cmd, len);
    gApp.setup_len = need;
    os_unfair_lock_unlock(&gApp.setup_lock);
}
/* the whole stream, cut between commands where it is too long. The first failure goes to err; out gets the last reply */
static int app_run_later(const uint8_t *b, size_t len, char *err, size_t errlen, void *out, size_t outlen, uint32_t *later) {
    int rc = 0;
    len = (len + 7) & ~7ul; /* commands count in 8 bytes: a remainder would wrap `left` below, endlessly */
    if (errlen) err[0] = 0;
    __atomic_add_fetch(&gApp.asking, 1, __ATOMIC_ACQ_REL);
    os_unfair_lock_lock(&gApp.lock);
    __atomic_sub_fetch(&gApp.asking, 1, __ATOMIC_ACQ_REL);
    /* taken, not read in place: the app may make the next command buffer's objects meanwhile */
    os_unfair_lock_lock(&gApp.setup_lock);
    uint8_t *const setup = gApp.setup;
    const size_t setup_len = gApp.setup_len;
    if (setup_len) gApp.setup = NULL, gApp.setup_len = gApp.setup_room = 0;
    os_unfair_lock_unlock(&gApp.setup_lock);
    for (int part = setup_len ? 0 : 1; part < 2 && rc >= 0; part++) {
        const uint8_t *p = part ? b : setup;
        size_t left = part ? len : setup_len;
        while (left) {
            size_t n = 0;
            while (n < left) {
                size_t l = (((const struct ma_cmd *)(p + n))->len + 7ul) & ~7ul;
                if (n + l > MA_DATA_SIZE) break;
                n += l;
            }
            if (!n || app_request(p, n)) {
                if (errlen) snprintf(err, errlen, n ? "the renderer is gone" : "a command that does not fit");
                rc = -1;
                break;
            }
            if (gApp.ctl->status) {
                if (!rc && errlen) snprintf(err, errlen, "%s", gApp.ctl->err);
                if (part) rc = 1;
                app_log("app: %u refused: %s", gApp.ctl->refused, gApp.ctl->err);
            }
            p += n;
            left -= n;
        }
    }
    if (setup_len) free(setup);
    if (!rc && out && gApp.ctl->out_len >= outlen) memcpy(out, gApp.data, outlen);
    else if (!rc && out) {
        if (errlen) snprintf(err, errlen, "a reply of %u bytes instead of %zu: is the renderer from another build?", gApp.ctl->out_len, outlen);
        rc = 1;
    }
    if (later) *later = rc >= 0 ? gApp.ctl->later : 0;
    os_unfair_lock_unlock(&gApp.lock);
    return rc;
}
static int app_run(const uint8_t *b, size_t len, char *err, size_t errlen, void *out, size_t outlen) {
    return app_run_later(b, len, err, errlen, out, outlen, NULL);
}
/* until the results with that number (ma_ctl.later) are in our memory; 0, or -1 with the reason that they are not */
static int app_came(uint32_t n, char *err, size_t errlen) {
    struct ma_ctl *c = gApp.ctl;
    uint32_t came;
    int again = 0;
    while ((int32_t)((came = __atomic_load_n(&c->came, __ATOMIC_ACQUIRE)) - n) < 0) {
        os_sync_wait_on_address_with_timeout(&c->came, came, 4, 1, 32, 500000000);
        if ((int32_t)(__atomic_load_n(&c->came, __ATOMIC_ACQUIRE) - n) < 0 && app_gone(c)) {
            os_unfair_lock_lock(&gApp.lock); /* unless another thread has seen to it */
            const int gone = gApp.state < 0 || again++ > APP_AGAIN || (app_gone(c) && app_renew());
            os_unfair_lock_unlock(&gApp.lock);
            if (gone) return snprintf(err, errlen, "the renderer is gone"), -1;
        }
    }
    for (int i = 0; i < APP_LOST; i++) {
        const uint32_t to = __atomic_load_n(&gAppLost[i].to, __ATOMIC_ACQUIRE);
        if ((int32_t)(n - __atomic_load_n(&gAppLost[i].from, __ATOMIC_RELAXED)) > 0 && (int32_t)(to - n) >= 0)
            return snprintf(err, errlen, "the renderer ended"), -1;
    }
    if (c->bad[n % 8] != n) return 0;
    snprintf(err, errlen, "%s", c->bad_err);
    return -1;
}

static struct app_arena *app_alloc(size_t len, size_t *at) {
    len = (len + 255) & ~255ul;
    if (len >= 65536) len = (len + 16383) & ~16383ul;
    os_unfair_lock_lock(&gApp.mem_lock);
    struct app_arena *a;
    for (a = gApp.arenas; a; a = a->next)
        for (unsigned i = 0; i < a->spans; i++) {
            struct app_span *s = &a->span[i];
            if (s->used || s->len < len) continue;
            if (s->len > len) {
                if (a->spans == a->room) {
                    a->room = a->room * 2 + 64;
                    a->span = realloc(a->span, a->room * sizeof *s);
                    s = &a->span[i];
                }
                for (unsigned j = a->spans; j > i + 1; j--) a->span[j] = a->span[j - 1];
                a->span[i + 1] = (struct app_span){s->at + len, s->len - len, 0};
                a->spans++;
                s->len = len;
            }
            s->used = 1;
            *at = s->at;
            goto done;
        }
    size_t size = len > (16ul << 20) ? (len + MA_ROW - 1) & ~(MA_ROW - 1ul) : 64ul << 20;
    uint32_t sid = 0;
    uint8_t *p = app_surface(size / MA_ROW, &sid);
    if (p) {
        a = calloc(1, sizeof *a);
        a->p = p;
        a->size = size;
        a->id = app_id();
        a->room = 64;
        a->span = calloc(64, sizeof *a->span);
        a->span[0] = (struct app_span){0, len, 1};
        a->spans = 1;
        if (size > len) a->span[a->spans++] = (struct app_span){len, size - len, 0};
        a->next = gApp.arenas;
        gApp.arenas = a;
        *at = 0;
        struct ma_arena m = {{MA_ARENA, sizeof m}, a->id, sid, size};
        app_setup(&m, sizeof m);
    }
done:
    os_unfair_lock_unlock(&gApp.mem_lock);
    return a;
}
static void app_unalloc(struct app_arena *a, size_t at) {
    os_unfair_lock_lock(&gApp.mem_lock);
    for (unsigned i = 0; i < a->spans; i++) {
        if (a->span[i].at != at) continue;
        a->span[i].used = 0;
        unsigned from = i, to = i;
        if (to + 1 < a->spans && !a->span[to + 1].used) to++;
        if (from && !a->span[from - 1].used) from--;
        if (to > from) {
            a->span[from].len = a->span[to].at + a->span[to].len - a->span[from].at;
            for (unsigned j = to + 1; j < a->spans; j++) a->span[j - (to - from)] = a->span[j];
            a->spans -= to - from;
        }
        break;
    }
    os_unfair_lock_unlock(&gApp.mem_lock);
}

/* ---- objects ---- */
@class MalumAppDevice, MalumAppHeap, MalumAppCommands;
@interface MalumAppObject : NSObject {
@public
    MalumAppDevice *_device;
    uint32_t _id;
    id _label;
    uint64_t _usedBy; /* the last command buffer that said it uses this */
    unsigned _keptAt; /* where the last command buffer that kept this has it, atomic */
}
- (const char *)protocols;
- (int)usedOften;
@end
@implementation MalumAppObject
- (int)usedOften { return 0; }
RAVYN_RESOLVE_FALLBACK
- (void)dealloc {
    if (_id) {
        struct ma_free m = {{MA_FREE, sizeof m}, _id, 0};
        app_setup(&m, sizeof m);
        app_id_free(_id);
    }
    [_label release];
    [super dealloc];
}
- (id)device { return (id)_device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l {
    id old = _label;
    _label = [l copy];
    [old release];
}
- (const char *)protocols { return ""; }
- (BOOL)conformsToProtocol:(Protocol *)p {
    const char *n = p ? protocol_getName(p) : "", *q = [self protocols];
    size_t len = strlen(n);
    while (*q) { /* "MTLBuffer" also stands for MTLBufferSPI */
        const char *e = q;
        while (*e && *e != ' ') e++;
        size_t l = (size_t)(e - q);
        if (len >= l) {
            size_t i = 0;
            while (i < l && n[i] == q[i]) i++;
            if (i == l && (len == l || (len == l + 3 && n[l] == 'S' && n[l + 1] == 'P' && n[l + 2] == 'I'))) return YES;
        }
        q = *e ? e + 1 : e;
    }
    return [super conformsToProtocol:p];
}
@end

@interface MalumAppResource : MalumAppObject {
@public
    MalumAppHeap *_heap;
    size_t _heapOffset, _bytes, _taken; /* _taken: of the heap */
    NSUInteger _options; /* MTLResourceOptions */
    int _aliasable, _purgeable, _keeps; /* _keeps: its memory is never purgeable */
}
@end
id objc_initWeak(id *at, id o);
id objc_storeWeak(id *at, id o);
id objc_loadWeakRetained(id *at);
void objc_moveWeak(id *to, id *from);
void objc_destroyWeak(id *at);
@interface MalumAppHeap : MalumAppObject {
@public
    size_t _size, _used, _top;
    id *_all; /* weak references to what was made in it */
    unsigned _n, _room;
    uint32_t _made, _told; /* how often something was made in it, and what that was when _usedBy used all of it */
    int _often;            /* ... and whether some of it has to be told each time (usedOften) */
    AppLock _lock;
    NSUInteger _options, _type; /* _type: 1 places what the app says where */
    int _purgeable;
}
- (void)took:(MalumAppResource *)r;
- (void)gave:(size_t)n;
- (void)took:(MalumAppResource *)r at:(NSUInteger)at;
@end
static size_t app_allocated; /* bytes of all resources */
/* options with the hazard tracking that Metal makes of the default: 1 untracked in heaps, 2 tracked elsewhere */
static NSUInteger app_options(NSUInteger o, NSUInteger tracking) { return o >> 8 & 3 ? o : o | tracking << 8; }
/* what a purgeable state becomes: what is empty stays so until it is kept again */
static NSUInteger app_purge(int *state, NSUInteger s, int keeps) {
    const NSUInteger was = *state ? (NSUInteger)*state : 2;
    if (s != 1 && !keeps && !(was == 4 && s == 3)) *state = (int)s;
    return was;
}
@implementation MalumAppResource
- (void)dealloc {
    __atomic_sub_fetch(&app_allocated, _bytes, __ATOMIC_RELAXED);
    if (_heap) {
        if (!_aliasable) [_heap gave:_taken];
        [_heap release];
    }
    [super dealloc];
}
- (id)heap { return _heap; }
- (NSUInteger)heapOffset { return _heap && _heap->_type == 1 ? _heapOffset : 0; }
- (BOOL)isAliasable { return _heap && (_aliasable || _heap->_type == 1) ? YES : NO; }
- (MalumAppResource *)owner { return self; }
- (size_t)taking { return _bytes; } /* of a heap */
- (BOOL)doesAliasResource:(id)r {
    const MalumAppResource *a = [self owner], *b = [r respondsToSelector:@selector(owner)] ? [r owner] : nil;
    return a->_heap && b && a->_heap == b->_heap && a->_heapOffset < b->_heapOffset + b->_bytes && b->_heapOffset < a->_heapOffset + a->_bytes;
}
- (BOOL)doesAliasAnyResources:(const id *)r count:(NSUInteger)c {
    for (NSUInteger i = 0; i < c; i++) if ([self doesAliasResource:r[i]]) return YES;
    return NO;
}
- (BOOL)doesAliasAllResources:(const id *)r count:(NSUInteger)c {
    for (NSUInteger i = 0; i < c; i++) if (![self doesAliasResource:r[i]]) return NO;
    return YES;
}
- (BOOL)isPurgeable { return _purgeable > 2; }
- (void)makeAliasable {
    if (_heap && !_aliasable) {
        [_heap gave:_taken];
        if (_heapOffset + _bytes == _heap->_top) _heap->_top = _heapOffset; /* the next one goes there */
    }
    _aliasable = 1;
}
- (NSUInteger)allocatedSize { return _bytes; }
- (NSUInteger)resourceOptions { return _options; }
- (NSUInteger)cpuCacheMode { return _options & 15; }
- (NSUInteger)storageMode { return _options >> 4 & 15; }
- (NSUInteger)hazardTrackingMode { return _options >> 8 & 3; }
- (NSUInteger)protectionOptions { return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (int)setOwnerWithIdentity:(uint32_t)t { (void)t; return 0; }
/* 1 keep, 2 nonvolatile, 3 volatile, 4 empty; nothing is ever purged */
- (NSUInteger)setPurgeableState:(NSUInteger)s { return app_purge(&_purgeable, s, _keeps || _heap); }
@end

@interface MalumAppBuffer : MalumAppResource {
@public
    struct app_arena *_arena;
    size_t _at, _len;
    uint8_t *_mem, *_user; /* _user: the app's own memory, which the renderer cannot see */
    uint32_t _unmapped;    /* the app has not asked for its memory yet (MA_MAPPED); then 1 + gAppCommits when it was made */
    id _dealloc;
    void *_surface;
}
- (MalumAppBuffer *)unmapped;
- (void)map;
@end
#define APP_ZEROS (1u << 30) /* above any MTLTextureSwizzleChannels */
@interface MalumAppTexture : MalumAppResource {
@public
    NSUInteger _pf, _type, _w, _h, _d, _layers, _levels, _samples, _usage;
    NSUInteger _level0, _slice0;
    uint32_t _swizzle; /* its own; 0: none, APP_ZEROS: every channel zero */
    uint32_t _busy;    /* committed command buffers that use it or its views, and have not finished */
    uint32_t _sent;    /* MA_SHOW has gone out for the frame that is about to be presented */
    uint32_t _kept;    /* the card keeps its texels until the next MA_SHOW (MA_SHOWN_KEEPS) */
    uint32_t _filled;  /* the renderer had texels for it before: the surface's, or a pass over all of it */
    uint32_t _canvas;    /* a WebGL canvas: shown from VRAM after each command buffer that draws to it (-toShow) */
    AppLock _drawLock; /* of a canvas: from before its memory is read to when its surface says where the frame is, and while it comes back */
    void *_drawer;     /* the thread that has it */
    double _shownAt;
    uint32_t _inList, _asked; /* in gCanvases, which keeps it; the descriptor's swizzle */
    MalumAppTexture *_nextCanvas;
    MalumAppTexture *_parent;
    MalumAppBuffer *_linear; /* the texels: of a buffer, or a copy of the surface */
    MalumAppBuffer *_buffer;
    size_t _offset, _stride;
    void *_surface;
    NSUInteger _plane;
    size_t _offset2, _stride2; /* where the copy has the surface's second plane, if the format reads it too */
    int _only, _drawable, _shared; /* framebufferOnly, what CAMetalLayer marks, and shareable */
}
- (void)swizzleBy:(uint32_t)sw;
- (MalumAppTexture *)root;
- (void)copySurface:(int)in;
@end
static uint32_t app_show(MalumAppTexture *t, uint32_t how);
static uint32_t gAppFramed; /* a surface has had a frame's place on it */
/* WebGL's canvases that the card has the newest texels of. No other lock is taken with its lock */
static struct { AppLock lock; MalumAppTexture *first; uint32_t n, looks; double last; } gCanvases;
static uint32_t gCanvasMade; /* so many textures for them */
static void app_canvas_back(void *surface);
static MalumAppTexture *app_canvas_find(void *surface, NSUInteger plane, id desc);
static void app_canvas_new(MalumAppTexture *t, void *surface, id desc, const void *by);
static id app_frame_key(void) {
    static id key; /* two threads at once: one string too many */
    if (!key) key = [app_str(MALUM_FRAME_KEY) retain];
    return key;
}
/* In full screen, WindowServer would give the surface itself to the host's display. The card's display never shows that,
 * and with the frame in VRAM its texels are old: the layer asks to be drawn like any other */
static void app_compose(id drawable) {
    id layer = app_o(drawable, "layer");
    SEL set = sel_registerName("setAllowsDisplayCompositing:");
    if (!app_b(layer, "allowsDisplayCompositing") || ![layer respondsToSelector:set]) return;
    static uint32_t told;
    if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED)) app_log("app: WindowServer draws its frames, also in full screen");
    if (pthread_main_np()) ((void (*)(id, SEL, BOOL))objc_msgSend)(layer, set, NO);
    else dispatch_async((id)&_dispatch_main_q, ^{ ((void (*)(id, SEL, BOOL))objc_msgSend)(layer, set, NO); });
}

static id app_buffer_of(Class c, MalumAppDevice *dev, size_t len, NSUInteger options) {
    size_t at = 0;
    if (!len || len > 1ul << 30) return nil;
    struct app_arena *a = app_alloc(len, &at);
    if (!a) return app_log("app: no memory for a buffer of %lu bytes", len), nil;
    MalumAppBuffer *b = [[c alloc] init];
    b->_device = dev;
    b->_arena = a;
    b->_at = at;
    b->_mem = a->p + at;
    b->_len = len;
    b->_bytes = (len + 255) & ~255ul;
    __atomic_add_fetch(&app_allocated, b->_bytes, __ATOMIC_RELAXED);
    b->_keeps = len < 16384; /* Metal shares its pages */
    b->_options = app_options(options, 2);
    b->_id = app_id();
    memset(b->_mem, 0, len);
    const uint32_t hidden = (options >> 4 & 15) == 2 && c == objc_getClass("MalumAppBuffer"); /* others are filled in from here */
    struct ma_buffer m = {{MA_BUFFER, sizeof m}, b->_id, a->id, at, len, hidden, 0};
    app_setup(&m, sizeof m);
    return b;
}
static MalumAppBuffer *app_buffer(MalumAppDevice *dev, size_t len, NSUInteger options) {
    return app_buffer_of(objc_getClass("MalumAppBuffer"), dev, len, options);
}

/* a format of two planes: luma and a pair of chroma for 2x2 (2x1, 1x1) texels, or colors and alpha */
struct app_planes {
    uint32_t bytes, bytes2; /* of a texel, and of the second plane's element */
    uint32_t xs, ys;        /* log2 of the texels to such an element */
    uint32_t matrix, full;
    size_t offset2, stride2;
};
static int app_planes(NSUInteger pf, struct app_planes *p) {
    static const uint8_t kind[8] = {1, 0, 2, 3, 0, 1, 2, 3}; /* of 500 to 507: 1 is 4:2:0, 2 is 4:2:2, 3 is 4:4:4 */
    *p = (struct app_planes){4, 1, 0, 0, 0, 0, 0, 0};
    if (pf == 550 || pf == 551) return 1;
    const int raw = pf >= 540 && pf <= 545;
    const NSUInteger n = raw ? 0 : pf >= 520 && pf <= 527 ? pf - 520 : pf - 500;
    if (!raw && (pf < 500 || n > 7 || !kind[n])) return 0;
    const uint32_t k = raw ? (uint32_t)(pf - 540) % 3 + 1 : kind[n], ten = raw ? pf >= 543 : n >= 5;
    *p = (struct app_planes){1 + ten, 2 + 2 * ten, k < 3, k < 2, 0, 0, 0, 0};
    return 1;
}
/* Metal makes no texture without a format (0, or 263: unspecialized), nor a cube of the formats that keep alpha in a second plane */
static int app_unmade(id desc) {
    const NSUInteger pf = app_u(desc, "pixelFormat", 70), type = app_u(desc, "textureType", 2);
    return !pf || pf == 263 || ((pf == 550 || pf == 551) && (type == 5 || type == 6));
}
#define APP_LARGE (64ul << 20)
static id app_texture(MalumAppDevice *dev, id desc, MalumAppBuffer *linear, size_t offset, size_t stride,
                      const struct app_planes *two) {
    MalumAppTexture *t = [[MalumAppTexture alloc] init];
    t->_device = dev;
    t->_pf = app_u(desc, "pixelFormat", 70);
    t->_type = app_u(desc, "textureType", 2);
    t->_w = app_u(desc, "width", 1);
    t->_h = app_u(desc, "height", 1);
    t->_d = app_u(desc, "depth", 1);
    t->_layers = app_u(desc, "arrayLength", 1);
    t->_levels = app_u(desc, "mipmapLevelCount", 1);
    t->_samples = app_u(desc, "sampleCount", 1);
    t->_usage = app_u(desc, "usage", 1);
    t->_options = app_options(app_u(desc, "resourceOptions", 0), 2);
    t->_only = app_b(desc, "isFramebufferOnly") || app_b(desc, "framebufferOnly");
    t->_drawable = app_b(desc, "isDrawable") != 0;
    NSUInteger cubes = t->_type == 5 || t->_type == 6 ? 6 : 1;
    t->_bytes = app_texel_bytes(t->_pf, t->_w, t->_h) * t->_d * t->_layers * t->_samples * cubes;
    if (t->_levels > 1) t->_bytes += t->_bytes / 3;
    __atomic_add_fetch(&app_allocated, t->_bytes, __ATOMIC_RELAXED);
    t->_linear = [linear retain];
    t->_offset = offset;
    t->_stride = stride;
    t->_id = app_id();
    /* MTLTextureUsageUnknown allows everything; ANGLE asks for shader writes to multisampled textures, which no shader can do */
    NSUInteger usage = (t->_usage ? t->_usage : 7) & (t->_samples > 1 ? ~2ul : ~0ul);
    struct ma_texture m = {{MA_TEXTURE, sizeof m}, t->_id, (uint32_t)t->_pf, (uint32_t)t->_type, (uint32_t)t->_w,
                           (uint32_t)t->_h, (uint32_t)t->_d, (uint32_t)t->_layers, (uint32_t)t->_levels,
                           (uint32_t)t->_samples, (uint32_t)usage, linear ? linear->_id : 0,
                           (uint32_t)stride, offset, 0, 0, 0, 0, 0};
    if (two) {
        m.matrix = two->matrix, m.full = two->full;
        m.stride2 = (uint32_t)(t->_stride2 = two->stride2);
        m.offset2 = t->_offset2 = two->offset2;
    }
    /* A large one is made now, and there is none if the card has no room, as in Metal. WebKit's ANGLE gives up all of WebGL after a
     * command buffer that failed, until Safari is restarted */
    char err[400];
    if (t->_bytes < APP_LARGE) app_setup(&m, sizeof m);
    else if (app_run((const uint8_t *)&m, sizeof m, err, sizeof err, NULL, 0) > 0)
        return app_log("app: no texture of %lu MB: %s", t->_bytes >> 20, err), [t release], nil;
    [t swizzleBy:(uint32_t)app_u(desc, "swizzle", 0)];
    return t;
}

@implementation MalumAppBuffer
- (const char *)protocols { return "MTLBuffer MTLResource MTLAllocation"; }
- (void)dealloc {
    if (_dealloc) {
        ((void (^)(void *, NSUInteger))_dealloc)(_user, _len);
        [_dealloc release];
    }
    if (_surface) CFRelease(_surface);
    struct app_arena *a = _arena;
    size_t at = _at;
    [super dealloc]; /* the renderer frees its buffer before this memory is used again */
    if (a) app_unalloc(a, at);
}
- (void *)contents {
    [self map];
    return (_options >> 4 & 15) == 2 ? NULL : _user ? _user : _mem;
}
- (MalumAppBuffer *)unmapped {
    if ((_options >> 4 & 15) == 2) return self; /* hidden already */
    const struct ma_mapped m = {{MA_MAPPED, sizeof m}, _id, 0};
    app_setup(&m, sizeof m);
    _unmapped = 1 + __atomic_load_n(&gAppCommits, __ATOMIC_ACQUIRE);
    return self;
}
- (void)map {
    if (!__atomic_load_n(&_unmapped, __ATOMIC_ACQUIRE)) return;
    static AppLock lock; /* another thread that asks too waits for the bytes */
    os_unfair_lock_lock(&lock);
    if (_unmapped) {
        const struct { struct ma_cmd begin; struct ma_mapped map; struct ma_cmd end; } m = {
            {MA_BEGIN, sizeof m.begin}, {{MA_MAPPED, sizeof m.map}, _id, 1}, {MA_END, sizeof m.end}};
        char err[400];
        if (_unmapped == 1 + __atomic_load_n(&gAppCommits, __ATOMIC_ACQUIRE)) app_setup(&m.map, sizeof m.map); /* nothing can have used it */
        else if (app_run((const uint8_t *)&m, sizeof m, err, sizeof err, NULL, 0)) app_log("app: a buffer not mapped: %s", err);
        __atomic_store_n(&_unmapped, 0, __ATOMIC_RELEASE);
    }
    os_unfair_lock_unlock(&lock);
}
- (NSUInteger)length { return _len; }
- (size_t)taking { return _len; }
- (uint64_t)gpuAddress { return (uint64_t)_id << 32; } /* and the offset below */
- (MTLResourceID)gpuResourceID { return (MTLResourceID){_id}; } /* of what is a buffer to us: tables, commands */
- (void)didModifyRange:(NSRange)r { (void)r; }
- (void)addDebugMarker:(id)m range:(NSRange)r { (void)m; (void)r; }
- (void)removeAllDebugMarkers { }
- (void *)iosurface { return _surface; }
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr {
    const uint32_t format = (uint32_t)app_u(desc, "pixelFormat", 0);
    struct ma_block block;
    const int packed = ma_compressed(format, &block);
    if (app_unmade(desc) || (packed && (_options >> 4 & 15) != 2)) return nil; /* blocks only over a private buffer */
    if (packed) { /* Metal counts a row of blocks for each row of texels (measured on an M4) */
        const size_t rows = app_u(desc, "height", 1), row = (app_u(desc, "width", 1) + block.w - 1) / block.w * block.bytes;
        if (bpr < row || off > _len || rows > (_len - off) / bpr) return nil;
    } else if (format < 500) { /* a buffer has whole pages */
        const size_t rows = app_u(desc, "height", 1), row = app_u(desc, "width", 1) * app_bpp(format);
        if (rows && off + (rows - 1) * bpr + row > ((_len + 16383) & ~(size_t)16383)) return nil;
    }
    [self map];
    MalumAppTexture *t = app_texture(_device, desc, self, off, bpr, NULL);
    if (!t) return nil;
    t->_buffer = self;
    t->_options = _options;
    return t;
}
- (id)newLinearTextureWithDescriptor:(id)desc offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    (void)bpi;
    return [self newTextureWithDescriptor:desc offset:off bytesPerRow:bpr];
}
@end

@implementation MalumAppTexture
- (const char *)protocols { return "MTLTexture MTLResource MTLAllocation"; }
- (void)dealloc {
    if (_kept) app_show(self, MA_SHOW_BACK); /* other programs may still have the surface */
    [_linear release];
    [_parent release];
    if (_surface) CFRelease(_surface);
    [super dealloc];
}
- (NSUInteger)width { return _w; }
- (NSUInteger)height { return _h; }
- (NSUInteger)depth { return _d; }
- (NSUInteger)arrayLength { return _layers; }
- (NSUInteger)mipmapLevelCount { return _levels; }
- (NSUInteger)sampleCount { return _samples; }
- (NSUInteger)numFaces { return _type == 5 || _type == 6 ? 6 : 1; }
- (NSUInteger)pixelFormat { return _pf; }
- (NSUInteger)textureType { return _type; }
- (NSUInteger)usage { return _usage ? _usage : 23; } /* unknown: all but atomics */
- (BOOL)isFramebufferOnly { return _only ? YES : NO; }
- (BOOL)isShareable { return _shared != 0; }
- (BOOL)isDrawable { return _drawable ? YES : NO; }
- (BOOL)isCompressed { return NO; }
- (BOOL)isSparse { return NO; }
- (BOOL)allowGPUOptimizedContents { return YES; }
- (NSUInteger)compressionType { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }
- (NSUInteger)firstMipmapInTail { return _levels; }
- (MalumAppTexture *)root {
    MalumAppTexture *t = self;
    while (t->_parent) t = t->_parent;
    return t;
}
- (BOOL)isComplete { return !__atomic_load_n(&[self root]->_busy, __ATOMIC_ACQUIRE); }
- (BOOL)isWriteComplete { return [self isComplete]; }
- (void)waitUntilComplete { /* the OpenGL layer waits for a texture, not for a command buffer */
    uint32_t *busy = &[self root]->_busy, n;
    while ((n = __atomic_load_n(busy, __ATOMIC_ACQUIRE))) os_sync_wait_on_address_with_timeout(busy, n, 4, 0, 32, 500000000);
}
- (uint32_t)swizzle { return _swizzle ? _swizzle & ~APP_ZEROS : MA_PLAIN; }
- (uint32_t)swizzleKey { return [self swizzle]; }
/* its memory may change, or the renderer rounds what was drawn (codes_coarse), before each use */
- (int)usedOften {
    const NSUInteger pf = _parent ? _parent->_pf : _pf;
    return _linear || _surface || (_parent && _parent->_linear) || pf == 26 || pf == 66 || pf == 116 || pf > 500;
}
/* sw: MTLTextureSwizzleChannels, red in the low byte; 0 is what a descriptor without one gives */
- (void)swizzleBy:(uint32_t)sw {
    if (!sw || sw == MA_PLAIN) return;
    _swizzle = sw;
    struct ma_swizzle m = {{MA_SWIZZLE, sizeof m}, _id, sw & ~APP_ZEROS};
    app_setup(&m, sizeof m);
}
- (MTLResourceID)gpuResourceID { return (MTLResourceID){_id}; }
- (void *)iosurface { return _surface; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (id)parentTexture { return _parent; }
- (NSUInteger)parentRelativeLevel { return _level0; }
- (NSUInteger)parentRelativeSlice { return _slice0; }
- (id)buffer { return _buffer; }
- (NSUInteger)bufferOffset { return _buffer ? _offset : 0; }
- (NSUInteger)bufferBytesPerRow { return _buffer ? _stride : 0; }
- (id)rootResource { return _parent ? (id)_parent : (id)_buffer; }
- (MalumAppResource *)owner { MalumAppTexture *t = [self root]; return t->_buffer ? (MalumAppResource *)t->_buffer : t; }
- (void)didModifyData { }
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf textureType:(NSUInteger)tt levels:(NSRange)lv slices:(NSRange)sl {
    MalumAppTexture *t = [[MalumAppTexture alloc] init];
    t->_device = _device;
    t->_parent = [self retain];
    t->_linear = [_linear retain];
    t->_buffer = _buffer;
    t->_offset = _offset;
    t->_stride = _stride;
    if (_surface) t->_surface = CFRetain(_surface);
    t->_plane = _plane;
    t->_offset2 = _offset2;
    t->_stride2 = _stride2;
    t->_pf = pf;
    t->_type = tt;
    t->_level0 = lv.location;
    t->_slice0 = sl.location;
    t->_w = _w >> lv.location ? _w >> lv.location : 1;
    t->_h = _h >> lv.location ? _h >> lv.location : 1;
    t->_d = _d;
    t->_layers = tt == 5 || tt == 6 ? sl.length / 6 : sl.length;
    t->_levels = lv.length;
    t->_samples = _samples;
    t->_usage = _usage;
    t->_options = _options;
    t->_only = _only;
    t->_drawable = _drawable;
    t->_id = app_id();
    struct ma_view m = {{MA_VIEW, sizeof m}, t->_id, _id, (uint32_t)pf, (uint32_t)lv.location, (uint32_t)lv.length,
                        (uint32_t)sl.location, (uint32_t)sl.length, (uint32_t)tt};
    app_setup(&m, sizeof m);
    t->_swizzle = _swizzle;
    return t;
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf {
    return [self newTextureViewWithPixelFormat:pf textureType:_type levels:(NSRange){0, _levels}
                                        slices:(NSRange){0, _layers * [self numFaces]}];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf textureType:(NSUInteger)tt levels:(NSRange)lv slices:(NSRange)sl
                            swizzle:(uint32_t)sw {
    MalumAppTexture *t = [self newTextureViewWithPixelFormat:pf textureType:tt levels:lv slices:sl];
    [t swizzleBy:sw ? sw : APP_ZEROS];
    return t;
}
/* the same with a place in a table of resource IDs, which our IDs don't need */
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf resourceIndex:(NSUInteger)i { (void)i; return [self newTextureViewWithPixelFormat:pf]; }
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf textureType:(NSUInteger)tt levels:(NSRange)lv slices:(NSRange)sl resourceIndex:(NSUInteger)i {
    (void)i;
    return [self newTextureViewWithPixelFormat:pf textureType:tt levels:lv slices:sl];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)pf textureType:(NSUInteger)tt levels:(NSRange)lv slices:(NSRange)sl
                            swizzle:(uint32_t)sw resourceIndex:(NSUInteger)i {
    (void)i;
    return [self newTextureViewWithPixelFormat:pf textureType:tt levels:lv slices:sl swizzle:sw];
}
/* texels between the app's memory and the texture; write: from src, else to dst */
/* between the surface and the memory that the renderer sees */
- (void)copySurface:(int)in {
    if (!in && __atomic_load_n(&gAppFramed, __ATOMIC_ACQUIRE)) IOSurfaceRemoveValue(_surface, app_frame_key());
    if (IOSurfaceLock(_surface, in ? 1 : 0, NULL)) { app_log("app: a surface that cannot be locked"); return; }
    uint8_t *p = IOSurfaceGetPlaneCount(_surface) ? IOSurfaceGetBaseAddressOfPlane(_surface, _plane)
                                                  : IOSurfaceGetBaseAddress(_surface);
    const size_t one = _stride2 ? _offset2 : _linear->_len;
    if (p && in) memcpy(_linear->_mem, p, one);
    else if (p) memcpy(p, _linear->_mem, one);
    if (_stride2 && (p = IOSurfaceGetBaseAddressOfPlane(_surface, _plane + 1))) {
        if (in) memcpy(_linear->_mem + one, p, _linear->_len - one);
        else memcpy(p, _linear->_mem + one, _linear->_len - one);
    }
    IOSurfaceUnlock(_surface, in ? 1 : 0, NULL);
}
- (void)texels:(const uint8_t *)src to:(uint8_t *)dst row:(NSUInteger)row image:(NSUInteger)image region:(MTLRegion)r
         level:(NSUInteger)level slice:(NSUInteger)slice {
    struct ma_block b;
    int known = app_block(_pf, &b);
    NSUInteger line = (r.size.width + b.w - 1) / b.w * b.bytes, depth = r.size.depth ? r.size.depth : 1;
    if (dst) line *= _samples; /* Apple gives all of a texel's samples, side by side */
    NSUInteger rows = (r.size.height + b.h - 1) / b.h; /* of blocks, as the caller's row and image are */
    if (!line || !rows || (!src && !dst)) return;
    if (!known || (rows > 1 && row < line)) { /* copying would pass the end of the caller's memory */
        static int told;
        if (!told++) app_log("app: no texel copy of %lux%lu in format %lu, %lu bytes a row (logged once)", r.size.width,
                             r.size.height, _pf, row);
        return;
    }
    if (!image) image = row * rows;
    if (_surface || _buffer) { /* the memory itself is at hand */
        if (_surface) app_canvas_back(_surface);
        if (_surface && [self root]->_kept) app_show([self root], MA_SHOW_BACK);
        uint8_t *base = _buffer ? (_buffer->_user ? _buffer->_user : _buffer->_mem) + _offset : NULL;
        if (_surface) {
            IOSurfaceLock(_surface, src ? 0 : 1, NULL);
            base = IOSurfaceGetPlaneCount(_surface) ? IOSurfaceGetBaseAddressOfPlane(_surface, _plane)
                                                    : IOSurfaceGetBaseAddress(_surface);
        }
        for (NSUInteger y = 0; base && y < rows; y++) {
            uint8_t *p = base + (r.origin.y / b.h + y) * _stride + r.origin.x / b.w * b.bytes;
            if (src) memcpy(p, src + y * row, line);
            else memcpy(dst + y * row, p, line);
        }
        if (_surface) IOSurfaceUnlock(_surface, src ? 0 : 1, NULL);
        return;
    }
    NSUInteger most = (MA_DATA_SIZE - 4096) / line;
    struct ma_tex_io *m = calloc(1, sizeof *m + (src ? line * (rows < most ? rows : most) : 0) + 7); /* app_run rounds up */
    for (NSUInteger z = 0; z < depth; z++)
        for (NSUInteger y = 0; y < rows;) {
            NSUInteger n = rows - y < most ? rows - y : most, top = y * b.h;
            *m = (struct ma_tex_io){{src ? MA_TEX_WRITE : MA_TEX_READ, (uint32_t)(sizeof *m + (src ? line * n : 0))},
                                    _id, (uint32_t)level, (uint32_t)slice, (uint32_t)line,
                                    {(uint32_t)r.origin.x, (uint32_t)(r.origin.y + top), (uint32_t)(r.origin.z + z)},
                                    {(uint32_t)r.size.width, (uint32_t)(y + n == rows ? r.size.height - top : n * b.h), 1}};
            char err[300];
            if (src) {
                for (NSUInteger i = 0; i < n; i++)
                    memcpy((uint8_t *)(m + 1) + i * line, src + z * image + (y + i) * row, line);
                app_run((const uint8_t *)m, m->h.len, err, sizeof err, NULL, 0);
            } else {
                uint8_t *tmp = row == line ? dst + z * image + y * row : malloc(line * n);
                if (app_run((const uint8_t *)m, m->h.len, err, sizeof err, tmp, line * n)) memset(tmp, 0, line * n);
                if (row != line) {
                    for (NSUInteger i = 0; i < n; i++) memcpy(dst + z * image + (y + i) * row, tmp + i * line, line);
                    free(tmp);
                }
            }
            y += n;
        }
    free(m);
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)l slice:(NSUInteger)s withBytes:(const void *)p
          bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {
    [self texels:p to:NULL row:row image:image region:r level:l slice:s];
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)l withBytes:(const void *)p bytesPerRow:(NSUInteger)row {
    [self texels:p to:NULL row:row image:0 region:r level:l slice:0];
}
- (void)getBytes:(void *)p bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image fromRegion:(MTLRegion)r
     mipmapLevel:(NSUInteger)l slice:(NSUInteger)s {
    [self texels:NULL to:p row:row image:image region:r level:l slice:s];
}
- (void)getBytes:(void *)p bytesPerRow:(NSUInteger)row fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)l {
    [self texels:NULL to:p row:row image:0 region:r level:l slice:0];
}
@end

/* malum_app_rays.h */
@class MalumAppRays;
static MalumAppRays *app_rays(MalumAppDevice *dev, NSUInteger size);
static MTLAccelerationStructureSizes app_rays_sizes(id desc);

@interface NSObject (MalumAppSizes)
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)d;
@end
@implementation MalumAppHeap
- (const char *)protocols { return "MTLHeap MTLAllocation"; }
- (void)dealloc {
    for (unsigned i = 0; i < _n; i++) objc_destroyWeak(&_all[i]);
    free(_all);
    [super dealloc];
}
- (void)list:(id)r {
    os_unfair_lock_lock(&_lock);
    unsigned i = 0;
    while (i < _n && _all[i]) i++;
    if (i == _n && _n == _room) { /* a weak reference has to be moved, not copied */
        id *more = calloc(_room * 2 + 8, sizeof *more);
        for (unsigned k = 0; k < _n; k++) objc_moveWeak(&more[k], &_all[k]);
        free(_all);
        _all = more;
        _room = _room * 2 + 8;
    }
    if (i == _n) objc_initWeak(&_all[_n++], r);
    else objc_storeWeak(&_all[i], r);
    _made++;
    os_unfair_lock_unlock(&_lock);
}
/* what is still in it, in an array */
- (id)contents {
    id all = [objc_getClass("NSMutableArray") array];
    os_unfair_lock_lock(&_lock);
    for (unsigned i = 0; i < _n; i++) {
        id r = objc_loadWeakRetained(&_all[i]);
        if (r) [all addObject:r];
        [r release];
    }
    os_unfair_lock_unlock(&_lock);
    return all;
}
- (void)took:(MalumAppResource *)r {
    if (!r) return;
    [self list:r];
    r->_heap = [self retain];
    r->_heapOffset = _top;
    _top += r->_bytes;
    r->_options = (r->_options & ~0x300ul) | (_options & 0x300);
    if (_type == 1) return; /* such a heap doesn't count */
    r->_taken = [r taking];
    _used += r->_taken;
}
- (void)took:(MalumAppResource *)r at:(NSUInteger)at { /* only its place is told: it has memory of its own */
    [self took:r];
    if (r && _type == 1) r->_heapOffset = at;
}
- (void)gave:(size_t)n { _used = _used > n ? _used - n : 0; }
- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize { return _used; }
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)allocatedSize { return _size; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)a {
    const size_t from = a ? (_used + a - 1) / a * a : _used;
    return _type == 1 || from >= _size ? 0 : _size - from;
}
- (NSUInteger)resourceOptions { return _options; }
- (NSUInteger)storageMode { return _options >> 4 & 15; }
- (NSUInteger)cpuCacheMode { return _options & 15; }
- (NSUInteger)hazardTrackingMode { return _options >> 8 & 3; }
- (NSUInteger)protectionOptions { return 0; }
- (NSUInteger)type { return _type; }
- (NSUInteger)setPurgeableState:(NSUInteger)s { return app_purge(&_purgeable, s, 0); }
- (id)newBufferWithLength:(NSUInteger)len options:(NSUInteger)o {
    if (_type != 1 && _used + len > _size) return nil;
    MalumAppBuffer *b = [app_buffer(_device, len, o) unmapped];
    [self took:b];
    return b;
}
- (id)newBufferWithLength:(NSUInteger)len options:(NSUInteger)o offset:(NSUInteger)at {
    MalumAppBuffer *b = at + len > _size ? nil : [app_buffer(_device, len, o) unmapped];
    [self took:b at:at];
    return b;
}
- (id)newTextureWithDescriptor:(id)desc {
    if (app_unmade(desc)) return nil;
    MalumAppTexture *t = app_texture(_device, desc, nil, 0, 0, NULL);
    [self took:t];
    return t;
}
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)at {
    const NSUInteger n = app_u(desc, "storageMode", 0) == 3 ? 0 : [(NSObject *)_device heapTextureSizeAndAlignWithDescriptor:desc].size;
    if (at + n > _size || app_unmade(desc)) return nil; /* a memoryless one takes no room */
    MalumAppTexture *t = app_texture(_device, desc, nil, 0, 0, NULL);
    [self took:t at:at];
    return t;
}
- (id)newAccelerationStructureWithSize:(NSUInteger)n {
    if (_used + n > _size) return nil;
    MalumAppRays *a = app_rays(_device, n);
    [self took:(MalumAppResource *)a];
    return a;
}
- (id)newAccelerationStructureWithSize:(NSUInteger)n offset:(NSUInteger)at { (void)at; return [self newAccelerationStructureWithSize:n]; }
- (id)newAccelerationStructureWithDescriptor:(id)d { return [self newAccelerationStructureWithSize:app_rays_sizes(d).accelerationStructureSize]; }
- (id)newAccelerationStructureWithDescriptor:(id)d offset:(NSUInteger)at { (void)at; return [self newAccelerationStructureWithDescriptor:d]; }
@end

@interface MalumAppPlain : MalumAppObject { @public const char *_kind; struct ma_depth _depth; } @end
@implementation MalumAppPlain
- (const char *)protocols { return _kind; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){_id}; }
/* what a depth and stencil state does; the OpenGL layer asks */
static int app_stencil_reads(const struct ma_stencil *s) { return s->compare != 7 && s->compare != 0 && s->read_mask; }
static int app_stencil_writes(const struct ma_stencil *s) { return s->write_mask && (s->fail || s->depth_fail || s->pass); }
- (BOOL)readsDepth { return _depth.compare != 7 && _depth.compare != 0; }
- (BOOL)writesDepth { return _depth.write && _depth.compare != 0; }
- (BOOL)readsStencil { return _depth.stencil && (app_stencil_reads(&_depth.front) || app_stencil_reads(&_depth.back)); }
- (BOOL)writesStencil { return _depth.stencil && (app_stencil_writes(&_depth.front) || app_stencil_writes(&_depth.back)); }
@end
static MalumAppPlain *app_plain_of(Class c, MalumAppDevice *d, const char *kind, id label) {
    MalumAppPlain *p = [[c alloc] init];
    p->_device = d;
    p->_kind = kind;
    p->_label = [label copy];
    return p;
}
static MalumAppPlain *app_plain(MalumAppDevice *d, const char *kind, id label) {
    return app_plain_of(objc_getClass("MalumAppPlain"), d, kind, label);
}

/* A sampler can be bound with other level clamps than its own: those are samplers too, the newest few of which it keeps */
@interface MalumAppSampler : MalumAppPlain { @public struct ma_sampler _is; MalumAppSampler *_with[8]; unsigned _next; AppLock _lock; } @end
static MalumAppSampler *app_sampler(MalumAppDevice *d, const struct ma_sampler *is, id label) {
    MalumAppSampler *s = (MalumAppSampler *)app_plain_of(objc_getClass("MalumAppSampler"), d, "MTLSamplerState", label);
    s->_is = *is;
    s->_is.h = (struct ma_cmd){MA_SAMPLER, sizeof s->_is};
    s->_is.id = s->_id = app_id();
    app_setup(&s->_is, sizeof s->_is);
    return s;
}
@implementation MalumAppSampler
- (void)dealloc {
    for (int i = 0; i < 8; i++) [_with[i] release];
    [super dealloc];
}
- (id)min:(float)a max:(float)b {
    MalumAppSampler *s = nil;
    struct ma_sampler is = _is;
    is.lod_min = a > 0 ? a : 0;
    is.lod_max = b < 1000 ? b : 1000;
    if (is.lod_min == _is.lod_min && is.lod_max == _is.lod_max) return self;
    os_unfair_lock_lock(&_lock);
    for (int i = 0; i < 8 && !s; i++)
        if (_with[i] && _with[i]->_is.lod_min == is.lod_min && _with[i]->_is.lod_max == is.lod_max) s = _with[i];
    if (!s) {
        s = app_sampler(_device, &is, _label);
        [_with[_next] release];
        _with[_next] = s;
        _next = (_next + 1) % 8;
    }
    [[s retain] autorelease];
    os_unfair_lock_unlock(&_lock);
    return s;
}
@end

#include "malum_app_tables.h"
#include "malum_app_ratemap.h"

@interface NSObject (MalumAppMakes)
- (id)newComputePipelineStateWithDescriptor:(id)d error:(NSError **)e;
- (id)newRenderPipelineStateWithDescriptor:(id)d error:(NSError **)e;
- (id)newRenderPipelineStateWithTileDescriptor:(id)d options:(NSUInteger)o reflection:(id *)r error:(NSError **)e;
- (id)newRenderPipelineStateWithMeshDescriptor:(id)d error:(NSError **)e;
@end
@interface MalumAppPipeline : MalumAppObject {
@public
    struct ma_pipe_info _info, _mesh; /* a mesh pipeline's: the object and the mesh function's */
    NSUInteger _mostObject, _mostMesh, _mostGroups;
    NSUInteger _most, _pixel; /* a tile pipeline's bytes of color attachments for each pixel */
    int _render, _tile, _whole; /* _whole: a tile pipeline with a thread for each pixel */
    uint32_t _step, _partition, _winding, _mostFactor, _wide; /* tessellation; _wide: control point indices of 32 bits */
    int _scaled, _commands;   /* _commands: its descriptor allowed indirect command buffers */
    MTLSize _required, _requiredObject, _requiredMesh; /* threads of a threadgroup; 0: any */
    NSUInteger _samples;
    id _linked; /* the functions linked into it, in the renderer's order */
    id _from;   /* the descriptor, of a pipeline that functions may be added to */
}
@end
@implementation MalumAppPipeline
- (void)dealloc { [_linked release]; [_from release]; [super dealloc]; }
- (const char *)protocols { return _render ? "MTLRenderPipelineState MTLAllocation" : "MTLComputePipelineState MTLAllocation"; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _render && !_tile ? 0 : _most ? _tile && _most > 64 ? _most & ~63ul : _most :
                                                            _info.stated ? _info.stated : _info.max_threads; }
- (NSUInteger)threadExecutionWidth { return _info.width; }
- (NSUInteger)staticThreadgroupMemoryLength { return (_info.tgmem + 15) & ~15u; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { return _pixel * (_samples ? _samples : 1) * d.width * d.height; }
- (NSUInteger)imageblockSampleLength { return _pixel; }
- (BOOL)threadgroupSizeMatchesTileSize { return _whole != 0; }
- (BOOL)supportIndirectCommandBuffers { return _commands != 0; }
- (MTLSize)requiredThreadsPerThreadgroup { return _required; }
- (MTLSize)requiredThreadsPerTileThreadgroup { return _required; }
- (MTLSize)requiredThreadsPerObjectThreadgroup { return _requiredObject; }
- (MTLSize)requiredThreadsPerMeshThreadgroup { return _requiredMesh; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return _mostObject ? _mostObject : _info.max_threads; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return _mostMesh ? _mostMesh : _mesh.max_threads; }
- (NSUInteger)objectThreadExecutionWidth { return _info.width; }
- (NSUInteger)meshThreadExecutionWidth { return _mesh.width; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return _mostGroups; }
- (NSUInteger)allocatedSize { return 16384; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){_id}; }
- (id)handleAt:(NSUInteger)i {
    if (i >= [_linked count]) return nil;
    MalumAppHandle *h = [[MalumAppHandle alloc] init];
    h->_device = _device;
    h->_place = i + 1;
    h->_type = [[_linked objectAtIndex:i] functionType];
    h->_name = [[[_linked objectAtIndex:i] name] copy];
    return [h autorelease];
}
- (id)functionHandleWithName:(NSString *)name {
    for (NSUInteger i = 0; name && i < [_linked count]; i++)
        if (!strcmp([[[_linked objectAtIndex:i] name] UTF8String], [name UTF8String])) return [self handleAt:i];
    return nil;
}
- (id)functionHandleWithFunction:(id)f {
    for (NSUInteger i = 0; f && i < [_linked count]; i++)
        if ([_linked objectAtIndex:i] == f) return [self handleAt:i];
    return f ? [self functionHandleWithName:[f name]] : nil;
}
- (id)table:(const char *)kind of:(id)d {
    const NSUInteger n = app_u(d, "functionCount", 0);
    return app_buffer_of(objc_getClass(kind), _device, 8 * (n ? n : 1), 0);
}
- (id)newVisibleFunctionTableWithDescriptor:(id)d { return [self table:"MalumAppTable" of:d]; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d { return [self table:"MalumAppIntersections" of:d]; }
/* a copy of a pipeline's descriptor with more binary functions linked to one of its stages */
static void app_link_more(id d, const char *get, const char *set, id more) {
    if (![more count]) return;
    id old = app_o(d, get), l = old ? [old copy] : [[objc_getClass("MTLLinkedFunctions") alloc] init], had = app_o(l, "binaryFunctions");
    [l setBinaryFunctions:had ? [had arrayByAddingObjectsFromArray:more] : more];
    ((void (*)(id, SEL, id))objc_msgSend)(d, sel_registerName(set), l);
    [l release];
}
static id app_no_more(NSError **e) {
    if (e) *e = app_error("MTLLibraryErrorDomain", 3, "the pipeline's descriptor did not allow adding functions");
    return nil;
}
- (id)newComputePipelineStateWithAdditionalBinaryFunctions:(id)f error:(NSError **)e {
    if (!_from) return app_no_more(e);
    id d = [[_from copy] autorelease];
    app_link_more(d, "linkedFunctions", "setLinkedFunctions:", f);
    return [(id)_device newComputePipelineStateWithDescriptor:d error:e];
}
- (id)newRenderPipelineStateWithAdditionalBinaryFunctions:(id)f error:(NSError **)e {
    if (!_from) return app_no_more(e);
    id d = [[_from copy] autorelease];
    app_link_more(d, "vertexLinkedFunctions", "setVertexLinkedFunctions:", app_o(f, "vertexAdditionalBinaryFunctions"));
    app_link_more(d, "fragmentLinkedFunctions", "setFragmentLinkedFunctions:", app_o(f, "fragmentAdditionalBinaryFunctions"));
    return [(id)_device newRenderPipelineStateWithDescriptor:d error:e];
}
/* a render pipeline's stages share one list */
- (id)functionHandleWithName:(NSString *)name stage:(NSUInteger)s { (void)s; return [self functionHandleWithName:name]; }
- (id)functionHandleWithFunction:(id)f stage:(NSUInteger)s { (void)s; return [self functionHandleWithFunction:f]; }
- (id)newVisibleFunctionTableWithDescriptor:(id)d stage:(NSUInteger)s { (void)s; return [self newVisibleFunctionTableWithDescriptor:d]; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d stage:(NSUInteger)s { (void)s; return [self newIntersectionFunctionTableWithDescriptor:d]; }
@end

#define APP_PLAIN (~0ul - 1) /* bound without an attribute stride */
/* an attribute stride as the renderer takes it: 0 is none */
static uint32_t app_stride(NSUInteger t) { return t == APP_PLAIN ? 0 : (uint32_t)(t < 0x7fffffff ? t : 0x7fffffff) + 1; }
static void app_region(uint32_t *to, MTLRegion r) {
    const NSUInteger v[6] = {r.origin.x, r.origin.y, r.size.width, r.size.height, r.origin.z, r.size.depth};
    for (int i = 0; i < 6; i++) to[i] = (uint32_t)v[i];
}
#include "malum_app_indirect.h"

@interface MalumAppEvent : MalumAppObject {
@public
    uint64_t _value;
    uint64_t _sent; /* never less: what it will be once work that the renderer already has is done */
    AppLock _lock;
    struct { uint64_t at; id queue, block; } _wait[32];
    int _shared, _free, _heard; /* _heard: has had a listener */
    uint32_t _until; /* command buffers committed before this number may find memory that the app wrote after their commit */
}
- (void)setSignaledValue:(uint64_t)v;
- (void)raise:(uint64_t)v until:(uint32_t)n;
- (void)send:(uint64_t)v until:(uint32_t)n;
@end
static void app_until(uint32_t *at, uint32_t n) {
    uint32_t was = __atomic_load_n(at, __ATOMIC_ACQUIRE);
    while ((int32_t)(n - was) > 0 && !__atomic_compare_exchange_n(at, &was, n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { }
}
/* a shared event listener's block (id event, uint64_t value), through its arm64e invoke pointer */
static void app_invoke_listener(id blk, id ev, uint64_t v) {
    if (blk) RAVYN_CALL_BLOCK(blk, (ev, v), id, uint64_t);
}
@implementation MalumAppEvent
- (const char *)protocols { return _shared ? "MTLSharedEvent MTLEvent" : "MTLEvent"; }
- (BOOL)enableBarrier { return !_free; }
- (void)setEnableBarrier:(BOOL)on { _free = !on; }
- (uint64_t)signaledValue { return __atomic_load_n(&_value, __ATOMIC_ACQUIRE); }
- (void)tell {
    for (;;) {
        id q = nil, b = nil;
        uint64_t v = 0; /* the value it asked for, not the event's */
        os_unfair_lock_lock(&_lock);
        for (int i = 0; i < 32 && !b; i++)
            if (_wait[i].block && _wait[i].at <= _value) {
                v = _wait[i].at;
                q = _wait[i].queue;
                b = _wait[i].block;
                _wait[i].block = nil;
            }
        os_unfair_lock_unlock(&_lock);
        if (!b) return;
        if (q) dispatch_async(q, ^{ app_invoke_listener(b, self, v); });
        else app_invoke_listener(b, self, v);
        [b release];
        [q release];
    }
}
- (void)setSignaledValue:(uint64_t)v {
    if (gApp.ctl) app_until(&_until, __atomic_load_n(&gApp.ctl->commits, __ATOMIC_ACQUIRE) + 1);
    __atomic_store_n(&_sent, v, __ATOMIC_RELEASE);
    os_sync_wake_by_address_all(&_sent, 8, 0);
    __atomic_store_n(&_value, v, __ATOMIC_RELEASE);
    os_sync_wake_by_address_all(&_value, 8, 0);
    [self tell];
}
/* the renderer has all that comes before the signal, and runs what it gets after that later: enough for another command buffer */
- (void)send:(uint64_t)v until:(uint32_t)n {
    app_until(&_until, n);
    uint64_t was = __atomic_load_n(&_sent, __ATOMIC_ACQUIRE);
    while (was < v && !__atomic_compare_exchange_n(&_sent, &was, v, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { }
    os_sync_wake_by_address_all(&_sent, 8, 0);
}
/* by a command buffer: never back */
- (void)raise:(uint64_t)v until:(uint32_t)n {
    [self send:v until:n];
    uint64_t was = [self signaledValue];
    while (was < v && !__atomic_compare_exchange_n(&_value, &was, v, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { }
    os_sync_wake_by_address_all(&_value, 8, 0);
    [self tell];
}
- (void)notifyListener:(id)l atValue:(uint64_t)v block:(id)b {
    id q = app_o(l, "dispatchQueue"), c = [b copy];
    __atomic_store_n(&_heard, 1, __ATOMIC_RELAXED);
    int i;
    os_unfair_lock_lock(&_lock);
    for (i = 0; i < 32; i++)
        if (!_wait[i].block) {
            _wait[i].at = v;
            _wait[i].queue = [q retain];
            _wait[i].block = c;
            break;
        }
    os_unfair_lock_unlock(&_lock);
    if (i == 32) app_log("app: too many listeners on an event"), [c release];
    [self tell];
}
static BOOL app_reach(uint64_t *at, uint64_t v, uint64_t ms) {
    uint64_t end = clock_gettime_nsec_np(8) + ms * 1000000, now, have;
    while ((have = __atomic_load_n(at, __ATOMIC_ACQUIRE)) < v) {
        if ((now = clock_gettime_nsec_np(8)) >= end) return NO;
        os_sync_wait_on_address_with_timeout(at, have, 8, 0, 32, end - now < 100000000 ? end - now : 100000000);
    }
    return YES;
}
- (BOOL)wait:(uint64_t)v ms:(uint64_t)ms { return app_reach(&_value, v, ms); }
- (BOOL)waitSent:(uint64_t)v ms:(uint64_t)ms { return app_reach(&_sent, v, ms); }
- (BOOL)waitUntilSignaledValue:(uint64_t)v timeoutMS:(uint64_t)ms { return [self wait:v ms:ms]; }
- (id)newSharedEventHandle { app_log("app: shared event handles are not supported"); return nil; }
@end

/* ---- command buffers ---- */
static AppLock gOrderLock;
#define MA_ORDER_LOCK() os_unfair_lock_lock(&gOrderLock)
#define MA_ORDER_UNLOCK() os_unfair_lock_unlock(&gOrderLock)
#define MA_ORDER_SLEEP(at, seen, ns) os_sync_wait_on_address_with_timeout(at, seen, 4, 0, 32, ns)
#define MA_ORDER_WAKE(at) os_sync_wake_by_address_all(at, 4, 0)
#define MA_ORDER_NOW() clock_gettime_nsec_np(8)
#include "malum_app_order.h"

@interface MalumAppQueue : MalumAppObject {
@public
    id _work, _tell; /* _tell: completed handlers */
    id _hear;        /* scheduled handlers, and presents behind them. A completed handler may wait for one of a later command buffer */
    NSUInteger _max, _priority, _behind; /* _behind: its priority in the background */
    uint32_t _stalled;
    uint32_t _shows; /* committed and not scheduled yet: writes a surface whose readers don't wait for it */
    AppLock _commit;
    MalumAppTexture *_canvas; /* the last canvas of a committed command buffer, until WebKit asks whether all is scheduled */
    int _told, _asked; /* a listener will hear of it, so it is for the page; WebKit has asked since, once for each of ANGLE's contexts */
    uint32_t _tells;   /* how often a listener would */
    int _off, _skip; /* !executionEnabled, skipRender */
    uint32_t _until, _waited; /* of the last command buffer that ran */
    id _back;        /* finishes, in order, command buffers whose results are still on their way (ma_ctl.later) */
    id _out;         /* ... and then the frames that the app has heard of, whose pictures are still to come back */
    uint32_t _outs;  /* how many are in it */
    uint32_t _coming; /* ... and in both */
    uint32_t _ahead; /* ... of them, how many went on before the results behind an event they wait for were back */
    uint32_t _telling; /* rounds of scheduled handlers, and presents behind them, that are in _hear */
    void *_on[4];    /* the threads that _work, _tell, _back and _hear run on */
    uint32_t _open;  /* command buffers that have not completed */
    MalumAppCommands **_line; /* enqueued and not started: they run in this order. One not committed yet is not kept */
    unsigned _lined, _lineRoom;
}
- (void)open;
- (void)close;
@end
static int app_opengl(void); /* malum_app_gl.h */
static int gOpenGL; /* its last answer, without asking dyld: that layer has asked for the vendor before it commits */
struct app_act { size_t at; int kind; MalumAppEvent *event; uint64_t value; }; /* kind: 0 wait, 1 signal, 2 signal when scheduled */
struct app_handlers { id *b; int n, ran; }; /* the OpenGL layer adds more than 16 */
@interface MalumAppCommands : MalumAppObject {
@public
    MalumAppQueue *_queue;
    uint8_t *_b;
    size_t _n, _room;
    MalumAppObject **_refs;
    uint8_t *_wrote; /* for each of _refs: 1, and 2 if its old contents don't matter */
    int _whole;      /* what runs now is all of it */
    int _undrawn;    /* and it failed: 1, a pass was refused; 2, no texels came back: a surface that it replaces has no new ones in our copy */
    int _early;      /* it went on before the results behind an event it waits for were back */
    unsigned _nrefs, _refroom;
    uint64_t _serial; /* for _usedBy */
    struct app_act *_acts;
    unsigned _nacts;
    uint32_t _fars; /* sets of textures past the first MA_TEXS */
    MalumAppBuffer *_small; /* setBytes: */
    size_t _smallUsed;
    struct app_handlers _scheduled, _completed, _syncs;
    AppLock _handlers;
    id _present[4];
    int _npresent;
    MalumAppTexture *_held;  /* a large frame: the app hears of it before its texels come back (-toHold) */
    MalumAppTexture *_shown; /* on the card's monitor from VRAM: its memory keeps an older picture */
    uint32_t _status, _done;
    uint32_t _commitNo, _waited; /* struct ma_begin */
    uint32_t _until;             /* as an event's: its own commit, or later with what it waited for */
    uint32_t _copied;            /* memory of the app's own into a buffer, only now that it runs */
    struct ma_order _order;
    struct ma_order_use *_uses;
    id _error, _dict;
    void *_thread;
    int _idle; /* its queue runs nothing */
    double _start, _end, _ran;
    NSUInteger _errorOptions;
    unsigned _listed;    /* of _uses */
    int _lines, _ready;  /* in its queue's _line; and committed */
    uint32_t _excused; /* the queue's _tells when WebKit asked about it */
    int _ofCanvas; /* the surfaces that it writes are canvases that the desktop takes from VRAM */
    int _shows; /* counted in its queue's */
    int _pends; /* its surfaces say that their pictures are on their way */
    int _slot, _loose; /* counted in its queue's _open; made with unretained references, which it retains all the same */
}
- (void)number;
- (void)keep:(MalumAppObject *)o wrote:(int)w;
- (void)put:(const void *)p size:(size_t)n;
- (uint32_t)bytes:(const void *)p length:(size_t)n at:(uint64_t *)at;
- (void)pending:(int)by;
- (void)commit;
- (id)renderCommandEncoderWithDescriptor:(id)desc;
- (unsigned)surfaces;
@end

@interface MalumAppEncoder : MalumAppObject { @public MalumAppCommands *_cb; } @end
@implementation MalumAppEncoder
- (void)dealloc { [_cb release]; [super dealloc]; }
- (id)commandBuffer { return _cb; }
- (void)endEncoding { }
- (void)pushDebugGroup:(id)s { (void)s; }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(id)s { (void)s; }
- (void)updateFence:(id)f { (void)f; }
- (void)waitForFence:(id)f { (void)f; }
- (void)updateFence:(id)f afterStages:(NSUInteger)s { (void)f; (void)s; }
- (void)waitForFence:(id)f beforeStages:(NSUInteger)s { (void)f; (void)s; }
- (void)barrierAfterQueueStages:(NSUInteger)a beforeStages:(NSUInteger)b { (void)a; (void)b; }
- (void)useResource:(id)r usage:(NSUInteger)u {
    if (!r) return;
    MalumAppObject *o = r;
    [_cb number];
    /* for what is only read, once does */
    if (__atomic_exchange_n(&o->_usedBy, _cb->_serial, __ATOMIC_RELAXED) == _cb->_serial && !(u & 2) && ![o usedOften]) return;
    struct ma_use m = {{MA_USE, sizeof m}, o->_id, u & 2 ? 1 : 0};
    [_cb keep:r wrote:(int)m.write];
    [_cb put:&m size:sizeof m];
}
- (void)useResource:(id)r usage:(NSUInteger)u stages:(NSUInteger)s { (void)s; [self useResource:r usage:u]; }
- (void)useResources:(const id *)r count:(NSUInteger)c usage:(NSUInteger)u {
    for (NSUInteger i = 0; i < c; i++) [self useResource:r[i] usage:u];
}
- (void)useResources:(const id *)r count:(NSUInteger)c usage:(NSUInteger)u stages:(NSUInteger)s { (void)s; [self useResources:r count:c usage:u]; }
- (void)useHeap:(id)h {
    MalumAppHeap *heap = h;
    if (!heap) return;
    [_cb number];
    /* Godot uses heaps of 7000 resources in each of 40 encoders: the walk through them once does too */
    os_unfair_lock_lock(&heap->_lock);
    const uint32_t made = heap->_made;
    const int told = heap->_usedBy == _cb->_serial && heap->_told == made && !heap->_often;
    os_unfair_lock_unlock(&heap->_lock);
    if (told) return;
    id all = [heap contents];
    [_cb keep:h wrote:0];
    int often = 0;
    for (NSUInteger i = 0, n = [all count]; i < n; i++) {
        MalumAppObject *o = [all objectAtIndex:i];
        [self useResource:o usage:1];
        often |= [o usedOften];
    }
    os_unfair_lock_lock(&heap->_lock);
    heap->_usedBy = _cb->_serial, heap->_told = made, heap->_often = often;
    os_unfair_lock_unlock(&heap->_lock);
}
- (void)useHeap:(id)h stages:(NSUInteger)s { (void)s; [self useHeap:h]; }
- (void)useHeaps:(const id *)h count:(NSUInteger)c { for (NSUInteger i = 0; i < c; i++) [self useHeap:h[i]]; }
- (void)useHeaps:(const id *)h count:(NSUInteger)c stages:(NSUInteger)s { (void)s; [self useHeaps:h count:c]; }
- (void)memoryBarrierWithScope:(NSUInteger)s { (void)s; }
- (void)memoryBarrierWithResources:(const id *)r count:(NSUInteger)c { (void)r; (void)c; }
- (void)memoryBarrierWithScope:(NSUInteger)s afterStages:(NSUInteger)a beforeStages:(NSUInteger)b { (void)s; (void)a; (void)b; }
- (void)memoryBarrierWithResources:(const id *)r count:(NSUInteger)c afterStages:(NSUInteger)a beforeStages:(NSUInteger)b { (void)r; (void)c; (void)a; (void)b; }
- (void)textureBarrier { }
@end

static void app_bind_buffer(MalumAppCommands *cb, struct ma_stage *s, MalumAppBuffer *b, NSUInteger off, NSUInteger t, NSUInteger i, int w) {
    if (i >= MA_BUFS) return;
    s->buf[i] = (struct ma_bind){b ? b->_id : 0, app_stride(t), off};
    [cb keep:b wrote:w];
}
/* a table of intersection functions, whose buffers count as used with it */
static void app_bind_table(MalumAppEncoder *e, MalumAppCommands *cb, struct ma_stage *s, MalumAppIntersections *t, NSUInteger i) {
    app_bind_buffer(cb, s, t, 0, APP_PLAIN, i, 0);
    for (int k = 0; t && k < APP_TABLE_BUFFERS; k++) [e useResource:t->_bound[k] usage:3];
}
static void app_bind_offset(struct ma_stage *s, NSUInteger off, NSUInteger t, NSUInteger i) {
    if (i >= MA_BUFS) return;
    s->buf[i].offset = off;
    s->buf[i].stride = app_stride(t);
}
static void app_bind_bytes(MalumAppCommands *cb, struct ma_stage *s, const void *p, NSUInteger n, NSUInteger t, NSUInteger i) {
    if (i >= MA_BUFS) return;
    s->buf[i].stride = app_stride(t);
    s->buf[i].id = [cb bytes:p length:n at:&s->buf[i].offset];
}
static void app_bind_texture(MalumAppCommands *cb, struct ma_stage *s, MalumAppTexture *t, NSUInteger i) {
    if (i >= MA_ALL_TEXS) { if (t) app_log("app: texture index %lu is not supported", i); return; }
    if (i < MA_TEXS) s->tex[i] = t ? t->_id : 0;
    else if (t || s->far) {
        struct ma_far_texture m = {{MA_FAR_TEXTURE, sizeof m}, s->far, !s->far, (uint32_t)i, t ? t->_id : 0};
        if (!s->far) m.set = s->far = cb->_fars++ % MA_FARS + 1;
        [cb put:&m size:sizeof m];
    }
    [cb keep:t wrote:t && (t->_usage & 2)];
}
static void app_bind_sampler(MalumAppCommands *cb, struct ma_stage *s, MalumAppObject *o, NSUInteger i) {
    if (i >= MA_SMPS) return;
    s->smp[i] = o ? o->_id : 0;
    [cb keep:o wrote:0];
}

static void app_execute(MalumAppCommands *cb, struct ma_execute *m, MalumAppIndirect *c, NSRange r, MalumAppBuffer *b, NSUInteger o) {
    if (!c) return;
    m->h = (struct ma_cmd){MA_EXECUTE, sizeof *m};
    m->commands = c->_id;
    m->start = (uint32_t)r.location;
    m->count = (uint32_t)r.length;
    m->range = b ? b->_id : 0;
    m->range_offset = o;
    [cb keep:c wrote:0];
    [cb keep:b wrote:0];
    [cb put:m size:sizeof *m];
}
#define APP_EXECUTE \
- (void)executeCommandsInBuffer:(id)c withRange:(NSRange)r { [self run:c range:r from:nil at:0]; } \
- (void)executeCommandsInBuffer:(id)c indirectBuffer:(id)b indirectBufferOffset:(NSUInteger)o { \
    if (b) [self run:c range:(NSRange){0, 0} from:b at:o]; }

@interface MalumAppCompute : MalumAppEncoder { @public struct ma_dispatch _m; NSUInteger _concurrent; } @end
@implementation MalumAppCompute
- (const char *)protocols { return "MTLComputeCommandEncoder MTLCommandEncoder"; }
- (NSUInteger)dispatchType { return _concurrent; }
- (void)setComputePipelineState:(MalumAppPipeline *)p { _m.pipe = p ? p->_id : 0; [_cb keep:p wrote:0]; }
- (void)setBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { app_bind_buffer(_cb, &_m.s, b, o, APP_PLAIN, i, 1); }
- (void)setBuffer:(id)b offset:(NSUInteger)o attributeStride:(NSUInteger)t atIndex:(NSUInteger)i { app_bind_buffer(_cb, &_m.s, b, o, t, i, 1); }
- (void)setBufferOffset:(NSUInteger)o attributeStride:(NSUInteger)t atIndex:(NSUInteger)i { app_bind_offset(&_m.s, o, t, i); }
- (void)setBuffers:(const id *)b offsets:(const NSUInteger *)o attributeStrides:(const NSUInteger *)t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) app_bind_buffer(_cb, &_m.s, b[i], o[i], t[i], r.location + i, 1);
}
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (i < MA_BUFS) _m.s.buf[i].offset = o; }
- (void)setBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setBuffer:b[i] offset:o[i] atIndex:r.location + i];
}
- (void)setBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i { app_bind_bytes(_cb, &_m.s, p, n, APP_PLAIN, i); }
- (void)setBytes:(const void *)p length:(NSUInteger)n attributeStride:(NSUInteger)t atIndex:(NSUInteger)i { app_bind_bytes(_cb, &_m.s, p, n, t, i); }
- (void)setTexture:(id)t atIndex:(NSUInteger)i { app_bind_texture(_cb, &_m.s, t, i); }
- (void)setTextures:(const id *)t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) app_bind_texture(_cb, &_m.s, t[i], r.location + i);
}
- (void)setSamplerState:(id)s atIndex:(NSUInteger)i { app_bind_sampler(_cb, &_m.s, s, i); }
- (void)setSamplerState:(id)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {
    app_bind_sampler(_cb, &_m.s, [(MalumAppSampler *)s min:a max:b], i);
}
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) app_bind_sampler(_cb, &_m.s, s[i], r.location + i);
}
- (void)setSamplerStates:(const id *)s lodMinClamps:(const float *)a lodMaxClamps:(const float *)b withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setSamplerState:s[i] lodMinClamp:a[i] lodMaxClamp:b[i] atIndex:r.location + i];
}
- (void)setAccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { app_bind_buffer(_cb, &_m.s, a, 0, APP_PLAIN, i, 0); }
- (void)setVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { app_bind_buffer(_cb, &_m.s, t, 0, APP_PLAIN, i, 0); }
- (void)setVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setVisibleFunctionTable:t[i] atBufferIndex:r.location + i];
}
- (void)setIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { app_bind_table(self, _cb, &_m.s, t, i); }
- (void)setIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) app_bind_table(self, _cb, &_m.s, t[i], r.location + i);
}
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { if (i < 8) _m.tgmem[i] = (uint32_t)n; }
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h { _m.imageblock = (uint32_t)(w | h << 16); }
- (void)setStageInRegion:(MTLRegion)r {
    app_region(_m.region, r);
    _m.region_buffer = 0;
}
- (void)setStageInRegionWithIndirectBuffer:(MalumAppBuffer *)b indirectBufferOffset:(NSUInteger)o {
    if (!b) return;
    [_cb keep:b wrote:0];
    _m.region_buffer = b->_id;
    _m.region_offset = o;
}
- (void)send:(const NSUInteger *)groups size:(MTLSize)s {
    _m.h = (struct ma_cmd){MA_DISPATCH, sizeof _m};
    for (int i = 0; i < 3; i++) _m.groups[i] = groups ? (uint32_t)groups[i] : 0;
    _m.size[0] = (uint32_t)s.width;
    _m.size[1] = (uint32_t)s.height;
    _m.size[2] = (uint32_t)s.depth;
    [_cb put:&_m size:sizeof _m];
    _m.indirect = 0;
    _m.threads[0] = _m.threads[1] = _m.threads[2] = 0;
}
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)s {
    NSUInteger n[3] = {g.width, g.height, g.depth};
    [self send:n size:s];
}
- (void)dispatchThreads:(MTLSize)t threadsPerThreadgroup:(MTLSize)s {
    if (!s.width || !s.height || !s.depth) return;
    NSUInteger n[3] = {(t.width + s.width - 1) / s.width, (t.height + s.height - 1) / s.height, (t.depth + s.depth - 1) / s.depth};
    _m.threads[0] = (uint32_t)t.width;
    _m.threads[1] = (uint32_t)t.height;
    _m.threads[2] = (uint32_t)t.depth;
    [self send:n size:s];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(MalumAppBuffer *)b indirectBufferOffset:(NSUInteger)o threadsPerThreadgroup:(MTLSize)s {
    if (!b) return;
    [_cb keep:b wrote:0];
    _m.indirect = b->_id;
    _m.indirect_offset = o;
    [self send:NULL size:s];
}
- (void)run:(MalumAppIndirect *)c range:(NSRange)r from:(MalumAppBuffer *)b at:(NSUInteger)o {
    struct ma_execute m = {.compute = 1, .dispatch = _m};
    app_execute(_cb, &m, c, r, b, o);
}
APP_EXECUTE
@end

@interface MalumAppBlit : MalumAppEncoder @end
@implementation MalumAppBlit
- (const char *)protocols { return "MTLBlitCommandEncoder MTLCommandEncoder"; }
- (void)send:(struct ma_copy *)m kind:(uint32_t)k from:(MalumAppObject *)s to:(MalumAppObject *)d {
    m->h = (struct ma_cmd){k, sizeof *m};
    m->src = s ? s->_id : 0;
    m->dst = d ? d->_id : 0;
    [_cb keep:s wrote:0];
    [_cb keep:d wrote:1];
    [_cb put:m size:sizeof *m];
}
#define APP_O(o) {(uint32_t)(o).x, (uint32_t)(o).y, (uint32_t)(o).z}
#define APP_S(s) {(uint32_t)(s).width, (uint32_t)(s).height, (uint32_t)(s).depth}
- (void)copyFromBuffer:(id)s sourceOffset:(NSUInteger)so toBuffer:(id)d destinationOffset:(NSUInteger)dof size:(NSUInteger)n {
    struct ma_copy m = {.src_offset = so, .dst_offset = dof, .bytes = n};
    [self send:&m kind:MA_COPY_BB from:s to:d];
}
- (void)fillBuffer:(id)d range:(NSRange)r value:(uint8_t)v {
    struct ma_copy m = {.dst_offset = r.location, .bytes = r.length, .value = v};
    [self send:&m kind:MA_FILL from:nil to:d];
}
- (void)copyFromBuffer:(id)s sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)row sourceBytesPerImage:(NSUInteger)img
            sourceSize:(MTLSize)sz toTexture:(id)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
     destinationOrigin:(MTLOrigin)o options:(NSUInteger)opt {
    struct ma_copy m = {.src_offset = so, .row = row, .image = img, .size = APP_S(sz), .dst_slice = (uint32_t)ds,
                        .dst_level = (uint32_t)dl, .dst_origin = APP_O(o), .value = opt & 3};
    [self send:&m kind:MA_COPY_BT from:s to:d];
}
- (void)copyFromBuffer:(id)s sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)row sourceBytesPerImage:(NSUInteger)img
            sourceSize:(MTLSize)sz toTexture:(id)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
     destinationOrigin:(MTLOrigin)o {
    [self copyFromBuffer:s sourceOffset:so sourceBytesPerRow:row sourceBytesPerImage:img sourceSize:sz toTexture:d
        destinationSlice:ds destinationLevel:dl destinationOrigin:o options:0];
}
- (void)copyFromTexture:(id)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)o sourceSize:(MTLSize)sz
               toBuffer:(id)d destinationOffset:(NSUInteger)dof destinationBytesPerRow:(NSUInteger)row
    destinationBytesPerImage:(NSUInteger)img options:(NSUInteger)opt {
    struct ma_copy m = {.src_slice = (uint32_t)ss, .src_level = (uint32_t)sl, .src_origin = APP_O(o), .size = APP_S(sz),
                        .dst_offset = dof, .row = row, .image = img, .value = opt & 3};
    [self send:&m kind:MA_COPY_TB from:s to:d];
}
- (void)copyFromTexture:(id)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)o sourceSize:(MTLSize)sz
               toBuffer:(id)d destinationOffset:(NSUInteger)dof destinationBytesPerRow:(NSUInteger)row
    destinationBytesPerImage:(NSUInteger)img {
    [self copyFromTexture:s sourceSlice:ss sourceLevel:sl sourceOrigin:o sourceSize:sz toBuffer:d destinationOffset:dof
        destinationBytesPerRow:row destinationBytesPerImage:img options:0];
}
- (void)copyFromTexture:(id)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
              toTexture:(id)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)o {
    struct ma_copy m = {.src_slice = (uint32_t)ss, .src_level = (uint32_t)sl, .src_origin = APP_O(so), .size = APP_S(sz),
                        .dst_slice = (uint32_t)ds, .dst_level = (uint32_t)dl, .dst_origin = APP_O(o)};
    [self send:&m kind:MA_COPY_TT from:s to:d];
}
- (void)copyFromTexture:(id)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id)d destinationSlice:(NSUInteger)ds
       destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)sc levelCount:(NSUInteger)lc {
    MalumAppTexture *t = s;
    if (!t) return;
    for (NSUInteger l = 0; l < lc; l++)
        for (NSUInteger i = 0; i < sc; i++) {
            NSUInteger k = sl + l, w = t->_w >> k, h = t->_h >> k, z = t->_d >> k;
            [self copyFromTexture:s sourceSlice:ss + i sourceLevel:k sourceOrigin:(MTLOrigin){0, 0, 0}
                       sourceSize:(MTLSize){w ? w : 1, h ? h : 1, z ? z : 1} toTexture:d destinationSlice:ds + i
                 destinationLevel:dl + l destinationOrigin:(MTLOrigin){0, 0, 0}];
        }
}
- (void)copyFromTexture:(id)s toTexture:(id)d {
    MalumAppTexture *t = s;
    if (t) [self copyFromTexture:s sourceSlice:0 sourceLevel:0 toTexture:d destinationSlice:0 destinationLevel:0
                      sliceCount:t->_layers * [t numFaces] levelCount:t->_levels];
}
/* every texel of the region, or block of a compressed format, from the same n bytes */
- (void)fillTexture:(MalumAppTexture *)t level:(NSUInteger)l slice:(NSUInteger)s region:(MTLRegion)r bytes:(const void *)p length:(NSUInteger)n {
    struct ma_block b;
    if (!t || !p || !app_block(t->_pf, &b) || n != b.bytes || !r.size.width || !r.size.height || !r.size.depth) return;
    const NSUInteger row = (r.size.width + b.w - 1) / b.w * n * [t sampleCount], all = row * ((r.size.height + b.h - 1) / b.h);
    uint8_t *texels = malloc(all);
    uint64_t at = 0;
    if (!texels) return;
    for (NSUInteger i = 0; i < all; i += n) memcpy(texels + i, p, n);
    const uint32_t from = [_cb bytes:texels length:all at:&at];
    free(texels);
    if (!from) return;
    for (uint32_t z = 0; z < r.size.depth; z++) {
        struct ma_copy m = {{MA_COPY_BT, sizeof m}, .src = from, .dst = t->_id, .src_offset = at, .row = row, .image = all, .dst_slice = (uint32_t)s,
                            .dst_level = (uint32_t)l, .dst_origin = {(uint32_t)r.origin.x, (uint32_t)r.origin.y, (uint32_t)r.origin.z + z},
                            .size = {(uint32_t)r.size.width, (uint32_t)r.size.height, 1}};
        [_cb put:&m size:sizeof m];
    }
    [_cb keep:t wrote:1];
}
- (void)generateMipmapsForTexture:(id)t {
    struct ma_copy m = {{0}};
    [self send:&m kind:MA_MIPS from:nil to:t];
}
- (void)resetCommandsInBuffer:(MalumAppIndirect *)c withRange:(NSRange)r {
    if (c) [self fillBuffer:c range:[c bytesOf:r] value:0];
}
- (void)copyIndirectCommandBuffer:(MalumAppIndirect *)s sourceRange:(NSRange)r destination:(MalumAppIndirect *)d destinationIndex:(NSUInteger)i {
    if (!s || !d) return;
    NSRange from = [s bytesOf:r], to = [d bytesOf:(NSRange){i, r.length}];
    if (![s sameAs:d]) return app_log("app: no copy between indirect command buffers of different descriptors");
    [self copyFromBuffer:s sourceOffset:from.location toBuffer:d destinationOffset:to.location size:from.length < to.length ? from.length : to.length];
}
- (void)optimizeIndirectCommandBuffer:(id)c withRange:(NSRange)r { (void)c; (void)r; }
- (void)synchronizeResource:(id)r { (void)r; }
- (void)synchronizeTexture:(id)t slice:(NSUInteger)s level:(NSUInteger)l { (void)t; (void)s; (void)l; }
- (void)optimizeContentsForGPUAccess:(id)t { (void)t; }
- (void)optimizeContentsForGPUAccess:(id)t slice:(NSUInteger)s level:(NSUInteger)l { (void)t; (void)s; (void)l; }
- (void)optimizeContentsForCPUAccess:(id)t { (void)t; }
- (void)optimizeContentsForCPUAccess:(id)t slice:(NSUInteger)s level:(NSUInteger)l { (void)t; (void)s; (void)l; }
@end

#include "malum_app_rays.h"

@interface MalumAppRender : MalumAppEncoder {
@public
    struct ma_draw _d, _before; /* _before: the draw that went out last, if _befores */
    int _befores;
    struct ma_viewports _more;
    struct { MalumAppTexture *from, *to; uint32_t level, slice, toLevel, toSlice; } _resolve[8]; /* the color attachments' */
    struct ma_resolve _far[2]; /* the depth's and the stencil's, one command where they are of one texture */
    MalumAppBuffer *_visible; /* for visibility results; the command buffer keeps it */
    int _counting, _adding; /* _adding: MTLVisibilityResultTypeAccumulate */
    struct ma_tile _t;
    struct ma_meshes _m;
    MalumAppPipeline *_pipe; /* the command buffer keeps it, and the factors */
    MalumAppBuffer *_factors;
    NSUInteger _factorsAt, _factorsStride;
    float _factorScale;
}
@end
@implementation MalumAppRender
- (const char *)protocols { return "MTLRenderCommandEncoder MTLCommandEncoder"; }
/* the draws of a pass don't wait for each other */
- (void)textureBarrier {
    struct ma_cmd m = {MA_BARRIER, sizeof m};
    [_cb put:&m size:sizeof m];
}
- (void)memoryBarrierWithScope:(NSUInteger)s afterStages:(NSUInteger)a beforeStages:(NSUInteger)b { (void)s; (void)a; (void)b; [self textureBarrier]; }
- (void)memoryBarrierWithResources:(const id *)r count:(NSUInteger)c afterStages:(NSUInteger)a beforeStages:(NSUInteger)b {
    (void)r; (void)c; (void)a; (void)b;
    [self textureBarrier];
}
- (void)setRenderPipelineState:(MalumAppPipeline *)p { _pipe = p; _d.pipe = _t.pipe = p ? p->_id : 0; [_cb keep:p wrote:0]; }
- (void)setDepthStencilState:(MalumAppObject *)s { _d.depth_state = s ? s->_id : 0; [_cb keep:s wrote:0]; }
- (void)setViewport:(MTLViewport)v {
    const double d[6] = {v.originX, v.originY, v.width, v.height, v.znear, v.zfar};
    for (int i = 0; i < 6; i++) _d.viewport[i] = (float)d[i];
}
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)n {
    if (!n) return;
    [self setViewport:v[0]];
    if (n == 1 && !_more.viewports) return;
    _more.viewports = n > 16 ? 15 : (uint32_t)n - 1;
    for (uint32_t i = 0; i < _more.viewports; i++) {
        const MTLViewport *x = v + i + 1;
        const double d[6] = {x->originX, x->originY, x->width, x->height, x->znear, x->zfar};
        for (int k = 0; k < 6; k++) _more.viewport[i][k] = (float)d[k];
    }
    [self more];
}
- (void)more {
    _more.h = (struct ma_cmd){MA_VIEWPORTS, sizeof _more};
    [_cb put:&_more size:sizeof _more];
}
- (void)setScissorRect:(MTLScissorRect)r {
    _d.has_scissor = 1;
    _d.scissor[0] = (uint32_t)r.x;
    _d.scissor[1] = (uint32_t)r.y;
    _d.scissor[2] = (uint32_t)r.width;
    _d.scissor[3] = (uint32_t)r.height;
}
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)n {
    if (!n) return;
    [self setScissorRect:r[0]];
    if (n == 1 && !_more.scissors) return;
    _more.scissors = n > 16 ? 15 : (uint32_t)n - 1;
    for (uint32_t i = 0; i < _more.scissors; i++) {
        const NSUInteger x[4] = {r[i + 1].x, r[i + 1].y, r[i + 1].width, r[i + 1].height};
        for (int k = 0; k < 4; k++) _more.scissor[i][k] = (uint32_t)x[k];
    }
    [self more];
}
- (void)setCullMode:(NSUInteger)m { _d.cull = (uint32_t)m; }
- (void)setFrontFacingWinding:(NSUInteger)w { _d.winding = (uint32_t)w; }
- (void)setTriangleFillMode:(NSUInteger)m { _d.fill = (uint32_t)m; }
- (void)setDepthClipMode:(NSUInteger)m { _d.depth_clamp = (uint32_t)m; }
- (void)setDepthClipModeSPI:(NSUInteger)m { [self setDepthClipMode:m]; }
- (void)setDepthBias:(float)b slopeScale:(float)s clamp:(float)c { _d.bias = b; _d.slope = s; _d.bias_clamp = c; }
- (void)setStencilReferenceValue:(uint32_t)v { _d.stencil_ref[0] = _d.stencil_ref[1] = v; }
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b { _d.stencil_ref[0] = f; _d.stencil_ref[1] = b; }
/* Apple's OpenGL layer's own state */
- (void)setLineWidth:(float)w { _d.line_width = w; }
- (void)setProvokingVertexMode:(NSUInteger)m { _d.provoking_last = m == 1; }
- (void)setAlphaTestReferenceValue:(float)v { _d.alpha_reference = v; }
- (void)setPrimitiveRestartEnabled:(BOOL)on index:(NSUInteger)i {
    _d.restart = !_d.opengl ? 0 : on ? 1 : 2;
    _d.restart_index = on && i < 0xffffffff ? (uint32_t)i + 1 : 0;
}
- (void)setPrimitiveRestartEnabled:(BOOL)on { [self setPrimitiveRestartEnabled:on index:0xffffffff]; }
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    _d.blend[0] = r, _d.blend[1] = g, _d.blend[2] = b, _d.blend[3] = a;
}
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)o {
    if (!_visible || (!mode && !_counting)) return;
    struct ma_visible m = {{MA_VISIBLE, sizeof m}, mode ? _visible->_id : 0, (mode == 1 ? MA_VISIBLE_ANY : 0) | (_adding ? MA_VISIBLE_ADDS : 0), o};
    [_cb put:&m size:sizeof m];
    _counting = mode != 0;
}
- (void)setColorStoreAction:(NSUInteger)a atIndex:(NSUInteger)i { (void)a; (void)i; }
- (void)setDepthStoreAction:(NSUInteger)a { (void)a; }
- (void)setStencilStoreAction:(NSUInteger)a { (void)a; }
#define APP_STAGE(Name, s, w) \
- (void)set##Name##Buffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { app_bind_buffer(_cb, &s, b, o, APP_PLAIN, i, w); } \
- (void)set##Name##Buffer:(id)b offset:(NSUInteger)o attributeStride:(NSUInteger)t atIndex:(NSUInteger)i { app_bind_buffer(_cb, &s, b, o, t, i, w); } \
- (void)set##Name##BufferOffset:(NSUInteger)o attributeStride:(NSUInteger)t atIndex:(NSUInteger)i { app_bind_offset(&s, o, t, i); } \
- (void)set##Name##Buffers:(const id *)b offsets:(const NSUInteger *)o attributeStrides:(const NSUInteger *)t withRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) app_bind_buffer(_cb, &s, b[i], o[i], t[i], r.location + i, w); } \
- (void)set##Name##Bytes:(const void *)p length:(NSUInteger)n attributeStride:(NSUInteger)t atIndex:(NSUInteger)i { app_bind_bytes(_cb, &s, p, n, t, i); } \
- (void)set##Name##BufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (i < MA_BUFS) s.buf[i].offset = o; } \
- (void)set##Name##Buffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) app_bind_buffer(_cb, &s, b[i], o[i], APP_PLAIN, r.location + i, w); } \
- (void)set##Name##Bytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i { app_bind_bytes(_cb, &s, p, n, APP_PLAIN, i); } \
- (void)set##Name##AccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { app_bind_buffer(_cb, &s, a, 0, APP_PLAIN, i, 0); } \
- (void)set##Name##VisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { app_bind_buffer(_cb, &s, t, 0, APP_PLAIN, i, 0); } \
- (void)set##Name##VisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) app_bind_buffer(_cb, &s, t[i], 0, APP_PLAIN, r.location + i, 0); } \
- (void)set##Name##IntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { app_bind_table(self, _cb, &s, t, i); } \
- (void)set##Name##IntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) app_bind_table(self, _cb, &s, t[i], r.location + i); } \
- (void)set##Name##Texture:(id)t atIndex:(NSUInteger)i { app_bind_texture(_cb, &s, t, i); } \
- (void)set##Name##Texture:(id)t atTextureIndex:(NSUInteger)i samplerState:(id)o atSamplerIndex:(NSUInteger)k { \
    app_bind_texture(_cb, &s, t, i); \
    app_bind_sampler(_cb, &s, o, k); \
} \
- (void)set##Name##Textures:(const id *)t withRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) app_bind_texture(_cb, &s, t[i], r.location + i); } \
- (void)set##Name##SamplerState:(id)s_ atIndex:(NSUInteger)i { app_bind_sampler(_cb, &s, s_, i); } \
- (void)set##Name##SamplerState:(id)s_ lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i { \
    app_bind_sampler(_cb, &s, [(MalumAppSampler *)s_ min:a max:b], i); } \
- (void)set##Name##SamplerStates:(const id *)s_ withRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) app_bind_sampler(_cb, &s, s_[i], r.location + i); } \
- (void)set##Name##SamplerStates:(const id *)s_ lodMinClamps:(const float *)a lodMaxClamps:(const float *)b withRange:(NSRange)r { \
    for (NSUInteger i = 0; i < r.length; i++) \
        [self set##Name##SamplerState:s_[i] lodMinClamp:a[i] lodMaxClamp:b[i] atIndex:r.location + i]; }
APP_STAGE(Vertex, _d.v, 0)
APP_STAGE(Fragment, _d.f, 0)
APP_STAGE(Tile, _t.s, 1)
APP_STAGE(Object, _m.object, 1)
APP_STAGE(Mesh, _m.d.v, 1)
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i { if (i < 8) _m.tgmem[i] = (uint32_t)n; }
- (void)meshes:(MTLSize)g threads:(uint32_t)t object:(MTLSize)o mesh:(MTLSize)s from:(MalumAppBuffer *)b at:(NSUInteger)at {
    const uint32_t grid[] = APP_S(g), object[] = APP_S(o), mesh[] = APP_S(s);
    struct ma_meshes m = _m;
    m.d = _d;
    m.d.v = _m.d.v;
    m.d.h = (struct ma_cmd){MA_MESHES, sizeof m};
    m.d.index = 0;
    m.d.indirect = b ? b->_id : 0;
    m.d.indirect_offset = at;
    m.threads = t;
    memcpy(m.grid, grid, sizeof grid);
    memcpy(m.object_size, object, sizeof object);
    memcpy(m.mesh_size, mesh, sizeof mesh);
    [_cb keep:b wrote:0];
    [_cb put:&m size:sizeof m];
}
- (void)drawMeshThreadgroups:(MTLSize)g threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m {
    [self meshes:g threads:0 object:o mesh:m from:nil at:0];
}
- (void)drawMeshThreads:(MTLSize)t threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m {
    [self meshes:t threads:1 object:o mesh:m from:nil at:0];
}
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id)b indirectBufferOffset:(NSUInteger)at threadsPerObjectThreadgroup:(MTLSize)o
                     threadsPerMeshThreadgroup:(MTLSize)m {
    if (b) [self meshes:(MTLSize){0, 0, 0} threads:0 object:o mesh:m from:b at:at];
}
- (NSUInteger)tileWidth { return _t.tile[0]; }
- (NSUInteger)tileHeight { return _t.tile[1]; }
- (void)setThreadgroupMemoryLength:(NSUInteger)n offset:(NSUInteger)o atIndex:(NSUInteger)i {
    (void)o; /* the lengths alone place the buffers here */
    if (i < 8) _t.tgmem[i] = (uint32_t)n;
}
- (void)dispatchThreadsPerTile:(MTLSize)n {
    if (!n.width || !n.height) return;
    _t.h = (struct ma_cmd){MA_TILE, sizeof _t};
    _t.threads[0] = (uint32_t)n.width;
    _t.threads[1] = (uint32_t)n.height;
    [_cb put:&_t size:sizeof _t];
}
- (void)send {
    _d.h = (struct ma_cmd){MA_DRAW, sizeof _d};
    if (_befores) {
        uint64_t b[(MA_DRAW_NEXT_MOST + 7) / 8];
        const uint32_t n = ma_draw_less((struct ma_draw_next *)b, &_before, &_d);
        [_cb put:b size:n];
    } else {
        [_cb put:&_d size:sizeof _d];
        if (gApp.ctl && gApp.ctl->nexts) _before = _d, _befores = 1;
    }
    _d.indirect = _d.index = 0;
}
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)ic
          baseInstance:(NSUInteger)bi {
    _d.prim = (uint32_t)p;
    _d.start = (uint32_t)s;
    _d.count = (uint32_t)n;
    _d.instances = (uint32_t)ic;
    _d.base_instance = (uint32_t)bi;
    _d.base_vertex = 0;
    _d.index_type = ~0u;
    [self send];
}
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n {
    [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:1 baseInstance:0];
}
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)ic {
    [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:ic baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)n indexType:(NSUInteger)t indexBuffer:(MalumAppBuffer *)b
            indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)ic baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    if (!b) return;
    [_cb keep:b wrote:0];
    _d.prim = (uint32_t)p;
    _d.start = 0;
    _d.count = (uint32_t)n;
    _d.instances = (uint32_t)ic;
    _d.base_instance = (uint32_t)bi;
    _d.base_vertex = (int32_t)bv;
    _d.index_type = (uint32_t)t;
    _d.index = b->_id;
    _d.index_offset = o;
    [self send];
}
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)n indexType:(NSUInteger)t indexBuffer:(id)b indexBufferOffset:(NSUInteger)o {
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:b indexBufferOffset:o instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)n indexType:(NSUInteger)t indexBuffer:(id)b indexBufferOffset:(NSUInteger)o
                instanceCount:(NSUInteger)ic {
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:b indexBufferOffset:o instanceCount:ic baseVertex:0 baseInstance:0];
}
- (void)setTessellationFactorBuffer:(MalumAppBuffer *)b offset:(NSUInteger)o instanceStride:(NSUInteger)n {
    [_cb keep:b wrote:0];
    _factors = b;
    _factorsAt = o;
    _factorsStride = n;
}
- (void)setTessellationFactorScale:(float)f { _factorScale = f; }
- (void)patches:(NSUInteger)n from:(NSUInteger)s count:(NSUInteger)c list:(MalumAppBuffer *)b at:(NSUInteger)o
         points:(MalumAppBuffer *)x at:(NSUInteger)xo type:(uint32_t)xt instances:(NSUInteger)i base:(NSUInteger)bi {
    if (!_pipe || !_factors) {
        _d.indirect = 0;
        return;
    }
    [_cb keep:b wrote:0];
    [_cb keep:x wrote:0];
    _d.instances = (uint32_t)i;
    _d.base_instance = (uint32_t)bi;
    _d.index = x ? x->_id : 0;
    _d.index_offset = xo;
    _d.index_type = xt;
    struct ma_patches m = {.d = _d, .points = (uint32_t)n, .start = (uint32_t)s, .count = (uint32_t)c, .patch_index = b ? b->_id : 0,
                           .factors = _factors->_id, .step = _pipe->_step, .partition = _pipe->_partition, .winding = _pipe->_winding,
                           .most = _pipe->_mostFactor, .scale = _pipe->_scaled ? _factorScale : 1, .patch_offset = o,
                           .factor_offset = _factorsAt, .instance_stride = _factorsStride};
    m.d.h = (struct ma_cmd){MA_PATCHES, sizeof m};
    [_cb put:&m size:sizeof m];
    _d.indirect = _d.index = 0;
}
- (void)drawPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id)b patchIndexBufferOffset:(NSUInteger)o
      instanceCount:(NSUInteger)i baseInstance:(NSUInteger)bi {
    [self patches:n from:s count:c list:b at:o points:nil at:0 type:~0u instances:i base:bi];
}
- (void)drawIndexedPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id)b patchIndexBufferOffset:(NSUInteger)o
    controlPointIndexBuffer:(id)x controlPointIndexBufferOffset:(NSUInteger)xo instanceCount:(NSUInteger)i baseInstance:(NSUInteger)bi {
    [self patches:n from:s count:c list:b at:o points:x at:xo type:_pipe ? _pipe->_wide : 0 instances:i base:bi];
}
- (void)drawPatches:(NSUInteger)n patchIndexBuffer:(id)b patchIndexBufferOffset:(NSUInteger)o indirectBuffer:(MalumAppBuffer *)a
    indirectBufferOffset:(NSUInteger)ao {
    if (!a) return;
    [_cb keep:a wrote:0];
    _d.indirect = a->_id;
    _d.indirect_offset = ao;
    [self patches:n from:0 count:0 list:b at:o points:nil at:0 type:~0u instances:0 base:0];
}
- (void)drawIndexedPatches:(NSUInteger)n patchIndexBuffer:(id)b patchIndexBufferOffset:(NSUInteger)o controlPointIndexBuffer:(id)x
    controlPointIndexBufferOffset:(NSUInteger)xo indirectBuffer:(MalumAppBuffer *)a indirectBufferOffset:(NSUInteger)ao {
    if (!a) return;
    [_cb keep:a wrote:0];
    _d.indirect = a->_id;
    _d.indirect_offset = ao;
    [self patches:n from:0 count:0 list:b at:o points:x at:xo type:_pipe ? _pipe->_wide : 0 instances:0 base:0];
}
- (void)drawPrimitives:(NSUInteger)p indirectBuffer:(MalumAppBuffer *)b indirectBufferOffset:(NSUInteger)o {
    if (!b) return;
    [_cb keep:b wrote:0];
    _d.indirect = b->_id;
    _d.indirect_offset = o;
    [self drawPrimitives:p vertexStart:0 vertexCount:0 instanceCount:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)p indexType:(NSUInteger)t indexBuffer:(id)ib indexBufferOffset:(NSUInteger)io
               indirectBuffer:(MalumAppBuffer *)b indirectBufferOffset:(NSUInteger)o {
    if (!b) return;
    [_cb keep:b wrote:0];
    _d.indirect = b->_id;
    _d.indirect_offset = o;
    [self drawIndexedPrimitives:p indexCount:0 indexType:t indexBuffer:ib indexBufferOffset:io instanceCount:0 baseVertex:0 baseInstance:0];
}
- (void)run:(MalumAppIndirect *)c range:(NSRange)r from:(MalumAppBuffer *)b at:(NSUInteger)o {
    struct ma_execute m = {.patches = {.d = _d}, .object = _m.object, .mesh = _m.d.v};
    m.patches.d.restart = m.patches.d.restart_index = 0; /* the encoder's don't reach its commands */
    memcpy(m.tgmem, _m.tgmem, sizeof m.tgmem);
    app_execute(_cb, &m, c, r, b, o);
}
APP_EXECUTE
- (void)endEncoding {
    [self setVisibilityResultMode:0 offset:0];
    for (int i = 0; i < 2; i++) {
        if (_far[i].from) [_cb put:&_far[i] size:sizeof _far[i]];
        _far[i].from = 0;
    }
    for (int i = 0; i < 8; i++) {
        MalumAppTexture *s = _resolve[i].from, *d = _resolve[i].to;
        if (!s || !d) continue;
        NSUInteger w = s->_w >> _resolve[i].level, h = s->_h >> _resolve[i].level;
        struct ma_copy m = {{MA_COPY_TT, sizeof m}, s->_id, d->_id, _resolve[i].slice, _resolve[i].level, _resolve[i].toSlice,
                            _resolve[i].toLevel, {0}, {0}, {(uint32_t)(w ? w : 1), (uint32_t)(h ? h : 1), 1}};
        [_cb put:&m size:sizeof m];
        _resolve[i].from = nil;
    }
}
@end

@interface NSObject (MalumAppActions)
- (void)setLoadAction:(NSUInteger)a;
@end
/* Its encoders each fill a command buffer of their own, as they may on threads of their own, and are passes that go on from
 * one another, in the order they were made */
@interface MalumAppParallel : MalumAppEncoder { @public id _desc, _all; AppLock _lock; } @end
@implementation MalumAppParallel
- (const char *)protocols { return "MTLParallelRenderCommandEncoder MTLCommandEncoder"; }
- (void)dealloc { [_desc release]; [_all release]; [super dealloc]; }
- (id)renderCommandEncoder {
    MalumAppCommands *c = [[MalumAppCommands alloc] init];
    c->_device = _device;
    c->_queue = [_cb->_queue retain];
    os_unfair_lock_lock(&_lock);
    id e = [c renderCommandEncoderWithDescriptor:_desc];
    if (![_all count]) { /* the next ones load what it left */
        id all = app_o(_desc, "colorAttachments"), z = app_o(_desc, "depthAttachment"), s = app_o(_desc, "stencilAttachment");
        for (NSUInteger i = 0; i < 8 && all; i++)
            if (app_o([all objectAtIndexedSubscript:i], "texture")) [[all objectAtIndexedSubscript:i] setLoadAction:1];
        if (app_o(z, "texture")) [z setLoadAction:1];
        if (app_o(s, "texture")) [s setLoadAction:1];
    }
    [_all addObject:c];
    os_unfair_lock_unlock(&_lock);
    [c release];
    return e;
}
- (void)setColorStoreAction:(NSUInteger)a atIndex:(NSUInteger)i { (void)a; (void)i; }
- (void)setColorStoreActionOptions:(NSUInteger)o atIndex:(NSUInteger)i { (void)o; (void)i; }
- (void)setDepthStoreAction:(NSUInteger)a { (void)a; }
- (void)setDepthStoreActionOptions:(NSUInteger)o { (void)o; }
- (void)setStencilStoreAction:(NSUInteger)a { (void)a; }
- (void)setStencilStoreActionOptions:(NSUInteger)o { (void)o; }
- (void)endEncoding {
    if (!_all) return;
    if (![_all count]) [[self renderCommandEncoder] endEncoding];
    for (NSUInteger i = 0; i < [_all count]; i++) {
        MalumAppCommands *c = [_all objectAtIndex:i];
        for (unsigned k = 0; k < c->_nrefs; k++) [_cb keep:c->_refs[k] wrote:c->_wrote[k] & 1];
        if (c->_n) [_cb put:c->_b size:c->_n];
    }
    [_all release];
    _all = nil;
}
@end
/* no texture is sparse: nothing to map */
@interface MalumAppMappings : MalumAppEncoder @end
@implementation MalumAppMappings
- (const char *)protocols { return "MTLResourceStateCommandEncoder MTLCommandEncoder"; }
- (void)updateTextureMapping:(id)t mode:(NSUInteger)m region:(MTLRegion)r mipLevel:(NSUInteger)l slice:(NSUInteger)s {
    (void)t; (void)m; (void)r; (void)l; (void)s;
}
- (void)updateTextureMappings:(id)t mode:(NSUInteger)m regions:(const MTLRegion *)r mipLevels:(const NSUInteger *)l
                       slices:(const NSUInteger *)s numRegions:(NSUInteger)n { (void)t; (void)m; (void)r; (void)l; (void)s; (void)n; }
- (void)updateTextureMapping:(id)t mode:(NSUInteger)m indirectBuffer:(id)b indirectBufferOffset:(NSUInteger)o { (void)t; (void)m; (void)b; (void)o; }
@end

@implementation MalumAppCommands
- (const char *)protocols { return "MTLCommandBuffer"; }
/* What it used and what it says: once it has completed, whoever still has it or an encoder of it, as Apple's driver does. An app
 * that never let go of its encoders kept every frame's textures with them */
- (void)letGo {
    for (unsigned i = 0; i < _nrefs; i++) [_refs[i] release];
    for (int i = 0; i < _npresent; i++) [_present[i] release];
    free(_refs);
    free(_wrote);
    free(_b);
    _refs = NULL, _wrote = NULL, _b = NULL, _small = nil, _shown = nil, _held = nil;
    _nrefs = _refroom = 0, _npresent = 0, _n = _room = 0;
}
- (void)dealloc {
    [self letGo];
    for (unsigned i = 0; i < _nacts; i++) [_acts[i].event release];
    for (int i = 0; i < _scheduled.n; i++) [_scheduled.b[i] release];
    for (int i = 0; i < _completed.n; i++) [_completed.b[i] release];
    for (int i = 0; i < _syncs.n; i++) [_syncs.b[i] release];
    free(_scheduled.b);
    free(_completed.b);
    free(_syncs.b);
    free(_acts);
    free(_uses);
    [_error release];
    [_dict release];
    if (_lines) { /* enqueued and never committed: the others don't wait for it any longer */
        os_unfair_lock_lock(&_queue->_commit);
        unsigned i = 0;
        while (_queue->_line[i] != self) i++;
        [self leave:i];
        [self advance];
        os_unfair_lock_unlock(&_queue->_commit);
    }
    if (_slot) [_queue close];
    [_queue release];
    [super dealloc];
}
- (void)number {
    static uint64_t buffers;
    if (!_serial) _serial = __atomic_add_fetch(&buffers, 1, __ATOMIC_RELAXED);
}
- (void)keep:(MalumAppObject *)o wrote:(int)w {
    if (!o) return;
    const unsigned at = __atomic_load_n(&o->_keptAt, __ATOMIC_RELAXED);
    if (at < _nrefs && _refs[at] == o) {
        _wrote[at] |= (uint8_t)w;
        return;
    }
    __atomic_store_n(&o->_keptAt, _nrefs, __ATOMIC_RELAXED); /* twice in the list does no harm */
    if (_nrefs == _refroom) {
        _refroom = _refroom * 2 + 32;
        _refs = realloc(_refs, _refroom * sizeof *_refs);
        _wrote = realloc(_wrote, _refroom);
    }
    _wrote[_nrefs] = (uint8_t)w;
    _refs[_nrefs++] = [o retain];
}
/* a pass that leaves nothing of what was in a texture: its surface's old texels need not come in, if nothing used it before */
- (void)replaces:(MalumAppTexture *)t {
    if (!t || !t->_surface || t->_stride2 || [t root] != t) return;
    /* a narrower one: copySurface: writes whole rows back, with what is beside it */
    if (t->_w * app_bpp(t->_pf) < (IOSurfaceGetPlaneCount(t->_surface)
            ? IOSurfaceGetWidthOfPlane(t->_surface, t->_plane) * IOSurfaceGetBytesPerElementOfPlane(t->_surface, t->_plane)
            : IOSurfaceGetWidth(t->_surface) * IOSurfaceGetBytesPerElement(t->_surface))) return;
    for (unsigned i = 0; i < _nrefs; i++)
        if ([_refs[i] respondsToSelector:@selector(iosurfacePlane)] && [(MalumAppTexture *)_refs[i] root] == t) return;
    [self keep:t wrote:3];
}
- (void)put:(const void *)p size:(size_t)n {
    size_t need = _n + ((n + 7) & ~7ul);
    if (need > _room) {
        _room = need * 2 + 4096;
        _b = realloc(_b, _room);
    }
    memcpy(_b + _n, p, n);
    _n = need;
}
- (uint32_t)bytes:(const void *)p length:(size_t)n at:(uint64_t *)at {
    if (!p || !n) return 0;
    size_t room = (n + 255) & ~255ul;
    if (!_small || _smallUsed + room > _small->_len) {
        _small = app_buffer(_device, room > 65536 ? room : 65536, 0);
        if (!_small) return 0;
        _smallUsed = 0;
        [self keep:_small wrote:0];
        [_small release];
    }
    memcpy(_small->_mem + _smallUsed, p, n);
    *at = _smallUsed;
    _smallUsed += room;
    return _small->_id;
}
- (id)encoder:(Class)c {
    MalumAppEncoder *e = [[c alloc] init];
    e->_device = _device;
    e->_cb = [self retain];
    return [e autorelease];
}
- (id)blitCommandEncoder { return [self encoder:objc_getClass("MalumAppBlit")]; }
- (id)blitCommandEncoderWithDescriptor:(id)d { (void)d; return [self blitCommandEncoder]; }
- (id)computeCommandEncoder { return [self encoder:objc_getClass("MalumAppCompute")]; }
- (id)computeCommandEncoderWithDispatchType:(NSUInteger)t { /* only told: the renderer orders dispatches itself */
    MalumAppCompute *e = [self computeCommandEncoder];
    e->_concurrent = t;
    return e;
}
- (id)computeCommandEncoderWithDescriptor:(id)d { return [self computeCommandEncoderWithDispatchType:app_u(d, "dispatchType", 0)]; }
- (id)resourceStateCommandEncoder { return [self encoder:objc_getClass("MalumAppMappings")]; }
- (id)resourceStateCommandEncoderWithDescriptor:(id)d { (void)d; return [self resourceStateCommandEncoder]; }
- (id)parallelRenderCommandEncoderWithDescriptor:(id)d {
    MalumAppParallel *e = [self encoder:objc_getClass("MalumAppParallel")];
    e->_desc = [d copy];
    e->_all = [[objc_getClass("NSMutableArray") alloc] init];
    return e;
}
- (id)accelerationStructureCommandEncoder { return [self encoder:objc_getClass("MalumAppBuild")]; }
- (id)accelerationStructureCommandEncoderWithDescriptor:(id)d { (void)d; return [self accelerationStructureCommandEncoder]; }
- (void)resolve:(MalumAppTexture *)t to:(MalumAppTexture *)r with:(MalumAppRender *)e at:(int)i of:(id)a {
    [self keep:r wrote:1];
    e->_resolve[i].from = t;
    e->_resolve[i].to = r;
    e->_resolve[i].level = (uint32_t)app_u(a, "level", 0);
    e->_resolve[i].slice = (uint32_t)app_u(a, "slice", 0) + (uint32_t)app_u(a, "depthPlane", 0);
    e->_resolve[i].toLevel = (uint32_t)app_u(a, "resolveLevel", 0);
    e->_resolve[i].toSlice = (uint32_t)app_u(a, "resolveSlice", 0);
}
- (id)renderCommandEncoderWithDescriptor:(id)desc {
    MalumAppRender *e = [self encoder:objc_getClass("MalumAppRender")];
    if (e) {
        e->_factorScale = e->_d.alpha_reference = 1;
        e->_d.restart = e->_d.opengl = (uint32_t)app_b(desc, "openGLModeEnabled");
    }
    struct ma_pass m = {{MA_PASS, sizeof m}};
    id all = app_o(desc, "colorAttachments");
    const NSUInteger across = app_u(desc, "renderTargetWidth", 0), down = app_u(desc, "renderTargetHeight", 0); /* 0: all of it */
    const int rated = app_o(desc, "rasterizationRateMap") != nil;
    for (NSUInteger i = 0; i < 8 && all; i++) {
        id a = [all objectAtIndexedSubscript:i];
        MalumAppTexture *t = app_o(a, "texture"), *r = app_o(a, "resolveTexture");
        if (!t) continue;
        m.colors = (uint32_t)i + 1;
        MTLClearColor c = [a clearColor];
        m.color[i] = (struct ma_target){t->_id, (uint32_t)app_u(a, "level", 0), (uint32_t)app_u(a, "slice", 0) +
                                        (uint32_t)app_u(a, "depthPlane", 0), [a loadAction] == 2,
                                        {(float)c.red, (float)c.green, (float)c.blue, (float)c.alpha}};
        if (!rated && (!across || across >= t->_w) && (!down || down >= t->_h) && [a loadAction] != 1 && !app_u(a, "level", 0) && !app_u(a, "slice", 0)) {
            m.fresh |= (uint32_t)![a loadAction] << i;
            [self replaces:t];
        }
        [self keep:t wrote:1];
        if (r) [self resolve:t to:r with:e at:(int)i of:a];
    }
    id z = app_o(desc, "depthAttachment"), s = app_o(desc, "stencilAttachment");
    MalumAppTexture *zt = app_o(z, "texture"), *st = app_o(s, "texture");
    if (zt) {
        SEL cd = sel_registerName("clearDepth");
        m.depth = zt->_id;
        m.clear_depth = [z loadAction] == 2;
        m.depth_value = (float)((double (*)(id, SEL))objc_msgSend)(z, cd);
        [self keep:zt wrote:0];
    }
    if (st) {
        if (!zt) m.depth = st->_id;
        else if (zt != st) {
            m.stencil_tex = st->_id;
            m.stencil_level = (uint32_t)app_u(s, "level", 0);
            m.stencil_slice = (uint32_t)app_u(s, "slice", 0);
        }
        m.clear_stencil = [s loadAction] == 2;
        m.stencil = (uint32_t)app_u(s, "clearStencil", 0);
        [self keep:st wrote:0];
    }
    for (int i = 0; i < 2; i++) {
        id a = i ? s : z;
        MalumAppTexture *t = i ? st : zt, *to = app_o(a, "resolveTexture");
        if (!t || !to) continue;
        const uint32_t level = (uint32_t)app_u(a, "level", 0), slice = (uint32_t)app_u(a, "slice", 0),
                       toLevel = (uint32_t)app_u(a, "resolveLevel", 0), toSlice = (uint32_t)app_u(a, "resolveSlice", 0);
        const int one = i && e->_far[0].from == t->_id && e->_far[0].slice == slice && e->_far[0].level == level;
        struct ma_resolve *f = &e->_far[one ? 0 : i];
        if (!one) *f = (struct ma_resolve){{MA_RESOLVE, sizeof *f}, .from = t->_id, .slice = slice, .level = level};
        [self keep:to wrote:1];
        if (!i) f->depth = to->_id, f->depth_level = toLevel, f->depth_slice = toSlice;
        else f->stencil = to->_id, f->stencil_level = toLevel, f->stencil_slice = toSlice;
        f->by_depth |= i && app_u(a, "stencilResolveFilter", 0) == 1;
        if (zt == t) f->filter = (uint32_t)app_u(z, "depthResolveFilter", 0);
    }
    if (zt || st) {
        m.depth_level = (uint32_t)app_u(zt ? z : s, "level", 0);
        m.depth_slice = (uint32_t)app_u(zt ? z : s, "slice", 0);
    }
    m.layers = (uint32_t)app_u(desc, "renderTargetArrayLength", 0);
    m.width = (uint32_t)app_u(desc, "renderTargetWidth", 0);
    m.height = (uint32_t)app_u(desc, "renderTargetHeight", 0);
    e->_t.tile[0] = (uint32_t)app_u(desc, "tileWidth", 0);
    e->_t.tile[1] = (uint32_t)app_u(desc, "tileHeight", 0);
    if (!e->_t.tile[0] || !e->_t.tile[1]) e->_t.tile[0] = e->_t.tile[1] = 32; /* what Apple's GPUs take for small pixels */
    e->_d.index_type = ~0u;
    e->_visible = app_o(desc, "visibilityResultBuffer");
    e->_adding = app_u(desc, "visibilityResultType", 0) == 1;
    [self keep:e->_visible wrote:1];
    [self put:&m size:sizeof m];
    MalumAppRateMap *rates = app_o(desc, "rasterizationRateMap");
    if (rates && rates->_map->layers) {
        struct ma_run *run = malloc(2 * RATE_ENTRIES * sizeof *run + sizeof(struct ma_rates));
        struct ma_rates *r = (struct ma_rates *)run;
        if (!run) return e;
        r->across = rate_runs(&rates->_map->across[0], (struct ma_run *)(r + 1));
        r->down = rate_runs(&rates->_map->down, (struct ma_run *)(r + 1) + r->across);
        r->h = (struct ma_cmd){MA_RATES, (uint32_t)(sizeof *r + (r->across + r->down) * sizeof *run)};
        [self put:r size:r->h.len];
        free(run);
    }
    return e;
}
- (void)act:(int)kind event:(id)e value:(uint64_t)v {
    if (!e) return;
    _acts = realloc(_acts, (_nacts + 1) * sizeof *_acts);
    _acts[_nacts++] = (struct app_act){_n, kind, [e retain], v};
}
- (void)encodeWaitForEvent:(id)e value:(uint64_t)v { [self act:0 event:e value:v]; }
- (void)encodeWaitForEvent:(id)e value:(uint64_t)v timeout:(uint32_t)t { (void)t; [self act:0 event:e value:v]; }
- (void)encodeSignalEvent:(id)e value:(uint64_t)v {
    if (e && __atomic_load_n(&((MalumAppEvent *)e)->_heard, __ATOMIC_RELAXED)) _queue->_told = 1, _queue->_asked = 0, _queue->_tells++;
    [self act:1 event:e value:v];
}
- (void)encodeSignalEvent:(id)e value:(uint64_t)v agentMask:(uint64_t)m { (void)m; [self act:1 event:e value:v]; } /* MetalFX */
- (void)encodeSignalEventScheduled:(id)e value:(uint64_t)v { [self act:2 event:e value:v]; }
/* one that comes after the others ran, as from Swift's `await completed()`, runs at once */
static void app_handler(MalumAppCommands *cb, struct app_handlers *l, id b) {
    if (!b) return;
    os_unfair_lock_lock(&cb->_handlers);
    int ran = l->ran;
    if (!ran) {
        l->b = realloc(l->b, (size_t)(l->n + 1) * sizeof *l->b);
        l->b[l->n++] = [b copy];
    }
    os_unfair_lock_unlock(&cb->_handlers);
    if (ran) ravyn_invoke_block1(b, cb);
}
static void app_tell(MalumAppCommands *cb, struct app_handlers *l) {
    for (int i = 0;; i++) {
        os_unfair_lock_lock(&cb->_handlers);
        id b = i < l->n ? l->b[i] : nil;
        if (!b) l->n = 0, l->ran = 1;
        os_unfair_lock_unlock(&cb->_handlers);
        if (!b) return;
        ravyn_invoke_block1(b, cb);
        [b release]; /* at once: an app's handler may hold this command buffer */
    }
}
- (void)addScheduledHandler:(id)b { app_handler(self, &_scheduled, b); }
- (void)addCompletedHandler:(id)b { app_handler(self, &_completed, b); }
- (void)__waitUntilScheduledAsync:(id)b { app_handler(self, &_scheduled, b); }
- (void)__waitUntilCompletedAsync:(id)b { app_handler(self, &_completed, b); }
/* MetalFX's temporal scaler (Godot): its block starts the work on another queue that signals an event this command buffer waits
 * for. Apple calls it at several steps, first the number of the step in what the second argument points to; the scaler acts on
 * the commit and says with YES that it's done. The rest of that memory: a scope and a list of resources, none here */
- (void)addSynchronizationNotification:(id)b {
    if (!b) return;
    os_unfair_lock_lock(&_handlers);
    _syncs.b = realloc(_syncs.b, (size_t)(_syncs.n + 1) * sizeof *_syncs.b);
    _syncs.b[_syncs.n++] = [b copy];
    os_unfair_lock_unlock(&_handlers);
}
- (void)executeSynchronizationNotifications:(int)step {
    const uint64_t what[8] = {(uint32_t)step};
    os_unfair_lock_lock(&_handlers);
    struct app_handlers now = _syncs;
    _syncs = (struct app_handlers){0};
    os_unfair_lock_unlock(&_handlers);
    for (int i = 0; i < now.n; i++) {
#if __has_feature(ptrauth_calls)
        const BOOL done = ((BOOL (^)(id, const void *))now.b[i])(self, what);
#else
        struct ravyn_block_literal *b = (struct ravyn_block_literal *)now.b[i];
        const uintptr_t fn = (uintptr_t)b->invoke & 0x00007FFFFFFFFFFFULL;
        const BOOL done = !fn || ((BOOL (*)(void *, id, const void *))fn)(b, self, what);
#endif
        if (!done && step < 2) [self addSynchronizationNotification:now.b[i]]; /* for the next step */
        [now.b[i] release];
    }
    free(now.b);
}
- (void)presentDrawable:(id)d { app_compose(d); if (d && _npresent < 4) _present[_npresent++] = [d retain]; }
- (void)presentDrawable:(id)d atTime:(double)t { (void)t; [self presentDrawable:d]; }
- (void)presentDrawable:(id)d afterMinimumDuration:(double)t { (void)t; [self presentDrawable:d]; }
/* memory that only the app can see: to the renderer before a run, back after it */
- (void)copyIn:(int)in {
    for (unsigned i = 0; i < _nrefs; i++) {
        MalumAppObject *o = _refs[i];
        if (!in && !_wrote[i]) continue;
        MalumAppBuffer *b = nil;
        if ([o respondsToSelector:@selector(gpuAddress)]) b = (MalumAppBuffer *)o;
        else if ([o respondsToSelector:@selector(iosurfacePlane)]) {
            MalumAppTexture *t = (MalumAppTexture *)o;
            if ((!in && ((_shown && [t root] == _shown) || (_held && [t root] == _held))) || [t root]->_kept) continue;
            if (t->_surface) {
                if (in) app_canvas_back(t->_surface); /* another texture of a canvas: what the card has of it, first */
                if (_whole && (_wrote[i] & 2)) {
                    if (in || _undrawn == 2) continue;
                    /* only the first time: a pass that is refused in every frame must not hide the others' pictures */
                    if (!__atomic_exchange_n(&t->_filled, 1, __ATOMIC_ACQ_REL) && _undrawn) continue;
                }
                [t copySurface:in];
                __atomic_store_n(&[t root]->_filled, 1, __ATOMIC_RELEASE);
                continue;
            }
            b = t->_buffer;
        }
        if (!b || !b->_user) continue;
        if (in) memcpy(b->_mem, b->_user, b->_len), _copied = 1;
        else {
            if (b->_surface) IOSurfaceLock(b->_surface, 0, NULL); /* tells other programs that it changes */
            for (size_t at = 0; at < b->_len; at += 4096) { /* only what changed: the app may be writing elsewhere */
                size_t n = b->_len - at < 4096 ? b->_len - at : 4096, k = 0;
                while (k < n && b->_mem[at + k] == b->_user[at + k]) k++;
                if (k < n) memcpy(b->_user + at + k, b->_mem + at + k, n - k);
            }
            if (b->_surface) IOSurfaceUnlock(b->_surface, 0, NULL);
        }
    }
}
/* WebGL canvases. WebKit gives a canvas's surface to WindowServer without a drawable, and bringing 4 MB of each frame back cost the
 * Pi 5 0.2 s and more. So they stay on the card like a game's frames. ANGLE makes a new texture of the surface for each frame: it gets the
 * one that the card has. While WindowServer still shows the last few surfaces, WebKit lets go of them and makes new ones: those get
 * the texture of one that nobody has any more. Other readers of the surface: our own textures of it ask for the texels (app_canvas_back), and the rest
 * find them there once the canvases have been still for a moment (app_canvas_look). */
#define APP_CANVAS_LOOK 150000000ll  /* ns */
#define APP_CANVAS_STILL 0.4         /* s without a new frame of any canvas ... */
#define APP_CANVAS_LEFT 2.0          /* ... or of this one */
#define APP_CANVAS_MOST 24           /* and no more than that: each has a frame in VRAM */
#define APP_CANVAS_BYTES (512u << 10) /* at once: the Pi has little memory that the card reaches */
static int app_canvas_lock(MalumAppTexture *t) { /* 1: this thread has the lock now; 0: it had it */
    if (__atomic_load_n(&t->_drawer, __ATOMIC_RELAXED) == pthread_self()) return 0;
    os_unfair_lock_lock(&t->_drawLock);
    __atomic_store_n(&t->_drawer, pthread_self(), __ATOMIC_RELAXED);
    return 1;
}
static void app_canvas_unlock(MalumAppTexture *t, int mine) {
    if (!mine) return;
    __atomic_store_n(&t->_drawer, NULL, __ATOMIC_RELAXED);
    os_unfair_lock_unlock(&t->_drawLock);
}
/* with its lock */
static void app_canvas_bring(MalumAppTexture *t) {
    if (!t->_kept) return;
    const uint32_t h = (uint32_t)t->_h, some = (uint32_t)(APP_CANVAS_BYTES / (t->_stride + 1) + 1);
    char err[400];
    for (uint32_t y = 0; y < h; y += some) {
        const struct ma_bring m = {{MA_BRING, sizeof m}, t->_id, y, h - y < some ? h - y : some};
        if (app_run((const uint8_t *)&m, sizeof m, err, sizeof err, NULL, 0)) { app_log("app: a canvas that did not come back: %s", err); break; }
    }
    app_show(t, MA_SHOW_BACK); /* they are in our memory now: into the surface, and no frame for the desktop any more */
}
/* WebKit has let go of its surface and no program shows it: nobody will read it. With gCanvases.lock or taken out of it */
static int app_canvas_left(MalumAppTexture *t) {
    return t->_kept && [t retainCount] == 1 && CFGetRetainCount(t->_surface) == 1 && !IOSurfaceIsInUse(t->_surface);
}
static void app_canvas_back(void *surface) {
    if (!__atomic_load_n(&gCanvases.n, __ATOMIC_ACQUIRE)) return;
    const uint32_t id = IOSurfaceGetID(surface);
    os_unfair_lock_lock(&gCanvases.lock);
    MalumAppTexture *t = gCanvases.first;
    while (t && !(t->_kept && IOSurfaceGetID(t->_surface) == id)) t = t->_nextCanvas;
    [t retain];
    os_unfair_lock_unlock(&gCanvases.lock);
    if (!t) return;
    const int mine = app_canvas_lock(t);
    app_canvas_bring(t);
    app_canvas_unlock(t, mine);
    [t release];
}
/* all that the desktop shows: which one the page copies isn't known */
static void app_canvases_back(void) {
    void *all[APP_CANVAS_MOST];
    unsigned n = 0;
    os_unfair_lock_lock(&gCanvases.lock);
    for (MalumAppTexture *t = gCanvases.first; t && n < APP_CANVAS_MOST; t = t->_nextCanvas)
        if (t->_kept && !app_canvas_left(t)) all[n++] = (void *)CFRetain(t->_surface);
    os_unfair_lock_unlock(&gCanvases.lock);
    while (n--) app_canvas_back(all[n]), CFRelease(all[n]);
}
static void app_canvas_look(void) {
    static id queue;
    if (!queue) queue = dispatch_queue_create("org.malum.gpu.canvas", nil); /* one at a time comes here */
    dispatch_after(dispatch_time(0, APP_CANVAS_LOOK), queue, ^{
        for (;;) {
            const double now = app_now();
            os_unfair_lock_lock(&gCanvases.lock);
            const int still = now - gCanvases.last > APP_CANVAS_STILL;
            MalumAppTexture **at = &gCanvases.first, *t;
            for (unsigned n = 0; (t = *at) && t->_kept && !still && now - t->_shownAt <= APP_CANVAS_LEFT && n < APP_CANVAS_MOST; n++) at = &t->_nextCanvas;
            if (t) *at = t->_nextCanvas, t->_inList = 0, __atomic_sub_fetch(&gCanvases.n, 1, __ATOMIC_ACQ_REL);
            const int more = gCanvases.first != NULL;
            if (!t) gCanvases.looks = more;
            os_unfair_lock_unlock(&gCanvases.lock);
            if (!t) {
                if (more) app_canvas_look();
                return;
            }
            const int mine = app_canvas_lock(t);
            if (app_canvas_left(t)) IOSurfaceRemoveValue(t->_surface, app_frame_key()), t->_kept = 0;
            else if (!__atomic_load_n(&t->_inList, __ATOMIC_ACQUIRE)) app_canvas_bring(t); /* not drawn to again meanwhile */
            app_canvas_unlock(t, mine);
            [t release];
        }
    });
}
/* with its lock, after a command buffer that drew to it */
static void app_canvas_shown(MalumAppTexture *t) {
    if (!t->_kept) return;
    os_unfair_lock_lock(&gCanvases.lock);
    gCanvases.last = t->_shownAt = app_now();
    if (!t->_inList) {
        t->_nextCanvas = gCanvases.first;
        gCanvases.first = [t retain];
        __atomic_store_n(&t->_inList, 1, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gCanvases.n, 1, __ATOMIC_ACQ_REL);
    }
    const int look = !gCanvases.looks;
    gCanvases.looks = 1;
    os_unfair_lock_unlock(&gCanvases.lock);
    if (look) app_canvas_look();
}
/* a texture that the card has already, for a canvas's surface: retained, or nil */
static MalumAppTexture *app_canvas_find(void *surface, NSUInteger plane, id desc) {
    if (!__atomic_load_n(&gCanvases.n, __ATOMIC_ACQUIRE)) return nil;
    const uint32_t number = IOSurfaceGetID(surface), sw = (uint32_t)app_u(desc, "swizzle", 0);
    const NSUInteger pf = app_u(desc, "pixelFormat", 0), w = app_u(desc, "width", 0), h = app_u(desc, "height", 0), usage = app_u(desc, "usage", 1);
    if (plane || IOSurfaceGetPlaneCount(surface)) return nil;
    const size_t stride = IOSurfaceGetBytesPerRow(surface);
    MalumAppTexture *left = nil, *t;
    os_unfair_lock_lock(&gCanvases.lock);
    for (t = gCanvases.first; t; t = t->_nextCanvas) {
        if (t->_pf != pf || t->_w != w || t->_h != h || t->_usage != usage || t->_asked != sw || t->_stride != stride) continue;
        if (IOSurfaceGetID(t->_surface) == number) break;
        if (!left && app_canvas_left(t)) left = t;
    }
    if (!t && left) {
        t = left;
        IOSurfaceRemoveValue(t->_surface, app_frame_key());
        CFRelease(t->_surface);
        t->_surface = CFRetain(surface);
        /* a new surface is empty, and the old picture may be another site's */
        struct ma_pass m = {{MA_PASS, sizeof m}};
        for (int i = 0; i < 8; i++) m.color[i].tex = i ? 0 : t->_id;
        m.color[0].clear = 1, m.colors = 1;
        app_setup(&m, sizeof m);
    }
    [t retain];
    os_unfair_lock_unlock(&gCanvases.lock);
    return t;
}
/* drawn to, but not shown: two canvases in one command buffer, or the desktop takes no frames any more */
- (void)unshown {
    for (unsigned i = 0; i < _nrefs && __atomic_load_n(&gCanvasMade, __ATOMIC_ACQUIRE); i++) {
        if (!(_wrote[i] & 1) || ![_refs[i] respondsToSelector:@selector(iosurfacePlane)]) continue;
        MalumAppTexture *t = [(MalumAppTexture *)_refs[i] root];
        if (t->_canvas && t->_kept) app_canvas_back(t->_surface);
    }
}
static int app_within(const char *s, const char *what) {
    for (const size_t n = strlen(what); *s; s++)
        if (!strncmp(s, what, n)) return 1;
    return 0;
}
/* An OpenGL window's buffers on the Pi are shown in the same way (malum_app_window.h): the last ones' surface numbers */
static uint32_t gWindowBuffers[32];
static void app_window_buffer(uint32_t surface) {
    static uint32_t n;
    for (unsigned i = 0; i < 32; i++) if (__atomic_load_n(&gWindowBuffers[i], __ATOMIC_ACQUIRE) == surface) return;
    __atomic_store_n(&gWindowBuffers[__atomic_fetch_add(&n, 1, __ATOMIC_ACQ_REL) % 32], surface, __ATOMIC_RELEASE);
}
static int app_in_window(void *surface) {
    const uint32_t id = IOSurfaceGetID(surface);
    for (unsigned i = 0; i < 32; i++) if (__atomic_load_n(&gWindowBuffers[i], __ATOMIC_ACQUIRE) == id) return 1;
    return 0;
}
/* `by`: who asked for the texture. ANGLE makes them for WebGL only */
static void app_canvas_new(MalumAppTexture *t, void *surface, id desc, const void *by) {
    RavynDlInfo in = {0};
    if (!(t->_usage & 4) || t->_type != 2 || t->_samples > 1 || t->_stride2 || !malum_frame_texel((uint32_t)t->_pf)) return;
    if (!getenv("WINDFALL_APP_CANVASES") && !app_in_window(surface) && (!dladdr(__builtin_extract_return_addr((void *)by), &in) || !in.dli_fname || !app_within(in.dli_fname, "ANGLE"))) return;
    t->_asked = (uint32_t)app_u(desc, "swizzle", 0);
    t->_canvas = 1;
    if (__atomic_fetch_add(&gCanvasMade, 1, __ATOMIC_ACQ_REL) < 12) app_log("app: canvas of %lux%lu over surface %u", t->_w, t->_h, IOSurfaceGetID(surface));
}
/* The texture that a stock Mac's `windfall-mac draw --direct` shows without WindowServer: the drawable's */
static int app_direct(void) {
    static int want = -1;
    if (want < 0) want = getenv("WINDFALL_DIRECT") != NULL;
    return want || (gApp.state == 1 && gApp.ctl->frames); /* or that the desktop takes from VRAM */
}
static MalumAppTexture *app_drawn(id drawable) {
    if (![drawable respondsToSelector:@selector(texture)]) return nil;
    id t = [drawable texture];
    return [t isKindOfClass:objc_getClass("MalumAppTexture")] ? [(MalumAppTexture *)t root] : nil;
}
- (MalumAppTexture *)toShow {
    MalumAppTexture *t = _npresent == 1 ? app_drawn(_present[0]) : nil;
    if (!_npresent && __atomic_load_n(&gCanvasMade, __ATOMIC_ACQUIRE) && app_direct())
        for (unsigned i = 0; i < _nrefs; i++) {
            if (!(_wrote[i] & 1) || ![_refs[i] respondsToSelector:@selector(iosurfacePlane)]) continue;
            MalumAppTexture *r = [(MalumAppTexture *)_refs[i] root];
            if (!r->_canvas || r == t) continue;
            if (t) return nil; /* two canvases in one: back through memory */
            t = r;
        }
    return t && (t->_kept || app_direct()) ? t : nil;
}
/* A large frame for a window, 58 MB at 4K with 16-bit floats, takes 26 ms to come back over USB4. Metal calls the completed handlers
 * once the GPU is done, and Blender quits on time only then: its texels come back after that, and then it is presented */
#define APP_HELD (24u << 20)
#define APP_BROUGHT (8u << 20) /* at once */
- (MalumAppTexture *)toHold {
    MalumAppTexture *t = _npresent == 1 ? app_drawn(_present[0]) : nil;
    return t && t->_surface && !t->_kept && !app_direct() && !t->_stride2 && t->_linear->_len >= APP_HELD ? t : nil;
}
- (void)bring {
    MalumAppTexture *t = _held;
    const uint32_t h = (uint32_t)t->_h, some = (uint32_t)(APP_BROUGHT / (t->_linear->_len / h + 1) + 1);
    char err[400];
    int rc = 0;
    for (uint32_t y = 0; y < h && rc >= 0; y += some) {
        /* the queue's next work goes first: the lock would mostly come back to this thread */
        uint32_t asking;
        for (int i = 0; i < 40 && (asking = __atomic_load_n(&gApp.asking, __ATOMIC_ACQUIRE)); i++)
            os_sync_wait_on_address_with_timeout(&gApp.asking, asking, 4, 0, 32, 50000);
        const struct ma_bring m = {{MA_BRING, sizeof m}, t->_id, y, h - y < some ? h - y : some};
        if ((rc = app_run((const uint8_t *)&m, sizeof m, err, sizeof err, NULL, 0))) app_log("app: a frame that did not come back: %s", err);
    }
    if (rc >= 0) [t copySurface:0], __atomic_store_n(&t->_filled, 1, __ATOMIC_RELEASE);
}
/* MoltenVK never tells the command buffer: it calls the drawable's own present once that is scheduled, when its pixels are
 * there (-execute). From the second frame on they stay on the card, as with presentDrawable:. */
typedef void (*AppPresent)(id, SEL);
static AppPresent gAppPresent;
/* what the renderer said of a frame: the surface tells the desktop where it is, or gets its texels back */
static void app_shown(MalumAppTexture *t, const struct ma_shown *s) {
    if (t->_surface && s->at) {
        const struct malum_frame f = {s->at, (uint32_t)t->_w, (uint32_t)t->_h, s->pitch, (uint32_t)t->_pf, gApp.ctl->server, 0};
        __atomic_store_n(&gAppFramed, 1, __ATOMIC_RELEASE);
        id data = [[objc_getClass("NSData") alloc] initWithBytes:&f length:sizeof f];
        IOSurfaceSetValue(t->_surface, app_frame_key(), data);
        [data release];
        if (!IOSurfaceLock(t->_surface, 0, NULL)) IOSurfaceUnlock(t->_surface, 0, NULL); /* new contents, for its readers */
    } else if (t->_surface && t->_kept && !(s->how & MA_SHOWN)) [t copySurface:0];
    t->_kept = s->how & MA_SHOWN_KEEPS;
}
static uint32_t app_show(MalumAppTexture *t, uint32_t how) {
    const struct { struct ma_cmd begin; struct ma_show show; struct ma_cmd end; } m = {
        {MA_BEGIN, sizeof m.begin}, {{MA_SHOW, sizeof m.show}, t->_id, how}, {MA_END, sizeof m.end}};
    char err[400];
    struct ma_shown shown = {0, 0, 0};
    if (app_run((const uint8_t *)&m, sizeof m, err, sizeof err, &shown, sizeof shown)) app_log("app: a frame not shown: %s", err);
    app_shown(t, &shown);
    return shown.how;
}
static void app_present(id self, SEL sel) {
    MalumAppTexture *t = app_drawn(self);
    app_compose(self);
    if (t && !__atomic_exchange_n(&t->_sent, 0, __ATOMIC_ACQ_REL) && (t->_kept || app_direct())) app_show(t, t->_surface ? MA_SHOW_KEEP : MA_SHOW_NOW);
    gAppPresent(self, sel);
}
static void app_hook_present(void) {
    static uint32_t done;
    id c = app_direct() ? objc_getClass("CAMetalDrawable") : nil; /* QuartzCore may load after this */
    void *m = c ? class_getInstanceMethod(c, sel_registerName("present")) : NULL;
    if (!m || __atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    gAppPresent = (AppPresent)method_getImplementation(m); /* before a present on another thread can need it */
    method_setImplementation(m, (MalumIMP)app_present);
}
/* Whether its results may come after the answer: nothing of what it wrote needs more than its own surfaces' copies. Memory of
 * the app's own is compared as a whole, and the next command buffer reads it again */
- (int)mayComeLater {
    for (unsigned i = 0; i < _nrefs; i++) {
        MalumAppObject *o = _refs[i];
        MalumAppBuffer *b = nil;
        if (!_wrote[i]) continue;
        if ([o respondsToSelector:@selector(gpuAddress)]) b = (MalumAppBuffer *)o;
        else if ([o respondsToSelector:@selector(iosurfacePlane)] && !((MalumAppTexture *)o)->_surface) b = ((MalumAppTexture *)o)->_buffer;
        if (b && b->_user) return 0;
    }
    return 1;
}
/* later: NULL, or set to the number to wait for (app_came) before its copyIn:0 */
- (void)runFrom:(size_t)from to:(size_t)to later:(uint32_t *)later {
    if (_idle) return;
    MalumAppTexture *show = to == _n ? [self toShow] : nil;
    MalumAppTexture *hold = to == _n && from != to && !show ? [self toHold] : nil;
    if (from == to && !show) {
        if (to == _n) [self unshown];
        return;
    }
    const int locked = show && show->_canvas && app_canvas_lock(show); /* until the surface says where the frame is */
    _whole = !from && to == _n; /* else other work may come between its parts, and see or change the surface */
    [self copyIn:1];
    const int why = !later ? 1 : show ? 2 : ![self mayComeLater] ? 3 : 0;
    const struct ma_begin begin = {{MA_BEGIN, sizeof begin}, _copied ? 0 : _commitNo, _waited, !why, (uint32_t)why};
    const struct ma_cmd end = {MA_END, sizeof end};
    _waited = 0;
    char err[400];
    const struct ma_show shows = {{MA_SHOW, sizeof shows}, show ? show->_id : hold ? hold->_id : 0, hold ? MA_SHOW_HOLD : show && show->_surface ? MA_SHOW_KEEP : MA_SHOW_NOW};
    const size_t more = show || hold ? sizeof shows : 0;
    uint8_t *b = malloc(to - from + more + sizeof begin + 8);
    uint8_t *at = b + sizeof begin;
    memcpy(b, &begin, sizeof begin);
    memcpy(at, _b + from, to - from);
    memcpy(at + (to - from), &shows, more);
    memcpy(at + (to - from) + more, &end, 8);
    struct ma_shown shown = {0, 0, 0};
    int rc = app_run_later(b, to - from + more + sizeof begin + 8, err, sizeof err, more ? &shown : NULL, more ? sizeof shown : 0, later);
    _held = !rc && shown.how & MA_SHOWN_KEEPS ? hold : nil;
    if (rc > 0 && hold) app_show(hold, MA_SHOW_BACK); /* something was refused: as without it */
    _shown = shown.how & MA_SHOWN ? show : nil;
    if (show) app_shown(show, &shown), __atomic_store_n(&show->_sent, !show->_canvas, __ATOMIC_RELEASE);
    /* the renderer is gone, or it refused a pass or could not write the texels back */
    char end_failed[24];
    snprintf(end_failed, sizeof end_failed, "command %d:", MA_END);
    _undrawn = rc < 0 || (rc && ravyn_has_prefix(err, end_failed)) ? 2 : rc && ravyn_has_prefix(err, "pass:");
    if (!later || !*later) [self copyIn:0];
    if (show && show->_canvas) {
        app_canvas_shown(show);
        app_canvas_unlock(show, locked);
    } else if (!show && to == _n) [self unshown];
    free(b);
    if (rc && !_error) _error = [app_failed(err) retain];
}
- (void)schedule {
    for (unsigned i = 0; i < _nacts; i++) if (_acts[i].kind == 2) [_acts[i].event raise:_acts[i].value until:_until];
    _start = app_now();
    __atomic_store_n(&_status, 3, __ATOMIC_RELEASE);
    if (_shows) _shows = 0, __atomic_sub_fetch(&_queue->_shows, 1, __ATOMIC_ACQ_REL);
    os_unfair_lock_lock(&_handlers);
    const int none = !_scheduled.n;
    if (none) _scheduled.ran = 1;
    os_unfair_lock_unlock(&_handlers);
    if (none) return;
    __atomic_add_fetch(&_queue->_telling, 1, __ATOMIC_ACQ_REL);
    /* not here: a handler may wait for what this queue does next */
    dispatch_async(_queue->_hear, ^{
        _queue->_on[3] = pthread_self();
        app_tell(self, &_scheduled);
        __atomic_sub_fetch(&_queue->_telling, 1, __ATOMIC_ACQ_REL);
        _queue->_on[3] = 0;
    });
}
/* the results behind the events that the first n of _acts wait for: whoever hears of this command buffer may count on them */
- (void)settle:(unsigned)n {
    for (const struct app_act *a = _acts; a < _acts + n; a++) {
        int left = a->kind ? 0 : 500; /* 10 s. If the app sets the event back meanwhile, they had come */
        while (left && ![a->event wait:a->value ms:20] && [a->event waitSent:a->value ms:0])
            if (!--left) app_log("app: gave up waiting for the results behind an event");
    }
}
/* from _work, after the first n of _acts: Metal calls a queue's scheduled handlers in order, and an earlier command buffer's may
 * come only with its results. The queue's work doesn't wait for that */
- (void)scheduleAfter:(unsigned)n {
    const int early = _early;
    if (!early && !__atomic_load_n(&_queue->_coming, __ATOMIC_ACQUIRE)) {
        [self schedule];
        return;
    }
    __atomic_add_fetch(&_queue->_coming, 1, __ATOMIC_ACQ_REL);
    dispatch_async(_queue->_back, ^{
        _queue->_on[2] = pthread_self();
        if (early) [self settle:n];
        [self schedule];
        _queue->_on[2] = 0;
        __atomic_sub_fetch(&_queue->_coming, 1, __ATOMIC_ACQ_REL);
    });
}
/* Other command buffers need not wait for an event's results to come back, except in a surface that both use */
- (BOOL)reach:(const struct app_act *)a ms:(uint64_t)ms {
    if (![a->event waitSent:a->value ms:ms]) return NO;
    if (ma_order_shared(&_order)) return [a->event wait:a->value ms:ms];
    if (![a->event wait:a->value ms:0]) _early = 1;
    return YES;
}
/* until nothing of its queue is on its way any more */
- (void)drain {
    dispatch_sync(_queue->_back, ^{ });
    if (__atomic_load_n(&_queue->_outs, __ATOMIC_ACQUIRE)) dispatch_sync(_queue->_out, ^{ });
}
- (void)execute {
    _thread = _queue->_on[0] = pthread_self();
    _until = _commitNo;
    app_until(&_until, _queue->_until);
    _waited = _queue->_waited; /* what one without commands of its own waited for */
    app_hook_present();
    /* An app may present its drawable itself once this is scheduled. Metal's window server then waits for the GPU;
     * ours reads the surface at once, so the pixels have to be there first */
    int late = 0;
    /* its surfaces, listed at commit. A canvas's readers wait for it (malum_pending.h), and ANGLE, which waits until this is
     * scheduled, goes on with the next frame */
    for (unsigned i = 0; i < _order.n && !late && !_ofCanvas; i++) late = _uses[i].surface && _uses[i].wrote;
    int first = _nacts && !_acts[0].kind && !_acts[0].at; /* Metal schedules it once what it starts with waiting for has come */
    if (!late && !first) [self scheduleAfter:0];
    if (!ma_order_wait(&_order)) app_log("app: gave up waiting for another queue's work on a surface");
    /* what an earlier command buffer of this queue waited for, this one may count on: another queue's picture in its surface, too */
    if (__atomic_load_n(&_queue->_coming, __ATOMIC_ACQUIRE) && (ma_order_behind(&_order) ||
        (__atomic_load_n(&_queue->_ahead, __ATOMIC_ACQUIRE) && ma_order_shared(&_order)))) [self drain];
    size_t at = 0;
    unsigned last = _nacts; /* the signals after all of its work, which wait for the results */
    while (last && _acts[last - 1].kind && _acts[last - 1].at == _n) last--;
    for (unsigned i = 0; i < last; i++) {
        if (_acts[i].at > at && !_ran) _ran = app_now();
        [self runFrom:at to:_acts[i].at later:NULL];
        at = _acts[i].at;
        if (_acts[i].kind == 2) continue;
        if (_acts[i].kind) {
            /* it also says that the queue's earlier command buffers, and what this one waited for, are done */
            if (__atomic_load_n(&_queue->_coming, __ATOMIC_ACQUIRE)) [self drain];
            if (_early) [self settle:i];
            [_acts[i].event raise:_acts[i].value until:_until];
        } else {
            /* another queue's work may have to signal it, and must not wait for what this queue does after it */
            int stall = ![self reach:&_acts[i] ms:20];
            if (stall) {
                [self drain]; /* others stop waiting for this queue: nothing of it may still be on its way */
                ma_order_stall(&_queue->_stalled, 1);
            }
            /* the app may signal it only once this is scheduled */
            if ((late || first) && ![self reach:&_acts[i] ms:500]) late = first = 0, [self scheduleAfter:i];
            if (![self reach:&_acts[i] ms:10000]) app_log("app: gave up waiting for an event");
            if (stall) {
                ma_order_stall(&_queue->_stalled, -1);
                if (!ma_order_wait(&_order)) app_log("app: gave up waiting for another queue's work on a surface");
            }
            /* a signal from a command buffer committed before this one brings nothing new from the app */
            const uint32_t until = __atomic_load_n(&_acts[i].event->_until, __ATOMIC_ACQUIRE);
            _waited |= !_commitNo || (int32_t)(until - _commitNo) > 0;
            app_until(&_until, until);
            if (first && !late && (i + 1 == _nacts || _acts[i + 1].kind || _acts[i + 1].at)) first = 0, [self scheduleAfter:i + 1];
        }
    }
    if (_n > at && !_ran) _ran = app_now();
    uint32_t later = 0;
    [self runFrom:at to:_n later:&later];
    _queue->_until = _until, _queue->_waited = _waited;
    if (!later && !__atomic_load_n(&_queue->_coming, __ATOMIC_ACQUIRE) && !_early) {
        [self finish:0 from:last schedule:late];
        _queue->_on[0] = 0;
        return;
    }
    _queue->_on[0] = 0;
    for (unsigned i = last; i < _nacts; i++)
        if (_acts[i].kind == 1) [_acts[i].event send:_acts[i].value until:_until];
    _thread = 0; /* before another thread sets it: a block of the app's may run on this one next, and wait */
    const uint32_t early = _early != 0;
    __atomic_add_fetch(&_queue->_ahead, early, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&_queue->_coming, 1, __ATOMIC_ACQ_REL);
    dispatch_async(_queue->_back, ^{
        MalumAppQueue *q = _queue;
        q->_on[2] = pthread_self();
        [self finish:later from:last schedule:late];
        q->_on[2] = 0;
        __atomic_sub_fetch(&q->_ahead, early, __ATOMIC_ACQ_REL);
        __atomic_sub_fetch(&q->_coming, 1, __ATOMIC_ACQ_REL);
    });
}
/* its results are in the renderer, or come with that number: what the app sees of it, from the first of _acts that is left */
- (void)finish:(uint32_t)later from:(unsigned)first schedule:(int)late {
    char err[400];
    _thread = pthread_self();
    if (later) {
        if (app_came(later, err, sizeof err)) {
            _undrawn = 2;
            if (!_error) _error = [app_failed(err) retain];
        }
        [self copyIn:0];
    }
    if (_early) [self settle:_nacts];
    for (unsigned i = first; i < _nacts; i++)
        if (_acts[i].kind == 1) [_acts[i].event raise:_acts[i].value until:_until];
    if (_pends) [self pending:-1];
    const int held = _held != nil; /* not to be read again once it is sent out */
    if (!held) ma_order_done(&_order); /* before the app hears of it, or presents */
    if (late) [self schedule];
    /* Metal presents once the scheduled handlers have returned, its own and the earlier ones', and calls the completed ones then */
    if (_npresent && !held && __atomic_load_n(&_queue->_outs, __ATOMIC_ACQUIRE)) dispatch_sync(_queue->_out, ^{ }); /* the earlier frames */
    const int behind = __atomic_load_n(&_queue->_telling, __ATOMIC_ACQUIRE);
    if (behind) __atomic_add_fetch(&_queue->_telling, 1, __ATOMIC_ACQ_REL);
    for (int i = 0; i < _npresent && !behind && !held; i++) [_present[i] present];
    _end = app_now();
    if (!_ran) _ran = _end; /* an empty one takes no time */
    __atomic_store_n(&_status, _error ? 5 : 4, __ATOMIC_RELEASE);
    if (!held) [self busy:-1];
    if (_slot) _slot = 0, [_queue close];
    _thread = 0; /* as in -execute */
    if (held) __atomic_add_fetch(&_queue->_coming, 1, __ATOMIC_ACQ_REL), __atomic_add_fetch(&_queue->_outs, 1, __ATOMIC_ACQ_REL);
    if (!behind) {
        [self complete];
        if (held) [self sendOut];
        return;
    }
    dispatch_async(_queue->_hear, ^{
        _queue->_on[3] = pthread_self();
        for (int i = 0; i < _npresent && !held; i++) [_present[i] present];
        [self complete];
        __atomic_sub_fetch(&_queue->_telling, 1, __ATOMIC_ACQ_REL);
        _queue->_on[3] = 0;
    });
    if (held) [self sendOut];
}
/* the app has heard of it: now its picture, which other work may wait for, and the present */
- (void)sendOut {
    dispatch_async(_queue->_out, ^{
        MalumAppQueue *q = _queue;
        [self bring];
        ma_order_done(&_order);
        [self busy:-1];
        __atomic_add_fetch(&q->_telling, 1, __ATOMIC_ACQ_REL);
        dispatch_async(q->_hear, ^{
            q->_on[3] = pthread_self();
            for (int i = 0; i < _npresent; i++) [_present[i] present];
            __atomic_sub_fetch(&q->_telling, 1, __ATOMIC_ACQ_REL);
            q->_on[3] = 0;
            dispatch_async(q->_tell, ^{ [self end]; });
        });
        __atomic_sub_fetch(&q->_outs, 1, __ATOMIC_ACQ_REL);
        __atomic_sub_fetch(&q->_coming, 1, __ATOMIC_ACQ_REL);
    });
}
- (void)end {
    [self letGo];
    __atomic_store_n(&_done, 1, __ATOMIC_RELEASE);
    os_sync_wake_by_address_all(&_done, 4, 0);
}
- (void)complete {
    const int held = _held != nil;
    dispatch_async(_queue->_tell, ^{
        _queue->_on[1] = pthread_self();
        app_tell(self, &_completed);
        _queue->_on[1] = 0;
        if (!held) [self end];
    });
}
- (void)enqueue {
    os_unfair_lock_lock(&_queue->_commit);
    if (!_status) _status = 1, [self lineUp];
    os_unfair_lock_unlock(&_queue->_commit);
}
- (void)busy:(int)by {
    for (unsigned i = 0; i < _nrefs; i++) {
        if (![_refs[i] respondsToSelector:@selector(iosurfacePlane)]) continue;
        uint32_t *busy = &[(MalumAppTexture *)_refs[i] root]->_busy;
        if (!__atomic_add_fetch(busy, (uint32_t)by, __ATOMIC_ACQ_REL)) os_sync_wake_by_address_all(busy, 4, 0);
    }
}
/* the IOSurfaces it uses, and memory of the app's own, which may be a surface's, into _uses: the surfaces first */
- (unsigned)surfaces {
    unsigned n = 0, first = 0, room = 0;
    for (unsigned i = 0; i < _nrefs; i++) {
        MalumAppObject *o = _refs[i];
        MalumAppBuffer *b = nil;
        void *s = NULL;
        if ([o respondsToSelector:@selector(iosurfacePlane)]) s = ((MalumAppTexture *)o)->_surface, b = ((MalumAppTexture *)o)->_buffer;
        else if ([o respondsToSelector:@selector(gpuAddress)]) b = (MalumAppBuffer *)o;
        if (!s && b) s = b->_surface;
        if (!s && !(b && b->_user)) continue;
        if (n == room) _uses = realloc(_uses, (room = room * 2 + 4) * sizeof *_uses);
        if (s) {
            _uses[n++] = _uses[first];
            _uses[first++] = (struct ma_order_use){IOSurfaceGetID(s), _wrote[i] & 1, (uintptr_t)IOSurfaceGetBaseAddress(s), IOSurfaceGetAllocSize(s)};
        } else _uses[n++] = (struct ma_order_use){0, _wrote[i] & 1, (uintptr_t)b->_user, b->_len};
    }
    return n;
}
- (int)canvasOnly {
    if (!__atomic_load_n(&gCanvasMade, __ATOMIC_ACQUIRE) || !app_direct()) return 0;
    for (unsigned i = 0; i < _nrefs; i++) {
        if (!(_wrote[i] & 1) || ![_refs[i] respondsToSelector:@selector(iosurfacePlane)] || !((MalumAppTexture *)_refs[i])->_surface) continue;
        if (![(MalumAppTexture *)_refs[i] root]->_canvas) return _ofCanvas = 0;
        _ofCanvas = 1;
    }
    return _ofCanvas;
}
/* for the surfaces that it writes, malum_pending.h */
- (void)pending:(int)by {
    static struct malum_pendings all;
    static AppLock lock;
    static id key, us;
    os_unfair_lock_lock(&lock);
    if (!key) {
        const int32_t pid = getpid();
        us = [[objc_getClass("NSData") alloc] initWithBytes:&pid length:sizeof pid];
        key = [app_str(MALUM_PENDING_KEY) retain];
    }
    for (unsigned i = 0; i < _nrefs; i++) {
        if (!(_wrote[i] & 1) || ![_refs[i] respondsToSelector:@selector(iosurfacePlane)]) continue;
        void *s = ((MalumAppTexture *)_refs[i])->_surface;
        if (!s || !malum_pending_count(&all, IOSurfaceGetID(s), by)) continue;
        if (by < 0) IOSurfaceRemoveValue(s, key);
        else {
            IOSurfaceSetValue(s, key, us);
            if (!IOSurfaceLock(s, 0, NULL)) IOSurfaceUnlock(s, 0, NULL); /* a reader looks only at a surface that changed */
        }
    }
    os_unfair_lock_unlock(&lock);
}
/* with the queue's _commit held */
- (void)noteCanvas {
    for (unsigned i = _nrefs; i--;) {
        if (!(_wrote[i] & 1) || ![_refs[i] respondsToSelector:@selector(iosurfacePlane)]) continue;
        MalumAppTexture *t = [(MalumAppTexture *)_refs[i] root];
        if (!t->_canvas) continue;
        [t retain];
        [_queue->_canvas release];
        _queue->_canvas = t;
        return;
    }
}
- (void)commitAndHold { [self commit]; }
- (void)commit {
    __atomic_add_fetch(&gAppCommits, 1, __ATOMIC_ACQ_REL);
    if (_status >= 2) return;
    [self executeSynchronizationNotifications:2];
    _status = 2;
    if (gApp.ctl) _commitNo = __atomic_add_fetch(&gApp.ctl->commits, 1, __ATOMIC_ACQ_REL); /* after all that the app wrote for it */
    if (_queue->_off) _idle = 1;
    [self busy:1];
    _listed = [self surfaces];
    if (_listed && !_idle && ([self canvasOnly] || gOpenGL)) _pends = 1, [self pending:1];
    for (unsigned i = 0; i < _listed && !_shows && !_ofCanvas; i++) _shows = _uses[i].surface && _uses[i].wrote;
    if (_shows) __atomic_add_fetch(&_queue->_shows, 1, __ATOMIC_ACQ_REL);
    os_unfair_lock_lock(&_queue->_commit); /* listed in the order they run in */
    if (__atomic_load_n(&gCanvasMade, __ATOMIC_ACQUIRE)) [self noteCanvas];
    if (!_queue->_lined) [self start];
    else { /* behind one that was enqueued before it, or this one was enqueued itself */
        if (!_lines) [self lineUp];
        _ready = 1;
        [self retain];
        [self advance];
    }
    os_unfair_lock_unlock(&_queue->_commit);
}
/* these four with the queue's _commit held */
- (void)start {
    ma_order_add(&_order, &_queue->_stalled, _uses, _listed);
    dispatch_async(_queue->_work, ^{ [self execute]; });
}
- (void)lineUp {
    MalumAppQueue *q = _queue;
    if (q->_lined == q->_lineRoom) q->_line = realloc(q->_line, (q->_lineRoom = q->_lineRoom * 2 + 4) * sizeof *q->_line);
    q->_line[q->_lined++] = self;
    _lines = 1;
}
- (void)leave:(unsigned)i {
    MalumAppQueue *q = _queue;
    q->_line[i]->_lines = 0;
    for (q->_lined--; i < q->_lined; i++) q->_line[i] = q->_line[i + 1];
}
- (void)advance {
    MalumAppQueue *q = _queue;
    while (q->_lined && q->_line[0]->_ready) {
        MalumAppCommands *c = q->_line[0];
        [c leave:0];
        [c start];
        [c release];
    }
}
- (BOOL)commitAndWaitUntilSubmitted { [self commit]; return YES; }
- (BOOL)commitAndWaitUntilSubmittedWithDeadline:(uint64_t)t { (void)t; [self commit]; return YES; }
/* ANGLE asks before it hands over a canvas, whose readers wait for it (malum_pending.h): only if this or an earlier command buffer
 * writes another surface does anyone see the difference */
/* whether WebKit itself asks. ANGLE does so, too, whenever it turns to another page's context */
static int app_webkit_asks(void) {
    static struct { uintptr_t at; int is; } known[1024]; /* return addresses: 1 in a function of ANGLE's that programs call, 2 in this one */
    static AppLock lock;
    int is = 0;
    uintptr_t *frame = __builtin_frame_address(0);
    os_unfair_lock_lock(&lock);
    for (int depth = 0; depth < 16 && !is && frame; depth++) {
        const uintptr_t at = frame[1] & 0x7fffffffffff; /* without its signature */
        uintptr_t *const up = (uintptr_t *)frame[0];
        if (!at) break;
        const unsigned i = (unsigned)(at >> 2 ^ at >> 12) % 1024;
        if (known[i].at != at) { /* dladdr looks through all of a library's names */
            RavynDlInfo in = {0};
            const int named = dladdr((void *)at, &in) && in.dli_sname;
            known[i].at = at;
            known[i].is = !named ? 0 : app_within(in.dli_sname, "WaitUntilWorkScheduled") ? 2 : ravyn_has_prefix(in.dli_sname, "EGL_");
            if (known[i].is == 2) app_log("app: canvases that the page copies come back by %s", in.dli_sname);
        }
        is = known[i].is;
        if (up <= frame) break;
        frame = up;
    }
    os_unfair_lock_unlock(&lock);
    return is == 2;
}
- (void)waitUntilScheduled {
    MalumAppTexture *copy = nil;
    int copies = 0;
    if (__atomic_load_n(&gCanvasMade, __ATOMIC_ACQUIRE) && app_webkit_asks()) {
        os_unfair_lock_lock(&_queue->_commit);
        copies = !_queue->_told || _excused == _queue->_tells; /* the second time, without anything new: the page copies what it shows */
        copy = _queue->_canvas;
        _queue->_canvas = nil, _queue->_asked = 1, _excused = _queue->_tells;
        os_unfair_lock_unlock(&_queue->_commit);
    }
    /* WebKit has an event tell it when a canvas for the page is done. Without one it is for the processor: a 2D canvas that the page
     * draws it into, a picture of it, a video. Its texels have to be in the surface */
    if (copies) {
        [self waitUntilCompleted];
        if (copy) app_canvas_back(copy->_surface);
        else app_canvases_back();
    }
    [copy release];
    while (__atomic_load_n(&_queue->_shows, __ATOMIC_ACQUIRE) && __atomic_load_n(&_status, __ATOMIC_ACQUIRE) == 2) os_sync_wait_on_address_with_timeout(&_status, 2, 4, 0, 32, 2000000);
}
- (void)waitUntilCompleted {
    if (_thread == pthread_self()) return; /* from a block of the app's that its own work called */
    if (_queue->_on[1] == pthread_self() || _queue->_on[3] == pthread_self()) { /* in a handler of its queue: _done comes only after that */
        for (uint32_t s; (s = __atomic_load_n(&_status, __ATOMIC_ACQUIRE)) < 4;) os_sync_wait_on_address_with_timeout(&_status, s, 4, 0, 32, 2000000);
        return;
    }
    while (!__atomic_load_n(&_done, __ATOMIC_ACQUIRE)) os_sync_wait_on_address_with_timeout(&_done, 0, 4, 0, 32, 500000000);
}
- (NSUInteger)status { return __atomic_load_n(&_status, __ATOMIC_ACQUIRE); }
- (NSError *)error { return _error; }
- (id)commandQueue { return _queue; }
- (BOOL)retainedReferences { return !_loose; }
- (NSUInteger)errorOptions { return _errorOptions; }
- (void)setErrorOptions:(NSUInteger)o { _errorOptions = o; }
- (id)userDictionary { if (!_dict) _dict = [[objc_getClass("NSMutableDictionary") dictionary] retain]; return _dict; }
- (id)logs { return nil; }
- (double)kernelStartTime { return _start; }
- (double)kernelEndTime { return _start; }
- (double)GPUStartTime { return _end ? _ran : 0; }
- (double)GPUEndTime { return _end; }
- (NSUInteger)protectionOptions { return 0; }
- (void)setProtectionOptions:(NSUInteger)o { (void)o; }
- (void)setResponsibleProcess:(int)p { (void)p; }
- (void)pushDebugGroup:(id)s { (void)s; }
- (void)popDebugGroup { }
- (void)useResidencySet:(id)r { (void)r; }
- (void)useResidencySets:(const id *)r count:(NSUInteger)c { (void)r; (void)c; }
@end

@implementation MalumAppQueue
- (const char *)protocols { return "MTLCommandQueue"; }
- (void)dealloc { [_canvas release]; [_work release]; [_back release]; [_out release]; [_hear release]; [_tell release]; free(_line); [super dealloc]; }
/* waits while as many as the queue may have are not finished; not in a handler, which would wait for itself */
- (void)open {
    void *const me = pthread_self();
    const int own = _on[0] == me || _on[1] == me || _on[2] == me || _on[3] == me;
    const uint32_t most = _max ? (uint32_t)_max : 64;
    const uint64_t end = clock_gettime_nsec_np(8) + 30000000000ull;
    uint32_t n = __atomic_load_n(&_open, __ATOMIC_ACQUIRE);
    for (;;) {
        const int late = own || clock_gettime_nsec_np(8) >= end;
        if (n < most || late) {
            if (n >= most && !own) app_log("app: gave up waiting for a command buffer's slot");
            if (__atomic_compare_exchange_n(&_open, &n, n + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
            continue;
        }
        os_sync_wait_on_address_with_timeout(&_open, n, 4, 0, 32, 100000000);
        n = __atomic_load_n(&_open, __ATOMIC_ACQUIRE);
    }
}
- (void)close {
    __atomic_sub_fetch(&_open, 1, __ATOMIC_ACQ_REL);
    os_sync_wake_by_address_all(&_open, 4, 0);
}
- (id)commandBuffer {
    [self open];
    MalumAppCommands *c = [[MalumAppCommands alloc] init];
    c->_device = _device;
    c->_queue = [self retain];
    c->_idle = _skip;
    c->_slot = 1;
    if (_asked) _asked = _told = 0; /* new work: what was told of is over */
    return [c autorelease];
}
- (id)commandBufferWithUnretainedReferences {
    MalumAppCommands *c = [self commandBuffer];
    c->_loose = 1;
    return c;
}
- (id)commandBufferWithDescriptor:(id)d {
    MalumAppCommands *c = [self commandBuffer];
    c->_loose = d && !app_b(d, "retainedReferences");
    c->_errorOptions = app_u(d, "errorOptions", 0);
    return c;
}
- (void)insertDebugCaptureBoundary { }
- (void)finish { /* every command buffer so far, with its handlers; not from one of them */
    if (_on[0] == pthread_self() || _on[1] == pthread_self() || _on[2] == pthread_self() || _on[3] == pthread_self()) return;
    dispatch_sync(_work, ^{ });
    dispatch_sync(_back, ^{ });
    dispatch_sync(_out, ^{ });
    dispatch_sync(_hear, ^{ });
    dispatch_sync(_tell, ^{ });
}
- (BOOL)executionEnabled { return !_off; }
- (void)setExecutionEnabled:(BOOL)on { _off = !on; }
- (BOOL)skipRender { return _skip ? YES : NO; }
- (void)setSkipRender:(BOOL)on { _skip = on; }
- (NSUInteger)maxCommandBufferCount { return _max; }
- (void)addResidencySet:(id)r { (void)r; }
- (void)addResidencySets:(const id *)r count:(NSUInteger)c { (void)r; (void)c; }
- (void)removeResidencySet:(id)r { (void)r; }
- (void)removeResidencySets:(const id *)r count:(NSUInteger)c { (void)r; (void)c; }
- (BOOL)setGPUPriority:(NSUInteger)p { _priority = p; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)p offset:(unsigned short)o { (void)o; return [self setGPUPriority:p]; }
- (NSUInteger)getGPUPriority { return _priority; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p { _behind = p; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p offset:(unsigned short)o { (void)o; return [self setBackgroundGPUPriority:p]; }
- (NSUInteger)getBackgroundGPUPriority { return _behind; }
- (void)setSubmissionQueue:(id)q { (void)q; }
- (void)setCompletionQueue:(id)q { (void)q; }
@end

/* ---- pipelines ---- */
#include "malum_app_gl.h"
#include "malum_app_window.h"
#include "malum_app_reflect.h"
#include "malum_app_vm.h"
/* what two MTLLinkedFunctions hold, a render pipeline's for its vertex and its fragment stage */
static id app_linked(id linked, id linked2) {
    static const char *const lists[] = {"functions", "privateFunctions", "binaryFunctions"};
    id all = [objc_getClass("NSMutableArray") array], sets[2] = {linked, linked2};
    for (int k = 0; k < 6; k++) {
        id list = sets[k / 3] ? app_o(sets[k / 3], lists[k % 3]) : nil;
        for (NSUInteger i = 0; i < [list count]; i++)
            if (k % 3 < 2 || [app_air([list objectAtIndex:i]) length]) [all addObject:[list objectAtIndex:i]];
    }
    return all;
}
static uint32_t app_depth(id d, const char *first) {
    const NSUInteger a = app_u(d, first, 1), b = app_u(d, "maxFragmentCallStackDepth", 1);
    return (uint32_t)(a > b ? a : b) | (app_b(d, "supportIndirectCommandBuffers") ? MA_COMMANDS : 0);
}
/* a pipeline request: head, the stages' code, then the linked functions' */
static uint8_t *app_code(const void *head, size_t headlen, size_t codeAt, id vs, id fs, id linked, size_t *len, char *err, size_t n) {
    id fn[2] = {vs, fs}, bc[2] = {nil, nil};
    struct ma_code c;
    memset(&c, 0, sizeof c);
    c.depth = ((const struct ma_code *)((const uint8_t *)head + codeAt))->depth;
    for (int i = 0; i < 2; i++) {
        if (!fn[i]) continue;
        bc[i] = app_air(fn[i]);
        const char *name = [[fn[i] name] UTF8String];
        if (!bc[i] || ![bc[i] length]) return snprintf(err, n, "%s has no AIR", name ? name : "a function"), NULL;
        snprintf(i ? c.fs : c.vs, 128, "%s", name ? name : "");
    }
    c.vs_len = bc[0] ? (uint32_t)[bc[0] length] : 0;
    c.fs_len = bc[1] ? (uint32_t)[bc[1] length] : 0;
    size_t room = headlen + c.vs_len + c.fs_len + 8, at = headlen;
    uint8_t *b = malloc(room);
    memcpy(b, head, headlen);
    for (int i = 0; i < 2; i++)
        if (bc[i]) {
            memcpy(b + at, [bc[i] bytes], [bc[i] length]);
            at += [bc[i] length];
        }
    for (NSUInteger i = 0; i < [linked count]; i++) {
        id f = [linked objectAtIndex:i], code = app_air(f);
        if (app_b(f, "needsFunctionConstantValues")) { /* made by its name alone */
            snprintf(err, n, "linked function %s has constants without values", [[f name] UTF8String]);
            free(b);
            return NULL;
        }
        if (![code length]) {
            snprintf(err, n, "linked function %s (%s) has no AIR", [[f name] UTF8String], object_getClassName(f));
            free(b);
            return NULL;
        }
        struct ma_linked l = {(uint32_t)[code length], 0, {0}};
        snprintf(l.name, sizeof l.name, "%s", [[f name] UTF8String]);
        size_t to = headlen + ((at - headlen + 7) & ~7ul), need = to + sizeof l + l.len + 8;
        if (need > room) b = realloc(b, room = need * 2);
        memset(b + at, 0, to - at);
        memcpy(b + to, &l, sizeof l);
        memcpy(b + to + sizeof l, [code bytes], l.len);
        at = to + sizeof l + l.len;
        c.linked++;
    }
    memcpy(b + codeAt, &c, sizeof c);
    ((struct ma_cmd *)b)->len = (uint32_t)at;
    *len = at;
    return b;
}
/* while a descriptor's pipeline is only hashed, not made (app_key_of): where the hash goes, and the thread that asked */
static struct { AppLock lock; void *thread; uint64_t *to; } app_key;
static id app_pipeline(MalumAppDevice *dev, void *head, size_t headlen, size_t codeAt, uint32_t *idp, id vs, id fs, id linked, id linked2,
                       id label, NSUInteger most, int render, NSError **error) {
    char err[700];
    struct ma_pipe_info info[2] = {{0}};
    size_t len = 0;
    if (error) *error = nil;
    MalumAppPipeline *p = [[MalumAppPipeline alloc] init];
    p->_device = dev;
    p->_render = render;
    p->_most = most;
    p->_label = [label copy];
    *idp = p->_id = app_id();
    p->_linked = [app_linked(linked, linked2) retain];
    uint8_t *b = app_code(head, headlen, codeAt, vs, fs, p->_linked, &len, err, sizeof err);
    const int hashed = app_key.to && app_key.thread == pthread_self();
    if (hashed && b) {
        uint64_t h = 0xcbf29ce484222325ull;
        memset(b + ((uint8_t *)idp - (uint8_t *)head), 0, sizeof *idp);
        for (size_t i = 0; i < len; i++) h = (h ^ b[i]) * 0x100000001b3ull;
        *app_key.to = h ? h : 1;
        free(b);
        [p release];
        return nil;
    }
    int rc = b ? app_run(b, (len + 7) & ~7ul, err, sizeof err, info, ma_pipe_reply(((const struct ma_cmd *)head)->type)) : 1;
    free(b);
    p->_info = info[0];
    p->_mesh = info[1];
    if (!rc && (most > 1024 || (most && info[0].stated && info[0].stated != most))) {
        snprintf(err, sizeof err, "at most %lu threads in a threadgroup, and the function says %u", most, info[0].stated ? info[0].stated : 1024);
        rc = 1;
    }
    if (!rc) return p;
    app_log("app: no pipeline: %s", err);
    if (error) *error = app_error("MTLLibraryErrorDomain", 3 /* MTLLibraryErrorCompileFailure */, err);
    [p release];
    return nil;
}

/* the hash of the request that makes a descriptor's pipeline; kind: compute, render, tile, mesh. 0 when it can't be made */
static uint64_t app_key_of(id dev, id d, int kind, NSError **e) {
    uint64_t k = 0;
    os_unfair_lock_lock(&app_key.lock);
    app_key.thread = pthread_self();
    app_key.to = &k;
    if (kind == 0) [dev newComputePipelineStateWithDescriptor:d error:e];
    else if (kind == 1) [dev newRenderPipelineStateWithDescriptor:d error:e];
    else if (kind == 2) [dev newRenderPipelineStateWithTileDescriptor:d options:0 reflection:NULL error:e];
    else [dev newRenderPipelineStateWithMeshDescriptor:d error:e];
    app_key.to = NULL;
    os_unfair_lock_unlock(&app_key.lock);
    return k;
}
/* A binary archive holds no code, only which pipelines were added to it, each as a hash of the request that would make it: enough
 * for MTLPipelineOptionFailOnBinaryArchiveMiss. (Metal's own archives assert that they know the GPU) */
#define APP_ARCHIVE_MAGIC 0x6b6e696c6c616677ull
@interface MalumAppArchive : MalumAppObject { @public id _keys; AppLock _lock; } @end
@implementation MalumAppArchive
- (const char *)protocols { return "MTLBinaryArchive"; }
- (void)dealloc { [_keys release]; [super dealloc]; }
- (BOOL)holds:(uint64_t)k {
    const uint64_t *v = [_keys bytes];
    for (NSUInteger i = 0; i < [_keys length] / 8; i++)
        if (v[i] == k) return YES;
    return NO;
}
/* k: of what was being added, 0 when it can't be */
- (BOOL)add:(uint64_t)k error:(NSError **)e {
    if (k) {
        os_unfair_lock_lock(&_lock);
        if (![self holds:k]) [_keys appendBytes:&k length:8];
        os_unfair_lock_unlock(&_lock);
        if (e) *e = nil;
    }
    return k != 0;
}
- (BOOL)addComputePipelineFunctionsWithDescriptor:(id)d error:(NSError **)e { return [self add:app_key_of(_device, d, 0, e) error:e]; }
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(id)d error:(NSError **)e { return [self add:app_key_of(_device, d, 1, e) error:e]; }
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(id)d error:(NSError **)e { return [self add:app_key_of(_device, d, 2, e) error:e]; }
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(id)d error:(NSError **)e { return [self add:app_key_of(_device, d, 3, e) error:e]; }
- (BOOL)addFunctionWithDescriptor:(id)d library:(id)l error:(NSError **)e { (void)d; (void)l; if (e) *e = nil; return YES; }
- (BOOL)serializeToURL:(id)u error:(NSError **)e {
    const uint64_t magic = APP_ARCHIVE_MAGIC;
    id file = [objc_getClass("NSMutableData") dataWithBytes:&magic length:8];
    if (e) *e = nil;
    if (![_keys length]) {
        if (e) *e = app_error("MTLBinaryArchiveDomain", 3, "nothing was added to the archive");
        return NO;
    }
    [file appendData:_keys];
    if ([file writeToURL:u atomically:YES]) return YES;
    if (e) *e = app_error("MTLBinaryArchiveDomain", 1, "the archive can't be written there");
    return NO;
}
/* what an archive or a Metal library in a file adds: nothing, for one that isn't ours. NO for another file, or none */
- (BOOL)read:(id)u {
    id file = [objc_getClass("NSData") dataWithContentsOfURL:u];
    const NSUInteger n = [file length];
    uint64_t magic = 0;
    if (n < 8) return NO;
    memcpy(&magic, [file bytes], 8);
    if (magic == APP_ARCHIVE_MAGIC) {
        [_keys appendBytes:(const uint8_t *)[file bytes] + 8 length:(n - 8) & ~7ul];
        return YES;
    }
    const uint32_t kind = (uint32_t)magic;
    return !memcmp(&magic, "MTLB", 4) || kind == 0xbebafecau || kind == 0xbfbafecau || kind == 0xfeedfacfu || kind == 0xcbfebabeu;
}
@end
/* MTLPipelineOptionFailOnBinaryArchiveMiss: false when the descriptor lists archives, and none has the pipeline */
static BOOL app_archived(MalumAppDevice *dev, id d, int kind, NSUInteger options, NSError **e) {
    id all = options & 4 ? app_o(d, "binaryArchives") : nil;
    if (![all count]) return YES;
    const uint64_t k = app_key_of(dev, d, kind, e);
    for (NSUInteger i = 0; k && i < [all count]; i++)
        if ([[all objectAtIndex:i] holds:k]) return YES;
    if (e) *e = app_error("MTLBinaryArchiveDomain", 4, "the pipeline is in none of the binary archives");
    return NO;
}

/* what -[MTLFunction arguments] of a stitchable function asks the device's compiler */
@interface MalumAppCompiler : NSObject { @public id _device; } @end
@implementation MalumAppCompiler
RAVYN_RESOLVE_FALLBACK
- (id)device { return _device; }
- (uint64_t)compilerFlags { return 0; }
- (void)reflectionWithFunction:(id)fn options:(NSUInteger)opts sync:(BOOL)sync completionHandler:(id)handler {
    (void)sync;
    char err[500] = "only stitchable functions have reflection here";
    id bc = app_o(fn, "bitcodeData"), data = nil;
    const char *name = [[fn name] UTF8String];
    if (opts & 0x20000000u && [bc length]) {
        struct ma_stitch *m = calloc(1, sizeof *m + [bc length] + 8);
        m->h = (struct ma_cmd){MA_STITCH, (uint32_t)(sizeof *m + [bc length])};
        m->code_len = (uint32_t)[bc length];
        snprintf(m->name, sizeof m->name, "%s", name ? name : "");
        memcpy(m + 1, [bc bytes], m->code_len);
        uint8_t *rec = malloc(1u << 20);
        memset(rec, 0, 1u << 20);
        os_unfair_lock_lock(&gApp.lock);
        size_t n = 0;
        if (!app_request((const uint8_t *)m, (m->h.len + 7u) & ~7u)) {
            if (gApp.ctl->status) snprintf(err, sizeof err, "%s", gApp.ctl->err);
            else if ((n = gApp.ctl->out_len) <= 1u << 20) memcpy(rec, gApp.data, n);
        } else snprintf(err, sizeof err, "the renderer is gone");
        os_unfair_lock_unlock(&gApp.lock);
        if (n && n <= 1u << 20) data = dispatch_data_create(rec, n, nil, nil);
        free(rec);
        free(m);
    }
    if (!data) app_log("app: reflection of %s (options %lx): %s", name ? name : "?", opts, err);
    if (handler) ((void (^)(NSUInteger, id, id))handler)(data ? 0 : 1, data, data ? nil : app_str(err));
    [data release];
}
@end

/* ---- argument buffers ---- */
@interface MalumAppArguments : MalumAppObject {
@public
    NSUInteger _length, _align;
    MalumAppStructType *_type; /* what is in it; nil for a set that the function never reads */
    MalumAppBuffer *_into;
    NSUInteger _at;
    uint8_t _none[256];
}
@end
static id app_encoder(MalumAppDevice *dev, MalumAppStructType *type);
@implementation MalumAppArguments
- (const char *)protocols { return "MTLArgumentEncoder"; }
- (void)dealloc { [_into release]; [_type release]; [super dealloc]; }
- (NSUInteger)encodedLength { return _length; }
- (NSUInteger)alignment { return _align; }
- (void)setArgumentBuffer:(id)b offset:(NSUInteger)o {
    [b retain];
    [_into release];
    _into = b;
    if ([b respondsToSelector:@selector(map)]) [b map];
    _at = o;
}
- (void)setArgumentBuffer:(id)b startOffset:(NSUInteger)o arrayElement:(NSUInteger)i {
    [self setArgumentBuffer:b offset:o + i * _length];
}
/* the bytes of the member at an index, and its type; NULL when our reflection has none there */
- (uint8_t *)member:(NSUInteger)i node:(struct ma_node *)n type:(id *)type {
    NSUInteger at = 0;
    if (!_into || !app_reflect_find(_type, i, n, type, &at) || _at + at + (n->size > 8 ? n->size : 8) > _into->_len) return NULL;
    return (_into->_user ? (uint8_t *)_into->_user : _into->_mem) + _at + at;
}
/* As for Metal, an encoded member is the gpuAddress or gpuResourceID in the buffer's bytes: they change at once, whatever is
 * still running. The app keeps what it encodes alive, and says what it uses (MA_USE) */
- (void)put:(MalumAppObject *)o kind:(uint32_t)kind offset:(NSUInteger)off at:(NSUInteger)i {
    struct ma_node n = {0};
    id type = nil;
    if (!_into) return;
    uint8_t *to = [self member:i node:&n type:&type];
    const uint64_t v = !o ? 0 : kind ? o->_id : ((uint64_t)o->_id << 32) + off; /* acceleration structures too, which have no gpuAddress */
    if (to) memcpy(to, &v, sizeof v);
    struct ma_encode m = {{MA_ENCODE, sizeof m}, _into->_id, (uint32_t)i, kind, to || !o ? 0 : o->_id, _at, o ? off : 0};
    if (!to) app_setup(&m, sizeof m);
}
- (void)setBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self put:b kind:0 offset:o at:i]; }
- (void)setBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self put:b[i] kind:0 offset:o[i] at:r.location + i];
}
- (void)setAccelerationStructure:(id)a atIndex:(NSUInteger)i { [self put:a kind:0 offset:0 at:i]; }
- (void)setVisibleFunctionTable:(id)t atIndex:(NSUInteger)i { [self put:t kind:0 offset:0 at:i]; }
- (void)setVisibleFunctionTables:(const id *)t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self put:t[i] kind:0 offset:0 at:r.location + i];
}
- (void)setIntersectionFunctionTable:(id)t atIndex:(NSUInteger)i { [self put:t kind:0 offset:0 at:i]; }
- (void)setIntersectionFunctionTables:(const id *)t withRange:(NSRange)r { [self setVisibleFunctionTables:t withRange:r]; }
- (void)setTexture:(id)t atIndex:(NSUInteger)i { [self put:t kind:1 offset:0 at:i]; }
- (void)setTextures:(const id *)t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self put:t[i] kind:1 offset:0 at:r.location + i];
}
- (void)setSamplerState:(id)s atIndex:(NSUInteger)i { [self put:s kind:2 offset:0 at:i]; }
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self put:s[i] kind:2 offset:0 at:r.location + i];
}
- (void)setIndirectCommandBuffer:(id)c atIndex:(NSUInteger)i { [self put:c kind:0 offset:0 at:i]; }
- (void)setIndirectCommandBuffers:(const id *)c withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self put:c[i] kind:0 offset:0 at:r.location + i];
}
/* a pipeline state is its ID: a shader only hands it on to a command */
- (void)setPipeline:(MalumAppPipeline *)p atIndex:(NSUInteger)i {
    struct ma_node n = {0};
    id type = nil;
    const uint64_t v = p ? p->_id : 0;
    uint8_t *to = [self member:i node:&n type:&type];
    if (to) memcpy(to, &v, sizeof v);
    else app_log("app: no pipeline state at index %lu of an argument buffer", i);
}
- (void)setRenderPipelineState:(id)p atIndex:(NSUInteger)i { [self setPipeline:p atIndex:i]; }
- (void)setComputePipelineState:(id)p atIndex:(NSUInteger)i { [self setPipeline:p atIndex:i]; }
- (void)setRenderPipelineStates:(const id *)p withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setPipeline:p[i] atIndex:r.location + i];
}
- (void)setComputePipelineStates:(const id *)p withRange:(NSRange)r { [self setRenderPipelineStates:p withRange:r]; }
- (void *)constantDataAtIndex:(NSUInteger)i {
    struct ma_node n = {0};
    id type = nil;
    uint8_t *to = [_into contents] ? [self member:i node:&n type:&type] : NULL;
    if (to) return to;
    app_log("app: no constant data at index %lu of an argument buffer", i);
    return _none;
}
- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)i {
    struct ma_node n = {0};
    id type = nil;
    NSUInteger at = 0;
    if (app_reflect_find(_type, i, &n, &type, &at) && n.type == APP_DATA_POINTER) return app_encoder(_device, [type elementStructType]);
    app_log("app: no argument buffer inside another at index %lu", i);
    return nil;
}
@end
/* the encoder of a struct type of our reflection */
static id app_encoder(MalumAppDevice *dev, MalumAppStructType *type) {
    MalumAppArguments *a = [[MalumAppArguments alloc] init];
    a->_device = dev;
    a->_type = [type retain];
    a->_length = type ? type->_t.size : 8;
    a->_align = type && type->_t.align ? type->_t.align : 8;
    return a;
}
static id app_arguments(MalumAppDevice *dev, id fn, NSUInteger index) {
    id all = app_bindings(dev, fn, nil);
    if (!all) return nil;
    for (NSUInteger k = 0; k < [all count]; k++) {
        MalumAppBinding *b = [all objectAtIndex:k];
        if (!b->_t.kind && b->_t.index == index) return app_encoder(dev, [b bufferStructType]);
    }
    return app_encoder(dev, nil);
}
/* bytes and alignment of a value of an MTLDataType; 0 for what isn't one */
static uint32_t app_data_size(NSUInteger type, uint32_t *align) {
    static const struct { uint8_t first, bytes; } kinds[] = {{3, 4}, {16, 2}, {29, 4}, {33, 4}, {37, 2}, {41, 2},
                                                             {45, 1}, {49, 1}, {53, 1}, {81, 8}, {85, 8}, {121, 2}};
    for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++) {
        NSUInteger n = type - kinds[i].first + 1; /* 1 to 4 of them */
        if (type >= kinds[i].first && n <= 4) return *align = kinds[i].bytes * (n == 3 ? 4 : (uint32_t)n);
    }
    int half = type >= 20 && type <= 28;
    if (!half && (type < 7 || type > 15)) return 0;
    NSUInteger m = type - (half ? 20 : 7), rows = m % 3 + 2; /* a matrix: columns of vectors */
    *align = (half ? 2 : 4) * (rows == 3 ? 4 : (uint32_t)rows);
    return *align * (uint32_t)(m / 3 + 2);
}
/* An encoder for a list of MTLArgumentDescriptor: the members in the order of their indices, each at the next place that
 * is aligned for it, resources eight bytes each. Metal's own version asks the device for private objects (VFX calls it) */
static id app_described(MalumAppDevice *dev, id list) {
    MalumAppStructType *type = [[MalumAppStructType alloc] init];
    id members = [objc_getClass("NSMutableArray") array];
    uint32_t at = 0, most = 8;
    NSUInteger from = 0;
    for (NSUInteger left = [list count]; left; left--) {
        id d = nil;
        for (NSUInteger i = 0; i < [list count]; i++) {
            id x = [list objectAtIndex:i];
            if (app_u(x, "index", 0) >= from && (!d || app_u(x, "index", 0) < app_u(d, "index", 0))) d = x;
        }
        if (!d) break; /* an index given twice */
        MalumAppStructMember *m = [[MalumAppStructMember alloc] init];
        uint32_t align = 8, size = 0, block = (uint32_t)app_u(d, "constantBlockAlignment", 0);
        NSUInteger n = app_u(d, "arrayLength", 0);
        m->_t = (struct ma_node){.type = (uint32_t)app_u(d, "dataType", 0), .index = (uint32_t)app_u(d, "index", 0)};
        size = app_data_size(m->_t.type, &align);
        if (!size) size = align = 8;
        if (align > most) most = align; /* a block's own alignment doesn't count */
        if (block > align) align = block;
        at = (at + align - 1) & ~(align - 1);
        m->_t.offset = at;
        m->_t.size = size;
        m->_name = [app_str("") copy];
        if (n) {
            MalumAppArrayType *a = [[MalumAppArrayType alloc] init];
            a->_t = m->_t;
            a->_of = m->_t;
            a->_of.type = m->_t.type = APP_DATA_ARRAY;
            a->_of.count = (uint32_t)n;
            a->_of.stride = size;
            a->_of.index_stride = 1;
            m->_inner = a;
        }
        at += size * (uint32_t)(n ? n : 1);
        from = app_u(d, "index", 0) + 1;
        [members addObject:m];
        [m release];
    }
    type->_t = (struct ma_node){.type = APP_DATA_STRUCT, .size = (at + most - 1) & ~(most - 1), .align = most};
    type->_inner = [members copy];
    id e = app_encoder(dev, type);
    [type release];
    return e;
}
/* Functions are Apple's objects. Their own method asks the device's compiler for reflection in a format we don't write,
 * and stops the app without it */
typedef id (*AppNewArgs)(id, SEL, NSUInteger);
typedef id (*AppNewArgsReflect)(id, SEL, NSUInteger, id *);
static AppNewArgs gAppNewArgs;
static AppNewArgsReflect gAppNewArgsReflect;
static int app_ours(id fn) { return [[fn device] isKindOfClass:objc_getClass("MalumAppDevice")]; }
static id app_new_args(id self, SEL sel, NSUInteger i) {
    return app_ours(self) ? app_arguments([self device], self, i) : gAppNewArgs(self, sel, i);
}
static id app_new_args_reflect(id self, SEL sel, NSUInteger i, id *r) {
    if (!app_ours(self)) return gAppNewArgsReflect(self, sel, i, r);
    if (r) {
        id all = app_bindings([self device], self, nil);
        *r = nil;
        for (NSUInteger k = 0; k < [all count] && !*r; k++) {
            MalumAppBinding *b = [all objectAtIndex:k];
            if (!b->_t.kind && b->_t.index == i) *r = [[b retain] autorelease];
        }
    }
    return app_arguments([self device], self, i);
}
static void app_hook_functions(void) {
    static uint32_t done;
    id c = objc_getClass("_MTLFunctionInternal");
    if (__atomic_exchange_n(&done, 1, __ATOMIC_RELAXED)) return;
    void *a = c ? class_getInstanceMethod(c, sel_registerName("newArgumentEncoderWithBufferIndex:")) : NULL;
    void *b = c ? class_getInstanceMethod(c, sel_registerName("newArgumentEncoderWithBufferIndex:reflection:")) : NULL;
    if (a) gAppNewArgs = (AppNewArgs)method_setImplementation(a, (MalumIMP)app_new_args);
    if (b) gAppNewArgsReflect = (AppNewArgsReflect)method_setImplementation(b, (MalumIMP)app_new_args_reflect);
    if (!a) app_log("app: argument encoders are not supported: no such method");
}

@interface MalumAppDevice : _MTLDevice { @public mach_port_t _port; uint64_t _reg; id _service, _compiler, _work; NSString *_model; } @end
@implementation MalumAppDevice
RAVYN_RESOLVE_FALLBACK
- (id)compiler {
    if (!_compiler) {
        MalumAppCompiler *c = [[MalumAppCompiler alloc] init];
        c->_device = self;
        _compiler = c;
    }
    return _compiler;
}
- (BOOL)conformsToProtocol:(Protocol *)p {
    const char *n = p ? protocol_getName(p) : "";
    return strcmp(n, "MTLDevice") == 0 || strcmp(n, "MTLDeviceSPI") == 0 || [super conformsToProtocol:p];
}
- (void)_setAcceleratorService:(id)s { _service = s; }
- (id)_acceleratorService { return _service; }
- (mach_port_t)acceleratorPort { return _port; }
- (void)_purgeDevice { }
- (void)initFeatureQueries { }
- (NSUInteger)featureProfile { return 10001; }
- (NSString *)name { return _model ? _model : app_str("Malum llvmpipe"); }
- (NSString *)productName { return [self name]; }
- (NSString *)vendorName { return app_str(app_opengl() ? "AMD" : "Mesa"); } /* the OpenGL layer aborts for a vendor it doesn't know */
- (NSString *)familyName { return _model ? _model : app_str("llvmpipe"); }
- (uint64_t)registryID { return _reg; }
- (id)deviceWrapper { return self; }
/* MTLCopyDeviceForRegistryID returns this; VFX (Weather, Memoji) crashes when it is nil. */
- (id)_deviceWrapper { return self; }
- (id)originalObject { return self; }
- (BOOL)hasUnifiedMemory { return YES; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (NSUInteger)location { return 0; }
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 0; }
- (uint64_t)peerGroupID { return 0; }
- (uint32_t)peerCount { return 0; }
- (uint32_t)peerIndex { return 0; }
- (uint64_t)recommendedMaxWorkingSetSize { return 8ull << 30; }
- (uint64_t)sharedMemorySize { return 8ull << 30; }
- (uint64_t)dedicatedMemorySize { return 0; }
- (NSUInteger)currentAllocatedSize { return __atomic_load_n(&app_allocated, __ATOMIC_RELAXED); }
- (NSUInteger)maxBufferLength { return 1ul << 30; }
- (MTLSize)maxThreadsPerThreadgroup { return (MTLSize){1024, 1024, 1024}; }
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (id)counterSets { return nil; }
/* Only what works: the first common family, and none of the Mac or Apple ones, which promise compressed textures and more.
 * WebKit, Godot, Chess and Blender are the exceptions (app_webgl, app_apple_family, app_chess_family, app_blender_family) */
- (BOOL)supportsFamily:(NSInteger)f {
    return app_test_family(f, f == 3001 || (f == 2002 && app_webgl()) || app_apple_family(f) || app_chess_family(f) || app_blender_family(f));
}
/* macOS GPU family 1, versions 1 and 2, that every Mac has. By them wgpu (Veloren) knows a Mac, border colors and depth clipping */
- (BOOL)supportsFeatureSet:(NSUInteger)f { return f == 10000 || f == 10001; }
- (BOOL)supportsTextureSampleCount:(NSUInteger)n { return n == 1 || n == 2 || n == 4; }
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)n { return n == 1 || n == 2; }
- (id)newRasterizationRateMapWithDescriptor:(id)d { return app_rate_map(self, d); }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)n { return n == 1; }
- (BOOL)supportsCounterSampling:(NSUInteger)p { (void)p; return NO; }
- (BOOL)supportsNonUniformThreadgroupSize { return YES; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)isFloat32FilteringSupported { return YES; }
- (BOOL)supports32BitMSAA { return NO; }
- (BOOL)supportsQueryTextureLOD { return NO; }
- (BOOL)supportsFunctionPointers { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return YES; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsRenderDynamicLibraries { return NO; }
/* without intersection functions, motion and curves; the renderer refuses shaders that use them */
- (BOOL)supportsRaytracing { return YES; }
- (BOOL)supportRayTracing { return YES; }
- (BOOL)supportsRaytracingFromRender { return YES; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (BOOL)supportsPullModelInterpolation { return NO; }
/* llvmpipe's are always a third */
- (BOOL)supportsShaderBarycentricCoordinates { return app_on_card(); }
- (BOOL)areBarycentricCoordsSupported { return app_on_card(); }
- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
/* every Mac has them, so what a game does without them may never have been tried: 0 A.D.'s own unpacking left noise */
- (BOOL)isBCTextureCompressionSupported { return YES; }
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)supportDynamicAttributeStride { return YES; }
- (BOOL)supportIndirectCommandBuffers { return YES; }
- (BOOL)supportPriorityBand { return NO; }
- (BOOL)supportsTextureSwizzle { return NO; }
- (BOOL)supportsBufferWithIOSurface { return YES; }
- (BOOL)supportsSRGBwrites { return YES; }
- (BOOL)supportsBGR10A2 { return YES; }
- (BOOL)supportsP3DisplaySpace { return YES; }
/* without it CoreAnimation's blend modes (Books' covers) come as shaders whose color is undefined */
- (BOOL)isFramebufferReadSupported { return YES; }
- (NSUInteger)readWriteTextureSupport { return 2; }
- (NSUInteger)argumentBuffersSupport { return 1; } /* tier 2: addresses and resource IDs in buffers */
- (NSUInteger)maxArgumentBufferSamplerCount { return 1024; }
/* the base class has these in a table that stays zero here, and CoreImage renders nothing with zeros */
- (NSUInteger)linearTextureAlignmentBytes { return 64; }
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 16; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 16; }
- (NSUInteger)minConstantBufferAlignmentBytes { return 64; }
- (NSUInteger)minBufferNoCopyAlignmentBytes { return 16384; }
- (NSUInteger)deviceLinearTextureAlignmentBytes { return 64; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 64; }
- (NSUInteger)linearTextureArrayAlignmentBytes { return 64; }
- (NSUInteger)linearTextureArrayAlignmentSlice { return 64; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(NSUInteger)f { (void)f; return 16; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)f { (void)f; return 16; }
- (NSUInteger)maxTextureWidth1D { return 8192; }
- (NSUInteger)maxTextureWidth2D { return 8192; }
- (NSUInteger)maxTextureHeight2D { return 8192; }
- (NSUInteger)maxTextureWidth3D { return 2048; }
- (NSUInteger)maxTextureHeight3D { return 2048; }
- (NSUInteger)maxTextureDepth3D { return 2048; }
- (NSUInteger)maxTextureDimensionCube { return 8192; }
- (NSUInteger)maxTextureLayers { return 2048; }
- (NSUInteger)maxTextureBufferWidth { return 65536; }
- (NSUInteger)maxColorAttachments { return 8; }
- (NSUInteger)maxFramebufferStorageBits { return 1024; }
- (NSUInteger)maxViewportCount { return 1; }
- (NSUInteger)maxVertexAttributes { return 16; }
- (NSUInteger)maxVertexBuffers { return MA_BUFS; }
- (NSUInteger)maxFragmentBuffers { return MA_BUFS; }
- (NSUInteger)maxComputeBuffers { return MA_BUFS; }
- (NSUInteger)maxVertexTextures { return MA_ALL_TEXS; }
- (NSUInteger)maxFragmentTextures { return MA_ALL_TEXS; }
- (NSUInteger)maxComputeTextures { return MA_ALL_TEXS; }
- (NSUInteger)maxVertexSamplers { return MA_SMPS; }
- (NSUInteger)maxFragmentSamplers { return MA_SMPS; }
- (NSUInteger)maxComputeSamplers { return MA_SMPS; }
- (NSUInteger)maxComputeThreadgroupMemory { return 32768; }
- (NSUInteger)maxComputeThreadgroupMemoryAlignmentBytes { return 16; }
- (NSUInteger)maxTotalComputeThreadsPerThreadgroup { return 1024; }
- (NSUInteger)maxFunctionConstantIndices { return 65536; }

/* A layer with vsync off and two drawables, as MoltenVK makes for vkQuake, gets one of them back for each refresh of the
 * monitor, so it draws no faster than that. A third one lets it draw twice as fast. */
typedef void (*AppSetCount)(id, SEL, NSUInteger);
typedef void (*AppSetSync)(id, SEL, BOOL);
static AppSetCount gAppSetCount;
static AppSetSync gAppSetSync;
static void app_set_count(id layer, SEL sel, NSUInteger n) {
    gAppSetCount(layer, sel, n == 2 && !((BOOL (*)(id, SEL))objc_msgSend)(layer, sel_registerName("displaySyncEnabled")) ? 3 : n);
}
static void app_set_sync(id layer, SEL sel, BOOL on) {
    gAppSetSync(layer, sel, on);
    if (!on && app_u(layer, "maximumDrawableCount", 3) == 2) gAppSetCount(layer, sel_registerName("setMaximumDrawableCount:"), 3);
}
static void app_hook_layer(void) {
    static uint32_t done;
    id c = objc_getClass("CAMetalLayer"); /* QuartzCore may load after this */
    void *count = c ? class_getInstanceMethod(c, sel_registerName("setMaximumDrawableCount:")) : NULL;
    void *sync = c ? class_getInstanceMethod(c, sel_registerName("setDisplaySyncEnabled:")) : NULL;
    if (!count || !sync || __atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    gAppSetCount = (AppSetCount)method_getImplementation(count);
    gAppSetSync = (AppSetSync)method_getImplementation(sync);
    method_setImplementation(count, (MalumIMP)app_set_count);
    method_setImplementation(sync, (MalumIMP)app_set_sync);
}
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)n {
    app_hook_layer();
    MalumAppQueue *q = [[MalumAppQueue alloc] init];
    q->_device = self;
    q->_max = n;
    q->_priority = 1;
    q->_behind = 2;
    q->_work = dispatch_queue_create("org.malum.gpu.queue", nil);
    /* completion handlers on their own queue: one may wait for a later command buffer, as on a GPU */
    q->_back = dispatch_queue_create("org.malum.gpu.back", nil);
    q->_out = dispatch_queue_create("org.malum.gpu.frames", nil);
    q->_hear = dispatch_queue_create("org.malum.gpu.scheduled", nil);
    q->_tell = dispatch_queue_create("org.malum.gpu.done", nil);
    return q;
}
- (id)newCommandQueue { return [self newCommandQueueWithMaxCommandBufferCount:64]; }
- (id)newCommandQueueWithDescriptor:(id)d {
    MalumAppQueue *q = [self newCommandQueueWithMaxCommandBufferCount:app_u(d, "maxCommandBufferCount", 64)];
    [q setLabel:app_o(d, "label")];
    return q;
}
- (id)newBufferWithLength:(NSUInteger)n options:(NSUInteger)o { return [app_buffer(self, n, o) unmapped]; }
- (id)newBufferWithBytes:(const void *)p length:(NSUInteger)n options:(NSUInteger)o {
    MalumAppBuffer *b = app_buffer(self, n, o);
    if (b && p) memcpy(b->_mem, p, n);
    return [b unmapped];
}
- (id)newBufferWithBytesNoCopy:(void *)p length:(NSUInteger)n options:(NSUInteger)o deallocator:(id)d {
    if (!p) return nil;
    MalumAppBuffer *b = app_buffer(self, n, o & ~0xf0ul); /* not hidden from the app, whatever it says */
    if (!b) return nil;
    b->_options = o;
    b->_user = p;
    b->_keeps = 1;
    b->_dealloc = [d copy];
    return b;
}
- (id)newBufferWithIOSurface:(void *)s {
    if (!s) return nil;
    MalumAppBuffer *b = app_buffer(self, IOSurfaceGetAllocSize(s), 0);
    if (!b) return nil;
    b->_surface = CFRetain(s);
    b->_user = IOSurfaceGetBaseAddress(s);
    return b;
}
- (id)newTextureWithDescriptor:(id)d {
    struct app_planes two;
    const NSUInteger pf = app_u(d, "pixelFormat", 70);
    if (pf < 550 && app_planes(pf, &two)) return app_log("app: a video format, %lu, without a surface", pf), nil;
    if (app_unmade(d)) return nil;
    return app_texture(self, d, nil, 0, 0, NULL);
}
- (id)newTextureWithDescriptor:(id)d iosurface:(void *)s plane:(NSUInteger)plane by:(const void *)by {
    if (!s) return nil;
    MalumAppTexture *canvas = app_canvas_find(s, plane, d);
    if (canvas) return canvas;
    int planes = IOSurfaceGetPlaneCount(s) != 0;
    size_t stride = planes ? IOSurfaceGetBytesPerRowOfPlane(s, plane) : IOSurfaceGetBytesPerRow(s);
    size_t rows = planes ? IOSurfaceGetHeightOfPlane(s, plane) : IOSurfaceGetHeight(s);
    NSUInteger pf = app_u(d, "pixelFormat", 0), w = app_u(d, "width", 0), h = app_u(d, "height", 0);
    struct app_planes two;
    const int second = app_planes(pf, &two);
    if (pf >= 500 && !second && (pf < 552 || pf > 555)) return app_log("app: no texture of format %lu over a surface", pf), nil;
    if (h > rows || w * (second ? two.bytes : app_bpp(pf)) > stride)
        return app_log("app: %lux%lu of format %lu does not fit a surface of %zux%zu bytes", w, h, pf, stride, rows), nil;
    if (stride * rows > IOSurfaceGetAllocSize(s)) /* compressed: its rows are rows of tiles */
        return app_log("app: a surface of %zu bytes with %zu rows of %zu, format %#x: compressed?", IOSurfaceGetAllocSize(s), rows,
                       stride, IOSurfaceGetPixelFormat(s)), nil;
    size_t rows2 = 0;
    if (second) {
        const NSUInteger usage = app_u(d, "usage", 1);
        if (IOSurfaceGetPlaneCount(s) < plane + 2) return app_log("app: format %lu needs a surface of two planes", pf), nil;
        if (((w & two.xs) || (h & two.ys)) && (!usage || usage & 4)) return nil; /* Metal draws to whole chroma pairs only */
        two.stride2 = IOSurfaceGetBytesPerRowOfPlane(s, plane + 1);
        two.offset2 = (stride * h + 255) & ~(size_t)255;
        rows2 = (h + two.ys) >> two.ys;
        if (rows2 > IOSurfaceGetHeightOfPlane(s, plane + 1) || ((w + two.xs) >> two.xs) * two.bytes2 > two.stride2)
            return app_log("app: %lux%lu of format %lu does not fit the surface's second plane", w, h, pf), nil;
        const uint32_t type = IOSurfaceGetPixelFormat(s); /* '420f', '444f', 'xf20', ... */
        two.full = (type & 0xff) == 'f' || (type >> 16 & 0xff) == 'f';
        id matrix = (id)IOSurfaceCopyValue(s, app_str("IOSurfaceYCbCrMatrix"));
        if ([matrix isKindOfClass:objc_getClass("NSString")])
            two.matrix = [matrix isEqualToString:app_str("ITU_R_709_2")] ? 1 : [matrix isEqualToString:app_str("ITU_R_2020")] ? 2 : 0;
        [matrix release];
    }
    MalumAppBuffer *copy = app_buffer(self, second ? two.offset2 + two.stride2 * rows2 : stride * h, 0);
    if (!copy) return nil;
    MalumAppTexture *t = app_texture(self, d, copy, 0, stride, second ? &two : NULL);
    [copy release];
    if (!t) return nil;
    t->_surface = CFRetain(s);
    t->_plane = plane;
    app_canvas_new(t, s, d, by);
    return t;
}
- (id)newTextureWithDescriptor:(id)d iosurface:(void *)s plane:(NSUInteger)p { return [self newTextureWithDescriptor:d iosurface:s plane:p by:__builtin_return_address(0)]; }
- (id)newTextureWithDescriptor:(id)d iosurface:(void *)s plane:(NSUInteger)p slice:(NSUInteger)l { (void)l; return [self newTextureWithDescriptor:d iosurface:s plane:p by:__builtin_return_address(0)]; }
- (id)newTextureWithDescriptor:(id)d iosurface:(void *)s plane:(NSUInteger)p slice:(NSUInteger)l options:(NSUInteger)o { (void)l; (void)o; return [self newTextureWithDescriptor:d iosurface:s plane:p by:__builtin_return_address(0)]; }
/* a window's buffers for the OpenGL layer, or nil */
- (id)newGLDrawable { return app_drawable(_port); }
#ifdef WINDFALL_ADDON
- (int)getSurfaceMode:(uint64_t *)mode width:(uint32_t *)w height:(uint32_t *)h forId:(uint32_t)surface {
    struct app_pi_window now;
    if (!app_pi_windows(_port) || app_pi_window(surface, PI_WINDOW_BUFFERS, 0, 0, &now)) return (int)0xe00002bc;
    *mode = now.mode, *w = now.w, *h = now.h;
    return 0;
}
#endif
- (id)newSharedTextureWithDescriptor:(id)d {
    MalumAppTexture *t = app_texture(self, d, nil, 0, 0, NULL);
    if (t) t->_shared = 1;
    return t;
}
- (id)newSharedTextureWithHandle:(id)h { (void)h; return nil; }
- (id)newHeapWithDescriptor:(id)d {
    MalumAppHeap *h = [[MalumAppHeap alloc] init];
    h->_device = self;
    h->_size = (app_u(d, "size", 0) + 16383) & ~16383ul;
    h->_options = app_options(app_u(d, "resourceOptions", 0), 1);
    h->_type = app_u(d, "type", 0);
    return h;
}
/* no sparse textures: a caller that asks anyway gets no tile */
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)t pixelFormat:(NSUInteger)f sampleCount:(NSUInteger)n { (void)t; (void)f; (void)n; return (MTLSize){0, 0, 0}; }
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)t pixelFormat:(NSUInteger)f sampleCount:(NSUInteger)n sparsePageSize:(NSInteger)p { (void)t; (void)f; (void)n; (void)p; return (MTLSize){0, 0, 0}; }
- (NSUInteger)sparseTileSizeInBytes { return 0; }
- (NSUInteger)sparseTileSizeInBytesForSparsePageSize:(NSInteger)p { (void)p; return 0; }
- (id)newIndirectCommandBufferWithDescriptor:(id)d maxCommandCount:(NSUInteger)n options:(NSUInteger)o {
    return app_indirect(self, d, n, o);
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)d {
    if (app_unmade(d)) return (MTLSizeAndAlign){0, app_u(d, "pixelFormat", 70) >= 550 || app_u(d, "textureType", 2) == 9 ? 16 : 128};
    NSUInteger cubes = app_u(d, "textureType", 2) - 5 < 2 ? 6 : 1;
    NSUInteger n = app_texel_bytes(app_u(d, "pixelFormat", 70), app_u(d, "width", 1), app_u(d, "height", 1)) *
                   app_u(d, "depth", 1) * app_u(d, "arrayLength", 1) * app_u(d, "sampleCount", 1) * cubes;
    if (app_u(d, "mipmapLevelCount", 1) > 1) n += n / 3;
    return (MTLSizeAndAlign){(n + 255) & ~255ul, 256};
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)n options:(NSUInteger)o { (void)o; return (MTLSizeAndAlign){n, 256}; }
- (id)newAccelerationStructureWithSize:(NSUInteger)n { return app_rays(self, n); }
- (id)newAccelerationStructureWithDescriptor:(id)d { return app_rays(self, app_rays_sizes(d).accelerationStructureSize); }
- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(id)d { return app_rays_sizes(d); }
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)n { return (MTLSizeAndAlign){(n + 255) & ~255ul, 256}; }
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(id)d {
    return [self heapAccelerationStructureSizeAndAlignWithSize:app_rays_sizes(d).accelerationStructureSize];
}
- (id)newBinaryArchiveWithDescriptor:(id)d error:(NSError **)e {
    MalumAppArchive *a = [[MalumAppArchive alloc] init];
    a->_device = self;
    a->_keys = [[objc_getClass("NSMutableData") alloc] init];
    if (e) *e = nil;
    if (!app_o(d, "url") || [a read:app_o(d, "url")]) return a;
    if (e) *e = app_error("MTLBinaryArchiveDomain", 1, "the file is no binary archive");
    [a release];
    return nil;
}
- (id)newFence { return app_plain(self, "MTLFence", nil); }
- (id)newEvent {
    MalumAppEvent *e = [[MalumAppEvent alloc] init];
    e->_device = self;
    return e;
}
- (id)newSharedEvent { MalumAppEvent *e = [self newEvent]; e->_shared = 1; return e; }
- (id)newSharedEventWithHandle:(id)h { (void)h; return nil; }
- (id)newSamplerStateWithDescriptor:(id)d {
    struct ma_sampler m = {{0}, 0, (uint32_t)app_u(d, "sAddressMode", 0), (uint32_t)app_u(d, "tAddressMode", 0),
                           (uint32_t)app_u(d, "rAddressMode", 0), (uint32_t)app_u(d, "minFilter", 0), (uint32_t)app_u(d, "magFilter", 0),
                           (uint32_t)app_u(d, "mipFilter", 0), (uint32_t)app_u(d, "compareFunction", 0),
                           (uint32_t)app_u(d, "maxAnisotropy", 1), (uint32_t)app_b(d, "normalizedCoordinates"),
                           app_f(d, "lodMinClamp", 0), app_f(d, "lodMaxClamp", 1000), (uint32_t)app_u(d, "borderColor", 0)};
    if (m.lod_max > 1000) m.lod_max = 1000;
    return app_sampler(self, &m, app_o(d, "label"));
}
static struct ma_stencil app_stencil(id s) {
    if (!s) return (struct ma_stencil){7, 0, 0, 0, 0xff, 0xff};
    return (struct ma_stencil){(uint32_t)app_u(s, "stencilCompareFunction", 7), (uint32_t)app_u(s, "stencilFailureOperation", 0),
                               (uint32_t)app_u(s, "depthFailureOperation", 0), (uint32_t)app_u(s, "depthStencilPassOperation", 0),
                               (uint32_t)app_u(s, "readMask", 0xff), (uint32_t)app_u(s, "writeMask", 0xff)};
}
- (id)newDepthStencilStateWithDescriptor:(id)d {
    MalumAppPlain *s = app_plain(self, "MTLDepthStencilState", app_o(d, "label"));
    id f = app_o(d, "frontFaceStencil"), b = app_o(d, "backFaceStencil");
    s->_id = app_id();
    struct ma_depth m = {{MA_DEPTH, sizeof m}, s->_id, (uint32_t)app_u(d, "depthCompareFunction", 7),
                         (uint32_t)app_b(d, "isDepthWriteEnabled"), f || b, app_stencil(f), app_stencil(b)};
    s->_depth = m;
    app_setup(&m, sizeof m);
    return s;
}

- (id)kernel:(id)fn stageIn:(id)in linked:(id)linked label:(id)label most:(NSUInteger)most deep:(NSUInteger)deep error:(NSError **)err {
    struct ma_compute_pipe m = {{MA_COMPUTE_PIPE, 0}};
    m.code.depth = (uint32_t)deep;
    id at = app_o(in, "attributes"), la = app_o(in, "layouts");
    for (NSUInteger i = 0; i < 31 && at && la; i++) {
        id a = [at objectAtIndexedSubscript:i], l = [la objectAtIndexedSubscript:i];
        m.in.attr[i].format = (uint32_t)app_u(a, "format", 0);
        m.in.attr[i].offset = (uint32_t)app_u(a, "offset", 0);
        m.in.attr[i].buffer = (uint32_t)app_u(a, "bufferIndex", 0);
        m.in.layout[i].stride = (uint32_t)app_u(l, "stride", 0);
        m.in.layout[i].step = (uint32_t)app_u(l, "stepFunction", 1);
        m.in.layout[i].rate = (uint32_t)app_u(l, "stepRate", 1);
        if (m.in.attr[i].format) m.staged = 1;
    }
    m.in.index_buffer = (uint32_t)app_u(in, "indexBufferIndex", 0);
    m.in.index_type = (uint32_t)app_u(in, "indexType", 0);
    if (!fn) {
        if (err) *err = app_error("MTLLibraryErrorDomain", 3, "no function");
        return nil;
    }
    return app_pipeline(self, &m, sizeof m, offsetof(struct ma_compute_pipe, code), &m.id, fn, nil, linked, nil, label, most, 0, err);
}
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)err { return [self kernel:fn stageIn:nil linked:nil label:nil most:0 deep:1 error:err]; }
- (id)newComputePipelineStateWithFunction:(id)fn options:(NSUInteger)o reflection:(id *)r error:(NSError **)err {
    id p = [self kernel:fn stageIn:nil linked:nil label:nil most:0 deep:1 error:err];
    if (r) *r = p ? app_compute_reflection(self, fn, nil, o) : nil;
    return p;
}
- (id)newComputePipelineStateWithDescriptor:(id)d error:(NSError **)err {
    MalumAppPipeline *p = [self kernel:app_o(d, "computeFunction") stageIn:app_o(d, "stageInputDescriptor") linked:app_o(d, "linkedFunctions")
                                 label:app_o(d, "label") most:app_u(d, "maxTotalThreadsPerThreadgroup", 0)
                                  deep:app_u(d, "maxCallStackDepth", 1) | (app_b(d, "supportIndirectCommandBuffers") ? MA_COMMANDS : 0) error:err];
    if (!p) return nil;
    p->_commands = app_b(d, "supportIndirectCommandBuffers");
    p->_required = app_size(d, "requiredThreadsPerThreadgroup");
    if (app_b(d, "supportAddingBinaryFunctions")) p->_from = [d copy];
    return p;
}
- (id)newComputePipelineStateWithDescriptor:(id)d options:(NSUInteger)o reflection:(id *)r error:(NSError **)err {
    if (r) *r = nil;
    if (!app_archived(self, d, 0, o, err)) return nil;
    id p = [self newComputePipelineStateWithDescriptor:d error:err];
    if (r) *r = p ? app_compute_reflection(self, app_o(d, "computeFunction"), app_o(d, "stageInputDescriptor"), o) : nil;
    return p;
}
/* what a pipeline draws into */
static void app_targets(struct ma_render_pipe *m, id d) {
    id all = app_o(d, "colorAttachments");
    for (NSUInteger i = 0; i < 8 && all; i++) {
        id a = [all objectAtIndexedSubscript:i];
        struct ma_blend *c = &m->color[i];
        *c = (struct ma_blend){(uint32_t)app_u(a, "pixelFormat", 0), (uint32_t)app_b(a, "isBlendingEnabled"),
                               (uint32_t)app_u(a, "rgbBlendOperation", 0), (uint32_t)app_u(a, "alphaBlendOperation", 0),
                               (uint32_t)app_u(a, "sourceRGBBlendFactor", 1), (uint32_t)app_u(a, "destinationRGBBlendFactor", 0),
                               (uint32_t)app_u(a, "sourceAlphaBlendFactor", 1), (uint32_t)app_u(a, "destinationAlphaBlendFactor", 0),
                               (uint32_t)app_u(a, "writeMask", 15) & 15};
        if (c->format) m->colors = (uint32_t)i + 1;
    }
    m->depth = (uint32_t)app_u(d, "depthAttachmentPixelFormat", 0);
    m->stencil = (uint32_t)app_u(d, "stencilAttachmentPixelFormat", 0);
    m->samples = (uint32_t)app_u(d, "rasterSampleCount", 1);
    /* what Apple's OpenGL layer adds, and what these descriptors answer when nobody set it */
    struct ma_legacy *l = &m->legacy;
    l->dropped = ~(uint32_t)app_u(d, "sampleMask", ~0u);
    if (app_b(d, "isAlphaTestEnabled")) l->alpha_test = 1 + (uint32_t)(app_u(d, "alphaTestFunction", 7) & 7);
    if (app_b(d, "isLogicOperationEnabled")) l->logic = 1 + (uint32_t)(app_u(d, "logicOperation", 2) & 15);
    l->coverage = app_f(d, "sampleCoverage", 1);
    l->covers = (l->coverage != 1 ? 1 : 0) | (app_b(d, "isAlphaToCoverageEnabled") ? 2 : 0) | (app_b(d, "isAlphaToOneEnabled") ? 4 : 0);
    l->topology = 1 + (uint32_t)app_u(d, "inputPrimitiveTopology", 0);
    l->clamps = (uint32_t)app_u(d, "fragmentDepthCompareClampMask", 0);
    l->kind = !app_b(d, "isRasterizationEnabled") ? 1 : app_b(d, "openGLModeEnabled") ? 2 : 0;
}
/* what a pipeline that draws answers of itself */
static void app_drawing(MalumAppPipeline *p, id d, const struct ma_render_pipe *m) {
    p->_commands = app_b(d, "supportIndirectCommandBuffers");
    p->_samples = m->samples;
    for (int i = 0; i < 8; i++) { /* each at a multiple of its components' size */
        const uint32_t f = m->color[i].format;
        const NSUInteger a = f < 20 || (f >= 30 && f < 40) || (f >= 70 && f < 90) ? 1
                           : f < 53 || (f >= 60 && f < 70) || (f >= 110 && f < 123) ? 2 : 4;
        if (f) p->_pixel = (p->_pixel + a - 1) / a * a + app_bpp(f);
    }
}
- (id)newRenderPipelineStateWithDescriptor:(id)d error:(NSError **)err {
    struct ma_render_pipe m = {{MA_RENDER_PIPE, 0}};
    id vd = app_o(d, "vertexDescriptor"), at = app_o(vd, "attributes"), la = app_o(vd, "layouts");
    app_targets(&m, d);
    const uint32_t step = (uint32_t)app_u(d, "tessellationFactorStepFunction", 0), partition = (uint32_t)app_u(d, "tessellationPartitionMode", 0),
                   winding = (uint32_t)app_u(d, "tessellationOutputWindingOrder", 0), most = (uint32_t)app_u(d, "maxTessellationFactor", 16),
                   wide = app_u(d, "tessellationControlPointIndexType", 0) == 2;
    m.tess = MA_TESS(step, partition, winding, wide, most);
    for (NSUInteger i = 0; i < 31; i++) {
        id a = at ? [at objectAtIndexedSubscript:i] : nil, l = la ? [la objectAtIndexedSubscript:i] : nil;
        m.attr[i].format = (uint32_t)app_u(a, "format", 0);
        m.attr[i].offset = (uint32_t)app_u(a, "offset", 0);
        m.attr[i].buffer = (uint32_t)app_u(a, "bufferIndex", 0);
        m.layout[i].stride = (uint32_t)app_u(l, "stride", 0);
        m.layout[i].step = (uint32_t)app_u(l, "stepFunction", 1);
        m.layout[i].rate = (uint32_t)app_u(l, "stepRate", 1);
    }
    m.code.depth = app_depth(d, "maxVertexCallStackDepth");
    id vl = app_o(d, "vertexLinkedFunctions"), fl = app_o(d, "fragmentLinkedFunctions");
    MalumAppPipeline *p = app_pipeline(self, &m, sizeof m, offsetof(struct ma_render_pipe, code), &m.id, app_o(d, "vertexFunction"),
                        app_o(d, "fragmentFunction"), vl, fl, app_o(d, "label"), 0, 1, err);
    /* where a missing linked function could have come from */
    if (!p)
        app_log("app: render pipeline had linked %d+%d, private %d+%d, preloaded %d+%d, vertex function %s",
                (int)[app_o(vl, "functions") count], (int)[app_o(fl, "functions") count],
                (int)[app_o(vl, "privateFunctions") count], (int)[app_o(fl, "privateFunctions") count],
                (int)[app_o(d, "vertexPreloadedLibraries") count], (int)[app_o(d, "fragmentPreloadedLibraries") count],
                object_getClassName(app_o(d, "vertexFunction")));
    if (p) {
        p->_step = step;
        p->_partition = partition;
        p->_winding = winding;
        p->_mostFactor = most;
        p->_wide = wide;
        p->_scaled = (int)app_b(d, "isTessellationFactorScaleEnabled");
        app_drawing(p, d, &m);
        if (app_b(d, "supportAddingVertexBinaryFunctions") || app_b(d, "supportAddingFragmentBinaryFunctions")) p->_from = [d copy];
    }
    return p;
}
- (id)newRenderPipelineStateWithDescriptor:(id)d options:(NSUInteger)o reflection:(id *)r error:(NSError **)err {
    if (r) *r = nil;
    if (!app_archived(self, d, 1, o, err)) return nil;
    id p = [self newRenderPipelineStateWithDescriptor:d error:err], gl = p && r ? app_gl_reflection(self, d) : nil;
    if (r) *r = gl ? gl : p ? app_render_reflection(self, d, o) : nil;
    return p;
}
- (id)newRenderPipelineStateWithMeshDescriptor:(id)d options:(NSUInteger)o reflection:(id *)r error:(NSError **)err {
    id object = app_o(d, "objectFunction"), code = object ? app_air(object) : nil;
    const NSUInteger n = [code length], room = (n + 7) & ~7ul;
    if (r) *r = nil;
    if (err) *err = nil;
    if (!app_o(d, "meshFunction") || (object && !n)) {
        if (err) *err = app_error("MTLLibraryErrorDomain", 3, object && !n ? "the object function has no AIR" : "no mesh function");
        return nil;
    }
    if (app_u(d, "maxTotalThreadsPerObjectThreadgroup", 0) > 1024 || app_u(d, "maxTotalThreadsPerMeshThreadgroup", 0) > 1024 ||
        app_u(d, "payloadMemoryLength", 0) > 16384) {
        if (err) *err = app_error("MTLLibraryErrorDomain", 3, "more than 1024 threads in a threadgroup, or a payload over 16 KB");
        return nil;
    }
    if (!app_archived(self, d, 3, o, err)) return nil;
    struct ma_mesh_pipe *m = calloc(1, sizeof *m + room);
    m->h.type = MA_MESH_PIPE;
    m->raster = app_b(d, "isRasterizationEnabled");
    m->object_bytes = (uint32_t)room;
    m->object.vs_len = (uint32_t)n;
    if (n) {
        snprintf(m->object.vs, sizeof m->object.vs, "%s", [[object name] UTF8String]);
        memcpy(m + 1, [code bytes], n);
    }
    app_targets(&m->r, d);
    m->r.code.depth = app_depth(d, "maxMeshCallStackDepth");
    m->object.depth = m->r.code.depth & MA_COMMANDS;
    MalumAppPipeline *p = app_pipeline(self, m, sizeof *m + room, offsetof(struct ma_mesh_pipe, r.code), &m->r.id, app_o(d, "meshFunction"),
                                       app_o(d, "fragmentFunction"), app_o(d, "meshLinkedFunctions"), app_o(d, "fragmentLinkedFunctions"),
                                       app_o(d, "label"), 0, 1, err);
    if (p) app_drawing(p, d, &m->r);
    free(m);
    if (!p) return nil;
    p->_requiredObject = app_size(d, "requiredThreadsPerObjectThreadgroup");
    p->_requiredMesh = app_size(d, "requiredThreadsPerMeshThreadgroup");
    p->_mostObject = app_u(d, "maxTotalThreadsPerObjectThreadgroup", 0);
    p->_mostMesh = app_u(d, "maxTotalThreadsPerMeshThreadgroup", 0);
    p->_mostGroups = app_u(d, "maxTotalThreadgroupsPerMeshGrid", 0);
    if (!p->_mostGroups) p->_mostGroups = 1 << 20;
    if (r) *r = app_render_reflection(self, d, o);
    return p;
}
- (id)newRenderPipelineStateWithMeshDescriptor:(id)d error:(NSError **)err {
    return [self newRenderPipelineStateWithMeshDescriptor:d options:0 reflection:NULL error:err];
}
- (id)newRenderPipelineStateWithTileDescriptor:(id)d options:(NSUInteger)o reflection:(id *)r error:(NSError **)err {
    struct ma_tile_pipe m = {{MA_TILE_PIPE, 0}};
    id fn = app_o(d, "tileFunction"), all = app_o(d, "colorAttachments");
    if (r) *r = nil;
    if (!fn || app_u(d, "rasterSampleCount", 1) > 1) {
        if (err) *err = app_error("MTLLibraryErrorDomain", 3, fn ? "tile functions over multisampled attachments are not supported" : "no function");
        return nil;
    }
    if (!app_archived(self, d, 2, o, err)) return nil;
    NSUInteger pixel = 0;
    for (NSUInteger i = 0; i < 8 && all; i++) {
        m.format[i] = (uint32_t)app_u([all objectAtIndexedSubscript:i], "pixelFormat", 0);
        if (m.format[i]) pixel += app_bpp(m.format[i]);
    }
    m.code.depth = (uint32_t)app_u(d, "maxCallStackDepth", 1);
    MalumAppPipeline *p = app_pipeline(self, &m, sizeof m, offsetof(struct ma_tile_pipe, code), &m.id, fn, nil, app_o(d, "linkedFunctions"),
                                       nil, app_o(d, "label"), app_u(d, "maxTotalThreadsPerThreadgroup", 0), 1, err);
    if (p) {
        p->_pixel = pixel;
        p->_tile = 1;
        p->_required = app_size(d, "requiredThreadsPerThreadgroup");
        p->_whole = app_b(d, "threadgroupSizeMatchesTileSize");
        if (r) *r = app_render_reflection(self, d, o);
    }
    return p;
}
- (id)newArgumentEncoderWithBufferBinding:(MalumAppBinding *)b { return app_encoder(self, [b bufferStructType]); }
- (id)newArgumentEncoderWithArguments:(id)list { return app_described(self, list); }
/* the same, answered later */
- (void)later:(void (^)(void))b {
    if (!_work) _work = dispatch_queue_create("org.malum.gpu.compile", nil);
    dispatch_async(_work, b);
}
/* Apple's blocks are arm64e: their invoke pointer carries a signature that a call from arm64 code does not strip */
static void app_invoke3(id blk, id a1, id a2, id a3) {
    if (blk) RAVYN_CALL_BLOCK(blk, (a1, a2, a3), id, id, id);
}
/* the handler may be a block on the caller's stack, which capturing as an object does not copy */
#define APP_LATER2(decl, make) decl { id hc = [h copy]; [self later:^{ NSError *e = nil; id p = make; ravyn_invoke_block2(hc, p, e); [p release]; [hc release]; }]; }
#define APP_LATER3(decl, make) decl { id hc = [h copy]; [self later:^{ NSError *e = nil; id r = nil, p = make; app_invoke3(hc, p, r, e); [p release]; [hc release]; }]; }
APP_LATER2(- (void)newComputePipelineStateWithFunction:(id)f completionHandler:(id)h, [self newComputePipelineStateWithFunction:f error:&e])
APP_LATER2(- (void)newComputePipelineStateWithDescriptor:(id)d completionHandler:(id)h, [self newComputePipelineStateWithDescriptor:d error:&e])
APP_LATER2(- (void)newRenderPipelineStateWithDescriptor:(id)d completionHandler:(id)h, [self newRenderPipelineStateWithDescriptor:d error:&e])
APP_LATER3(- (void)newComputePipelineStateWithFunction:(id)f options:(NSUInteger)o completionHandler:(id)h, [self newComputePipelineStateWithFunction:f options:o reflection:&r error:&e])
APP_LATER3(- (void)newComputePipelineStateWithDescriptor:(id)d options:(NSUInteger)o completionHandler:(id)h, [self newComputePipelineStateWithDescriptor:d options:o reflection:&r error:&e])
APP_LATER3(- (void)newRenderPipelineStateWithDescriptor:(id)d options:(NSUInteger)o completionHandler:(id)h, [self newRenderPipelineStateWithDescriptor:d options:o reflection:&r error:&e])
APP_LATER3(- (void)newRenderPipelineStateWithTileDescriptor:(id)d options:(NSUInteger)o completionHandler:(id)h, [self newRenderPipelineStateWithTileDescriptor:d options:o reflection:&r error:&e])
APP_LATER2(- (void)newRenderPipelineStateWithMeshDescriptor:(id)d completionHandler:(id)h, [self newRenderPipelineStateWithMeshDescriptor:d error:&e])
APP_LATER3(- (void)newRenderPipelineStateWithMeshDescriptor:(id)d options:(NSUInteger)o completionHandler:(id)h, [self newRenderPipelineStateWithMeshDescriptor:d options:o reflection:&r error:&e])
@end

/* names the only programs that get a device; "*" is all of them */
#ifdef WINDFALL_ADDON
#include "addon_slot.h"
#define APP_LIST ADDON_APPS_LIST
#define APP_UNLISTED 0 /* without the list: the host has a device of its own */
#else
#define APP_LIST "/Library/GPUBundles/malum-apps"
#define APP_UNLISTED 1
#endif
static int app_listed(const char *prog) {
#ifdef WINDFALL_ADDON
    if (getenv("WINDFALL_3D")) return 1; /* a stock Mac: windfall-mac draw */
#endif
    int fd = open(APP_LIST, 0);
    if (fd < 0) return APP_UNLISTED;
    char b[4096], line[128];
    long n = read(fd, b, sizeof b);
    close(fd);
    for (long i = 0, k = 0; i < n; i++) {
        if (b[i] != '\n') {
            if (k < 127) line[k++] = b[i];
            continue;
        }
        line[k] = 0;
        k = 0;
        if (!strcmp(line, "*") || !strcmp(line, prog)) return 1;
    }
    return 0;
}
static id malum_app_device(mach_port_t port) {
    const char *prog = getprogname();
    if (getenv("MALUM_NO_METAL_APP") || !prog || !app_listed(prog)) return nil;
    if (!app_daemon_runs()) return app_log("app: no GPU daemon"), nil;
#ifdef WINDFALL_ADDON
    /* without a renderer (no card, or no memory left on it) the app gets the host's device, so find out first */
    os_unfair_lock_lock(&gApp.lock);
    const int connected = app_connect();
    os_unfair_lock_unlock(&gApp.lock);
    if (connected < 0) return nil;
#endif
    MalumAppDevice *d = [[MalumAppDevice alloc] init];
    if (!d) return nil;
    d->_port = port;
    IORegistryEntryGetRegistryEntryID(port, &d->_reg);
#ifdef WINDFALL_ADDON
    char model[128] = ""; /* IOKit cuts it off at the size, without a zero */
    uint32_t size = sizeof model - 1;
    if (!IORegistryEntryGetProperty(port, "model", model, &size) && model[0]) d->_model = [app_str(model) retain];
#endif
    app_hook_functions();
    if (strcmp(prog, "WindowServer")) app_vm();
    return d;
}
