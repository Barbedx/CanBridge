#include <unity.h>
#include <stdio.h>
#include <vector>
#include "Config.h"
#include "core/Frame.h"
#include "core/SpscRing.h"
#include "core/Stats.h"

// A MODEL of the bridge's queues at peak load. NOT A MEASUREMENT: no driver,
// no SPI, no scheduler, no board. It answers one question: are the queue sizes
// in src/Config.h enough for the loads a 500k bus can produce, and where do
// drops begin. Real numbers come from the bench build (CB_BENCH) and from the
// "# stats" lines of a car log.
//
// What is modelled (1 us steps):
//   * Two wires (segment 1 on CAN1, segment 2 on CAN2). A wire carries one
//     frame at a time, FRAME_US each: the frames of its own nodes AND the
//     frames the bridge forwards onto it. So a segment never carries more
//     than 1e6 / FRAME_US = 4201 frames/s in total, which is the bus limit.
//   * A node frame is heard by the bridge when it ends on the wire and enters
//     that port's driver RX queue (MCP_DRV_RXQ / TWAI_RXQ).
//   * The bridge (both tasks share core 1) is one server:
//       CAN1 RX -> TWAI TX queue (TWAI_TXQ)                  FWD_US
//       CAN2 RX -> handoff queue (HANDOFF_Q)                 HANDOFF_US
//       handoff -> MCP driver TX queue (MCP_DRV_TXQ)         FWD_US
//     A full queue drops the frame and counts it, as Bridge.h says. Every
//     heard frame goes to that direction's log ring (LOG_RING).
//   * The log task empties both log rings every LOG_WAKE_US.
//
// ASSUMPTIONS (not from the board): FWD_US, HANDOFF_US, LOG_WAKE_US; the RX
// driver queues keep filling during a CPU stall (on the board the TWAI ISR is
// not in IRAM, so a flash erase can also overrun the controller's own FIFO:
// worse than modelled); the MCP2518FD's chip TX FIFO (MCP_CHIP_TX) is left out,
// which makes the model's CAN1 TX path 32 frames shallower than the board's.
namespace
{
    constexpr int64_t FRAME_US    = 238;     // an 8-byte frame at 500k, as the task gives it
    constexpr int64_t FWD_US      = 40;      // assumed software time of one forward
    constexpr int64_t HANDOFF_US  = 10;      // assumed: TWAI task -> handoff queue
    constexpr int64_t LOG_WAKE_US = 10000;   // assumed log task period
    constexpr int64_t STALL_US    = 50000;   // a flash sector erase
    constexpr int     BURST       = 88;      // scout report: the longest back-to-back run seen

    struct Item { int64_t tHeard; uint32_t seq; };

    Item   g_rx0[Conf::MCP_DRV_RXQ], g_rx1[Conf::TWAI_RXQ];
    Item   g_tx0[Conf::MCP_DRV_TXQ], g_tx1[Conf::TWAI_TXQ];
    Item   g_hand[Conf::HANDOFF_Q];
    LogRec g_log0[Conf::LOG_RING], g_log1[Conf::LOG_RING];

    enum Cur : uint8_t { IDLE, NODE, FWD };

    struct Wire {
        std::vector<int64_t> ready;   // when each node frame wants the wire, ascending
        size_t  next = 0;
        Cur     cur = IDLE;
        Item    item{};
        int64_t busyUntil = 0;
        bool    dead = false;         // nobody there: no ACK, a forwarded frame never completes
        bool    lastWasNode = false;
        uint32_t sent = 0;            // forwarded frames that completed on this wire
        uint32_t lastSeq = 0;
        bool     orderOk = true;
        int64_t  maxNodeWait = 0;     // longest a node frame waited for the wire
    };

    struct Model {
        Wire w[2];                    // w[0] = segment on CAN1, w[1] = segment on CAN2
        SpscRing<Item> rx[2], tx[2], hand;
        SpscRing<LogRec> log[2];
        DirStats d[2];                // d[0] = CAN1->CAN2, d[1] = CAN2->CAN1
        // true: a node always wins arbitration against a forwarded frame (the
        // worst case for the TX queues). false: they alternate (ids mixed).
        bool nodesWin = false;
        int64_t cpuStallAt = -1;      // bridge AND log task stopped for STALL_US
        int64_t logStallAt = -1;      // only the log task stopped for STALL_US
        int64_t bridgeFreeAt = 0, logWakeAt = 0;
        int rr = 0;
        uint32_t seq[2] = {0, 0};
        uint32_t logged[2] = {0, 0}, loggedDrop[2] = {0, 0};
        int64_t lastLogT[2] = {-1, -1};
        bool logOrderOk = true;

