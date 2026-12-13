#include <unity.h>
#include <string.h>
#include <string>
#include "core/GhRelease.h"
#include "core/OtaLogic.h"

// The automatic update's decisions (src/core/GhRelease.h, OtaLogic.h). A wrong
// one flashes another board's image, installs the same release for ever, moves
// a board to MegaOpen with logs still on it, or keeps an image that broke the
// bridge. Each rule is pinned here; the GhRelease and verdict cases are
// MegaOpen's (test/test_ghota, test/test_ota).

void setUp() {}
void tearDown() {}

using namespace GhRelease;
using OtaLogic::Boot;
using OtaLogic::Install;
using OtaLogic::Source;

static Ver V(const char* s)
{
    Ver v;
    TEST_ASSERT_TRUE_MESSAGE(parse(s, v), s);
    return v;
}

// ---- versions -------------------------------------------------------------------

static void test_parse_accepts_the_tag_and_the_bare_version()
{
    Ver v = V("v1.2.3");
    TEST_ASSERT_EQUAL(1, v.maj); TEST_ASSERT_EQUAL(2, v.min); TEST_ASSERT_EQUAL(3, v.pat);
    TEST_ASSERT_EQUAL(-1, v.rc);
    v = V("10.0.12-rc4");
    TEST_ASSERT_EQUAL(10, v.maj); TEST_ASSERT_EQUAL(12, v.pat); TEST_ASSERT_EQUAL(4, v.rc);
}

static void test_parse_rejects_what_is_not_a_version()
{
    const char* bad[] = {"", "v", "1", "1.2", "1.2.", "1.2.3.4", "1.2.3-beta1", "1.2.3-rc",
                         "1.2.3 ", "x1.2.3", "1.-2.3", "70000.0.0", "latest"};
    for (const char* s : bad) {
        Ver v;
        TEST_ASSERT_FALSE_MESSAGE(parse(s, v), s);
    }
    Ver v;
    TEST_ASSERT_FALSE(parse(nullptr, v));
}

static void test_compare_orders_numbers_not_text()
{
    TEST_ASSERT_TRUE(compare(V("1.0.10"), V("1.0.9")) > 0);
    TEST_ASSERT_TRUE(compare(V("1.10.0"), V("1.9.99")) > 0);
    TEST_ASSERT_TRUE(compare(V("2.0.0"), V("1.99.99")) > 0);
    TEST_ASSERT_EQUAL(0, compare(V("v1.0.0"), V("1.0.0")));
}

static void test_an_rc_is_below_its_final_and_above_the_previous()
{
    TEST_ASSERT_TRUE(compare(V("1.0.1-rc1"), V("1.0.1")) < 0);
    TEST_ASSERT_TRUE(compare(V("1.0.1"), V("1.0.1-rc9")) > 0);
    TEST_ASSERT_TRUE(compare(V("1.0.1-rc2"), V("1.0.1-rc10")) < 0);
    TEST_ASSERT_TRUE(compare(V("1.0.1-rc1"), V("1.0.0")) > 0);
    TEST_ASSERT_EQUAL(0, compare(V("1.0.1-rc3"), V("1.0.1-rc3")));
}

static void test_newer_takes_tags_with_or_without_v()
{
    TEST_ASSERT_TRUE(OtaLogic::newer("v0.2.0", "0.1.0"));
    TEST_ASSERT_TRUE(OtaLogic::newer("0.2.0", "0.1.9"));
    TEST_ASSERT_TRUE(OtaLogic::newer("v0.1.10", "v0.1.9"));
    TEST_ASSERT_FALSE(OtaLogic::newer("v0.1.0", "0.1.0"));
    TEST_ASSERT_FALSE(OtaLogic::newer("v0.1.0", "0.2.0"));
    // release.yml stamps an rc build X.Y.Z-rcN: the board that tried it takes the final.
    TEST_ASSERT_TRUE(OtaLogic::newer("v0.2.0", "0.2.0-rc1"));
    TEST_ASSERT_FALSE(OtaLogic::newer("v0.2.0-rc1", "0.2.0"));
    TEST_ASSERT_TRUE(OtaLogic::shouldInstall("canbridge", "0.2.0-rc1", "canbridge", "v0.2.0", false, true) ==
                     OtaLogic::Install::Yes);
    TEST_ASSERT_FALSE(OtaLogic::newer("v0.2.0-rc1", "0.2.0"));
    // A tag that is no version is never an update; an image that cannot say
    // its own version can always be replaced.
    TEST_ASSERT_FALSE(OtaLogic::newer("nightly", "0.1.0"));
    TEST_ASSERT_FALSE(OtaLogic::newer("", "0.1.0"));
    TEST_ASSERT_FALSE(OtaLogic::newer(nullptr, "0.1.0"));
    TEST_ASSERT_TRUE(OtaLogic::newer("v0.1.0", "garbage"));
    TEST_ASSERT_TRUE(OtaLogic::newer("v0.1.0", nullptr));
}

// ---- the release ----------------------------------------------------------------

