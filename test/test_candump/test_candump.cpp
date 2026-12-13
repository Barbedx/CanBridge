#include <unity.h>
#include <math.h>
#include <regex>
#include <stdio.h>
#include <string.h>
#include <string>
#include "core/CandumpFmt.h"

void setUp() {}
void tearDown() {}

namespace
{
    LogRec rec(int64_t tUs, Dir dir, uint32_t id, uint8_t dlc, uint8_t flags = 0)
    {
        LogRec r;
        r.tUs = tUs;
        r.dir = dir;
        r.id = id;
        r.dlc = dlc;
        r.flags = flags;
        for (uint8_t i = 0; i < 8; ++i) r.data[i] = (uint8_t)(0xB0 + i * 0x11);
        return r;
    }

    std::string line(const LogRec& r)
    {
        char b[Candump::LINE_MAX];
        const size_t n = Candump::formatLine(b, sizeof(b), r);
        TEST_ASSERT_EQUAL_size_t(strlen(b), n);
        return std::string(b);
    }

    // --- the readers, exactly as they parse -----------------------------------
    // tools/can_scan.py and megane-can-viewer: LINE.match(line), i.e. anchored
    // at the line start, anything may follow.
    const std::regex READER(R"(\(([\d.]+)\) (\S+) ([0-9A-Fa-f]+)#([0-9A-Fa-f]*))");

    bool pyMatch(const std::string& s, std::smatch& m)
    {
        return std::regex_search(s, m, READER, std::regex_constants::match_continuous);
    }

    // MegaOpen test/test_itpms/test_itpms.cpp:412. Returns the conversions done
    // (the reader keeps a line only at 3).
    int itpmsScan(const std::string& s, double& ts, unsigned& id, char hex[40])
    {
        hex[0] = 0;
        return sscanf(s.c_str(), "(%lf) %*s %x#%39s", &ts, &id, hex);
    }

    // A reader's float is the logged microsecond (a double holds 400 days of
    // them exactly enough: within half a microsecond).
    bool sameTime(int64_t tUs, double readerSec)
    {
        return fabs(readerSec * 1e6 - (double)tUs) < 0.5;
    }

    // Every shape of frame the bridge can log.
    const LogRec SAMPLES[] = {
        rec(12345678, DIR_1TO2, 0x3AF, 8),
        rec(12345912, DIR_2TO1, 0x1C1, 8),
        rec(0, DIR_1TO2, 0x000, 1),
        rec(999999, DIR_2TO1, 0x7FF, 2),
        rec(1000000, DIR_1TO2, 0x5C1, 3),
        rec(12346100, DIR_1TO2, 0x18DAF110, 2, LogRec::F_EXT),
        rec(12346200, DIR_2TO1, 0x00000001, 8, LogRec::F_EXT),
        rec(12346250, DIR_2TO1, 0x1FFFFFFF, 1, LogRec::F_EXT),
        rec(12346300, DIR_2TO1, 0x123, 0, LogRec::F_RTR),
        rec(12346400, DIR_1TO2, 0x123, 4, LogRec::F_RTR),
        rec(12346500, DIR_1TO2, 0x18DAF110, 8, LogRec::F_EXT | LogRec::F_RTR),
        rec(36000000000LL + 123456, DIR_1TO2, 0x3AF, 8),        // 10 h
        rec(400LL * 86400 * 1000000 + 1, DIR_2TO1, 0x3AF, 8),   // 400 days
    };
}

static void test_format_11bit()
{
    LogRec r = rec(12345678, DIR_1TO2, 0x3AF, 8);
    const uint8_t d[8] = {0xB0, 0x14, 0x11, 0x00, 0x1F, 0x00, 0x00, 0x00};
    memcpy(r.data, d, 8);
    TEST_ASSERT_EQUAL_STRING("(12.345678) can1 3AF#B01411001F000000\n", line(r).c_str());
    r.dir = DIR_2TO1;
    r.id = 0x01C;
    TEST_ASSERT_EQUAL_STRING("(12.345678) can2 01C#B01411001F000000\n", line(r).c_str());
}

