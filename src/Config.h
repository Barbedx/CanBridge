#pragma once
#include <stdint.h>
#include <stddef.h>

// Every pin and every size in one place. Pins are the T-2CAN's own (vendor
// schematic; the same numbers as MegaOpen's src/board/BoardProfile.h).
//
// NAMING, fixed for the whole project:
//   CAN1 = the terminal silk-labelled "A" (by the antenna): MCP2518FD on SPI.
//   CAN2 = the terminal silk-labelled "B": the ESP32-S3's own TWAI.
// In logs the interface token is the port the frame was HEARD on:
//   "can1" = heard on CAN1, forwarded CAN1->CAN2;  "can2" = the reverse.
namespace Conf
{
    // --- CAN2: TWAI ----------------------------------------------------------
    inline constexpr int PIN_TWAI_RX = 6;
    inline constexpr int PIN_TWAI_TX = 7;
    // --- CAN1: MCP2518FD, 40 MHz crystal -------------------------------------
    inline constexpr int PIN_MCP_SCK  = 12;
    inline constexpr int PIN_MCP_MOSI = 11;
    inline constexpr int PIN_MCP_MISO = 13;
    inline constexpr int PIN_MCP_CS   = 10;
    inline constexpr int PIN_MCP_INT  = 8;

    // --- queues: a 500k bus carries at most ~4200 frames/s --------------------
    inline constexpr uint32_t TWAI_RXQ    = 256;   // IDF driver RX queue
    inline constexpr uint32_t TWAI_TXQ    = 128;   // IDF driver TX queue
    inline constexpr uint16_t MCP_DRV_RXQ = 256;   // ACAN2517FD driver RX ring
    inline constexpr uint16_t MCP_DRV_TXQ = 128;   // ACAN2517FD driver TX ring
    inline constexpr uint8_t  MCP_CHIP_RX = 32;    // chip FIFO, 8-byte payload
    inline constexpr uint8_t  MCP_CHIP_TX = 32;    // RX+TX must fit the chip's 2048 B
    inline constexpr size_t   HANDOFF_Q   = 256;   // CAN2->CAN1, TWAI task -> MCP task
    inline constexpr size_t   LOG_RING    = 16384; // LogRec per direction (PSRAM)

    // --- tasks ----------------------------------------------------------------
    // Core 1 is the bridge's alone; everything else (WiFi, TLS, flash, web) is
    // on core 0 and below it in priority.
    inline constexpr int BRIDGE_CORE = 1;
    inline constexpr int BRIDGE_PRIO = 20;
    inline constexpr int WDT_S       = 3;     // task watchdog on the bridge tasks: panic, reboot

    inline constexpr uint32_t DEFAULT_BPS = 500000;
}