// A trimmed /releases/latest as release.yml publishes it.
static const char* REL =
    "{\"url\":\"x\",\"tag_name\":\"v1.0.1\",\"name\":\"MegaOpen 1.0.1\",\"draft\":false,"
    "\"prerelease\":false,\"author\":{\"login\":\"b\",\"name\":\"SHA256SUMS\",\"tag_name\":\"v9.9.9\"},"
    "\"body\":\"## notes\\nlong \\\"text\\\" with } ] { [ and \\\\\",\"assets\":["
    "{\"name\":\"megaopen-t2can-1.0.1-factory.bin\",\"size\":2000000,\"browser_download_url\":"
    "\"https://github.com/Barbedx/MegaOpen/releases/download/v1.0.1/megaopen-t2can-1.0.1-factory.bin\"},"
    "{\"name\":\"megaopen-t2can_usbhid-1.0.1.bin\",\"size\":1400001,\"browser_download_url\":"
    "\"https://github.com/Barbedx/MegaOpen/releases/download/v1.0.1/megaopen-t2can_usbhid-1.0.1.bin\"},"
    "{\"url\":\"https://api.github.com/repos/Barbedx/MegaOpen/releases/assets/111\","
    "\"name\":\"megaopen-t2can-1.0.1.bin\",\"size\":1386845,\"uploader\":{\"login\":\"b\",\"url\":\"u\"},"
    "\"browser_download_url\":"
    "\"https://github.com/Barbedx/MegaOpen/releases/download/v1.0.1/megaopen-t2can-1.0.1.bin\"},"
    "{\"name\":\"canbridge-t2can-1.0.1.bin\",\"size\":900000,\"browser_download_url\":"
    "\"https://github.com/Barbedx/MegaOpen/releases/download/v1.0.1/canbridge-t2can-1.0.1.bin\"},"
    "{\"url\":\"https://api.github.com/repos/Barbedx/MegaOpen/releases/assets/222\","
    "\"name\":\"SHA256SUMS\",\"size\":600,\"browser_download_url\":"
    "\"https://github.com/Barbedx/MegaOpen/releases/download/v1.0.1/SHA256SUMS\"}]}";

static Pick pickFrom(const char* json, const char* prefix, const char* env, Release& r, bool pre = false)
{
    return pick(json, strlen(json), prefix, env, r, pre);
}

static void test_pick_takes_this_envs_app_image_not_factory_not_another_env()
{
    Release r;
    TEST_ASSERT_TRUE(pickFrom(REL, "megaopen", "t2can", r) == Pick::OK);
    TEST_ASSERT_EQUAL_STRING("v1.0.1", r.tag);
    TEST_ASSERT_EQUAL_STRING("megaopen-t2can-1.0.1.bin", r.asset);
    TEST_ASSERT_EQUAL_UINT32(1386845, r.size);
    TEST_ASSERT_EQUAL_STRING(
        "https://github.com/Barbedx/MegaOpen/releases/download/v1.0.1/megaopen-t2can-1.0.1.bin", r.binUrl);
    TEST_ASSERT_EQUAL_STRING("https://github.com/Barbedx/MegaOpen/releases/download/v1.0.1/SHA256SUMS",
                             r.sumsUrl);
    // The API's links to the same two files, the nested objects' "url" not taken.
    TEST_ASSERT_EQUAL_STRING("https://api.github.com/repos/Barbedx/MegaOpen/releases/assets/111", r.binApi);
    TEST_ASSERT_EQUAL_STRING("https://api.github.com/repos/Barbedx/MegaOpen/releases/assets/222", r.sumsApi);

    TEST_ASSERT_TRUE(pickFrom(REL, "megaopen", "t2can_usbhid", r) == Pick::OK);
    TEST_ASSERT_EQUAL_UINT32(1400001, r.size);
    TEST_ASSERT_EQUAL_STRING("", r.binApi);
    TEST_ASSERT_TRUE(pickFrom(REL, "megaopen", "direct", r) == Pick::NO_ASSET);
}

static void test_pick_takes_the_prefix_it_is_given()
{
    Release r;
    TEST_ASSERT_TRUE(pickFrom(REL, "canbridge", "t2can", r) == Pick::OK);
    TEST_ASSERT_EQUAL_STRING("canbridge-t2can-1.0.1.bin", r.asset);
    TEST_ASSERT_EQUAL_UINT32(900000, r.size);
    TEST_ASSERT_TRUE(pickFrom(REL, "other", "t2can", r) == Pick::NO_ASSET);
    TEST_ASSERT_EQUAL_STRING("v1.0.1", r.tag);   // the page still says what the latest is
    // A prefix that is a prefix of another is not that other.
    TEST_ASSERT_TRUE(pickFrom(REL, "mega", "t2can", r) == Pick::NO_ASSET);
}

static void test_pick_reads_any_key_order_and_whitespace()
{
    const char* json =
        "\r\n{\n  \"assets\" : [\n    { \"browser_download_url\" : \"https://github.com/o/n/releases/download/v0.2.0/SHA256SUMS\" ,\n"
        "      \"name\" : \"SHA256SUMS\" } ,\n"
        "    { \"size\" : 123456 , \"label\" : null , \"browser_download_url\" :\t\"https://github.com/o/n/releases/download/v0.2.0/canbridge-t2can-0.2.0.bin\",\n"
        "      \"name\" : \"canbridge-t2can-0.2.0.bin\" }\n  ] ,\n"
        "  \"prerelease\" : false ,\n  \"tag_name\" : \"v0.2.0\"\n}\n";
    Release r;
    TEST_ASSERT_TRUE(pickFrom(json, "canbridge", "t2can", r) == Pick::OK);
    TEST_ASSERT_EQUAL_STRING("v0.2.0", r.tag);
    TEST_ASSERT_EQUAL_UINT32(123456, r.size);
    TEST_ASSERT_EQUAL_STRING("https://github.com/o/n/releases/download/v0.2.0/canbridge-t2can-0.2.0.bin", r.binUrl);
}

