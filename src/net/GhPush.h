#pragma once
#include "Net.h"

// Internal to net/: the "push" task. One chunk from LogStore = one PUT to the
// GitHub contents API (MegaOpen's LogPush::put()). Between PUTs the same task
// runs Ota::poll(), so only one TLS session exists at a time.
namespace GhPush
{
    void begin(const char* dev);
    Net::PushStatus status();
    // WiFi was up and the task got as far as Ota::poll(), once this boot.
    bool reachedOta();
}
