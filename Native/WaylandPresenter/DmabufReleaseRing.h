/*
 * DmabufReleaseRing.h — bounds the number of in-flight dma-buf file descriptors.
 *
 * The Unity sender exports each captured RT as a dma-buf and hands its fd to the
 * presenter. Without a bound, a fast producer (or a stalled presenter) could make
 * fds pile up until the process hits its descriptor limit. This ring keeps at most
 * kCapacity buffers in flight and owns their fd lifecycle: tryAcquire() takes
 * ownership of an fd, release() closes it. When the ring is full and a new frame
 * arrives, the oldest in-flight buffer is dropped (its fd closed) so descriptor
 * count stays bounded — the policy is "prefer dropping oldest unreleased."
 *
 * The ring is deliberately small, dependency-free, and header-only so it can be
 * unit-tested in isolation (see ring-test.cpp) and reused without dragging in
 * Qt or EGL. Sequence numbers are monotonically increasing, so "oldest"
 * is simply the smallest in-flight seq.
 */
#ifndef MATEE_DMABUF_RELEASE_RING_H
#define MATEE_DMABUF_RELEASE_RING_H

#include <cstdint>
#include <unistd.h> // ::close

namespace matee {

class DmabufReleaseRing {
public:
    // Triple buffer: at most three dma-bufs in flight at once.
    static constexpr int kCapacity = 3;

    // Take ownership of `fd` on behalf of frame `seq`. On success the ring owns
    // the fd and will close it in release()/on drop. Returns false (and does NOT
    // take the fd) when `seq` is already in flight — the caller should still close
    // the duplicate fd so it does not leak.
    //
    // When the ring is full, the oldest in-flight buffer (smallest seq) is dropped:
    // its fd is closed and its slot reused for the new frame. Returns true.
    bool tryAcquire(uint64_t seq, int fd);

    // Release the buffer for `seq`: close its fd and free the slot. Returns true
    // if `seq` was in flight, false if it was not (nothing to close).
    bool release(uint64_t seq);

    // Number of buffers currently in flight (fds owned by the ring).
    int inFlightCount() const;

    // True if `seq` is currently in flight.
    bool isInFlight(uint64_t seq) const;

private:
    struct Slot {
        uint64_t seq = 0;
        int fd = -1;
        bool occupied = false;
    };
    Slot slots_[kCapacity] = {};
};

// ---- inline definitions (header-only so the ring is trivially testable) ----

inline bool DmabufReleaseRing::tryAcquire(uint64_t seq, int fd)
{
    // Duplicate seq already in flight: reject, caller must close the dup fd.
    for (int i = 0; i < kCapacity; ++i)
        if (slots_[i].occupied && slots_[i].seq == seq)
            return false;

    // Find a free slot.
    for (int i = 0; i < kCapacity; ++i)
        if (!slots_[i].occupied) {
            slots_[i].seq = seq;
            slots_[i].fd = fd;
            slots_[i].occupied = true;
            return true;
        }

    // Full: drop the oldest (smallest seq) to bound descriptor count.
    int oldest = 0;
    for (int i = 1; i < kCapacity; ++i)
        if (slots_[i].seq < slots_[oldest].seq)
            oldest = i;
    if (slots_[oldest].fd >= 0)
        ::close(slots_[oldest].fd); // drop oldest unreleased
    slots_[oldest].seq = seq;
    slots_[oldest].fd = fd;
    slots_[oldest].occupied = true;
    return true;
}

inline bool DmabufReleaseRing::release(uint64_t seq)
{
    for (int i = 0; i < kCapacity; ++i)
        if (slots_[i].occupied && slots_[i].seq == seq) {
            if (slots_[i].fd >= 0)
                ::close(slots_[i].fd);
            slots_[i].seq = 0;
            slots_[i].fd = -1;
            slots_[i].occupied = false;
            return true;
        }
    return false;
}

inline int DmabufReleaseRing::inFlightCount() const
{
    int n = 0;
    for (int i = 0; i < kCapacity; ++i)
        if (slots_[i].occupied)
            ++n;
    return n;
}

inline bool DmabufReleaseRing::isInFlight(uint64_t seq) const
{
    for (int i = 0; i < kCapacity; ++i)
        if (slots_[i].occupied && slots_[i].seq == seq)
            return true;
    return false;
}

} // namespace matee

#endif // MATEE_DMABUF_RELEASE_RING_H