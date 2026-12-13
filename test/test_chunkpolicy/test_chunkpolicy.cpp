#include <unity.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include "core/CandumpFmt.h"
#include "core/ChunkPolicy.h"

using namespace ChunkPolicy;

void setUp() {}
void tearDown() {}

// ---- seal ---------------------------------------------------------------------

static void test_seal_table()
{
    const size_t L = Candump::LINE_MAX;
    struct { size_t bytes; uint32_t ageMs; bool online; bool want; } const t[] = {
        // An empty chunk is never sealed, however old.
        {0, 0, true, false},
        {0, 0xFFFFFFFFu, true, false},
        {0, 0xFFFFFFFFu, false, false},
        // By age: 60 s online, 20 s offline.
        {1, 0, true, false},
        {1, SEAL_MS_ONLINE - 1, true, false},
        {1, SEAL_MS_ONLINE, true, true},
        {1, SEAL_MS_OFFLINE - 1, false, false},
        {1, SEAL_MS_OFFLINE, false, true},
        {1, SEAL_MS_OFFLINE, true, false},
        // By size: when one more line would not fit.
        {CHUNK_MAX - L, 0, true, false},
        {CHUNK_MAX - L + 1, 0, true, true},
        {CHUNK_MAX - L + 1, 0, false, true},
        {CHUNK_MAX, 0, true, true},
        {CHUNK_MAX + 5, 0, true, true},
    };
    for (const auto& c : t)
        TEST_ASSERT_EQUAL_MESSAGE(c.want, shouldSeal(c.bytes, c.ageMs, c.online, L), "seal");
    TEST_ASSERT_LESS_THAN_UINT32(SEAL_MS_ONLINE, SEAL_MS_OFFLINE);
}

// ---- spill --------------------------------------------------------------------

static void test_spill_table()
{
    const size_t C = 100 * 1024;                 // the chunk in question
    const size_t ROOM = C + FLASH_SLACK;         // the least flash that takes it
    struct { size_t sealed; size_t chunk; bool online; uint32_t fps; size_t flashFree; bool want; } const t[] = {
        // Nothing sealed: nothing to spill.
        {0, 0, false, 0, 8u << 20, false},
        {0, C, false, 0, 8u << 20, false},
        {C, 0, false, 0, 8u << 20, false},
        // Offline: any sealed chunk, if the bus is quiet and flash has room.
        {C, C, false, 0, 8u << 20, true},
        {C, C, false, QUIET_FPS, 8u << 20, true},
        {C, C, false, QUIET_FPS + 1, 8u << 20, false},
        {C, C, false, 4200, 8u << 20, false},
        {C, C, false, 0, ROOM, true},
        {C, C, false, 0, ROOM - 1, false},
        {C, C, false, 0, FLASH_SLACK, false},
        {C, C, false, 0, FLASH_SLACK - 1, false},
        {C, C, false, 0, 0, false},
        // Online: only when the push is far behind.
        {C, C, true, 0, 8u << 20, false},
        {SPILL_BACKLOG, C, true, 0, 8u << 20, false},
        {SPILL_BACKLOG + 1, C, true, 0, 8u << 20, true},
        {RAM_BUDGET, C, true, 0, 8u << 20, true},
        {RAM_BUDGET, C, true, QUIET_FPS + 1, 8u << 20, false},   // never on a busy bus
        {RAM_BUDGET, C, true, 0, ROOM - 1, false},               // never past the slack
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); ++i) {
        const auto& c = t[i];
        char msg[32];
        snprintf(msg, sizeof(msg), "spill row %u", (unsigned)i);
        TEST_ASSERT_EQUAL_MESSAGE(c.want, shouldSpill(c.sealed, c.chunk, c.online, c.fps, c.flashFree), msg);
    }
}

static void test_spill_sizes_do_not_overflow()
{
    TEST_ASSERT_FALSE(shouldSpill(SIZE_MAX, SIZE_MAX, false, 0, SIZE_MAX));
    TEST_ASSERT_TRUE(shouldSpill(SIZE_MAX, CHUNK_MAX, true, 0, SIZE_MAX));
}

