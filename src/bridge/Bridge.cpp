#include "Bridge.h"
#include <Arduino.h>
#include <atomic>
#include <string.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include "../Config.h"
#include "../bus/Mcp2518Port.h"
#include "../bus/TwaiPort.h"
#include "../core/Autobaud.h"
#include "../core/Frame.h"
#include "../core/SpscRing.h"
#include "../log/LogStore.h"

// WHO DOES WHAT
//
// br_mcp owns the MCP2518FD, the rate search, the state and BOTH forwards'
// outcome: it is the single producer of both log rings. A CAN2 frame is
// received and stamped by br_twai, carried through the handoff ring with its
// stamp, and logged by br_mcp once tryToSend() has said whether it went out.
// A frame the handoff ring refuses is only counted by br_twai (an atomic that
// the status carries as d21.dropHandoff): it gets no log line of its own,
// because a push from br_twai would be a second producer on that ring. The
// housekeeping stats line shows the count.
//
// br_twai owns the TWAI driver's install/uninstall, so it is never inside
// twai_receive() on an uninstalled driver. br_mcp tells it what to run as one
// atomic command word (rate, mode, generation); br_twai applies it and answers
// with the word it applied. br_mcp calls twai_transmit() only while its last
// command is the applied one, so never across an uninstall.
//
// MODE LISTEN: the command word always carries the listen bit, br_twai hands
// every frame over even so, and br_mcp runs pumpListen(), which logs and has
// no send in it. pump() and forward() are not reached in that mode.
//
// The only allocations and task creations in these tasks are the drivers' own
// begin/install at boot, on a rate change and on a fault retry.

namespace
{
    // ---- the TWAI command word ------------------------------------------------
    constexpr uint32_t CMD_BPS_MASK  = 0x000FFFFFu;   // 0 = driver uninstalled
    constexpr uint32_t CMD_LISTEN    = 1u << 20;
    constexpr uint32_t CMD_GEN_SHIFT = 21;
    constexpr uint32_t CMD_GEN_MASK  = 0x7FFu;
    static_assert(1000000u <= CMD_BPS_MASK, "the rate fits the command word");

    constexpr uint32_t NO_REQUEST   = 0xFFFFFFFFu;
    constexpr uint32_t ERR_CHECK_MS = 100;    // the search looks at the error registers
    constexpr uint32_t RETRY_MS     = 5000;   // a controller that did not start
    constexpr uint32_t PUBLISH_MS   = 250;
    // The TWAI side answers a command within 100 ms (its longest wait); past
    // this it is stuck and the status says Fault.
    constexpr uint32_t TWAI_ANSWER_MS = 1000;
    // Frames taken from one side before looking at the other.
    constexpr int BATCH = 16;

    struct Handoff {
        int64_t  tUs;
        CanFrame f;
        uint32_t gen;    // the command generation it was heard under
    };
    static_assert((Conf::HANDOFF_Q & (Conf::HANDOFF_Q - 1)) == 0, "HANDOFF_Q is a power of two");
    Handoff           s_handoffBuf[Conf::HANDOFF_Q];
    SpscRing<Handoff> s_handoff;      // br_twai pushes, br_mcp pops

    TaskHandle_t s_mcpTask = nullptr;
    TaskHandle_t s_twaiTask = nullptr;
    // Written before the tasks exist, never after.
    uint32_t     s_manual = 0, s_saved = 0;
    Mode         s_mode = Mode::Listen;

    std::atomic<uint32_t> s_req{NO_REQUEST};    // requestRate() -> br_mcp
    std::atomic<uint32_t> s_cmd{0};             // br_mcp -> br_twai

    // br_twai -> br_mcp.
    struct TwaiShared {
        std::atomic<uint32_t> applied{0};       // the command word in force
        std::atomic<uint32_t> err{0};           // esp_err_t of its install, 0 = ok
        std::atomic<uint32_t> rateFrames{0};    // heard while listening, since install
        std::atomic<uint32_t> rateErrors{0};    // bus errors, since install
        std::atomic<uint32_t> dropHandoff{0};
        std::atomic<uint32_t> hwOverrun{0};
        std::atomic<uint32_t> rxPeak{0};
        std::atomic<uint32_t> state{0}, tec{0}, rec{0};
        std::atomic<uint32_t> busErrors{0}, arbLost{0}, busOffs{0};
    } s_tw;

