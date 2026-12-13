#include "GhRelease.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

namespace GhRelease
{
    namespace
    {
        // Digits into a uint16_t; false on none, or on an overflow.
        bool num(const char*& p, uint16_t& out)
        {
            if (*p < '0' || *p > '9') return false;
            uint32_t v = 0;
            while (*p >= '0' && *p <= '9') {
                v = v * 10 + (uint32_t)(*p++ - '0');
                if (v > 0xFFFF) return false;
            }
            out = (uint16_t)v;
            return true;
        }

        int nibble(char c)
        {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        }

        // ---- just enough JSON to walk a release ------------------------------
        // A cursor over text that is not NUL-terminated. Every reader returns
        // false on text that is cut short or is not JSON; none allocates.
        struct Cur { const char* p; const char* end; };

        bool isWs(char ch) { return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r'; }
        void ws(Cur& c) { while (c.p < c.end && isWs(*c.p)) ++c.p; }

        // The string at the cursor, to `out` (may be null: skipped). One that
        // does not fit, or carries an escape other than \" \\ \/, reads as "":
        // no field used here has them, and a cut name must never match.
        bool str(Cur& c, char* out, size_t n)
        {
            if (c.p >= c.end || *c.p != '"') return false;
            ++c.p;
            size_t k = 0;
            bool fits = out && n > 0;
            while (c.p < c.end) {
                char ch = *c.p++;
                if (ch == '"') {
                    if (out && n > 0) out[fits ? k : 0] = 0;
                    return true;
                }
                if (ch == '\\') {
                    if (c.p >= c.end) return false;
                    ch = *c.p++;
                    if (ch != '"' && ch != '\\' && ch != '/') fits = false;
                }
                if (fits) {
                    if (k + 1 < n) out[k++] = ch;
                    else           fits = false;
                }
            }
            return false;
        }

        // Past a number, true, false or null.
        bool scalar(Cur& c)
        {
            const char* s = c.p;
            while (c.p < c.end && *c.p != ',' && *c.p != '}' && *c.p != ']' && !isWs(*c.p)) ++c.p;
            return c.p > s;
        }

        // Past any value. Containers by counting brackets outside strings: no
        // recursion, the notes and the author object cost no stack.
        bool skip(Cur& c)
        {
            if (c.p >= c.end) return false;
            if (*c.p == '"') return str(c, nullptr, 0);
            if (*c.p != '{' && *c.p != '[') return scalar(c);
            int depth = 0;
            while (c.p < c.end) {
                const char ch = *c.p;
                if (ch == '"') {
                    if (!str(c, nullptr, 0)) return false;
                    continue;
                }
                ++c.p;
                if (ch == '{' || ch == '[') ++depth;
                else if ((ch == '}' || ch == ']') && --depth == 0) return true;
            }
            return false;
        }

        // A string value to `out`; any other value (null) reads as "".
        bool text(Cur& c, char* out, size_t n)
        {
            if (c.p < c.end && *c.p == '"') return str(c, out, n);
            out[0] = 0;
            return skip(c);
        }

        bool boolean(Cur& c, bool& out)
        {
            out = (size_t)(c.end - c.p) >= 4 && memcmp(c.p, "true", 4) == 0;
            return skip(c);
        }

        bool number(Cur& c, uint32_t& out)
        {
            uint32_t v = 0;
            for (const char* p = c.p; p < c.end && *p >= '0' && *p <= '9'; ++p) {
                if (v > (0xFFFFFFFFu - 9) / 10) { v = 0xFFFFFFFFu; break; }
                v = v * 10 + (uint32_t)(*p - '0');
            }
            out = v;
            return skip(c);
        }

        // Every member of the object at the cursor: fn(key, c) must consume
        // the value. A key longer than any read here arrives as "".
        template <class F> bool members(Cur& c, F fn)
        {
            ws(c);
            if (c.p >= c.end || *c.p != '{') return false;
            ++c.p;
            ws(c);
            if (c.p < c.end && *c.p == '}') { ++c.p; return true; }
            for (;;) {
                char key[24];
                ws(c);
                if (!str(c, key, sizeof(key))) return false;
                ws(c);
                if (c.p >= c.end || *c.p++ != ':') return false;
                ws(c);
                if (!fn(key, c)) return false;
                ws(c);
                if (c.p >= c.end) return false;
                const char ch = *c.p++;
                if (ch == '}') return true;
                if (ch != ',') return false;
            }
        }

        // The assets array: the image and SHA256SUMS into `out`.
        bool assets(Cur& c, Release& out, bool& bin, bool& sums)
        {
            if (c.p >= c.end || *c.p != '[') return skip(c);   // null
            ++c.p;
            ws(c);
            if (c.p < c.end && *c.p == ']') { ++c.p; return true; }
            for (;;) {
                char     name[sizeof(out.asset)] = "";
                char     url[URL_MAX] = "", api[URL_MAX] = "";
                uint32_t size = 0;
                const bool ok = members(c, [&](const char* key, Cur& v) {
                    if (strcmp(key, "name") == 0) return text(v, name, sizeof(name));
                    if (strcmp(key, "browser_download_url") == 0) return text(v, url, sizeof(url));
                    if (strcmp(key, "url") == 0) return text(v, api, sizeof(api));
                    if (strcmp(key, "size") == 0) return number(v, size);
                    return skip(v);
                });
                if (!ok) return false;
                if (!bin && url[0] && strcmp(name, out.asset) == 0) {
                    strcpy(out.binUrl, url);
                    strcpy(out.binApi, api);
                    out.size = size;
                    bin = true;
                } else if (!sums && url[0] && strcmp(name, "SHA256SUMS") == 0) {
                    strcpy(out.sumsUrl, url);
                    strcpy(out.sumsApi, api);
                    sums = true;
                }
                ws(c);
                if (c.p >= c.end) return false;
                const char ch = *c.p++;
                if (ch == ']') return true;
                if (ch != ',') return false;
            }
        }
    }

