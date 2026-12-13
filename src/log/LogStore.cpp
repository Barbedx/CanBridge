#include "LogStore.h"
#include <Arduino.h>
#include <LittleFS.h>
#include <atomic>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "../Config.h"
#include "../bridge/Bridge.h"
// <limits.h> defines LINE_MAX too.
#undef LINE_MAX
#include "../core/CandumpFmt.h"
// <limits.h> defines a NAME_MAX macro; ChunkPolicy.h has a constant of that name.
#undef NAME_MAX
#include "../core/ChunkPolicy.h"
#include "../core/SpscRing.h"

namespace LogStore
{
    namespace
    {
        constexpr uint32_t CAP_PS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        constexpr uint32_t CAP_IN = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        void* psAlloc(size_t n) { return heap_caps_malloc_prefer(n, 2, CAP_PS, CAP_IN); }

        constexpr uint32_t PASS_MS = 20;
        // A record is written once it is this old: by then the other
        // direction's records of the same moment are in their ring too.
        constexpr int64_t  HOLD_US = 2000;
        constexpr size_t   RING_FALLBACK = 1024;   // no PSRAM: internal RAM
        // Sealed chunks are shrunk to their text, so a quiet hour offline with
        // a full flash can leave many small ones.
        constexpr size_t   MAX_CHUNKS = 64;
        // More than 4 kB blocks in the partition: the index never overflows.
        constexpr size_t   MAX_FILES = 2560;
        constexpr size_t   NOTE_N = 16;
        constexpr size_t   NOTE_LEN = 320;
        constexpr uint32_t SPILL_RETRY_MS = 10000;   // after a failed flash write
        constexpr const char* DIR = "/q";
        // One spill at a time, so one name; renamed when the file is whole.
        constexpr const char* TMP = "/q/spill.tmp";

        // ---- from the bridge: lock-free ---------------------------------------
        SpscRing<LogRec>      s_ring[2];
        std::atomic<uint32_t> s_in{0};         // frames offered, for the fps
        std::atomic<uint32_t> s_lostRing{0};
        std::atomic<bool>     s_online{false};

        // ---- notes ------------------------------------------------------------
        struct Note { int64_t tUs; char text[NOTE_LEN]; };
        SemaphoreHandle_t     s_noteMx = nullptr;
        Note*                 s_notes = nullptr;
        size_t                s_noteHead = 0;  // next to read
        std::atomic<uint32_t> s_noteCount{0};

        // ---- chunks -----------------------------------------------------------
        struct Chunk {
            uint8_t* data = nullptr;
            size_t   len = 0;
            uint32_t seq = 0;
            bool     out = false;   // with the push task: not freed
            // A flush wrote it to flash while it was out: done() frees it
            // whatever the PUT's answer, the file is the copy that stays.
            bool     onFlash = false;
        };
        // dead: pushed (or unreadable); the log task deletes it (reapStep).
        struct FlashEnt { uint32_t boot, seq, size; bool dead; };

        // s_mx guards the sealed list, the flash index and the item that is out.
        SemaphoreHandle_t s_mx = nullptr;
        Chunk     s_sealed[MAX_CHUNKS];        // oldest first
        size_t    s_nSealed = 0;
        size_t    s_sealedBytes = 0;
        FlashEnt* s_files = nullptr;           // sorted, oldest first
        size_t    s_nFiles = 0;
        size_t    s_flashBytes = 0;
        size_t    s_nDead = 0;
        bool      s_outActive = false;
        uint8_t*  s_outBuf = nullptr;          // a flash file read for sending

        // The open chunk: the log task's alone.
        Chunk    s_open;
        bool     s_isOpen = false;
        uint32_t s_openMs = 0;
        uint32_t s_seq = 0;

        // The spill in progress: the log task's alone.
        struct {
            bool     active = false;
            uint32_t seq = 0;
            size_t   off = 0;
            File     f;
        } s_sp;
        uint8_t  s_piece[ChunkPolicy::SPILL_PIECE];
        uint32_t s_spillRetryMs = 0;
        bool     s_spillHeld = false;          // waiting after a failed write

        // usedBytes() walks the filesystem: asked only when it changed.
        volatile size_t s_flashFree = 0;
        volatile bool   s_fsOk = false;

        uint32_t s_boot = 0;
        char     s_dev[16] = "";
        TaskHandle_t s_task = nullptr;

