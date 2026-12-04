// SPDX-License-Identifier: GPL-2.0-only
#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/enum.h"
#include "ns3/packet.h"
#include "ns3/simulator.h"
#include "ns3/test.h"
#include "ns3/ub-ldst-packet-utils.h"
#include "ns3/ub-nexus-loop1-controller.h"
#include "ns3/ub-nexus-probe-engine.h"
#include "ns3/ub-nexus-topo-table.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <optional>
#include <vector>

using namespace ns3;

namespace
{

constexpr uint32_t RNIC = 10;
constexpr uint32_t DEST = 20;
constexpr uint32_t PORT = 1;
using Mode = NexusReversePollutionMode;

struct ProbeFixture
{
    ProbeFixture()
    {
        auto topo = CreateObject<UbNexusTopoTable>();
        for (NexusDomainId d = 0; d < 3; ++d)
        {
            NexusDomainInfo domain;
            domain.domainId = d;
            domain.destNodeId = DEST + d;
            domain.idleRttBase = MicroSeconds(1);
            domain.hops = {d};
            topo->AddManualDomainForTest(
                domain,
                {{d, RNIC, PORT, domain.destNodeId, PORT, DataRate("100Gbps"), NanoSeconds(500)}});
        }
        engine->Init(RNIC,
                     PORT,
                     topo,
                     MakeCallback(&ProbeFixture::OnReply, this),
                     MakeCallback(&ProbeFixture::InjectForward, this));
        engine->SetReverseProbeCallback(MakeCallback(&ProbeFixture::InjectReverse, this));
    }

    ~ProbeFixture()
    {
        engine->Dispose();
        if (controller)
        {
            controller->Dispose();
        }
        Simulator::Destroy();
    }

    void ConnectLoop1()
    {
        controller = CreateObject<UbNexusLoop1Controller>();
        controller->Init(
            1,
            {MicroSeconds(1)},
            MakeCallback(&UbNexusProbeEngine::IssueImmediateProbe, PeekPointer(engine)),
            Callback<void>());
        engine->TraceConnectWithoutContext(
            "ProbeSent",
            MakeCallback(&UbNexusLoop1Controller::OnProbeSent, PeekPointer(controller)));
    }

    void InjectForward(Ptr<Packet> packet)
    {
        UbNexusProbeTag tag;
        packet->PeekPacketTag(tag);
        requests.push_back(packet);
        sendTimes.push_back(Simulator::Now());
        if (dropForward)
        {
            return;
        }
        // A FIFO service seam models forward work already queued ahead of the
        // probe. The same engine builds and consumes the actual wire frames.
        const Time depart = std::max(Simulator::Now(), forwardBusyUntil);
        Simulator::Schedule(depart - Simulator::Now() + NanoSeconds(500),
                            &ProbeFixture::AtDestination,
                            this,
                            tag.destNodeId,
                            packet);
    }

    void AtDestination(uint32_t node, Ptr<Packet> packet)
    {
        if (localLoadBps)
        {
            engine->HandleForwardProbeAtDest(node, packet, *localLoadBps, PORT);
        }
        else
        {
            engine->HandleProbeArrivalAtDest(node, PORT, packet);
        }
    }

    void InjectReverse(uint32_t node, uint32_t ingressPort, Ptr<Packet> packet)
    {
        completions.push_back(packet);
        reverseNodes.push_back(node);
        reversePorts.push_back(ingressPort);
        Simulator::Schedule(NanoSeconds(500), &ProbeFixture::AtRnic, this, packet);
    }

    void AtRnic(Ptr<Packet> packet)
    {
        engine->HandleProbeReplyAtRnic(packet);
    }

    void OnReply(const NexusProbeReply& reply)
    {
        replies.push_back(reply);
        if (controller)
        {
            NexusDomainSnapshot snapshot;
            snapshot.domainId = reply.domainId;
            snapshot.totalQueueBytes = queueBytes;
            controller->OnProbeReply(reply, snapshot, 0.4);
            if (controller->IsDomainCongested(reply.domainId))
            {
                ++alarmedReplies;
            }
        }
    }

