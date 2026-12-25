/* SPDX-License-Identifier: MIT */
/* The kernel module's allocator behind WF_SEL_ALLOC and WF_SEL_FREE: which part of VRAM, or of the host window, each
 * client has. No kernel calls, so that radeonsi/test/fake_card.c runs the same code. Callers hold the lock. */
#ifndef WINDFALL_BLOCKS_H
#define WINDFALL_BLOCKS_H

#include "windfall_abi.h"

struct wf_block {
    uint64_t offset, size;
    const void *owner; /* the user client */
};
#define WF_MAX_BLOCKS 4096u /* every client together (WindowServer keeps hundreds of small buffers) */
#define WF_KEPT_BLOCKS 256u /* of them, not for WF_ALLOC_TOP */

/* size bytes in [lo, hi) for the client: the first gap that fits, or with top, the end of the last one. The list is
 * sorted by offset. 0 when there is no room. */
static inline int wf_blocks_alloc(struct wf_block *b, uint32_t *count, const void *owner, uint64_t size, uint64_t lo,
                                  uint64_t hi, int top, uint64_t *offset) {
    const uint32_t most = top ? WF_MAX_BLOCKS - WF_KEPT_BLOCKS : WF_MAX_BLOCKS;
    if (!size || hi < lo || size > hi - lo || *count >= most) return 0;
    uint32_t i; /* the new block's place in the list */
    uint64_t at;
    if (top) {
        uint64_t end = hi;
        i = *count;
        while (i && b[i - 1].offset >= hi) --i;
        for (; i && b[i - 1].offset + b[i - 1].size + size > end; --i) {
            end = b[i - 1].offset;
            if (end < lo + size) return 0;
        }
        at = end - size;
    } else {
        at = lo;
        i = 0;
        while (i < *count && b[i].offset < lo) ++i;
        for (; i < *count && b[i].offset < hi && b[i].offset - at < size; ++i) at = b[i].offset + b[i].size;
        if (hi - at < size) return 0;
    }
    for (uint32_t j = (*count)++; j > i; --j) b[j] = b[j - 1];
    b[i].offset = at;
    b[i].size = size;
    b[i].owner = owner;
    *offset = at;
    return 1;
}

/* Frees the client's block at offset, or with all, every block it holds. */
static inline void wf_blocks_free(struct wf_block *b, uint32_t *count, const void *owner, uint64_t offset, int all) {
    uint32_t kept = 0;
    for (uint32_t i = 0; i < *count; ++i)
        if (b[i].owner != owner || (!all && b[i].offset != offset)) b[kept++] = b[i];
    *count = kept;
}

/* Every block of one owner's becomes another's. */
static inline void wf_blocks_give(struct wf_block *b, uint32_t count, const void *from, const void *to) {
    for (uint32_t i = 0; i < count; ++i)
        if (b[i].owner == from) b[i].owner = to;
}

#endif
