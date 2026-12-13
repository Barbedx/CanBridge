#include "OtaLogic.h"
#include <stdio.h>
#include <string.h>
#include "ChunkPolicy.h"
#include "GhRelease.h"

namespace OtaLogic
{
    namespace
    {
        bool isWs(char ch) { return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r'; }
        void ws(const char*& p, const char* end) { while (p < end && isWs(*p)) ++p; }

        enum class Str : uint8_t { Bad, Plain, Other };
        // The JSON string at p. Plain: copied whole to out. Other: a valid
        // string that does not fit or carries an escape (out is ""); fine for
        // a key nobody reads, never for a value that is used.
        Str str(const char*& p, const char* end, char* out, size_t n)
        {
            out[0] = 0;
            if (p >= end || *p != '"') return Str::Bad;
            ++p;
            size_t k = 0;
            bool plain = true;
            while (p < end) {
                const char ch = *p++;
                if (ch == '"') {
                    out[plain ? k : 0] = 0;
                    return plain ? Str::Plain : Str::Other;
                }
                if ((uint8_t)ch < 0x20) return Str::Bad;
                if (ch == '\\') {
                    if (p >= end) return Str::Bad;
                    ++p;
                    plain = false;
                } else if (plain) {
                    if (k + 1 < n) out[k++] = ch;
                    else           plain = false;
                }
            }
            return Str::Bad;
        }
    }

    bool newer(const char* latest, const char* running)
    {
        GhRelease::Ver l, r;
        if (!GhRelease::parse(latest, l)) return false;
        if (!GhRelease::parse(running, r)) return true;
        return GhRelease::compare(l, r) > 0;
    }

    bool assetOk(const char* s)
    {
        if (!s || !*s) return false;
        size_t n = 0;
        for (; s[n]; ++n) {
            const char ch = s[n];
            if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-')) return false;
            if (n + 1 >= ASSET_MAX) return false;
        }
        return true;
    }

    bool parseManifest(const char* text, size_t len, Source& out)
    {
        out = Source{};
        if (!text) return false;
        const char* p = text;
        const char* end = text + len;
        if (len >= 3 && memcmp(p, "\xEF\xBB\xBF", 3) == 0) p += 3;   // a phone's editor
        ws(p, end);
        if (p >= end || *p++ != '{') return false;

        Source s;
        bool haveRepo = false, haveAsset = false;
        for (;;) {
            char key[8], val[REPO_MAX];
            ws(p, end);
            const Str k = str(p, end, key, sizeof(key));
            if (k == Str::Bad) return false;
            ws(p, end);
            if (p >= end || *p++ != ':') return false;
            ws(p, end);
            const Str v = str(p, end, val, sizeof(val));
            if (v == Str::Bad) return false;       // a number, an object, nothing
            if (k == Str::Plain && strcmp(key, "repo") == 0) {
                if (haveRepo || v != Str::Plain || !ChunkPolicy::repoOk(val)) return false;
                strcpy(s.repo, val);
                haveRepo = true;
            } else if (k == Str::Plain && strcmp(key, "asset") == 0) {
                if (haveAsset || v != Str::Plain || !assetOk(val)) return false;
                strcpy(s.asset, val);
                haveAsset = true;
            }
            ws(p, end);
            if (p >= end) return false;
            const char ch = *p++;
            if (ch == '}') break;
            if (ch != ',') return false;
        }
        ws(p, end);
        if (p != end || !haveRepo || !haveAsset) return false;
        s.fromManifest = true;
        out = s;
        return true;
    }

    Source resolve(const Source* manifest, const char* nvsRepo, const char* nvsAsset,
                   const char* defRepo, const char* defAsset)
    {
        if (manifest) {
            Source s = *manifest;
            s.fromManifest = true;
            return s;
        }
        Source s;
        const char* repo  = nvsRepo && ChunkPolicy::repoOk(nvsRepo) ? nvsRepo : defRepo;
        const char* asset = assetOk(nvsAsset) ? nvsAsset : defAsset;
        snprintf(s.repo, sizeof(s.repo), "%s", repo ? repo : "");
        snprintf(s.asset, sizeof(s.asset), "%s", asset ? asset : "");
        return s;
    }

    bool releaseKey(char* out, size_t n, const char* repo, const char* tag)
    {
        if (!out || n == 0) return false;
        out[0] = 0;
        if (!repo || !tag || !*repo || !*tag) return false;
        if (strlen(repo) + 1 + strlen(tag) >= n) return false;
        snprintf(out, n, "%s@%s", repo, tag);
        return true;
    }

    bool isBad(const char* bad, const char* repo, const char* tag)
    {
        char key[KEY_MAX];
        return bad && *bad && releaseKey(key, sizeof(key), repo, tag) && strcmp(bad, key) == 0;
    }

    Install shouldInstall(const char* runPrefix, const char* runVer, const char* srcPrefix,
                          const char* latestTag, bool bad, bool logQueueEmpty)
    {
        GhRelease::Ver v;
        if (!runPrefix || !srcPrefix || !*srcPrefix || !GhRelease::parse(latestTag, v)) return Install::No;
        if (strcmp(runPrefix, srcPrefix) == 0) {
            if (!newer(latestTag, runVer)) return Install::No;
            return bad ? Install::Bad : Install::Yes;
        }
        if (bad) return Install::Bad;
        return logQueueEmpty ? Install::Yes : Install::WaitLogs;
    }

    Boot bootState(bool hasRecord, bool runningPending, bool otherFailed)
    {
        if (runningPending) return Boot::Trial;
        if (!hasRecord) return Boot::Normal;
        return otherFailed ? Boot::RolledBack : Boot::Stale;
    }

    Trial::Act Trial::tick(uint32_t nowMs, bool alive)
    {
        if (!_trial || _done) return Act::None;
        // Alive for confirmMs without a break, not one good sample after it.
        // A flag, not a 0 sentinel: with one, a sample at t=0 confirmed at once.
        if (!alive)       _alive = false;
        else if (!_alive) { _alive = true; _aliveSince = nowMs; }
        if (_alive && (uint32_t)(nowMs - _aliveSince) >= _confirmMs) {
            _done = true;
            return Act::Confirm;
        }
        if (nowMs > _trialMs) {
            _done = true;
            return Act::Revert;
        }
        return Act::None;
    }
}