static void test_pick_refuses_a_prerelease_a_draft_and_a_bad_tag()
{
    Release r;
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":\"v1.0.1-rc1\",\"prerelease\":true,\"assets\":[]}", "megaopen",
                              "t2can", r) == Pick::DRAFT);
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":\"v1.0.1\",\"draft\":true,\"assets\":[]}", "megaopen", "t2can", r) ==
                     Pick::DRAFT);
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":\"v1.0.1\",\"draft\":true,\"assets\":[]}", "megaopen", "t2can", r,
                              true) == Pick::DRAFT);
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":\"nightly\",\"assets\":[]}", "megaopen", "t2can", r) == Pick::NO_TAG);
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":null,\"assets\":[]}", "megaopen", "t2can", r) == Pick::NO_TAG);
    TEST_ASSERT_TRUE(pickFrom("{\"message\":\"Not Found\"}", "megaopen", "t2can", r) == Pick::NO_TAG);
    TEST_ASSERT_TRUE(pickFrom("{}", "megaopen", "t2can", r) == Pick::NO_TAG);
    // An rc where it is allowed: the asset carries X.Y.Z only.
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":\"v1.0.1-rc1\",\"prerelease\":true,\"assets\":[]}", "megaopen",
                              "t2can", r, true) == Pick::NO_ASSET);
    TEST_ASSERT_EQUAL_STRING("megaopen-t2can-1.0.1.bin", r.asset);
}

static void test_pick_wants_the_sums_file()
{
    Release r;
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":\"v1.0.1\",\"assets\":[{\"name\":\"megaopen-t2can-1.0.1.bin\","
                              "\"size\":5,\"browser_download_url\":\"https://x/y.bin\"}]}",
                              "megaopen", "t2can", r) == Pick::NO_SUMS);
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":\"v1.0.1\",\"assets\":null}", "megaopen", "t2can", r) ==
                     Pick::NO_ASSET);
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":\"v1.0.1\"}", "megaopen", "t2can", r) == Pick::NO_ASSET);
}

static void test_pick_refuses_text_that_is_not_a_whole_release()
{
    Release r;
    const char* junk[] = {"", "   ", "[]", "<html>502</html>", "null", "{", "{\"tag_name\"", "{\"tag_name\":}",
                          "{\"tag_name\":\"v1.0.1\"", "{\"tag_name\":\"v1.0.1\",}", "{\"tag_name\" \"v1.0.1\"}",
                          "{\"tag_name\":\"v1.0.1\",\"assets\":[{\"name\":\"a\"]}",
                          "{\"tag_name\":\"v1.0.1\",\"assets\":[1,2]}",
                          "{\"tag_name\":\"v1.0.1\",\"body\":\"never closed}"};
    for (const char* j : junk) TEST_ASSERT_TRUE_MESSAGE(pickFrom(j, "megaopen", "t2can", r) == Pick::BAD_JSON, j);
    TEST_ASSERT_TRUE(pick(nullptr, 0, "megaopen", "t2can", r) == Pick::BAD_JSON);
    // Every cut of a good release is refused, never read as a smaller one
    // (a download that broke off, or a body past the buffer).
    const size_t n = strlen(REL);
    for (size_t k = 0; k < n; ++k)
        TEST_ASSERT_TRUE_MESSAGE(pick(REL, k, "megaopen", "t2can", r) == Pick::BAD_JSON, "a cut release");
    TEST_ASSERT_TRUE(pick(REL, n, "megaopen", "t2can", r) == Pick::OK);
}

static void test_pick_never_matches_a_name_or_url_that_was_cut()
{
    // A URL longer than the field: the asset counts as absent, not as a
    // shorter URL.
    std::string url = "https://github.com/o/n/releases/download/v1.0.1/";
    url.append(GhRelease::URL_MAX, 'a');
    const std::string json = std::string("{\"tag_name\":\"v1.0.1\",\"assets\":[{\"name\":\"megaopen-t2can-1.0.1.bin\","
                                         "\"browser_download_url\":\"") + url + "\"}]}";
    Release r;
    TEST_ASSERT_TRUE(pick(json.c_str(), json.size(), "megaopen", "t2can", r) == Pick::NO_ASSET);
    TEST_ASSERT_EQUAL_STRING("", r.binUrl);
    // An escaped name is not the plain one.
    TEST_ASSERT_TRUE(pickFrom("{\"tag_name\":\"v1.0.1\",\"assets\":[{\"name\":\"megaopen-t2can-1.0.1.bin\\n\","
                              "\"browser_download_url\":\"https://github.com/x\"}]}",
                              "megaopen", "t2can", r) == Pick::NO_ASSET);
    // An env too long for the asset field.
    const std::string env(80, 'e');
    TEST_ASSERT_TRUE(pickFrom(REL, "megaopen", env.c_str(), r) == Pick::NO_ASSET);
}

