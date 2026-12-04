// SPDX-License-Identifier: GPL-2.0-only
#include "ub-node-test-fixture.h"

#include "ns3/boolean.h"
#include "ns3/config.h"
#include "ns3/enum.h"
#include "ns3/global-value.h"
#include "ns3/ipv4-header.h"
#include "ns3/simulator.h"
#include "ns3/string.h"
#include "ns3/test.h"
#include "ns3/ub-dcqcn.h"
#include "ns3/ub-function.h"
#include "ns3/ub-link.h"
#include "ns3/ub-nexus-loop2-direct-cnp.h"
#include "ns3/ub-tp-connection-manager.h"
#include "ns3/ub-transport-channel-manager.h"
#include "ns3/udp-header.h"

namespace ns3
{
namespace
{

NexusCnpTriggerMeta
MakeFlow(NexusDomainId domainId, NexusTrafficClass trafficClass = NexusTrafficClass::LP)
{
    NexusCnpTriggerMeta meta;
    meta.flow = {0x0a000001, 0x0a000002, 17, 29, 7};
    meta.domainId = domainId;
    meta.trafficClass = trafficClass;
    return meta;
}

NexusDomainSnapshot
MakeSnapshot(NexusDomainId domainId, uint64_t queueBytes, uint64_t budget = 100000)
{
    NexusDomainSnapshot snapshot;
    snapshot.domainId = domainId;
    snapshot.totalQueueBytes = queueBytes;
    snapshot.dtMaxBytes = budget;
    return snapshot;
}

bool
Congested(NexusDomainId)
{
    return true;
}

bool
Clear(NexusDomainId)
{
    return false;
}

void
IgnoreCnp(Ptr<Packet>, uint8_t)
{
}

Ptr<UbNexusLoop2DirectCnp>
MakeEngine()
{
    auto engine = CreateObject<UbNexusLoop2DirectCnp>();
    engine->Init({}, MakeCallback(&IgnoreCnp));
    engine->SetAttribute("DirectCnpMinInterval", TimeValue(Seconds(0)));
    engine->AssignStreams(13);
    return engine;
}

class Loop2ZonesTest : public TestCase
{
  public:
    Loop2ZonesTest()
        : TestCase("Dynamic thresholds, LP RED, Dual-Gate, and HP critical guard")
    {
    }

