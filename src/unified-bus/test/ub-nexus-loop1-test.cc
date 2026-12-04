// SPDX-License-Identifier: GPL-2.0-only
#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/enum.h"
#include "ns3/simulator.h"
#include "ns3/test.h"
#include "ns3/ub-nexus-loop1-controller.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <array>

using namespace ns3;

namespace
{

using Controller = UbNexusLoop1Controller;
using Mode = Controller::TriggerMode;

NexusDomainSnapshot
Snapshot(NexusDomainId d, uint64_t bytes, double growth = 0.0)
{
    NexusDomainSnapshot snap;
    snap.domainId = d;
    snap.totalQueueBytes = bytes;
    snap.queueGrowthBps = growth;
    return snap;
}

struct Fixture
{
    explicit Fixture(uint32_t domains = 1)
    {
        controller->Init(domains,
                         std::vector<Time>(domains, MicroSeconds(1)),
                         MakeCallback(&Fixture::IssueProbe, this),
                         MakeCallback(&Fixture::Wake, this));
    }

    ~Fixture()
    {
        controller->Dispose();
        Simulator::Destroy();
    }

    uint64_t IssueProbe(NexusDomainId d)
    {
        ++issued[d];
        return ++lastSent[d];
    }

    void Wake()
    {
        ++wakes;
    }

    void Sent(NexusDomainId d, uint64_t seq)
    {
        lastSent[d] = std::max(lastSent[d], seq);
        controller->OnProbeSent(d, seq);
    }

    void Reply(NexusDomainId d,
               uint64_t seq,
               Time rtt,
               uint64_t bytes,
               double credit = 0.4,
               double growth = 0.0)
    {
        Sent(d, seq);
        NexusProbeReply reply;
        reply.domainId = d;
        reply.probeSeq = seq;
        reply.rtt = rtt;
        controller->OnProbeReply(reply, Snapshot(d, bytes, growth), credit);
    }

    Ptr<Controller> controller = CreateObject<Controller>();
    std::array<uint64_t, 3> lastSent{};
    std::array<uint32_t, 3> issued{};
    uint32_t wakes{0};
};

class RttFloorTest : public TestCase
{
  public:
    RttFloorTest()
        : TestCase("D2H step, asymmetric RTT floor and static/RTT-only false alarms")
    {
    }

