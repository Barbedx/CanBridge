#include "Net.h"
#include <Arduino.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include <atomic>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <esp_heap_caps.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "GhPush.h"
#include "Ota.h"
#include "Page.h"
#include "../bridge/Bridge.h"
#include "../cfg/Settings.h"
#include "../core/Autobaud.h"
#include "../core/Stats.h"
#include "../log/LogStore.h"

namespace Net
{
    namespace
    {
        constexpr uint32_t AP_AFTER_MS = 30000;   // no STA for this long: open the AP
        constexpr uint32_t RETRY_MS    = 15000;   // between joins of a network that is not there
        constexpr const char* AP_PASS  = "canbridge";
        constexpr const char* MDNS_NAME = "megaopen";

        WebServer s_srv(80);
        char s_dev[16] = "";
        char s_apName[24] = "";
        char s_ssid[sizeof(Settings::ssid)] = "";
        char s_pass[sizeof(Settings::pass)] = "";
        std::atomic<bool> s_up{false};
        std::atomic<bool> s_apUsed{false};   // latched: the AP was the way in
        const char*       s_updWhy = nullptr; // an upload refused before Update saw it
        bool     s_ap = false;
        bool     s_onceUp = false;      // SNTP and mDNS are started once
        uint32_t s_gen = 0;
        uint32_t s_tryMs = 0, s_lastUpMs = 0, s_tickMs = 0;
        bool     s_updOk = false;

        // ---- WiFi -------------------------------------------------------------
        void loadWifi()
        {
            Settings s = Cfg::get();
            memset(s.token, 0, sizeof(s.token));
            snprintf(s_ssid, sizeof(s_ssid), "%s", s.ssid);
            snprintf(s_pass, sizeof(s_pass), "%s", s.pass);
        }

        void join()
        {
            WiFi.disconnect(false, false);
            WiFi.begin(s_ssid, s_pass);
            s_tryMs = millis();
        }

        void apOn()
        {
            if (s_ap) return;
            WiFi.mode(s_ssid[0] ? WIFI_AP_STA : WIFI_AP);
            WiFi.softAP(s_apName, AP_PASS);
            s_ap = true;
        }

        void wifiStart()
        {
            // The credentials are MegaOpen's NVS keys, not the WiFi driver's own.
            WiFi.persistent(false);
            WiFi.setAutoReconnect(true);
            loadWifi();
            s_gen = Cfg::generation();
            if (s_ssid[0]) {
                WiFi.mode(WIFI_STA);
                // Modem sleep adds up to a beacon interval to every answer.
                WiFi.setSleep(false);
                WiFi.begin(s_ssid, s_pass);
                s_tryMs = millis();
            } else {
                apOn();
            }
        }