  private:
    void DoRun() override
    {
        const auto engine = MakeEngine();
        const auto thresholds = engine->ComputeThresholds(100000);
        NS_TEST_ASSERT_MSG_EQ(thresholds.kMin, 20000, "RED starts at 20 percent");
        NS_TEST_ASSERT_MSG_EQ(thresholds.kMax, 65000, "RED saturates at 65 percent");
        NS_TEST_ASSERT_MSG_EQ(thresholds.kCrit, 85000, "Critical guard starts at 85 percent");
        const auto larger = engine->ComputeThresholds(200000);
        NS_TEST_ASSERT_MSG_EQ(larger.kMin, 40000, "RED rescales with DT");
        NS_TEST_ASSERT_MSG_EQ(larger.kMax, 130000, "RED saturation rescales with DT");
        NS_TEST_ASSERT_MSG_EQ(larger.kCrit, 170000, "Critical guard rescales with DT");
        const auto floor = engine->ComputeThresholds(50000);
        NS_TEST_ASSERT_MSG_EQ(floor.kMin, 16384, "Kmin honors the floor");
        const auto smallest = engine->ComputeThresholds(4);
        NS_TEST_ASSERT_MSG_EQ(smallest.kMin, 1, "The floor is capped by the budget");
        NS_TEST_ASSERT_MSG_EQ(smallest.kMax, 2, "Three thresholds remain strictly ordered");
        NS_TEST_ASSERT_MSG_EQ(smallest.kCrit, 3, "The critical threshold stays inside the budget");

        const auto lp = MakeFlow(1);
        const auto hp = MakeFlow(1, NexusTrafficClass::HP);
        auto check = [this, &engine](const NexusCnpTriggerMeta& meta,
                                     uint64_t bytes,
                                     bool gated,
                                     bool expected,
                                     const char* message) {
            const bool emitted =
                engine->EvaluateAndMaybeEmit(meta,
                                             {MakeSnapshot(1, bytes)},
                                             gated ? Congested : Clear,
                                             0);
            NS_TEST_ASSERT_MSG_EQ(emitted, expected, message);
        };

        check(lp, thresholds.kMin - 1, true, false, "Microbursts emit no CNP");
        check(lp, thresholds.kMin, true, false, "At Kmin, local RED is zero");
        check(lp, thresholds.kMax, false, false, "Dual-Gate blocks unconfirmed local pressure");
        check(hp, thresholds.kCrit - 1, true, false, "Normal RED protects HP");
        check(lp, thresholds.kMax, true, true, "At Kmax, LP RED always emits");
        check(hp, thresholds.kCrit, false, true, "At Kcrit, HP bypasses Dual-Gate");
        check(lp, thresholds.kCrit, false, true, "Critical guard also covers LP");
        NS_TEST_ASSERT_MSG_EQ(engine->GetEmittedHpCnpCount(), 1, "Count HP notifications");
        NS_TEST_ASSERT_MSG_EQ(engine->GetEmittedLpCnpCount(), 2, "Count LP notifications");

        engine->SetAttribute("EnableHpCritGuard", BooleanValue(false));
        check(hp, thresholds.kCrit, true, false, "HP guard can be disabled");
        engine->SetAttribute("RequireDualGateConfirmation", BooleanValue(false));
        check(lp, thresholds.kMax, false, true, "Without Dual-Gate, LP uses queue pressure");
        engine->SetAttribute("EnableDirectCnp", BooleanValue(false));
        engine->SetAttribute("EnableHpCritGuard", BooleanValue(true));
        check(hp, thresholds.kCrit, true, false, "Global switch disables emergency emission");
        check(lp, thresholds.kMax, true, false, "Global switch disables normal emission");

        constexpr uint32_t trials = 2048;
        const auto sample = [&lp](uint64_t bytes) {
            // Replay the same random stream at each depth to compare the RED probabilities.
            const auto sampler = MakeEngine();
            const std::vector<NexusDomainSnapshot> snapshots{MakeSnapshot(1, bytes)};
            uint32_t count = 0;
            for (uint32_t i = 0; i < trials; ++i)
            {
                count += sampler->EvaluateAndMaybeEmit(lp, snapshots, Congested, 0);
            }
            return static_cast<double>(count) / trials;
        };
        const auto low = sample(31250);
        const auto mid = sample(42500);
        const auto high = sample(53750);
        NS_TEST_ASSERT_MSG_EQ_TOL(low, 0.25, 0.05, "RED at one quarter of its range");
        NS_TEST_ASSERT_MSG_EQ_TOL(mid, 0.50, 0.05, "RED at the midpoint of its range");
        NS_TEST_ASSERT_MSG_EQ_TOL(high, 0.75, 0.05, "RED at three quarters of its range");
        NS_TEST_ASSERT_MSG_LT(low, mid, "RED probability increases with queue depth");
        NS_TEST_ASSERT_MSG_LT(mid, high, "RED probability continues to increase");
        Simulator::Destroy();
    }
};

class Loop2SharedHopTest : public TestCase
{
  public:
    Loop2SharedHopTest()
        : TestCase("Shared-hop linkage affects only LP on the saturated downstream hop")
    {
    }

