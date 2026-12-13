#pragma once
#include <stdint.h>
#include "../core/Frame.h"
#include "../core/Stats.h"

// The bridge: every frame heard on CAN1 is sent on CAN2 and the reverse,
// untouched, in order, and handed to the log with its direction.
//
// STAGE 1 RULE: this firmware never originates a frame. The only calls that
// transmit are the two forwards in Bridge.cpp, each fed by a frame just
// received on the other port. (The bench build, CB_BENCH, is a separate
// firmware and is never fitted to the car.)
//
// Two tasks on core 1, priority Conf::BRIDGE_PRIO, both under the task watchdog:
//   "br_mcp"   owns the MCP2518FD (CAN1): woken by its INT pin or by br_twai;
//              drains CAN1 -> twai_transmit(); takes the CAN2->CAN1 handoff
//              queue -> tryToSend().
//   "br_twai"  blocks in twai_receive() (CAN2) -> handoff queue -> wakes br_mcp.
// Neither touches flash, WiFi, the heap or a lock shared with core 0.
//
// THE RATE. A rate set by hand, or the rate saved from the last lock, starts
// both controllers in normal mode at once (they ACK; forwarding starts within
// milliseconds). With neither, both controllers LISTEN ONLY at 500k, 250k,
// 125k, 1M in turn (core/Autobaud.h, frames and errors of both ports summed)
// and go to normal mode on the first rate that gives clean frames. While
// searching nothing is forwarded and nothing is ACKed. The saved rate (not
// the hand-set one) is given up for that search if it shows receive errors
// before its first clean frame: it was locked on another bus.
//
// A port nobody ACKs on (its unit asleep) keeps retrying one frame; its TX
// queue is emptied each time it has filled, so the unit wakes to recent
// frames, not to the ones queued when it fell asleep (Status::txFlushes).
//
// MODE LISTEN (the default, core/Frame.h): the above describes Mode::Bridge.
// In Mode::Listen both controllers are in their hardware listen-only mode
// (MCP2518FD ListenOnly, TWAI_MODE_LISTEN_ONLY) for the whole boot: no ACK, no
// error frame, no transmit. The rate is chosen the same way, but after the
// lock the controllers are left as they are. Every frame heard is logged with
// the port it was heard on (CAN2 frames still go through the handoff queue to
// br_mcp, the one producer of the log rings) and none is forwarded: the pump
// of this mode has no call that sends, and a listen-only controller would
// refuse one. The mode is fixed for a boot; changing it = Cfg::setMode + restart.
namespace Bridge
{
    enum class State : uint8_t {
        Off = 0, Searching = 1,
        Running = 2,     // Mode::Bridge: forwarding
        Fault = 3,
        Listening = 4,   // Mode::Listen: at a fixed or locked rate, logging only
    };

    // First thing in setup(), before the filesystem and the network.
    // manualBps: a valid rate fixes it; 0 = saved rate, else search.
    void begin(Mode mode, uint32_t manualBps, uint32_t savedBps);

    // Any task: a new hand-set rate (0 = search again). Restarts both controllers.
    void requestRate(uint32_t manualBps);

    struct Status {
        State    state = State::Off;
        Mode     mode = Mode::Listen;   // this boot's
        uint32_t bps = 0;            // the rate in use (or being tried)
        uint32_t lockedBps = 0;      // found by the search this boot (0 = none): main saves it to NVS
        // ms from boot to both controllers up at a fixed or locked rate (0 = not
        // yet): in normal mode, or listen-only in Mode::Listen.
        uint32_t canUpMs = 0;
        DirStats d12, d21;           // CAN1->CAN2, CAN2->CAN1
        uint32_t handoffPeak = 0;
        // Controller health.
        uint32_t mcpTrec = 0;        // CiTREC: REC 7:0, TEC 15:8, TXBP bit 20, TXBO bit 21
        uint32_t mcpBeginErr = 0;    // ACAN2517FD begin() error bits, 0 = ok
        uint32_t mcpRestarts = 0;
        uint32_t txFlushes = 0;      // a TX queue nobody ACKed was emptied (CAN1: by a restart)
        uint32_t twaiState = 0;      // twai_state_t
        uint32_t twaiTec = 0, twaiRec = 0;
        uint32_t twaiBusErrors = 0, twaiArbLost = 0;
        uint32_t twaiBusOffs = 0;    // bus-off recoveries
    };
    // Any task; a copy at most ~250 ms old.
    Status status();
}