        Model()
        {
            rx[0].init(g_rx0, Conf::MCP_DRV_RXQ);
            rx[1].init(g_rx1, Conf::TWAI_RXQ);
            tx[0].init(g_tx0, Conf::MCP_DRV_TXQ);
            tx[1].init(g_tx1, Conf::TWAI_TXQ);
            hand.init(g_hand, Conf::HANDOFF_Q);
            log[0].init(g_log0, Conf::LOG_RING);
            log[1].init(g_log1, Conf::LOG_RING);
        }

        // `count` node frames on segment `seg`, one wanting the wire every `periodUs`
        // (0 = all at once: a back-to-back burst).
        void nodes(int seg, int64_t startUs, int64_t periodUs, uint32_t count)
        {
            for (uint32_t i = 0; i < count; ++i) w[seg].ready.push_back(startUs + periodUs * i);
        }

        static bool in(int64_t t, int64_t at) { return at >= 0 && t >= at && t < at + STALL_US; }

        void logPut(int dir, const Item& it, bool dropped)
        {
            LogRec r;
            r.tUs = it.tHeard;
            r.id = it.seq;
            r.dlc = 8;
            r.dir = (uint8_t)dir;
            if (dropped) r.flags |= LogRec::F_DROP;
            if (!log[dir].push(r)) ++d[dir].dropLog;
        }

        void stepWire(int s, int64_t t)
        {
            Wire& x = w[s];
            if (x.cur != IDLE && t >= x.busyUntil) {
                if (x.cur == NODE) {
                    // Heard on port s: direction s (CAN1 -> dir 0, CAN2 -> dir 1).
                    ++d[s].rx;
                    if (!rx[s].push(Item{t, seq[s]++})) ++d[s].hwOverrun;
                } else {
                    if (x.sent && x.item.seq <= x.lastSeq) x.orderOk = false;
                    x.lastSeq = x.item.seq;
                    ++x.sent;
                }
                x.cur = IDLE;
            }
            if (x.cur != IDLE) return;
            const bool nodeReady = x.next < x.ready.size() && x.ready[x.next] <= t;
            const bool fwdReady = !x.dead && tx[s].peek() != nullptr;
            const bool takeNode = nodeReady && (!fwdReady || nodesWin || !x.lastWasNode);
            if (takeNode) {
                if (t - x.ready[x.next] > x.maxNodeWait) x.maxNodeWait = t - x.ready[x.next];
                ++x.next;
                x.cur = NODE;
            } else if (fwdReady) {
                tx[s].pop(x.item);
                x.cur = FWD;
            } else {
                return;
            }
            x.lastWasNode = x.cur == NODE;
            x.busyUntil = t + FRAME_US;
        }

        // The TX driver accepted (or refused) a frame of direction `dir`.
        void toTx(int dir, const Item& it, int64_t tDone)
        {
            const bool ok = tx[1 - dir].push(it);
            if (ok) { ++d[dir].fwd; d[dir].lat.add((uint32_t)(tDone - it.tHeard)); }
            else ++d[dir].dropTxFull;
            logPut(dir, it, !ok);
        }

        void stepBridge(int64_t t)
        {
            if (in(t, cpuStallAt) || t < bridgeFreeAt) return;
            Item it;
            for (int k = 0; k < 3; ++k) {
                const int job = (rr + k) % 3;
                if (job == 0 && rx[0].pop(it)) {            // br_mcp: CAN1 -> CAN2
                    toTx(0, it, t + FWD_US);
                    bridgeFreeAt = t + FWD_US;
                } else if (job == 1 && rx[1].pop(it)) {     // br_twai: CAN2 -> handoff
                    if (!hand.push(it)) { ++d[1].dropHandoff; logPut(1, it, true); }
                    bridgeFreeAt = t + HANDOFF_US;
                } else if (job == 2 && hand.pop(it)) {      // br_mcp: handoff -> CAN1
                    toTx(1, it, t + FWD_US);
                    bridgeFreeAt = t + FWD_US;
                } else {
                    continue;
                }
                rr = job + 1;
                return;
            }
        }

