#pragma once
#include <stdint.h>

// Portable frame types: no driver, builds on the host.

// The direction of a forwarded frame = the port it was heard on.
enum Dir : uint8_t {
    DIR_1TO2 = 0,   // heard on CAN1 (MCP2518FD), sent to CAN2; log token "can1"
    DIR_2TO1 = 1,   // heard on CAN2 (TWAI), sent to CAN1;     log token "can2"
};

// What the board may do on the buses, fixed for a boot (NVS canbridge/mode).
//   Listen: both controllers in their hardware listen-only mode: no ACK, no
//           error frame, no transmit. Every frame heard is logged, none is
//           forwarded.
//   Bridge: normal mode: the board ACKs and re-sends each frame on the other port.
enum class Mode : uint8_t { Listen = 0, Bridge = 1 };

// The NVS byte. Only an explicit 1 is Bridge: an absent key (read as 0) or
// anything else is Listen, so a board never told otherwise cannot drive a bus.
inline Mode modeFromNvs(uint8_t v) { return v == 1 ? Mode::Bridge : Mode::Listen; }
inline const char* modeName(Mode m) { return m == Mode::Bridge ? "bridge" : "listen"; }
// "listen" / "bridge" exactly, as the console and POST /api/mode take it.
inline bool modeFromName(const char* s, Mode& out)
{
    static const char* const names[2] = {"listen", "bridge"};
    if (!s) return false;
    for (uint8_t m = 0; m < 2; ++m) {
        const char *a = s, *b = names[m];
        while (*a && *a == *b) { ++a; ++b; }
        if (!*a && !*b) { out = (Mode)m; return true; }
    }
    return false;
}

// A classic CAN frame exactly as heard: id, IDE, RTR and DLC are forwarded
// untouched (the 8000 bus has frames with DLC 1, 2 and 3).
struct CanFrame {
    uint32_t id = 0;
    uint8_t  dlc = 0;        // 0..8
    bool     ext = false;    // 29-bit id
    bool     rtr = false;    // remote frame: dlc kept, no data
    uint8_t  data[8] = {0, 0, 0, 0, 0, 0, 0, 0};
};

// One line of the log, as the bridge tasks hand it to the logger. 24 bytes.
struct LogRec {
    static constexpr uint8_t F_EXT  = 0x01;
    static constexpr uint8_t F_RTR  = 0x02;
    // Bridge mode: heard but NOT forwarded, the other port's TX queue was full.
    // Never set in listen mode (nothing is forwarded there by design).
    static constexpr uint8_t F_DROP = 0x04;

    int64_t  tUs = 0;        // esp_timer_get_time() when the frame left the driver: us since boot
    uint32_t id = 0;
    uint8_t  dlc = 0;
    uint8_t  flags = 0;
    uint8_t  dir = DIR_1TO2;
    uint8_t  pad = 0;
    uint8_t  data[8] = {0, 0, 0, 0, 0, 0, 0, 0};
};
static_assert(sizeof(LogRec) == 24, "LogRec is 24 bytes");
