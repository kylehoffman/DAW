// C1 publication protocol: single-producer atomic pointer swap; reclamation
// via a hazard pointer (single RT reader).
//
// Why not simpler schemes (documented because we tried them):
//  - publish-side grace period: under an edit storm publishes outpace
//    callbacks; a snapshot can be freed mid-read. Use-after-free.
//  - RT retires the previous pointer when it sees a new one: snapshots the
//    RT thread never observed (replaced between callbacks) are never
//    retired. Unbounded leak under storm.
// The hazard pointer solves both: the RT thread advertises exactly what it
// is reading; the publisher defers deletion of anything advertised.
//
// RT guarantees: acquire() is lock-free, allocation-free, and wait-free in
// practice (the re-check loop only retries if a publish landed between the
// load and the hazard store — bounded by publish rate, no unbounded spin).
#pragma once

#include "Snapshot.h"
#include <atomic>
#include <cassert>
#include <vector>

namespace daw::engine
{

class SnapshotExchange
{
public:
    SnapshotExchange() : current_(new Snapshot()) {}

    ~SnapshotExchange()
    {
        for (const Snapshot* s : deferred_) delete s;
        delete current_.load();
    }

    // ---- message thread ----------------------------------------------------

    /** Publish a new snapshot (takes ownership). Never blocks the RT thread. */
    void publish(const Snapshot* next)
    {
        assert(next != nullptr);
        // seq_cst throughout the publish/advertise handshake: this is a
        // StoreLoad (Dekker-style) pattern — publisher must see the RT
        // hazard store OR the RT re-check must see the new current. Plain
        // release/acquire does not guarantee either side wins; seq_cst does.
        const Snapshot* prev = current_.exchange(next);
        reclaim(prev);
        // sweep previously deferred snapshots that are now unadvertised
        const Snapshot* hazard = hazard_.load();
        for (size_t i = 0; i < deferred_.size();)
        {
            if (deferred_[i] != hazard)
            {
                delete deferred_[i];
                deferred_[i] = deferred_.back();
                deferred_.pop_back();
            }
            else
                ++i;
        }
    }

    /** Message thread, only after the device callback is fully stopped:
        clears the RT advertisement and reclaims everything outstanding. */
    void rtStopped()
    {
        hazard_.store(nullptr, std::memory_order_release);
        for (const Snapshot* s : deferred_) delete s;
        deferred_.clear();
    }

    /** Number of snapshots awaiting reclamation (test/telemetry hook). */
    size_t deferredCount() const { return deferred_.size(); }

    // ---- RT thread ---------------------------------------------------------

    /** Load the current snapshot at callback entry and use it for the whole
        callback (C1). Standard hazard-pointer protocol: advertise, re-check. */
    const Snapshot* acquire() noexcept
    {
        const Snapshot* s = current_.load();
        for (;;)
        {
            hazard_.store(s);                    // seq_cst: see publish() note
            const Snapshot* check = current_.load(); // seq_cst re-check
            if (check == s)
                return s; // advertised before it could be reclaimed
            s = check;
        }
    }

private:
    void reclaim(const Snapshot* prev)
    {
        if (prev == hazard_.load())
            deferred_.push_back(prev); // RT is (or may be) reading it
        else
            delete prev; // unreachable via current_ and not advertised
    }

    std::atomic<const Snapshot*> current_;
    std::atomic<const Snapshot*> hazard_ { nullptr };  // RT's in-use pointer
    std::vector<const Snapshot*> deferred_;            // message thread only
};

} // namespace daw::engine
