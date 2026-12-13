#pragma once
#include <stddef.h>
#include <stdint.h>
#include "../core/Frame.h"

// From the bridge tasks to files: two lock-free rings (one per direction, so
// each has one producer), a "log" task on core 0 that merges them by time into
// candump text (core/CandumpFmt.h) and cuts it into chunks, and the chunk
// queue in PSRAM with its overflow to LittleFS (/q). Every decision is
// core/ChunkPolicy.h's.
//
// Nothing is lost silently: a ring or RAM overflow is counted and written into
// the log as a "# lost N frames" comment.
namespace LogStore
{
    // setup(), after Bridge::begin(): allocates the rings and the chunk memory
    // in PSRAM, mounts LittleFS (formats it on a failed mount), lists /q left
    // by earlier boots, starts the task. `boot` = this boot's number, `dev` =
    // "cb-XXXX".
    void begin(uint32_t boot, const char* dev);

    // Bridge task of direction `r.dir` only. Never blocks, never allocates.
    // false = the ring was full (counted here).
    bool push(const LogRec& r);

    // Any task except the bridge tasks: a "# <time> <text>" comment line.
    void note(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

    // The network task: whether GitHub is reachable now (WiFi up and the last
    // PUT did not fail). Chooses the seal age and the spill rule.
    void setOnline(bool online);

    // ---- the push task ---------------------------------------------------------
    struct Item {
        uint32_t boot = 0, seq = 0;
        const uint8_t* data = nullptr;   // the chunk's text; valid until done()
        size_t   len = 0;
        bool     fromFlash = false;
    };
    // The oldest unsent chunk: flash files first (they are older), then sealed
    // RAM chunks. false = nothing to send. One item is out at a time.
    bool take(Item& it);
    // sent: free the RAM chunk / mark the flash file for deletion (the log
    // task deletes it, under the flash-write rule). !sent: keep it for a
    // retry (it may still be spilled meanwhile).
    void done(const Item& it, bool sent);

    // Before a planned reboot (web, OTA): seal the open chunk and write every
    // RAM chunk to flash, whatever the bus is doing, the one a PUT is sending
    // included. Blocks until that is done (megabytes: a minute or more);
    // gives up when the flush has made no progress for `timeoutMs`.
    void flushToFlash(uint32_t timeoutMs = 5000);

    struct Status {
        uint32_t lines = 0;          // frame lines written
        uint32_t lostRing = 0;       // frames the rings refused
        uint32_t lostRam = 0;        // lines dropped: RAM and flash both full
        uint32_t ringPeak = 0;
        uint32_t fps = 0;            // frames in the last second
        uint32_t ramChunks = 0;  size_t ramBytes = 0;
        uint32_t flashFiles = 0; size_t flashBytes = 0;
        size_t   flashFree = 0;
        uint32_t spilled = 0;        // chunks written to flash this boot
        uint32_t seq = 0;            // the next chunk number
        bool     fsOk = false;
    };
    Status status();
}
