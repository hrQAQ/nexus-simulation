// SPDX-License-Identifier: GPL-2.0-only

#include "ns3/boolean.h"
#include "ns3/packet.h"
#include "ns3/simulator.h"
#include "ns3/test.h"
#include "ns3/ub-nexus-host-controller.h"
#include "ns3/ub-nexus-local-pacer.h"
#include "ns3/ub-nexus-loop2-direct-cnp.h"
#include "ns3/ub-nexus-topo-table.h"
#include "ns3/ub-nexus-voq-bank.h"
#include "ns3/ub-switch-allocator.h"
#include "ns3/uinteger.h"

#include <algorithm>

namespace ns3
{
namespace
{

using Class = NexusTrafficClass;
using Culprit = NexusCulpritKind;
using State = NexusYieldState;

constexpr uint32_t RNIC = 0;
constexpr uint32_t SWITCH = 1;
constexpr uint32_t GPU = 2;
constexpr uint32_t DEST = 3;
constexpr uint32_t OTHER_DEST = 4;
constexpr NexusHopId ROOT = 0;
constexpr NexusHopId SHARED = 3;
constexpr NexusHopId OTHER = 7;
constexpr uint32_t GBPS_WINDOW_BYTES = 6250; // One Gb/s over 50 us.
const DataRate LINK("100Gbps");

class HostControllerTest : public TestCase
{
  protected:
    using TestCase::TestCase;

    void SetUp()
    {
        auto topo = CreateObject<UbNexusTopoTable>();
        topo->AddManualDomainForTest({0, DEST, true, false, 0, 0, {ROOT, SHARED}, Time(0)},
                                    {{ROOT, RNIC, 0, SWITCH, 0, LINK, Time(0), true},
                                     {SHARED, SWITCH, 1, DEST, 0, LINK, Time(0), false},
                                     {5, GPU, 0, SWITCH, 2, LINK, Time(0), false}});
        topo->AddManualDomainForTest({1, OTHER_DEST, true, false, 0, 0, {ROOT, OTHER}, Time(0)},
                                    {{OTHER, SWITCH, 3, OTHER_DEST, 0, LINK, Time(0), false}});

        m_voq = CreateObject<UbNexusVoqBank>();
        m_voq->SetAttribute("EnableDynamicThreshold", BooleanValue(false));
        m_voq->SetAttribute("TotalBufferBytes", UintegerValue(1 << 18));
        m_voq->SetAttribute("GuardBufferBytes", UintegerValue(0));
        m_voq->Init(RNIC, 0, 1, nullptr, 2);
        m_loop2 = CreateObject<UbNexusLoop2DirectCnp>();
        m_ctl = CreateObject<UbNexusHostController>();
        m_ctl->Init(RNIC,
                    topo,
                    m_voq,
                    MakeCallback(&HostControllerTest::IsConfirmed, this),
                    Callback<void, uint64_t>(),
                    m_loop2);
        m_pacer = CreateObject<UbNexusLocalPacer>();
        m_pacer->Init(GPU, false, LINK, MakeCallback(&HostControllerTest::Dispatch, this));
        m_pacer->SetCompletionCallback(MakeCallback(&HostControllerTest::Complete, this));
        m_ctl->AttachLocalPacer(GPU, m_pacer);
    }

    void SendAndDrain(Class cls, uint32_t bytes)
    {
        if (bytes == 0)
        {
            return;
        }
        auto queue = Enqueue(cls, bytes);
        Drain(queue, cls);
    }

    Ptr<UbPacketQueue> Enqueue(Class cls, uint32_t bytes)
    {
        auto queue = m_voq->EnqueuePacket(0, cls, cls == Class::HP ? 1 : 7, Create<Packet>(bytes));
        m_ctl->NotifyActivity();
        return queue;
    }

    void Drain(Ptr<UbPacketQueue> queue, Class cls)
    {
        const auto packet = queue->Front();
        queue->Pop();
        m_voq->OnPacketDequeued(0, cls, packet->GetSize());
        m_ctl->NotifyActivity();
    }

    bool SubmitLocal(uint32_t bytes)
    {
        UbNexusLocalPacer::PendingLdstTask task;
        task.src = GPU;
        task.dest = DEST;
        task.taskId = ++m_taskId;
        task.totalSize = bytes;
        task.remainingSize = bytes;
        return m_pacer->InterceptLdstTask(task);
    }