static const char* SUMS =
    "0000000000000000000000000000000000000000000000000000000000000000  megaopen-t2can-1.0.1-factory.bin\n"
    "AbCdEf0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789  megaopen-t2can-1.0.1.bin\r\n"
    "1111111111111111111111111111111111111111111111111111111111111111 *megaopen-direct-1.0.1.bin\n"
    "2222222222222222222222222222222222222222222222222222222222222222  megaopen-t2can-1.0.1.bin.old";

static void test_sum_for_finds_the_exact_name_in_both_forms()
{
    uint8_t h[32];
    TEST_ASSERT_TRUE(sumFor(SUMS, strlen(SUMS), "megaopen-t2can-1.0.1.bin", h));
    TEST_ASSERT_EQUAL_HEX8(0xAB, h[0]);
    TEST_ASSERT_EQUAL_HEX8(0xCD, h[1]);
    TEST_ASSERT_EQUAL_HEX8(0x89, h[31]);
    TEST_ASSERT_TRUE(sumFor(SUMS, strlen(SUMS), "megaopen-direct-1.0.1.bin", h));
    TEST_ASSERT_EQUAL_HEX8(0x11, h[0]);
}

static void test_sum_for_does_not_match_a_prefix_or_a_missing_name()
{
    uint8_t h[32];
    TEST_ASSERT_FALSE(sumFor(SUMS, strlen(SUMS), "megaopen-t2can-1.0.1", h));
    TEST_ASSERT_FALSE(sumFor(SUMS, strlen(SUMS), "megaopen-t2can_usbhid-1.0.1.bin", h));
    const char* broken = "zz00000000000000000000000000000000000000000000000000000000000000  a.bin\n";
    TEST_ASSERT_FALSE(sumFor(broken, strlen(broken), "a.bin", h));
    TEST_ASSERT_FALSE(sumFor("", 0, "a.bin", h));
}

static void test_trusted_url_takes_githubs_https_hosts_only()
{
    TEST_ASSERT_TRUE(trustedUrl("https://api.github.com/repos/Barbedx/MegaOpen/releases/latest"));
    TEST_ASSERT_TRUE(trustedUrl("https://github.com/Barbedx/MegaOpen/releases/download/v1.0.1/SHA256SUMS"));
    TEST_ASSERT_TRUE(trustedUrl("https://release-assets.githubusercontent.com/github-production-release-asset/1?sp=r&sig=x"));
    TEST_ASSERT_TRUE(trustedUrl("https://objects.githubusercontent.com/a/b"));
    TEST_ASSERT_TRUE(trustedUrl("https://GitHub.com/x"));
    TEST_ASSERT_TRUE(trustedUrl("https://github.com"));
}

static void test_trusted_url_refuses_plain_http_lookalikes_and_tricks()
{
    const char* bad[] = {
        "http://github.com/x",                          // in clear
        "https://github.com.evil.example/x",            // a suffix
        "https://evilgithub.com/x",
        "https://raw.githubusercontent.com/x",          // not on the list
        "https://github.com@evil.example/x",            // userinfo
        "https://github.com:8443/x",                    // a port
        "ftp://github.com/x", "github.com/x", "", "https://",
    };
    for (const char* u : bad) TEST_ASSERT_FALSE_MESSAGE(trustedUrl(u), u);
    TEST_ASSERT_FALSE(trustedUrl(nullptr));
}

// ---- the source -----------------------------------------------------------------

static void test_asset_prefix_is_lowercase_digits_and_dashes()
{
    TEST_ASSERT_TRUE(OtaLogic::assetOk("canbridge"));
    TEST_ASSERT_TRUE(OtaLogic::assetOk("megaopen"));
    TEST_ASSERT_TRUE(OtaLogic::assetOk("a"));
    TEST_ASSERT_TRUE(OtaLogic::assetOk("fw-2"));
    TEST_ASSERT_TRUE(OtaLogic::assetOk(std::string(31, 'a').c_str()));
    TEST_ASSERT_FALSE(OtaLogic::assetOk(std::string(32, 'a').c_str()));
    const char* bad[] = {"", "MegaOpen", "mega open", "mega_open", "mega/open", "mega.open", "m\xC3\xA9ga", "a%s"};
    for (const char* s : bad) TEST_ASSERT_FALSE_MESSAGE(OtaLogic::assetOk(s), s);
    TEST_ASSERT_FALSE(OtaLogic::assetOk(nullptr));
}

static bool manifest(const char* text, Source& s) { return OtaLogic::parseManifest(text, strlen(text), s); }

static void test_manifest_is_read_whatever_the_spacing_and_order()
{
    Source s;
    TEST_ASSERT_TRUE(manifest("{\"repo\":\"Barbedx/MegaOpen\",\"asset\":\"megaopen\"}", s));
    TEST_ASSERT_EQUAL_STRING("Barbedx/MegaOpen", s.repo);
    TEST_ASSERT_EQUAL_STRING("megaopen", s.asset);
    TEST_ASSERT_TRUE(s.fromManifest);

    TEST_ASSERT_TRUE(manifest("\xEF\xBB\xBF \r\n{\n\t\"asset\" : \"canbridge\" ,\r\n  \"repo\"\t:\n\"o/n.x_y-z\"\n}\r\n\r\n", s));
    TEST_ASSERT_EQUAL_STRING("o/n.x_y-z", s.repo);
    TEST_ASSERT_EQUAL_STRING("canbridge", s.asset);

    // Other keys with string values are the owner's notes.
    TEST_ASSERT_TRUE(manifest("{\"note\":\"to \\\"MegaOpen\\\" {now}, 13.12\",\"repo\":\"a/b\","
                              "\"a_long_key_nobody_reads\":\"\",\"asset\":\"megaopen\"}", s));
    TEST_ASSERT_EQUAL_STRING("a/b", s.repo);

    // Not NUL-terminated: only `len` bytes are read.
    const char* two = "{\"repo\":\"a/b\",\"asset\":\"x\"}{\"repo\":\"c/d\",\"asset\":\"y\"}";
    TEST_ASSERT_TRUE(OtaLogic::parseManifest(two, 26, s));
    TEST_ASSERT_EQUAL_STRING("a/b", s.repo);
}