static void test_format_29bit_is_8_digits()
{
    LogRec r = rec(12346100, DIR_1TO2, 0x18DAF110, 2, LogRec::F_EXT);
    r.data[0] = 0x01;
    r.data[1] = 0x02;
    TEST_ASSERT_EQUAL_STRING("(12.346100) can1 18DAF110#0102\n", line(r).c_str());
    // A 29-bit id that would fit 11 bits still takes 8 digits: that is the flag.
    r.id = 0x123;
    TEST_ASSERT_EQUAL_STRING("(12.346100) can1 00000123#0102\n", line(r).c_str());
}

static void test_format_rtr()
{
    TEST_ASSERT_EQUAL_STRING("(12.346300) can2 123#R\n",
                             line(rec(12346300, DIR_2TO1, 0x123, 0, LogRec::F_RTR)).c_str());
    // The DLC of a remote frame is kept, no data bytes.
    TEST_ASSERT_EQUAL_STRING("(12.346300) can2 123#R4\n",
                             line(rec(12346300, DIR_2TO1, 0x123, 4, LogRec::F_RTR)).c_str());
}

static void test_format_every_dlc()
{
    static const char* const WANT[] = {
        "(1.000000) can1 123#\n",
        "(1.000000) can1 123#B0\n",
        "(1.000000) can1 123#B0C1\n",
        "(1.000000) can1 123#B0C1D2\n",
        "(1.000000) can1 123#B0C1D2E3\n",
        "(1.000000) can1 123#B0C1D2E3F4\n",
        "(1.000000) can1 123#B0C1D2E3F405\n",
        "(1.000000) can1 123#B0C1D2E3F40516\n",
        "(1.000000) can1 123#B0C1D2E3F4051627\n",
    };
    for (uint8_t dlc = 0; dlc <= 8; ++dlc)
        TEST_ASSERT_EQUAL_STRING(WANT[dlc], line(rec(1000000, DIR_1TO2, 0x123, dlc)).c_str());
    // A DLC above 8 (classic CAN allows 9..15 on the wire) carries 8 bytes.
    TEST_ASSERT_EQUAL_STRING(WANT[8], line(rec(1000000, DIR_1TO2, 0x123, 15)).c_str());
}

static void test_format_time()
{
    TEST_ASSERT_EQUAL_STRING("(0.000000) can1 123#\n", line(rec(0, DIR_1TO2, 0x123, 0)).c_str());
    TEST_ASSERT_EQUAL_STRING("(0.000001) can1 123#\n", line(rec(1, DIR_1TO2, 0x123, 0)).c_str());
    TEST_ASSERT_EQUAL_STRING("(0.999999) can1 123#\n", line(rec(999999, DIR_1TO2, 0x123, 0)).c_str());
    // 10 hours, and past the 32-bit microsecond wrap (71.6 min).
    TEST_ASSERT_EQUAL_STRING("(36000.123456) can1 123#\n",
                             line(rec(36000123456LL, DIR_1TO2, 0x123, 0)).c_str());
    TEST_ASSERT_EQUAL_STRING("(4294.967296) can1 123#\n",
                             line(rec(4294967296LL, DIR_1TO2, 0x123, 0)).c_str());
    TEST_ASSERT_EQUAL_STRING("(0.000000) can1 123#\n", line(rec(-5, DIR_1TO2, 0x123, 0)).c_str());
}

static void test_format_buffer_too_small()
{
    const LogRec r = rec(12345678, DIR_1TO2, 0x3AF, 8);
    const size_t need = line(r).size();
    char b[Candump::LINE_MAX];
    TEST_ASSERT_EQUAL_size_t(0, Candump::formatLine(b, need, r));       // no room for the NUL
    TEST_ASSERT_EQUAL_size_t(need, Candump::formatLine(b, need + 1, r));
    TEST_ASSERT_EQUAL_size_t(0, Candump::formatLine(b, 0, r));
}