        volatile uint32_t s_lines = 0, s_lostRam = 0, s_spilled = 0, s_fps = 0;
        uint32_t s_lostSaid = 0;               // of lostRing + lostRam, already in the log
        int64_t  s_lostAtUs = 0;               // when the unsaid loss was noticed, 0 = none
        bool     s_forwarding = false;         // Mode::Bridge, fixed for the boot
        uint32_t s_winMs = 0, s_winIn = 0, s_fpsLast = 0;

        // Each flushToFlash() takes the next number and waits for it to be
        // served; step counts the flash writes of a flush, for "still going".
        std::atomic<uint32_t> s_flushAsk{0}, s_flushAck{0}, s_flushStep{0};

        struct Lock {
            Lock()  { xSemaphoreTake(s_mx, portMAX_DELAY); }
            ~Lock() { xSemaphoreGive(s_mx); }
        };

        void refreshFree()
        {
            if (!s_fsOk) return;
            const size_t total = LittleFS.totalBytes(), used = LittleFS.usedBytes();
            s_flashFree = total > used ? total - used : 0;
        }

        // ---- the flash index (s_mx held) --------------------------------------
        bool older(const FlashEnt& a, uint32_t boot, uint32_t seq)
        {
            return a.boot < boot || (a.boot == boot && a.seq < seq);
        }

        void fileAdd(uint32_t boot, uint32_t seq, uint32_t size)
        {
            if (!s_files || s_nFiles >= MAX_FILES) return;
            size_t i = s_nFiles;
            while (i > 0 && !older(s_files[i - 1], boot, seq)) --i;
            memmove(&s_files[i + 1], &s_files[i], (s_nFiles - i) * sizeof(FlashEnt));
            s_files[i] = FlashEnt{boot, seq, size, false};
            ++s_nFiles;
            s_flashBytes += size;
        }

        void fileDrop(uint32_t boot, uint32_t seq)
        {
            for (size_t i = 0; i < s_nFiles; ++i) {
                if (s_files[i].boot != boot || s_files[i].seq != seq) continue;
                s_flashBytes -= s_files[i].size;
                if (s_files[i].dead) --s_nDead;
                memmove(&s_files[i], &s_files[i + 1], (s_nFiles - i - 1) * sizeof(FlashEnt));
                --s_nFiles;
                return;
            }
        }

        void fileKill(uint32_t boot, uint32_t seq)
        {
            for (size_t i = 0; i < s_nFiles; ++i) {
                if (s_files[i].boot != boot || s_files[i].seq != seq || s_files[i].dead) continue;
                s_files[i].dead = true;
                ++s_nDead;
                return;
            }
        }

        // ---- the sealed list (s_mx held) --------------------------------------
        int sealedFind(uint32_t seq)
        {
            for (size_t i = 0; i < s_nSealed; ++i)
                if (s_sealed[i].seq == seq) return (int)i;
            return -1;
        }

        void sealedFree(int i)
        {
            heap_caps_free(s_sealed[i].data);
            s_sealedBytes -= s_sealed[i].len;
            for (size_t k = (size_t)i; k + 1 < s_nSealed; ++k) s_sealed[k] = s_sealed[k + 1];
            s_sealed[--s_nSealed] = Chunk{};
        }

        // ---- the open chunk (log task) ----------------------------------------
        bool sealOpen()
        {
            if (!s_isOpen) return true;
            {
                Lock l;
                if (s_nSealed >= MAX_CHUNKS) return false;
            }
            // Give back what the chunk did not use. A failed shrink keeps the block.
            uint8_t* p = (uint8_t*)heap_caps_realloc(s_open.data, s_open.len ? s_open.len : 1, CAP_PS);
            if (p) s_open.data = p;
            Lock l;
            s_sealed[s_nSealed++] = s_open;
            s_sealedBytes += s_open.len;
            s_open = Chunk{};
            s_isOpen = false;
            return true;
        }

