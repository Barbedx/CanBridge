#pragma once
#include <stdint.h>

// Updates from GitHub Releases with no button, and the way over to MegaOpen.
// The mechanism is MegaOpen's (src/net/GhOta.*, GhRelease.*, app/OtaTrial.*,
// app/OtaVerdict.*): read /releases/latest, download <asset>-<env>-<ver>.bin
// into the other app slot, check its SHA-256 against the release's SHA256SUMS,
// boot it ON TRIAL, and go back to the old slot if the new image never
// confirms itself. The partition table is MegaOpen's own file, so either
// firmware fits either slot.
//
// AUTOMATIC. Once WiFi is up the push task calls poll(); it checks soon after
// boot and then every CHECK_MS, and installs at once when the source has an
// image this board is not running. Nothing waits for a quiet bus (the owner's
// decision, 2026-12-13: a break of the multimedia bus is harmless); the bridge
// stops forwarding for the download's flash writes and the reboot.
//
// THE SOURCE is a (repo, asset prefix) pair:
//   default       CB_OTA_REPO / "canbridge" (build flags)
//   NVS           canbridge/otaRepo, otaAsset (web page, console)
//   the manifest  <log repo>/<dev>/ota.json, read with the log token:
//                   {"repo":"Barbedx/MegaOpen","asset":"megaopen"}
//                 It wins over NVS, so the owner can retarget a board in the
//                 car by committing one file from a phone.
// Same asset prefix as the running firmware: install when the release's
// version is NEWER. A different prefix (the move to MegaOpen): install the
// latest release once, after the log queue is empty (LogStore has nothing to
// send), because the other firmware will not push what is left in /q.
//
// NOT A BRICK. The image that just booted on trial confirms itself after
// TRIAL_OK_MS of running with the bridge tasks alive and the way the next
// update would come seen working (Net::updatePathSeen(): an image that cannot
// reach GitHub must not become permanent); a crash or hang before that, or
// 3 x TRIAL_OK_MS without it, and the next boot is the old slot. A release that failed its trial (or
// its hash) is remembered in NVS (canbridge/otaBad = "<repo>@<tag>") and not
// tried again.
namespace Ota
{
    constexpr uint32_t FIRST_CHECK_MS = 30000;      // after WiFi comes up
    constexpr uint32_t CHECK_MS       = 15 * 60000; // then this often
    constexpr uint32_t TRIAL_OK_MS    = 60000;

    // setup(), right after Bridge::begin(): the trial's bookkeeping (which slot,
    // pending or not, was the last boot a rollback).
    void begin(const char* dev);

    // loop(), once a second: confirms a trial image once it has earned it.
    // bridgeAlive: the bridge is up AND Net::updatePathSeen().
    void tick(uint32_t nowMs, bool bridgeAlive);

    // The push task, when WiFi is up and no PUT is in flight. Returns at once
    // when nothing is due. May block for a whole download; on success it calls
    // LogStore::flushToFlash() and reboots, so it does not return.
    void poll(uint32_t nowMs);

    // Any task: check at the next poll() (web button, console `ota check`).
    void checkNow();
    // Automatic installs on/off (NVS canbridge/otaAuto, default on). Off: the
    // check still runs and status() shows what is available; `ota install` or
    // the web button installs it.
    void setAuto(bool on);
    void installNow();
    // "" for either = back to the default.
    bool setSource(const char* repo, const char* asset);

    struct Status {
        uint8_t  state = 0;          // 0 idle, 1 checking, 2 downloading, 3 rebooting, 4 error
        bool     autoOn = true;
        bool     trial = false;      // this boot is an unconfirmed new image
        bool     rolledBack = false; // the last update did not confirm; this is the old image
        char     repo[101]  = "";    // the source in effect
        char     asset[32]  = "";
        bool     fromManifest = false;
        char     latest[24] = "";    // the source's latest version, "" = not checked yet
        bool     available = false;  // latest is installable
        uint8_t  progress = 0;       // download, percent
        char     error[48]  = "";    // the last failure, in words
        uint32_t checks = 0;
    };
    Status status();
}