    portMUX_TYPE   s_mux = portMUX_INITIALIZER_UNLOCKED;
    Bridge::Status s_status;

    // ---- br_twai ----------------------------------------------------------------

    void twaiTask(void*)
    {
        esp_task_wdt_add(nullptr);
        uint32_t applied = 0, gen = 0;
        bool     up = false, listen = false;
        uint32_t rateFrames = 0, dropHandoff = 0, busOffs = 0, rxPeak = 0;
        // The driver's counters restart at every install: the sums so far.
        uint32_t baseOverrun = 0, baseBusErr = 0, baseArb = 0;
        twai_status_info_t st;
        memset(&st, 0, sizeof st);

        for (;;) {
            esp_task_wdt_reset();

            const uint32_t cmd = s_cmd.load(std::memory_order_acquire);
            if (cmd != applied) {
                if (up) {
                    if (!Twai::uninstall()) {
                        vTaskDelay(pdMS_TO_TICKS(10));
                        continue;
                    }
                    up = false;
                    baseOverrun += st.rx_missed_count + st.rx_overrun_count;
                    baseBusErr += st.bus_error_count;
                    baseArb += st.arb_lost_count;
                    memset(&st, 0, sizeof st);
                }
                const uint32_t bps = cmd & CMD_BPS_MASK;
                listen = (cmd & CMD_LISTEN) != 0;
                gen = cmd >> CMD_GEN_SHIFT;
                esp_err_t e = ESP_OK;
                if (bps) {
                    e = Twai::install(bps, listen);
                    up = e == ESP_OK;
                }
                rateFrames = 0;
                s_tw.rateFrames.store(0, std::memory_order_relaxed);
                s_tw.rateErrors.store(0, std::memory_order_relaxed);
                s_tw.err.store((uint32_t)e, std::memory_order_relaxed);
                applied = cmd;
                s_tw.applied.store(cmd, std::memory_order_release);
                xTaskNotifyGive(s_mcpTask);
                continue;
            }
            if (!up) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }

            CanFrame f;
            esp_err_t e = Twai::receive(f, 100);
            const esp_err_t first = e;
            uint32_t n = 0;
            bool pushed = false;
            while (e == ESP_OK) {
                const int64_t t = esp_timer_get_time();
                if (listen) ++rateFrames;                  // what the search counts
                // Searching in bridge mode: heard, not forwarded, not logged.
                // In listen mode the handoff is the way to the log.
                if (!listen || s_mode == Mode::Listen) {
                    if (s_handoff.push(Handoff{t, f, gen})) pushed = true;
                    else ++dropHandoff;
                }
                // Bounded, so the watchdog is fed and a new command is seen
                // on a saturated bus too.
                if (++n >= Conf::TWAI_RXQ) break;
                e = Twai::receive(f, 0);
            }
            if (pushed) xTaskNotifyGive(s_mcpTask);
            if (first == ESP_ERR_INVALID_STATE) vTaskDelay(pdMS_TO_TICKS(10));
            // The driver keeps no high-water mark: the most frames found
            // waiting at one wake stands in for it.
            if (n > rxPeak) rxPeak = n;

            if (Twai::status(st)) {
                if (st.state == TWAI_STATE_BUS_OFF) {
                    Twai::recover();
                    ++busOffs;
                } else if (st.state == TWAI_STATE_STOPPED) {
                    Twai::resume();        // recovery done
                }
                s_tw.state.store((uint32_t)st.state, std::memory_order_relaxed);
                s_tw.tec.store(st.tx_error_counter, std::memory_order_relaxed);
                s_tw.rec.store(st.rx_error_counter, std::memory_order_relaxed);
                s_tw.busErrors.store(baseBusErr + st.bus_error_count, std::memory_order_relaxed);
                s_tw.arbLost.store(baseArb + st.arb_lost_count, std::memory_order_relaxed);
                s_tw.hwOverrun.store(baseOverrun + st.rx_missed_count + st.rx_overrun_count,
                                     std::memory_order_relaxed);
                // Not REC: a listening controller is parked at 128 (TwaiPort.cpp).
                s_tw.rateErrors.store(st.bus_error_count, std::memory_order_relaxed);
            }
            s_tw.rateFrames.store(rateFrames, std::memory_order_relaxed);
            s_tw.dropHandoff.store(dropHandoff, std::memory_order_relaxed);
            s_tw.rxPeak.store(rxPeak, std::memory_order_relaxed);
            s_tw.busOffs.store(busOffs, std::memory_order_relaxed);
        }
    }

    // ---- br_mcp -----------------------------------------------------------------

    enum class Phase : uint8_t {
        WaitTwai,   // command sent, the MCP is stopped until TWAI answers
        Up,         // both controllers run at m.bps in the commanded mode
        Fault,      // both off until retryAtMs
    };

    // br_mcp's own; nothing else reads it.
    struct Mcp1 {
        Bus::Autobaud ab;
        Phase    phase = Phase::Fault;
        bool     hard = false;        // Fault: a controller did not start (not "wrong rate")
        bool     listen = false;
        bool     twListen = false;    // what TWAI was last told; differs from listen only after mcpFailed
        bool     mcpFailed = false;   // the MCP did not start: TWAI must not ACK alone
        bool     verify = false;      // running on the saved rate, not yet seen to be right
        bool     full12 = false, full21 = false;   // a forward was refused since the last unstick()
        uint32_t rx0 = 0;             // d12.rx + d21.rx when this start came up
        uint32_t trec = 0;            // CiTREC at the last publish
        uint32_t flushes = 0;
        uint32_t bps = 0;
        uint32_t gen = 0;
        uint32_t cmd = 0;
        uint32_t phaseAtMs = 0;
        uint32_t retryAtMs = 0;
        uint32_t checkAtMs = 0;
        uint32_t publishAtMs = 0;
        uint32_t rateFrames = 0;      // CAN1 frames heard while listening at this rate
        uint32_t hint = 0;            // the rate a search tries first
        uint32_t locked = 0;
        uint32_t canUpMs = 0;
        uint32_t beginErr = 0;
        DirStats d12, d21;
    } m;

    void command(uint32_t bps, bool listen)
    {
        m.gen = (m.gen + 1) & CMD_GEN_MASK;
        m.cmd = (bps & CMD_BPS_MASK) | (listen ? CMD_LISTEN : 0) | (m.gen << CMD_GEN_SHIFT);
        s_cmd.store(m.cmd, std::memory_order_release);
    }

    bool searching() { return m.ab.state() == Bus::Autobaud::State::Searching; }

    // Both controllers down, then up again on the search's rate: listen-only
    // while it is still searching and always in Mode::Listen, normal otherwise.
    void restart(uint32_t now)
    {
        Mcp::stop();
        m.bps = m.ab.rate();
        m.listen = s_mode == Mode::Listen || searching();
        // After the MCP failed to start, TWAI comes up listening until the
        // MCP has: for those retries it would ACK frames that go nowhere.
        m.twListen = m.listen || m.mcpFailed;
        command(m.bps, m.twListen);
        m.phase = Phase::WaitTwai;
        m.phaseAtMs = now;
        m.hard = false;
    }

    // One controller without the other would ACK frames that go nowhere: both off.
    void fault(uint32_t now, uint32_t retryMs, bool hard)
    {
        Mcp::stop();
        command(0, true);
        m.phase = Phase::Fault;
        m.hard = hard;
        m.retryAtMs = now + retryMs;
    }

    // trusted: the rate is the saved one, run at once like a hand-set rate
    // but dropped for a search if the bus says it is wrong (verifySaved).
    void setRate(uint32_t manualBps, uint32_t now, bool trusted)
    {
        m.verify = trusted;
        m.ab.begin(manualBps, m.hint, now);
        restart(now);
    }

    void logFrame(DirStats& d, Dir dir, const CanFrame& f, int64_t tUs, bool dropped)
    {
        LogRec r;
        r.tUs = tUs;
        r.id = f.id;
        r.dlc = f.dlc;
        r.flags = (uint8_t)((f.ext ? LogRec::F_EXT : 0) | (f.rtr ? LogRec::F_RTR : 0) |
                            (dropped ? LogRec::F_DROP : 0));
        r.dir = dir;
        memcpy(r.data, f.data, sizeof r.data);
        if (!LogStore::push(r)) ++d.dropLog;
    }

    // Mode::Bridge only. The only two places this firmware transmits: each
    // sends a frame just heard on the other port, once. A refused frame is
    // not retried.
    void forward(DirStats& d, Dir dir, const CanFrame& f, int64_t tUs, bool allowed)
    {
        ++d.rx;
        const bool ok = allowed && (dir == DIR_1TO2 ? Twai::send(f) : Mcp::send(f));
        if (ok) {
            ++d.fwd;
            d.lat.add((uint32_t)(esp_timer_get_time() - tUs));
        } else {
            ++d.dropTxFull;
            if (allowed) (dir == DIR_1TO2 ? m.full12 : m.full21) = true;
        }
        logFrame(d, dir, f, tUs, !ok);
    }

    // Bounded, so the state, the status and the watchdog get their turn on
    // a saturated bus. true = stopped at the bound, there may be more.
    bool pump()
    {
        for (int round = 0; round < 64; ++round) {
            bool work = false;
            // RX in, and the chip's TX FIFO refilled from the driver ring.
            Mcp::service();
            CanFrame f;
            for (int i = 0; i < BATCH && Mcp::receive(f); ++i) {
                work = true;
                const int64_t t = esp_timer_get_time();
                if (m.listen) ++m.rateFrames;          // searching: heard, not forwarded
                else forward(m.d12, DIR_1TO2, f, t, true);
            }
            Handoff h;
            for (int i = 0; i < BATCH && s_handoff.pop(h); ++i) {
                work = true;
                // Heard before the last restart: the bus it was meant for is
                // not the one running now.
                forward(m.d21, DIR_2TO1, h.f, h.tUs, h.gen == m.gen && !m.listen);
            }
            if (!work) return false;
        }
        return true;
    }

    // Mode::Listen's pump: the same two sources, logged and counted as heard.
    // Nothing here sends, and nothing is "lost" for not being forwarded.
    bool pumpListen()
    {
        for (int round = 0; round < 64; ++round) {
            bool work = false;
            Mcp::service();
            CanFrame f;
            for (int i = 0; i < BATCH && Mcp::receive(f); ++i) {
                work = true;
                ++m.rateFrames;
                ++m.d12.rx;
                logFrame(m.d12, DIR_1TO2, f, esp_timer_get_time(), false);
            }
            Handoff h;
            for (int i = 0; i < BATCH && s_handoff.pop(h); ++i) {
                work = true;
                ++m.d21.rx;
                logFrame(m.d21, DIR_2TO1, h.f, h.tUs, false);
            }
            if (!work) return false;
        }
        return true;
    }

    void search(uint32_t now)
    {
        if (!searching()) return;
        if ((uint32_t)(now - m.checkAtMs) < ERR_CHECK_MS) return;
        m.checkAtMs = now;
        const uint32_t frames = m.rateFrames + s_tw.rateFrames.load(std::memory_order_relaxed);
        const uint32_t errors = Mcp::rxErrors() + s_tw.rateErrors.load(std::memory_order_relaxed);
        switch (m.ab.observe(now, frames, errors)) {
            case Bus::Autobaud::Step::Lock:
                m.locked = m.hint = m.ab.rate();
                if (s_mode == Mode::Listen) {
                    // Already listening on it: nothing to restart.
                    if (!m.canUpMs) m.canUpMs = now ? now : 1;
                } else {
                    restart(now);   // the same rate, normal mode
                }
                break;
            case Bus::Autobaud::Step::Next:
                restart(now);
                break;
            case Bus::Autobaud::Step::Stay:
                break;
        }
    }

    // The saved rate was locked on some bus, maybe not this one (the board
    // was moved): receive errors and not one clean frame say so. Then it is
    // searched for, listen-only, like on a board with nothing saved. A right
    // rate is settled by its first clean frames.
    void verifySaved(uint32_t now)
    {
        if (!m.verify || (uint32_t)(now - m.checkAtMs) < ERR_CHECK_MS) return;
        m.checkAtMs = now;
        const uint32_t frames = m.d12.rx + m.d21.rx - m.rx0;
        if (frames >= Bus::Autobaud::LOCK_FRAMES) {
            m.verify = false;
        } else if (!frames && Mcp::rxErrors() + s_tw.rateErrors.load(std::memory_order_relaxed)) {
            setRate(0, now, false);
        }
    }

    // Mode::Bridge. A port whose unit is asleep or unplugged has nobody to
    // ACK: the controller retries its first frame for ever (TEC stops at 128,
    // no bus-off), the queue behind it fills with the frames of that moment
    // and refuses every later one. Each time it has filled it is emptied, so
    // what the unit gets on waking is the last queue-full, not hours-old
    // frames. The MCP's queues can only be emptied by restarting it.
    void unstick(uint32_t now)
    {
        const bool f12 = m.full12, f21 = m.full21;
        m.full12 = m.full21 = false;
        if (m.phase != Phase::Up || m.listen) return;
        if (f12 && s_tw.tec.load(std::memory_order_relaxed) >= 128) {
            Twai::clearTx();
            ++m.flushes;
        }
        if (f21 && ((m.trec >> 20) & 1)) {      // TXBP: TEC >= 128
            ++m.flushes;
            m.beginErr = Mcp::start(m.bps, false);
            if (m.beginErr) {
                m.mcpFailed = true;
                fault(now, RETRY_MS, true);
            }
        }
    }

    void step(uint32_t now)
    {
        const uint32_t req = s_req.exchange(NO_REQUEST, std::memory_order_acq_rel);
        if (req != NO_REQUEST) setRate(req, now, false);

        switch (m.phase) {
            case Phase::WaitTwai: {
                if (s_tw.applied.load(std::memory_order_acquire) != m.cmd) break;
                if (s_tw.err.load(std::memory_order_relaxed) != 0) {
                    fault(now, RETRY_MS, true);
                    break;
                }
                if (!Mcp::live()) {
                    m.beginErr = Mcp::start(m.bps, m.listen);
                    if (m.beginErr) {
                        // Listen-only is reached at the first bus idle; a wrong
                        // rate on a busy bus can miss that within begin()'s 10 ms.
                        // That is a verdict on the rate, not the chip: next rate,
                        // after one dwell (a bus held dominant never goes idle).
                        if (m.beginErr == Mcp::ERR_MODE_TIMEOUT && m.listen) {
                            m.ab.observe(now, 0, 1);
                            fault(now, Bus::Autobaud::DEFAULT_DWELL_MS, false);
                        } else {
                            m.mcpFailed = true;
                            fault(now, RETRY_MS, true);
                        }
                        break;
                    }
                    m.mcpFailed = false;
                }
                if (m.twListen != m.listen) {
                    // The MCP is back: now TWAI may ACK too. Its answer comes
                    // through this phase once more, the MCP already running.
                    m.twListen = m.listen;
                    command(m.bps, m.listen);
                    m.phaseAtMs = now;
                    break;
                }
                m.rateFrames = 0;
                m.rx0 = m.d12.rx + m.d21.rx;
                m.ab.started(now);
                m.checkAtMs = now;
                m.phase = Phase::Up;
                if (!searching() && !m.canUpMs) m.canUpMs = now ? now : 1;
                break;
            }
            case Phase::Up:
                search(now);
                verifySaved(now);
                break;
            case Phase::Fault:
                if ((int32_t)(now - m.retryAtMs) >= 0) restart(now);
                break;
        }
    }

    void publish(uint32_t now)
    {
        m.publishAtMs = now;
        Bridge::Status s;
        s.mode = s_mode;
        if (m.phase == Phase::Fault && m.hard)                 s.state = Bridge::State::Fault;
        else if (searching())                                  s.state = Bridge::State::Searching;
        else if (m.phase == Phase::Up)
            s.state = s_mode == Mode::Listen ? Bridge::State::Listening : Bridge::State::Running;
        else if ((uint32_t)(now - m.phaseAtMs) > TWAI_ANSWER_MS) s.state = Bridge::State::Fault;
        else                                                   s.state = Bridge::State::Off;   // between stop and start
        s.bps = m.ab.rate();
        s.lockedBps = m.locked;
        s.canUpMs = m.canUpMs;

        s.d12 = m.d12;
        s.d12.hwOverrun = Mcp::hwOverruns();
        s.d12.rxQueuePeak = Mcp::rxPeak();
        s.d21 = m.d21;
        // Frames the handoff ring refused never reached this task: add them
        // to "heard" here.
        const uint32_t dh = s_tw.dropHandoff.load(std::memory_order_relaxed);
        s.d21.dropHandoff = dh;
        s.d21.rx += dh;
        s.d21.hwOverrun = s_tw.hwOverrun.load(std::memory_order_relaxed);
        s.d21.rxQueuePeak = s_tw.rxPeak.load(std::memory_order_relaxed);
        s.handoffPeak = s_handoff.peak();

        s.mcpTrec = m.trec = Mcp::trec();
        s.txFlushes = m.flushes;
        s.mcpBeginErr = m.beginErr;
        s.mcpRestarts = Mcp::restarts();
        s.twaiState = s_tw.state.load(std::memory_order_relaxed);
        s.twaiTec = s_tw.tec.load(std::memory_order_relaxed);
        s.twaiRec = s_tw.rec.load(std::memory_order_relaxed);
        s.twaiBusErrors = s_tw.busErrors.load(std::memory_order_relaxed);
        s.twaiArbLost = s_tw.arbLost.load(std::memory_order_relaxed);
        s.twaiBusOffs = s_tw.busOffs.load(std::memory_order_relaxed);

        // A spinlock held for one struct copy: the only thing shared with core 0.
        portENTER_CRITICAL(&s_mux);
        s_status = s;
        portEXIT_CRITICAL(&s_mux);
    }

    void mcpTask(void*)
    {
        esp_task_wdt_add(nullptr);
        Mcp::setNotifyTask(xTaskGetCurrentTaskHandle());
        uint32_t now = millis();
        // A rate set by hand, else the saved one, runs at once (normal mode,
        // or listen-only in Mode::Listen); with neither, search. Only the
        // hand-set one is kept whatever the bus says.
        m.hint = Bus::Autobaud::valid(s_saved) ? s_saved : 0;
        if (Bus::Autobaud::valid(s_manual)) setRate(s_manual, now, false);
        else setRate(m.hint, now, m.hint != 0);
        publish(now);

        for (;;) {
            esp_task_wdt_reset();
            now = millis();
            step(now);
            // The one branch between the modes: in Mode::Listen no code that
            // can send is reached (and the controllers would refuse it).
            const bool more = m.phase == Phase::Up && (s_mode == Mode::Listen ? pumpListen() : pump());
            if ((uint32_t)(now - m.publishAtMs) >= PUBLISH_MS) {
                publish(now);
                unstick(now);
            }
            // Woken by the chip's INT, by br_twai (a frame or an answer), or
            // by time: the watchdog and the search need a pass on a silent bus.
            if (!more) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(m.phase == Phase::Up ? 100 : 10));
        }
    }
}

