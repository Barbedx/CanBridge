#pragma once
#include <stddef.h>
#include <stdint.h>

// Every decision of the automatic update (net/Ota.h) that needs no network
// and no flash, so the host tests pin each one: which source is in effect,
// whether its latest release is installed, and what the boot after an update
// means. net/Ota.cpp does the I/O and asks here.
namespace OtaLogic
{
    constexpr size_t REPO_MAX  = 101;   // "owner/name" + NUL, as Settings::repo
    constexpr size_t ASSET_MAX = 32;    // the asset prefix + NUL
    constexpr size_t KEY_MAX   = REPO_MAX + 24;   // "<repo>@<tag>"

    // `latest` (a release tag, "v1.2.3" or "1.2.3") is above `running` (the
    // image's own version). A `latest` that is no version: false. A `running`
    // that is no version: true, so a mis-stamped build can still be replaced.
    bool newer(const char* latest, const char* running);

    // An asset prefix: 1..31 of [a-z0-9-].
    bool assetOk(const char* s);

    // ---- the source --------------------------------------------------------
    struct Source {
        char repo[REPO_MAX]   = "";
        char asset[ASSET_MAX] = "";
        bool fromManifest = false;
    };
    // <log repo>/<dev>/ota.json: {"repo":"owner/name","asset":"prefix"}.
    // One flat JSON object; whitespace, a UTF-8 BOM and the key order are
    // free; other keys with string values are ignored (a "note"). Both keys
    // are required, each once, repo by ChunkPolicy::repoOk and asset by
    // assetOk. Anything else is refused whole: a half-read manifest must not
    // retarget a board.
    bool parseManifest(const char* text, size_t len, Source& out);

    // The manifest wins whole; else each NVS value that is set and valid;
    // else the build's default. manifest: nullptr = none.
    Source resolve(const Source* manifest, const char* nvsRepo, const char* nvsAsset,
                   const char* defRepo, const char* defAsset);

    // ---- the release -------------------------------------------------------
    // "<repo>@<tag>": how a release is named in NVS (otaTrial, otaBad).
    // false: it does not fit `n` (out is "").
    bool releaseKey(char* out, size_t n, const char* repo, const char* tag);
    // `bad` is NVS otaBad: the one release that failed its trial or its hash.
    bool isBad(const char* bad, const char* repo, const char* tag);

    enum class Install : uint8_t {
        No,         // nothing to do: not newer, or nothing known
        Yes,
        WaitLogs,   // the move to another firmware, held until the log queue is empty
        Bad,        // this release is the one in otaBad
    };
    // Same prefix as the running image: when `latestTag` is newer than
    // `runVer`. Another prefix (the move to MegaOpen): the latest release
    // whatever its number, once the log queue is empty; "once" is the other
    // firmware's doing (it is then the one running), or `bad`'s if it came back.
    Install shouldInstall(const char* runPrefix, const char* runVer, const char* srcPrefix,
                          const char* latestTag, bool bad, bool logQueueEmpty);

    // ---- the boot after an update ------------------------------------------
    enum class Boot : uint8_t {
        Normal,       // no update in flight
        Trial,        // this image is the update, not confirmed yet
        RolledBack,   // the update did not confirm; this is the image before it
        Stale,        // a trial record with nothing behind it: forget it
    };
    // hasRecord: NVS otaTrial is set. runningPending: this image's OTA state
    // is PENDING_VERIFY. otherFailed: the other slot's state is INVALID or
    // ABORTED (the bootloader's mark on an image that was reset or reverted
    // before it confirmed).
    Boot bootState(bool hasRecord, bool runningPending, bool otherFailed);

    // The trial's verdict (MegaOpen's OtaVerdict): confirmed once `alive` has
    // held for confirmMs without a break; reverted when that has not happened
    // trialMs after boot. An image not on trial never gets a verdict.
    class Trial {
    public:
        enum class Act : uint8_t { None, Confirm, Revert };
        void begin(bool pending, uint32_t confirmMs, uint32_t trialMs)
        {
            _trial = pending; _done = false; _alive = false;
            _confirmMs = confirmMs; _trialMs = trialMs;
        }
        // Every pass, nowMs since boot. At most one Confirm or Revert per boot.
        Act  tick(uint32_t nowMs, bool alive);
        bool onTrial() const { return _trial && !_done; }

    private:
        bool     _trial = false, _done = false;
        bool     _alive = false;       // alive at the last sample, since _aliveSince
        uint32_t _aliveSince = 0;
        uint32_t _confirmMs = 0, _trialMs = 0;
    };
}
