#pragma once
#include <stdint.h>

// WiFi, the settings page and the push to GitHub. All of it on core 0, below
// the bridge; none of it can hold a bridge task.
//
// WiFi: STA on the saved network, reconnecting for ever. With no network
// saved, or none joined 30 s after boot, the board also opens its own AP
// "CanBridge-XXXX" (password "canbridge", http://192.168.4.1).
// mDNS in STA: "megaopen.local", MegaOpen's own name, so the address does not
// change when the board moves to MegaOpen (the owner's decision, 2026-12-13).
//
// Web (core WebServer, port 80): "/" one page (status, WiFi, repo + token,
// bit rate, mode, update source, reboot, firmware upload); GET /api/status
// (JSON); POST /api/wifi, /api/push, /api/rate, /api/ota (repo, asset, auto,
// check, install), /api/reboot; POST /update (a .bin by hand, the core's Update).
// POST /api/mode: mode=listen is taken at once; mode=bridge (the board will
// ACK and re-send on both ports) is refused without confirm=1. Either stores
// the mode and restarts the board.
// The token is never sent back.
//
// Push (GhPush): takes chunks from LogStore, one PUT to the GitHub contents
// API per chunk (https://api.github.com/repos/<repo>/contents/<dev>/boot-N/SEQ.candump),
// TLS against net/GhRoots.h, exactly as MegaOpen's LogPush::put(). The answer
// is judged by ChunkPolicy::afterPut(). The same task calls Ota::poll()
// between PUTs, so only one TLS session exists at a time.
namespace Net
{
    // setup(), last. Starts the "net" task (WiFi + web) and the "push" task.
    void begin(const char* dev);
    bool wifiUp();
    // For the update trial (Ota::tick): the way the NEXT update would come was
    // seen working this boot. WiFi joined and the push task reached
    // Ota::poll(); or, with no network to join, the AP is the way in (none
    // saved, or a client is on it: the hand upload in the car).
    bool updatePathSeen();

    struct PushStatus {
        uint8_t  state = 0;          // 0 off (no repo/token), 1 idle, 2 sending, 3 backing off, 4 stopped
        int      lastHttp = 0;       // the last PUT's status, -1 = no answer
        uint32_t sent = 0;           // chunks pushed this boot
        uint32_t sentBytes = 0;
        uint32_t failed = 0;
        uint32_t backoffMs = 0;
    };
    PushStatus pushStatus();
}