        bool openChunk()
        {
            size_t held;
            {
                Lock l;
                held = s_sealedBytes;
            }
            // A whole block or nothing: an open chunk always has room for its lines.
            if (!ChunkPolicy::ramHasRoom(held, ChunkPolicy::CHUNK_MAX)) return false;
            uint8_t* d = (uint8_t*)psAlloc(ChunkPolicy::CHUNK_MAX);
            if (!d) return false;
            const time_t now = time(nullptr);
            const Bridge::Status b = Bridge::status();
            const int n = snprintf((char*)d, ChunkPolicy::CHUNK_MAX,
                                   "# canbridge " CB_VERSION " dev %s boot %u chunk %u mode %s rate %u unix %lu\n",
                                   s_dev, (unsigned)s_boot, (unsigned)s_seq, modeName(b.mode),
                                   (unsigned)b.bps,
                                   // Before SNTP answers the clock counts from 1970.
                                   (unsigned long)(now > 1600000000 ? now : 0));
            s_open.data = d;
            s_open.len = (size_t)n;
            s_open.seq = s_seq++;
            s_open.out = false;
            s_openMs = millis();
            s_isOpen = true;
            return true;
        }

        // false: no RAM for it (the caller counts what it lost).
        bool append(const char* s, size_t n)
        {
            if (s_isOpen) {
                const bool full = s_open.len + n > ChunkPolicy::CHUNK_MAX;
                if (full || ChunkPolicy::shouldSeal(s_open.len, millis() - s_openMs, s_online.load(), n)) {
                    if (!sealOpen() && full) return false;
                }
            }
            if (!s_isOpen && !openChunk()) return false;
            if (s_open.len + n > ChunkPolicy::CHUNK_MAX) return false;
            memcpy(s_open.data + s_open.len, s, n);
            s_open.len += n;
            return true;
        }

        bool appendComment(int64_t tUs, const char* text)
        {
            char line[NOTE_LEN + 32];
            const size_t n = Candump::formatComment(line, sizeof(line), tUs, text);
            return n && append(line, n);
        }

        void emitFrame(const LogRec& r)
        {
            char line[Candump::LINE_MAX];
            const size_t n = Candump::formatLine(line, sizeof(line), r);
            if (!n || !append(line, n)) { ++s_lostRam; return; }
            ++s_lines;
            // The line format has no place for it, and it must not go unseen.
            if (r.flags & LogRec::F_DROP) appendComment(r.tUs, "not forwarded: the other port's TX queue was full");
        }

        // Stamped when the loss was noticed and merged by that time: records
        // older than the loss are still in the rings and go before it.
        void sayLost()
        {
            const uint32_t lost = s_lostRing.load() + s_lostRam;
            char text[40];
            snprintf(text, sizeof(text), "lost %u frames", (unsigned)(lost - s_lostSaid));
            if (appendComment(s_lostAtUs, text)) s_lostSaid = lost;
            // No room for it: noticed again, with a new time, on the next pass.
            s_lostAtUs = 0;
        }

        // Both rings, the notes and the loss marker, merged by time.
        void drain()
        {
            if (!s_lostAtUs && s_lostRing.load() + s_lostRam != s_lostSaid) s_lostAtUs = esp_timer_get_time();
            const int64_t limit = esp_timer_get_time() - HOLD_US;
            for (;;) {
                const LogRec* a = s_ring[0].peek();
                const LogRec* b = s_ring[1].peek();
                int src = -1;
                int64_t t = 0;
                if (a) { src = 0; t = a->tUs; }
                if (b && (src < 0 || b->tUs < t)) { src = 1; t = b->tUs; }
                if (s_noteCount.load() > 0) {
                    xSemaphoreTake(s_noteMx, portMAX_DELAY);
                    const int64_t tn = s_notes[s_noteHead].tUs;
                    if (src < 0 || tn < t) { src = 2; t = tn; }
                    xSemaphoreGive(s_noteMx);
                }
                if (s_lostAtUs && (src < 0 || s_lostAtUs < t)) { src = 3; t = s_lostAtUs; }
                if (src < 0 || t > limit) break;
                if (src == 3) {
                    sayLost();
                } else if (src == 2) {
                    static char text[NOTE_LEN];
                    xSemaphoreTake(s_noteMx, portMAX_DELAY);
                    memcpy(text, s_notes[s_noteHead].text, NOTE_LEN);
                    s_noteHead = (s_noteHead + 1) % NOTE_N;
                    --s_noteCount;
                    xSemaphoreGive(s_noteMx);
                    appendComment(t, text);
                } else {
                    LogRec r;
                    if (s_ring[src].pop(r)) emitFrame(r);
                }
            }
            if (s_isOpen && ChunkPolicy::shouldSeal(s_open.len, millis() - s_openMs, s_online.load(),
                                                    Candump::LINE_MAX))
                sealOpen();
        }

