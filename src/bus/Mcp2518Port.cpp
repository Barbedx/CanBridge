#include "Mcp2518Port.h"
#include <SPI.h>
#include <ACAN2517FD.h>
#include <string.h>
#include "../Config.h"

static_assert(Mcp::ERR_MODE_TIMEOUT == ACAN2517FD::kRequestedModeTimeOut, "library error bit moved");
// 8-byte payload objects are 16 bytes of chip RAM each (ACAN2517FDSettings::ramUsage).
static_assert((Conf::MCP_CHIP_RX + Conf::MCP_CHIP_TX) * 16 <= 2048, "chip FIFOs exceed the MCP2518FD's 2048 B");
static_assert(Conf::MCP_CHIP_RX >= 1 && Conf::MCP_CHIP_RX <= 32 && Conf::MCP_CHIP_TX >= 1 && Conf::MCP_CHIP_TX <= 32,
              "chip FIFO depth is 1..32");

// Its own SPI host: nothing else is on these pins.
static SPIClass   g_spi(HSPI);
static ACAN2517FD g_can(Conf::PIN_MCP_CS, g_spi, Conf::PIN_MCP_INT);

// The ISR's two words: a flag for the owner's next look, and the task to wake.
static volatile bool         s_intPending = false;
static TaskHandle_t volatile s_notify = nullptr;

static void IRAM_ATTR canIsr()
{
    s_intPending = true;
    TaskHandle_t t = s_notify;
    if (t) {
        BaseType_t woke = pdFALSE;
        vTaskNotifyGiveFromISR(t, &woke);
        if (woke) portYIELD_FROM_ISR();
    }
}

namespace
{
    // MCP2518FD datasheet DS20006027, CiBDIAG0/1 (as in MegaOpen; not yet
    // checked on the chip). Receive side only: bit and ACK errors are a
    // transmitter's, and a listener never transmits.
    //   BDIAG1: DCRCERR 29, DSTUFERR 28, DFORMERR 27, NCRCERR 21, NSTUFERR 20,
    //           NFORMERR 19 (sticky; the reset in stop() clears them)
    //   BDIAG0: DRERRCNT 23:16, NRERRCNT 7:0
    constexpr uint32_t BDIAG1_RX_ERRORS = (1u << 29) | (1u << 28) | (1u << 27) |
                                          (1u << 21) | (1u << 20) | (1u << 19);
    constexpr uint32_t BDIAG0_RX_COUNTS = 0x00FF00FFu;

    bool     s_spiUp = false;
    bool     s_begun = false;
    bool     s_live = false;
    uint32_t s_overruns = 0;
    uint32_t s_peak = 0;
    uint32_t s_restarts = 0;

    void notePeak()
    {
        const uint32_t p = g_can.driverReceiveBufferPeakCount();
        if (p > s_peak) s_peak = p;
    }
}

namespace Mcp
{
    void setNotifyTask(TaskHandle_t t) { s_notify = t; }

    void stop()
    {
        // end() detaches the ISR, resets the chip, deletes the library's task
        // and frees its rings. It masks interrupts on this core for up to
        // ~2 ms while it waits for configuration mode.
        if (s_live) notePeak();
        if (s_begun) g_can.end();
        s_begun = false;
        s_live = false;
    }