    Ptr<UbNexusProbeEngine> engine = CreateObject<UbNexusProbeEngine>();
    Ptr<UbNexusLoop1Controller> controller;
    bool dropForward{false};
    Time forwardBusyUntil;
    std::optional<double> localLoadBps;
    uint64_t queueBytes{0};
    uint32_t alarmedReplies{0};
    std::vector<Ptr<Packet>> requests;
    std::vector<Ptr<Packet>> completions;
    std::vector<Time> sendTimes;
    std::vector<uint32_t> reverseNodes;
    std::vector<uint32_t> reversePorts;
    std::vector<NexusProbeReply> replies;
};

class ProbePoolTest : public TestCase
{
  public:
    ProbePoolTest()
        : TestCase("Byte steps, domain and shared probe limits, timeout, and stale tag rejection")
    {
    }

  private:
    void DoRun() override
    {
        ProbeFixture f;
        f.engine->SetAttribute("ProbeTagPoolSize", UintegerValue(3));
        f.engine->SetAttribute("MaxInflightPerDomain", UintegerValue(2));
        f.dropForward = true;
        f.engine->OnBytesDispatched(0, 8191);
        NS_TEST_ASSERT_MSG_EQ(f.requests.size(), 0, "No partial byte step");
        f.engine->OnDataPacketDequeued(0, 8194);
        NS_TEST_ASSERT_MSG_EQ(f.requests.size(), 2, "One dispatch can cross multiple steps");
        f.engine->OnBytesDispatched(0, 8192);
        NS_TEST_ASSERT_MSG_EQ(f.requests.size(), 2, "Per-domain cap applies at the next boundary");
        f.engine->OnBytesDispatched(1, 16384);
        NS_TEST_ASSERT_MSG_EQ(f.requests.size(), 3, "All domains share the independent tag pool");
        NS_TEST_ASSERT_MSG_EQ(f.engine->IssueImmediateProbe(2), 0, "Pool has no spare tag");
        NS_TEST_ASSERT_MSG_EQ(f.replies.size(), 0, "Forward requests are deliberately dropped");

        UbNexusProbeTag forward;
        const bool tagged = f.requests.front()->PeekPacketTag(forward);
        NS_TEST_ASSERT_MSG_EQ(tagged, true, "Probe carries dedicated metadata");
        NS_TEST_ASSERT_MSG_EQ(f.requests.front()->GetSize(), 28, "28-byte MRd wire frame");
        NS_TEST_ASSERT_MSG_EQ(+forward.isReply, 0, "Forward request");
        NS_TEST_ASSERT_MSG_EQ(+forward.relaxedOrdering, 1, "RO is enabled");
        NS_TEST_ASSERT_MSG_EQ(forward.probeSeq, 1, "Sequence zero is reserved for failure");
        NS_TEST_ASSERT_MSG_EQ(f.engine->HandleProbeArrivalAtDest(DEST + 1, PORT, f.requests[0]),
                              false,
                              "Transit node leaves the request available for forwarding");
        NS_TEST_ASSERT_MSG_EQ(f.engine->HandleReplyAtRnic(Create<Packet>(28)),
                              false,
                              "An ordinary frame is not consumed");

        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(Simulator::Now(), MicroSeconds(50), "Default timeout is 50 us");
        NS_TEST_ASSERT_MSG_EQ(f.engine->GetStats(0).timedOut, 2, "Both domain zero tags expired");
        NS_TEST_ASSERT_MSG_EQ(f.engine->GetStats(1).timedOut, 1, "Other domain tag also expired");
        NS_TEST_ASSERT_MSG_EQ(f.engine->GetStats(0).inFlight, 0, "Timeout releases tags");

        f.dropForward = false;
        f.engine->OnBytesDispatched(0, 8190);
        NS_TEST_ASSERT_MSG_EQ(f.requests.size(), 3, "One byte remains in the dispatch phase");
        f.engine->OnBytesDispatched(0, 1);
        NS_TEST_ASSERT_MSG_EQ(f.requests.size(), 4, "No stale burst after pool recovery");
        UbNexusProbeTag reused;
        f.requests.back()->PeekPacketTag(reused);
        NS_TEST_ASSERT_MSG_EQ(reused.tagId, forward.tagId, "Timeout made the tag reusable");
        NS_TEST_ASSERT_MSG_EQ(reused.probeSeq, 3, "Only sent probes advance per-domain sequence");

        auto stale = f.requests.front()->Copy();
        stale->RemovePacketTag(forward);
        forward.isReply = 1;
        stale->AddPacketTag(forward);
        NS_TEST_ASSERT_MSG_EQ(f.engine->HandleReplyAtRnic(stale), true, "Consume stale completion");
        NS_TEST_ASSERT_MSG_EQ(f.engine->GetStats(0).inFlight, 1, "Stale reply cannot release tag");

        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(f.replies.size(), 1, "Only matching completion delivers a sample");
        NS_TEST_ASSERT_MSG_EQ(f.engine->GetStats(0).completed, 1, "Matching tag was reclaimed");
        NS_TEST_ASSERT_MSG_EQ(f.engine->GetStats(0).inFlight, 0, "No tag leak");
        NS_TEST_ASSERT_MSG_EQ(Simulator::Now(), MicroSeconds(51), "Completion removed its timeout");
        f.AtRnic(f.completions.front());
        NS_TEST_ASSERT_MSG_EQ(f.replies.size(), 1, "Duplicate completion cannot count twice");
    }
};

class ProbePollutionTest : public TestCase
{
  public:
    ProbePollutionTest()
        : TestCase("Wire routing, forward FIFO delay, four reverse models, bypass and RTT stats")
    {
    }

