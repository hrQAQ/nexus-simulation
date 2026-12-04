// SPDX-License-Identifier: GPL-2.0-only

#include "ns3/config.h"
#include "ns3/test.h"
#include "ns3/ub-cbfc.h"
#include "ns3/ub-port.h"
#include "ns3/ub-utils.h"

#include <fstream>

namespace ns3
{
namespace
{

Ptr<UbPort>
GetPort(uint32_t node, uint32_t port)
{
    return DynamicCast<UbPort>(NodeList::GetNode(node)->GetDevice(port));
}

class UbMixedPortFlowControlTest : public TestCase
{
  public:
    UbMixedPortFlowControlTest()
        : TestCase("port_fc.csv installs independent PFC_DYNAMIC and CBFC ports")
    {
    }

  private:
    void DoRun() override
    {
        Config::SetDefault("ns3::UbSwitch::FlowControl", EnumValue(FcType::NONE));
        Config::SetDefault("ns3::UbQueueManager::SharedPoolBytes", UintegerValue(1 << 20));
        Config::SetDefault("ns3::UbQueueManager::HeadroomPerPortBytes", UintegerValue(65536));
        const auto filename = CreateTempDirFilename("port_fc.csv");
        {
            std::ofstream csv(filename);
            csv << "nodeId,portId,fcType,param\r\n"
                   "0,0,pfc_dynamic,\r\n"
                   "0,1,CBFC,8192\r\n"
                   "0,2,cbfc_single_vc0,8\r\n";
        }
        utils::UbUtils::Get()->CreateNode(
            {{0, "SWITCH", 4, "", ""}},
            utils::UbUtils::ReadPortFlowControlConfig(filename));

        auto network = DynamicCast<UbPfc>(GetPort(0, 0)->GetFlowControl());
        auto internal = DynamicCast<UbCbfc>(GetPort(0, 1)->GetFlowControl());
        auto single = DynamicCast<UbCbfc>(GetPort(0, 2)->GetFlowControl());
        NS_TEST_ASSERT_MSG_NE(network, nullptr, "Port 0 must have PFC");
        NS_TEST_ASSERT_MSG_NE(internal, nullptr, "Port 1 must have CBFC");
        NS_TEST_ASSERT_MSG_NE(single, nullptr, "Port 2 must have CBFC Single-VC0");
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(network->GetFcType()),
                              static_cast<int>(FcType::PFC_DYNAMIC),
                              "Port 0 must use dynamic PFC");
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(internal->GetFcType()),
                              static_cast<int>(FcType::CBFC),
                              "Port 1 must use standard CBFC");
        IntegerValue vlCount;
        GlobalValue::GetValueByName("UB_VL_NUM", vlCount);
        const auto nVl = static_cast<uint32_t>(vlCount.Get());
        NS_TEST_ASSERT_MSG_EQ(internal->GetVc0InitCredits(),
                              (8192u / nVl + (8192u % nVl != 0)),
                              "CSV param is the total to split across Multi-VC pools");
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(single->GetFcType()),
                              static_cast<int>(FcType::CBFC_SINGLE_VC0),
                              "Port 2 must share one pool");
        NS_TEST_ASSERT_MSG_EQ(single->GetVc0InitCredits(), 8u, "VC0 gets the entire CSV budget");

        auto vl1 = CreateObject<UbPacketQueue>();
        vl1->SetIngressPriority(1);
        vl1->Push(Create<Packet>(40));
        uint8_t pause[UB_PRIORITY_NUM_DEFAULT];
        std::fill(std::begin(pause), std::end(pause), UB_CREDIT_MAX_VALUE);
        pause[1] = 0;
        network->OnControlFrameReceived(UbDataLink::BuildControlCreditPacket(pause));
        NS_TEST_ASSERT_MSG_EQ(network->IsFcLimited(vl1), true, "PFC pause gates port 0");
        NS_TEST_ASSERT_MSG_EQ(internal->IsFcLimited(vl1), false, "Port 1 is unaffected by PFC");
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(GetPort(0, 3)->GetFlowControl()->GetFcType()),
                              static_cast<int>(FcType::NONE),
                              "Unlisted ports inherit switch defaults");
    }

    void DoTeardown() override
    {
        Simulator::Destroy();
        Config::Reset();
    }
};

