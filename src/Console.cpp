#include "Console.h"
#include <Arduino.h>
#include <WiFi.h>
#include <string.h>
#include "cfg/Settings.h"
#include "core/Autobaud.h"
#include "core/Stats.h"
#include "log/LogStore.h"
#include "net/Net.h"
#include "net/Ota.h"

namespace Console
{
    namespace
    {
        const char* s_dev = "";
        char   s_line[320];     // the longest command: "token " + 255
        size_t s_len = 0;
        bool   s_overflow = false;

        const char* const BRIDGE_STATE[] = {"off", "searching", "running", "fault", "listening"};
        const char* const PUSH_STATE[]   = {"off", "idle", "sending", "backoff", "stopped"};
        const char* const OTA_STATE[]    = {"idle", "checking", "downloading", "rebooting", "error"};

        // The next space-separated word of *p (cut in place), "" at the end.
        char* word(char*& p)
        {
            while (*p == ' ') ++p;
            char* w = p;
            while (*p && *p != ' ') ++p;
            if (*p) *p++ = 0;
            return w;
        }

        void help()
        {
            Serial.println(
                "help                       this list\r\n"
                "status                     bridge, log, push, wifi\r\n"
                "wifi <ssid> <pass>         join this network (no spaces in the name)\r\n"
                "repo <owner/name>          where the log goes; no argument clears\r\n"
                "token <token>              GitHub token for that repo; no argument clears\r\n"
                "rate <bps|0>               fix the CAN bit rate; 0 = find it\r\n"
                "mode                       show the mode\r\n"
                "mode listen                listen only: no ACK, nothing sent (restarts)\r\n"
                "mode bridge                ACK and re-send frames on both ports (restarts)\r\n"
                "ota                        update status\r\n"
                "ota check | ota install    look for an update now | install what was found\r\n"
                "ota auto on|off            automatic installs\r\n"
                "ota source <repo> <asset>  where updates come from; no arguments = default\r\n"
                "reboot");
        }

        void showMode()
        {
            const Mode now = Bridge::status().mode, next = modeFromNvs(Cfg::get().mode);
            Serial.printf("mode: %s (%s)", modeName(now),
                          now == Mode::Listen ? "no ACK, nothing sent, frames are only logged"
                                              : "ACKs and re-sends frames on both ports");
            if (next != now) Serial.printf(", %s after the restart", modeName(next));
            Serial.print("\r\n");
        }

        // The mode is fixed for a boot: store it, save the log, restart.
        void mode(char* p)
        {
            const char* v = word(p);
            if (!v[0]) { showMode(); return; }
            Mode m;
            if (!modeFromName(v, m)) { Serial.println("mode [listen|bridge]"); return; }
            if (m == Bridge::status().mode && m == modeFromNvs(Cfg::get().mode)) { showMode(); return; }
            Cfg::setMode(m);
            Serial.printf("mode %s: restarting\r\n", modeName(m));
            LogStore::note("mode set to %s from the console, restarting", modeName(m));
            LogStore::flushToFlash();
            ESP.restart();
        }

        void otaStatus()
        {
            const Ota::Status o = Ota::status();
            Serial.printf("ota: %s, source %s / %s%s, auto %s, latest %s%s%s%s, checks %u%s%s\r\n",
                          OTA_STATE[o.state < 5 ? o.state : 4], o.repo, o.asset,
                          o.fromManifest ? " (manifest)" : "", o.autoOn ? "on" : "off",
                          o.latest[0] ? o.latest : "?", o.available ? " (installable)" : "",
                          o.trial ? ", ON TRIAL" : "", o.rolledBack ? ", ROLLED BACK" : "",
                          (unsigned)o.checks, o.error[0] ? ", error: " : "", o.error);
        }