namespace Bridge
{
    void begin(Mode mode, uint32_t manualBps, uint32_t savedBps)
    {
        if (s_mcpTask) return;
        s_mode = mode;
        s_status.mode = mode;       // readable before the first publish
        s_manual = manualBps;
        s_saved = savedBps;
        s_handoff.init(s_handoffBuf, Conf::HANDOFF_Q);
        // Arduino has the task watchdog running already; this sets its period
        // and makes it panic (reboot) instead of only printing.
        esp_task_wdt_init(Conf::WDT_S, true);
        xTaskCreatePinnedToCore(mcpTask, "br_mcp", 6144, nullptr, Conf::BRIDGE_PRIO, &s_mcpTask,
                                Conf::BRIDGE_CORE);
        xTaskCreatePinnedToCore(twaiTask, "br_twai", 4096, nullptr, Conf::BRIDGE_PRIO, &s_twaiTask,
                                Conf::BRIDGE_CORE);
    }

    void requestRate(uint32_t manualBps)
    {
        // An invalid rate (0 included) means "search again".
        s_req.store(manualBps == NO_REQUEST ? 0 : manualBps, std::memory_order_release);
    }

    Status status()
    {
        Status s;
        portENTER_CRITICAL(&s_mux);
        s = s_status;
        portEXIT_CRITICAL(&s_mux);
        return s;
    }
}
