#include "CandumpFmt.h"
#include <string.h>

// Hand-rolled, no printf: the 64-bit conversions differ between the board's
// newlib-nano and the host's C runtime, and this runs once per frame.
namespace
{
    const char DIGITS[] = "0123456789ABCDEF";

    // Decimal, at least minDigits wide (zero padded). Returns chars written.
    size_t putDec(char* p, uint64_t v, uint8_t minDigits)
    {
        char tmp[20];
        uint8_t k = 0;
        do { tmp[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (k < minDigits) tmp[k++] = '0';
        for (uint8_t i = 0; i < k; ++i) p[i] = tmp[k - 1 - i];
        return k;
    }

    // "sec.uuuuuu", at most 13 + 1 + 6 chars. A negative time is written as 0.
    size_t putTime(char* p, int64_t tUs)
    {
        const uint64_t t = tUs > 0 ? (uint64_t)tUs : 0;
        size_t k = putDec(p, t / 1000000u, 1);
        p[k++] = '.';
        k += putDec(p + k, t % 1000000u, 6);
        return k;
    }

    int hexVal(char c)
    {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    }
    bool isDigit(char c) { return c >= '0' && c <= '9'; }
}

namespace Candump
{
    size_t formatLine(char* out, size_t n, const LogRec& r)
    {
        char b[LINE_MAX];
        size_t k = 0;
        b[k++] = '(';
        k += putTime(b + k, r.tUs);
        b[k++] = ')';
        b[k++] = ' ';
        b[k++] = 'c'; b[k++] = 'a'; b[k++] = 'n';
        b[k++] = r.dir == DIR_2TO1 ? '2' : '1';
        b[k++] = ' ';
        const bool ext = (r.flags & LogRec::F_EXT) != 0;
        const uint32_t id = r.id & (ext ? 0x1FFFFFFFu : 0x7FFu);
        for (int sh = ext ? 28 : 8; sh >= 0; sh -= 4) b[k++] = DIGITS[(id >> sh) & 0xF];
        b[k++] = '#';
        const uint8_t dlc = r.dlc > 8 ? 8 : r.dlc;
        if (r.flags & LogRec::F_RTR) {
            // can-utils' form: "R", then the DLC when it is not 0, so a remote
            // frame's length survives the log.
            b[k++] = 'R';
            if (dlc) b[k++] = (char)('0' + dlc);
        } else {
            for (uint8_t i = 0; i < dlc; ++i) {
                b[k++] = DIGITS[r.data[i] >> 4];
                b[k++] = DIGITS[r.data[i] & 0xF];
            }
        }
        b[k++] = '\n';
        if (!out || n < k + 1) return 0;
        memcpy(out, b, k);
        out[k] = 0;
        return k;
    }

    size_t formatComment(char* out, size_t n, int64_t tUs, const char* text)
    {
        char head[32];
        size_t h = 0;
        head[h++] = '#';
        head[h++] = ' ';
        h += putTime(head + h, tUs);
        head[h++] = ' ';
        if (!out || n < 2) { if (out && n) out[0] = 0; return 0; }
        const size_t room = n - 2;   // without the '\n' and the NUL
        size_t k = h < room ? h : room;
        memcpy(out, head, k);
        for (const char* p = text ? text : ""; *p && k < room; ++p)
            out[k++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
        out[k++] = '\n';
        out[k] = 0;
        return k;
    }

    bool parseLine(const char* line, LogRec& out)
    {
        if (!line || *line != '(') return false;
        const char* p = line + 1;

        if (!isDigit(*p)) return false;
        uint64_t sec = 0;
        while (isDigit(*p)) sec = sec * 10 + (uint64_t)(*p++ - '0');
        uint32_t us = 0;
        if (*p == '.') {
            ++p;
            uint8_t digits = 0;
            for (; isDigit(*p); ++p)
                if (digits < 6) { us = us * 10 + (uint32_t)(*p - '0'); ++digits; }
            for (; digits < 6; ++digits) us *= 10;
        }
        if (*p++ != ')') return false;
        if (*p++ != ' ') return false;

        const char* tok = p;
        while (*p && *p != ' ' && *p != '\n' && *p != '\r') ++p;
        const size_t tokLen = (size_t)(p - tok);
        if (tokLen == 0 || *p++ != ' ') return false;

        uint32_t id = 0;
        uint8_t idDigits = 0;
        for (int v; (v = hexVal(*p)) >= 0; ++p) {
            if (++idDigits > 8) return false;
            id = (id << 4) | (uint32_t)v;
        }
        if (idDigits == 0 || *p++ != '#') return false;
        // The candump rule: 3 digits = 11-bit, 8 digits = 29-bit.
        const bool ext = idDigits > 3;
        if (id > (ext ? 0x1FFFFFFFu : 0x7FFu)) return false;

        LogRec r;
        r.tUs = (int64_t)(sec * 1000000u + us);
        r.id = id;
        r.dir = (tokLen == 4 && memcmp(tok, "can2", 4) == 0) ? DIR_2TO1 : DIR_1TO2;
        if (ext) r.flags |= LogRec::F_EXT;
        if (*p == 'R') {
            ++p;
            r.flags |= LogRec::F_RTR;
            if (*p >= '0' && *p <= '8') r.dlc = (uint8_t)(*p++ - '0');
        } else {
            while (hexVal(*p) >= 0) {
                const int lo = hexVal(p[1]);
                if (lo < 0 || r.dlc >= 8) return false;
                r.data[r.dlc++] = (uint8_t)((hexVal(*p) << 4) | lo);
                p += 2;
            }
        }
        while (*p == ' ' || *p == '\r' || *p == '\n') ++p;
        if (*p) return false;
        out = r;
        return true;
    }
}
