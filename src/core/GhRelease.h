#pragma once
#include <stddef.h>
#include <stdint.h>

// The decisions of the GitHub update (net/Ota.cpp) about one release, apart
// from the network. MegaOpen's src/net/GhRelease with two changes: the asset
// prefix is a parameter (this board installs "canbridge" and, for the move,
// "megaopen"), and the release JSON is read by hand (this firmware carries no
// JSON library). Portable: the host tests feed it release JSON and SHA256SUMS.
//
// A release is what .github/workflows/release.yml publishes for tag vX.Y.Z:
//   <prefix>-<env>-<ver>.bin           the app image, the one this flashes
//   <prefix>-<env>-<ver>-factory.bin   for a first USB flash, never this
//   SHA256SUMS                         `sha256sum *.bin`: "<64 hex>  <name>"
namespace GhRelease
{
    // MAJOR.MINOR.PATCH with an optional "-rcN"; a leading 'v' is allowed.
    // An rc orders below its final: 1.0.1-rc2 < 1.0.1.
    struct Ver {
        uint16_t maj = 0, min = 0, pat = 0;
        int16_t  rc  = -1;              // -1: a final
    };
    bool parse(const char* s, Ver& out);
    int  compare(const Ver& a, const Ver& b);   // <0, 0, >0

    enum class Pick : uint8_t {
        OK,
        BAD_JSON,     // not the JSON of a release (cut short, or not JSON)
        NO_TAG,       // no tag_name, or one that is not a version
        DRAFT,        // a draft; or a prerelease where only finals are offered
        NO_ASSET,     // no <prefix>-<env>-<ver>.bin in this release
        NO_SUMS,      // no SHA256SUMS: nothing to check the image against
    };
    constexpr size_t URL_MAX = 192;
    struct Release {
        char     tag[24]     = "";      // as published, "v1.0.1"
        Ver      ver;
        char     asset[64]   = "";      // "canbridge-t2can-1.0.1.bin"
        uint32_t size        = 0;
        // github.com/.../releases/download/...: no token, redirects to the CDN.
        char     binUrl[URL_MAX]  = "";
        char     sumsUrl[URL_MAX] = "";
        // api.github.com/repos/.../releases/assets/<id>: the same files with a
        // token (a private repo), Accept: application/octet-stream. "" = none.
        char     binApi[URL_MAX]  = "";
        char     sumsApi[URL_MAX] = "";
    };
    // `json` is the body of GET /repos/<repo>/releases/latest (not
    // NUL-terminated); prefix "canbridge" or "megaopen"; env is PlatformIO's
    // name for this board's image ("t2can").
    // allowPre: an rc is accepted too (never a draft).
    Pick pick(const char* json, size_t len, const char* prefix, const char* env, Release& out,
              bool allowPre = false);
    const char* pickText(Pick p);

    // A URL the update may fetch: https:// and one of GitHub's hosts (the API,
    // github.com's release links, and the CDNs they redirect to). Checked
    // before every request and after every redirect.
    bool trustedUrl(const char* url);

    // The image's hash from SHA256SUMS text (not NUL-terminated). Accepts
    // sha256sum's text ("  name") and binary (" *name") forms, any case.
    bool sumFor(const char* sums, size_t len, const char* asset, uint8_t out[32]);
}
