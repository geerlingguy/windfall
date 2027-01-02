/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Built and run by test_app_present.sh */
#include <objc/Object.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned long NSUInteger;
static char seen[256]; /* what happened, in order */
static void note(const char *what) { strcat(strcat(seen, seen[0] ? " " : ""), what); }
static double app_now(void) { return 0; }
#define app_log(...) note("gave-up")
#define ravyn_invoke_block1(block, arg) ((void)(arg), note(locked ? "locked" : running && !telling ? "in-the-way" : ((Handler *)(block))->_name), [((Handler *)(block))->_drawable present])
static int held; /* another handler has not returned: no drawable may be presented but on _hear, behind it */
static int turns; /* what goes to _back is noted, too */
static int running, telling; /* a handler may wait for the queue's next work, so none is called on _work or _back */
#define dispatch_async(queue, ...) do { \
    const int was = telling; \
    telling = strstr(#queue, "_tell") || strstr(#queue, "_hear"); \
    if (turns && !telling) note("behind:"); \
    (__VA_ARGS__)(); \
    telling = was; \
} while (0)
#define dispatch_sync(queue, block) note("wait") /* for all in that queue: with these stand-ins it is empty */
#define app_error(domain, code, err) make("Thing")
static id make(const char *class) { return class_createInstance(objc_getClass(class), 0); }
#define os_sync_wake_by_address_all(...) ((void)0)
/* for blocks that are called where they are written, never copied */
void *_NSConcreteStackBlock[32];
void _Block_object_assign(void *to, const void *from, int flags) { (void)to, (void)from, (void)flags; }
void _Block_object_dispose(const void *what, int flags) { (void)what, (void)flags; }

#define MA_ORDER_LOCK() ((void)0)
#define MA_ORDER_UNLOCK() ((void)0)
#define MA_ORDER_SLEEP(at, seen, ns) ((void)(seen))
#define MA_ORDER_WAKE(at) ((void)0)
#define MA_ORDER_NOW() 0
#include "../metal/malum_app_order.h"
typedef int AppLock;
static int locked; /* no handler may be called with it: it could add another */
#define os_unfair_lock_lock(l) ((void)(l), locked++)
#define os_unfair_lock_unlock(l) ((void)(l), locked--)
struct app_handlers { id *b; int n, ran; };

/* an app's handler, which holds its command buffer until it is released */
@interface Handler : Object { @public const char *_name; int _released; id _drawable; } @end
@implementation Handler
- (void)release { _released++; }
- (id)copy { return self; }
@end
@interface Thing : Object @end
@implementation Thing
- (void)present { note(held && !telling ? "present(before a handler)" : gOrder.first ? "present(others still wait)" : "present"); }
- (id)retain { return self; }
@end
/* signaled by an app that first waits for the command buffer to be scheduled */
@interface Event : Thing { @public uint32_t _shared, _until; }
- (void)raise:(uint64_t)v until:(uint32_t)n;
- (void)send:(uint64_t)v until:(uint32_t)n;
@end
static int sent_only; /* the event's work is in the renderer, its results are not back: 2 once somebody waited for them */
static int both; /* ... and another queue's command buffer uses the same surface */
@implementation Event
- (BOOL)waitSent:(uint64_t)v ms:(uint64_t)ms { return sent_only || [self wait:v ms:ms]; }
- (void)send:(uint64_t)v until:(uint32_t)n { note("sent"); }
- (BOOL)wait:(uint64_t)v ms:(uint64_t)ms {
    if (sent_only == 1 && ms && !both) sent_only = 2, note("results");
    return sent_only == 2 || v == 0 || strstr(seen, "scheduled") != NULL;
}
- (void)setSignaledValue:(uint64_t)v { note("signal"); }
- (void)raise:(uint64_t)v until:(uint32_t)n { _until = n, note("signal"); }
@end

