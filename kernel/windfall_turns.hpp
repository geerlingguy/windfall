// SPDX-License-Identifier: MIT
#pragma once
// Which client's indirect buffer goes to the card next (docs/gpu-queues.md). The card runs one graphics ring in order and
// can't interrupt a buffer, so what waits in that ring decides how long the desktop waits. Each client has a queue here,
// and little of it is in the ring at a time. No kernel calls: ci/kernel/turns_test.cpp runs it as it is.
#include <stdint.h>

namespace windfall {

constexpr unsigned kTurnQueues = 64, kTurnHeld = 128, kTurnRunning = 256;
// Work of ordinary clients in the ring at once, by estimate; always at least one buffer. Enough for the thread that adds
// more to be late, and little enough that the desktop's next buffer gets its turn soon.
constexpr uint32_t kTurnSharedUs = 2000, kTurnAloneUs = 20000;
constexpr uint64_t kTurnRecentUs = 250000; // a client counts as active this long after its last submission

struct TurnJob {
    uint64_t ib, submitted;
    uint32_t dwords, ticket;
};
struct TurnQueue {
    const void *client; // null: free, once nothing of it runs
    uint64_t last;      // when it last submitted
    uint64_t served;    // counts up: the queue that was served longest ago is next
    uint32_t estimate;  // microseconds one of its buffers takes; 0: none has ended yet
    uint16_t head, count, running;
    bool urgent;
    TurnJob held[kTurnHeld];
};
struct TurnRun {
    uint64_t submitted, started;
    uint32_t ticket, position, estimate;
    uint16_t queue;
    bool urgent;
};
struct TurnStats {
    uint64_t jobs, queuedUs, longestUs, gpuUs;
};
struct Turns {
    TurnQueue queues[kTurnQueues];
    TurnRun running[kTurnRunning]; // in the ring's order
    uint32_t first, runs;
    uint32_t position; // of the newest buffer in the ring: what its fence writes
    uint32_t held;
    uint64_t served, finished; // when the ring's last buffer was seen to end
    TurnStats stats[2];        // ordinary, urgent
    bool off;                  // first come, first served, as without this file
};

inline uint32_t turn_estimate(const TurnQueue &q) { return q.estimate ? q.estimate : kTurnAloneUs; }

inline bool turn_after(uint32_t a, uint32_t b) { return int32_t(a - b) > 0; }

// The client's queue, or null when every one is taken.
inline TurnQueue *turn_queue(Turns &t, const void *client) {
    TurnQueue *pick = nullptr;
    for (TurnQueue &q : t.queues) {
        if (q.client == client) return &q;
        if (q.running || q.count) continue;
        if (!pick || (pick->client && (!q.client || q.last < pick->last))) pick = &q;
    }
    if (!pick) return nullptr;
    pick->client = client;
    pick->last = 0;
    pick->estimate = 0;
    pick->head = 0;
    return pick;
}

// False when the client has to wait: too much of its work is held already.
inline bool turn_add(Turns &t, const void *client, const TurnJob &job, bool urgent) {
    TurnQueue *q = turn_queue(t, client);
    if (!q || q->count == kTurnHeld) return false;
    q->urgent = urgent;
    q->last = job.submitted;
    q->held[(q->head + q->count++) % kTurnHeld] = job;
    ++t.held;
    return true;
}

// The queue whose oldest buffer goes into the ring now, or null: nothing is held, or it waits for its turn.
inline TurnQueue *turn_next(Turns &t, uint64_t now) {
    if (!t.held || t.runs == kTurnRunning) return nullptr;
    unsigned active = 0;
    uint32_t others = 0; // microseconds of ordinary clients' work in the ring
    bool any = false;
    for (const TurnQueue &q : t.queues)
        if (q.client && (q.count || q.running || (q.last && now - q.last < kTurnRecentUs))) ++active;
    for (uint32_t i = 0; i < t.runs; ++i) {
        const TurnRun &r = t.running[(t.first + i) % kTurnRunning];
        if (!r.urgent) others += r.estimate, any = true;
    }
    const uint32_t most = active > 1 ? kTurnSharedUs : kTurnAloneUs;
    TurnQueue *pick = nullptr;
    for (TurnQueue &q : t.queues) {
        if (!q.count) continue;
        if (t.off) {
            if (!pick || turn_after(pick->held[pick->head].ticket, q.held[q.head].ticket)) pick = &q;
            continue;
        }
        if (!q.urgent && any && others + turn_estimate(q) > most) continue;
        if (!pick || (q.urgent != pick->urgent ? q.urgent : q.served < pick->served)) pick = &q;
    }
    return pick;
}

// That queue's oldest buffer is in the ring, at t.position + 1.
inline void turn_started(Turns &t, TurnQueue &q, uint64_t now) {
    const TurnJob &j = q.held[q.head];
    TurnRun &r = t.running[(t.first + t.runs++) % kTurnRunning];
    r = {j.submitted, now, j.ticket, ++t.position, turn_estimate(q), uint16_t(&q - t.queues), q.urgent};
    q.head = uint16_t((q.head + 1) % kTurnHeld);
    --q.count;
    --t.held;
    ++q.running;
    q.served = ++t.served;
}

// The ring's fence stands at `position`.
inline void turn_reached(Turns &t, uint32_t position, uint64_t now) {
    uint32_t done = 0;
    while (done < t.runs && !turn_after(t.running[(t.first + done) % kTurnRunning].position, position)) ++done;
    if (!done) return;
    // Seen together, they share the time since the one before them ended
    const uint64_t first = t.running[t.first].started;
    uint64_t start = first > t.finished ? first : t.finished;
    const uint64_t each = (now - start) / done;
    const uint32_t took = each > 1000000 ? 1000000 : uint32_t(each);
    for (uint32_t i = 0; i < done; ++i, start += each) {
        const TurnRun &r = t.running[t.first];
        TurnQueue &q = t.queues[r.queue];
        TurnStats &s = t.stats[r.urgent];
        const uint64_t from = start > r.submitted ? start - r.submitted : 0;
        ++s.jobs;
        s.queuedUs += from;
        s.gpuUs += each;
        if (from > s.longestUs) s.longestUs = from;
        // Up at once, down slowly: a client's buffers differ, and one long one is what the desktop would wait for
        q.estimate = took >= q.estimate ? took + !took : q.estimate - (q.estimate - took) / 8;
        --q.running;
        t.first = (t.first + 1) % kTurnRunning;
        --t.runs;
    }
    t.finished = now;
}

// The client is gone: what it still had waiting never runs.
inline void turn_drop(Turns &t, const void *client) {
    for (TurnQueue &q : t.queues)
        if (q.client == client) {
            t.held -= q.count;
            q.count = 0;
            q.client = nullptr;
        }
}

inline bool turn_pending(const Turns &t, uint32_t ticket) {
    for (uint32_t i = 0; i < t.runs; ++i)
        if (t.running[(t.first + i) % kTurnRunning].ticket == ticket) return true;
    for (const TurnQueue &q : t.queues)
        for (unsigned i = 0; i < q.count; ++i)
            if (q.held[(q.head + i) % kTurnHeld].ticket == ticket) return true;
    return false;
}

// Every submission of the client's up to this ticket is done; `newest`: the last ticket given out.
inline uint32_t turn_done(const Turns &t, const void *client, uint32_t newest) {
    for (uint32_t i = 0; i < t.runs; ++i) {
        const TurnRun &r = t.running[(t.first + i) % kTurnRunning];
        if (t.queues[r.queue].client == client) return r.ticket - 1;
    }
    for (const TurnQueue &q : t.queues)
        if (q.client == client && q.count) return q.held[q.head].ticket - 1;
    return newest;
}

} // namespace windfall
