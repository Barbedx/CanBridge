#pragma once
#include <stdint.h>
#include <stddef.h>

// Counters of one direction of the bridge. One writer (the task that forwards
// that direction); anyone may read a slightly stale copy.

// Software latency of a forward: from the frame leaving the RX driver (the
// LogRec timestamp) to the TX driver accepting it. The wire adds the frame
// itself on top (about 230 us for 8 bytes at 500k).
struct LatencyHist {
    static constexpr uint8_t N = 8;
    // Upper edges of the first N-1 buckets, us; the last bucket is "and above".
    static constexpr uint32_t EDGE_US[N - 1] = {50, 100, 200, 500, 1000, 2000, 5000};

    uint32_t bucket[N] = {};
    uint32_t maxUs = 0;
    uint64_t sumUs = 0;
    uint32_t n = 0;

    void add(uint32_t us);
    uint32_t avgUs() const { return n ? (uint32_t)(sumUs / n) : 0; }
};

struct DirStats {
    uint32_t rx = 0;           // frames heard on the source port
    uint32_t fwd = 0;          // accepted by the destination port's TX queue
    uint32_t dropTxFull = 0;   // destination TX queue full: heard, logged, not forwarded
    uint32_t dropHandoff = 0;  // CAN2->CAN1 only: the task-to-task queue was full
    uint32_t dropLog = 0;      // forwarded but the log ring was full: missing from the log
    uint32_t hwOverrun = 0;    // the source controller lost frames before we saw them
    uint32_t rxQueuePeak = 0;  // high-water of the source driver's RX queue
    LatencyHist lat;

    // Heard frames that did not reach the other side.
    uint32_t lost() const { return dropTxFull + dropHandoff; }
};

namespace Stats
{
    // One text line, no newline, for the serial console, /api/status and the
    // "# stats" comment lines of the log, e.g.
    //   can1>2 rx=1234 fwd=1234 lost=0 hw=0 logdrop=0 qpeak=3 lat_us avg=41 max=180 hist=900/300/30/4/0/0/0/0
    // Returns the length written (always NUL-terminated, truncated to n-1).
    size_t format(char* out, size_t n, const char* name, const DirStats& s);
}