  private:
    void DoRun() override
    {
        constexpr uint64_t sharedHop = 1u << 3;
        constexpr uint64_t unrelatedHop = 1u << 4;
        const auto engine = MakeEngine();
        engine->Init(
            [=](NexusDomainId domain) {
                return domain == 1 || domain == 2 ? sharedHop : unrelatedHop;
            },
            MakeCallback(&IgnoreCnp));

        const std::vector<NexusDomainSnapshot> snapshots{MakeSnapshot(1, 65000),
                                                         MakeSnapshot(2, 20000),
                                                         MakeSnapshot(3, 65000),
                                                         MakeSnapshot(4, 19999)};
        const auto blockedDomain = [](NexusDomainId domain) { return domain == 1; };

        const auto evaluate = [this, &engine, &snapshots](NexusDomainId domain,
                                                         NexusTrafficClass trafficClass,
                                                         bool (*gate)(NexusDomainId),
                                                         uint64_t mask,
                                                         bool expected) {
            const bool emitted =
                engine->EvaluateAndMaybeEmit(MakeFlow(domain, trafficClass), snapshots, gate, mask);
            NS_TEST_ASSERT_MSG_EQ(emitted, expected, "Unexpected linkage for domain " << domain);
        };
        evaluate(2, NexusTrafficClass::LP, blockedDomain, 0, true);
        evaluate(3, NexusTrafficClass::LP, blockedDomain, sharedHop, false);
        evaluate(2, NexusTrafficClass::HP, blockedDomain, sharedHop, false);
        evaluate(2, NexusTrafficClass::LP, Clear, 0, false);
        evaluate(2, NexusTrafficClass::LP, Clear, unrelatedHop, false);
        evaluate(2, NexusTrafficClass::LP, Clear, sharedHop, true);
        evaluate(4, NexusTrafficClass::LP, Clear, unrelatedHop, false);

        engine->SetAttribute("EnableSharedHopLinkage", BooleanValue(false));
        evaluate(2, NexusTrafficClass::LP, blockedDomain, sharedHop, false);
        Simulator::Destroy();
    }
};

class Loop2IntervalTest : public TestCase
{
  public:
    Loop2IntervalTest()
        : TestCase("Per-flow interval suppresses repeated CNPs up to the exact boundary")
    {
    }

  private:
    void DoRun() override
    {
        const auto engine = CreateObject<UbNexusLoop2DirectCnp>();
        engine->Init({}, MakeCallback(&IgnoreCnp));
        TimeValue defaultInterval;
        engine->GetAttribute("DirectCnpMinInterval", defaultInterval);
        NS_TEST_ASSERT_MSG_EQ(defaultInterval.Get(), MicroSeconds(50), "Default DCQCN interval");
        engine->SetAttribute("DirectCnpMinInterval", TimeValue(MicroSeconds(15)));

        const auto lp = MakeFlow(1);
        auto other = lp;
        ++other.flow.srcTpn;
        auto hp = lp;
        hp.trafficClass = NexusTrafficClass::HP;

        const auto evaluate = [this, engine](const NexusCnpTriggerMeta& meta, bool expected) {
            const bool emitted =
                engine->EvaluateAndMaybeEmit(meta, {MakeSnapshot(1, 85000)}, Congested, 0);
            NS_TEST_ASSERT_MSG_EQ(emitted, expected, "Unexpected CNP at " << Simulator::Now());
        };
        evaluate(lp, true);
        evaluate(hp, false);
        evaluate(other, true);
        Simulator::Schedule(MicroSeconds(15) - NanoSeconds(1), [&] { evaluate(lp, false); });
        Simulator::Schedule(MicroSeconds(15), [&] { evaluate(hp, true); });
        Simulator::Schedule(MicroSeconds(15) + NanoSeconds(1), [&] { evaluate(lp, false); });
        Simulator::Schedule(MicroSeconds(30), [&] { evaluate(lp, true); });
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(engine->GetEmittedHpCnpCount(), 1, "Only one HP CNP escaped");
        NS_TEST_ASSERT_MSG_EQ(engine->GetEmittedLpCnpCount(), 3, "Other flow has a separate interval");
        Simulator::Destroy();
    }
};

// The RNIC-facing link receives a real URMA WRITE frame. Inject the resulting CNP at the
// sender's normal switch ingress so that transport resolution and host DCQCN both run.
class Loop2DcqcnWireTest : public TestCase
{
  public:
    Loop2DcqcnWireTest()
        : TestCase("Direct-CNP from a real URMA frame cuts the DCQCN sender from 100 to 50 Gbps")
    {
    }

