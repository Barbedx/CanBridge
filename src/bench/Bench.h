#pragma once
#if defined(CB_BENCH) && CB_BENCH

// !!! NEVER FIT THIS BUILD TO THE CAR !!!
// The bench firmware (env:t2can_bench) TRANSMITS ITS OWN FRAMES on both ports.
// It is for the desk only: the CAN1 and CAN2 terminals wired to each other,
// H-H and L-L, and nothing else on the wire. It does not start the bridge.
//
// It measures the raw link between the two controllers, each way: 10000 frames
// back to back, then 10000 paced at 1000 frames/s, and prints for each run
//   sent, received, lost, out-of-order, latency min/avg/max/p99 in us
// where latency runs from just before the TX call to the RX dequeue, so it
// includes the frame's own time on the wire (~230 us for 8 bytes at 500k).
namespace Bench
{
    void setup();
    void loop();     // one full round of the four runs, then a pause
}

#endif