    void StartWindow(uint32_t localGbps,
                     uint32_t hpDrainGbps,
                     uint32_t lpDrainGbps,
                     uint32_t backlog)
    {
        // Exercise the boundary where the first local task itself wakes Loop-3.
        if (localGbps > 0)
        {
            const bool intercepted = SubmitLocal(localGbps * GBPS_WINDOW_BYTES);
            NS_TEST_ASSERT_MSG_EQ(intercepted, false, "Initial local task must bypass the pacer");
        }
        SendAndDrain(Class::HP, hpDrainGbps * GBPS_WINDOW_BYTES);
        SendAndDrain(Class::LP, lpDrainGbps * GBPS_WINDOW_BYTES);
        m_backlog = Enqueue(Class::HP, backlog);
    }

    void CheckCap(uint64_t gbps)
    {
        NS_TEST_ASSERT_MSG_EQ(m_ctl->GetHopLocalCap(SHARED).GetBitRate(),
                              gbps * 1'000'000'000,
                              "Unexpected local cap");
    }

    void CheckState(State state)
    {
        NS_TEST_ASSERT_MSG_EQ(static_cast<unsigned>(m_pacer->GetCurrentState(DEST)),
                              static_cast<unsigned>(state),
                              "Unexpected local pacer state");
    }

    bool IsConfirmed(NexusDomainId d) const
    {
        return m_confirmed && d == 0;
    }

    void Dispatch(const UbNexusLocalPacer::PendingLdstTask& task, uint32_t bytes)
    {
        m_dispatchedBytes += bytes;
        m_pacer->OnChunkCompleted(task.taskId);
    }

    void Complete(uint32_t id)
    {
        m_completed.push_back(id);
    }

    void DoTeardown() override
    {
        m_ctl->Dispose();
        m_pacer->Dispose();
        Simulator::Destroy();
    }

    Ptr<UbNexusHostController> m_ctl;
    Ptr<UbNexusVoqBank> m_voq;
    Ptr<UbNexusLoop2DirectCnp> m_loop2;
    Ptr<UbNexusLocalPacer> m_pacer;
    Ptr<UbPacketQueue> m_backlog;
    bool m_confirmed{true};
    uint32_t m_taskId{0};
    uint64_t m_dispatchedBytes{0};
    std::vector<uint32_t> m_completed;
};

class AttributionTest : public HostControllerTest
{
  public:
    AttributionTest(const std::string& name, uint32_t localGbps, bool causal)
        : HostControllerTest(name),
          m_localGbps(localGbps),
          m_causal(causal)
    {
    }

    void DoRun() override
    {
        SetUp();
        m_ctl->SetAttribute("EnableCausalAttribution", BooleanValue(m_causal));
        StartWindow(m_localGbps, 100 - m_localGbps, 0, 5 * GBPS_WINDOW_BYTES);
        Simulator::Schedule(MicroSeconds(51), [this]() {
            const auto stats = m_ctl->GetHopStats(SHARED);
            NS_TEST_ASSERT_MSG_EQ_TOL(stats.localShare, m_localGbps / 100.0, 1e-10,
                                      "The hop must account for the exact mix of drained bytes");
            const auto expected = m_causal ? Culprit::NETWORK_DOMINATED
                                           : Culprit::HOST_LOCAL_INVOLVED;
            NS_TEST_ASSERT_MSG_EQ(static_cast<unsigned>(stats.culprit),
                                  static_cast<unsigned>(expected),
                                  "Wrong attribution of the same HP bottleneck");
            NS_TEST_ASSERT_MSG_EQ(m_ctl->GetRateCapUpdateCount(),
                                  (m_causal ? 0 : 1),
                                  "Only the Always-Yield control may cap these routes");
            CheckState(m_causal ? State::STATE0_BYPASS : State::STATE1_INTER_TASK_PACE);
            CheckCap(m_causal ? 100 : 20);
        });
        // Leave stale backlog in the fixture. Its presence alone cannot keep an idle timer alive.
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(m_ctl->IsSampling(), false, "Sampling must disarm");
        CheckCap(100);
    }

  private:
    uint32_t m_localGbps;
    bool m_causal;
};

class DeficitTest : public HostControllerTest
{
  public:
    DeficitTest(const std::string& name,
                bool confirmed,
                uint32_t lpGbps,
                uint32_t backlogGbps,
                uint32_t expectedCap,
                uint32_t rnicGbps = 40,
                bool yield = true)
        : HostControllerTest(name),
          m_confirm(confirmed),
          m_lpGbps(lpGbps),
          m_backlogGbps(backlogGbps),
          m_expectedCap(expectedCap),
          m_rnicGbps(rnicGbps),
          m_yield(yield)
    {
    }