        void stepLog(int64_t t)
        {
            if (in(t, cpuStallAt) || in(t, logStallAt) || t < logWakeAt) return;
            logWakeAt = t + LOG_WAKE_US;
            LogRec r;
            for (int dir = 0; dir < 2; ++dir)
                while (log[dir].pop(r)) {
                    if (r.tUs < lastLogT[dir] || r.dir != dir) logOrderOk = false;
                    lastLogT[dir] = r.tUs;
                    ++logged[dir];
                    if (r.flags & LogRec::F_DROP) ++loggedDrop[dir];
                }
        }

        void run(int64_t untilUs)
        {
            for (int64_t t = 0; t < untilUs; ++t) {
                stepWire(0, t);
                stepWire(1, t);
                stepBridge(t);
                stepLog(t);
            }
            d[0].rxQueuePeak = rx[0].peak();
            d[1].rxQueuePeak = rx[1].peak();
        }

        void report(const char* what)
        {
            char b[256];
            snprintf(b, sizeof(b),
                     "MODEL %s: peak depth rxq can1 %u/%u can2 %u/%u, handoff %u/%u, "
                     "txq->can2 %u/%u, txq->can1 %u/%u, log ring %u+%u/%u; node wait max %ld+%ld us",
                     what,
                     (unsigned)rx[0].peak(), (unsigned)Conf::MCP_DRV_RXQ,
                     (unsigned)rx[1].peak(), (unsigned)Conf::TWAI_RXQ,
                     (unsigned)hand.peak(), (unsigned)Conf::HANDOFF_Q,
                     (unsigned)tx[1].peak(), (unsigned)Conf::TWAI_TXQ,
                     (unsigned)tx[0].peak(), (unsigned)Conf::MCP_DRV_TXQ,
                     (unsigned)log[0].peak(), (unsigned)log[1].peak(), (unsigned)Conf::LOG_RING,
                     (long)w[0].maxNodeWait, (long)w[1].maxNodeWait);
            TEST_MESSAGE(b);
            Stats::format(b, sizeof(b), "MODEL can1>2", d[0]);
            TEST_MESSAGE(b);
            Stats::format(b, sizeof(b), "MODEL can2>1", d[1]);
            TEST_MESSAGE(b);
        }

        // Every frame heard reached the other wire and the log, in order.
        void expectNoLoss(uint32_t n12, uint32_t n21)
        {
            const uint32_t n[2] = {n12, n21};
            for (int dir = 0; dir < 2; ++dir) {
                TEST_ASSERT_EQUAL_UINT32(n[dir], d[dir].rx);
                TEST_ASSERT_EQUAL_UINT32(n[dir], d[dir].fwd);
                TEST_ASSERT_EQUAL_UINT32(0, d[dir].dropTxFull);
                TEST_ASSERT_EQUAL_UINT32(0, d[dir].dropHandoff);
                TEST_ASSERT_EQUAL_UINT32(0, d[dir].dropLog);
                TEST_ASSERT_EQUAL_UINT32(0, d[dir].hwOverrun);
                TEST_ASSERT_EQUAL_UINT32(n[dir], w[1 - dir].sent);
                TEST_ASSERT_EQUAL_UINT32(n[dir], logged[dir]);
                TEST_ASSERT_EQUAL_UINT32(0, loggedDrop[dir]);
                TEST_ASSERT_TRUE(w[dir].orderOk);
            }
            TEST_ASSERT_TRUE(logOrderOk);
            TEST_ASSERT_EQUAL_size_t(0, tx[0].size() + tx[1].size() + hand.size());
        }
    };

    constexpr int64_t  SEC = 1000000;
    constexpr uint32_t FULL_2S = 2 * SEC / FRAME_US;   // 8403 frames = 4201 fps for 2 s
}

void setUp() {}
void tearDown() {}

static void test_model_queues_are_the_configured_ones()
{
    Model m;
    TEST_ASSERT_EQUAL_size_t(Conf::HANDOFF_Q, m.hand.capacity());
    TEST_ASSERT_EQUAL_size_t(Conf::TWAI_TXQ, m.tx[1].capacity());
    TEST_ASSERT_EQUAL_size_t(Conf::MCP_DRV_TXQ, m.tx[0].capacity());
    TEST_ASSERT_EQUAL_size_t(Conf::LOG_RING, m.log[0].capacity());
    TEST_ASSERT_EQUAL_size_t(Conf::LOG_RING, m.log[1].capacity());
}