static void test_manifest_refuses_junk_whole()
{
    const std::string longRepo = "{\"repo\":\"o/" + std::string(120, 'n') + "\",\"asset\":\"megaopen\"}";
    const char* bad[] = {
        "", " ", "null", "[]", "404: Not Found", "<html></html>",
        "{}",
        "{\"repo\":\"a/b\"}",                                   // no asset
        "{\"asset\":\"megaopen\"}",                             // no repo
        "{\"repo\":\"a/b\",\"asset\":\"megaopen\"",             // cut short
        "{\"repo\":\"a/b\",\"asset\":\"megaopen",
        "{\"repo\":\"a/b\",\"asset\":\"megaopen\"} x",          // something after it
        "{\"repo\":\"a/b\",\"asset\":\"megaopen\"}{}",
        "{\"repo\":\"a/b\",\"asset\":\"megaopen\",}",           // a trailing comma
        "{\"repo\":\"a/b\" \"asset\":\"megaopen\"}",            // no comma
        "{\"repo\" \"a/b\",\"asset\":\"megaopen\"}",            // no colon
        "{repo:\"a/b\",asset:\"megaopen\"}",                    // bare keys
        "{'repo':'a/b','asset':'megaopen'}",
        "{\"repo\":\"a/b\",\"asset\":\"megaopen\",\"repo\":\"c/d\"}",   // twice: which one?
        "{\"repo\":\"a/b\",\"asset\":\"megaopen\",\"asset\":\"x\"}",
        "{\"repo\":\"nobody\",\"asset\":\"megaopen\"}",         // not owner/name
        "{\"repo\":\"a/b/c\",\"asset\":\"megaopen\"}",
        "{\"repo\":\"a/b c\",\"asset\":\"megaopen\"}",
        "{\"repo\":\"\",\"asset\":\"megaopen\"}",
        "{\"repo\":\"a\\/b\",\"asset\":\"megaopen\"}",          // an escape in a value that is used
        "{\"repo\":\"a/b\",\"asset\":\"MegaOpen\"}",            // not a prefix
        "{\"repo\":\"a/b\",\"asset\":\"\"}",
        "{\"repo\":\"a/b\",\"asset\":\"mega open\"}",
        "{\"repo\":\"a/b\",\"asset\":7}",                       // not strings
        "{\"repo\":null,\"asset\":\"megaopen\"}",
        "{\"repo\":\"a/b\",\"asset\":\"megaopen\",\"more\":{\"x\":\"y\"}}",
        "{\"repo\":\"a/b\",\"asset\":\"megaopen\",\"n\":[1]}",
        "{\"repo\":\"a/b\",\"asset\":\"mega\nopen\"}",          // a raw control character
        longRepo.c_str(),
    };
    for (const char* t : bad) {
        Source s;
        TEST_ASSERT_FALSE_MESSAGE(manifest(t, s), t);
        TEST_ASSERT_EQUAL_STRING_MESSAGE("", s.repo, t);   // nothing half-filled
        TEST_ASSERT_EQUAL_STRING_MESSAGE("", s.asset, t);
    }
    Source s;
    TEST_ASSERT_FALSE(OtaLogic::parseManifest(nullptr, 0, s));
    TEST_ASSERT_FALSE(OtaLogic::parseManifest(std::string(40, 'x').c_str(), 0, s));
}

static void test_source_is_manifest_then_nvs_then_default()
{
    Source m;
    TEST_ASSERT_TRUE(manifest("{\"repo\":\"Barbedx/MegaOpen\",\"asset\":\"megaopen\"}", m));

    // The manifest wins over NVS, whole.
    Source s = OtaLogic::resolve(&m, "me/fork", "canbridge", "Barbedx/CanBridge", "canbridge");
    TEST_ASSERT_EQUAL_STRING("Barbedx/MegaOpen", s.repo);
    TEST_ASSERT_EQUAL_STRING("megaopen", s.asset);
    TEST_ASSERT_TRUE(s.fromManifest);

    // NVS over the default, each value on its own.
    s = OtaLogic::resolve(nullptr, "me/fork", "megaopen", "Barbedx/CanBridge", "canbridge");
    TEST_ASSERT_EQUAL_STRING("me/fork", s.repo);
    TEST_ASSERT_EQUAL_STRING("megaopen", s.asset);
    TEST_ASSERT_FALSE(s.fromManifest);
    s = OtaLogic::resolve(nullptr, "me/fork", "", "Barbedx/CanBridge", "canbridge");
    TEST_ASSERT_EQUAL_STRING("me/fork", s.repo);
    TEST_ASSERT_EQUAL_STRING("canbridge", s.asset);
    s = OtaLogic::resolve(nullptr, "", "megaopen", "Barbedx/CanBridge", "canbridge");
    TEST_ASSERT_EQUAL_STRING("Barbedx/CanBridge", s.repo);
    TEST_ASSERT_EQUAL_STRING("megaopen", s.asset);

    // Nothing set, or NVS holding junk: the build's default.
    s = OtaLogic::resolve(nullptr, "", "", "Barbedx/CanBridge", "canbridge");
    TEST_ASSERT_EQUAL_STRING("Barbedx/CanBridge", s.repo);
    TEST_ASSERT_EQUAL_STRING("canbridge", s.asset);
    TEST_ASSERT_FALSE(s.fromManifest);
    s = OtaLogic::resolve(nullptr, nullptr, nullptr, "Barbedx/CanBridge", "canbridge");
    TEST_ASSERT_EQUAL_STRING("Barbedx/CanBridge", s.repo);
    TEST_ASSERT_EQUAL_STRING("canbridge", s.asset);
    s = OtaLogic::resolve(nullptr, "not a repo", "Not-A-Prefix", "Barbedx/CanBridge", "canbridge");
    TEST_ASSERT_EQUAL_STRING("Barbedx/CanBridge", s.repo);
    TEST_ASSERT_EQUAL_STRING("canbridge", s.asset);
}