    void DoRun() override
    {
        SetUp();
        m_confirmed = m_confirm;
        m_ctl->SetAttribute("EnableHostYield", BooleanValue(m_yield));
        const auto backlogBytes = m_backlogGbps * GBPS_WINDOW_BYTES;
        StartWindow(60, m_rnicGbps - m_lpGbps, m_lpGbps, backlogBytes);
        Simulator::Schedule(MicroSeconds(51), [this, backlogBytes]() {
            const auto stats = m_ctl->GetHopStats(SHARED);
            NS_TEST_ASSERT_MSG_EQ_TOL(stats.localShare,
                                      (60.0 / (60 + m_rnicGbps)),
                                      1e-10,
                                      "Local traffic must be attributed to its directed hop");
            const double deficit = m_confirm && m_lpGbps <= 10 ? 2e9 * m_backlogGbps : 0;
            NS_TEST_ASSERT_MSG_EQ_TOL(stats.deltaRNeedBps, deficit, 1,
                                      "Compute the deficit only after both network filters");
            CheckCap(m_expectedCap);
            NS_TEST_ASSERT_MSG_EQ(m_ctl->GetRateCapUpdateCount(),
                                  (m_expectedCap == 100 ? 0 : 1),
                                  "Cap must be dispatched only for a real residual deficit");
            NS_TEST_ASSERT_MSG_EQ(m_ctl->GetHopLocalCap(OTHER).GetBitRate(), LINK.GetBitRate(),
                                  "Independent downstream hops must stay unrestricted");
            NS_TEST_ASSERT_MSG_EQ(
                static_cast<unsigned>(m_pacer->GetCurrentState(OTHER_DEST)),
                static_cast<unsigned>(State::STATE0_BYPASS),
                "A cap on one route must not affect the same GPU's other route");
            if (m_expectedCap < 100)
            {
                const auto limits = m_loop2->ComputeThresholds(m_voq->GetDynamicThresholdBytes(0));
                const auto kCrit = limits.kCrit;
                const auto slack = Seconds(8.0 * (kCrit - std::min<uint64_t>(kCrit, backlogBytes)) /
                                           deficit);
                TimeValue actual;
                m_pacer->GetAttribute("HpSlackBudget", actual);
                NS_TEST_ASSERT_MSG_EQ(actual.Get(), slack, "Propagate the measured HP slack");
            }
            Drain(m_backlog, Class::HP);
        });
        Simulator::Run();
    }

  private:
    bool m_confirm;
    uint32_t m_lpGbps;
    uint32_t m_backlogGbps;
    uint32_t m_expectedCap;
    uint32_t m_rnicGbps;
    bool m_yield;
};

class RecoveryTest : public HostControllerTest
{
  public:
    explicit RecoveryTest(bool hysteresis)
        : HostControllerTest(hysteresis ? "Two-window hold, linear recovery, and idle restart"
                                        : "Hysteresis ablation restores at the first clear window"),
          m_hysteresis(hysteresis)
    {
    }

    void DoRun() override
    {
        SetUp();
        m_ctl->SetAttribute("EnableHysteresis", BooleanValue(m_hysteresis));
        NS_TEST_ASSERT_MSG_EQ(m_ctl->IsSampling(), false, "An unused controller is inert");
        StartWindow(60, 40, 0, 5 * GBPS_WINDOW_BYTES);
        Simulator::Schedule(MicroSeconds(51), [this]() {
            CheckCap(50);
            Drain(m_backlog, Class::HP);
        });
        Simulator::Schedule(MicroSeconds(101), [this]() { CheckCap(m_hysteresis ? 50 : 100); });
        Simulator::Schedule(MicroSeconds(151), [this]() { CheckCap(m_hysteresis ? 65 : 100); });
        Simulator::Schedule(MicroSeconds(201), [this]() { CheckCap(m_hysteresis ? 80 : 100); });
        Simulator::Schedule(MicroSeconds(251), [this]() { CheckCap(m_hysteresis ? 95 : 100); });
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(Simulator::Now(), MicroSeconds(350),
                              "Run must end after five idle samples without a Stop event");
        NS_TEST_ASSERT_MSG_EQ(m_ctl->IsSampling(), false, "Idle timer must be disarmed");
        CheckCap(100);

        Simulator::Schedule(MicroSeconds(100), [this]() {
            const bool intercepted = SubmitLocal(100 * GBPS_WINDOW_BYTES);
            NS_TEST_ASSERT_MSG_EQ(intercepted, false, "An idle pacer must have reverted to bypass");
        });
        Simulator::Schedule(MicroSeconds(151), [this]() {
            NS_TEST_ASSERT_MSG_EQ(m_ctl->IsSampling(), true, "First new local task rearms Loop-3");
            NS_TEST_ASSERT_MSG_EQ(m_ctl->GetHopLocalShare(SHARED), 1,
                                  "The first task after idle must be counted");
        });
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(Simulator::Now(), MicroSeconds(750),
                              "A local-only wake must also stop naturally");
        NS_TEST_ASSERT_MSG_EQ(m_ctl->IsSampling(), false, "Sampling is disarmed again");
    }