    uint32_t start(uint32_t bps, bool listenOnly)
    {
        if (!s_spiUp) {
            g_spi.begin(Conf::PIN_MCP_SCK, Conf::PIN_MCP_MISO, Conf::PIN_MCP_MOSI);
            s_spiUp = true;
        }
        stop();
        ACAN2517FDSettings s(ACAN2517FDSettings::OSC_40MHz, bps, DataBitRateFactor::x1);
        // Classic 2.0B: an FD frame on this bus would be an error, as it is
        // for every other node on it.
        s.mRequestedMode = listenOnly ? ACAN2517FDSettings::ListenOnly : ACAN2517FDSettings::Normal20B;
        s.mDriverReceiveFIFOSize = Conf::MCP_DRV_RXQ;
        s.mDriverTransmitFIFOSize = Conf::MCP_DRV_TXQ;
        s.mControllerTXQSize = 0;
        // 8-byte slots: 32 of the default 64-byte slots would not fit the
        // chip's 2 KB RAM and begin() would fail.
        s.mControllerTransmitFIFOPayload = ACAN2517FDSettings::PAYLOAD_8;
        s.mControllerReceiveFIFOPayload = ACAN2517FDSettings::PAYLOAD_8;
        s.mControllerReceiveFIFOSize = Conf::MCP_CHIP_RX;
        s.mControllerTransmitFIFOSize = Conf::MCP_CHIP_TX;
        // Retransmission stays at the library default (unlimited): a forwarded
        // frame is lost only when the queue behind it overflows.

        ++s_restarts;
        if (s.ramUsage() > 2048) return ACAN2517FD::kControllerRamUsageGreaterThan2048;
        const uint32_t err = g_can.begin(s, canIsr);
        s_begun = true;          // even a failed begin() may have attached and created
        if (err) {
            // A half-started controller (mode timeout) would keep its ISR
            // attached and its task alive with nobody draining: stop it.
            stop();
            return err;
        }
        s_live = true;
        // INT is armed on a FALLING edge only after the chip is on the bus. A
        // frame in between leaves INT low with no edge to come: look now.
        s_intPending = true;
        return 0;
    }

    bool live() { return s_live; }

    void service()
    {
        if (!s_live) return;
        if (!s_intPending && digitalRead(Conf::PIN_MCP_INT) != LOW) return;
        s_intPending = false;
        // Masks interrupts on this core while it drains the chip's RX FIFO
        // into the driver ring and refills the chip's TX FIFO from the other.
        g_can.isr_poll_core();
        // The library's count saturates at 255: take it and clear it.
        const uint8_t o = g_can.hardwareReceiveBufferOverflowCount();
        if (o) {
            s_overruns += o;
            g_can.resetHardwareReceiveBufferOverflowCount();
        }
    }

    bool receive(CanFrame& f)
    {
        if (!s_live) return false;
        CANFDMessage m;
        // receive() touches SPI only to re-enable the RX interrupt after the
        // ring was full.
        while (g_can.receive(m)) {
            // An FD frame can only be seen while listening, and CanFrame
            // cannot carry it.
            if (m.type != CANFDMessage::CAN_DATA && m.type != CANFDMessage::CAN_REMOTE) continue;
            f.id = m.id;
            f.ext = m.ext;
            f.rtr = m.type == CANFDMessage::CAN_REMOTE;
            f.dlc = m.len > 8 ? 8 : m.len;
            // A remote frame has no payload: the library leaves stale bytes.
            const uint8_t n = f.rtr ? 0 : f.dlc;
            for (uint8_t i = 0; i < 8; ++i) f.data[i] = i < n ? m.data[i] : 0;
            return true;
        }
        return false;
    }

    bool send(const CanFrame& f)
    {
        if (!s_live || f.dlc > 8) return false;
        CANFDMessage m;
        m.id = f.id;
        m.ext = f.ext;
        m.type = f.rtr ? CANFDMessage::CAN_REMOTE : CANFDMessage::CAN_DATA;
        m.len = f.dlc;
        if (!f.rtr) memcpy(m.data, f.data, f.dlc);
        return g_can.tryToSend(m);
    }

    uint32_t rxErrors()
    {
        if (!s_live) return 0;
        const uint32_t d0 = g_can.diagInfos(0);
        const uint32_t d1 = g_can.diagInfos(1);
        const uint32_t rec = g_can.errorCounters() & 0xFFu;
        return ((d1 & BDIAG1_RX_ERRORS) ? 1u : 0u) + ((d0 & BDIAG0_RX_COUNTS) ? 1u : 0u) + rec;
    }

    uint32_t trec() { return s_live ? g_can.errorCounters() : 0; }

    uint32_t hwOverruns() { return s_overruns; }

    uint32_t rxPeak()
    {
        if (s_live) notePeak();
        return s_peak;
    }

    uint32_t restarts() { return s_restarts; }
}
