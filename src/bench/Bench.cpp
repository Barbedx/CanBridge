#if defined(CB_BENCH) && CB_BENCH
#include "Bench.h"
#include <Arduino.h>
#include <string.h>
#include <esp_timer.h>
#include "../bus/Mcp2518Port.h"
#include "../bus/TwaiPort.h"

// !!! THIS FILE ORIGINATES CAN FRAMES. DESK ONLY. NEVER FIT IT TO THE CAR. !!!
// CAN1 and CAN2 wired H-H, L-L, nothing else on the wire (each port has its
// own 120 R, so the pair is a correctly terminated bus). See Bench.h.

namespace
{
    constexpr uint32_t BPS      = 500000;
    constexpr uint32_t N        = 10000;
    constexpr uint32_t PACED_US = 1000;        // 1000 frames/s
    // Distinct ids per direction: a frame seen with the other id is not ours.
    constexpr uint32_t ID_1TO2  = 0x123, ID_2TO1 = 0x124;
    // After the last frame is queued: how long a straggler is waited for.
    constexpr int64_t  TAIL_US  = 200000;
    // Nothing accepted for this long: no wire, no ACK. Give up the run.
    constexpr int64_t  STALL_US = 2000000;

    // Latency histogram for p99: 10 us bins up to 20 ms, the last is "above".
    constexpr uint32_t BIN_US = 10, BINS = 2000;
    uint16_t s_hist[BINS];

    bool s_mcpUp = false, s_twaiUp = false;

    struct Result {
        uint32_t sent = 0, rcvd = 0, ooo = 0, foreign = 0;
        uint32_t minUs = 0xFFFFFFFFu, maxUs = 0;
        uint64_t sumUs = 0;
        bool     stalled = false;
    };

    bool tx(bool from1, const CanFrame& f) { return from1 ? Mcp::send(f) : Twai::send(f); }

    bool rx(bool from1, CanFrame& f)
    {
        // The MCP is polled either way: as the sender its TX completion
        // needs the service too.
        Mcp::service();
        return from1 ? Twai::receive(f, 0) == ESP_OK : Mcp::receive(f);
    }

    // The payload carries the sequence number and the low 32 bits of the
    // send time, so the receiver needs no table.
    Result run(bool from1, uint32_t gapUs)
    {
        Result r;
        memset(s_hist, 0, sizeof s_hist);
        const uint32_t id = from1 ? ID_1TO2 : ID_2TO1;
        uint32_t next = 0;                       // the sequence number expected next
        int64_t  dueUs = esp_timer_get_time();
        int64_t  lastOkUs = dueUs;

        for (;;) {
            int64_t now = esp_timer_get_time();
            if (r.sent < N && now >= dueUs) {
                CanFrame f;
                f.id = id;
                f.dlc = 8;
                const uint32_t seq = r.sent;
                const uint32_t t0 = (uint32_t)esp_timer_get_time();   // just before the TX call
                memcpy(f.data, &seq, 4);
                memcpy(f.data + 4, &t0, 4);
                if (tx(from1, f)) {
                    ++r.sent;
                    lastOkUs = now;
                    dueUs = gapUs ? dueUs + gapUs : now;
                }
                // Refused = queue full: the same sequence number goes again
                // on the next pass (the bench may retry; the bridge never does).
            }

            CanFrame f;
            while (rx(from1, f)) {
                const uint32_t tRx = (uint32_t)esp_timer_get_time();  // the RX dequeue
                if (f.id != id || f.dlc != 8) {
                    ++r.foreign;
                    continue;
                }
                uint32_t seq, t0;
                memcpy(&seq, f.data, 4);
                memcpy(&t0, f.data + 4, 4);
                ++r.rcvd;
                if (seq < next) ++r.ooo;
                else next = seq + 1;
                const uint32_t us = tRx - t0;
                if (us < r.minUs) r.minUs = us;
                if (us > r.maxUs) r.maxUs = us;
                r.sumUs += us;
                const uint32_t bin = us / BIN_US;
                ++s_hist[bin < BINS ? bin : BINS - 1];
            }

            now = esp_timer_get_time();
            if (r.sent >= N && (r.rcvd >= r.sent || now - lastOkUs > TAIL_US)) break;
            if (r.sent < N && now - lastOkUs > STALL_US) {
                r.stalled = true;
                break;
            }
        }
        return r;
    }