  private:
    void DoRun() override
    {
        ProbeFixture f;
        f.engine->SetDomainIdle(0, true);
        f.engine->IssueImmediateProbe(0);
        Simulator::Run();
        f.engine->SetDomainIdle(0, false);
        for (uint32_t delay = 1; delay <= 3; ++delay)
        {
            f.forwardBusyUntil = Simulator::Now() + MicroSeconds(delay);
            f.engine->IssueImmediateProbe(0);
            Simulator::Run();
        }

        f.engine->SetAttribute("ReversePollutionMode", EnumValue(Mode::CONSTANT));
        f.engine->IssueImmediateProbe(0);
        Simulator::Run();

        f.engine->SetAttribute("ReversePollutionMode", EnumValue(Mode::PERIODIC_BURST));
        f.engine->SetAttribute("BurstPeriod", TimeValue(MicroSeconds(20)));
        f.engine->SetAttribute("BurstDuration", TimeValue(MicroSeconds(3)));
        f.engine->SetAttribute("BurstDelay", TimeValue(MicroSeconds(6)));
        // Destination arrival exactly at the start, and at the exclusive end.
        Simulator::Schedule(NanoSeconds(19500) - Simulator::Now(),
                            [&f] { f.engine->IssueImmediateProbe(0); });
        Simulator::Schedule(NanoSeconds(22500) - Simulator::Now(),
                            [&f] { f.engine->IssueImmediateProbe(0); });
        Simulator::Run();

        f.engine->SetAttribute("ReversePollutionMode", EnumValue(Mode::D2H_LOAD_COUPLED));
        f.localLoadBps = 50e9;
        f.engine->IssueImmediateProbe(0);
        Simulator::Run();
        f.localLoadBps = 125e9;
        f.engine->IssueImmediateProbe(0);
        Simulator::Run();
        f.engine->SetAttribute("ReverseD2bBypass", BooleanValue(true));
        f.engine->IssueImmediateProbe(0);
        Simulator::Run();

        // The later unpolluted burst-boundary probe completes before the earlier one.
        const std::vector<Time> expected{MicroSeconds(1),
                                         MicroSeconds(2),
                                         MicroSeconds(3),
                                         MicroSeconds(4),
                                         MicroSeconds(5),
                                         MicroSeconds(1),
                                         MicroSeconds(7),
                                         MicroSeconds(3),
                                         MicroSeconds(5),
                                         MicroSeconds(1)};
        NS_TEST_ASSERT_MSG_EQ(f.replies.size(), expected.size(), "All probes complete");
        for (std::size_t i = 0; i < expected.size(); ++i)
        {
            NS_TEST_ASSERT_MSG_EQ(f.replies[i].rtt, expected[i], "RTT of reply " << i);
        }
        NS_TEST_ASSERT_MSG_EQ(f.reverseNodes.back(), DEST, "Reverse injector gets source node");
        NS_TEST_ASSERT_MSG_EQ(f.reversePorts.back(), PORT, "Reverse injector gets ingress port");

        auto wireReply = f.completions.back()->Copy();
        UbNexusProbeTag tag;
        wireReply->PeekPacketTag(tag);
        NS_TEST_ASSERT_MSG_EQ(+tag.isReply, 1, "CplD direction");
        NS_TEST_ASSERT_MSG_EQ(+tag.d2bBypass, 1, "Bypass intent carried to the reverse path");
        f.completions.front()->PeekPacketTag(tag);
        NS_TEST_ASSERT_MSG_EQ(+tag.d2bBypass, 0, "Default mirrors A100 completer");
        NS_TEST_ASSERT_MSG_EQ(wireReply->GetSize(), 28, "28-byte CplD wire frame");
        auto wireRequest = f.requests.front()->Copy();
        UbDatalinkPacketHeader dl;
        wireRequest->RemoveHeader(dl);
        const auto routeOut = RemoveLdstNetworkHeader(wireRequest, dl.GetConfig());
        wireReply->RemoveHeader(dl);
        const auto routeBack = RemoveLdstNetworkHeader(wireReply, dl.GetConfig());
        NS_TEST_ASSERT_MSG_EQ(routeOut.source.nodeId, RNIC, "Substrate sees RNIC source");
        NS_TEST_ASSERT_MSG_EQ(routeOut.destination.nodeId, DEST, "Substrate sees destination");
        NS_TEST_ASSERT_MSG_EQ(routeBack.source.nodeId, DEST, "CplD reverses the source");
        NS_TEST_ASSERT_MSG_EQ(routeBack.destination.nodeId, RNIC, "CplD routes to the RNIC");
        const auto stats = f.engine->GetStats(0);
        NS_TEST_ASSERT_MSG_EQ(stats.sent, 10, "Send counter");
        NS_TEST_ASSERT_MSG_EQ(stats.completed, 10, "Completion counter");
        NS_TEST_ASSERT_MSG_EQ(stats.timedOut, 0, "No spurious timeout");
        NS_TEST_ASSERT_MSG_EQ(stats.minIdleRtt.value_or(Time()),
                              MicroSeconds(1),
                              "Idle calibration");
        NS_TEST_ASSERT_MSG_EQ(stats.p50Rtt, MicroSeconds(3), "Nearest-rank P50");
        NS_TEST_ASSERT_MSG_EQ(stats.p99Rtt, MicroSeconds(7), "Nearest-rank P99");
    }
};

class ProbeGatedTest : public TestCase
{
  public:
    ProbeGatedTest()
        : TestCase("Gated probes stop on ungate, queue drain, and disposal")
    {
    }