// ---- install or not ---------------------------------------------------------------

static Install same(const char* runVer, const char* latest, bool bad = false, bool logsEmpty = true)
{
    return OtaLogic::shouldInstall("canbridge", runVer, "canbridge", latest, bad, logsEmpty);
}
static Install move(const char* latest, bool bad, bool logsEmpty)
{
    return OtaLogic::shouldInstall("canbridge", "0.3.0", "megaopen", latest, bad, logsEmpty);
}

static void test_same_prefix_installs_only_a_newer_release()
{
    TEST_ASSERT_TRUE(same("0.2.0", "v0.1.9") == Install::No);     // older
    TEST_ASSERT_TRUE(same("0.2.0", "v0.2.0") == Install::No);     // equal
    TEST_ASSERT_TRUE(same("0.2.0", "0.2.0") == Install::No);
    TEST_ASSERT_TRUE(same("0.2.0", "v0.2.1") == Install::Yes);    // newer
    TEST_ASSERT_TRUE(same("0.2.0", "v0.10.0") == Install::Yes);
    TEST_ASSERT_TRUE(same("0.2.0", "v1.0.0") == Install::Yes);
    // Its own update never waits for the log queue: the new image pushes it.
    TEST_ASSERT_TRUE(same("0.2.0", "v0.2.1", false, false) == Install::Yes);
    // No version to compare: nothing.
    TEST_ASSERT_TRUE(same("0.2.0", "") == Install::No);
    TEST_ASSERT_TRUE(same("0.2.0", nullptr) == Install::No);
    TEST_ASSERT_TRUE(same("0.2.0", "nightly") == Install::No);
}

static void test_another_prefix_installs_whatever_the_number_once_the_log_queue_is_empty()
{
    // MegaOpen's numbers are its own: lower, equal, higher all move.
    TEST_ASSERT_TRUE(move("v0.1.0", false, true) == Install::Yes);
    TEST_ASSERT_TRUE(move("v0.3.0", false, true) == Install::Yes);
    TEST_ASSERT_TRUE(move("v1.12.0", false, true) == Install::Yes);
    // Chunks still to send: it waits, and goes when they are gone.
    TEST_ASSERT_TRUE(move("v1.12.0", false, false) == Install::WaitLogs);
    TEST_ASSERT_TRUE(move("v1.12.0", false, true) == Install::Yes);
    TEST_ASSERT_TRUE(move("nightly", false, true) == Install::No);
    TEST_ASSERT_TRUE(move("", false, true) == Install::No);
    TEST_ASSERT_TRUE(OtaLogic::shouldInstall("canbridge", "0.3.0", "", "v1.0.0", false, true) == Install::No);
    TEST_ASSERT_TRUE(OtaLogic::shouldInstall("canbridge", "0.3.0", nullptr, "v1.0.0", false, true) == Install::No);
}

static void test_release_key_names_repo_and_tag()
{
    char k[OtaLogic::KEY_MAX];
    TEST_ASSERT_TRUE(OtaLogic::releaseKey(k, sizeof(k), "Barbedx/MegaOpen", "v1.12.0"));
    TEST_ASSERT_EQUAL_STRING("Barbedx/MegaOpen@v1.12.0", k);
    // The longest repo and tag the settings and a release can hold.
    const std::string repo = "o/" + std::string(98, 'n');
    TEST_ASSERT_TRUE(OtaLogic::releaseKey(k, sizeof(k), repo.c_str(), "v65535.65535.65535-rc99"));
    char small[12];
    TEST_ASSERT_FALSE(OtaLogic::releaseKey(small, sizeof(small), "Barbedx/MegaOpen", "v1.12.0"));
    TEST_ASSERT_EQUAL_STRING("", small);
    TEST_ASSERT_FALSE(OtaLogic::releaseKey(k, sizeof(k), "", "v1.0.0"));
    TEST_ASSERT_FALSE(OtaLogic::releaseKey(k, sizeof(k), "a/b", ""));
    TEST_ASSERT_FALSE(OtaLogic::releaseKey(k, sizeof(k), nullptr, nullptr));
}