        void updateFps()
        {
            const uint32_t now = millis(), in = s_in.load();
            if (now - s_winMs >= 1000) {
                s_fpsLast = in - s_winIn;
                s_winIn = in;
                s_winMs = now;
            }
            // The running second counts too: a bus that wakes is seen at once.
            const uint32_t cur = in - s_winIn;
            s_fps = cur > s_fpsLast ? cur : s_fpsLast;
        }

        // ---- spill ------------------------------------------------------------
        void spillAbort(bool hold)
        {
            if (s_sp.f) s_sp.f.close();
            // After a failed write only. A spill the push overtook leaves its
            // half file: the next spill truncates it, under the write rule.
            if (hold) LittleFS.remove(TMP);
            s_sp.active = false;
            if (hold) { s_spillHeld = true; s_spillRetryMs = millis(); }
            refreshFree();
        }

        // One step: start a spill, or write one piece, or finish. false =
        // nothing was done (nothing to spill, not allowed now, or it failed).
        // force = flushToFlash(): the quiet rule and the backlog rule are off,
        // and the chunk that is out with the push task is written too (a
        // reboot would cut its PUT): it stays in RAM for the push, marked.
        bool spillStep(bool force)
        {
            if (!s_fsOk) return false;
            const bool     online = force ? false : s_online.load();
            const uint32_t fps = force ? 0 : ChunkPolicy::spillFps(s_fps, online, s_forwarding);

            if (!s_sp.active) {
                if (s_spillHeld && !force) {
                    if (millis() - s_spillRetryMs < SPILL_RETRY_MS) return false;
                    s_spillHeld = false;
                }
                uint32_t seq = 0;
                size_t len = 0, sealed = 0;
                bool found = false;
                {
                    Lock l;
                    if (s_nFiles >= MAX_FILES) return false;
                    sealed = s_sealedBytes;
                    for (size_t i = 0; i < s_nSealed && !found; ++i) {
                        if (s_sealed[i].onFlash || (s_sealed[i].out && !force)) continue;
                        seq = s_sealed[i].seq;
                        len = s_sealed[i].len;
                        found = true;
                    }
                }
                if (!found) return false;
                if (!ChunkPolicy::shouldSpill(sealed, len, online, fps, s_flashFree)) return false;
                s_sp.f = LittleFS.open(TMP, FILE_WRITE);
                if (!s_sp.f) { spillAbort(true); return false; }
                s_sp.active = true;
                s_sp.seq = seq;
                s_sp.off = 0;
                return true;
            }

            // The piece is copied under the lock and written outside it: the
            // push task may take the chunk at any moment, and a flash write is slow.
            size_t n = 0, len = 0, sealed = 0;
            bool gone = false;
            {
                Lock l;
                const int i = sealedFind(s_sp.seq);
                if (i < 0 || s_sealed[i].onFlash || (s_sealed[i].out && !force)) gone = true;
                else {
                    sealed = s_sealedBytes;
                    len = s_sealed[i].len;
                    n = len - s_sp.off;
                    if (n > sizeof(s_piece)) n = sizeof(s_piece);
                    memcpy(s_piece, s_sealed[i].data + s_sp.off, n);
                }
            }
            // It is being sent instead. true: a flush goes on to the next chunk.
            if (gone) { spillAbort(false); return true; }
            // The bus woke up, or the push caught up: the half-written file waits.
            if (!ChunkPolicy::shouldSpill(sealed, len, online, fps, s_flashFree)) return false;
            if (n && s_sp.f.write(s_piece, n) != n) { spillAbort(true); return false; }
            s_sp.off += n;
            if (s_sp.off < len) return true;

            s_sp.f.close();
            char name[ChunkPolicy::NAME_MAX];
            ChunkPolicy::flashName(name, sizeof(name), s_boot, s_sp.seq);
            bool ok = false;
            {
                Lock l;
                const int i = sealedFind(s_sp.seq);
                if (i >= 0 && (force || !s_sealed[i].out) && LittleFS.rename(TMP, name)) {
                    fileAdd(s_boot, s_sp.seq, (uint32_t)s_sealed[i].len);
                    if (s_sealed[i].out) s_sealed[i].onFlash = true;
                    else sealedFree(i);
                    ok = true;
                }
            }
            if (!ok) { spillAbort(true); return false; }
            s_sp.active = false;
            ++s_spilled;
            refreshFree();
            return true;
        }