static void test_longest_line_fits_LINE_MAX()
{
    LogRec r = rec(INT64_MAX, DIR_2TO1, 0x1FFFFFFF, 8, LogRec::F_EXT);
    char b[Candump::LINE_MAX];
    const size_t n = Candump::formatLine(b, sizeof(b), r);
    TEST_ASSERT_GREATER_THAN_size_t(0, n);
    TEST_ASSERT_LESS_THAN_size_t(Candump::LINE_MAX, n);
    TEST_ASSERT_EQUAL_CHAR('\n', b[n - 1]);
}

static void test_parse_round_trip()
{
    for (const LogRec& r : SAMPLES) {
        const std::string s = line(r);
        LogRec back;
        back.pad = 0x55;   // parseLine writes the whole record
        TEST_ASSERT_TRUE_MESSAGE(Candump::parseLine(s.c_str(), back), s.c_str());
        TEST_ASSERT_TRUE_MESSAGE(back.tUs == r.tUs, s.c_str());
        TEST_ASSERT_EQUAL_HEX32_MESSAGE(r.id, back.id, s.c_str());
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(r.dlc, back.dlc, s.c_str());
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(r.flags, back.flags, s.c_str());
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(r.dir, back.dir, s.c_str());
        if (r.dlc && !(r.flags & LogRec::F_RTR))
            TEST_ASSERT_EQUAL_HEX8_ARRAY_MESSAGE(r.data, back.data, r.dlc, s.c_str());
        // And the text is stable: format(parse(format(r))) == format(r).
        TEST_ASSERT_EQUAL_STRING(s.c_str(), line(back).c_str());
    }
}

static void test_parse_drop_flag_is_not_in_the_text()
{
    LogRec r = rec(5000000, DIR_1TO2, 0x3AF, 8, LogRec::F_DROP);
    LogRec back;
    TEST_ASSERT_TRUE(Candump::parseLine(line(r).c_str(), back));
    TEST_ASSERT_EQUAL_UINT8(0, back.flags);
}

static void test_parse_accepts_other_writers()
{
    LogRec r;
    // can_dump.py convert: can0, lower-case hex is legal for the readers too.
    TEST_ASSERT_TRUE(Candump::parseLine("(100.000600) can0 1c1#70a3a3a3a3a3a3a3", r));
    TEST_ASSERT_TRUE(r.tUs == 100000600);
    TEST_ASSERT_EQUAL_HEX32(0x1C1, r.id);
    TEST_ASSERT_EQUAL_UINT8(8, r.dlc);
    TEST_ASSERT_EQUAL_HEX8(0xA3, r.data[7]);
    TEST_ASSERT_EQUAL_UINT8(DIR_1TO2, r.dir);
    // CRLF, a short fraction, no fraction.
    TEST_ASSERT_TRUE(Candump::parseLine("(7.5) can2 123#01\r\n", r));
    TEST_ASSERT_TRUE(r.tUs == 7500000);
    TEST_ASSERT_EQUAL_UINT8(DIR_2TO1, r.dir);
    TEST_ASSERT_TRUE(Candump::parseLine("(7) can2 123#\n", r));
    TEST_ASSERT_TRUE(r.tUs == 7000000);
    TEST_ASSERT_EQUAL_UINT8(0, r.dlc);
}