static void test_a_release_marked_bad_is_skipped_but_a_later_tag_is_not()
{
    const char* bad = "Barbedx/CanBridge@v0.2.1";
    TEST_ASSERT_TRUE(OtaLogic::isBad(bad, "Barbedx/CanBridge", "v0.2.1"));
    TEST_ASSERT_FALSE(OtaLogic::isBad(bad, "Barbedx/CanBridge", "v0.2.2"));    // the fix
    TEST_ASSERT_FALSE(OtaLogic::isBad(bad, "Barbedx/CanBridge", "v0.2.10"));   // not a prefix match
    TEST_ASSERT_FALSE(OtaLogic::isBad(bad, "Barbedx/CanBridge", "v0.2"));
    TEST_ASSERT_FALSE(OtaLogic::isBad(bad, "Barbedx/MegaOpen", "v0.2.1"));     // another repo's v0.2.1
    TEST_ASSERT_FALSE(OtaLogic::isBad("", "Barbedx/CanBridge", "v0.2.1"));     // nothing remembered
    TEST_ASSERT_FALSE(OtaLogic::isBad(nullptr, "Barbedx/CanBridge", "v0.2.1"));
    TEST_ASSERT_FALSE(OtaLogic::isBad("@", "", ""));

    // Its own update: the bad one is skipped, the next tag installs.
    TEST_ASSERT_TRUE(same("0.2.0", "v0.2.1", OtaLogic::isBad(bad, "Barbedx/CanBridge", "v0.2.1")) == Install::Bad);
    TEST_ASSERT_TRUE(same("0.2.0", "v0.2.2", OtaLogic::isBad(bad, "Barbedx/CanBridge", "v0.2.2")) == Install::Yes);
    // A bad mark on a release that is not newer anyway says nothing.
    TEST_ASSERT_TRUE(same("0.2.1", "v0.2.1", true) == Install::No);

    // The move: a MegaOpen that came back is not installed in a loop, with
    // or without logs waiting; MegaOpen's next release is tried.
    const char* badMo = "Barbedx/MegaOpen@v1.12.0";
    TEST_ASSERT_TRUE(move("v1.12.0", OtaLogic::isBad(badMo, "Barbedx/MegaOpen", "v1.12.0"), true) == Install::Bad);
    TEST_ASSERT_TRUE(move("v1.12.0", OtaLogic::isBad(badMo, "Barbedx/MegaOpen", "v1.12.0"), false) == Install::Bad);
    TEST_ASSERT_TRUE(move("v1.12.1", OtaLogic::isBad(badMo, "Barbedx/MegaOpen", "v1.12.1"), true) == Install::Yes);
    // ...and the board's own updates go on meanwhile.
    TEST_ASSERT_TRUE(same("0.3.0", "v0.3.1", OtaLogic::isBad(badMo, "Barbedx/CanBridge", "v0.3.1")) == Install::Yes);
}

// ---- the boot after an update -------------------------------------------------------

static void test_boot_state()
{
    // hasRecord, runningPending, otherFailed
    TEST_ASSERT_TRUE(OtaLogic::bootState(false, false, false) == Boot::Normal);
    // A slot that failed long ago (a hand upload) with no record: not news.
    TEST_ASSERT_TRUE(OtaLogic::bootState(false, false, true) == Boot::Normal);
    // The update itself, first boot; a hand upload has no record and is on trial too.
    TEST_ASSERT_TRUE(OtaLogic::bootState(true, true, false) == Boot::Trial);
    TEST_ASSERT_TRUE(OtaLogic::bootState(false, true, false) == Boot::Trial);
    TEST_ASSERT_TRUE(OtaLogic::bootState(true, true, true) == Boot::Trial);
    // The old image again, the new slot marked failed: the release is bad.
    TEST_ASSERT_TRUE(OtaLogic::bootState(true, false, true) == Boot::RolledBack);
    // A record with no failed slot (the update confirmed and reset before it
    // cleared the record; power lost before the first trial boot): no verdict.
    TEST_ASSERT_TRUE(OtaLogic::bootState(true, false, false) == Boot::Stale);
}

using Act = OtaLogic::Trial::Act;
static constexpr uint32_t C = 60000;    // Ota::TRIAL_OK_MS
static constexpr uint32_t T = 180000;

// Every 20 ms from `from` to `to` (inclusive), all alive or all not: the
// first verdict, and when it came (0 = none).
static Act run(OtaLogic::Trial& v, uint32_t from, uint32_t to, bool alive, uint32_t* at = nullptr)
{
    for (uint32_t t = from; t <= to; t += 20) {
        const Act a = v.tick(t, alive);
        if (a != Act::None) { if (at) *at = t; return a; }
    }
    if (at) *at = 0;
    return Act::None;
}

static void test_an_image_that_is_not_on_trial_gets_no_verdict()
{
    OtaLogic::Trial v;
    v.begin(false, C, T);
    TEST_ASSERT_FALSE(v.onTrial());
    TEST_ASSERT_TRUE(run(v, 0, T + 60000, true) == Act::None);
    TEST_ASSERT_TRUE(run(v, T + 60020, 2 * T, false) == Act::None);
    OtaLogic::Trial never;   // begin() not called
    TEST_ASSERT_FALSE(never.onTrial());
    TEST_ASSERT_TRUE(run(never, 0, 2 * T, false) == Act::None);
}