static void test_ram_room()
{
    TEST_ASSERT_TRUE(ramHasRoom(0, 0));
    TEST_ASSERT_TRUE(ramHasRoom(0, Candump::LINE_MAX));
    TEST_ASSERT_TRUE(ramHasRoom(RAM_BUDGET - 64, 64));
    TEST_ASSERT_FALSE(ramHasRoom(RAM_BUDGET - 63, 64));
    TEST_ASSERT_TRUE(ramHasRoom(RAM_BUDGET, 0));
    TEST_ASSERT_FALSE(ramHasRoom(RAM_BUDGET, 1));
    TEST_ASSERT_FALSE(ramHasRoom(RAM_BUDGET + 1, 0));
    TEST_ASSERT_FALSE(ramHasRoom(SIZE_MAX, 64));   // no wrap
    TEST_ASSERT_FALSE(ramHasRoom(64, SIZE_MAX));
}

static void test_the_sizes_hang_together()
{
    // A chunk with its last line stays under GitHub's 1 MB contents limit even
    // as base64 (x4/3).
    TEST_ASSERT_LESS_THAN_size_t(1000000, (CHUNK_MAX + Candump::LINE_MAX) * 4 / 3 + 512);
    TEST_ASSERT_GREATER_THAN_size_t(CHUNK_MAX, SPILL_BACKLOG);
    TEST_ASSERT_GREATER_THAN_size_t(SPILL_BACKLOG + 2 * CHUNK_MAX, RAM_BUDGET);
    TEST_ASSERT_GREATER_OR_EQUAL_size_t(SPILL_PIECE, CHUNK_MAX);
}

// ---- names --------------------------------------------------------------------

static void test_flash_name()
{
    char b[NAME_MAX];
    const size_t n = flashName(b, sizeof(b), 12, 34);
    TEST_ASSERT_EQUAL_STRING("/q/b00012-000034.candump", b);
    TEST_ASSERT_EQUAL_size_t(strlen(b), n);
    // The widest numbers still fit NAME_MAX.
    TEST_ASSERT_GREATER_THAN_size_t(0, flashName(b, sizeof(b), 0xFFFFFFFFu, 0xFFFFFFFFu));
    TEST_ASSERT_EQUAL_STRING("/q/b4294967295-4294967295.candump", b);
    // Too small: nothing, not a cut name.
    char s[24];
    TEST_ASSERT_EQUAL_size_t(0, flashName(s, sizeof(s), 12, 34));
    TEST_ASSERT_EQUAL_STRING("", s);
    TEST_ASSERT_EQUAL_size_t(0, flashName(s, 0, 12, 34));
    TEST_ASSERT_EQUAL_size_t(0, flashName(nullptr, 40, 12, 34));
}

static void test_flash_names_sort_oldest_first()
{
    const struct { uint32_t boot, seq; } order[] = {
        {0, 0}, {0, 1}, {0, 9}, {0, 10}, {0, 999999}, {1, 0}, {9, 5}, {10, 0}, {99, 123456}, {99999, 0},
    };
    char prev[NAME_MAX] = "";
    for (const auto& o : order) {
        char b[NAME_MAX];
        flashName(b, sizeof(b), o.boot, o.seq);
        TEST_ASSERT_TRUE_MESSAGE(strcmp(prev, b) < 0, b);
        strcpy(prev, b);
    }
}

static void test_flash_name_round_trip()
{
    const struct { uint32_t boot, seq; } v[] = {
        {0, 0}, {12, 34}, {99999, 999999}, {100000, 1000000}, {0xFFFFFFFFu, 0xFFFFFFFFu},
    };
    for (const auto& x : v) {
        char b[NAME_MAX];
        flashName(b, sizeof(b), x.boot, x.seq);
        uint32_t boot = 1, seq = 1;
        TEST_ASSERT_TRUE_MESSAGE(parseFlashName(b, boot, seq), b);
        TEST_ASSERT_EQUAL_UINT32(x.boot, boot);
        TEST_ASSERT_EQUAL_UINT32(x.seq, seq);
        // The bare name, as a directory listing gives it.
        boot = seq = 1;
        TEST_ASSERT_TRUE_MESSAGE(parseFlashName(b + 3, boot, seq), b + 3);
        TEST_ASSERT_EQUAL_UINT32(x.boot, boot);
        TEST_ASSERT_EQUAL_UINT32(x.seq, seq);
    }
}