  private:
    void DoRun() override
    {
        Fixture adaptive;
        Fixture fixed;
        Fixture rttOnly;
        fixed.controller->SetAttribute("EnableRttFloor", BooleanValue(false));
        rttOnly.controller->SetAttribute("EnableRttFloor", BooleanValue(false));
        rttOnly.controller->SetAttribute("EnableDualGate", BooleanValue(false));

        for (auto* f : {&adaptive, &fixed, &rttOnly})
        {
            f->Reply(0, 1, MicroSeconds(1), 0);
        }
        for (uint64_t seq = 2; seq <= 65; ++seq)
        {
            for (auto* f : {&adaptive, &fixed, &rttOnly})
            {
                f->Reply(0, seq, MicroSeconds(5), 1024);
            }
            NS_TEST_ASSERT_MSG_EQ(adaptive.controller->IsDomainCongested(0),
                                  false,
                                  "Dual gate must reject every low-VOQ D2H sample");
            NS_TEST_ASSERT_MSG_EQ(fixed.controller->IsDomainCongested(0),
                                  false,
                                  "Dual gate also rejects a low VOQ with a static floor");
            if (seq >= 3)
            {
                NS_TEST_ASSERT_MSG_EQ(rttOnly.controller->IsDomainGated(0, 0.4),
                                      true,
                                      "RTT-only must falsely pause throughout D2H");
            }
        }
        const auto learned = adaptive.controller->GetRttFloor(0);
        NS_TEST_ASSERT_MSG_GT(learned, NanoSeconds(4800), "Sustained D2H must raise the floor");
        NS_TEST_ASSERT_MSG_LT(learned, MicroSeconds(5), "Rising floor follows slow EWMA");
        NS_TEST_ASSERT_MSG_EQ(fixed.controller->GetRttFloor(0),
                              MicroSeconds(1),
                              "Disabled floor remains the topology baseline");

        // Legitimate backlog briefly reaches the VOQ threshold while RTT still
        // consists of the same reverse-path delay.
        for (uint64_t seq = 66; seq <= 67; ++seq)
        {
            adaptive.Reply(0, seq, MicroSeconds(5), 8192);
            fixed.Reply(0, seq, MicroSeconds(5), 8192);
        }
        NS_TEST_ASSERT_MSG_EQ(adaptive.controller->GetRttFloor(0),
                              learned,
                              "Never train the floor on a backlogged VOQ");
        NS_TEST_ASSERT_MSG_EQ(adaptive.controller->IsDomainCongested(0),
                              false,
                              "Learned floor rejects reverse delay during a VOQ burst");
        NS_TEST_ASSERT_MSG_EQ(fixed.controller->IsDomainCongested(0),
                              true,
                              "The same burst is a false alarm with a static baseline");

        adaptive.Reply(0, 68, MicroSeconds(1), 0);
        NS_TEST_ASSERT_MSG_LT(adaptive.controller->GetRttFloor(0),
                              learned - NanoSeconds(900),
                              "One downward update removes 25 percent of the pollution");
        for (uint64_t seq = 69; seq <= 80; ++seq)
        {
            adaptive.Reply(0, seq, MicroSeconds(1), 0);
        }
        adaptive.Reply(0, 81, MicroSeconds(2), 8192);
        adaptive.Reply(0, 82, MicroSeconds(2), 8192);
        NS_TEST_ASSERT_MSG_EQ(adaptive.controller->IsDomainCongested(0),
                              true,
                              "Floor recovers sensitivity to forward congestion after D2H");
    }
};

class GateTest : public TestCase
{
  public:
    GateTest()
        : TestCase("Forward congestion, confirmation, hysteresis and VC0 drain guard")
    {
    }

  private:
    void DoRun() override
    {
        Fixture f(2);
        auto c = f.controller;
        c->OnDomainQueueUpdated(Snapshot(1, 1024), 0.4);
        f.Reply(0, 1, NanoSeconds(1600), 8192);
        f.Reply(0, 2, NanoSeconds(1601), 8192);
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0), false, "Strict RTT and two confirmations");
        f.Reply(0, 3, NanoSeconds(1601), 8191);
        f.Reply(0, 4, NanoSeconds(1601), 8192);
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0), false, "A failed gate resets confirmation");
        f.Reply(0, 5, NanoSeconds(1601), 8192);
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(0, 0.4), true, "Gate the confirmed culprit");
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(1, 0.4), false, "Healthy domain keeps VC0");
        NS_TEST_ASSERT_MSG_EQ(c->ShouldSendGatedKeepaliveProbe(0, 0.4),
                              true,
                              "Backlogged, gated domain needs a probe");
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(0, 0.50),
                              false,
                              "High backlog cannot self-lock drain at the reserve threshold");
        Simulator::Run();
        const auto wakes = f.wakes;
        c->OnVc0CreditRestored(0.5);
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(f.wakes, wakes + 1, "Credit recovery wakes TX immediately");
        NS_TEST_ASSERT_MSG_EQ(c->ShouldSendGatedKeepaliveProbe(0, 0.5),
                              false,
                              "A released domain needs no keepalive");

        c->SetAttribute("EnableVc0ReserveGate", BooleanValue(false));
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0), true, "Gate ablation preserves detection");
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(0, 0.01), false, "Gate ablation permits drain");
        f.Reply(0, 6, NanoSeconds(1421), 4096);
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0), true, "Inside the hysteresis band");
        f.Reply(0, 7, NanoSeconds(1420), 4096);
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0), false, "Inclusive RTT clear threshold");
    }
};

class TriggerModeTest : public TestCase
{
  public:
    TriggerModeTest()
        : TestCase("Four congestion trigger modes reproduce the muB1 signal combinations")
    {
    }

