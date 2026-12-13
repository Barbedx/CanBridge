#include "Ota.h"
#include <Arduino.h>
#include <Preferences.h>
#include <Update.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_ota_ops.h>
#include <mbedtls/md.h>
#include <mbedtls/platform.h>
#include "GhRoots.h"
#include "../cfg/Settings.h"
#include "../core/ChunkPolicy.h"
#include "../core/GhRelease.h"
#include "../core/OtaLogic.h"
#include "../log/LogStore.h"

// THE TRIAL IS THE BOOTLOADER'S (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is on
// in the prebuilt arduino-esp32 2.0.17 SDK; MegaOpen's OtaTrial relies on the
// same): esp_ota_set_boot_partition() marks the new slot NEW, the bootloader
// boots it once as PENDING_VERIFY, and any reset before the image calls
// esp_ota_mark_app_valid_cancel_rollback() makes it ABORTED and boots the
// other slot. Nothing of that lives in NVS, so it works the same whichever
// firmware is in the new slot: an image written here boots MegaOpen on
// MegaOpen's own trial, and a MegaOpen that fails it lands back here.
//
// This stops the core confirming every image at boot (esp32-hal-misc.c,
// initArduino): the verdict is tick()'s.
extern "C" bool verifyRollbackLater() { return true; }

namespace Ota
{
    namespace
    {
        constexpr const char* RUN_PREFIX = "canbridge";    // what this image is
        constexpr const char* NVS_NS     = "canbridge";
        constexpr uint32_t TRIAL_MS      = 3 * TRIAL_OK_MS;   // not confirmed by then: go back
        constexpr uint32_t RETRY_MS      = 2 * 60000;      // after a check GitHub did not answer
        constexpr uint32_t WAIT_LOGS_MS  = 10000;          // the move, waiting for the log queue
        constexpr int      HOPS          = 5;              // github.com -> the asset CDN is one
        constexpr int      TIMEOUT_MS    = 15000;
        // The download's read and flash-write unit, in INTERNAL RAM: a source
        // in PSRAM would be bounced through stack copies with the cache off.
        constexpr size_t   CHUNK         = 1024;
        constexpr size_t   SUMS_MAX      = 4096;
        constexpr size_t   JSON_MAX      = 128 * 1024;     // a release with long notes
        constexpr size_t   MANIFEST_MAX  = 1024;
        constexpr uint32_t PAGE_SEES_REBOOT_MS = 1500;
        // openGet()'s answers that are not an HTTP status.
        constexpr int      ST_NONE = -1, ST_HOST = -2, ST_HOPS = -3;

        portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
        Status s_st;                               // under s_mux
        char   s_dev[16] = "";

        // The loop task (begin, tick).
        OtaLogic::Trial s_trial;
        volatile bool   s_onTrial = false;
        char            s_bootNote[160] = "";      // said at the first tick: LogStore is up by then

        // Any task -> the push task.
        volatile bool s_checkNow = false, s_installNow = false;

        // The push task only (poll and below).
        bool     s_started = false;
        uint32_t s_nextAt = 0;
        bool     s_have = false;                   // s_rel is the last check's pick
        bool     s_authed = false;                 // ...and the token read it
        bool     s_manual = false;                 // installNow() asked, not served yet
        bool     s_waitLogs = false;
        uint32_t s_waitAt = 0;
        GhRelease::Release s_rel;
        OtaLogic::Source   s_src;
        Settings           s_cfg;                  // the log repo and its token
        char               s_bad[OtaLogic::KEY_MAX] = "";   // NVS otaBad

        // ---- NVS --------------------------------------------------------------
        void nvsGet(const char* key, char* out, size_t n)
        {
            out[0] = 0;
            Preferences p;
            if (!p.begin(NVS_NS, true)) return;
            if (p.isKey(key)) p.getString(key, out, n);
            p.end();
        }
        // "" removes the key.
        void nvsPut(const char* key, const char* val)
        {
            Preferences p;
            if (!p.begin(NVS_NS, false)) return;
            if (val && *val) p.putString(key, val);
            else if (p.isKey(key)) p.remove(key);
            p.end();
        }