        // Deletes one pushed file. Here and not in the push task: a delete is
        // a flash write, under the same rule as a spill.
        bool reapStep(bool force)
        {
            if (!s_fsOk || (!force && !ChunkPolicy::shouldReap(s_fps, s_forwarding))) return false;
            FlashEnt e{};
            bool found = false;
            {
                Lock l;
                for (size_t i = 0; s_nDead && i < s_nFiles && !found; ++i) {
                    if (!s_files[i].dead) continue;
                    e = s_files[i];
                    found = true;
                }
            }
            if (!found) return false;
            char name[ChunkPolicy::NAME_MAX];
            ChunkPolicy::flashName(name, sizeof(name), e.boot, e.seq);
            LittleFS.remove(name);
            {
                Lock l;
                fileDrop(e.boot, e.seq);
            }
            refreshFree();
            return true;
        }

        void runFlush()
        {
            const uint32_t ask = s_flushAsk.load();
            // Megabytes take a minute, and the bus goes on: the rings are
            // emptied on the way, and what that sealed gets its own round.
            for (int round = 0; round < 3; ++round) {
                drain();
                sealOpen();
                uint32_t n = 0;
                while (reapStep(true) || spillStep(true)) {
                    ++s_flushStep;
                    if ((++n & 15) == 0) drain();
                    vTaskDelay(1);
                }
                if (!n) break;
            }
            s_flushAck.store(ask);
        }

        // ---- boot -------------------------------------------------------------
        void mountFs()
        {
            // The partition is MegaOpen's, label "littlefs"; its own files
            // (/log, /cap) are left alone, ours are in /q.
            if (!LittleFS.begin(true, "/littlefs", 5, "littlefs")) return;
            if (!LittleFS.exists(DIR)) LittleFS.mkdir(DIR);
            // A spill the last boot did not finish.
            if (LittleFS.exists(TMP)) LittleFS.remove(TMP);
            File d = LittleFS.open(DIR);
            if (d && d.isDirectory()) {
                for (File f = d.openNextFile(); f; f = d.openNextFile()) {
                    uint32_t boot = 0, seq = 0;
                    if (!f.isDirectory() && ChunkPolicy::parseFlashName(f.name(), boot, seq)) {
                        Lock l;
                        fileAdd(boot, seq, (uint32_t)f.size());
                    }
                    f.close();
                }
            }
            if (d) d.close();
            s_fsOk = true;
            refreshFree();
        }

        void taskBody(void*)
        {
            mountFs();
            TickType_t last = xTaskGetTickCount();
            for (;;) {
                vTaskDelayUntil(&last, pdMS_TO_TICKS(PASS_MS));
                updateFps();
                drain();
                spillStep(false);
                reapStep(false);
                if (s_flushAsk.load() != s_flushAck.load()) runFlush();
            }
        }

        LogRec* ringAlloc(size_t& cap)
        {
            cap = Conf::LOG_RING;
            LogRec* p = (LogRec*)heap_caps_malloc(cap * sizeof(LogRec), CAP_PS);
            if (p) return p;
            cap = RING_FALLBACK;
            return (LogRec*)heap_caps_malloc(cap * sizeof(LogRec), CAP_IN);
        }
    }

    void begin(uint32_t boot, const char* dev)
    {
        if (s_task) return;
        s_boot = boot;
        s_forwarding = Bridge::status().mode == Mode::Bridge;
        snprintf(s_dev, sizeof(s_dev), "%s", dev ? dev : "");
        s_mx = xSemaphoreCreateMutex();
        s_noteMx = xSemaphoreCreateMutex();
        s_notes = (Note*)psAlloc(NOTE_N * sizeof(Note));
        s_files = (FlashEnt*)psAlloc(MAX_FILES * sizeof(FlashEnt));
        // The bridge is already running: until init() its pushes are refused
        // and counted, and the log says so in its first lines.
        for (int i = 0; i < 2; ++i) {
            size_t cap = 0;
            LogRec* st = ringAlloc(cap);
            if (st) s_ring[i].init(st, cap);
        }
        if (!s_mx || !s_noteMx || !s_notes) return;
        xTaskCreatePinnedToCore(taskBody, "log", 6144, nullptr, 2, &s_task, 0);
    }

