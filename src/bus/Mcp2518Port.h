#pragma once
#include <Arduino.h>
#include <stdint.h>
#include "../core/Frame.h"

// CAN1: the MCP2518FD on its own SPI host, through ACAN2517FD 2.1.16 (adapted
// from MegaOpen src/bus/Mcp2518Source.cpp).
//
// ONE TASK OWNS IT. Every call below touches SPI with interrupts masked and
// the library's rings have no lock, so all of them come from the same task
// (br_mcp in the bridge, the loop task in the bench).
//
// The INT pin has our ISR, not the library's: it sets a flag and wakes the
// owner, which runs the chip service itself (service()). The library's own
// handler task exists but sleeps for ever.
//
// start() and stop() are the library's begin()/end(): they allocate the rings
// and create/delete that handler task. They happen at boot, on a rate change
// and on a fault, never per frame.
namespace Mcp
{
    // ACAN2517FD::kRequestedModeTimeOut: the chip is there but did not reach
    // the mode within 10 ms (while listening on a busy bus: a wrong rate).
    constexpr uint32_t ERR_MODE_TIMEOUT = 1u << 16;

    // The task the ISR wakes (xTaskNotifyGive); nullptr = nobody, poll service().
    void setNotifyTask(TaskHandle_t t);

    // (Re)starts the controller: classic CAN 2.0B normal mode, or listen-only.
    // Returns the library's begin() error bits, 0 = running.
    uint32_t start(uint32_t bps, bool listenOnly);
    void     stop();
    bool     live();

    // Moves frames between the chip and the driver rings, both ways: received
    // frames in, queued TX frames out. Does the SPI work only if the ISR fired
    // or INT is low (the level is the truth, an edge can be missed). Call it
    // before receive() and often enough for TX to progress.
    void service();

    // Next classic frame from the driver ring (data or remote, 11 or 29 bit).
    bool receive(CanFrame& f);
    // false = the driver TX ring is full (or the controller is down). Never blocks.
    bool send(const CanFrame& f);

    // What says "wrong rate" while listening: CiBDIAG1 receive error flags,
    // CiBDIAG0 receive error counts and REC, since start(). 3 SPI reads.
    uint32_t rxErrors();
    // CiTREC: REC 7:0, TEC 15:8, TXBP bit 20, TXBO bit 21. One SPI read.
    uint32_t trec();

    // Since boot, across restarts.
    uint32_t hwOverruns();   // the chip's RX FIFO overflowed
    uint32_t rxPeak();       // high-water of the driver RX ring
    uint32_t restarts();
}