static void test_parse_rejects_what_is_not_a_frame()
{
    LogRec r;
    r.id = 0xABC;
    static const char* const BAD[] = {
        "",
        "\n",
        "# 12.400000 any text\n",
        "# 20.000000 stats can1>2 rx=1234 fwd=1234 lost=0\n",
        "# (12.345678) can1 3AF#B014\n",           // a frame quoted in a comment
        " (12.345678) can1 3AF#B014\n",            // not at the line start
        "(12.345678) can1 3AF\n",                  // no '#'
        "(12.345678) can1 #B014\n",                // no id
        "(12.345678)  3AF#B014\n",                 // no token
        "(12.345678) can1 3AF#B01\n",              // half a byte
        "(12.345678) can1 3AF#B01411001F00000000\n",   // 9 bytes
        "(12.345678) can1 FFF#00\n",               // above 11 bits
        "(12.345678) can1 FFFFFFFF#00\n",          // above 29 bits
        "(12.345678) can1 123456789#00\n",         // 9 id digits
        "(12.345678) can1 3AF##1B014\n",           // CAN FD
        "(12.345678) can1 3AF#B014 junk\n",
        "(abc) can1 3AF#B014\n",
        "12.345678 can1 3AF#B014\n",
    };
    for (const char* s : BAD) TEST_ASSERT_FALSE_MESSAGE(Candump::parseLine(s, r), s);
    TEST_ASSERT_FALSE(Candump::parseLine(nullptr, r));
    TEST_ASSERT_EQUAL_HEX32(0xABC, r.id);   // untouched on failure
}

static void test_comment_lines()
{
    char b[128];
    size_t n = Candump::formatComment(b, sizeof(b), 12400000, "any text");
    TEST_ASSERT_EQUAL_STRING("# 12.400000 any text\n", b);
    TEST_ASSERT_EQUAL_size_t(strlen(b), n);

    // Newlines inside would start a line a reader could take for a frame.
    Candump::formatComment(b, sizeof(b), 1, "a\nb\r\n(1.0) can1 123#00");
    TEST_ASSERT_EQUAL_STRING("# 0.000001 a b  (1.0) can1 123#00\n", b);

    n = Candump::formatComment(b, sizeof(b), 0, nullptr);
    TEST_ASSERT_EQUAL_STRING("# 0.000000 \n", b);

    // Truncated to fit, the '\n' kept.
    char s[16];
    n = Candump::formatComment(s, sizeof(s), 12400000, "a long text that will not fit");
    TEST_ASSERT_EQUAL_size_t(15, n);
    TEST_ASSERT_EQUAL_STRING("# 12.400000 a \n", s);
    n = Candump::formatComment(s, 6, 12400000, "x");
    TEST_ASSERT_EQUAL_STRING("# 12\n", s);
    TEST_ASSERT_EQUAL_size_t(5, n);
    n = Candump::formatComment(s, 2, 12400000, "x");
    TEST_ASSERT_EQUAL_STRING("\n", s);
    TEST_ASSERT_EQUAL_size_t(0, Candump::formatComment(s, 1, 0, "x"));
}

// --- reader compatibility ------------------------------------------------------

static void test_python_readers_accept_every_frame_line()
{
    for (const LogRec& r : SAMPLES) {
        const std::string s = line(r);
        std::smatch m;
        TEST_ASSERT_TRUE_MESSAGE(pyMatch(s, m), s.c_str());
        // What the reader gets out is what went in.
        TEST_ASSERT_TRUE_MESSAGE(sameTime(r.tUs, std::stod(m[1].str())), s.c_str());
        TEST_ASSERT_EQUAL_STRING(r.dir == DIR_2TO1 ? "can2" : "can1", m[2].str().c_str());
        TEST_ASSERT_EQUAL_HEX32_MESSAGE(r.id, (uint32_t)std::stoul(m[3].str(), nullptr, 16), s.c_str());
        const std::string hex = m[4].str();
        if (r.flags & LogRec::F_RTR) {
            // "#R": the hex group is empty, the readers see a frame with no data.
            TEST_ASSERT_EQUAL_size_t(0, hex.size());
        } else {
            TEST_ASSERT_EQUAL_size_t((size_t)r.dlc * 2, hex.size());
            for (uint8_t i = 0; i < r.dlc; ++i)
                TEST_ASSERT_EQUAL_HEX8(r.data[i], (uint8_t)std::stoul(hex.substr(i * 2u, 2), nullptr, 16));
        }
        // can_scan.py tells 29-bit from 11-bit nowhere; the viewer by the id
        // text length, which is 3 or 8.
        TEST_ASSERT_EQUAL_size_t((r.flags & LogRec::F_EXT) ? 8 : 3, m[3].str().size());
    }
}

