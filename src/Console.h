#pragma once
#include <stddef.h>
#include "bridge/Bridge.h"

// Line commands on the board's own USB (hardware CDC): help, status, wifi,
// repo, token, rate, mode, ota, reboot. Never blocks: with no host on the USB the
// output is dropped.
namespace Console
{
    void begin(const char* dev);
    // loop(): takes what has arrived, runs a command when a line is complete.
    void poll();

    // Shared with main's periodic lines: controller health and the log/push
    // counters as one text line (no newline). Returns the length.
    size_t healthLine(char* out, size_t n, const Bridge::Status& b);
}
