#include "ChunkPolicy.h"
#include <stdio.h>
#include <string.h>

namespace
{
    bool isAlnum(char c)
    {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    }

    // snprintf's result as a length: 0 when it did not fit (a cut name would
    // point at another file).
    size_t fit(char* out, size_t n, int w)
    {
        if (w > 0 && (size_t)w < n) return (size_t)w;
        if (out && n) out[0] = 0;
        return 0;
    }

    // Decimal digits only, no sign, no overflow past 32 bits.
    bool parseU32(const char*& p, uint32_t& v)
    {
        if (*p < '0' || *p > '9') return false;
        uint64_t x = 0;
        for (; *p >= '0' && *p <= '9'; ++p) {
            x = x * 10 + (uint64_t)(*p - '0');
            if (x > 0xFFFFFFFFull) return false;
        }
        v = (uint32_t)x;
        return true;
    }
}

namespace ChunkPolicy
{
    bool shouldSeal(size_t bytes, uint32_t ageMs, bool online, size_t lineMax)
    {
        if (bytes == 0) return false;   // an empty chunk is never a commit
        if (bytes + lineMax > CHUNK_MAX) return true;
        return ageMs >= (online ? SEAL_MS_ONLINE : SEAL_MS_OFFLINE);
    }

    bool shouldSpill(size_t sealedRamBytes, size_t chunkBytes, bool online,
                     uint32_t fpsLastSecond, size_t flashFreeBytes)
    {
        if (chunkBytes == 0 || sealedRamBytes == 0) return false;
        if (fpsLastSecond > QUIET_FPS) return false;
        if (flashFreeBytes < FLASH_SLACK || flashFreeBytes - FLASH_SLACK < chunkBytes) return false;
        return online ? sealedRamBytes > SPILL_BACKLOG : true;
    }

    uint32_t spillFps(uint32_t fpsLastSecond, bool online, bool forwarding)
    {
        return !online && !forwarding ? 0 : fpsLastSecond;
    }

    bool shouldReap(uint32_t fpsLastSecond, bool forwarding)
    {
        return !forwarding || fpsLastSecond <= QUIET_FPS;
    }

    bool ramHasRoom(size_t ramBytesHeld, size_t lineLen)
    {
        return ramBytesHeld <= RAM_BUDGET && lineLen <= RAM_BUDGET - ramBytesHeld;
    }

    size_t flashName(char* out, size_t n, uint32_t boot, uint32_t seq)
    {
        if (!out || n == 0) return 0;
        return fit(out, n, snprintf(out, n, "/q/b%05lu-%06lu.candump",
                                    (unsigned long)boot, (unsigned long)seq));
    }

    bool parseFlashName(const char* name, uint32_t& boot, uint32_t& seq)
    {
        if (!name) return false;
        const char* p = strrchr(name, '/');
        p = p ? p + 1 : name;
        if (*p++ != 'b') return false;
        uint32_t b = 0, s = 0;
        if (!parseU32(p, b) || *p++ != '-' || !parseU32(p, s)) return false;
        if (strcmp(p, ".candump") != 0) return false;
        boot = b;
        seq = s;
        return true;
    }

    size_t repoPath(char* out, size_t n, const char* dev, uint32_t boot, uint32_t seq)
    {
        if (!out || n == 0) return 0;
        return fit(out, n, snprintf(out, n, "%s/boot-%05lu/%06lu.candump", dev ? dev : "",
                                    (unsigned long)boot, (unsigned long)seq));
    }

    size_t repoPathAlt(char* out, size_t n, const char* dev, uint32_t boot, uint32_t seq, uint32_t crc)
    {
        if (!out || n == 0) return 0;
        return fit(out, n, snprintf(out, n, "%s/boot-%05lu/%06lu-%08lX.candump", dev ? dev : "",
                                    (unsigned long)boot, (unsigned long)seq, (unsigned long)crc));
    }

    uint32_t crc32(const uint8_t* p, size_t n)
    {
        uint32_t c = 0xFFFFFFFFu;
        for (size_t i = 0; i < n; ++i) {
            c ^= p[i];
            for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
        return ~c;
    }

    size_t deviceName(char* out, size_t n, uint64_t efuseMac)
    {
        if (!out || n == 0) return 0;
        return fit(out, n, snprintf(out, n, "cb-%04X", (unsigned)(efuseMac & 0xFFFF)));
    }

    After afterPut(int httpStatus)
    {
        switch (httpStatus) {
            case 200: case 201: case 422: return After::Done;
            case 401: case 404:           return After::Stop;
            default:                      return After::Retry;
        }
    }

    uint32_t nextBackoffMs(uint32_t prevMs)
    {
        constexpr uint32_t FIRST_MS = 5000, MAX_MS = 600000;
        if (prevMs == 0) return FIRST_MS;
        return prevMs >= MAX_MS / 2 ? MAX_MS : prevMs * 2;
    }

    bool tokenOk(const char* tok)
    {
        if (!tok) return false;
        const size_t n = strlen(tok);
        if (n < 20 || n > 255) return false;
        for (size_t i = 0; i < n; ++i)
            if (!isAlnum(tok[i]) && tok[i] != '_') return false;
        return true;
    }

    bool repoOk(const char* repo)
    {
        if (!repo) return false;
        const size_t n = strlen(repo);
        if (n < 3 || n > 100) return false;
        int slash = 0;
        for (size_t i = 0; i < n; ++i) {
            const char c = repo[i];
            if (c == '/') { if (++slash > 1 || i == 0 || i == n - 1) return false; continue; }
            if (!isAlnum(c) && c != '-' && c != '_' && c != '.') return false;
        }
        return slash == 1;
    }
}
