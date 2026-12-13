#pragma once
#include <stddef.h>
#include <stdint.h>
#include <limits.h>
// <limits.h> has a LINE_MAX macro; included first so the #undef holds.
#undef LINE_MAX
#include "Frame.h"

// The log's text format: candump -L, one frame per line, the shape MegaOpen's
// tools already read (tools/can_dump.py `convert` writes it; can_scan.py and
// megane-can-viewer parse it with  \(([\d.]+)\) (\S+) ([0-9A-Fa-f]+)#([0-9A-Fa-f]*) ).
//
//   (12.345678) can1 3AF#B01411001F000000
//   (12.345912) can2 1C1#70A3A3A3A3A3A3A3
//   (12.346100) can1 18DAF110#0102          29-bit id: 8 hex digits
//   (12.346300) can2 123#R                  remote frame
//   # 12.400000 any text                    a comment: no reader's regex matches it
//
// Time = seconds since boot with microseconds (one clock per file). The
// interface token is the port the frame was heard on (Frame.h, Dir). Hex is
// upper case. Exactly dlc data bytes are written.
namespace Candump
{
    // The longest frame line with its '\n' and NUL fits in this.
    constexpr size_t LINE_MAX = 64;

    // Writes one line ending in '\n' (NUL-terminated). Returns its length
    // without the NUL, or 0 if n is too small.
    size_t formatLine(char* out, size_t n, const LogRec& r);

    // "# <sec.us> <text>\n". Newlines inside text become spaces. Returns the
    // length, truncated to fit n (the '\n' is always kept).
    size_t formatComment(char* out, size_t n, int64_t tUs, const char* text);

    // The reverse, for tests and host tools: true if `line` is a frame line.
    // F_DROP is never set (the format has no place for it).
    bool parseLine(const char* line, LogRec& out);
}