        // Once a second.
        void wifiTick(uint32_t now)
        {
            const bool up = WiFi.status() == WL_CONNECTED;
            if (s_ap && (!s_ssid[0] || WiFi.softAPgetStationNum() > 0)) s_apUsed.store(true);
            if (up) {
                s_lastUpMs = now;
                if (!s_onceUp) {
                    s_onceUp = true;
                    // Only for the unix stamp in the chunk headers.
                    configTime(0, 0, "pool.ntp.org");
                    if (MDNS.begin(MDNS_NAME)) MDNS.addService("http", "tcp", 80);
                }
                // The AP was the way in; with the network joined it is only an
                // open door. Not under a client that is using it.
                if (s_ap && WiFi.softAPgetStationNum() == 0) {
                    WiFi.softAPdisconnect(true);
                    s_ap = false;
                }
            }
            if (up != s_up.load()) {
                s_up.store(up);
                if (up) LogStore::note("wifi up %s rssi %d", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
                else LogStore::note("wifi down");
            }

            const uint32_t g = Cfg::generation();
            if (g != s_gen) {
                s_gen = g;
                char was[sizeof(s_ssid)], wasPass[sizeof(s_pass)];
                memcpy(was, s_ssid, sizeof(was));
                memcpy(wasPass, s_pass, sizeof(wasPass));
                loadWifi();
                if (strcmp(was, s_ssid) != 0 || strcmp(wasPass, s_pass) != 0) {
                    if (s_ssid[0]) {
                        WiFi.mode(s_ap ? WIFI_AP_STA : WIFI_STA);
                        WiFi.setSleep(false);
                        join();
                    } else {
                        WiFi.disconnect(false, false);
                        apOn();
                    }
                    return;
                }
            }

            if (up) return;
            if (!s_ap && now - s_lastUpMs >= AP_AFTER_MS) apOn();
            // The core's auto-reconnect gives up on "no such network": ask
            // again. Not under an AP client: a scan takes the radio off its channel.
            if (s_ssid[0] && now - s_tryMs >= RETRY_MS && !(s_ap && WiFi.softAPgetStationNum() > 0)) join();
        }

        // ---- /api/status ------------------------------------------------------
        struct Json {
            char*  buf;
            size_t cap;
            size_t n = 0;
            Json(char* b, size_t c) : buf(b), cap(c) { buf[0] = 0; }
            __attribute__((format(printf, 2, 3))) void add(const char* fmt, ...)
            {
                if (n >= cap - 1) return;
                va_list ap;
                va_start(ap, fmt);
                const int w = vsnprintf(buf + n, cap - n, fmt, ap);
                va_end(ap);
                if (w > 0) n = (n + (size_t)w < cap) ? n + (size_t)w : cap - 1;
            }
        };

        // A JSON string's inside. Returns out.
        const char* esc(char* out, size_t cap, const char* s)
        {
            size_t n = 0;
            for (; *s && n + 2 < cap; ++s) {
                const unsigned char c = (unsigned char)*s;
                if (c == '"' || c == '\\') out[n++] = '\\';
                out[n++] = c < 0x20 ? ' ' : (char)c;
            }
            out[n] = 0;
            return out;
        }

        void addDir(Json& j, const char* key, const char* name, const DirStats& d)
        {
            char text[240];   // Stats::format's longest line is 231
            Stats::format(text, sizeof(text), name, d);
            j.add("\"%s\":{\"rx\":%u,\"fwd\":%u,\"txFull\":%u,\"handoff\":%u,\"logDrop\":%u,\"hw\":%u,"
                  "\"qPeak\":%u,\"latAvg\":%u,\"latMax\":%u,\"text\":\"%s\"},",
                  key, (unsigned)d.rx, (unsigned)d.fwd, (unsigned)d.dropTxFull, (unsigned)d.dropHandoff,
                  (unsigned)d.dropLog, (unsigned)d.hwOverrun, (unsigned)d.rxQueuePeak,
                  (unsigned)d.lat.avgUs(), (unsigned)d.lat.maxUs, text);
        }

        void handleStatus()
        {
            static char buf[4096];
            char e1[208], e2[72];
            Json j(buf, sizeof(buf));
            Settings s = Cfg::get();
            const bool hasToken = s.token[0] != 0;
            memset(s.token, 0, sizeof(s.token));

            j.add("{\"ver\":\"" CB_VERSION "\",\"dev\":\"%s\",\"boot\":%u,\"up\":%u,\"rate\":%u,\"savedRate\":%u,",
                  s_dev, (unsigned)s.boots, (unsigned)(millis() / 1000), (unsigned)s.rate, (unsigned)s.savedRate);

            const Bridge::Status b = Bridge::status();
            // This boot's mode, and the stored one if a restart is still to come.
            j.add("\"mode\":\"%s\",\"modeSaved\":\"%s\",", modeName(b.mode), modeName(modeFromNvs(s.mode)));
            j.add("\"bridge\":{\"state\":%u,\"bps\":%u,\"locked\":%u,\"canUpMs\":%u,\"handoffPeak\":%u,",
                  (unsigned)b.state, (unsigned)b.bps, (unsigned)b.lockedBps, (unsigned)b.canUpMs,
                  (unsigned)b.handoffPeak);
            addDir(j, "d12", "can1>2", b.d12);
            addDir(j, "d21", "can2>1", b.d21);
            j.add("\"mcp\":{\"trec\":%u,\"beginErr\":%u,\"restarts\":%u},",
                  (unsigned)b.mcpTrec, (unsigned)b.mcpBeginErr, (unsigned)b.mcpRestarts);
            j.add("\"twai\":{\"state\":%u,\"tec\":%u,\"rec\":%u,\"busErr\":%u,\"arbLost\":%u,\"busOff\":%u}},",
                  (unsigned)b.twaiState, (unsigned)b.twaiTec, (unsigned)b.twaiRec,
                  (unsigned)b.twaiBusErrors, (unsigned)b.twaiArbLost, (unsigned)b.twaiBusOffs);

            const LogStore::Status l = LogStore::status();
            j.add("\"log\":{\"lines\":%u,\"lostRing\":%u,\"lostRam\":%u,\"ringPeak\":%u,\"fps\":%u,"
                  "\"ramChunks\":%u,\"ramBytes\":%u,\"flashFiles\":%u,\"flashBytes\":%u,\"flashFree\":%u,"
                  "\"spilled\":%u,\"seq\":%u,\"fsOk\":%s},",
                  (unsigned)l.lines, (unsigned)l.lostRing, (unsigned)l.lostRam, (unsigned)l.ringPeak,
                  (unsigned)l.fps, (unsigned)l.ramChunks, (unsigned)l.ramBytes, (unsigned)l.flashFiles,
                  (unsigned)l.flashBytes, (unsigned)l.flashFree, (unsigned)l.spilled, (unsigned)l.seq,
                  l.fsOk ? "true" : "false");

            const PushStatus p = pushStatus();
            j.add("\"push\":{\"state\":%u,\"lastHttp\":%d,\"sent\":%u,\"sentBytes\":%u,\"failed\":%u,"
                  "\"backoffMs\":%u,\"repo\":\"%s\",\"hasToken\":%s},",
                  (unsigned)p.state, p.lastHttp, (unsigned)p.sent, (unsigned)p.sentBytes, (unsigned)p.failed,
                  (unsigned)p.backoffMs, esc(e1, sizeof(e1), s.repo), hasToken ? "true" : "false");

            const Ota::Status o = Ota::status();
            j.add("\"ota\":{\"state\":%u,\"auto\":%s,\"trial\":%s,\"rolledBack\":%s,\"repo\":\"%s\",",
                  (unsigned)o.state, o.autoOn ? "true" : "false", o.trial ? "true" : "false",
                  o.rolledBack ? "true" : "false", esc(e1, sizeof(e1), o.repo));
            j.add("\"asset\":\"%s\",\"fromManifest\":%s,", esc(e2, sizeof(e2), o.asset),
                  o.fromManifest ? "true" : "false");
            j.add("\"latest\":\"%s\",\"available\":%s,\"progress\":%u,\"checks\":%u,",
                  esc(e2, sizeof(e2), o.latest), o.available ? "true" : "false", (unsigned)o.progress,
                  (unsigned)o.checks);
            j.add("\"error\":\"%s\"},", esc(e1, sizeof(e1), o.error));

            const bool up = s_up.load();
            j.add("\"wifi\":{\"up\":%s,\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,\"ap\":%s,\"apName\":\"%s\"},",
                  up ? "true" : "false", esc(e1, sizeof(e1), s_ssid),
                  up ? WiFi.localIP().toString().c_str() : "", up ? (int)WiFi.RSSI() : 0,
                  s_ap ? "true" : "false", s_apName);
            j.add("\"heap\":%u,\"psram\":%u}",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            s_srv.sendHeader("Cache-Control", "no-store");
            s_srv.send(200, "application/json", buf);
        }

        // ---- POST handlers (form-encoded) -------------------------------------
        void ok() { s_srv.send(200, "text/plain", "ok"); }
        void bad(const char* why) { s_srv.send(400, "text/plain", why); }

        void handleWifi()
        {
            const String ssid = s_srv.arg("ssid"), pass = s_srv.arg("pass");
            if (ssid.length() >= sizeof(Settings::ssid) || pass.length() >= sizeof(Settings::pass)) {
                bad("too long");
                return;
            }
            // Answered first: the join that follows may drop this connection.
            ok();
            Cfg::setWifi(ssid.c_str(), pass.c_str());
        }

        void handlePush()
        {
            if (s_srv.hasArg("repo") && !Cfg::setRepo(s_srv.arg("repo").c_str())) {
                bad("repo: owner/name");
                return;
            }
            // An empty field keeps the stored token (the page never has it).
            const String tok = s_srv.arg("token");
            if (tok.length() && !Cfg::setToken(tok.c_str())) {
                bad("token: 20..255 of A-Z a-z 0-9 _");
                return;
            }
            ok();
        }

        void handleRate()
        {
            const uint32_t bps = (uint32_t)strtoul(s_srv.arg("bps").c_str(), nullptr, 10);
            if (bps && !Bus::Autobaud::valid(bps)) {
                bad("rate: 0, 125000, 250000, 500000 or 1000000");
                return;
            }
            Cfg::setRate(bps);
            Bridge::requestRate(bps);
            LogStore::note("rate set by hand: %u", (unsigned)bps);
            ok();
        }

        void reboot();

        void handleMode()
        {
            Mode m;
            if (!modeFromName(s_srv.arg("mode").c_str(), m)) {
                bad("mode: listen or bridge");
                return;
            }
            // Bridge mode drives both buses: never on one field alone.
            if (m == Mode::Bridge && s_srv.arg("confirm") != "1") {
                bad("mode=bridge makes the board ACK and re-send frames on both ports: send confirm=1 too");
                return;
            }
            ok();
            if (m == Bridge::status().mode && m == modeFromNvs(Cfg::get().mode)) return;
            Cfg::setMode(m);
            LogStore::note("mode set to %s from the page, restarting", modeName(m));
            reboot();
        }

        void handleOta()
        {
            if ((s_srv.hasArg("repo") || s_srv.hasArg("asset")) &&
                !Ota::setSource(s_srv.arg("repo").c_str(), s_srv.arg("asset").c_str())) {
                bad("source: owner/name and an asset prefix");
                return;
            }
            if (s_srv.hasArg("auto")) Ota::setAuto(s_srv.arg("auto") == "1");
            if (s_srv.arg("check") == "1") Ota::checkNow();
            if (s_srv.arg("install") == "1") Ota::installNow();
            ok();
        }

        void reboot()
        {
            delay(300);   // the answer leaves first
            LogStore::flushToFlash();
            ESP.restart();
        }

        void handleReboot()
        {
            ok();
            LogStore::note("reboot asked from the page");
            reboot();
        }

        // ---- /update: a .bin by hand ------------------------------------------
        void handleUpdateDone()
        {
            const bool good = s_updOk && !Update.hasError();
            s_srv.sendHeader("Connection", "close");
            s_srv.send(good ? 200 : 500, "text/plain", good ? "ok" : s_updWhy ? s_updWhy : Update.errorString());
            if (good) reboot();
        }

        void handleUpdateData()
        {
            HTTPUpload& u = s_srv.upload();
            switch (u.status) {
            case UPLOAD_FILE_START: {
                // Both write the same slot: not under an OTA download, nor
                // over the image it just made bootable. And an image on trial
                // would be writing over the only one it can go back to.
                const Ota::Status o = Ota::status();
                s_updWhy = o.state == 2 || o.state == 3 ? "an automatic update is being installed"
                           : o.trial ? "this firmware is still on trial: wait a minute" : nullptr;
                s_updOk = false;
                if (s_updWhy) break;
                LogStore::note("firmware upload: %s", u.filename.c_str());
                // The flash writes that follow stall the bridge and the log:
                // what is in RAM goes to flash first.
                LogStore::flushToFlash();
                s_updOk = Update.begin(UPDATE_SIZE_UNKNOWN);
                break;
            }
            case UPLOAD_FILE_WRITE:
                if (s_updOk && Update.write(u.buf, u.currentSize) != u.currentSize) s_updOk = false;
                // IDLE0 must run during a long upload or the task watchdog fires.
                vTaskDelay(1);
                break;
            case UPLOAD_FILE_END:
                if (s_updOk) s_updOk = Update.end(true);
                // A failed write must not leave Update "running": the next
                // upload and the automatic install both ask it.
                else if (!s_updWhy) Update.abort();
                break;
            default:
                if (!s_updWhy) Update.abort();
                s_updOk = false;
                break;
            }
        }

        void taskBody(void*)
        {
            wifiStart();
            s_srv.on("/", HTTP_GET, [] { s_srv.send_P(200, "text/html; charset=utf-8", PAGE_HTML); });
            s_srv.on("/api/status", HTTP_GET, handleStatus);
            s_srv.on("/api/wifi", HTTP_POST, handleWifi);
            s_srv.on("/api/push", HTTP_POST, handlePush);
            s_srv.on("/api/rate", HTTP_POST, handleRate);
            s_srv.on("/api/mode", HTTP_POST, handleMode);
            s_srv.on("/api/ota", HTTP_POST, handleOta);
            s_srv.on("/api/reboot", HTTP_POST, handleReboot);
            s_srv.on("/update", HTTP_POST, handleUpdateDone, handleUpdateData);
            s_srv.onNotFound([] { s_srv.send(404, "text/plain", "not found"); });
            s_srv.begin();
            for (;;) {
                const uint32_t now = millis();
                if (now - s_tickMs >= 1000) {
                    s_tickMs = now;
                    wifiTick(now);
                }
                s_srv.handleClient();
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }
    }

    void begin(const char* dev)
    {
        snprintf(s_dev, sizeof(s_dev), "%s", dev ? dev : "");
        // The same efuse suffix as the device name "cb-XXXX".
        snprintf(s_apName, sizeof(s_apName), "CanBridge-%s", strncmp(s_dev, "cb-", 3) == 0 ? s_dev + 3 : s_dev);
        xTaskCreatePinnedToCore(taskBody, "net", 8192, nullptr, 1, nullptr, 0);
        GhPush::begin(s_dev);
    }

    bool wifiUp() { return s_up.load(); }

    bool updatePathSeen() { return GhPush::reachedOta() || s_apUsed.load(); }

    PushStatus pushStatus() { return GhPush::status(); }
}
