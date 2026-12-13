#pragma once
#include <stdint.h>
#include <driver/twai.h>
#include "../core/Frame.h"

// CAN2: the ESP32-S3's own TWAI controller through the IDF driver. Accept-all
// filter, queue lengths from Conf, no alerts (status is polled).
//
// install()/uninstall() and receive() belong to ONE task (br_twai): the driver
// must not be uninstalled under a task blocked in twai_receive(). send() may
// come from another task as long as that task never calls it across an
// uninstall (Bridge.cpp: br_mcp transmits only between "applied" and its own
// next command).
//
// Never transmits anything but what send() is given: no self-reception
// request, no single-shot.
namespace Twai
{
    // Installs and starts the driver on the calling task's core (its ISR
    // lands there). bps: 500000, 250000, 125000 or 1000000, else
    // ESP_ERR_INVALID_ARG. Returns ESP_OK or the driver's error; on an error
    // nothing is left installed.
    // Listen-only is made error-passive (REC reads 128): on the S3 an
    // error-active listener would still put error flags on the bus.
    esp_err_t install(uint32_t bps, bool listenOnly);
    // false = the driver refused (it is still installed): try again later.
    bool uninstall();

    // ESP_OK, ESP_ERR_TIMEOUT (nothing in waitMs) or ESP_ERR_INVALID_STATE
    // (not installed).
    esp_err_t receive(CanFrame& f, uint32_t waitMs);
    // false = the TX queue is full, or the controller is stopped, bus-off or
    // listening. Never blocks.
    bool send(const CanFrame& f);

    // Drops what waits in the TX queue (not the frame already in the
    // controller). Same caller rule as send().
    void clearTx();

    bool status(twai_status_info_t& s);
    // After bus-off: recover() starts the 129 x 11 recessive bits wait, the
    // controller then reports STOPPED and wants resume().
    void recover();
    void resume();
}
