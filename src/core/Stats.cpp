#include "Stats.h"
#include <stdio.h>

// A bucket holds us < its edge: bucket 0 = 0..49, bucket 1 = 50..99, ...,
// the last = 5000 and above.
void LatencyHist::add(uint32_t us)
{
    uint8_t i = 0;
    while (i < N - 1 && us >= EDGE_US[i]) ++i;
    ++bucket[i];
    if (us > maxUs) maxUs = us;
    sumUs += us;
    ++n;
}

namespace Stats
{
    size_t format(char* out, size_t n, const char* name, const DirStats& s)
    {
        if (!out || n == 0) return 0;
        const LatencyHist& h = s.lat;
        // unsigned long: uint32_t is "unsigned int" on the host and "unsigned
        // long" on the board; one format for both.
        const int w = snprintf(out, n,
            "%s rx=%lu fwd=%lu lost=%lu hw=%lu logdrop=%lu qpeak=%lu "
            "lat_us avg=%lu max=%lu hist=%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu",
            name ? name : "",
            (unsigned long)s.rx, (unsigned long)s.fwd, (unsigned long)s.lost(),
            (unsigned long)s.hwOverrun, (unsigned long)s.dropLog, (unsigned long)s.rxQueuePeak,
            (unsigned long)h.avgUs(), (unsigned long)h.maxUs,
            (unsigned long)h.bucket[0], (unsigned long)h.bucket[1], (unsigned long)h.bucket[2],
            (unsigned long)h.bucket[3], (unsigned long)h.bucket[4], (unsigned long)h.bucket[5],
            (unsigned long)h.bucket[6], (unsigned long)h.bucket[7]);
        if (w < 0) { out[0] = 0; return 0; }
        return (size_t)w < n ? (size_t)w : n - 1;
    }
}
