#pragma once
#include <stdint.h>
#include "../core/Frame.h"

// The settings in NVS. Written from the web page and the serial console; never
// from a bridge task (an NVS write is a flash write).
//
// WHAT MEGAOPEN WILL READ IS STORED WHERE MEGAOPEN READS IT, so that after the
// OTA move to MegaOpen (net/Ota.h) the board joins the same WiFi and pushes to
// the same repo with no cable and no typing:
//   namespace "megaopen": "ssid", "pass"          (MegaOpen cfg/Config.cpp)
//                         "mdns" is left alone: MegaOpen's default is "megaopen"
//   namespace "logpush":  "tok", "repo"           (MegaOpen net/LogPush.cpp)
//   namespace "sys":      "boots"                 (MegaOpen app/BootLog.cpp)
// Only those keys are touched in those namespaces, with MegaOpen's types.
// Everything that is CanBridge's own lives in namespace "canbridge".
struct Settings {
    char     ssid[33]   = "";    // megaopen/ssid
    char     pass[65]   = "";    // megaopen/pass
    char     repo[101]  = "";    // logpush/repo: "owner/name"; none stored = Barbedx/megaopen-logs
    char     token[256] = "";    // logpush/tok: fine-grained token, contents: write on that repo
    uint32_t rate = 0;           // canbridge/rate: hand-set bit rate, 0 = auto
    uint32_t savedRate = 0;      // canbridge/savedRate: the last rate the search locked
    uint8_t  mode = 0;           // canbridge/mode: Mode (core/Frame.h); absent or not 1 = Listen
    uint32_t boots = 0;          // sys/boots: this boot's number (incremented in begin())
};

namespace Cfg
{
    void     begin();                 // loads, increments and stores `boots`
    Settings get();                   // a copy; any task
    void     setWifi(const char* ssid, const char* pass);
    bool     setRepo(const char* repo);     // false: fails ChunkPolicy::repoOk ("" clears)
    bool     setToken(const char* token);   // false: fails ChunkPolicy::tokenOk ("" clears)
    void     setRate(uint32_t bps);
    void     setSavedRate(uint32_t bps);
    // Stored only: the mode is fixed for a boot, the caller restarts the board.
    void     setMode(Mode m);
    // Bumped by every set*: the push task re-reads the settings when it changes.
    uint32_t generation();
}