static void test_model_full_rate_can1_to_can2()
{
    Model m;
    m.nodes(0, 0, FRAME_US, FULL_2S);
    m.run(2 * SEC + 200000);
    m.report("4200 fps CAN1->CAN2");
    m.expectNoLoss(FULL_2S, 0);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(4, m.tx[1].peak());
}

static void test_model_full_rate_can2_to_can1()
{
    Model m;
    m.nodes(1, 0, FRAME_US, FULL_2S);
    m.run(2 * SEC + 200000);
    m.report("4200 fps CAN2->CAN1");
    m.expectNoLoss(0, FULL_2S);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(4, m.hand.peak());
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(4, m.tx[0].peak());
}

// Both segments talk at half the bus limit, so each wire is full: its own
// 2100 fps plus the 2100 fps forwarded onto it.
static void test_model_half_rate_both_ways()
{
    Model m;
    const uint32_t n = FULL_2S / 2;
    m.nodes(0, 0, 2 * FRAME_US, n);
    m.nodes(1, 0, 2 * FRAME_US, n);
    m.run(2 * SEC + 500000);
    m.report("2100+2100 fps");
    m.expectNoLoss(n, n);
}

// The worst burst: 88 frames back to back on both segments at the same moment,
// and each wire's own nodes win every arbitration, so nothing can be forwarded
// until the burst ends: all 88 wait in the TX queue.
static void test_model_burst_88_both_ways_at_once()
{
    Model m;
    m.nodesWin = true;
    m.nodes(0, 1000, 0, BURST);
    m.nodes(1, 1000, 0, BURST);
    m.run(200000);
    m.report("burst 88+88, nodes win arbitration");
    m.expectNoLoss(BURST, BURST);
    TEST_ASSERT_LESS_THAN_UINT32(Conf::TWAI_TXQ, m.tx[1].peak());
    TEST_ASSERT_LESS_THAN_UINT32(Conf::MCP_DRV_TXQ, m.tx[0].peak());
}

static void test_model_burst_88_one_way()
{
    Model m;
    m.nodes(0, 1000, 0, BURST);
    m.run(100000);
    m.report("burst 88 CAN1->CAN2");
    m.expectNoLoss(BURST, 0);
}

// The log task stops for a sector erase (it is the one that writes flash)
// while the bus is at its limit: the log rings take it.
static void test_model_log_task_stall_50ms_at_full_rate()
{
    Model m;
    m.nodes(0, 0, 2 * FRAME_US, FULL_2S / 2);
    m.nodes(1, 0, 2 * FRAME_US, FULL_2S / 2);
    m.logStallAt = 700000;
    m.run(2 * SEC + 500000);
    m.report("2100+2100 fps, log task stalled 50 ms");
    m.expectNoLoss(FULL_2S / 2, FULL_2S / 2);

    Model one;
    one.nodes(0, 0, FRAME_US, FULL_2S);
    one.logStallAt = 700000;
    one.run(2 * SEC + 200000);
    one.report("4200 fps CAN1->CAN2, log task stalled 50 ms");
    one.expectNoLoss(FULL_2S, 0);
    // 60 ms of frames (stall + one wake period) is about 252 records.
    TEST_ASSERT_GREATER_THAN_UINT32(200, one.log[0].peak());
    TEST_ASSERT_LESS_THAN_UINT32(Conf::LOG_RING / 16, one.log[0].peak());
}

// A flash erase stops everything, the bridge tasks too. ChunkPolicy allows it
// only on a quiet bus (QUIET_FPS = 50): then it costs nothing.
static void test_model_cpu_stall_50ms_on_a_quiet_bus()
{
    Model m;
    m.nodes(0, 0, SEC / 50, 50);
    m.nodes(1, 5000, SEC / 50, 50);
    m.cpuStallAt = 400000;
    m.run(SEC + 200000);
    m.report("50+50 fps, CPU stalled 50 ms");
    m.expectNoLoss(50, 50);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(4, m.d[0].rxQueuePeak);
}

// --- where drops begin ------------------------------------------------------------

