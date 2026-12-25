/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Built and run by test_app_present.sh */
#include <objc/Object.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef unsigned long NSUInteger;
static char seen[256]; /* what happened, in order */
static void note(const char *what) { strcat(strcat(seen, seen[0] ? " " : ""), what); }
static double app_now(void) { return 0; }
static void app_log(const char *what) { (void)what; note("gave-up"); }
#define ravyn_invoke_block1(block, arg) ((void)(block), note("scheduled"))
#define dispatch_async(...) ((void)0)

#define MA_ORDER_LOCK() ((void)0)
#define MA_ORDER_UNLOCK() ((void)0)
#define MA_ORDER_SLEEP(at, seen, ns) ((void)(seen))
#define MA_ORDER_WAKE(at) ((void)0)
#define MA_ORDER_NOW() 0
#include "../metal/malum_app_order.h"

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

@interface Queue : Object { @public uint32_t _stalled; } @end
@implementation Queue
@end

struct app_act { size_t at; int kind; Event *event; uint64_t value; };
@interface Commands : Object {
@public
    pthread_t _thread;
    double _start, _end;
    int _status, _nsched, _npresent, _done, _ncomp, _freed;
    unsigned _nrefs, _nacts;
    size_t _n;
    id _scheduled[1], _completed[1], _present[1], _error;
    Thing *_refs[2];
    uint8_t _wrote[2];
    struct app_act _acts[1];
    struct ma_order _order;
    Queue *_queue;
}
@end
@implementation Commands
- (void)runFrom:(size_t)from to:(size_t)to { if (from != to) note(_status == 2 ? "run" : "run(scheduled)"); }
- (void)busy:(int)by { if (by == -1 && _status >= 4) _freed++; } /* its textures are done only when it is */
#include "execute.inc"
@end

static id make(const char *class) { return class_createInstance(objc_getClass(class), 0); }
static int failed;
static void check(const char *name, int surface, int wrote, int kind, uint64_t value, const char *want) {
    Commands *c = make("Commands");
    Event *e = make("Event");
    MalumAppTexture *t = make("MalumAppTexture");
    t->_surface = surface ? t : NULL;
    c->_refs[0] = make("Thing"), c->_wrote[0] = 1; /* a buffer, written */
    c->_refs[1] = t, c->_wrote[1] = wrote, c->_nrefs = 2;
    c->_status = 2, c->_nsched = c->_npresent = 1, c->_present[0] = t, c->_n = 16;
    if (kind >= 0) c->_nacts = 1, c->_acts[0] = (struct app_act){8, kind, e, value};
    c->_queue = make("Queue");
    ma_order_add(&c->_order, &c->_queue->_stalled, &(struct ma_order_use){7, wrote}, surface);
    seen[0] = 0;
    [c execute];
    int ok = !strcmp(seen, want) && c->_status == 4 && c->_freed == 1 && !c->_queue->_stalled;
    printf("%s %s: %s\n", ok ? "ok  " : "FAIL", name, seen);
    failed |= !ok;
}
int main(void) {
    check("draws into a surface", 1, 1, -1, 0, "run scheduled present");
    check("only reads a surface", 1, 0, -1, 0, "scheduled run(scheduled) present");
    check("no surface", 0, 1, -1, 0, "scheduled run(scheduled) present");
    check("waits for a past event", 1, 1, 0, 0, "run run scheduled present");
    check("waits for an app that waits for it", 1, 1, 0, 1, "run scheduled run(scheduled) present");
    check("signals an event", 1, 1, 1, 1, "run signal run scheduled present");
    return failed;
}
