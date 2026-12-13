#include "GhPush.h"
#include <Arduino.h>
#include <atomic>
#include <string.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <mbedtls/base64.h>
#include <mbedtls/platform.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "GhRoots.h"
#include "Ota.h"
#include "../cfg/Settings.h"
// <limits.h> defines a NAME_MAX macro; ChunkPolicy.h has a constant of that name.
#undef NAME_MAX
#include "../core/ChunkPolicy.h"
#include "../log/LogStore.h"

namespace GhPush
{
    namespace
    {
        constexpr int      TIMEOUT_MS = 20000;
        constexpr uint32_t PASS_MS = 250;
        constexpr uint32_t CAP_PS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        constexpr uint32_t CAP_IN = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        enum : uint8_t { ST_OFF = 0, ST_IDLE = 1, ST_SENDING = 2, ST_BACKOFF = 3, ST_STOPPED = 4 };

        char s_dev[16] = "";
        portMUX_TYPE    s_mux = portMUX_INITIALIZER_UNLOCKED;
        Net::PushStatus s_st;
        std::atomic<bool> s_reachedOta{false};

        void setState(uint8_t st)
        {
            portENTER_CRITICAL(&s_mux);
            s_st.state = st;
            portEXIT_CRITICAL(&s_mux);
        }

        // memset on a buffer about to go out of scope may be optimised away.
        void wipe(void* p, size_t n)
        {
            volatile uint8_t* v = (volatile uint8_t*)p;
            while (n--) *v++ = 0;
        }

        // mbedTLS into PSRAM for the request, as MegaOpen's NetJob: the
        // prebuilt sdkconfig pins it to internal RAM, and a handshake's ~40 kB
        // there competes with WiFi and the web server. heap_caps_free frees
        // either, so the swap back is safe with blocks still out.
        void* psramCalloc(size_t n, size_t size)
        {
            return heap_caps_calloc_prefer(n, size, 2, CAP_PS, CAP_IN);
        }
        void* internalCalloc(size_t n, size_t size) { return heap_caps_calloc(n, size, CAP_IN); }
        struct TlsInPsram {
            bool on;
            TlsInPsram() : on(psramFound())
            {
                if (on) mbedtls_platform_set_calloc_free(psramCalloc, heap_caps_free);
            }
            ~TlsInPsram()
            {
                if (on) mbedtls_platform_set_calloc_free(internalCalloc, heap_caps_free);
            }
        };

        // {"message":"<msg>","content":"<base64>"}; nullptr: no memory.
        char* buildBody(const uint8_t* text, size_t n, const char* msg, size_t& len)
        {
            const size_t b64 = 4 * ((n + 2) / 3) + 1;
            const size_t cap = b64 + strlen(msg) + 64;
            char* body = (char*)heap_caps_malloc_prefer(cap, 2, CAP_PS, CAP_IN);
            if (!body) return nullptr;
            int at = snprintf(body, cap, "{\"message\":\"%s\",\"content\":\"", msg);
            size_t olen = 0;
            if (mbedtls_base64_encode((unsigned char*)body + at, cap - at, &olen, text, n)) {
                heap_caps_free(body);
                return nullptr;
            }
            at += (int)olen;
            at += snprintf(body + at, cap - at, "\"}");
            len = (size_t)at;
            return body;
        }

        esp_http_client_handle_t client(const char* repo, const char* rel, esp_http_client_method_t method,
                                        const char* accept)
        {
            char url[112 + sizeof(Settings::repo) + ChunkPolicy::PATH_MAX_LEN];
            snprintf(url, sizeof(url), "https://api.github.com/repos/%s/contents/%s", repo, rel);
            esp_http_client_config_t cfg = {};
            cfg.url            = url;
            cfg.cert_pem       = GH_ROOTS_PEM;
            cfg.timeout_ms     = TIMEOUT_MS;
            cfg.method         = method;
            // Above CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL: both buffers in PSRAM.
            cfg.buffer_size    = 4608;
            cfg.buffer_size_tx = 4608;
            cfg.user_agent     = "CanBridge/" CB_VERSION;
            esp_http_client_handle_t c = esp_http_client_init(&cfg);
            if (!c) return nullptr;
            // Our copies of the token are wiped as soon as the client has its
            // own (it frees that in cleanup).
            char auth[sizeof(Settings::token) + 16];
            {
                Settings s = Cfg::get();
                snprintf(auth, sizeof(auth), "Bearer %s", s.token);
                wipe(&s, sizeof(s));
            }
            esp_http_client_set_header(c, "Authorization", auth);
            wipe(auth, sizeof(auth));
            esp_http_client_set_header(c, "Accept", accept);
            esp_http_client_set_header(c, "X-GitHub-Api-Version", "2022-11-28");
            return c;
        }

