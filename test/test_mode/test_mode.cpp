#include <unity.h>
#include "core/Frame.h"

void setUp() {}
void tearDown() {}

// The safety rule of the mode byte: only an explicit 1 lets the board drive a bus.
static void test_only_one_is_bridge()
{
    for (unsigned v = 0; v < 256; ++v) {
        const Mode m = modeFromNvs((uint8_t)v);
        if (v == 1) TEST_ASSERT_TRUE(m == Mode::Bridge);
        else TEST_ASSERT_TRUE_MESSAGE(m == Mode::Listen, "anything but 1 must be listen-only");
    }
}

// An absent key reads as 0, an erased flash byte as 0xFF.
static void test_absent_and_erased_are_listen()
{
    TEST_ASSERT_TRUE(modeFromNvs(0) == Mode::Listen);
    TEST_ASSERT_TRUE(modeFromNvs(0xFF) == Mode::Listen);
    TEST_ASSERT_EQUAL_UINT8(0, (uint8_t)Mode::Listen);
    TEST_ASSERT_EQUAL_UINT8(1, (uint8_t)Mode::Bridge);
}

static void test_stored_byte_round_trips()
{
    TEST_ASSERT_TRUE(modeFromNvs((uint8_t)Mode::Listen) == Mode::Listen);
    TEST_ASSERT_TRUE(modeFromNvs((uint8_t)Mode::Bridge) == Mode::Bridge);
}

static void test_names()
{
    TEST_ASSERT_EQUAL_STRING("listen", modeName(Mode::Listen));
    TEST_ASSERT_EQUAL_STRING("bridge", modeName(Mode::Bridge));
    Mode m = Mode::Bridge;
    TEST_ASSERT_TRUE(modeFromName("listen", m));
    TEST_ASSERT_TRUE(m == Mode::Listen);
    TEST_ASSERT_TRUE(modeFromName("bridge", m));
    TEST_ASSERT_TRUE(m == Mode::Bridge);
}

// A word that is not exactly a mode changes nothing: no prefix, no case
// folding, no number.
static void test_bad_names_are_refused()
{
    const char* const bad[] = {"", "b", "bridg", "bridge ", "bridges", "Bridge", "LISTEN", "1", "0", "on", "listen1"};
    for (const char* s : bad) {
        Mode m = Mode::Listen;
        TEST_ASSERT_FALSE_MESSAGE(modeFromName(s, m), s);
        TEST_ASSERT_TRUE(m == Mode::Listen);
    }
    Mode m = Mode::Listen;
    TEST_ASSERT_FALSE(modeFromName(nullptr, m));
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_only_one_is_bridge);
    RUN_TEST(test_absent_and_erased_are_listen);
    RUN_TEST(test_stored_byte_round_trips);
    RUN_TEST(test_names);
    RUN_TEST(test_bad_names_are_refused);
    return UNITY_END();
}