  private:
    void DoRun() override
    {
        Config::Reset();
        Config::SetDefault("ns3::UbSwitch::FlowControl", EnumValue(FcType::PFC_FIXED));
        GlobalValue::Bind("UB_CC_ENABLED", BooleanValue(true));
        GlobalValue::Bind("UB_CC_ALGO", StringValue("DCQCN"));
        Config::SetDefault("ns3::UbHostDcqcn::LineRate", DataRateValue(DataRate("100Gbps")));
        Config::SetDefault("ns3::UbHostDcqcn::InitialRate", DataRateValue(DataRate("100Gbps")));

        auto sender = CreateObject<Node>();
        auto rnic = CreateObject<Node>();
        auto receiver = CreateObject<Node>();
        InitNode(sender, UB_DEVICE, 1);
        InitNode(rnic, UB_SWITCH, 2);
        InitNode(receiver, UB_DEVICE, 2);
        m_senderPort = DynamicCast<UbPort>(sender->GetDevice(0));
        auto rnicNetPort = DynamicCast<UbPort>(rnic->GetDevice(0));
        auto rnicDevicePort = DynamicCast<UbPort>(rnic->GetDevice(1));
        auto receiverPort = DynamicCast<UbPort>(receiver->GetDevice(1));
        auto netLink = CreateObject<UbLink>();
        m_senderPort->Attach(netLink);
        rnicNetPort->Attach(netLink);
        auto deviceLink = CreateObject<UbLink>();
        rnicDevicePort->Attach(deviceLink);
        receiverPort->Attach(deviceLink);
        AddShortestRoute(sender, receiver->GetId(), 1, 0);
        AddShortestRoute(rnic, receiver->GetId(), 1, 1);
        AddShortestRoute(rnic, sender->GetId(), 0, 0);
        AddShortestRoute(receiver, sender->GetId(), 0, 1);

        constexpr uint32_t senderTpn = 17;
        constexpr uint32_t receiverTpn = 29;
        constexpr uint8_t vl = 7;
        constexpr uint32_t jettyId = 0;
        Connection connection;
        connection.ownerNodeId = sender->GetId();
        connection.node1 = sender->GetId();
        connection.port1 = 0;
        connection.tpn1 = senderTpn;
        connection.node2 = receiver->GetId();
        connection.port2 = 1;
        connection.tpn2 = receiverTpn;
        connection.priority = vl;
        connection.metrics = 0;

        auto senderCtrl = sender->GetObject<UbController>();
        auto receiverCtrl = receiver->GetObject<UbController>();
        senderCtrl->GetTpConnManager()->AddUnilateralConnection(connection, sender->GetId());
        receiverCtrl->GetTpConnManager()->AddUnilateralConnection(connection, receiver->GetId());
        auto senderManager = senderCtrl->GetTransportChannelManager();
        auto receiverManager = receiverCtrl->GetTransportChannelManager();
        m_senderCc = DynamicCast<UbHostDcqcn>(UbCongestionControl::Create(UB_DEVICE));
        NS_TEST_ASSERT_MSG_NE(m_senderCc, nullptr, "Install a real DCQCN sender");
        const bool txCreated = senderManager->CreateTp(
            sender->GetId(), receiver->GetId(), 0, 1, vl, senderTpn, receiverTpn, m_senderCc);
        const bool rxCreated = receiverManager->CreateTp(receiver->GetId(),
                                                         sender->GetId(),
                                                         1,
                                                         0,
                                                         vl,
                                                         receiverTpn,
                                                         senderTpn,
                                                         UbCongestionControl::Create(UB_DEVICE));
        NS_TEST_ASSERT_MSG_EQ(txCreated, true, "Create sender TP");
        NS_TEST_ASSERT_MSG_EQ(rxCreated, true, "Create receiver TP");

        auto function = senderCtrl->GetUbFunction();
        function->CreateJetty(sender->GetId(), receiver->GetId(), jettyId);
        const bool bound = senderCtrl->GetUbTransaction()->JettyBindTp(
            sender->GetId(), receiver->GetId(), jettyId, false, {senderTpn});
        NS_TEST_ASSERT_MSG_EQ(bound, true, "Bind WQE submissions to the real sender TP");
        function->GetJetty(jettyId)->SetClientCallback(
            MakeCallback(&Loop2DcqcnWireTest::OnWriteComplete, this));

        m_rnicIp = NodeIdToIp(rnic->GetId(), 0);
        m_engine = CreateObject<UbNexusLoop2DirectCnp>();
        m_engine->Init({}, MakeCallback(&Loop2DcqcnWireTest::ReceiveCnpAtSender, this));
        const bool connected = rnicNetPort->TraceConnectWithoutContext(
            "PktRcvNotify", MakeCallback(&Loop2DcqcnWireTest::OnRnicReceive, this));
        NS_TEST_ASSERT_MSG_EQ(connected, true, "Observe the real data packet at the RNIC port");
        auto wqe = function->CreateWqe(
            sender->GetId(), receiver->GetId(), 256, 1, UbTransactionOpcode::WRITE);
        Simulator::ScheduleNow(&UbFunction::PushWqeToJetty, function, wqe, jettyId);
        Simulator::Stop(MicroSeconds(10));
        Simulator::Run();

        NS_TEST_ASSERT_MSG_EQ(m_engine->GetEmittedLpCnpCount(), 1, "One LP data frame triggered");
        NS_TEST_ASSERT_MSG_EQ(m_cnpCount, 1, "CNP was delivered through the sender switch");
        NS_TEST_ASSERT_MSG_EQ(m_writeCompleted, true, "The original WRITE still completed");
        Simulator::Destroy();
        Config::Reset();
        m_engine = nullptr;
        m_senderPort = nullptr;
        m_senderCc = nullptr;
    }