  private:
    void DoRun() override
    {
        for (const auto mode :
             {Mode::DUAL_GATE, Mode::RTT_ONLY, Mode::VOQ_ONLY, Mode::GLOBAL_CREDIT_OR})
        {
            Fixture f(3);
            auto c = f.controller;
            c->SetAttribute("TriggerMode", EnumValue(mode));
            c->SetAttribute("EnableRttFloor", BooleanValue(false));
            c->SetAttribute("EnableCreditRebound", BooleanValue(false));

            for (uint64_t seq = 1; seq <= 2; ++seq)
            {
                f.Reply(0, seq, MicroSeconds(5), 1024, 0.7);
                f.Reply(1, seq, MicroSeconds(1), 8192, 0.7);
                f.Reply(2, seq, MicroSeconds(1), 1024, 0.4);
            }
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0),
                                  (mode == Mode::RTT_ONLY),
                                  "Only RTT-only accepts a lone high RTT");
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(1),
                                  (mode == Mode::VOQ_ONLY || mode == Mode::GLOBAL_CREDIT_OR),
                                  "VOQ-only and the silicon OR baseline accept VOQ alone");
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(2),
                                  (mode == Mode::GLOBAL_CREDIT_OR),
                                  "Only the OR baseline leaks global pressure into a healthy domain");
        }
    }
};

class ProbeEpochTest : public TestCase
{
  public:
    ProbeEpochTest()
        : TestCase("Probe epochs reject stale flips, reuse outstanding sends and time out")
    {
    }

  private:
    void DoRun() override
    {
        for (const bool locked : {true, false})
        {
            Fixture f;
            auto c = f.controller;
            c->SetAttribute("EnableProbeEpochLock", BooleanValue(locked));
            c->SetAttribute("ConsecutiveExceedCount", UintegerValue(1));

            f.Sent(0, 10);
            f.Reply(0, 1, MicroSeconds(2), 8192);
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0), true, "Initial congestion");
            NS_TEST_ASSERT_MSG_EQ(f.issued[0], 0, "Use the latest already outstanding probe");
            for (uint64_t seq = 2; seq <= 7; ++seq)
            {
                const bool hot = seq % 2 != 0;
                f.Reply(0, seq, hot ? MicroSeconds(2) : MicroSeconds(1), 8192);
                NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0),
                                      (locked || hot),
                                      "Old alternating CplD replies flip only with the lock off");
            }
            f.Reply(0, 10, MicroSeconds(1), 8192);
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0), false, "Matching epoch can clear");
            NS_TEST_ASSERT_MSG_EQ(f.issued[0], (locked ? 1u : 0u), "No outstanding probe after clear");
            f.Reply(0, 8, MicroSeconds(2), 8192);
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0),
                                  !locked,
                                  "Late pre-clear reply cannot restore the alarm");
            Simulator::Schedule(MicroSeconds(20), [&f] {
                f.Reply(0, 9, MicroSeconds(2), 8192);
            });
            Simulator::Run();
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0),
                                  true,
                                  "A lost epoch probe cannot freeze state after the timeout");
        }
    }
};

class CreditReboundTest : public TestCase
{
  public:
    CreditReboundTest()
        : TestCase("Credit-rebound pauses one candidate, rotates and releases the innocent domain")
    {
    }

