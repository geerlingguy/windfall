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
static void app_log(const char *what) { (void)what; note("gave-up"); }
#define ravyn_invoke_block1(block, arg) ((void)(arg), note(locked ? "locked" : ((Handler *)(block))->_name))
#define dispatch_async(queue, block) (block)()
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
@interface Handler : Object { @public const char *_name; int _released; } @end
@implementation Handler
- (void)release { _released++; }
- (id)copy { return self; }
@end
@interface Thing : Object { @public void *_surface; } @end
@implementation Thing
- (BOOL)respondsToSelector:(SEL)s { return class_respondsToSelector(object_getClass(self), s); }
- (void)present { note(gOrder.first ? "present(others still wait)" : "present"); }
@end
@interface MalumAppTexture : Thing @end
@implementation MalumAppTexture
- (int)iosurfacePlane { return 0; }
@end
/* signaled by an app that first waits for the command buffer to be scheduled */
@interface Event : Thing @end
@implementation Event
- (BOOL)wait:(uint64_t)v ms:(uint64_t)ms { return v == 0 || strstr(seen, "scheduled") != NULL; }
- (void)setSignaledValue:(uint64_t)v { note("signal"); }
@end

@interface Queue : Object { @public uint32_t _stalled; id _tell; } @end
@implementation Queue
@end

struct app_act { size_t at; int kind; Event *event; uint64_t value; };
@interface MalumAppCommands : Object {
@public
    pthread_t _thread;
    double _start, _end;
    int _status, _npresent, _done, _freed;
    unsigned _nrefs, _nacts;
    size_t _n;
    struct app_handlers _scheduled, _completed;
    AppLock _handlers;
    id _present[1], _error;
    Thing *_refs[2];
    uint8_t _wrote[2];
    struct app_act _acts[1];
    struct ma_order _order;
    Queue *_queue;
}
@end
@implementation MalumAppCommands
- (void)runFrom:(size_t)from to:(size_t)to { if (from != to) note(_status == 2 ? "run" : "run(scheduled)"); }
- (void)busy:(int)by { if (by == -1 && _status >= 4) _freed++; } /* its textures are done only when it is */
#include "execute.inc"
@end

static id make(const char *class) { return class_createInstance(objc_getClass(class), 0); }
static int failed;
static void check(const char *name, int surface, int wrote, int kind, uint64_t value, const char *want) {
    MalumAppCommands *c = make("MalumAppCommands");
    Event *e = make("Event");
    MalumAppTexture *t = make("MalumAppTexture");
    t->_surface = surface ? t : NULL;
    c->_refs[0] = make("Thing"), c->_wrote[0] = 1; /* a buffer, written */
    c->_refs[1] = t, c->_wrote[1] = wrote, c->_nrefs = 2;
    c->_status = 2, c->_npresent = 1, c->_present[0] = t, c->_n = 16;
    Handler *scheduled = make("Handler"), *completed = make("Handler");
    scheduled->_name = "scheduled", completed->_name = "completed";
    [c addScheduledHandler:scheduled];
    [c __waitUntilCompletedAsync:completed]; /* what Swift's `await completed()` calls */
    if (kind >= 0) c->_nacts = 1, c->_acts[0] = (struct app_act){8, kind, e, value};
    c->_queue = make("Queue");
    ma_order_add(&c->_order, &c->_queue->_stalled, &(struct ma_order_use){7, wrote}, surface);
    seen[0] = 0;
    [c execute];
    int ok = !strcmp(seen, want) && c->_status == 4 && c->_freed == 1 && !c->_queue->_stalled &&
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
int main(void) {
    check("draws into a surface", 1, 1, -1, 0, "run scheduled present completed");
    check("only reads a surface", 1, 0, -1, 0, "scheduled run(scheduled) present completed");
    check("no surface", 0, 1, -1, 0, "scheduled run(scheduled) present completed");
    check("waits for a past event", 1, 1, 0, 0, "run run scheduled present completed");
    check("waits for an app that waits for it", 1, 1, 0, 1, "run scheduled run(scheduled) present completed");
    check("signals an event", 1, 1, 1, 1, "run signal run scheduled present completed");
    return failed;
}
