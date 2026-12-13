#include <unity.h>
#include <atomic>
#include <stdio.h>
#include <thread>
#include <vector>
#include "core/Frame.h"
#include "core/SpscRing.h"

void setUp() {}
void tearDown() {}

static void test_capacity_must_be_a_power_of_two()
{
    static int buf[64];
    SpscRing<int> r;
    TEST_ASSERT_EQUAL_size_t(0, r.capacity());
    TEST_ASSERT_FALSE(r.init(buf, 0));
    TEST_ASSERT_FALSE(r.init(buf, 3));
    TEST_ASSERT_FALSE(r.init(buf, 6));
    TEST_ASSERT_FALSE(r.init(buf, 63));
    TEST_ASSERT_FALSE(r.init(nullptr, 8));
    TEST_ASSERT_EQUAL_size_t(0, r.capacity());
    TEST_ASSERT_TRUE(r.init(buf, 1));
    TEST_ASSERT_TRUE(r.init(buf, 2));
    TEST_ASSERT_TRUE(r.init(buf, 64));
    TEST_ASSERT_EQUAL_size_t(64, r.capacity());
}

static void test_uninitialised_ring_takes_nothing()
{
    SpscRing<int> r;
    int v = 7;
    TEST_ASSERT_FALSE(r.push(1));
    TEST_ASSERT_FALSE(r.pop(v));
    TEST_ASSERT_NULL(r.peek());
    TEST_ASSERT_EQUAL_INT(7, v);
    TEST_ASSERT_EQUAL_size_t(0, r.size());
}

static void test_empty_full_and_all_of_it_usable()
{
    int buf[8];
    SpscRing<int> r;
    TEST_ASSERT_TRUE(r.init(buf, 8));
    int v = -1;
    TEST_ASSERT_FALSE(r.pop(v));
    TEST_ASSERT_NULL(r.peek());
    for (int i = 0; i < 8; ++i) TEST_ASSERT_TRUE(r.push(i));   // all 8, not 7
    TEST_ASSERT_EQUAL_size_t(8, r.size());
    TEST_ASSERT_FALSE(r.push(99));                             // full: nothing written
    TEST_ASSERT_EQUAL_size_t(8, r.size());
    for (int i = 0; i < 8; ++i) {
        TEST_ASSERT_TRUE(r.pop(v));
        TEST_ASSERT_EQUAL_INT(i, v);
    }
    TEST_ASSERT_FALSE(r.pop(v));
    TEST_ASSERT_EQUAL_size_t(0, r.size());
    TEST_ASSERT_TRUE(r.push(5));                               // and usable again
    TEST_ASSERT_TRUE(r.pop(v));
    TEST_ASSERT_EQUAL_INT(5, v);
}

static void test_peek_does_not_consume()
{
    int buf[4];
    SpscRing<int> r;
    r.init(buf, 4);
    r.push(10);
    r.push(11);
    const int* p = r.peek();
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_INT(10, *p);
    TEST_ASSERT_EQUAL_PTR(p, r.peek());
    TEST_ASSERT_EQUAL_size_t(2, r.size());
    r.push(12);                         // a push does not move what peek gave
    TEST_ASSERT_EQUAL_INT(10, *p);
    int v;
    r.pop(v);
    TEST_ASSERT_EQUAL_INT(11, *r.peek());
}

static void test_wrap_around_keeps_order()
{
    int buf[8];
    SpscRing<int> r;
    r.init(buf, 8);
    int next = 0, want = 0, v;
    // 3 in, 2 out, then drain: the indices pass the end of the storage many times.
    for (int round = 0; round < 1000; ++round) {
        for (int k = 0; k < 3; ++k)
            if (r.push(next)) ++next;
        for (int k = 0; k < 2; ++k)
            if (r.pop(v)) TEST_ASSERT_EQUAL_INT(want++, v);
        if (r.size() >= 7)
            while (r.pop(v)) TEST_ASSERT_EQUAL_INT(want++, v);
    }
    while (r.pop(v)) TEST_ASSERT_EQUAL_INT(want++, v);
    TEST_ASSERT_EQUAL_INT(next, want);
    TEST_ASSERT_GREATER_THAN_INT(2000, next);
}