  private:
    bool m_hysteresis;
};

class PacerIntegrationTest : public HostControllerTest
{
  public:
    PacerIntegrationTest()
        : HostControllerTest("The controller drives State 0, State 1, State 2, and State 0")
    {
    }

    void DoRun() override
    {
        SetUp();
        CheckState(State::STATE0_BYPASS);
        StartWindow(60, 40, 0, 5 * GBPS_WINDOW_BYTES);
        constexpr uint32_t small = 4'096;
        constexpr uint32_t big = 5 * 1024 * 1024;
        Simulator::Schedule(MicroSeconds(51), [this]() {
            CheckState(State::STATE1_INTER_TASK_PACE);
            const bool intercepted = SubmitLocal(small);
            NS_TEST_ASSERT_MSG_EQ(intercepted, true, "A small task is paced whole");
            CheckState(State::STATE1_INTER_TASK_PACE);
            Drain(m_backlog, Class::HP);
        });
        Simulator::Schedule(MicroSeconds(52), [this]() {
            const bool intercepted = SubmitLocal(big);
            NS_TEST_ASSERT_MSG_EQ(intercepted, true, "The pacer owns the GPU copy");
            CheckState(State::STATE2_ADAPTIVE_SPLIT);
        });
        Simulator::Run();
        CheckState(State::STATE0_BYPASS);
        CheckCap(100);
        NS_TEST_ASSERT_MSG_GT(m_pacer->GetSplitChunkCount(), 1, "The GPU copy must be split");
        NS_TEST_ASSERT_MSG_EQ(m_dispatchedBytes, small + big, "Pacing must conserve task bytes");
        NS_TEST_ASSERT_MSG_EQ(m_completed.size(), 2, "Each paced task completes exactly once");
        NS_TEST_ASSERT_MSG_EQ(m_pacer->HasActiveWork(), false, "All GPU chunks must finish");
        NS_TEST_ASSERT_MSG_EQ(m_ctl->IsSampling(), false, "Controller must stop after pacing");
    }
};

class HostControllerTestSuite : public TestSuite
{
  public:
    HostControllerTestSuite()
        : TestSuite("ub-nexus-host-ctrl-test", Type::UNIT)
    {
        AddTestCase(new AttributionTest("Pure network contention causes zero writes", 0, true));
        AddTestCase(new AttributionTest("A 20 percent local share causes zero writes", 20, true));
        AddTestCase(new AttributionTest("Always-Yield caps even at zero local share", 0, false));
        AddTestCase(
            new AttributionTest("Always-Yield also caps at 20 percent local share", 20, false));
        AddTestCase(
            new DeficitTest("HP deficit of 10 Gb/s produces a cap of 50 Gb/s", true, 0, 5, 50));
        AddTestCase(new DeficitTest("Extreme deficit preserves the 20 Gb/s floor", true, 0, 48, 20));
        AddTestCase(new DeficitTest("Loop-1 confirmation precedes local yielding", false, 0, 5, 100));
        AddTestCase(new DeficitTest("Network LP must yield before local traffic", true, 20, 5, 100));
        AddTestCase(new DeficitTest("Local share alone cannot cap an unsaturated hop",
                                    true, 0, 5, 100, 10));
        AddTestCase(new DeficitTest("EnableHostYield disables the actuator",
                                    true, 0, 5, 100, 40, false));
        AddTestCase(new RecoveryTest(true));
        AddTestCase(new RecoveryTest(false));
        AddTestCase(new PacerIntegrationTest());
    }
};

HostControllerTestSuite g_hostControllerTest;

} // namespace
} // namespace ns3