        // The file GitHub has at `rel` against the chunk: 1 the same text, 0
        // other text, -1 no answer (or not a 200).
        int sameAsRemote(const LogStore::Item& it, const char* repo, const char* rel)
        {
            constexpr size_t N = 2048;
            char* buf = (char*)heap_caps_malloc_prefer(N, 2, CAP_PS, CAP_IN);
            if (!buf) return -1;
            int res = -1;
            {
                TlsInPsram tls;
                esp_http_client_handle_t c = client(repo, rel, HTTP_METHOD_GET, "application/vnd.github.raw+json");
                if (c) {
                    if (esp_http_client_open(c, 0) == ESP_OK) {
                        esp_http_client_fetch_headers(c);
                        if (esp_http_client_get_status_code(c) == 200) {
                            size_t at = 0;
                            bool same = true;
                            int k = 0;
                            while (same && (k = esp_http_client_read(c, buf, (int)N)) > 0) {
                                same = at + (size_t)k <= it.len && memcmp(buf, it.data + at, (size_t)k) == 0;
                                at += (size_t)k;
                            }
                            if (!same) res = 0;
                            // A read cut short proves nothing either way.
                            else if (k == 0 && esp_http_client_is_complete_data_received(c)) res = at == it.len ? 1 : 0;
                        }
                        esp_http_client_close(c);
                    }
                    esp_http_client_cleanup(c);
                }
            }
            heap_caps_free(buf);
            return res;
        }

        // One PUT; the HTTP status, or -1 when it never got one (no internet,
        // TLS, no memory).
        int put(const LogStore::Item& it, const char* repo, const char* rel)
        {
            char msg[64];
            snprintf(msg, sizeof(msg), "%s boot %u chunk %u", s_dev, (unsigned)it.boot, (unsigned)it.seq);
            size_t len = 0;
            char* body = buildBody(it.data, it.len, msg, len);
            if (!body) return -1;

            int st = -1;
            {
                TlsInPsram tls;
                esp_http_client_handle_t c = client(repo, rel, HTTP_METHOD_PUT, "application/vnd.github+json");
                if (c) {
                    esp_http_client_set_header(c, "Content-Type", "application/json");
                    esp_http_client_set_post_field(c, body, (int)len);
                    const esp_err_t err = esp_http_client_perform(c);
                    if (err == ESP_OK) st = esp_http_client_get_status_code(c);
                    esp_http_client_cleanup(c);
                }
            }
            heap_caps_free(body);
            return st;
        }

        // The chunk to GitHub; `http` = the last PUT's status. A path that
        // exists is our own lost reply only if the text there is ours: a board
        // whose boot counter restarted (NVS wiped) meets its earlier life's
        // files, and its chunk then goes under a name with its CRC in it.
        ChunkPolicy::After send(const LogStore::Item& it, const char* repo, int& http)
        {
            char rel[ChunkPolicy::PATH_MAX_LEN];
            ChunkPolicy::repoPath(rel, sizeof(rel), s_dev, it.boot, it.seq);
            http = put(it, repo, rel);
            if (http != ChunkPolicy::HTTP_EXISTS) return ChunkPolicy::afterPut(http);
            const int same = sameAsRemote(it, repo, rel);
            if (same < 0) return ChunkPolicy::After::Retry;
            if (same > 0) return ChunkPolicy::After::Done;
            ChunkPolicy::repoPathAlt(rel, sizeof(rel), s_dev, it.boot, it.seq, ChunkPolicy::crc32(it.data, it.len));
            http = put(it, repo, rel);
            // 422 here is this chunk's own earlier PUT: the CRC is in the name.
            const ChunkPolicy::After a = ChunkPolicy::afterPut(http);
            if (a == ChunkPolicy::After::Done && http != ChunkPolicy::HTTP_EXISTS)
                LogStore::note("push: boot %u chunk %u exists with other text (an earlier life of this board): sent as %s",
                               (unsigned)it.boot, (unsigned)it.seq, rel);
            return a;
        }