  private:
    void DoRun() override
    {
        Fixture f(2);
        auto c = f.controller;
        c->SetAttribute("Vc0CriticalRatio", DoubleValue(0.2));
        c->SetAttribute("ConsecutiveExceedCount", UintegerValue(1));

        f.Reply(0, 1, MicroSeconds(3), 8192, 0.2, 99);
        f.Reply(1, 1, MicroSeconds(2), 16384, 0.2, 50);
        NS_TEST_ASSERT_MSG_EQ(c->GetTieBreakerTriggerCount(), 0, "Critical threshold is strict");
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(1, 0.2),
                              false,
                              "Fallback always leaves one nonempty VOQ ungated");
        c->OnVc0CreditRestored(0.1);
        const auto firstTrialSeq = f.lastSent[0];
        NS_TEST_ASSERT_MSG_EQ(c->GetTieBreakerTriggerCount(), 1, "Two alarms below ThetaCrit");
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(0, 0.1),
                              true,
                              "Higher queue growth wins over higher depth");
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(1, 0.1), false, "Pause exactly the candidate");
        NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(0, 0.5), false, "High VC0 always permits drain");

        Simulator::Schedule(MicroSeconds(1), [this, &f, c, firstTrialSeq] {
            f.Reply(0, firstTrialSeq - 1, MicroSeconds(3), 8192, 0.12, 99);
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(0, 0.12), true, "Ignore pre-trial CplD");
            f.Reply(0, firstTrialSeq, MicroSeconds(3), 8192, 0.12, 99);
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(0, 0.12), false, "Release failed suspect");
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(1, 0.12), true, "Pause the next suspect");
        });
        Simulator::Schedule(MicroSeconds(2), [this, &f, c] {
            f.Reply(1, f.lastSent[1], MicroSeconds(2), 16384, 0.28, 50);
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(1, 0.28), true, "Keep true culprit gated");
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainCongested(0), false, "Clear innocent alarm");
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(0, 0.28), false, "Release innocent VOQ");
            NS_TEST_ASSERT_MSG_EQ(c->GetTieBreakerTriggerCount(),
                                  1,
                                  "Rotating a candidate is part of the same trial");
        });
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(Simulator::Now(), MicroSeconds(2), "Settling cancels the timeout");
    }
};

class CreditReboundTimeoutTest : public TestCase
{
  public:
    CreditReboundTimeoutTest()
        : TestCase("Lost trial replies expire without blocking all active domains or spinning")
    {
    }

  private:
    void DoRun() override
    {
        for (const bool enabled : {false, true})
        {
            Fixture f(2);
            auto c = f.controller;
            c->SetAttribute("ConsecutiveExceedCount", UintegerValue(1));
            c->SetAttribute("EnableCreditRebound", BooleanValue(enabled));
            f.Reply(0, 1, MicroSeconds(3), 8192, 0.1, 20);
            f.Reply(1, 1, MicroSeconds(2), 8192, 0.1, 10);
            NS_TEST_ASSERT_MSG_EQ(c->GetTieBreakerTriggerCount(),
                                  (enabled ? 1u : 0u),
                                  "Disabling rebound bypasses trials");
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(1, 0.1),
                                  false,
                                  "One of two fully alarmed domains must still drain");
            if (enabled)
            {
                Simulator::Schedule(MicroSeconds(4), [this, c] {
                    NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(0, 0.1),
                                          false,
                                          "Missing first reply releases candidate on timeout");
                    NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(1, 0.1),
                                          true,
                                          "Even without replies, try the next candidate once");
                });
            }
            Simulator::Run();
            NS_TEST_ASSERT_MSG_EQ(Simulator::Now(),
                                  (enabled ? MicroSeconds(6) : Seconds(0)),
                                  "Exhausted trials stop scheduling");
            NS_TEST_ASSERT_MSG_EQ(c->IsDomainBlocked(1, 0.1),
                                  false,
                                  "No attribution on failed trials, retain a drain path");
        }
    }
};

class Loop1TestSuite : public TestSuite
{
  public:
    Loop1TestSuite()
        : TestSuite("ub-nexus-loop1-test", Type::UNIT)
    {
        AddTestCase(new RttFloorTest, TestCase::Duration::QUICK);
        AddTestCase(new GateTest, TestCase::Duration::QUICK);
        AddTestCase(new TriggerModeTest, TestCase::Duration::QUICK);
        AddTestCase(new ProbeEpochTest, TestCase::Duration::QUICK);
        AddTestCase(new CreditReboundTest, TestCase::Duration::QUICK);
        AddTestCase(new CreditReboundTimeoutTest, TestCase::Duration::QUICK);
    }
};

static Loop1TestSuite g_loop1TestSuite;

} // namespace