static void test_peak_is_the_high_water_mark()
{
    int buf[16];
    SpscRing<int> r;
    r.init(buf, 16);
    TEST_ASSERT_EQUAL_UINT32(0, r.peak());
    int v;
    for (int i = 0; i < 5; ++i) r.push(i);
    TEST_ASSERT_EQUAL_UINT32(5, r.peak());
    for (int i = 0; i < 5; ++i) r.pop(v);
    TEST_ASSERT_EQUAL_UINT32(5, r.peak());     // stays after the drain
    for (int i = 0; i < 3; ++i) r.push(i);
    TEST_ASSERT_EQUAL_UINT32(5, r.peak());
    for (int i = 0; i < 20; ++i) r.push(i);    // to full; the refused ones do not count
    TEST_ASSERT_EQUAL_UINT32(16, r.peak());
    r.init(buf, 16);
    TEST_ASSERT_EQUAL_UINT32(0, r.peak());     // init starts over
    TEST_ASSERT_EQUAL_size_t(0, r.size());
}

static void test_carries_log_records()
{
    static LogRec buf[4];
    SpscRing<LogRec> r;
    r.init(buf, 4);
    LogRec a;
    a.tUs = 123456789012LL;
    a.id = 0x18DAF110;
    a.dlc = 3;
    a.flags = LogRec::F_EXT | LogRec::F_DROP;
    a.dir = DIR_2TO1;
    a.data[2] = 0xEE;
    TEST_ASSERT_TRUE(r.push(a));
    LogRec b;
    TEST_ASSERT_TRUE(r.pop(b));
    TEST_ASSERT_EQUAL_MEMORY(&a, &b, sizeof(LogRec));
}

// One producer thread, one consumer thread, a small ring so both the full and
// the empty edge are hit all the time.
static void test_two_threads_one_million_in_order()
{
    constexpr uint32_t N = 1000000;
    static uint32_t buf[64];
    static SpscRing<uint32_t> r;
    TEST_ASSERT_TRUE(r.init(buf, 64));
    std::atomic<bool> bad{false};
    uint32_t got = 0;

    std::thread consumer([&] {
        uint32_t v = 0;
        while (got < N) {
            // peek and pop alternate, as the log task uses both.
            if (got & 1) {
                const uint32_t* p = r.peek();
                if (!p) { std::this_thread::yield(); continue; }
                if (*p != got) bad = true;
            }
            if (!r.pop(v)) { std::this_thread::yield(); continue; }
            if (v != got) bad = true;
            ++got;
        }
    });
    uint32_t refused = 0;
    for (uint32_t i = 0; i < N;) {
        if (r.push(i)) ++i;
        else { ++refused; std::this_thread::yield(); }
    }
    consumer.join();

    TEST_ASSERT_FALSE_MESSAGE(bad.load(), "a value came out of order");
    TEST_ASSERT_EQUAL_UINT32(N, got);
    TEST_ASSERT_EQUAL_size_t(0, r.size());
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(64, r.peak());
    char msg[96];
    snprintf(msg, sizeof(msg), "1e6 items through 64 slots: peak %u, producer found it full %u times",
             (unsigned)r.peak(), (unsigned)refused);
    TEST_MESSAGE(msg);
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_capacity_must_be_a_power_of_two);
    RUN_TEST(test_uninitialised_ring_takes_nothing);
    RUN_TEST(test_empty_full_and_all_of_it_usable);
    RUN_TEST(test_peek_does_not_consume);
    RUN_TEST(test_wrap_around_keeps_order);
    RUN_TEST(test_peak_is_the_high_water_mark);
    RUN_TEST(test_carries_log_records);
    RUN_TEST(test_two_threads_one_million_in_order);
    return UNITY_END();
}