/* what direct mode uses: the app's drawable, its texture and the renderer */
#include "../metal/malum_app_proto.h"
#include "../metal/malum_frame.h"
static struct ma_ctl control = {.server = 5};
static struct { int state; struct ma_ctl *ctl; } gApp = {1, &control};
@interface NSData : Object { @public struct malum_frame _frame; } @end
@implementation NSData
+ (id)alloc { return class_createInstance(self, 0); }
- (id)initWithBytes:(const void *)p length:(NSUInteger)n { return memcpy(&_frame, p, n == sizeof _frame ? n : 0), self; }
- (void)release { }
@end
static uint32_t gAppFramed;
static id app_frame_key(void) { return nil; }
static uint32_t IOSurfaceGetSeed(void *s) { (void)s; return 0; }
static int IOSurfaceLock(void *s, uint32_t how, uint32_t *seed) { return 0; }
static int IOSurfaceUnlock(void *s, uint32_t how, uint32_t *seed) { return note("changed"), 0; }
static void IOSurfaceSetValue(void *s, id key, id v) {
    const struct malum_frame *f = &((NSData *)v)->_frame;
    note(f->at == 77 && f->w == 3 && f->h == 2 && f->pitch == 256 && f->format == 80 && f->pid == 5 ? "placed" : "misplaced");
}
@interface MalumAppTexture : Object { @public uint32_t _id, _sent, _kept, _canvas, _seed; void *_surface; NSUInteger _w, _h, _pf; } @end
@implementation MalumAppTexture
- (void)copySurface:(int)in { note(in ? "in" : "back"); }
- (id)root { return self; }
- (BOOL)isKindOfClass:(Class)c { return c == objc_getClass("MalumAppTexture"); }
@end
@interface CAMetalDrawable : Thing { @public id _texture; } @end
@implementation CAMetalDrawable
- (id)texture { return _texture; }
- (BOOL)respondsToSelector:(SEL)s { return sel_isEqual(s, @selector(texture)); }
- (void)present { note("present"); }
@end
static struct ma_shown reply;
static int app_run(const uint8_t *b, size_t len, char *err, size_t errlen, void *out, size_t outlen) {
    const struct ma_cmd *begin = (const void *)b;
    const struct ma_show *show = (const void *)(b + begin->len);
    const struct ma_cmd *end = (const void *)((const uint8_t *)show + show->h.len);
    const int ok = begin->type == MA_BEGIN && show->h.type == MA_SHOW && show->tex == 9 && end->type == MA_END &&
                   (const uint8_t *)end + end->len == b + len && outlen == sizeof reply;
    note(!ok ? "malformed" : show->how == MA_SHOW_KEEP ? "keep" : "show");
    memcpy(out, &reply, sizeof reply);
    return 0;
}
typedef IMP MalumIMP;
#define app_compose(d) ((void)0)
#include "direct.inc"

@interface MalumAppQueue : Object { @public uint32_t _stalled, _until, _waited, _coming, _outs, _ahead, _telling; id _tell, _hear, _back, _out; pthread_t _on[4]; int _slots; }
- (void)close;
@end
@implementation MalumAppQueue
- (void)close { _slots++; }
@end

struct app_act { size_t at; int kind; Event *event; uint64_t value; };
@interface MalumAppCommands : Object {
@public
    pthread_t _thread;
    double _start, _end, _ran;
    int _ofCanvas, _pends, _status, _npresent, _done, _freed, _slot, _gone;
    uint32_t _commitNo, _waited, _until;
    unsigned _nacts;
    size_t _n;
    struct app_handlers _scheduled, _completed;
    AppLock _handlers;
    id _present[1], _error;
    struct app_act _acts[1];
    struct ma_order _order;
    struct ma_order_use *_uses;
    MalumAppQueue *_queue;
    int _early, _undrawn;
    id _held;
}
@end
/* what the renderer answers when it may: the number of results that are still on their way, and whether they come at all */
static uint32_t on_its_way;
static int lost;
static int app_came(uint32_t n, char *err, size_t errlen) {
    (void)errlen, err[0] = 0;
    note(n == on_its_way ? "came" : "another's came");
    return lost ? -1 : 0;
}
@implementation MalumAppCommands
- (void)runFrom:(size_t)from to:(size_t)to later:(uint32_t *)later {
    if (from != to) note(_status == 2 ? "run" : "run(scheduled)");
    if (from != to && later) *later = on_its_way;
}
- (void)pending:(int)by { }
- (void)copyIn:(int)in { note(in ? "in" : "back"); }
- (void)busy:(int)by { if (by == -1 && _status >= 4) _freed++; } /* its textures are done only when it is */
- (void)bring { note(_status == 4 && !_done ? "brought" : "brought(too early or late)"); }
- (void)letGo { if (_status >= 4 && !_completed.n && !_done) _gone++; } /* after the app's handlers, before a wait for it ends */
#include "execute.inc"
@end