    void OnRnicReceive(Ptr<Packet> received)
    {
        auto frame = received->Copy();
        UbDatalinkPacketHeader dl;
        frame->PeekHeader(dl);
        if (dl.GetConfig() != static_cast<uint8_t>(UbDatalinkHeaderConfig::PACKET_IPV4))
        {
            return;
        }
        frame->RemoveHeader(dl);
        UbIpBasedNetworkHeader network;
        Ipv4Header ip;
        UdpHeader udp;
        UbTransportHeader transport;
        frame->RemoveHeader(network);
        frame->RemoveHeader(ip);
        frame->RemoveHeader(udp);
        frame->RemoveHeader(transport);
        if (transport.GetTPOpcode() != static_cast<uint8_t>(TpOpcode::TP_OPCODE_RELIABLE_TA))
        {
            return;
        }

        m_meta.flow = {ip.GetSource().Get(),
                       ip.GetDestination().Get(),
                       transport.GetSrcTpn(),
                       transport.GetDestTpn(),
                       dl.GetPacketVL()};
        m_meta.udpSport = udp.GetSourcePort();
        m_meta.udpDport = udp.GetDestinationPort();
        m_meta.routingType = dl.GetRoutingType();
        m_meta.domainId = 1;
        NS_TEST_ASSERT_MSG_EQ(m_meta.flow.vl, 7, "Data uses a non-default VL");
        NS_TEST_ASSERT_MSG_NE(m_meta.udpSport, m_meta.udpDport, "Distinct UDP ports test reversal");
        NS_TEST_ASSERT_MSG_NE(ip.GetDestination(), m_rnicIp, "Device and RNIC IPs differ");
        const bool emitted =
            m_engine->EvaluateAndMaybeEmit(m_meta, {MakeSnapshot(1, 65000)}, Congested, 0);
        NS_TEST_ASSERT_MSG_EQ(emitted, true, "Confirmed LP congestion should emit a CNP");
    }