static void test_flash_name_rejects_other_files()
{
    static const char* const BAD[] = {
        "", "/q/", "b", "/q/b00012-000034", "/q/b00012-000034.candump.tmp", "/q/b00012-000034.bin",
        "/q/00012-000034.candump", "/q/b00012_000034.candump", "/q/b-000034.candump",
        "/q/b00012-.candump", "/q/bx0012-000034.candump", "/q/b00012-0000x4.candump",
        "/q/b00012-000034.CANDUMP", "/q/b4294967296-000001.candump", "/q/b00001-4294967296.candump",
        "/q/b00012-000034.candump/", "/cap/0001.bin", "b+0012-000034.candump", "b00012--00034.candump",
    };
    for (const char* s : BAD) {
        uint32_t boot = 77, seq = 88;
        TEST_ASSERT_FALSE_MESSAGE(parseFlashName(s, boot, seq), s);
        TEST_ASSERT_EQUAL_UINT32(77, boot);    // untouched on failure
        TEST_ASSERT_EQUAL_UINT32(88, seq);
    }
    uint32_t boot, seq;
    TEST_ASSERT_FALSE(parseFlashName(nullptr, boot, seq));
}

static void test_repo_path_and_device_name()
{
    char dev[16];
    TEST_ASSERT_EQUAL_size_t(7, deviceName(dev, sizeof(dev), 0x0000A1B2C3D41A2Bull));
    TEST_ASSERT_EQUAL_STRING("cb-1A2B", dev);
    deviceName(dev, sizeof(dev), 0x00000000000000Full);
    TEST_ASSERT_EQUAL_STRING("cb-000F", dev);
    deviceName(dev, sizeof(dev), 0xFFFFFFFFFFFFFFFFull);
    TEST_ASSERT_EQUAL_STRING("cb-FFFF", dev);
    char tiny[7];
    TEST_ASSERT_EQUAL_size_t(0, deviceName(tiny, sizeof(tiny), 0x1A2B));

    char p[PATH_MAX_LEN];
    const size_t n = repoPath(p, sizeof(p), "cb-1A2B", 12, 34);
    TEST_ASSERT_EQUAL_STRING("cb-1A2B/boot-00012/000034.candump", p);
    TEST_ASSERT_EQUAL_size_t(strlen(p), n);
    TEST_ASSERT_GREATER_THAN_size_t(0, repoPath(p, sizeof(p), "cb-FFFF", 0xFFFFFFFFu, 0xFFFFFFFFu));
    TEST_ASSERT_EQUAL_STRING("cb-FFFF/boot-4294967295/4294967295.candump", p);
    char small[20];
    TEST_ASSERT_EQUAL_size_t(0, repoPath(small, sizeof(small), "cb-1A2B", 12, 34));
    TEST_ASSERT_EQUAL_STRING("", small);

    // Chunks of one boot sort by name in the order they were written
    // (tools/cb_log.py join relies on it).
    char a[PATH_MAX_LEN], b[PATH_MAX_LEN];
    repoPath(a, sizeof(a), "cb-1A2B", 12, 9);
    repoPath(b, sizeof(b), "cb-1A2B", 12, 10);
    TEST_ASSERT_TRUE(strcmp(a, b) < 0);
}

// ---- the answer to a PUT -------------------------------------------------------

static void test_after_put()
{
    TEST_ASSERT_TRUE(afterPut(200) == After::Done);
    TEST_ASSERT_TRUE(afterPut(201) == After::Done);
    // The path exists: the chunk was sent, the reply was lost. Sending it again
    // must not loop for ever.
    TEST_ASSERT_TRUE(afterPut(422) == After::Done);
    TEST_ASSERT_TRUE(afterPut(401) == After::Stop);
    TEST_ASSERT_TRUE(afterPut(404) == After::Stop);
    const int retry[] = {0, -1, -11, 100, 204, 301, 302, 400, 403, 408, 409, 429, 500, 502, 503, 504, 599};
    for (int st : retry) TEST_ASSERT_TRUE_MESSAGE(afterPut(st) == After::Retry, "retry");
}

