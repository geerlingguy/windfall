/*
 * SPDX-License-Identifier: MIT
 * A malloc zone of its own for a thread that builds pipelines. On the Astra, macOS's shared zone kept up to 30 GB of what
 * two or more such threads had freed, and nothing gives it back. These take the place of libSystem's functions for all
 * that is linked into the renderer, Mesa too; free() finds a block's zone by itself, from any thread.
 */
#pragma once
#include <errno.h>
#include <malloc/malloc.h>
#include <stddef.h>

static __thread malloc_zone_t *own_zone;
/* for the rest of this thread's life; the zone stays, as other threads use what it made */
static void zone_for_this_thread(void) { own_zone = malloc_create_zone(0, 0); }
static malloc_zone_t *zone_now(void) { return own_zone ? own_zone : malloc_default_zone(); }

void *zoned_malloc(size_t n) __asm__("_malloc");
void *zoned_calloc(size_t n, size_t each) __asm__("_calloc");
void *zoned_realloc(void *p, size_t n) __asm__("_realloc");
int zoned_memalign(void **p, size_t align, size_t n) __asm__("_posix_memalign");

void *zoned_malloc(size_t n) { return malloc_zone_malloc(zone_now(), n); }
void *zoned_calloc(size_t n, size_t each) { return malloc_zone_calloc(zone_now(), n, each); }
void *zoned_realloc(void *p, size_t n) {
    malloc_zone_t *z = p ? malloc_zone_from_ptr(p) : NULL;
    return malloc_zone_realloc(z ? z : zone_now(), p, n ? n : 1);
}
int zoned_memalign(void **p, size_t align, size_t n) {
    if (align < sizeof(void *) || align & (align - 1)) return EINVAL;
    void *made = malloc_zone_memalign(zone_now(), align, n);
    if (!made) return ENOMEM;
    *p = made;
    return 0;
}
