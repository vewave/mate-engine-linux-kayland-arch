// ring-test.cpp — unit tests for DmabufReleaseRing.
//
// Proves the ring bounds the number of in-flight dma-buf fds: pushing more than
// kCapacity frames without releasing keeps the count pinned at kCapacity (oldest
// dropped), and release() actually closes the fd it owns so descriptors cannot
// pile up. Uses real fds (pipe read ends) so the close-on-release behavior is
// exercised against the kernel, not mocked.
#include "DmabufReleaseRing.h"

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

static void require(bool pass) {
    if (!pass) { std::fprintf(stderr, "ring assertion failed\n"); std::abort(); }
}

// A real, closeable fd: the read end of a pipe. The write end is closed so exactly
// one descriptor is owned per call.
static int makeFd() {
    int p[2];
    if (::pipe(p) != 0) { std::fprintf(stderr, "pipe() failed\n"); std::abort(); }
    ::close(p[1]);
    return p[0];
}

// True if fd is still open (fcntl F_GETFD returns -1/EBADF once closed).
static bool fdOpen(int fd) { return ::fcntl(fd, F_GETFD) != -1; }

int main() {
    using matee::DmabufReleaseRing;

    // 1. Basics: acquire marks in-flight, release clears it and closes the fd.
    {
        DmabufReleaseRing ring;
        require(ring.inFlightCount() == 0);
        require(!ring.isInFlight(7));
        int fd = makeFd();
        require(fdOpen(fd));
        require(ring.tryAcquire(7, fd));
        require(ring.isInFlight(7));
        require(ring.inFlightCount() == 1);
        require(ring.release(7));
        require(!ring.isInFlight(7));
        require(ring.inFlightCount() == 0);
        require(!fdOpen(fd)); // release closed the fd it owned
        require(!ring.release(7)); // second release is a no-op, not a double-close
    }

    // 2. Duplicate seq is rejected; caller keeps ownership of the dup fd.
    {
        DmabufReleaseRing ring;
        int fdA = makeFd(), fdB = makeFd();
        require(ring.tryAcquire(1, fdA));
        require(!ring.tryAcquire(1, fdB)); // duplicate: rejected
        require(ring.inFlightCount() == 1);
        require(fdOpen(fdB)); // ring did NOT take fdB, so it is still open
        ::close(fdB);         // caller closes the dup so it does not leak
        require(ring.release(1));
        require(!fdOpen(fdA));
    }

    // 3. Bounding: push more than kCapacity frames without releasing; the count
    //    stays pinned at kCapacity (oldest dropped), so fds cannot pile up.
    {
        DmabufReleaseRing ring;
        const int total = DmabufReleaseRing::kCapacity + 5;
        for (uint64_t seq = 1; seq <= static_cast<uint64_t>(total); ++seq) {
            int fd = makeFd();
            require(ring.tryAcquire(seq, fd)); // always accepted (drops oldest if full)
            require(ring.inFlightCount() <= DmabufReleaseRing::kCapacity);
        }
        require(ring.inFlightCount() == DmabufReleaseRing::kCapacity);
        // Drop-oldest keeps the newest kCapacity seqs in flight; everything older
        // (including the very first) was dropped.
        const uint64_t newest = static_cast<uint64_t>(total);
        const uint64_t oldestKept = static_cast<uint64_t>(total - DmabufReleaseRing::kCapacity + 1);
        require(ring.isInFlight(oldestKept));
        require(ring.isInFlight(newest));
        require(!ring.isInFlight(static_cast<uint64_t>(total - DmabufReleaseRing::kCapacity)));
        require(!ring.isInFlight(1)); // oldest was dropped
        // Drain so the test's fds are closed (no leak between test blocks).
        while (ring.inFlightCount() > 0) {
            // Release the lowest in-flight seq until empty.
            bool found = false;
            for (uint64_t seq = 1; seq <= static_cast<uint64_t>(total) && !found; ++seq)
                if (ring.isInFlight(seq)) { ring.release(seq); found = true; }
            require(found);
        }
        require(ring.inFlightCount() == 0);
    }

    // 4. No fd leak across many acquire/release cycles: every acquired fd is
    //    closed by release(), so descriptors do not accumulate.
    {
        DmabufReleaseRing ring;
        int sentinel = -1;
        for (int i = 0; i < 1000; ++i) {
            int fd = makeFd();
            require(ring.tryAcquire(static_cast<uint64_t>(i), fd));
            require(fdOpen(fd));
            require(ring.release(static_cast<uint64_t>(i)));
            require(!fdOpen(fd)); // closed every cycle -> no accumulation
            sentinel = fd;
        }
        require(!fdOpen(sentinel));
        require(ring.inFlightCount() == 0);
    }

    std::fprintf(stderr, "ring tests passed\n");
    return 0;
}