static void test_backoff()
{
    TEST_ASSERT_EQUAL_UINT32(5000, nextBackoffMs(0));
    const uint32_t want[] = {10000, 20000, 40000, 80000, 160000, 320000, 600000, 600000, 600000};
    uint32_t b = nextBackoffMs(0);
    for (uint32_t w : want) {
        b = nextBackoffMs(b);
        TEST_ASSERT_EQUAL_UINT32(w, b);
    }
    TEST_ASSERT_EQUAL_UINT32(600000, nextBackoffMs(299999 + 1));
    TEST_ASSERT_EQUAL_UINT32(599998, nextBackoffMs(299999));
    TEST_ASSERT_EQUAL_UINT32(600000, nextBackoffMs(600001));
    TEST_ASSERT_EQUAL_UINT32(600000, nextBackoffMs(0x80000000u));   // no wrap to a short wait
    TEST_ASSERT_EQUAL_UINT32(600000, nextBackoffMs(0xFFFFFFFFu));
    TEST_ASSERT_EQUAL_UINT32(2, nextBackoffMs(1));
}

// ---- settings -------------------------------------------------------------------

static void test_token()
{
    TEST_ASSERT_TRUE(tokenOk("ghp_0123456789abcdefABCDEF0123456789abcd"));
    TEST_ASSERT_TRUE(tokenOk("github_pat_11ABCDEFG0aBcDeFgHiJkL_mNoPqRsTuVwXyZ0123456789"));
    TEST_ASSERT_TRUE(tokenOk(std::string(20, 'a').c_str()));
    TEST_ASSERT_FALSE(tokenOk(std::string(19, 'a').c_str()));
    TEST_ASSERT_TRUE(tokenOk(std::string(255, 'Z').c_str()));
    TEST_ASSERT_FALSE(tokenOk(std::string(256, 'Z').c_str()));
    TEST_ASSERT_FALSE(tokenOk(""));
    TEST_ASSERT_FALSE(tokenOk(nullptr));
    static const char* const BAD[] = {
        "ghp_0123456789abcdef 0123456789",    // a space
        "ghp_0123456789abcdef-0123456789",
        "ghp_0123456789abcdef.0123456789",
        "ghp_0123456789abcdef\n0123456789",   // would split the HTTP header
        "ghp_0123456789abcdef\r0123456789",
        "ghp_0123456789abcdef\"0123456789",
        "ghp_0123456789abcdef/0123456789",
        "ghp_0123456789abcdef\xD1\x8F" "0123456789",   // not ASCII
        "Bearer ghp_0123456789abcdef0123456789",
    };
    for (const char* s : BAD) TEST_ASSERT_FALSE_MESSAGE(tokenOk(s), s);
}

// Mode::Listen forwards nothing: offline, a busy bus must not keep the log in
// RAM until the power cut. Mode::Bridge and online keep the quiet rule.
static void test_quiet_rule_is_off_only_offline_and_not_forwarding()
{
    TEST_ASSERT_EQUAL_UINT32(0, spillFps(3000, false, false));
    TEST_ASSERT_EQUAL_UINT32(3000, spillFps(3000, true, false));
    TEST_ASSERT_EQUAL_UINT32(3000, spillFps(3000, false, true));
    TEST_ASSERT_EQUAL_UINT32(3000, spillFps(3000, true, true));
    TEST_ASSERT_EQUAL_UINT32(7, spillFps(7, true, true));
    // What that does to the spill: offline on a busy bus, listen spills, bridge does not.
    const size_t room = FLASH_SLACK + CHUNK_MAX;
    TEST_ASSERT_TRUE(shouldSpill(CHUNK_MAX, CHUNK_MAX, false, spillFps(3000, false, false), room));
    TEST_ASSERT_FALSE(shouldSpill(CHUNK_MAX, CHUNK_MAX, false, spillFps(3000, false, true), room));
    // Online and listening: the push is the way out, the backlog rule and the quiet rule hold.
    TEST_ASSERT_FALSE(shouldSpill(SPILL_BACKLOG + 1, CHUNK_MAX, true, spillFps(3000, true, false), room));
}

static void test_a_pushed_file_is_deleted_on_a_busy_bus_only_when_not_forwarding()
{
    TEST_ASSERT_TRUE(shouldReap(0, true));
    TEST_ASSERT_TRUE(shouldReap(QUIET_FPS, true));
    TEST_ASSERT_FALSE(shouldReap(QUIET_FPS + 1, true));
    TEST_ASSERT_TRUE(shouldReap(QUIET_FPS + 1, false));
    TEST_ASSERT_TRUE(shouldReap(4000, false));
}