    bool push(const LogRec& r)
    {
        s_in.fetch_add(1, std::memory_order_relaxed);
        if (s_ring[r.dir & 1].push(r)) return true;
        s_lostRing.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    void note(const char* fmt, ...)
    {
        if (!s_task) return;
        const int64_t t = esp_timer_get_time();
        xSemaphoreTake(s_noteMx, portMAX_DELAY);
        const uint32_t n = s_noteCount.load();
        if (n < NOTE_N) {
            Note& slot = s_notes[(s_noteHead + n) % NOTE_N];
            slot.tUs = t;
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(slot.text, NOTE_LEN, fmt, ap);
            va_end(ap);
            ++s_noteCount;
        }
        xSemaphoreGive(s_noteMx);
    }

    void setOnline(bool online) { s_online.store(online); }

    bool take(Item& it)
    {
        if (!s_task) return false;
        {
            Lock l;
            if (s_outActive) return false;
        }
        // Flash first: what is there is older than anything in RAM.
        while (s_fsOk) {
            FlashEnt e{};
            bool found = false;
            {
                Lock l;
                for (size_t i = 0; i < s_nFiles && !found; ++i) {
                    if (s_files[i].dead) continue;
                    e = s_files[i];
                    found = true;
                }
            }
            if (!found) break;
            char name[ChunkPolicy::NAME_MAX];
            ChunkPolicy::flashName(name, sizeof(name), e.boot, e.seq);
            File f = LittleFS.open(name, FILE_READ);
            const size_t sz = f ? f.size() : 0;
            uint8_t* buf = sz ? (uint8_t*)psAlloc(sz) : nullptr;
            const bool ok = buf && f.read(buf, sz) == sz;
            if (f) f.close();
            if (ok) {
                Lock l;
                s_outBuf = buf;
                s_outActive = true;
                it.boot = e.boot;
                it.seq = e.seq;
                it.data = buf;
                it.len = sz;
                it.fromFlash = true;
                return true;
            }
            heap_caps_free(buf);
            if (sz && !buf) return false;   // no memory now: the file stays, try later
            // Empty or unreadable: nothing to send, and it must not block the queue.
            Lock l;
            fileKill(e.boot, e.seq);
        }
        Lock l;
        if (s_nSealed == 0) return false;
        Chunk& c = s_sealed[0];
        c.out = true;       // a spill of it in progress sees this and gives up
        s_outActive = true;
        it.boot = s_boot;
        it.seq = c.seq;
        it.data = c.data;
        it.len = c.len;
        it.fromFlash = false;
        return true;
    }

    void done(const Item& it, bool sent)
    {
        if (!s_task) return;
        Lock l;
        s_outActive = false;
        if (it.fromFlash) {
            heap_caps_free(s_outBuf);
            s_outBuf = nullptr;
            // The file is deleted by the log task (reapStep), not here.
            if (sent) fileKill(it.boot, it.seq);
            return;
        }
        const int i = sealedFind(it.seq);
        if (i < 0) return;
        const bool twin = s_sealed[i].onFlash;
        if (sent || twin) sealedFree(i);
        else s_sealed[i].out = false;
        if (sent && twin) fileKill(s_boot, it.seq);
    }

    void flushToFlash(uint32_t timeoutMs)
    {
        if (!s_task || xTaskGetCurrentTaskHandle() == s_task) return;
        const uint32_t mine = ++s_flushAsk;
        uint32_t t0 = millis(), step = s_flushStep.load();
        while ((int32_t)(s_flushAck.load() - mine) < 0) {
            const uint32_t s = s_flushStep.load();
            if (s != step) { step = s; t0 = millis(); }
            else if (millis() - t0 >= timeoutMs) break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    Status status()
    {
        Status s;
        s.lines = s_lines;
        s.lostRing = s_lostRing.load();
        s.lostRam = s_lostRam;
        const uint32_t p0 = s_ring[0].peak(), p1 = s_ring[1].peak();
        s.ringPeak = p0 > p1 ? p0 : p1;
        s.fps = s_fps;
        s.flashFree = s_flashFree;
        s.spilled = s_spilled;
        s.seq = s_seq;
        s.fsOk = s_fsOk;
        if (!s_mx) return s;
        // The open chunk is the log task's: a stale length is good enough here.
        const size_t openLen = s_isOpen ? s_open.len : 0;
        Lock l;
        s.ramChunks = (uint32_t)s_nSealed + (s_isOpen ? 1 : 0);
        s.ramBytes = s_sealedBytes + openLen;
        s.flashFiles = (uint32_t)s_nFiles;
        s.flashBytes = s_flashBytes;
        return s;
    }
}
