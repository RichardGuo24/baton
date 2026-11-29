#include "baton/lease_heap.h"

namespace baton {

// The heap answers one question cheaply: "which lease runs out first?" The event loop asks it
// every iteration (to set its epoll_wait timeout), so that has to be O(1). A sorted container
// like std::set would also work, but a heartbeat would then have to find and erase the old
// entry. With a heap we never erase from the middle: a heartbeat just pushes a newer entry, and
// the old one is recognized as stale and skipped when it reaches the top ("lazy deletion").
//
// Costs: push O(log n), next_expiry O(1), pop O(log n) per entry. The price of lazy deletion is
// that the heap can hold several entries per task (one per heartbeat since the last pop), at
// most lease / heartbeat interval + 1 of them, so about 4 per task with the defaults.
//
// std::priority_queue is a max-heap by default; std::greater<> (declared in the header) turns it
// into a min-heap ordered by LeaseEntry::operator>, i.e. by expiry.

void LeaseHeap::push(TimeMs expiry, TaskId task, uint64_t gen) {
    heap_.push(LeaseEntry{expiry, task, gen});
}

std::optional<TimeMs> LeaseHeap::next_expiry() const {
    // This may be a stale entry's expiry. That's fine: the worst case is that the loop wakes up
    // early, finds nothing actually expired, and goes back to sleep until the next entry.
    if (heap_.empty()) return std::nullopt;
    return heap_.top().expiry;
}

std::vector<LeaseEntry> LeaseHeap::pop_due(TimeMs now) {
    // "Due" means expiry <= now: a lease that expires at exactly `now` has run out. The top is
    // always the earliest, so we stop at the first entry still in the future. Entries come out
    // earliest first. Replay doesn't depend on this order: each expiry is logged as its own
    // record, so replay applies them in the order they were logged, not by asking the heap.
    std::vector<LeaseEntry> due;
    while (!heap_.empty() && heap_.top().expiry <= now) {
        due.push_back(heap_.top());
        heap_.pop();
    }
    return due;
}

}  // namespace baton