// The other segment is dead (unplugged, unpowered): no ACK, the first forwarded
// frame is retried for ever and the TX queue behind it fills. From then on every
// frame is heard, logged with F_DROP and counted, not forwarded.
static void test_model_dead_destination_drops_are_counted()
{
    const uint32_t N = 1000;
    {
        Model m;
        m.w[1].dead = true;
        m.nodes(0, 0, 1000, N);                 // 1000 fps for 1 s
        m.run(SEC + 100000);
        m.report("CAN2 dead, 1000 fps CAN1->CAN2");
        TEST_ASSERT_EQUAL_UINT32(N, m.d[0].rx);
        TEST_ASSERT_EQUAL_UINT32(Conf::TWAI_TXQ, m.d[0].fwd);
        TEST_ASSERT_EQUAL_UINT32(N - Conf::TWAI_TXQ, m.d[0].dropTxFull);
        TEST_ASSERT_EQUAL_UINT32(N - Conf::TWAI_TXQ, m.d[0].lost());
        TEST_ASSERT_EQUAL_UINT32(0, m.w[1].sent);
        // The log has all of them: the capture does not depend on the other side.
        TEST_ASSERT_EQUAL_UINT32(N, m.logged[0]);
        TEST_ASSERT_EQUAL_UINT32(N - Conf::TWAI_TXQ, m.loggedDrop[0]);
        TEST_ASSERT_EQUAL_UINT32(0, m.d[0].dropLog);
        TEST_ASSERT_EQUAL_UINT32(0, m.d[0].hwOverrun);
    }
    {
        Model m;
        m.w[0].dead = true;
        m.nodes(1, 0, 1000, N);
        m.run(SEC + 100000);
        m.report("CAN1 dead, 1000 fps CAN2->CAN1");
        TEST_ASSERT_EQUAL_UINT32(N, m.d[1].rx);
        TEST_ASSERT_EQUAL_UINT32(Conf::MCP_DRV_TXQ, m.d[1].fwd);
        TEST_ASSERT_EQUAL_UINT32(N - Conf::MCP_DRV_TXQ, m.d[1].dropTxFull);
        // br_mcp keeps taking the handoff queue, so that one never fills.
        TEST_ASSERT_EQUAL_UINT32(0, m.d[1].dropHandoff);
        TEST_ASSERT_EQUAL_UINT32(N, m.logged[1]);
        TEST_ASSERT_EQUAL_UINT32(N - Conf::MCP_DRV_TXQ, m.loggedDrop[1]);
    }
}

// What the quiet-bus rule prevents: the whole CPU stalls 50 ms with the bus at
// its limit. About 210 frames pile up in the RX queue (it holds them), then the
// bridge hands them to a 128-deep TX queue faster than the wire takes them.
static void test_model_cpu_stall_50ms_at_full_rate_drops()
{
    Model m;
    m.nodes(0, 0, FRAME_US, FULL_2S);
    m.cpuStallAt = 700000;
    m.run(2 * SEC + 200000);
    m.report("4200 fps CAN1->CAN2, CPU stalled 50 ms (flash write on a busy bus)");
    const DirStats& d = m.d[0];
    TEST_ASSERT_EQUAL_UINT32(FULL_2S, d.rx);
    TEST_ASSERT_EQUAL_UINT32(0, d.hwOverrun);                 // 210 < 256: the RX queue held
    TEST_ASSERT_GREATER_THAN_UINT32(200, d.rxQueuePeak);
    TEST_ASSERT_GREATER_THAN_UINT32(0, d.dropTxFull);         // the TX queue did not
    TEST_ASSERT_EQUAL_UINT32(d.rx, d.fwd + d.lost());         // every loss is counted
    TEST_ASSERT_EQUAL_UINT32(d.fwd, m.w[1].sent);
    TEST_ASSERT_EQUAL_UINT32(d.rx, m.logged[0]);
    TEST_ASSERT_EQUAL_UINT32(d.dropTxFull, m.loggedDrop[0]);
    TEST_ASSERT_TRUE(m.w[1].orderOk);
}

int main(int, char**)
{
    UNITY_BEGIN();
    RUN_TEST(test_model_queues_are_the_configured_ones);
    RUN_TEST(test_model_full_rate_can1_to_can2);
    RUN_TEST(test_model_full_rate_can2_to_can1);
    RUN_TEST(test_model_half_rate_both_ways);
    RUN_TEST(test_model_burst_88_both_ways_at_once);
    RUN_TEST(test_model_burst_88_one_way);
    RUN_TEST(test_model_log_task_stall_50ms_at_full_rate);
    RUN_TEST(test_model_cpu_stall_50ms_on_a_quiet_bus);
    RUN_TEST(test_model_dead_destination_drops_are_counted);
    RUN_TEST(test_model_cpu_stall_50ms_at_full_rate_drops);
    return UNITY_END();
}