        void taskBody(void*)
        {
            uint32_t gen = Cfg::generation() - 1;   // != : the first pass loads
            char     repo[sizeof(Settings::repo)] = "";
            bool     configured = false, stopped = false, lastOk = true;
            uint32_t backoffMs = 0, waitFrom = 0;

            for (;;) {
                vTaskDelay(pdMS_TO_TICKS(PASS_MS));
                const uint32_t g = Cfg::generation();
                if (g != gen) {
                    gen = g;
                    Settings s = Cfg::get();
                    snprintf(repo, sizeof(repo), "%s", s.repo);
                    configured = s.repo[0] && s.token[0];
                    wipe(&s, sizeof(s));
                    // New settings: a stop is lifted, the next push is now.
                    stopped = false;
                    lastOk = true;
                    backoffMs = 0;
                    portENTER_CRITICAL(&s_mux);
                    s_st.backoffMs = 0;
                    portEXIT_CRITICAL(&s_mux);
                }
                const bool up = Net::wifiUp();
                LogStore::setOnline(up && configured && lastOk);
                if (!up) { setState(configured ? (stopped ? ST_STOPPED : ST_IDLE) : ST_OFF); continue; }

                // No PUT is in flight here. May take minutes, or not return.
                s_reachedOta.store(true);
                Ota::poll(millis());

                if (!configured) { setState(ST_OFF); continue; }
                if (stopped) { setState(ST_STOPPED); continue; }
                if (backoffMs && millis() - waitFrom < backoffMs) { setState(ST_BACKOFF); continue; }

                LogStore::Item it;
                if (!LogStore::take(it)) { setState(ST_IDLE); continue; }
                setState(ST_SENDING);
                int http = -1;
                const ChunkPolicy::After a = send(it, repo, http);
                LogStore::done(it, a == ChunkPolicy::After::Done);

                lastOk = a == ChunkPolicy::After::Done;
                if (a == ChunkPolicy::After::Done) backoffMs = 0;
                else if (a == ChunkPolicy::After::Stop) stopped = true;
                else {
                    backoffMs = ChunkPolicy::nextBackoffMs(backoffMs);
                    waitFrom = millis();
                }
                portENTER_CRITICAL(&s_mux);
                s_st.lastHttp = http;
                s_st.backoffMs = backoffMs;
                if (lastOk) { ++s_st.sent; s_st.sentBytes += (uint32_t)it.len; }
                else ++s_st.failed;
                portEXIT_CRITICAL(&s_mux);
                if (!lastOk)
                    LogStore::note("push: http %d for boot %u chunk %u, %s", http, (unsigned)it.boot,
                                   (unsigned)it.seq, stopped ? "stopped until the settings change" : "will retry");
            }
        }
    }

    void begin(const char* dev)
    {
        snprintf(s_dev, sizeof(s_dev), "%s", dev ? dev : "");
        // Priority 0, as MegaOpen's NetJob: at 1 a long TLS job starved IDLE0
        // and tripped the task watchdog.
        xTaskCreatePinnedToCore(taskBody, "push", 10240, nullptr, 0, nullptr, 0);
    }

    bool reachedOta() { return s_reachedOta.load(); }

    Net::PushStatus status()
    {
        portENTER_CRITICAL(&s_mux);
        const Net::PushStatus s = s_st;
        portEXIT_CRITICAL(&s_mux);
        return s;
    }
}