  private:
    void DoRun() override
    {
        ProbeFixture f;
        f.engine->EnsureGatedKeepalive(0, true);
        f.engine->EnsureGatedKeepalive(0, true);
        Simulator::Schedule(NanoSeconds(5500), [&f] { f.engine->EnsureGatedKeepalive(0, false); });
        Simulator::Schedule(MicroSeconds(8), [&f] { f.engine->EnsureGatedKeepalive(0, true); });
        Simulator::Schedule(MicroSeconds(11), [&f] {
            const bool gated = true;
            const uint64_t queuedBytes = 0;
            f.engine->EnsureGatedKeepalive(0, gated && queuedBytes > 0);
        });
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(f.sendTimes.size(), 3, "No repeated or idle timers");
        NS_TEST_ASSERT_MSG_EQ(f.sendTimes[0], MicroSeconds(2), "First gated probe");
        NS_TEST_ASSERT_MSG_EQ(f.sendTimes[1], MicroSeconds(4), "Only one timer per domain");
        NS_TEST_ASSERT_MSG_EQ(f.sendTimes[2], MicroSeconds(10), "New demand can rearm");
        NS_TEST_ASSERT_MSG_EQ(Simulator::Now(), MicroSeconds(11), "Run terminates after drain");

        f.engine->SetAttribute("ReversePollutionMode", EnumValue(Mode::CONSTANT));
        f.engine->EnsureGatedKeepalive(0, true);
        f.engine->IssueImmediateProbe(0);
        Simulator::Schedule(MicroSeconds(1), [&f] { f.engine->Dispose(); });
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(Simulator::Now(), MicroSeconds(12), "Dispose removes all timers");
        NS_TEST_ASSERT_MSG_EQ(f.completions.size(), 3, "No completion after dispose");
    }
};

class ProbeLoop1Test : public TestCase
{
  public:
    ProbeLoop1Test()
        : TestCase("Loop-1 learns a 4-us reverse step and fences out a reordered older CplD")
    {
    }

