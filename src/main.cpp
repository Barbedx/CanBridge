#include <Arduino.h>

#if defined(CB_BENCH) && CB_BENCH
// The bench self-test is a different firmware: it SENDS. Never in the car.
#include "bench/Bench.h"

void setup() { Bench::setup(); }
void loop() { Bench::loop(); }

#else
#include "Console.h"
#include "bridge/Bridge.h"
#include "cfg/Settings.h"
// <limits.h> defines a NAME_MAX macro; ChunkPolicy.h has a constant of that name.
#undef NAME_MAX
#include "core/ChunkPolicy.h"
#include "core/Stats.h"
#include "log/LogStore.h"
#include "net/Net.h"
#include "net/Ota.h"

namespace
{
    char s_dev[16] = "";

    uint32_t s_savedRate = 0;
    uint32_t s_secMs = 0, s_statsMs = 0;
    // What the last pass saw, for the notes on a change.
    Bridge::State s_state = Bridge::State::Off;
    uint32_t s_busOffs = 0, s_mcpRestarts = 0, s_txFlushes = 0, s_locked = 0;
    bool     s_mcpBusOff = false;
    // What the last "stats" note in the log covered.
    uint32_t s_notedRx = 0;
    bool     s_noteDue = true;

    const char* stateName(Bridge::State s)
    {
        switch (s) {
        case Bridge::State::Off:       return "off";
        case Bridge::State::Searching: return "searching";
        case Bridge::State::Running:   return "running";
        case Bridge::State::Listening: return "listening";
        default:                       return "FAULT";
        }
    }

    // A change is written at once, not at the next 10 s line.
    void changes(const Bridge::Status& b)
    {
        if (b.lockedBps && b.lockedBps != s_locked) {
            s_locked = b.lockedBps;
            LogStore::note("rate locked: %u", (unsigned)b.lockedBps);
            Serial.printf("rate locked: %u\r\n", (unsigned)b.lockedBps);
            s_noteDue = true;
        }
        if (b.state != s_state) {
            s_state = b.state;
            LogStore::note("mode %s: %s, %u bps, can up in %u ms, mcp begin 0x%X", modeName(b.mode),
                           stateName(b.state), (unsigned)b.bps, (unsigned)b.canUpMs, (unsigned)b.mcpBeginErr);
            Serial.printf("mode %s: %s, %u bps\r\n", modeName(b.mode), stateName(b.state), (unsigned)b.bps);
            s_noteDue = true;
        }
        const bool mcpBusOff = (b.mcpTrec >> 21) & 1;
        if (b.twaiBusOffs != s_busOffs || b.mcpRestarts != s_mcpRestarts || mcpBusOff != s_mcpBusOff ||
            b.txFlushes != s_txFlushes) {
            s_busOffs = b.twaiBusOffs;
            s_mcpRestarts = b.mcpRestarts;
            s_mcpBusOff = mcpBusOff;
            s_txFlushes = b.txFlushes;
            LogStore::note("bus-off: twai recoveries %u, mcp restarts %u, mcp %s, unACKed tx queues emptied %u",
                           (unsigned)b.twaiBusOffs, (unsigned)b.mcpRestarts, mcpBusOff ? "BUS-OFF" : "on the bus",
                           (unsigned)b.txFlushes);
            Serial.printf("bus-off: twai %u, mcp restarts %u\r\n", (unsigned)b.twaiBusOffs, (unsigned)b.mcpRestarts);
            s_noteDue = true;
        }
    }

    void stats(const Bridge::Status& b)
    {
        char d12[240], d21[240], health[288];
        Stats::format(d12, sizeof(d12), "can1>2", b.d12);
        Stats::format(d21, sizeof(d21), "can2>1", b.d21);
        Console::healthLine(health, sizeof(health), b);
        Serial.printf("mode %s\r\n", modeName(b.mode));
        Serial.println(d12);
        Serial.println(d21);
        Serial.println(health);
        // Into the log only when something moved: on a silent bus these lines
        // alone would make a chunk (offline: a flash file) every seal period,
        // for as long as the board is powered.
        const uint32_t rx = b.d12.rx + b.d21.rx;
        if (rx == s_notedRx && !s_noteDue) return;
        s_notedRx = rx;
        s_noteDue = false;
        LogStore::note("stats mode %s %s", modeName(b.mode), d12);
        LogStore::note("stats mode %s %s", modeName(b.mode), d21);
        LogStore::note("stats %s", health);
    }
}

void setup()
{
    // The bridge first. It needs only the mode and the rate, which are in NVS: one read
    // (and the boot counter's small write) and the controllers start. The
    // console, the filesystem and the network come after.
    Cfg::begin();
    Settings s = Cfg::get();
    memset(s.token, 0, sizeof(s.token));
    const Mode mode = modeFromNvs(s.mode);
    Bridge::begin(mode, s.rate, s.savedRate);
    s_savedRate = s.savedRate;

    ChunkPolicy::deviceName(s_dev, sizeof(s_dev), ESP.getEfuseMac());
    Ota::begin(s_dev);
    Console::begin(s_dev);
    LogStore::begin(s.boots, s_dev);
    LogStore::note("boot %u, canbridge " CB_VERSION ", mode %s, reset reason %d, rate set %u saved %u",
                   (unsigned)s.boots, modeName(mode), (int)esp_reset_reason(), (unsigned)s.rate,
                   (unsigned)s.savedRate);
    Net::begin(s_dev);
}

// The Arduino loop task: core 1, priority 1, far below the bridge tasks.
void loop()
{
    Console::poll();
    const uint32_t now = millis();
    if (now - s_secMs >= 1000) {
        s_secMs = now;
        const Bridge::Status b = Bridge::status();
        Ota::tick(now, (b.state == Bridge::State::Running || b.state == Bridge::State::Listening ||
                        b.state == Bridge::State::Searching) && Net::updatePathSeen());
        // The rate the search found goes to NVS once: the next boot starts on
        // it with no search.
        if (b.lockedBps && b.lockedBps != s_savedRate) {
            s_savedRate = b.lockedBps;
            Cfg::setSavedRate(b.lockedBps);
        }
        changes(b);
        if (now - s_statsMs >= 10000) {
            s_statsMs = now;
            stats(b);
        }
    }
    delay(50);
}
#endif
