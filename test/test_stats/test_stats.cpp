#include <unity.h>
#include <string.h>
#include "core/Stats.h"

void setUp() {}
void tearDown() {}

static void test_edges_are_the_documented_ones()
{
    const uint32_t want[LatencyHist::N - 1] = {50, 100, 200, 500, 1000, 2000, 5000};
    for (uint8_t i = 0; i < LatencyHist::N - 1; ++i)
        TEST_ASSERT_EQUAL_UINT32(want[i], LatencyHist::EDGE_US[i]);
}

// A bucket is [previous edge, its edge): the edge value itself opens the next.
static void test_histogram_edges()
{
    struct { uint32_t us; uint8_t bucket; } const cases[] = {
        {0, 0}, {1, 0}, {49, 0},
        {50, 1}, {99, 1},
        {100, 2}, {199, 2},
        {200, 3}, {499, 3},
        {500, 4}, {999, 4},
        {1000, 5}, {1999, 5},
        {2000, 6}, {4999, 6},
        {5000, 7}, {5001, 7}, {1000000, 7}, {0xFFFFFFFFu, 7},
    };
    for (const auto& c : cases) {
        LatencyHist h;
        h.add(c.us);
        for (uint8_t b = 0; b < LatencyHist::N; ++b)
            TEST_ASSERT_EQUAL_UINT32_MESSAGE(b == c.bucket ? 1 : 0, h.bucket[b], "bucket");
        TEST_ASSERT_EQUAL_UINT32(c.us, h.maxUs);
        TEST_ASSERT_EQUAL_UINT32(1, h.n);
    }
}

static void test_avg_max_and_count()
{
    LatencyHist h;
    TEST_ASSERT_EQUAL_UINT32(0, h.avgUs());    // no division by zero
    h.add(40);
    h.add(60);
    h.add(200);
    TEST_ASSERT_EQUAL_UINT32(3, h.n);
    TEST_ASSERT_EQUAL_UINT32(100, h.avgUs());
    TEST_ASSERT_EQUAL_UINT32(200, h.maxUs);
    h.add(10);
    TEST_ASSERT_EQUAL_UINT32(200, h.maxUs);    // max does not go down
    TEST_ASSERT_EQUAL_UINT32(77, h.avgUs());   // 310 / 4, rounded down
    uint32_t total = 0;
    for (uint32_t b : h.bucket) total += b;
    TEST_ASSERT_EQUAL_UINT32(h.n, total);
}

static void test_sum_does_not_overflow_32_bits()
{
    LatencyHist h;
    for (int i = 0; i < 3; ++i) h.add(0xF0000000u);
    TEST_ASSERT_EQUAL_UINT32(0xF0000000u, h.avgUs());
}

static void test_lost_is_what_did_not_reach_the_other_side()
{
    DirStats s;
    s.dropTxFull = 3;
    s.dropHandoff = 4;
    s.dropLog = 100;     // forwarded, only missing from the log
    s.hwOverrun = 100;   // never heard
    TEST_ASSERT_EQUAL_UINT32(7, s.lost());
}

static void test_format()
{
    DirStats s;
    s.rx = 1234;
    s.fwd = 1230;
    s.dropTxFull = 3;
    s.dropHandoff = 1;
    s.dropLog = 2;
    s.hwOverrun = 5;
    s.rxQueuePeak = 3;
    for (int i = 0; i < 900; ++i) s.lat.add(30);
    for (int i = 0; i < 300; ++i) s.lat.add(60);
    for (int i = 0; i < 30; ++i) s.lat.add(120);
    for (int i = 0; i < 4; ++i) s.lat.add(180);
    s.lat.add(6000);
    char b[200];
    const size_t n = Stats::format(b, sizeof(b), "can1>2", s);
    // avg = (900*30 + 300*60 + 30*120 + 4*180 + 6000) / 1235 = 55320 / 1235 = 44
    TEST_ASSERT_EQUAL_STRING(
        "can1>2 rx=1234 fwd=1230 lost=4 hw=5 logdrop=2 qpeak=3 "
        "lat_us avg=44 max=6000 hist=900/300/34/0/0/0/0/1", b);
    TEST_ASSERT_EQUAL_size_t(strlen(b), n);
    TEST_ASSERT_NULL(strchr(b, '\n'));
}

static void test_format_zero_and_max()
{
    char b[256];
    DirStats z;
    Stats::format(b, sizeof(b), "can2>1", z);
    TEST_ASSERT_EQUAL_STRING(
        "can2>1 rx=0 fwd=0 lost=0 hw=0 logdrop=0 qpeak=0 "
        "lat_us avg=0 max=0 hist=0/0/0/0/0/0/0/0", b);

    // Every counter at its ceiling: 231 chars. A buffer for a stats line
    // (with the "# <time> stats " in front) wants 256 or more.
    DirStats m;
    m.rx = m.fwd = m.dropLog = m.hwOverrun = m.rxQueuePeak = 0xFFFFFFFFu;
    m.dropTxFull = 0xFFFFFFFFu;
    m.lat.maxUs = 0xFFFFFFFFu;
    m.lat.n = 1;
    m.lat.sumUs = 0xFFFFFFFFu;
    for (uint32_t& x : m.lat.bucket) x = 0xFFFFFFFFu;
    const size_t n = Stats::format(b, sizeof(b), "can1>2", m);
    TEST_ASSERT_EQUAL_size_t(strlen(b), n);
    TEST_ASSERT_LESS_THAN_size_t(232, n);
    TEST_ASSERT_NOT_NULL(strstr(b, "rx=4294967295 "));
    TEST_ASSERT_NOT_NULL(strstr(b, "/4294967295"));
}

static void test_format_truncates_and_terminates()
{
    DirStats s;
    s.rx = 1234;
    char b[16];
    memset(b, 'x', sizeof(b));
    const size_t n = Stats::format(b, 12, "can1>2", s);
    TEST_ASSERT_EQUAL_size_t(11, n);
    TEST_ASSERT_EQUAL_STRING("can1>2 rx=1", b);
    TEST_ASSERT_EQUAL_CHAR('x', b[12]);        // nothing past n
    TEST_ASSERT_EQUAL_size_t(0, Stats::format(b, 1, "can1>2", s));
    TEST_ASSERT_EQUAL_CHAR(0, b[0]);
    TEST_ASSERT_EQUAL_size_t(0, Stats::format(b, 0, "can1>2", s));
    TEST_ASSERT_EQUAL_size_t(0, Stats::format(nullptr, 10, "can1>2", s));
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_edges_are_the_documented_ones);
    RUN_TEST(test_histogram_edges);
    RUN_TEST(test_avg_max_and_count);
    RUN_TEST(test_sum_does_not_overflow_32_bits);
    RUN_TEST(test_lost_is_what_did_not_reach_the_other_side);
    RUN_TEST(test_format);
    RUN_TEST(test_format_zero_and_max);
    RUN_TEST(test_format_truncates_and_terminates);
    return UNITY_END();
}