  private:
    void DoRun() override
    {
        ProbeFixture f;
        f.ConnectLoop1();
        f.engine->IssueImmediateProbe(0);
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(f.controller->GetRttFloor(0), MicroSeconds(1), "Initial idle RTT");

        f.engine->SetAttribute("ReversePollutionMode", EnumValue(Mode::CONSTANT));
        for (uint32_t i = 0; i < 128; ++i)
        {
            f.engine->OnBytesDispatched(0, 8192);
            Simulator::Run();
        }
        NS_TEST_ASSERT_MSG_EQ(f.controller->GetLastRtt(0), MicroSeconds(5), "4-us reverse step");
        NS_TEST_ASSERT_MSG_EQ_TOL(f.controller->GetRttFloor(0).GetNanoSeconds(),
                                  5000,
                                  10,
                                  "Floor converges to the inflated RTT with an empty VOQ");

        f.queueBytes = 8192;
        for (uint32_t i = 0; i < 2; ++i)
        {
            f.engine->IssueImmediateProbe(0);
            Simulator::Run();
        }
        NS_TEST_ASSERT_MSG_EQ(f.alarmedReplies, 0, "No alarm from pure reverse pollution");

        // Two probes see a 4-us forward backlog. While they are in flight, send
        // two low-RTT probes so the earlier of those is behind the new epoch.
        const Time start = Simulator::Now();
        constexpr uint32_t EXPECTED_HIGH_RTT_US = 9;
        f.forwardBusyUntil = start + MicroSeconds(4);
        f.engine->IssueImmediateProbe(0);
        Simulator::Schedule(MicroSeconds(1), [&f] {
            f.forwardBusyUntil = Simulator::Now() + MicroSeconds(4);
            f.engine->IssueImmediateProbe(0);
        });
        Simulator::Schedule(MicroSeconds(6), [&f] { f.engine->IssueImmediateProbe(0); });
        Simulator::Schedule(NanoSeconds(9500), [&f] { f.engine->IssueImmediateProbe(0); });
        Simulator::Schedule(NanoSeconds(10500), [&] {
            NS_TEST_ASSERT_MSG_EQ(f.controller->IsDomainGated(0, 0.4),
                                  true,
                                  "Real forward backlog activates the gate");
        });
        Simulator::Schedule(MicroSeconds(12), [&] {
            NS_TEST_ASSERT_MSG_EQ(f.replies.back().rtt, MicroSeconds(5), "Older reply arrives");
            NS_TEST_ASSERT_MSG_EQ(f.controller->GetLastRtt(0),
                                  MicroSeconds(EXPECTED_HIGH_RTT_US),
                                  "Older CplD cannot change the epoch RTT or clear the gate");
            NS_TEST_ASSERT_MSG_EQ(f.controller->IsDomainGated(0, 0.4), true, "Gate stays locked");
        });
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(f.controller->IsDomainGated(0, 0.4),
                              false,
                              "Fresh epoch CplD clears the gate");
        NS_TEST_ASSERT_MSG_EQ(f.controller->GetLastRtt(0), MicroSeconds(5), "Fresh RTT accepted");
        NS_TEST_ASSERT_MSG_EQ(f.engine->GetStats(0).timedOut,
                              0,
                              "Epoch traffic reclaimed its tags");
    }
};

class ProbeTestSuite : public TestSuite
{
  public:
    ProbeTestSuite()
        : TestSuite("ub-nexus-probe-test", Type::UNIT)
    {
        AddTestCase(new ProbePoolTest, TestCase::Duration::QUICK);
        AddTestCase(new ProbePollutionTest, TestCase::Duration::QUICK);
        AddTestCase(new ProbeGatedTest, TestCase::Duration::QUICK);
        AddTestCase(new ProbeLoop1Test, TestCase::Duration::QUICK);
    }
};

static ProbeTestSuite g_probeTestSuite;

} // namespace
