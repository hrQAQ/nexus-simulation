// SPDX-License-Identifier: GPL-2.0-only
#include "ns3/config.h"
#include "ns3/test.h"
#include "ns3/ub-cbfc.h"
#include "ns3/ub-dcqcn.h"
#include "ns3/ub-port.h"
#include "ns3/ub-switch-allocator.h"
#include "ns3/ub-utils.h"

namespace ns3
{
namespace
{

Ptr<Packet>
MakeIpv4Packet(uint8_t vl, uint32_t payload)
{
    UbIpBasedNetworkHeader network;
    UbDatalinkPacketHeader datalink;
    datalink.SetConfig(static_cast<uint8_t>(UbDatalinkHeaderConfig::PACKET_IPV4));
    datalink.SetPacketVL(vl);
    auto packet = Create<Packet>(payload);
    packet->AddHeader(network);
    packet->AddHeader(datalink);
    return packet;
}

Ptr<UbSwitch>
CreateRnic(FcType type, int32_t cells)
{
    Config::SetDefault("ns3::UbQueueManager::SharedPoolBytes", UintegerValue(1 << 20));
    Config::SetDefault("ns3::UbQueueManager::HeadroomPerPortBytes", UintegerValue(65536));
    utils::UbUtils::Get()->CreateNode({{0, "SWITCH", 2, "", ""}},
                                    {{0, {{0, {FcType::PFC_DYNAMIC, std::nullopt}},
                                          {1, {type, cells}}}}});
    return NodeList::GetNode(0)->GetObject<UbSwitch>();
}

class RnicSchedulingTest : public TestCase
{
  public:
    RnicSchedulingTest(std::string policy, bool single, bool canSkip)
        : TestCase(policy + (single ? " over shared VC0" : " over independent VL credits")),
          m_policy(policy),
          m_single(single),
          m_canSkip(canSkip)
    {
    }

  private:
    void DoRun() override
    {
        Config::SetDefault("ns3::UbSwitch::NexusRnicQueuePolicy", StringValue(m_policy));
        IntegerValue lanes;
        GlobalValue::GetValueByName("UB_VL_NUM", lanes);
        auto sw = CreateRnic(m_single ? FcType::CBFC_SINGLE_VC0 : FcType::CBFC,
                             m_single ? 1 : lanes.Get());
        auto pcie = DynamicCast<UbPort>(sw->GetObject<Node>()->GetDevice(1));
        auto allocator = DynamicCast<UbRoundRobinAllocator>(sw->GetAllocator());
        auto cbfc = DynamicCast<UbCbfc>(pcie->GetFlowControl());

        // The older LP head needs two cells. HP only needs one.
        sw->PushPacketToVoq(MakeIpv4Packet(7, 180), 1, 7, 0);
        sw->PushPacketToVoq(MakeIpv4Packet(1, 40), 1, 1, 0);
        auto candidate = allocator->SelectNextIngressQueue(pcie);
        NS_TEST_ASSERT_MSG_EQ(static_cast<bool>(candidate), m_canSkip,
                              "Only the VOQ scheduler can skip an ineligible head");
        if (candidate)
        {
            NS_TEST_ASSERT_MSG_EQ(candidate->GetIngressPriority(), 1, "HP remains eligible");
        }

        const bool debited = cbfc->CbfcConsumeCrd(MakeIpv4Packet(7, 40));
        NS_TEST_ASSERT_MSG_EQ(debited, true, "LP spends its last cell");
        candidate = allocator->SelectNextIngressQueue(pcie);
        NS_TEST_ASSERT_MSG_EQ(static_cast<bool>(candidate), !m_single,
                              "Zero shared credit blocks both VOQs, independent credit does not");
        if (candidate)
        {
            NS_TEST_ASSERT_MSG_EQ(candidate->GetIngressPriority(), 1, "Only HP has credit");
        }
    }

    void DoTeardown() override
    {
        Simulator::Destroy();
        Config::Reset();
    }

    std::string m_policy;
    const bool m_single;
    const bool m_canSkip;
};

class HostWideEcnTest : public TestCase
{
  public:
    HostWideEcnTest()
        : TestCase("HostCC marks both HP and LP when the RNIC PCIe credit is exhausted")
    {
    }

  private:
    void DoRun() override
    {
        BooleanValue oldEnabled;
        GlobalValue::GetValueByName("UB_CC_ENABLED", oldEnabled);
        GlobalValue::Bind("UB_CC_ENABLED", BooleanValue(true));
        Config::SetDefault("ns3::UbSwitchDcqcn::NetworkOnly", BooleanValue(true));
        Config::SetDefault("ns3::UbSwitchDcqcn::HostCcProbability", DoubleValue(1.0));

        auto sw = CreateRnic(FcType::CBFC_SINGLE_VC0, 1);
        auto cc = CreateObject<UbSwitchDcqcn>();
        cc->OnSwitchAttached(sw);
        auto pcie = DynamicCast<UbPort>(sw->GetObject<Node>()->GetDevice(1));
        auto cbfc = DynamicCast<UbCbfc>(pcie->GetFlowControl());

        auto checkMark = [&](uint8_t vl, uint8_t expected) {
            auto packet = MakeIpv4Packet(vl, 40);
            cc->OnSwitchPostEnqueue(0, 1, packet);
            UbDatalinkPacketHeader datalink;
            UbIpBasedNetworkHeader network;
            packet->RemoveHeader(datalink);
            packet->RemoveHeader(network);
            const uint8_t marked = network.GetMode() == 4 ? network.GetFecn() : 0;
            NS_TEST_EXPECT_MSG_EQ(marked, expected, "Host-wide ECN must ignore packet VL");
        };
        checkMark(1, 0);
        const bool debited = cbfc->CbfcConsumeCrd(MakeIpv4Packet(7, 40));
        NS_TEST_EXPECT_MSG_EQ(debited, true, "LP uses the only shared credit");
        checkMark(1, 1);
        checkMark(7, 1);
        GlobalValue::Bind("UB_CC_ENABLED", oldEnabled);
    }

    void DoTeardown() override
    {
        Simulator::Destroy();
        Config::Reset();
    }
};

class UbNexusBaselineTestSuite : public TestSuite
{
  public:
    UbNexusBaselineTestSuite()
        : TestSuite("ub-nexus-baseline-test", Type::UNIT)
    {
        AddTestCase(new RnicSchedulingTest("FIFO", true, false), TestCase::Duration::QUICK);
        AddTestCase(new RnicSchedulingTest("DOMAIN_RR", true, true), TestCase::Duration::QUICK);
        AddTestCase(new RnicSchedulingTest("DOMAIN_RR", false, true), TestCase::Duration::QUICK);
        AddTestCase(new HostWideEcnTest(), TestCase::Duration::QUICK);
    }
};

static UbNexusBaselineTestSuite g_ubNexusBaselineTestSuite;

} // namespace
} // namespace ns3
