#pragma once
#include <stddef.h>
#include <stdint.h>
#include <limits.h>
// <limits.h> has a macro of the same name as a constant below (newlib, glibc):
// pulled in here first, so its include guard keeps it from coming back.
#undef NAME_MAX

// The log leaves the board in CHUNKS: one chunk = one text file = one GitHub
// commit. This is every decision about them, with no I/O, so the host tests
// cover it. The life of a chunk:
//
//   open (RAM) -> sealed (RAM) -> [spilled to flash /q/...] -> pushed -> freed
//
// ONLINE AND HEALTHY, flash is never written: sealed chunks go from RAM to
// GitHub. A flash write stops the CPU caches, and with them the CAN interrupt
// handlers, for the length of a sector erase (tens of ms): frames could be
// lost. So spilling happens only when it must (offline, or the push is far
// behind) and only while the bus is quiet.
//
// IN MODE LISTEN nothing is forwarded, so a write can cost only log lines (the
// controllers count what they lost: "hw="), while a car driven away from WiFi
// has a busy bus until its power is cut and would lose the whole drive. There
// the quiet rule is off for an offline spill and for deleting a pushed file
// (spillFps, shouldReap).
namespace ChunkPolicy
{
    constexpr size_t   CHUNK_MAX       = 256 * 1024;  // text bytes per chunk
    constexpr uint32_t SEAL_MS_ONLINE  = 60000;       // a non-empty open chunk is sealed at this age
    constexpr uint32_t SEAL_MS_OFFLINE = 20000;       // offline: a power cut loses at most this tail
    constexpr size_t   RAM_BUDGET      = 4u * 1024 * 1024;  // all chunks held in PSRAM
    constexpr size_t   SPILL_BACKLOG   = 512 * 1024;  // online: sealed RAM bytes before spilling
    constexpr size_t   FLASH_SLACK     = 256 * 1024;  // never fill the filesystem past this
    constexpr uint32_t QUIET_FPS       = 50;          // "the bus is quiet": frames in the last second
    constexpr size_t   SPILL_PIECE     = 4096;        // bytes per flash write, quiet re-checked between

    // Seal the open chunk? `lineMax` = room one more line needs.
    bool shouldSeal(size_t bytes, uint32_t ageMs, bool online, size_t lineMax);

    // Spill the oldest sealed RAM chunk to flash now?
    //   offline: any sealed chunk; online: only past SPILL_BACKLOG.
    //   Never unless the bus is quiet and flash has room for it.
    bool shouldSpill(size_t sealedRamBytes, size_t chunkBytes, bool online,
                     uint32_t fpsLastSecond, size_t flashFreeBytes);

    // The fps to give shouldSpill(): 0 (as if quiet) when offline and nothing
    // is forwarded, else as measured.
    uint32_t spillFps(uint32_t fpsLastSecond, bool online, bool forwarding);
    // Delete a pushed flash file now? It is a flash write too, and the push
    // task must not do it: while forwarding, only on a quiet bus.
    bool shouldReap(uint32_t fpsLastSecond, bool forwarding);

    // Room for one more line of `lineLen` in RAM? false = the frame's line is
    // dropped (counted, and a "# lost" comment follows when room returns).
    bool ramHasRoom(size_t ramBytesHeld, size_t lineLen);

    // --- names ------------------------------------------------------------------
    // Flash: "/q/b00012-000034.candump" (flat directory; sorts oldest first).
    constexpr size_t NAME_MAX = 40;
    size_t flashName(char* out, size_t n, uint32_t boot, uint32_t seq);
    // Accepts the full path or the bare file name.
    bool   parseFlashName(const char* name, uint32_t& boot, uint32_t& seq);
    // GitHub, under the repo root: "cb-1A2B/boot-00012/000034.candump".
    constexpr size_t PATH_MAX_LEN = 64;
    size_t repoPath(char* out, size_t n, const char* dev, uint32_t boot, uint32_t seq);
    // "cb-1A2B/boot-00012/000034-9F3A11C0.candump": where a chunk goes when
    // repoPath() is taken by OTHER text (HTTP_EXISTS below). crc = crc32() of
    // the chunk, so a retry meets its own file.
    size_t repoPathAlt(char* out, size_t n, const char* dev, uint32_t boot, uint32_t seq, uint32_t crc);
    // IEEE 802.3 (zlib's): crc32("123456789") = 0xCBF43926.
    uint32_t crc32(const uint8_t* p, size_t n);
    // "cb-%04X" from the low 16 bits of the efuse MAC.
    size_t deviceName(char* out, size_t n, uint64_t efuseMac);

    // --- the answer to a PUT ----------------------------------------------------
    // 422 = the path exists. Mostly our own chunk (sent, the reply was lost).
    // But a board whose NVS was wiped counts its boots from 1 again and meets
    // the files of its earlier life: GhPush reads the file back, and only the
    // same text is Done; other text sends the chunk to repoPathAlt().
    constexpr int HTTP_EXISTS = 422;
    enum class After : uint8_t {
        Done,    // 200/201 created; 422 = the path exists (see HTTP_EXISTS)
        Retry,   // no answer, 403, 409, 5xx...: keep the chunk, back off
        Stop,    // 401 bad token, 404 no such repo: stop until the settings change
    };
    After afterPut(int httpStatus);
    // 0 -> 5 s, then doubling, capped at 10 min.
    uint32_t nextBackoffMs(uint32_t prevMs);

    // Settings checks, as MegaOpen's LogPush: token = 20..255 of [A-Za-z0-9_];
    // repo = "owner/name", exactly one '/', both parts non-empty, of
    // [A-Za-z0-9._-], at most 100 chars.
    bool tokenOk(const char* tok);
    bool repoOk(const char* repo);
}