    bool parse(const char* s, Ver& out)
    {
        if (!s) return false;
        const char* p = s;
        if (*p == 'v' || *p == 'V') ++p;
        Ver v;
        if (!num(p, v.maj) || *p++ != '.') return false;
        if (!num(p, v.min) || *p++ != '.') return false;
        if (!num(p, v.pat)) return false;
        if (*p == '-') {
            if (strncmp(p, "-rc", 3) != 0) return false;
            p += 3;
            uint16_t rc = 0;
            if (!num(p, rc) || rc > 0x7FFF) return false;
            v.rc = (int16_t)rc;
        }
        if (*p) return false;
        out = v;
        return true;
    }

    int compare(const Ver& a, const Ver& b)
    {
        if (a.maj != b.maj) return a.maj < b.maj ? -1 : 1;
        if (a.min != b.min) return a.min < b.min ? -1 : 1;
        if (a.pat != b.pat) return a.pat < b.pat ? -1 : 1;
        if (a.rc == b.rc) return 0;
        if (a.rc < 0) return 1;           // the final is above every rc of it
        if (b.rc < 0) return -1;
        return a.rc < b.rc ? -1 : 1;
    }

    Pick pick(const char* json, size_t len, const char* prefix, const char* env, Release& out, bool allowPre)
    {
        out = Release{};
        if (!json || !prefix || !env) return Pick::BAD_JSON;

        // Twice over the text: the asset's name comes from the tag, and JSON
        // promises no key order.
        bool draft = false, pre = false;
        Cur c{json, json + len};
        if (!members(c, [&](const char* key, Cur& v) {
                if (strcmp(key, "tag_name") == 0) return text(v, out.tag, sizeof(out.tag));
                if (strcmp(key, "draft") == 0) return boolean(v, draft);
                if (strcmp(key, "prerelease") == 0) return boolean(v, pre);
                return skip(v);
            }))
            return Pick::BAD_JSON;
        if (!out.tag[0] || !parse(out.tag, out.ver)) return Pick::NO_TAG;
        if (draft || (pre && !allowPre)) return Pick::DRAFT;

        // The file name carries X.Y.Z, no 'v' and no -rcN (release.yml's $VER
        // is the image's own version, which an rc shares with its final).
        if (snprintf(out.asset, sizeof(out.asset), "%s-%s-%u.%u.%u.bin", prefix, env, (unsigned)out.ver.maj,
                     (unsigned)out.ver.min, (unsigned)out.ver.pat) >= (int)sizeof(out.asset))
            return Pick::NO_ASSET;

        bool bin = false, sums = false;
        c = Cur{json, json + len};
        if (!members(c, [&](const char* key, Cur& v) {
                if (strcmp(key, "assets") == 0) return assets(v, out, bin, sums);
                return skip(v);
            }))
            return Pick::BAD_JSON;
        if (!bin) return Pick::NO_ASSET;
        if (!sums) return Pick::NO_SUMS;
        return Pick::OK;
    }

    const char* pickText(Pick p)
    {
        switch (p) {
            case Pick::OK:       return "ok";
            case Pick::BAD_JSON: return "the release is not JSON";
            case Pick::NO_TAG:   return "no release with a version tag";
            case Pick::DRAFT:    return "a draft or a prerelease";
            case Pick::NO_ASSET: return "no image for this board";
            case Pick::NO_SUMS:  return "no SHA256SUMS";
        }
        return "?";
    }

    bool trustedUrl(const char* url)
    {
        static const char* const HOSTS[] = {
            "api.github.com", "github.com", "objects.githubusercontent.com",
            "release-assets.githubusercontent.com",
        };
        static const char SCHEME[] = "https://";
        if (!url || strncmp(url, SCHEME, sizeof(SCHEME) - 1) != 0) return false;
        const char* h = url + sizeof(SCHEME) - 1;
        const size_t n = strcspn(h, "/?#");          // the authority
        if (memchr(h, '@', n) || memchr(h, ':', n)) return false;   // no userinfo, no port
        for (const char* host : HOSTS) {
            const size_t k = strlen(host);
            if (n == k && strncasecmp(h, host, k) == 0) return true;
        }
        return false;
    }

    bool sumFor(const char* sums, size_t len, const char* asset, uint8_t out[32])
    {
        const size_t alen = strlen(asset);
        const char* p = sums;
        const char* end = sums + len;
        while (p < end) {
            const char* eol = (const char*)memchr(p, '\n', (size_t)(end - p));
            const char* le  = eol ? eol : end;
            const char* e   = le;
            if (e > p && e[-1] == '\r') --e;
            // 64 hex, a space, then ' ' or '*', then the name to the end of the line.
            if (e - p == (ptrdiff_t)(66 + alen) && p[64] == ' ' && (p[65] == ' ' || p[65] == '*') &&
                memcmp(p + 66, asset, alen) == 0) {
                uint8_t h[32];
                bool ok = true;
                for (int i = 0; i < 32 && ok; ++i) {
                    const int hi = nibble(p[2 * i]), lo = nibble(p[2 * i + 1]);
                    ok = hi >= 0 && lo >= 0;
                    h[i] = (uint8_t)((hi << 4) | lo);
                }
                if (ok) { memcpy(out, h, 32); return true; }
            }
            p = le + 1;
        }
        return false;
    }
}