        void status()
        {
            Settings s = Cfg::get();
            const bool hasToken = s.token[0] != 0;
            memset(s.token, 0, sizeof(s.token));
            const Bridge::Status b = Bridge::status();
            char text[256];
            Serial.printf("canbridge " CB_VERSION " %s boot %u up %lu s\r\n", s_dev, (unsigned)s.boots,
                          (unsigned long)(millis() / 1000));
            showMode();
            Serial.printf("bridge: %s, %u bps (set %u, saved %u, locked %u), can up in %u ms\r\n",
                          BRIDGE_STATE[(uint8_t)b.state < 5 ? (uint8_t)b.state : 3], (unsigned)b.bps,
                          (unsigned)s.rate, (unsigned)s.savedRate, (unsigned)b.lockedBps, (unsigned)b.canUpMs);
            Stats::format(text, sizeof(text), "can1>2", b.d12);
            Serial.println(text);
            Stats::format(text, sizeof(text), "can2>1", b.d21);
            Serial.println(text);
            healthLine(text, sizeof(text), b);
            Serial.println(text);
            const LogStore::Status l = LogStore::status();
            Serial.printf("log: fps %u, ring peak %u, ram %u chunks %u B, flash %u files %u B, free %u B, "
                          "spilled %u, next chunk %u, fs %s\r\n",
                          (unsigned)l.fps, (unsigned)l.ringPeak, (unsigned)l.ramChunks, (unsigned)l.ramBytes,
                          (unsigned)l.flashFiles, (unsigned)l.flashBytes, (unsigned)l.flashFree,
                          (unsigned)l.spilled, (unsigned)l.seq, l.fsOk ? "ok" : "FAILED");
            const Net::PushStatus p = Net::pushStatus();
            Serial.printf("push: %s, repo %s, token %s, backoff %u ms\r\n", PUSH_STATE[p.state < 5 ? p.state : 0],
                          s.repo[0] ? s.repo : "-", hasToken ? "set" : "none", (unsigned)p.backoffMs);
            if (Net::wifiUp())
                Serial.printf("wifi: %s, %s, %d dBm\r\n", s.ssid, WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
            else
                Serial.printf("wifi: down (%s)\r\n", s.ssid[0] ? s.ssid : "no network saved");
            otaStatus();
        }

        void ota(char* p)
        {
            const char* sub = word(p);
            if (!sub[0]) { otaStatus(); return; }
            if (!strcmp(sub, "check")) { Ota::checkNow(); Serial.println("ok: at the next pass"); return; }
            if (!strcmp(sub, "install")) { Ota::installNow(); Serial.println("ok: at the next pass"); return; }
            if (!strcmp(sub, "auto")) {
                const char* v = word(p);
                if (!strcmp(v, "on")) Ota::setAuto(true);
                else if (!strcmp(v, "off")) Ota::setAuto(false);
                else { Serial.println("ota auto on|off"); return; }
                Serial.println("ok");
                return;
            }
            if (!strcmp(sub, "source")) {
                const char* repo = word(p);
                const char* asset = word(p);
                Serial.println(Ota::setSource(repo, asset) ? "ok" : "bad source: <owner/name> <asset prefix>");
                return;
            }
            Serial.println("ota [check|install|auto on|off|source <repo> <asset>]");
        }

        void run(char* p)
        {
            const char* cmd = word(p);
            if (!cmd[0]) return;
            if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) help();
            else if (!strcmp(cmd, "status")) status();
            else if (!strcmp(cmd, "wifi")) {
                const char* ssid = word(p);
                while (*p == ' ') ++p;   // the rest is the password, spaces and all
                if (!ssid[0] || strlen(ssid) >= sizeof(Settings::ssid) || strlen(p) >= sizeof(Settings::pass)) {
                    Serial.println("wifi <ssid> <pass>");
                    return;
                }
                Cfg::setWifi(ssid, p);
                Serial.println("ok: joining");
            }
            else if (!strcmp(cmd, "repo")) Serial.println(Cfg::setRepo(word(p)) ? "ok" : "bad repo: owner/name");
            else if (!strcmp(cmd, "token"))
                Serial.println(Cfg::setToken(word(p)) ? "ok" : "bad token: 20..255 of A-Z a-z 0-9 _");
            else if (!strcmp(cmd, "rate")) {
                const char* v = word(p);
                const uint32_t bps = (uint32_t)strtoul(v, nullptr, 10);
                if (!v[0] || (bps && !Bus::Autobaud::valid(bps))) {
                    Serial.println("rate 0|125000|250000|500000|1000000");
                    return;
                }
                Cfg::setRate(bps);
                Bridge::requestRate(bps);
                LogStore::note("rate set by hand: %u", (unsigned)bps);
                Serial.println("ok");
            }
            else if (!strcmp(cmd, "mode")) mode(p);
            else if (!strcmp(cmd, "ota")) ota(p);
            else if (!strcmp(cmd, "reboot")) {
                Serial.println("rebooting");
                LogStore::note("reboot asked from the console");
                LogStore::flushToFlash();
                ESP.restart();
            }
            else Serial.println("unknown command; help");
        }
    }

    void begin(const char* dev)
    {
        s_dev = dev ? dev : "";
        Serial.begin(115200);
        // With no host on the USB a write must be dropped, not waited for.
        Serial.setTxTimeoutMs(0);
    }

    void poll()
    {
        while (Serial.available() > 0) {
            const int c = Serial.read();
            if (c < 0) break;
            if (c == '\r' || c == '\n') {
                if (s_overflow) Serial.println("line too long");
                else if (s_len) {
                    s_line[s_len] = 0;
                    run(s_line);
                    // A token may have been in it.
                    memset(s_line, 0, sizeof(s_line));
                }
                s_len = 0;
                s_overflow = false;
            } else if (s_len + 1 < sizeof(s_line)) {
                s_line[s_len++] = (char)c;
            } else {
                s_overflow = true;
            }
        }
    }

    size_t healthLine(char* out, size_t n, const Bridge::Status& b)
    {
        const LogStore::Status l = LogStore::status();
        const Net::PushStatus p = Net::pushStatus();
        const int w = snprintf(out, n,
            "mcp rec=%u tec=%u busoff=%u restarts=%u err=0x%X | twai state=%u tec=%u rec=%u buserr=%u arb=%u "
            "busoff=%u | handoff peak=%u | log lines=%u lost_ring=%u lost_ram=%u ram=%u flash=%u | "
            "push sent=%u failed=%u http=%d",
            (unsigned)(b.mcpTrec & 0xFF), (unsigned)((b.mcpTrec >> 8) & 0xFF), (unsigned)((b.mcpTrec >> 21) & 1),
            (unsigned)b.mcpRestarts, (unsigned)b.mcpBeginErr, (unsigned)b.twaiState, (unsigned)b.twaiTec,
            (unsigned)b.twaiRec, (unsigned)b.twaiBusErrors, (unsigned)b.twaiArbLost, (unsigned)b.twaiBusOffs,
            (unsigned)b.handoffPeak, (unsigned)l.lines, (unsigned)l.lostRing, (unsigned)l.lostRam,
            (unsigned)l.ramBytes, (unsigned)l.flashBytes, (unsigned)p.sent, (unsigned)p.failed, p.lastHttp);
        if (w < 0 || n == 0) return 0;
        return (size_t)w < n ? (size_t)w : n - 1;
    }
}