static void test_crc32_is_zlibs()
{
    TEST_ASSERT_EQUAL_HEX32(0xCBF43926u, crc32((const uint8_t*)"123456789", 9));
    TEST_ASSERT_EQUAL_HEX32(0u, crc32(nullptr, 0));
    TEST_ASSERT_TRUE(crc32((const uint8_t*)"# boot 1 unix 1", 15) != crc32((const uint8_t*)"# boot 1 unix 2", 15));
}

// The name a chunk takes when its own is held by another life's file.
static void test_alt_repo_path()
{
    char p[PATH_MAX_LEN], q[PATH_MAX_LEN];
    const size_t n = repoPathAlt(p, sizeof(p), "cb-1A2B", 12, 34, 0x9F3A11C0u);
    TEST_ASSERT_EQUAL_STRING("cb-1A2B/boot-00012/000034-9F3A11C0.candump", p);
    TEST_ASSERT_EQUAL_size_t(strlen(p), n);
    // Leading zeros stay: the name is the same on every retry.
    repoPathAlt(p, sizeof(p), "cb-1A2B", 12, 34, 0x1Au);
    TEST_ASSERT_EQUAL_STRING("cb-1A2B/boot-00012/000034-0000001A.candump", p);
    // Never the plain path; in the same directory, between the chunks before and after.
    repoPath(q, sizeof(q), "cb-1A2B", 12, 34);
    TEST_ASSERT_TRUE(strcmp(q, p) != 0);
    repoPath(q, sizeof(q), "cb-1A2B", 12, 33);
    TEST_ASSERT_TRUE(strcmp(q, p) < 0);
    repoPath(q, sizeof(q), "cb-1A2B", 12, 35);
    TEST_ASSERT_TRUE(strcmp(p, q) < 0);
    TEST_ASSERT_GREATER_THAN_size_t(0, repoPathAlt(p, sizeof(p), "cb-FFFF", 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu));
    char small[40];
    TEST_ASSERT_EQUAL_size_t(0, repoPathAlt(small, sizeof(small), "cb-1A2B", 12, 34, 1));
    TEST_ASSERT_EQUAL_STRING("", small);
    TEST_ASSERT_EQUAL(422, HTTP_EXISTS);
}

static void test_repo()
{
    static const char* const GOOD[] = {
        "Barbedx/megaopen-logs", "Barbedx/CanBridge", "a/b", "A-b_c.d/E-f_g.h", "0/1", "o/.github",
    };
    for (const char* s : GOOD) TEST_ASSERT_TRUE_MESSAGE(repoOk(s), s);
    static const char* const BAD[] = {
        "", "a", "ab", "/", "a/", "/b", "//", "a//b", "a/b/c", "/a/b", "a/b/", "noslash",
        "a b/c", "a/b c", "a/b\n", "a/b?x", "a/b#x", "a/b%2F", "a\\b", "a:b/c", "a/b@c",
        "https://github.com/a/b", "a/\xD1\x8F",
    };
    for (const char* s : BAD) TEST_ASSERT_FALSE_MESSAGE(repoOk(s), s);
    TEST_ASSERT_FALSE(repoOk(nullptr));
    // At most 100 chars.
    const std::string r100 = std::string(50, 'o') + "/" + std::string(49, 'n');
    const std::string r101 = std::string(50, 'o') + "/" + std::string(50, 'n');
    TEST_ASSERT_TRUE(repoOk(r100.c_str()));
    TEST_ASSERT_FALSE(repoOk(r101.c_str()));
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_seal_table);
    RUN_TEST(test_spill_table);
    RUN_TEST(test_spill_sizes_do_not_overflow);
    RUN_TEST(test_ram_room);
    RUN_TEST(test_the_sizes_hang_together);
    RUN_TEST(test_flash_name);
    RUN_TEST(test_flash_names_sort_oldest_first);
    RUN_TEST(test_flash_name_round_trip);
    RUN_TEST(test_flash_name_rejects_other_files);
    RUN_TEST(test_repo_path_and_device_name);
    RUN_TEST(test_quiet_rule_is_off_only_offline_and_not_forwarding);
    RUN_TEST(test_a_pushed_file_is_deleted_on_a_busy_bus_only_when_not_forwarding);
    RUN_TEST(test_crc32_is_zlibs);
    RUN_TEST(test_alt_repo_path);
    RUN_TEST(test_after_put);
    RUN_TEST(test_backoff);
    RUN_TEST(test_token);
    RUN_TEST(test_repo);
    return UNITY_END();
}