class UbVc0CreditCouplingTest : public TestCase
{
  public:
    explicit UbVc0CreditCouplingTest(bool single)
        : TestCase(single ? "Single-VC0 depletion blocks both VLs and a wire return unblocks them"
                          : "Multi-VC depletion leaves another VL eligible"),
          m_single(single)
    {
    }

  private:
    void DoRun() override
    {
        Config::SetDefault("ns3::UbSwitch::FlowControl", EnumValue(FcType::CBFC));
        Config::SetDefault("ns3::UbCbfc::SingleVc0", BooleanValue(m_single));
        Config::SetDefault("ns3::UbPort::CbfcInitCreditCell", IntegerValue(1));
        utils::UbUtils::Get()->CreateNode({{0, "SWITCH", 1, "", ""}, {1, "SWITCH", 1, "", ""}});
        utils::UbUtils::Get()->CreateTopo({{0, 0, 1, 0, "100Gbps", "10ns"}}, Time(0), 0);

        auto tx = DynamicCast<UbCbfc>(GetPort(0, 0)->GetFlowControl());
        auto rx = DynamicCast<UbCbfc>(GetPort(1, 0)->GetFlowControl());
        NS_TEST_ASSERT_MSG_EQ(tx->GetVc0InitCredits(), 1u, "Port starts with one cell");
        NS_TEST_ASSERT_MSG_EQ(tx->GetVc0FreeCreditRatio(), 1.0, "Port starts with a full pool");

        // Exercise VL0 at the CBFC interface. Real case traffic reserves priority 0 for
        // locally generated control frames, so this synthetic data packet stays off the wire.
        UbDatalinkPacketHeader header;
        header.SetPacketVL(0);
        auto packet = Create<Packet>(40);
        packet->AddHeader(header);

        auto vl1 = CreateObject<UbPacketQueue>();
        vl1->SetIngressPriority(1);
        vl1->Push(Create<Packet>(40));
        NS_TEST_ASSERT_MSG_EQ(tx->IsFcLimited(vl1), false, "VL1 can send with a full pool");
        NS_TEST_ASSERT_MSG_EQ(tx->CbfcConsumeCrd(packet), true, "VL0 spends the available cell");
        NS_TEST_ASSERT_MSG_EQ(tx->GetVc0FreeCredits(), 0u, "VL0 credit is exhausted");
        NS_TEST_ASSERT_MSG_EQ(tx->GetVc0FreeCreditRatio(), 0.0, "Credit ratio is zero");
        NS_TEST_ASSERT_MSG_EQ(tx->IsFcLimited(vl1), m_single, "Only Single-VC0 blocks VL1");

        if (m_single)
        {
            // Give the released packet a different VL from the one used for debit.
            // The real receive/release path sends one cell back through wire slot 0.
            header.SetPacketVL(1);
            auto released = Create<Packet>(40);
            released->AddHeader(header);
            rx->OnIngressReleased({.packet = released, .ingressQueue = nullptr,
                                   .inPortId = 0, .outPortId = 1});
            Simulator::Stop(MicroSeconds(1));
            Simulator::Run();
            NS_TEST_ASSERT_MSG_EQ(tx->GetVc0FreeCredits(), 1u, "Wire credit replenishes shared VC0");
            NS_TEST_ASSERT_MSG_EQ(tx->IsFcLimited(vl1), false, "VL1 resumes");
        }
    }

    void DoTeardown() override
    {
        Simulator::Destroy();
        Config::Reset();
    }

    const bool m_single;
};

class UbNexusInfraTestSuite : public TestSuite
{
  public:
    UbNexusInfraTestSuite()
        : TestSuite("ub-nexus-infra-test", Type::UNIT)
    {
        AddTestCase(new UbMixedPortFlowControlTest(), TestCase::Duration::QUICK);
        AddTestCase(new UbVc0CreditCouplingTest(true), TestCase::Duration::QUICK);
        AddTestCase(new UbVc0CreditCouplingTest(false), TestCase::Duration::QUICK);
    }
};

static UbNexusInfraTestSuite g_ubNexusInfraTestSuite;

} // namespace
} // namespace ns3
