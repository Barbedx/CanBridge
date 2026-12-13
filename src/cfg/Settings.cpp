#include "Settings.h"
#include <Arduino.h>
#include <Preferences.h>
#include <atomic>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
// <limits.h> defines a NAME_MAX macro; ChunkPolicy.h has a constant of that name.
#undef NAME_MAX
#include "../core/ChunkPolicy.h"

// Key names and value types are MegaOpen's own (checked against its
// cfg/Config.cpp, net/LogPush.cpp, app/BootLog.cpp):
//   megaopen/ssid, megaopen/pass   putString
//   logpush/tok, logpush/repo      putString
//   sys/boots                      putUInt
// MegaOpen's schema key megaopen/cfgVer is NOT written: without it its
// migrations run from v0, which only drops keys we never create.
namespace Cfg
{
    namespace
    {
        constexpr const char* NS_MO   = "megaopen";
        constexpr const char* NS_PUSH = "logpush";
        constexpr const char* NS_SYS  = "sys";
        constexpr const char* NS_OWN  = "canbridge";

        SemaphoreHandle_t     s_mx = nullptr;
        Settings              s_set;
        std::atomic<uint32_t> s_gen{0};

        struct Lock {
            Lock()  { if (s_mx) xSemaphoreTake(s_mx, portMAX_DELAY); }
            ~Lock() { if (s_mx) xSemaphoreGive(s_mx); }
        };

        void copy(char* dst, size_t cap, const char* src)
        {
            snprintf(dst, cap, "%s", src ? src : "");
        }

        // isKey first: a get on an absent key prints an IDF error per boot.
        void readStr(const char* ns, const char* key, char* out, size_t cap)
        {
            out[0] = 0;
            Preferences p;
            if (!p.begin(ns, true)) return;   // no such namespace yet
            if (p.isKey(key)) p.getString(key, out, cap);
            p.end();
        }

        void writeStr(const char* ns, const char* key, const char* v)
        {
            Preferences p;
            if (!p.begin(ns, false)) return;
            p.putString(key, v);
            p.end();
        }

        void writeOwn(const char* key, uint32_t v)
        {
            Preferences p;
            if (!p.begin(NS_OWN, false)) return;
            p.putUInt(key, v);
            p.end();
        }
    }

    void begin()
    {
        if (!s_mx) s_mx = xSemaphoreCreateMutex();
        Settings s;
        // The rate first: it is all the bridge waits for.
        {
            Preferences p;
            if (p.begin(NS_OWN, true)) {
                if (p.isKey("rate"))      s.rate = p.getUInt("rate", 0);
                if (p.isKey("savedRate")) s.savedRate = p.getUInt("savedRate", 0);
                // Absent, or anything but 1: listen-only.
                if (p.isKey("mode")) s.mode = (uint8_t)modeFromNvs(p.getUChar("mode", 0));
                p.end();
            }
        }
        {
            Preferences p;
            if (p.begin(NS_SYS, false)) {
                s.boots = (p.isKey("boots") ? p.getUInt("boots", 0) : 0) + 1;
                p.putUInt("boots", s.boots);
                p.end();
            }
        }
        readStr(NS_MO, "ssid", s.ssid, sizeof(s.ssid));
        readStr(NS_MO, "pass", s.pass, sizeof(s.pass));
        readStr(NS_PUSH, "repo", s.repo, sizeof(s.repo));
        readStr(NS_PUSH, "tok", s.token, sizeof(s.token));
        // What another firmware left there is not trusted to be well-formed.
        // No repo stored: MegaOpen's own default (its LogPush.h REPO_DEFAULT), the
        // owner's log repo; this board's folder there is cb-XXXX. Not written to
        // NVS, as MegaOpen does not. Nothing is pushed without a token.
        if (!ChunkPolicy::repoOk(s.repo)) strlcpy(s.repo, "Barbedx/megaopen-logs", sizeof(s.repo));
        if (!ChunkPolicy::tokenOk(s.token)) s.token[0] = 0;
        Lock l;
        s_set = s;
    }

    Settings get()
    {
        Lock l;
        return s_set;
    }

    void setWifi(const char* ssid, const char* pass)
    {
        char s[sizeof(Settings::ssid)], p[sizeof(Settings::pass)];
        copy(s, sizeof(s), ssid);
        copy(p, sizeof(p), pass);
        {
            Lock l;
            copy(s_set.ssid, sizeof(s_set.ssid), s);
            copy(s_set.pass, sizeof(s_set.pass), p);
        }
        writeStr(NS_MO, "ssid", s);
        writeStr(NS_MO, "pass", p);
        ++s_gen;
    }

    bool setRepo(const char* repo)
    {
        if (!repo) repo = "";
        if (repo[0] && !ChunkPolicy::repoOk(repo)) return false;
        {
            Lock l;
            copy(s_set.repo, sizeof(s_set.repo), repo);
        }
        writeStr(NS_PUSH, "repo", repo);
        ++s_gen;
        return true;
    }

    bool setToken(const char* token)
    {
        if (!token) token = "";
        if (token[0] && !ChunkPolicy::tokenOk(token)) return false;
        {
            Lock l;
            copy(s_set.token, sizeof(s_set.token), token);
        }
        writeStr(NS_PUSH, "tok", token);
        ++s_gen;
        return true;
    }

    void setRate(uint32_t bps)
    {
        {
            Lock l;
            s_set.rate = bps;
        }
        writeOwn("rate", bps);
        ++s_gen;
    }

    void setSavedRate(uint32_t bps)
    {
        {
            Lock l;
            s_set.savedRate = bps;
        }
        writeOwn("savedRate", bps);
        ++s_gen;
    }

    void setMode(Mode m)
    {
        {
            Lock l;
            s_set.mode = (uint8_t)m;
        }
        Preferences p;
        if (p.begin(NS_OWN, false)) {
            p.putUChar("mode", (uint8_t)m);
            p.end();
        }
        ++s_gen;
    }

    uint32_t generation() { return s_gen.load(); }
}
