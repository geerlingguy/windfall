// SPDX-License-Identifier: MIT
#pragma once
// Which client uses which of the card's compute queues, and what runs there (docs/gpu-queues.md). The queues run beside the
// graphics ring and beside each other, so a long buffer in one stops nobody else. No kernel calls:
// ci/kernel/turns_test.cpp runs it as it is.
#include "windfall_abi.h"

namespace windfall {

// Fits in the ring with every packet around it, so the ring is never full. The Metal device has two in flight.
constexpr unsigned kQueueJobs = 32;

struct QueueJob {
    const void *client; // null: gone
    uint32_t ticket, position;
};
struct ComputeQueue {
    QueueJob jobs[kQueueJobs]; // in the queue's order
    uint32_t first, count, users;
    uint32_t position; // of its newest buffer: what the fence writes
    uint64_t wptr;
    bool leftovers; // memory of clients that are gone is still in use here
};
struct ComputeQueues {
    ComputeQueue queue[WF_QUEUES_MAX];
    uint32_t count, kick, a, b; // WF_QUEUES()
    uint32_t seen;              // hands out equal queues in turn
};

// The queue with the least to do, for a new client.
inline uint32_t queue_pick(ComputeQueues &c) {
    const uint32_t from = c.seen++ % c.count;
    uint32_t pick = from;
    for (uint32_t i = 1; i < c.count; ++i) {
        const uint32_t k = (from + i) % c.count;
        if (c.queue[k].users + c.queue[k].count < c.queue[pick].users + c.queue[pick].count) pick = k;
    }
    ++c.queue[pick].users;
    return pick;
}

inline void queue_add(ComputeQueue &q, const void *client, uint32_t ticket) {
    q.jobs[(q.first + q.count++) % kQueueJobs] = {client, ticket, ++q.position};
}

// The queue's fence stands at `position`. True when the memory of clients that are gone is free now.
inline bool queue_reached(ComputeQueue &q, uint32_t position) {
    while (q.count && int32_t(q.jobs[q.first].position - position) <= 0) q.first = (q.first + 1) % kQueueJobs, --q.count;
    if (!q.leftovers) return false;
    for (uint32_t i = 0; i < q.count; ++i)
        if (!q.jobs[(q.first + i) % kQueueJobs].client) return false;
    q.leftovers = false;
    return true;
}

// The client is gone, but what it submitted can't be taken back. True when some of it still runs.
inline bool queue_leave(ComputeQueue &q, const void *client) {
    bool runs = false;
    if (q.users) --q.users;
    for (uint32_t i = 0; i < q.count; ++i) {
        QueueJob &j = q.jobs[(q.first + i) % kQueueJobs];
        if (j.client == client) j.client = nullptr, runs = true;
    }
    q.leftovers = q.leftovers || runs;
    return runs;
}

inline bool queue_pending(const ComputeQueues &c, uint32_t ticket) {
    for (const ComputeQueue &q : c.queue)
        for (uint32_t i = 0; i < q.count; ++i)
            if (q.jobs[(q.first + i) % kQueueJobs].ticket == ticket) return true;
    return false;
}

// Every submission of the client's up to this ticket is done; `newest`: the last ticket given out.
inline uint32_t queue_done(const ComputeQueue &q, const void *client, uint32_t newest) {
    for (uint32_t i = 0; i < q.count; ++i) {
        const QueueJob &j = q.jobs[(q.first + i) % kQueueJobs];
        if (j.client == client) return j.ticket - 1;
    }
    return newest;
}

} // namespace windfall