static int failed;
static void check(const char *name, int surface, int wrote, int kind, uint64_t value, const char *want) {
    MalumAppCommands *c = make("MalumAppCommands");
    Event *e = make("Event");
    struct ma_order_use use = {7, wrote};
    e->_shared = 1;
    c->_uses = &use;
    c->_status = 2, c->_npresent = 1, c->_present[0] = make("Thing"), c->_n = 16;
    Handler *scheduled = make("Handler"), *completed = make("Handler");
    scheduled->_name = "scheduled", completed->_name = "completed";
    [c addScheduledHandler:scheduled];
    [c __waitUntilCompletedAsync:completed]; /* what Swift's `await completed()` calls */
    if (kind >= 0) c->_nacts = 1, c->_acts[0] = (struct app_act){8, kind, e, value};
    c->_queue = make("MalumAppQueue");
    ma_order_add(&c->_order, &c->_queue->_stalled, c->_uses, surface);
    seen[0] = 0;
    running = 1, [c execute], running = 0;
    int ok = !strcmp(seen, want) && c->_status == 4 && c->_freed == 1 && c->_gone == 1 && c->_waited == (kind == 0) && !c->_queue->_stalled &&
             scheduled->_released == 1 && completed->_released == 1 && !c->_scheduled.n && !c->_completed.n;
    printf("%s %s: %s\n", ok ? "ok  " : "FAIL", name, seen);
    failed |= !ok;
    seen[0] = 0; /* too late for the rounds above: at once */
    [c __waitUntilScheduledAsync:scheduled];
    [c __waitUntilCompletedAsync:completed];
    ok = !strcmp(seen, "scheduled completed") && scheduled->_released == 1 && completed->_released == 1;
    printf("%s ... then waited for: %s\n", ok ? "ok  " : "FAIL", seen);
    failed |= !ok;
}
/* a scheduled handler of this or an earlier command buffer is still running */
static void check_held(void) {
    MalumAppCommands *c = make("MalumAppCommands");
    struct ma_order_use use = {7, 1};
    Handler *completed = make("Handler");
    completed->_name = "completed";
    c->_uses = &use, c->_status = 2, c->_n = 16, c->_npresent = 1, c->_present[0] = make("Thing"), c->_queue = make("MalumAppQueue");
    c->_queue->_telling = 1;
    [c __waitUntilCompletedAsync:completed];
    ma_order_add(&c->_order, &c->_queue->_stalled, c->_uses, 1);
    seen[0] = 0;
    held = 1, [c execute], held = 0;
    const int ok = !strcmp(seen, "run present completed") && c->_status == 4 && c->_queue->_telling == 1;
    printf("%s a scheduled handler still runs: %s\n", ok ? "ok  " : "FAIL", seen);
    failed |= !ok;
}
/* no surface, and maybe an earlier command buffer whose results, and so its handlers, are still to come */
static void check_turn(const char *name, uint32_t coming, const char *want) {
    MalumAppCommands *c = make("MalumAppCommands");
    Handler *scheduled = make("Handler");
    scheduled->_name = "scheduled";
    c->_status = 2, c->_n = 16, c->_npresent = 1, c->_present[0] = make("Thing"), c->_queue = make("MalumAppQueue");
    c->_queue->_coming = coming;
    [c addScheduledHandler:scheduled];
    seen[0] = 0;
    turns = 1, [c execute], turns = 0;
    const int ok = !strcmp(seen, want) && c->_status == 4 && c->_queue->_coming == coming && !c->_queue->_telling;
    printf("%s %s: %s\n", ok ? "ok  " : "FAIL", name, seen);
    failed |= !ok;
}
/* it waits, before all of its work, for what only the renderer has: its work need not wait for the results, all others do */
static void check_first(const char *name, size_t n, int heard, const char *want) {
    MalumAppCommands *c = make("MalumAppCommands");
    Handler *scheduled = make("Handler"), *completed = make("Handler");
    scheduled->_name = "scheduled", completed->_name = "completed";
    c->_status = 2, c->_n = n, c->_npresent = 1, c->_present[0] = make("Thing"), c->_queue = make("MalumAppQueue");
    c->_nacts = 1, c->_acts[0] = (struct app_act){0, 0, make("Event"), 1};
    if (heard) [c addScheduledHandler:scheduled];
    [c __waitUntilCompletedAsync:completed];
    seen[0] = 0;
    sent_only = turns = 1, [c execute], sent_only = turns = 0;
    const int ok = !strcmp(seen, want) && c->_status == 4 && !c->_queue->_coming && completed->_released == 1 && scheduled->_released == heard;
    printf("%s %s: %s\n", ok ? "ok  " : "FAIL", name, seen);
    failed |= !ok;
}
/* results that come after the renderer's answer: nobody hears of the command buffer, or presents, before they are there */
static void check_later(const char *name, size_t at, int gone, const char *want) {
    MalumAppCommands *c = make("MalumAppCommands");
    struct ma_order_use use = {7, 1};
    Handler *completed = make("Handler");
    completed->_name = "completed";
    on_its_way = 3, lost = gone;
    c->_uses = &use, c->_status = 2, c->_n = 16, c->_npresent = 1, c->_present[0] = make("Thing"), c->_queue = make("MalumAppQueue");
    c->_nacts = 1, c->_acts[0] = (struct app_act){at, 1, make("Event"), 1};
    [c __waitUntilCompletedAsync:completed];
    ma_order_add(&c->_order, &c->_queue->_stalled, c->_uses, 1);
    seen[0] = 0;
    [c execute];
    const int ok = !strcmp(seen, want) && c->_status == (gone ? 5 : 4) && c->_undrawn == 2 * gone && !c->_queue->_coming && completed->_released == 1;
    printf("%s %s: %s\n", ok ? "ok  " : "FAIL", name, seen);
    failed |= !ok;
    on_its_way = 0, lost = 0;
}
/* a large frame: the app hears of it first, then it comes back and is presented, and only then others may use its surface */
static void check_large(int telling_too, const char *want) {
    MalumAppCommands *c = make("MalumAppCommands");
    struct ma_order_use use = {7, 1};
    Handler *completed = make("Handler");
    completed->_name = "completed";
    on_its_way = 3;
    c->_uses = &use, c->_status = 2, c->_n = 16, c->_npresent = 1, c->_present[0] = make("Thing"), c->_queue = make("MalumAppQueue");
    c->_held = make("Thing"), c->_queue->_telling = (uint32_t)telling_too;
    [c __waitUntilCompletedAsync:completed];
    ma_order_add(&c->_order, &c->_queue->_stalled, c->_uses, 1);
    seen[0] = 0;
    held = telling_too, [c execute], held = 0;
    const int ok = !strcmp(seen, want) && c->_status == 4 && !c->_queue->_coming && !c->_queue->_outs && c->_queue->_telling == (uint32_t)telling_too &&
                   completed->_released == 1 && c->_done == 1 && c->_gone == 1 && c->_freed == 1 && !gOrder.first;
    printf("%s a large frame%s: %s\n", ok ? "ok  " : "FAIL", telling_too ? " while a scheduled handler runs" : "", seen);
    failed |= !ok;
    on_its_way = 0;
}
/* whether the app may have written memory after the commit of a command buffer that waited for an event */
static void check_event(const char *name, uint32_t commit, uint32_t until, uint32_t waited, uint32_t want) {
    MalumAppCommands *c = make("MalumAppCommands");
    Event *e = make("Event"), *next = make("Event");
    c->_status = 2, c->_n = 16, c->_commitNo = commit, c->_queue = make("MalumAppQueue"), c->_queue->_waited = waited;
    c->_nacts = 1, c->_acts[0] = (struct app_act){8, 0, e, 0};
    e->_until = until;
    [c execute];
    MalumAppCommands *after = make("MalumAppCommands"); /* on the same queue, so it passes on what this one waited for */
    after->_status = 2, after->_n = 16, after->_commitNo = commit + 1, after->_queue = c->_queue;
    after->_nacts = 1, after->_acts[0] = (struct app_act){16, 1, next, 1};
    [after execute];
    const uint32_t last = (int32_t)(until - commit) > 1 ? until : commit + 1;
    const int ok = c->_waited == want && after->_waited == want && next->_until == last;
    printf("%s %s: waited %u, next signal until %u\n", ok ? "ok  " : "FAIL", name, c->_waited, next->_until);
    failed |= !ok;
}
int main(void) {
    [make("CAMetalDrawable") texture]; /* GCC's libobjc can only hook a class that has been used */
    check("draws into a surface", 1, 1, -1, 0, "run scheduled present completed");
    check("only reads a surface", 1, 0, -1, 0, "scheduled run(scheduled) present completed");
    check("no surface", 0, 1, -1, 0, "scheduled run(scheduled) present completed");
    check("waits for a past event", 1, 1, 0, 0, "run run scheduled present completed");
    check("waits for an app that waits for it", 1, 1, 0, 1, "run wait scheduled run(scheduled) present completed"); /* wait: nothing of its own queue is on its way any more */
    check("signals an event", 1, 1, 1, 1, "run signal run scheduled present completed");
    check_held();
    check_turn("nothing is still to come", 0, "scheduled run(scheduled) present");
    check_turn("an earlier one's results are still to come", 1, "behind: scheduled run(scheduled) behind: present");
    sent_only = 1;
    check("waits for work that the renderer has", 1, 1, 0, 1, "run run results scheduled present completed");
    sent_only = 1;
    uint32_t other = 0;
    const struct ma_order_use its = {7, 1};
    struct ma_order theirs;
    ma_order_add(&theirs, &other, &its, 1), other = both = 1; /* it draws into the same surface, and is itself waiting */
    check("the same, with a surface that both use", 1, 1, 0, 1, "run wait scheduled run(scheduled) present(others still wait) completed");
    ma_order_done(&theirs), both = 0;
    sent_only = 0;
    check_event("signaled by an earlier command buffer", 5, 3, 0, 0);
    check_event("signaled by the app or a later command buffer", 5, 9, 0, 1);
    check_event("the same past the numbers' end", 0xfffffffe, 4, 0, 1);
    check_event("an earlier one waited", 5, 3, 1, 1);
    check_later("results come later, a signal at the end", 16, 0, "run sent came back signal present completed");
    check_later("results come later, a signal in the middle", 8, 0, "run signal run came back present completed");
    check_later("results never come", 16, 1, "run sent came back signal present completed");
    check_large(0, "run came back completed brought present");
    check_large(1, "run came back completed brought present");
    check_first("starts with that wait", 16, 1, "behind: results scheduled run(scheduled) behind: present completed");
    check_first("the same, without a scheduled handler", 16, 0, "behind: results run(scheduled) behind: present completed");
    check_first("the same without work", 0, 1, "behind: results scheduled behind: present completed");
    /* an app that calls the drawable's own present, as MoltenVK does */
    const int direct = getenv("WINDFALL_DIRECT") != NULL;
    for (int sent = 0; sent < 2; sent++) {
        MalumAppCommands *c = make("MalumAppCommands");
        CAMetalDrawable *d = make("CAMetalDrawable");
        MalumAppTexture *t = d->_texture = make("MalumAppTexture");
        Handler *h = make("Handler");
        h->_name = "scheduled", h->_drawable = d;
        t->_id = 9, t->_sent = direct && sent; /* already sent with the command buffer's own work */
        struct ma_order_use use = {7, 1};
        c->_uses = &use, c->_status = 2, c->_n = 16, c->_queue = make("MalumAppQueue");
        [c addScheduledHandler:h];
        ma_order_add(&c->_order, &c->_queue->_stalled, c->_uses, 1);
        seen[0] = 0;
        [c execute];
        [d present]; /* the next frame: its mark is gone */
        const char *want = !direct ? "run scheduled present present" : sent ? "run scheduled present show present"
                                                                            : "run scheduled show present show present";
        int ok = !strcmp(seen, want);
        printf("%s presents by itself, direct %d, sent %d: %s\n", ok ? "ok  " : "FAIL", direct, sent, seen);
        failed |= !ok;
        control.frames = !direct, app_hook_present(); /* either has the plug-in ask */
        t->_surface = t; /* a surface whose texels stay on the card, twice, and come back when the monitor has no use for them */
        seen[0] = 0;
        reply.how = MA_SHOWN_KEEPS, [d present];
        reply.how = MA_SHOWN | MA_SHOWN_KEEPS, [d present];
        ok = t->_kept != 0;
        reply.how = 0, [d present];
        control.frames = 0;
        [d present];
        ok &= !t->_kept && !strcmp(seen, direct ? "keep present keep present keep back present keep present"
                                                       : "keep present keep present keep back present present");
        printf("%s ... kept on the card: %s\n", ok ? "ok  " : "FAIL", seen);
        failed |= !ok;
        seen[0] = 0; /* the desktop takes them from VRAM, then no longer */
        reply = (struct ma_shown){MA_SHOWN | MA_SHOWN_KEEPS, 256, 77};
        t->_w = 3, t->_h = 2, t->_pf = 80, control.frames = 1;
        [d present];
        control.frames = 0, reply = (struct ma_shown){0, 0, 0};
        [d present];
        [d present];
        ok = !t->_kept && !strcmp(seen, direct ? "keep placed changed present keep back present keep present"
                                               : "keep placed changed present keep back present present");
        printf("%s ... for the desktop: %s\n", ok ? "ok  " : "FAIL", seen);
        failed |= !ok;
    }
    return failed;
}