static void test_confirmed_after_confirm_ms_alive()
{
    OtaLogic::Trial v;
    v.begin(true, C, T);
    TEST_ASSERT_TRUE(v.onTrial());
    uint32_t at = 0;
    TEST_ASSERT_TRUE(run(v, 1000, T, true, &at) == Act::Confirm);
    TEST_ASSERT_EQUAL_UINT32(1000 + C, at);
    TEST_ASSERT_FALSE(v.onTrial());
}

static void test_alive_from_boot_counts_from_the_first_sample()
{
    OtaLogic::Trial v;
    v.begin(true, C, T);
    uint32_t at = 0;
    TEST_ASSERT_TRUE(run(v, 0, T, true, &at) == Act::Confirm);
    // The first sample at t=0 starts the count; it does not confirm at once.
    TEST_ASSERT_EQUAL_UINT32(C, at);
}

static void test_a_break_starts_the_count_again()
{
    OtaLogic::Trial v;
    v.begin(true, C, T);
    TEST_ASSERT_TRUE(run(v, 1000, 50000, true) == Act::None);
    TEST_ASSERT_TRUE(v.tick(50020, false) == Act::None);
    uint32_t at = 0;
    TEST_ASSERT_TRUE(run(v, 50040, T, true, &at) == Act::Confirm);
    TEST_ASSERT_EQUAL_UINT32(50040 + C, at);
}

static void test_reverted_after_trial_ms_without_confirmation()
{
    OtaLogic::Trial v;
    v.begin(true, C, T);
    uint32_t at = 0;
    TEST_ASSERT_TRUE(run(v, 0, T + 1000, false, &at) == Act::Revert);
    TEST_ASSERT_EQUAL_UINT32(T + 20, at);
    TEST_ASSERT_FALSE(v.onTrial());
}

static void test_alive_too_late_is_still_reverted()
{
    OtaLogic::Trial v;
    v.begin(true, C, T);
    TEST_ASSERT_TRUE(run(v, 0, T - C + 20000, false) == Act::None);
    uint32_t at = 0;
    // Alive for less than the confirm time when the trial runs out.
    TEST_ASSERT_TRUE(run(v, T - C + 20020, T + 1000, true, &at) == Act::Revert);
    TEST_ASSERT_EQUAL_UINT32(T + 20, at);
}

static void test_one_verdict_per_boot()
{
    OtaLogic::Trial v;
    v.begin(true, C, T);
    TEST_ASSERT_TRUE(run(v, 0, T, true) == Act::Confirm);
    TEST_ASSERT_TRUE(run(v, T, 2 * T, false) == Act::None);

    OtaLogic::Trial w;
    w.begin(true, C, T);
    TEST_ASSERT_TRUE(run(w, 0, T + 20, false) == Act::Revert);
    TEST_ASSERT_TRUE(run(w, T + 40, 2 * T, true) == Act::None);
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_parse_accepts_the_tag_and_the_bare_version);
    RUN_TEST(test_parse_rejects_what_is_not_a_version);
    RUN_TEST(test_compare_orders_numbers_not_text);
    RUN_TEST(test_an_rc_is_below_its_final_and_above_the_previous);
    RUN_TEST(test_newer_takes_tags_with_or_without_v);
    RUN_TEST(test_pick_takes_this_envs_app_image_not_factory_not_another_env);
    RUN_TEST(test_pick_takes_the_prefix_it_is_given);
    RUN_TEST(test_pick_reads_any_key_order_and_whitespace);
    RUN_TEST(test_pick_refuses_a_prerelease_a_draft_and_a_bad_tag);
    RUN_TEST(test_pick_wants_the_sums_file);
    RUN_TEST(test_pick_refuses_text_that_is_not_a_whole_release);
    RUN_TEST(test_pick_never_matches_a_name_or_url_that_was_cut);
    RUN_TEST(test_sum_for_finds_the_exact_name_in_both_forms);
    RUN_TEST(test_sum_for_does_not_match_a_prefix_or_a_missing_name);
    RUN_TEST(test_trusted_url_takes_githubs_https_hosts_only);
    RUN_TEST(test_trusted_url_refuses_plain_http_lookalikes_and_tricks);
    RUN_TEST(test_asset_prefix_is_lowercase_digits_and_dashes);
    RUN_TEST(test_manifest_is_read_whatever_the_spacing_and_order);
    RUN_TEST(test_manifest_refuses_junk_whole);
    RUN_TEST(test_source_is_manifest_then_nvs_then_default);
    RUN_TEST(test_same_prefix_installs_only_a_newer_release);
    RUN_TEST(test_another_prefix_installs_whatever_the_number_once_the_log_queue_is_empty);
    RUN_TEST(test_release_key_names_repo_and_tag);
    RUN_TEST(test_a_release_marked_bad_is_skipped_but_a_later_tag_is_not);
    RUN_TEST(test_boot_state);
    RUN_TEST(test_an_image_that_is_not_on_trial_gets_no_verdict);
    RUN_TEST(test_confirmed_after_confirm_ms_alive);
    RUN_TEST(test_alive_from_boot_counts_from_the_first_sample);
    RUN_TEST(test_a_break_starts_the_count_again);
    RUN_TEST(test_reverted_after_trial_ms_without_confirmation);
    RUN_TEST(test_alive_too_late_is_still_reverted);
    RUN_TEST(test_one_verdict_per_boot);
    return UNITY_END();
}