    uint32_t p99(const Result& r)
    {
        const uint32_t want = r.rcvd - r.rcvd / 100;
        uint32_t seen = 0;
        for (uint32_t i = 0; i < BINS; ++i) {
            seen += s_hist[i];
            if (seen >= want) return (i + 1) * BIN_US;   // the bin's upper edge
        }
        return BINS * BIN_US;
    }

    void report(const char* name, const Result& r)
    {
        Serial.printf("%s: sent=%lu received=%lu lost=%lu out_of_order=%lu",
                      name, (unsigned long)r.sent, (unsigned long)r.rcvd,
                      (unsigned long)(r.sent > r.rcvd ? r.sent - r.rcvd : 0), (unsigned long)r.ooo);
        if (r.rcvd)
            Serial.printf(" latency_us min=%lu avg=%lu max=%lu p99=%lu",
                          (unsigned long)r.minUs, (unsigned long)(r.sumUs / r.rcvd),
                          (unsigned long)r.maxUs, (unsigned long)p99(r));
        if (r.foreign) Serial.printf(" foreign=%lu", (unsigned long)r.foreign);
        if (r.stalled) Serial.print(" STALLED (no ACK: check the H-H, L-L wires)");
        Serial.println();
    }

    // Leftovers of a stalled run must not be counted by the next one.
    void settle()
    {
        twai_status_info_t st;
        if (Twai::status(st)) {
            if (st.state == TWAI_STATE_BUS_OFF) Twai::recover();
            else if (st.state == TWAI_STATE_STOPPED) Twai::resume();
        }
        twai_clear_transmit_queue();
        const uint32_t until = millis() + 300;
        CanFrame f;
        while ((int32_t)(millis() - until) < 0) {
            Mcp::service();
            while (Mcp::receive(f)) {}
            while (Twai::receive(f, 0) == ESP_OK) {}
            delay(1);
        }
    }

    void bringUp()
    {
        if (!s_mcpUp) {
            const uint32_t err = Mcp::start(BPS, false);
            s_mcpUp = err == 0;
            if (err) Serial.printf("bench: MCP2518FD (CAN1) begin error 0x%lX\n", (unsigned long)err);
        }
        if (!s_twaiUp) {
            const esp_err_t e = Twai::install(BPS, false);
            s_twaiUp = e == ESP_OK;
            if (e != ESP_OK) Serial.printf("bench: TWAI (CAN2) install error 0x%X\n", (unsigned)e);
        }
    }
}

namespace Bench
{
    void setup()
    {
        Serial.begin(115200);
        delay(1500);          // time to open the USB console
        Serial.println();
        Serial.println("CanBridge BENCH: this firmware TRANSMITS. Desk only, never in the car.");
        Serial.println("Wire CAN1 to CAN2: H-H, L-L, nothing else on the wire.");
        Mcp::setNotifyTask(nullptr);      // polled from loop()
        bringUp();
    }

    void loop()
    {
        bringUp();
        if (!s_mcpUp || !s_twaiUp) {
            delay(5000);
            return;
        }
        Serial.printf("--- %lu frames each run, %lu kbit/s ---\n", (unsigned long)N, (unsigned long)(BPS / 1000));
        settle();
        report("can1>can2 burst", run(true, 0));
        settle();
        report("can2>can1 burst", run(false, 0));
        settle();
        report("can1>can2 1000fps", run(true, PACED_US));
        settle();
        report("can2>can1 1000fps", run(false, PACED_US));
        Serial.printf("can1: hw_overrun=%lu rxq_peak=%lu trec=0x%08lX\n",
                      (unsigned long)Mcp::hwOverruns(), (unsigned long)Mcp::rxPeak(), (unsigned long)Mcp::trec());
        twai_status_info_t st;
        if (Twai::status(st))
            Serial.printf("can2: state=%d tec=%lu rec=%lu rx_missed=%lu rx_overrun=%lu bus_errors=%lu\n",
                          (int)st.state, (unsigned long)st.tx_error_counter, (unsigned long)st.rx_error_counter,
                          (unsigned long)st.rx_missed_count, (unsigned long)st.rx_overrun_count,
                          (unsigned long)st.bus_error_count);
        delay(5000);
    }
}

#endif