static void test_itpms_sscanf_accepts_every_frame_line_with_a_payload()
{
    for (const LogRec& r : SAMPLES) {
        const std::string s = line(r);
        double ts = -1;
        unsigned id = 0xFFFFFFFF;
        char hex[40];
        const int got = itpmsScan(s, ts, id, hex);
        if (r.dlc == 0 && !(r.flags & LogRec::F_RTR)) {
            // "123#": %39s has nothing to read, so this reader skips a frame
            // with no data. The time and id did parse. Its own limit, not the
            // format's (candump -L writes DLC 0 the same way); it filters
            // three 8-byte ids, so nothing it wants is lost.
            TEST_ASSERT_EQUAL_INT_MESSAGE(2, got, s.c_str());
        } else {
            TEST_ASSERT_EQUAL_INT_MESSAGE(3, got, s.c_str());
        }
        TEST_ASSERT_EQUAL_HEX32_MESSAGE(r.id, id, s.c_str());
        TEST_ASSERT_TRUE_MESSAGE(sameTime(r.tUs, ts), s.c_str());
        if (got == 3 && !(r.flags & LogRec::F_RTR)) {
            TEST_ASSERT_EQUAL_size_t((size_t)r.dlc * 2, strlen(hex));
            char want[17];
            for (uint8_t i = 0; i < r.dlc; ++i) snprintf(want + i * 2, 3, "%02X", r.data[i]);
            TEST_ASSERT_EQUAL_STRING(want, hex);
        }
    }
}

static void test_readers_reject_comment_lines()
{
    char c1[128], c2[128], c3[200], c4[128];
    Candump::formatComment(c1, sizeof(c1), 12400000, "any text");
    Candump::formatComment(c2, sizeof(c2), 20000000,
                           "stats can1>2 rx=1234 fwd=1234 lost=0 hw=0 logdrop=0 qpeak=3");
    // The worst text a comment can carry: a whole frame line.
    Candump::formatComment(c3, sizeof(c3), 21000000, "lost 12 frames\n(21.000000) can1 3AF#B014");
    Candump::formatComment(c4, sizeof(c4), 0, "");
    const std::string comments[] = {
        c1, c2, c3, c4,
        // The chunk header LogStore writes (README), not through formatComment.
        "# canbridge 0.1.0 dev cb-1A2B boot 12 chunk 34 rate 500000 unix 1797135934\n",
        "#\n",
        "\n",
    };
    for (const std::string& s : comments) {
        std::smatch m;
        TEST_ASSERT_FALSE_MESSAGE(pyMatch(s, m), s.c_str());
        double ts;
        unsigned id;
        char hex[40];
        TEST_ASSERT_LESS_THAN_INT_MESSAGE(1, itpmsScan(s, ts, id, hex), s.c_str());
        LogRec r;
        TEST_ASSERT_FALSE_MESSAGE(Candump::parseLine(s.c_str(), r), s.c_str());
        // One comment is one line.
        if (!s.empty()) TEST_ASSERT_EQUAL_size_t(s.size() - 1, s.find('\n'));
    }
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_format_11bit);
    RUN_TEST(test_format_29bit_is_8_digits);
    RUN_TEST(test_format_rtr);
    RUN_TEST(test_format_every_dlc);
    RUN_TEST(test_format_time);
    RUN_TEST(test_format_buffer_too_small);
    RUN_TEST(test_longest_line_fits_LINE_MAX);
    RUN_TEST(test_parse_round_trip);
    RUN_TEST(test_parse_drop_flag_is_not_in_the_text);
    RUN_TEST(test_parse_accepts_other_writers);
    RUN_TEST(test_parse_rejects_what_is_not_a_frame);
    RUN_TEST(test_comment_lines);
    RUN_TEST(test_python_readers_accept_every_frame_line);
    RUN_TEST(test_itpms_sscanf_accepts_every_frame_line_with_a_payload);
    RUN_TEST(test_readers_reject_comment_lines);
    return UNITY_END();
}