        // ---- status -------------------------------------------------------------
        template <class F> void st(F f)
        {
            portENTER_CRITICAL(&s_mux);
            f(s_st);
            portEXIT_CRITICAL(&s_mux);
        }

        // The failure, in words, for the page; into the log when it is news
        // (a check repeats every CHECK_MS, its complaint must not).
        void fail(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
        void fail(const char* fmt, ...)
        {
            char e[sizeof(s_st.error)];
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(e, sizeof(e), fmt, ap);
            va_end(ap);
            bool news = false;
            st([&](Status& s) {
                news = strcmp(s.error, e) != 0;
                strcpy(s.error, e);
                s.state = 4;
            });
            if (news) LogStore::note("ota: %s", e);
        }

        void httpWhy(char* out, size_t n, int status)
        {
            if (status == ST_NONE)      snprintf(out, n, "no answer");
            else if (status == ST_HOST) snprintf(out, n, "not a GitHub URL");
            else if (status == ST_HOPS) snprintf(out, n, "too many redirects");
            else                        snprintf(out, n, "HTTP %d", status);
        }

        void markBad(const char* key)
        {
            snprintf(s_bad, sizeof(s_bad), "%s", key);
            nvsPut("otaBad", s_bad);
        }

        // ---- HTTPS --------------------------------------------------------------
        // mbedTLS into PSRAM: the prebuilt sdkconfig pins it to internal RAM
        // (MBEDTLS_INTERNAL_MEM_ALLOC), and a handshake's ~40 kB there is what
        // the WiFi stack needs. Never switched back: heap_caps_free frees
        // either, and nothing on this board wants TLS in internal RAM.
        void* psramCalloc(size_t n, size_t size)
        {
            return heap_caps_calloc_prefer(n, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        void tlsToPsram()
        {
            if (psramFound()) mbedtls_platform_set_calloc_free(psramCalloc, heap_caps_free);
        }
        void* psMalloc(size_t n)
        {
            return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }

        void closeGet(esp_http_client_handle_t c)
        {
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
        }

        // A GET that follows redirects (a release asset is a 302 to the CDN,
        // with a ~1 kB Location: hence the buffers). Every URL, the first and
        // each redirect's, must be GitHub over https. `tok` ("" or null: none)
        // goes as Bearer to api.github.com only: the CDN's signed URL refuses
        // a second credential. The open client at status 200, headers read;
        // else nullptr and why in `status`.
        esp_http_client_handle_t openGet(const char* url, const char* accept, const char* tok, int64_t& len,
                                         int& status)
        {
            status = ST_NONE;
            len = 0;
            if (!GhRelease::trustedUrl(url)) { status = ST_HOST; return nullptr; }
            esp_http_client_config_t cfg = {};
            cfg.url            = url;
            cfg.cert_pem       = GH_ROOTS_PEM;
            cfg.timeout_ms     = TIMEOUT_MS;
            // Above CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL (4096): both in PSRAM.
            cfg.buffer_size    = 4608;
            cfg.buffer_size_tx = 4608;
            cfg.user_agent     = "CanBridge/" CB_VERSION;   // the API refuses none
            esp_http_client_handle_t c = esp_http_client_init(&cfg);
            if (!c) return nullptr;
            if (accept) esp_http_client_set_header(c, "Accept", accept);
            if (tok && *tok) {
                char auth[8 + sizeof(s_cfg.token)];
                snprintf(auth, sizeof(auth), "Bearer %s", tok);
                esp_http_client_set_header(c, "Authorization", auth);
                memset(auth, 0, sizeof(auth));
            }

            int hop = 0;
            for (; hop < HOPS; ++hop) {
                if (esp_http_client_open(c, 0) != ESP_OK) break;   // no internet, or TLS
                len = esp_http_client_fetch_headers(c);
                const int code = esp_http_client_get_status_code(c);
                if (code == 200) { status = 200; return c; }
                if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
                    // A new host closes the connection inside set_url.
                    esp_http_client_set_redirection(c);
                    esp_http_client_close(c);
                    // Where it now points, read back: a Location cut short
                    // or off GitHub stops here.
                    constexpr size_t URL_MAX = 2048;
                    char* u = (char*)psMalloc(URL_MAX);
                    const bool ok = u && esp_http_client_get_url(c, u, URL_MAX) == ESP_OK && GhRelease::trustedUrl(u);
                    const bool api = ok && strncasecmp(u, "https://api.github.com/", 23) == 0;
                    heap_caps_free(u);
                    if (!ok) { status = ST_HOST; break; }
                    if (!api) esp_http_client_delete_header(c, "Authorization");
                    continue;
                }
                if (code > 0) status = code;
                break;
            }
            if (hop == HOPS) status = ST_HOPS;
            closeGet(c);
            return nullptr;
        }

        size_t readAll(esp_http_client_handle_t c, char* b, size_t cap)
        {
            size_t n = 0;
            for (int k; n < cap && (k = esp_http_client_read(c, b + n, (int)(cap - n))) > 0;) n += (size_t)k;
            return n;
        }

        // ---- the check ------------------------------------------------------------
        enum class Manifest : uint8_t { None, Found, Unknown };

        // <log repo>/<dev>/ota.json. Unknown: GitHub did not answer, so the
        // source is not known either and this check stops. A manifest that is
        // junk, or a token GitHub refuses, counts as none: an update must be
        // able to arrive on a board whose log settings are wrong.
        Manifest readManifest(OtaLogic::Source& out)
        {
            if (!s_cfg.repo[0] || !s_cfg.token[0]) return Manifest::None;
            char url[sizeof(s_cfg.repo) + sizeof(s_dev) + 64];
            snprintf(url, sizeof(url), "https://api.github.com/repos/%s/contents/%s/ota.json", s_cfg.repo, s_dev);
            int64_t len = 0;
            int status = 0;
            esp_http_client_handle_t c = openGet(url, "application/vnd.github.raw+json", s_cfg.token, len, status);
            if (!c) return status == ST_NONE || status >= 500 ? Manifest::Unknown : Manifest::None;
            char* b = (char*)psMalloc(MANIFEST_MAX);
            const size_t n = b ? readAll(c, b, MANIFEST_MAX) : 0;
            closeGet(c);
            const bool ok = b && OtaLogic::parseManifest(b, n, out);
            heap_caps_free(b);
            if (!ok) LogStore::note("ota: %s/ota.json is not a manifest, ignored", s_dev);
            return ok ? Manifest::Found : Manifest::None;
        }

        // The source in effect and its latest release, into s_src and s_rel.
        // false: no release to judge; `soon` = GitHub did not answer at all.
        bool runCheck(bool& soon)
        {
            soon = false;
            st([](Status& s) { s.state = 1; ++s.checks; });
            tlsToPsram();
            s_cfg = Cfg::get();

            OtaLogic::Source m;
            const Manifest mf = readManifest(m);
            if (mf == Manifest::Unknown) {
                soon = true;
                fail("the manifest: no answer");
                return false;
            }
            char nvsRepo[OtaLogic::REPO_MAX], nvsAsset[OtaLogic::ASSET_MAX];
            nvsGet("otaRepo", nvsRepo, sizeof(nvsRepo));
            nvsGet("otaAsset", nvsAsset, sizeof(nvsAsset));
            s_src = OtaLogic::resolve(mf == Manifest::Found ? &m : nullptr, nvsRepo, nvsAsset, CB_OTA_REPO,
                                      RUN_PREFIX);
            st([](Status& s) {
                strcpy(s.repo, s_src.repo);
                strcpy(s.asset, s_src.asset);
                s.fromManifest = s_src.fromManifest;
                s.latest[0] = 0;
                s.available = false;
            });

            char url[sizeof(s_src.repo) + 64];
            snprintf(url, sizeof(url), "https://api.github.com/repos/%s/releases/latest", s_src.repo);
            constexpr const char* ACCEPT = "application/vnd.github+json";
            int64_t len = 0;
            int status = 0;
            esp_http_client_handle_t c = openGet(url, ACCEPT, s_cfg.token, len, status);
            s_authed = c && s_cfg.token[0];
            // The token may be scoped to the log repo alone, and the releases
            // public (MegaOpen's are): once more without it.
            if (!c && s_cfg.token[0] && (status == 401 || status == 403 || status == 404))
                c = openGet(url, ACCEPT, nullptr, len, status);
            if (!c) {
                soon = status == ST_NONE;
                char why[24];
                httpWhy(why, sizeof(why), status);
                if (status == 404) fail("%.24s has no release", s_src.repo);
                else               fail("the release: %s", why);
                return false;
            }
            char* b = (char*)psMalloc(JSON_MAX);
            const size_t n = b ? readAll(c, b, JSON_MAX) : 0;
            closeGet(c);
            const GhRelease::Pick p = b ? GhRelease::pick(b, n, s_src.asset, CB_ENV, s_rel) : GhRelease::Pick::BAD_JSON;
            heap_caps_free(b);
            st([](Status& s) { snprintf(s.latest, sizeof(s.latest), "%s", s_rel.tag); });
            if (p != GhRelease::Pick::OK) {
                fail("%.12s: %s", s_rel.tag, GhRelease::pickText(p));
                return false;
            }
            st([](Status& s) { s.state = 0; s.error[0] = 0; });
            return true;
        }

        // ---- the install -----------------------------------------------------------
        // A release file: through the API with the token when the token read
        // the release (the only way into a private repo), else, or when that
        // is refused, the public download link.
        esp_http_client_handle_t openAsset(const char* apiUrl, const char* webUrl, int64_t& len, int& status)
        {
            if (s_authed && apiUrl[0]) {
                esp_http_client_handle_t c = openGet(apiUrl, "application/octet-stream", s_cfg.token, len, status);
                if (c || status == ST_NONE) return c;
            }
            return openGet(webUrl, nullptr, nullptr, len, status);
        }

        bool fetchSum(uint8_t want[32])
        {
            int64_t len = 0;
            int status = 0;
            esp_http_client_handle_t c = openAsset(s_rel.sumsApi, s_rel.sumsUrl, len, status);
            if (!c) {
                char why[24];
                httpWhy(why, sizeof(why), status);
                fail("SHA256SUMS: %s", why);
                return false;
            }
            char* b = (char*)psMalloc(SUMS_MAX);
            const size_t n = b ? readAll(c, b, SUMS_MAX) : 0;
            closeGet(c);
            const bool ok = b && GhRelease::sumFor(b, n, s_rel.asset, want);
            heap_caps_free(b);
            if (!ok) fail("SHA256SUMS has no line for the image");
            return ok;
        }

        // Downloads s_rel into the other slot and reboots into it. Returns
        // only on a failure, with nothing changed (the boot slot is set last).
        void runInstall()
        {
            char key[OtaLogic::KEY_MAX];
            if (!OtaLogic::releaseKey(key, sizeof(key), s_src.repo, s_rel.tag)) { fail("the release's name is too long"); return; }
            st([](Status& s) { s.state = 2; s.progress = 0; s.error[0] = 0; });
            LogStore::note("ota: installing %s from %s", s_rel.asset, key);

            uint8_t want[32];
            if (!fetchSum(want)) return;

            int64_t len = 0;
            int status = 0;
            esp_http_client_handle_t c = openAsset(s_rel.binApi, s_rel.binUrl, len, status);
            if (!c) {
                char why[24];
                httpWhy(why, sizeof(why), status);
                fail("the image: %s", why);
                return;
            }
            if (len <= 0 || (s_rel.size && (uint64_t)len != s_rel.size)) {
                closeGet(c);
                fail("the image is %ld bytes, not %lu", (long)len, (unsigned long)s_rel.size);
                return;
            }
            const esp_partition_t* part = esp_ota_get_next_update_partition(nullptr);
            if (!part || (uint64_t)len > part->size) {
                closeGet(c);
                fail("%s", part ? "the image does not fit the slot" : "no OTA slot");
                return;
            }
            // The page's /update writes the same slot (Net.cpp refuses one
            // that starts while this state is 2).
            if (Update.isRunning()) { closeGet(c); fail("a hand upload is running"); return; }
            uint8_t* buf = (uint8_t*)heap_caps_malloc(CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (!buf) { closeGet(c); fail("no memory for the download"); return; }
            // Sequential writes erase one sector as the image reaches it,
            // never the whole slot up front with the cache off for seconds.
            esp_ota_handle_t ota = 0;
            const esp_err_t be = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota);
            if (be != ESP_OK) {
                heap_caps_free(buf);
                closeGet(c);
                fail("the slot: %s", esp_err_to_name(be));
                return;
            }

            mbedtls_md_context_t md;
            mbedtls_md_init(&md);
            mbedtls_md_setup(&md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0);
            mbedtls_md_starts(&md);
            uint32_t got = 0;
            const char* broke = nullptr;
            while (got < (uint32_t)len) {
                const int want1 = (uint32_t)len - got < CHUNK ? (int)((uint32_t)len - got) : (int)CHUNK;
                const int k = esp_http_client_read(c, (char*)buf, want1);
                if (k <= 0) { broke = "the download broke off"; break; }
                mbedtls_md_update(&md, buf, (size_t)k);
                const esp_err_t we = esp_ota_write(ota, buf, (size_t)k);
                if (we != ESP_OK) { broke = esp_err_to_name(we); break; }
                got += (uint32_t)k;
                const uint8_t pct = (uint8_t)((uint64_t)got * 100 / (uint64_t)len);
                st([pct](Status& s) { s.progress = pct; });
                // The idle task (its watchdog) and the web page get their turn.
                vTaskDelay(1);
            }
            uint8_t have[32];
            mbedtls_md_finish(&md, have);
            mbedtls_md_free(&md);
            heap_caps_free(buf);
            closeGet(c);

            if (broke) {
                esp_ota_abort(ota);
                fail("%s at %u%%", broke, (unsigned)((uint64_t)got * 100 / (uint64_t)len));
                return;
            }
            // TLS already vouched for the transport: a wrong hash, or an image
            // end() refuses, is the release's fault and will not get better.
            if (memcmp(have, want, 32) != 0) {
                esp_ota_abort(ota);
                markBad(key);
                fail("SHA-256 mismatch: release skipped");
                return;
            }
            const esp_err_t ee = esp_ota_end(ota);   // the header, the chip, the image's own hash
            if (ee != ESP_OK) {
                markBad(key);
                fail("bad image (%s): release skipped", esp_err_to_name(ee));
                return;
            }
            const esp_err_t se = esp_ota_set_boot_partition(part);
            if (se != ESP_OK) { fail("the boot slot: %s", esp_err_to_name(se)); return; }
            // What is on trial, for the boot after it (begin()): right after
            // the slot switch, so a power cut between the two costs a retry,
            // never a good release marked bad.
            nvsPut("otaTrial", key);
            if (strcmp(s_src.asset, "megaopen") == 0) {
                // What MegaOpen's own GhOta writes after an install ("fw"/"tag"):
                // its next check tells an rc from its final by it.
                Preferences p;
                if (p.begin("fw", false)) {
                    p.putString("tag", s_rel.tag);
                    p.end();
                }
            }

            st([](Status& s) { s.state = 3; s.progress = 100; });
            LogStore::note("ota: %s written to %s, SHA-256 matches; rebooting into its trial", key, part->label);
            LogStore::flushToFlash();
            vTaskDelay(pdMS_TO_TICKS(PAGE_SEES_REBOOT_MS));   // the page's next poll shows it
            ESP.restart();
            for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
        }

        // "LogStore has nothing to send", asked the way the push asks.
        bool logQueueEmpty()
        {
            LogStore::Item it;
            if (!LogStore::take(it)) return true;
            LogStore::done(it, false);
            return false;
        }

        bool takeFlag(volatile bool& f)
        {
            const bool was = f;
            if (was) f = false;
            return was;
        }
    }

    void begin(const char* dev)
    {
        snprintf(s_dev, sizeof(s_dev), "%s", dev ? dev : "");

        esp_ota_img_states_t state;
        const esp_partition_t* run = esp_ota_get_running_partition();
        const bool pending = run && esp_ota_get_state_partition(run, &state) == ESP_OK &&
                             state == ESP_OTA_IMG_PENDING_VERIFY;
        // The slot the bootloader marked ABORTED (reset while on trial) or the
        // image itself marked INVALID (it reverted): with two slots, the other.
        const esp_partition_t* failed = esp_ota_get_last_invalid_partition();
        const bool otherFailed = failed && run && failed->address != run->address;
        char rec[OtaLogic::KEY_MAX];
        nvsGet("otaTrial", rec, sizeof(rec));
        nvsGet("otaBad", s_bad, sizeof(s_bad));

        bool rolledBack = false;
        switch (OtaLogic::bootState(rec[0] != 0, pending, otherFailed)) {
            case OtaLogic::Boot::Trial:
                snprintf(s_bootNote, sizeof(s_bootNote), "ota: %s on trial: confirmed after %us alive, back after %us",
                         rec[0] ? rec : "this image", (unsigned)(TRIAL_OK_MS / 1000), (unsigned)(TRIAL_MS / 1000));
                break;
            case OtaLogic::Boot::RolledBack:
                // The update never confirmed (it crashed, hung, was reset, or
                // was MegaOpen and reverted itself): never again.
                markBad(rec);
                nvsPut("otaTrial", "");
                rolledBack = true;
                snprintf(s_bootNote, sizeof(s_bootNote),
                         "ota: %s did not confirm its trial; this is the image before it, that release is skipped", rec);
                break;
            case OtaLogic::Boot::Stale:
                nvsPut("otaTrial", "");
                break;
            case OtaLogic::Boot::Normal:
                break;
        }
        s_trial.begin(pending, TRIAL_OK_MS, TRIAL_MS);
        s_onTrial = pending;

        // The source as far as it is known before the first check.
        char nvsRepo[OtaLogic::REPO_MAX], nvsAsset[OtaLogic::ASSET_MAX];
        nvsGet("otaRepo", nvsRepo, sizeof(nvsRepo));
        nvsGet("otaAsset", nvsAsset, sizeof(nvsAsset));
        const OtaLogic::Source src = OtaLogic::resolve(nullptr, nvsRepo, nvsAsset, CB_OTA_REPO, RUN_PREFIX);
        bool autoOn = true;
        {
            Preferences p;
            if (p.begin(NVS_NS, true)) {
                autoOn = p.getBool("otaAuto", true);
                p.end();
            }
        }
        st([&](Status& s) {
            s.trial = pending;
            s.rolledBack = rolledBack;
            s.autoOn = autoOn;
            strcpy(s.repo, src.repo);
            strcpy(s.asset, src.asset);
        });
    }

    void tick(uint32_t nowMs, bool bridgeAlive)
    {
        if (s_bootNote[0]) {
            LogStore::note("%s", s_bootNote);
            s_bootNote[0] = 0;
        }
        switch (s_trial.tick(nowMs, bridgeAlive)) {
            case OtaLogic::Trial::Act::Confirm:
                esp_ota_mark_app_valid_cancel_rollback();
                nvsPut("otaTrial", "");
                s_onTrial = false;
                st([](Status& s) { s.trial = false; });
                LogStore::note("ota: confirmed (bridge and update path alive %us)", (unsigned)(TRIAL_OK_MS / 1000));
                break;
            case OtaLogic::Trial::Act::Revert:
                LogStore::note("ota: the bridge or the network never came alive, going back to the previous image");
                LogStore::flushToFlash();
                // Marks this slot INVALID and reboots; returns only when the
                // other slot holds no image to go back to.
                esp_ota_mark_app_invalid_rollback_and_reboot();
                LogStore::note("ota: no previous image to go back to");
                break;
            case OtaLogic::Trial::Act::None:
                break;
        }
    }

    void poll(uint32_t nowMs)
    {
        // An image on trial installs nothing: it has to earn its own slot first.
        if (s_onTrial) return;
        if (!s_started) {
            s_started = true;
            s_nextAt = nowMs + FIRST_CHECK_MS;
        }
        const bool install = takeFlag(s_installNow);
        if (install) s_manual = true;
        const bool asked = takeFlag(s_checkNow) || install;
        if (asked || (int32_t)(nowMs - s_nextAt) >= 0) {
            bool soon = false;
            s_have = runCheck(soon);
            s_nextAt = millis() + (soon ? RETRY_MS : CHECK_MS);
            if (!s_have) s_manual = false;
        } else if (s_waitLogs && (uint32_t)(nowMs - s_waitAt) >= WAIT_LOGS_MS) {
            // The release is known; only the log queue is asked again.
        } else {
            return;
        }
        s_waitAt = nowMs;
        s_waitLogs = false;
        if (!s_have) return;

        const bool move = strcmp(RUN_PREFIX, s_src.asset) != 0;
        // installNow() installs even the release in otaBad: the owner's way to
        // retry one that a power cut during its trial condemned.
        const bool bad = !s_manual && OtaLogic::isBad(s_bad, s_src.repo, s_rel.tag);
        // installNow() does not wait for the log queue either: a push that is
        // off, stopped or refused would never empty it.
        const OtaLogic::Install d = OtaLogic::shouldInstall(RUN_PREFIX, CB_VERSION, s_src.asset, s_rel.tag, bad,
                                                            !move || s_manual || logQueueEmpty());
        const bool installable = d == OtaLogic::Install::Yes || d == OtaLogic::Install::WaitLogs;
        st([installable](Status& s) { s.available = installable; });
        if (d == OtaLogic::Install::Bad) fail("%.12s failed before: skipped", s_rel.tag);

        const bool go = installable && (s_manual || status().autoOn);
        if (!go) { s_manual = false; return; }
        if (d == OtaLogic::Install::WaitLogs) {
            s_waitLogs = true;
            // Said on the page, or the wait looks like nothing happening.
            st([](Status& s) { snprintf(s.error, sizeof(s.error), "waiting for the log queue; install skips it"); });
            return;
        }
        s_manual = false;
        runInstall();   // returns only on a failure; the next check tries again
    }

    void checkNow() { s_checkNow = true; }
    void installNow() { s_installNow = true; }

    void setAuto(bool on)
    {
        Preferences p;
        if (p.begin(NVS_NS, false)) {
            p.putBool("otaAuto", on);
            p.end();
        }
        st([on](Status& s) { s.autoOn = on; });
    }

    bool setSource(const char* repo, const char* asset)
    {
        if (!repo) repo = "";
        if (!asset) asset = "";
        if (*repo && !ChunkPolicy::repoOk(repo)) return false;
        if (*asset && !OtaLogic::assetOk(asset)) return false;
        nvsPut("otaRepo", repo);
        nvsPut("otaAsset", asset);
        s_checkNow = true;   // the page shows the new source's latest at once
        return true;
    }

    Status status()
    {
        portENTER_CRITICAL(&s_mux);
        const Status s = s_st;
        portEXIT_CRITICAL(&s_mux);
        return s;
    }
}