    void ReceiveCnpAtSender(Ptr<Packet> packet, uint8_t vl)
    {
        auto frame = packet->Copy();
        UbDatalinkPacketHeader dl;
        UbIpBasedNetworkHeader network;
        Ipv4Header ip;
        UdpHeader udp;
        UbTransportHeader transport;
        UbCnpExtTph cnp;
        frame->RemoveHeader(dl);
        frame->RemoveHeader(network);
        frame->RemoveHeader(ip);
        frame->RemoveHeader(udp);
        frame->RemoveHeader(transport);
        frame->RemoveHeader(cnp);
        NS_TEST_ASSERT_MSG_EQ(vl, m_meta.flow.vl, "Emitter uses the original packet VL");
        NS_TEST_ASSERT_MSG_EQ(dl.GetPacketVL(), m_meta.flow.vl, "Header preserves the original VL");
        NS_TEST_ASSERT_MSG_EQ(ip.GetSource().Get(), m_meta.flow.dstIp, "CNP source is device IP");
        NS_TEST_ASSERT_MSG_EQ(ip.GetDestination().Get(),
                              m_meta.flow.srcIp,
                              "CNP destination is sender IP");
        NS_TEST_ASSERT_MSG_EQ(udp.GetSourcePort(), m_meta.udpDport, "Reverse UDP source");
        NS_TEST_ASSERT_MSG_EQ(udp.GetDestinationPort(), m_meta.udpSport, "Reverse UDP destination");
        NS_TEST_ASSERT_MSG_EQ(transport.GetSrcTpn(), m_meta.flow.dstTpn, "Reverse source TPN");
        NS_TEST_ASSERT_MSG_EQ(transport.GetDestTpn(), m_meta.flow.srcTpn, "Reverse destination TPN");
        NS_TEST_ASSERT_MSG_EQ(transport.GetTPOpcode(),
                              static_cast<uint8_t>(TpOpcode::TP_OPCODE_CNP),
                              "Standard CNP opcode");
        NS_TEST_ASSERT_MSG_EQ(cnp.GetEcn(), 1, "CNP sets ECN");
        NS_TEST_ASSERT_MSG_EQ(cnp.GetLocation(), false, "CNP uses network-side location");
        NS_TEST_ASSERT_MSG_EQ(frame->GetSize(), 0, "CNP contains only headers");

        const auto before = m_senderCc->GetCurrentRateForTest().GetBitRate();
        m_senderPort->GetNode()->GetObject<UbSwitch>()->SwitchHandlePacket(m_senderPort, packet);
        ++m_cnpCount;
        const auto after = m_senderCc->GetCurrentRateForTest().GetBitRate();
        NS_TEST_ASSERT_MSG_EQ(before, 100000000000ULL, "Active sender starts at line rate");
        NS_TEST_ASSERT_MSG_EQ(after, before / 2, "First CNP reduces rate by 1 - alpha/2, alpha=1");
    }

    void OnWriteComplete(uint32_t, uint32_t)
    {
        m_writeCompleted = true;
    }

    Ptr<UbNexusLoop2DirectCnp> m_engine;
    Ptr<UbPort> m_senderPort;
    Ptr<UbHostDcqcn> m_senderCc;
    Ipv4Address m_rnicIp;
    NexusCnpTriggerMeta m_meta;
    uint32_t m_cnpCount{0};
    bool m_writeCompleted{false};
};

class Loop2Suite : public TestSuite
{
  public:
    Loop2Suite()
        : TestSuite("ub-nexus-loop2-test", Type::UNIT)
    {
        AddTestCase(new Loop2ZonesTest, TestCase::Duration::QUICK);
        AddTestCase(new Loop2SharedHopTest, TestCase::Duration::QUICK);
        AddTestCase(new Loop2IntervalTest, TestCase::Duration::QUICK);
        AddTestCase(new Loop2DcqcnWireTest, TestCase::Duration::QUICK);
    }
};

static Loop2Suite g_loop2Suite;

} // namespace
} // namespace ns3
