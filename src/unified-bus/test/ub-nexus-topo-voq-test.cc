// SPDX-License-Identifier: GPL-2.0-only

#include "ns3/config.h"
#include "ns3/names.h"
#include "ns3/test.h"
#include "ns3/ub-cbfc.h"
#include "ns3/ub-nexus-topo-table.h"
#include "ns3/ub-nexus-voq-bank.h"
#include "ns3/ub-port.h"
#include "ns3/ub-queue-manager.h"
#include "ns3/ub-switch-allocator.h"
#include "ns3/ub-utils.h"

#include <algorithm>
#include <array>
#include <string>

namespace ns3
{
namespace
{

using Class = NexusTrafficClass;

class NexusTestCase : public TestCase
{
  public:
    using TestCase::TestCase;

  private:
    void DoTeardown() override
    {
        Names::Clear();
        Simulator::Destroy();
        Config::Reset();
    }
};

struct TopologyFixture
{
    std::vector<utils::UbStructuredNodeConfig> nodes;
    std::vector<utils::UbStructuredLinkConfig> links;
    utils::UbPortFlowControlOverrides overrides;

    uint32_t AddNode(bool device = false)
    {
        const auto id = static_cast<uint32_t>(nodes.size());
        nodes.push_back({id, device ? "DEVICE" : "SWITCH", 0, "", ""});
        return id;
    }

    void AddLink(uint32_t a,
                 uint32_t b,
                 const std::string& rate,
                 const std::string& delay,
                 FcType fc)
    {
        const auto aPort = nodes[a].portCount++;
        const auto bPort = nodes[b].portCount++;
        overrides[a][aPort] = {fc, std::nullopt};
        overrides[b][bPort] = {fc, std::nullopt};
        links.push_back({a, aPort, b, bPort, rate, delay});
    }

    void Install() const
    {
        Config::SetDefault("ns3::UbQueueManager::SharedPoolBytes", UintegerValue(1 << 20));
        Config::SetDefault("ns3::UbQueueManager::HeadroomPerPortBytes", UintegerValue(65536));
        auto utils = utils::UbUtils::Get();
        utils->CreateNode(nodes, overrides);
        if (!links.empty())
        {
            utils->CreateTopo(links, Time(0), 0);
        }
    }
};

struct Host
{
    uint32_t rnic;
    uint32_t pcie;
    uint32_t gpu0;
    uint32_t gpu1;
    uint32_t cpu;
    uint32_t iio{0};
    uint32_t dram0{0};
    uint32_t dram1{0};
};

Host
AddHost(TopologyFixture& topology, uint32_t fabric, bool memory, bool narrowUplink, FcType cbfc)
{
    Host h{topology.AddNode(),
           topology.AddNode(),
           topology.AddNode(true),
           topology.AddNode(true),
           topology.AddNode(true)};
    topology.AddLink(fabric, h.rnic, "200Gbps", "150ns", FcType::PFC_DYNAMIC);
    topology.AddLink(h.rnic, h.pcie, "252Gbps", "50ns", cbfc);
    topology.AddLink(h.pcie, h.gpu0, memory ? "252Gbps" : "63Gbps", "50ns", cbfc);
    topology.AddLink(h.pcie, h.gpu1, "252Gbps", "50ns", cbfc);
    if (memory)
    {
        h.iio = topology.AddNode();
        const auto mc0 = topology.AddNode();
        const auto mc1 = topology.AddNode();
        h.dram0 = topology.AddNode(true);
        h.dram1 = topology.AddNode(true);
        topology.AddLink(h.pcie, h.iio, narrowUplink ? "63Gbps" : "252Gbps", "65ns", cbfc);
        topology.AddLink(h.cpu, h.iio, "252Gbps", "35ns", cbfc);
        topology.AddLink(h.iio, mc0, "96Gbps", "45ns", cbfc);
        topology.AddLink(h.iio, mc1, "128Gbps", "95ns", cbfc);
        topology.AddLink(mc0, h.dram0, "96Gbps", "65ns", cbfc);
        topology.AddLink(mc1, h.dram1, "96Gbps", "65ns", cbfc);
    }
    else
    {
        topology.AddLink(h.cpu, h.pcie, "252Gbps", "65ns", cbfc);
    }
    return h;
}

class TopologyTest : public NexusTestCase
{
  public:
    TopologyTest(const std::string& name, bool memory, bool narrowUplink, bool cluster)
        : NexusTestCase(name),
          m_memory(memory),
          m_narrowUplink(narrowUplink),
          m_cluster(cluster)
    {
    }

  private:
    void DoRun() override
    {
        // Match the host branches and network fabric in generate_scenarios.py.
        TopologyFixture fixture;
        std::vector<Host> hosts;
        std::vector<uint32_t> senders;
        if (m_cluster)
        {
            const std::array spines{fixture.AddNode(), fixture.AddNode()};
            const std::array leaves{fixture.AddNode(), fixture.AddNode(),
                                    fixture.AddNode(), fixture.AddNode()};
            for (auto leaf : leaves)
            {
                for (auto spine : spines)
                {
                    fixture.AddLink(leaf, spine, "200Gbps", "300ns", FcType::PFC_DYNAMIC);
                }
            }
            for (auto leaf : leaves)
            {
                hosts.push_back(AddHost(fixture, leaf, true, false, FcType::CBFC_SINGLE_VC0));
                for (size_t sender = 0; sender < 3; ++sender)
                {
                    senders.push_back(fixture.AddNode(true));
                    fixture.AddLink(senders.back(), leaf, "200Gbps", "150ns", FcType::PFC_DYNAMIC);
                }
            }
        }
        else
        {
            const auto tor = fixture.AddNode();
            const auto fc = m_narrowUplink ? FcType::CBFC : FcType::CBFC_SINGLE_VC0;
            hosts.push_back(AddHost(fixture, tor, m_memory, m_narrowUplink, fc));
            senders.push_back(fixture.AddNode(true));
            fixture.AddLink(senders.back(), tor, "200Gbps", "150ns", FcType::PFC_DYNAMIC);
        }
        fixture.Install();

        auto table = CreateObject<UbNexusTopoTable>();
        for (const auto& host : hosts)
        {
            const auto prefix = "Host_" + std::to_string(host.rnic) + "_";
            Names::Add(prefix + "GPU_0", NodeList::GetNode(host.gpu0));
            if (m_memory)
            {
                Names::Add(prefix + "DRAM_0", NodeList::GetNode(host.dram0));
            }
            table->BuildFromTopology(host.rnic, 1);
            CheckHost(*table, host, senders.front());
        }
        table->BuildFromTopology(hosts.front().rnic, 0);
        NS_TEST_ASSERT_MSG_EQ(table->GetDomainCount(), 0u, "PFC is not a host-facing port");
        NS_TEST_ASSERT_MSG_EQ(table->GetHopCount(), 0u, "A rebuild clears the old path indexes");
    }

    void CheckHost(const UbNexusTopoTable& table, const Host& h, uint32_t sender)
    {
        const auto count = m_memory ? 5u : 3u;
        NS_TEST_ASSERT_MSG_EQ(table.GetDomainCount(), count, "Every local DEVICE gets a domain");
        NS_TEST_ASSERT_MSG_EQ(table.GetHopCount(), (m_memory ? 18u : 8u), "Both hop directions");
        NS_TEST_ASSERT_MSG_EQ(table.ResolveDestNode(sender), NEXUS_INVALID_DOMAIN, "No PFC links");
        NS_TEST_ASSERT_MSG_EQ(table.GetHostDeviceNodes().size(), count, "Local device inventory");
        for (NexusDomainId d = 0; d < count; ++d)
        {
            const auto* domain = table.GetDomain(d);
            NS_TEST_ASSERT_MSG_NE(domain, nullptr, "BFS allocates dense IDs");
            NS_TEST_ASSERT_MSG_EQ(table.ResolveDestNode(domain->destNodeId), d, "Reverse mapping");
            NS_TEST_ASSERT_MSG_EQ((domain->pathBitmap & 1), 1u, "RNIC egress is in the path");
            NS_TEST_ASSERT_MSG_EQ((domain->downstreamSharedMask & 1), 0u, "Root is never shared");
        }
        const auto* root = table.GetHop(0);
        NS_TEST_ASSERT_MSG_NE(root, nullptr, "The initial hop is the RNIC link");
        NS_TEST_ASSERT_MSG_EQ(root->isRootPcieHop, true, "Root flag");
        NS_TEST_ASSERT_MSG_EQ(root->fromNode, h.rnic, "Root originates at the RNIC");
        NS_TEST_ASSERT_MSG_EQ(root->toNode, h.pcie, "Root terminates at PCIe switch");
        NS_TEST_ASSERT_MSG_EQ(table.GetDomainsOnHop(0).size(), count, "All use the root");
        NS_TEST_ASSERT_MSG_EQ(table.GetDomainsSharingHop(0).empty(), true, "No root linkage");

        const auto gpu = table.ResolveDestNode(h.gpu0);
        const auto gpu1 = table.ResolveDestNode(h.gpu1);
        NS_TEST_ASSERT_MSG_NE(gpu, NEXUS_INVALID_DOMAIN, "GPU is reachable");
        NS_TEST_ASSERT_MSG_NE(gpu1, NEXUS_INVALID_DOMAIN, "Second GPU is reachable");
        NS_TEST_ASSERT_MSG_EQ(table.GetDomain(gpu)->isGpu, true, "Explicit GPU name");
        NS_TEST_ASSERT_MSG_EQ(table.GetDomain(gpu)->idleRttBase, NanoSeconds(200), "Two 50ns hops");
        NS_TEST_ASSERT_MSG_EQ(table.GetSharedHops(gpu, gpu1), 0u, "Independent GPU branches");
        NS_TEST_ASSERT_MSG_EQ(table.GetDomain(gpu)->downstreamSharedMask, 0u, "GPU shared mask");
        NS_TEST_ASSERT_MSG_EQ(table.GetDomainsSharingDownstreamHop(gpu).empty(),
                              true,
                              "No linkage for an independent GPU");
        NS_TEST_ASSERT_MSG_EQ(table.FindLocalFlowHops(sender, h.gpu0).empty(),
                              true,
                              "A remote MEM_STORE has no local mapping");
        if (!m_memory)
        {
            const auto h2d = table.FindLocalFlowHops(h.cpu, h.gpu0);
            NS_TEST_ASSERT_MSG_EQ(h2d.size(), 2u, "H2D takes the two local PCIe hops");
            NS_TEST_ASSERT_MSG_EQ(table.GetHop(h2d.front())->fromNode, h.cpu, "CPU uplink");
            NS_TEST_ASSERT_MSG_EQ(table.GetHop(h2d.back())->toNode, h.gpu0, "GPU downlink");
            return;
        }

        const auto dram = table.ResolveDestNode(h.dram0);
        const auto dram1 = table.ResolveDestNode(h.dram1);
        NS_TEST_ASSERT_MSG_NE(dram, NEXUS_INVALID_DOMAIN, "DRAM is reachable");
        NS_TEST_ASSERT_MSG_NE(dram1, NEXUS_INVALID_DOMAIN, "Second DRAM is reachable");
        const auto* domain = table.GetDomain(dram);
        NS_TEST_ASSERT_MSG_EQ(domain->isDram, true, "Explicit DRAM name");
        NS_TEST_ASSERT_MSG_EQ(domain->hops.size(), 4u, "DRAM RNIC path length");
        const auto id = domain->hops[1];
        const auto* hop = table.GetHop(id);
        NS_TEST_ASSERT_MSG_EQ(domain->downstreamSharedMask, (uint64_t{1} << id), "DRAM shared mask");
        NS_TEST_ASSERT_MSG_EQ(hop->fromNode, h.pcie, "Shared hop starts at PCIe switch");
        NS_TEST_ASSERT_MSG_EQ(hop->toNode, h.iio, "Shared hop ends at IIO");
        NS_TEST_ASSERT_MSG_EQ(hop->bandwidth.GetBitRate(),
                              (m_narrowUplink ? 63000000000ULL : 252000000000ULL),
                              "Shared-hop bandwidth");
        NS_TEST_ASSERT_MSG_EQ(hop->propDelay, NanoSeconds(65), "Shared-hop propagation delay");
        NS_TEST_ASSERT_MSG_EQ(table.GetSharedHops(dram, dram1),
                              (uint64_t{1} << id),
                              "Only the Switch-to-IIO hop is shared by the DRAM domains");
        NS_TEST_ASSERT_MSG_EQ(table.GetSharedHops(dram, gpu), 0u, "DRAM pressure excludes GPU");
        const auto shared = table.GetDomainsSharingHop(id);
        NS_TEST_ASSERT_MSG_EQ(shared.size(), 3u, "Two DRAM domains and the CPU share this hop");
        NS_TEST_ASSERT_MSG_EQ(table.GetDomainsSharingDownstreamHop(dram).size(),
                              2u,
                              "Only CPU and the other DRAM share a downstream hop");
        const auto c2m = table.FindLocalFlowHops(h.cpu, h.dram0);
        const auto d2h = table.FindLocalFlowHops(h.gpu1, h.dram0);
        NS_TEST_ASSERT_MSG_EQ(c2m.size(), 3u, "CPU-to-DRAM bypasses PCIe switch");
        NS_TEST_ASSERT_MSG_EQ(d2h.size(), 4u, "GPU-to-DRAM uses the shared uplink");
        NS_TEST_ASSERT_MSG_EQ(table.GetHop(d2h.front())->fromNode, h.gpu1, "GPU-to-PCIe");
        NS_TEST_ASSERT_MSG_EQ(d2h[1], id, "GPU MEM_STORE overlaps the RNIC's forward path");
        NS_TEST_ASSERT_MSG_EQ(c2m[1], d2h[2], "Both local flows share IIO-to-MC");
        NS_TEST_ASSERT_MSG_EQ(table.GetHop(c2m.back())->toNode, h.dram0, "MC-to-DRAM");
    }

    bool m_memory;
    bool m_narrowUplink;
    bool m_cluster;
};

class DynamicThresholdTest : public NexusTestCase
{
  public:
    DynamicThresholdTest()
        : NexusTestCase("DT peak borrowing, shared convergence, zero free bytes and static share")
    {
    }

  private:
    void DoRun() override
    {
        auto bank = CreateObject<UbNexusVoqBank>();
        bank->SetAttribute("TotalBufferBytes", UintegerValue(11000));
        bank->SetAttribute("GuardBufferBytes", UintegerValue(1000));
        bank->Init(0, 0, 1, nullptr, 2);
        bank->ResetWindowRates();
        NS_TEST_ASSERT_MSG_EQ(bank->GetFreeBufferBytes(), 10000u, "Initial usable buffer");
        NS_TEST_ASSERT_MSG_EQ(bank->GetDynamicThresholdBytes(0), 20000u, "Initial alpha scaling");
        auto hp = bank->EnqueuePacket(0, Class::HP, 1, Create<Packet>(6000));
        NS_TEST_ASSERT_MSG_EQ(bank->GetFreeBufferBytes(), 4000u, "Domain borrows beyond 5000");
        NS_TEST_ASSERT_MSG_EQ(bank->GetDynamicThresholdBytes(0), 8000u, "DT after borrowing");
        auto lp = bank->EnqueuePacket(1, Class::LP, 7, Create<Packet>(2000));
        NS_TEST_ASSERT_MSG_EQ(bank->GetFreeBufferBytes(), 2000u, "Shared pool across domains");
        NS_TEST_ASSERT_MSG_EQ(bank->GetDynamicThresholdBytes(0), 4000u, "Domain 0 threshold");
        NS_TEST_ASSERT_MSG_EQ(bank->GetDynamicThresholdBytes(1), 4000u, "Domain 1 threshold");
        bank->EnqueuePacket(1, Class::LP, 7, Create<Packet>(2001));
        NS_TEST_ASSERT_MSG_EQ(bank->GetFreeBufferBytes(), 0u, "Free buffer saturates at zero");
        NS_TEST_ASSERT_MSG_EQ(bank->GetDynamicThresholdBytes(1), 0u, "DT follows free space");
        bank->SetAttribute("EnableDynamicThreshold", BooleanValue(false));
        NS_TEST_ASSERT_MSG_EQ(bank->GetDynamicThresholdBytes(0), 5000u, "Static share, domain 0");
        NS_TEST_ASSERT_MSG_EQ(bank->GetDynamicThresholdBytes(1), 5000u, "Static share, domain 1");
        bank->SetAttribute("EnableDynamicThreshold", BooleanValue(true));

        Simulator::Schedule(MicroSeconds(10), [this, bank, hp, lp] {
            bank->OnPacketDequeued(0, Class::HP, hp->GetNextPacket()->GetSize());
            bank->OnPacketDequeued(1, Class::LP, lp->GetNextPacket()->GetSize());
            auto snapshots = bank->GetAllDomainSnapshots();
            NS_TEST_ASSERT_MSG_EQ(snapshots[0].hpQueueBytes, 0u, "HP dequeue updates bytes");
            NS_TEST_ASSERT_MSG_EQ(snapshots[1].lpQueueBytes, 2001u, "LP tail remains queued");
            NS_TEST_ASSERT_MSG_EQ(snapshots[1].dtMaxBytes, 15998u, "DT rises after both drains");
            NS_TEST_ASSERT_MSG_EQ_TOL(snapshots[0].hpArrivalBps, 4.8e9, 1.0, "HP arrival bits/s");
            NS_TEST_ASSERT_MSG_EQ_TOL(snapshots[0].hpDrainBps, 4.8e9, 1.0, "HP drain bits/s");
            NS_TEST_ASSERT_MSG_EQ_TOL(snapshots[1].lpDrainBps, 1.6e9, 1.0, "LP drain bits/s");
            NS_TEST_ASSERT_MSG_EQ_TOL(snapshots[1].queueGrowthBps, 2.001e8, 1.0, "Growth bytes/s");
            bank->ResetWindowRates();
            Simulator::Schedule(MicroSeconds(10), [this, bank, lp] {
                bank->OnPacketDequeued(1, Class::LP, lp->GetNextPacket()->GetSize());
                auto sample = bank->GetDomainSnapshot(1);
                NS_TEST_ASSERT_MSG_EQ(sample.totalQueueBytes, 0u, "All bytes were released");
                NS_TEST_ASSERT_MSG_EQ_TOL(sample.queueGrowthBps, -2.001e8, 1.0, "Signed growth");
                NS_TEST_ASSERT_MSG_EQ(bank->GetDomainSnapshot(0).hpArrivalBps, 0.0, "Window reset");
            });
        });
        Simulator::Run();
    }
};

Ptr<Packet>
MakeIpv4Packet(uint32_t payload)
{
    UbIpBasedNetworkHeader network;
    UbDatalinkPacketHeader datalink;
    datalink.SetConfig(static_cast<uint8_t>(UbDatalinkHeaderConfig::PACKET_IPV4));
    datalink.SetPacketVL(1);
    auto packet = Create<Packet>(payload);
    packet->AddHeader(network);
    packet->AddHeader(datalink);
    return packet;
}

class NativeVoqTest : public NexusTestCase
{
  public:
    NativeVoqTest()
        : NexusTestCase("Same-VL VOQs bypass blocked domains and conserve native ingress accounting")
    {
    }

  private:
    void DoRun() override
    {
        TopologyFixture fixture;
        fixture.nodes = {{0, "SWITCH", 2, "", ""}};
        fixture.overrides =
            {{0, {{0, {FcType::PFC_DYNAMIC, std::nullopt}}, {1, {FcType::CBFC_SINGLE_VC0, 1}}}}};
        fixture.Install();
        auto node = NodeList::GetNode(0);
        auto sw = node->GetObject<UbSwitch>();
        auto mmu = sw->GetQueueManager();
        auto ingressFc = DynamicCast<UbPort>(node->GetDevice(0))->GetFlowControl();
        auto cbfc = DynamicCast<UbCbfc>(
            DynamicCast<UbPort>(node->GetDevice(1))->GetFlowControl());

        auto bank = CreateObject<UbNexusVoqBank>();
        bank->Init(0, 0, 1, sw->GetAllocator(), 2);
        const auto enqueue = [&](NexusDomainId d, Ptr<Packet> packet) {
            mmu->PushToInPortProcessing(0, 1, 1, packet->GetSize());
            mmu->MoveInPortProcessingToVoq(0, 1, 1, packet->GetSize());
            auto q = bank->EnqueuePacket(d, Class::HP, 1, packet);
            ingressFc->OnIngressEnqueued({packet, q, 0, 1, 1});
            return q;
        };
        auto large = MakeIpv4Packet(180);
        auto small = MakeIpv4Packet(40);
        const auto big = enqueue(0, large);
        const auto little = enqueue(1, small);
        NS_TEST_ASSERT_MSG_NE(big, little, "Same VL uses different physical queues per domain");
        NS_TEST_ASSERT_MSG_EQ(little->GetIngressPriority(), 1u, "Keep the true VL");
        NS_TEST_ASSERT_MSG_EQ(little->GetInPortId(), 0u, "PFC sees the network ingress");
        NS_TEST_ASSERT_MSG_EQ(little->GetOutPortId(), 1u, "Allocator sees the PCIe output");
        NS_TEST_ASSERT_MSG_EQ(mmu->GetQueueIngressTotalBytes(0, 1),
                              large->GetSize() + small->GetSize(),
                              "Both physical queues share one native PFC bucket");
        const auto fcLimited = [cbfc](Ptr<UbIngressQueue> q) { return cbfc->IsFcLimited(q); };
        const auto blocked = [](NexusDomainId d) { return d == 0; };
        NS_TEST_ASSERT_MSG_EQ(bank->SelectNextDataQueue(blocked, {}), little, "Skip a gated VOQ");
        auto candidate = bank->SelectNextDataQueue({}, fcLimited);
        NS_TEST_ASSERT_MSG_EQ(candidate, little, "One credit cell can serve the smaller head");

        const auto dequeue = [&](NexusDomainId d, Ptr<UbIngressQueue> queue) {
            auto packet = queue->GetNextPacket();
            bank->OnPacketDequeued(d, Class::HP, packet->GetSize());
            sw->NotifySwitchDequeue(queue->GetInPortId(),
                                    queue->GetOutPortId(),
                                    queue->GetIngressPriority(),
                                    packet);
            ingressFc->OnIngressReleased({packet, queue, 0, 1, 1});
            return packet;
        };
        NS_TEST_ASSERT_MSG_EQ(dequeue(1, candidate), small, "Healthy domain bypasses the head");
        NS_TEST_ASSERT_MSG_EQ(mmu->GetQueueIngressTotalBytes(0, 1),
                              large->GetSize(),
                              "Only the serviced packet releases PFC bytes");
        NS_TEST_ASSERT_MSG_EQ(bank->SelectNextDataQueue({}, fcLimited),
                              nullptr,
                              "Remaining large packet is still credit-limited");
        NS_TEST_ASSERT_MSG_EQ(bank->SelectNextDataQueue({}, {}), big, "Resume the other domain");
        NS_TEST_ASSERT_MSG_EQ(dequeue(0, big), large, "Original head is preserved");
        NS_TEST_ASSERT_MSG_EQ(mmu->GetQueueIngressTotalBytes(0, 1), 0u, "Ingress bytes conserved");
        NS_TEST_ASSERT_MSG_EQ(mmu->GetTotalOutPortBufferUsed(1), 0u, "Output bytes conserved");
        NS_TEST_ASSERT_MSG_EQ(bank->GetDomainSnapshot(0).totalQueueBytes, 0u, "Domain 0 drained");
        NS_TEST_ASSERT_MSG_EQ(bank->GetDomainSnapshot(1).totalQueueBytes, 0u, "Domain 1 drained");
        bank->Dispose();
    }
};

class SchedulerTest : public NexusTestCase
{
  public:
    SchedulerTest()
        : NexusTestCase("Domain round robin and HP strict priority with a byte-based LP minimum")
    {
    }

  private:
    void DoRun() override
    {
        auto bank = CreateObject<UbNexusVoqBank>();
        bank->Init(0, 0, 1, nullptr, 2);
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(bank->ClassifyVl(1)),
                              static_cast<int>(Class::HP),
                              "Default HP VL");
        NS_TEST_ASSERT_MSG_EQ(static_cast<int>(bank->ClassifyVl(7)),
                              static_cast<int>(Class::LP),
                              "Default LP VL");
        constexpr uint32_t hpSize = 500;
        constexpr uint32_t lpSize = 1200;
        std::array<Ptr<UbPacketQueue>, 2> hp;
        std::array<Ptr<UbPacketQueue>, 2> lp;
        for (NexusDomainId d = 0; d < 2; ++d)
        {
            hp[d] = bank->EnqueuePacket(d, Class::HP, 1, Create<Packet>(hpSize));
            lp[d] = bank->EnqueuePacket(d, Class::LP, 7, Create<Packet>(lpSize));
            bank->EnqueuePacket(d, Class::LP, 7, Create<Packet>(lpSize));
        }

        // Repeated selections can happen before the egress admits a grant.
        NS_TEST_ASSERT_MSG_EQ(bank->SelectNextDataQueue({}, {}), hp[0], "HP starts first");
        NS_TEST_ASSERT_MSG_EQ(bank->SelectNextDataQueue({}, {}), hp[0], "A grant is not service");

        std::array<uint64_t, 2> hpBytes{};
        std::array<uint64_t, 2> lpBytes{};
        std::array<uint32_t, 2> hpRun{};
        for (uint32_t i = 0; i < 20000; ++i)
        {
            const NexusDomainId d = i % 2;
            const auto q = bank->SelectNextDataQueue({}, {});
            const bool isHp = q == hp[d];
            NS_TEST_ASSERT_MSG_EQ((isHp || q == lp[d]), true, "Ready domains alternate");
            const auto cls = isHp ? Class::HP : Class::LP;
            const auto bytes = q->GetNextPacket()->GetSize();
            if (isHp)
            {
                ++hpRun[d];
                NS_TEST_ASSERT_MSG_LT_OR_EQ(hpRun[d], 48u, "Backlogged LP cannot starve");
                hpBytes[d] += bytes;
            }
            else
            {
                NS_TEST_ASSERT_MSG_GT_OR_EQ(hpRun[d], 45u, "HP wins until LP has earned service");
                hpRun[d] = 0;
                lpBytes[d] += bytes;
            }
            bank->OnPacketDequeued(d, cls, bytes);
            bank->EnqueuePacket(d, cls, isHp ? 1 : 7, Create<Packet>(bytes));
        }
        for (NexusDomainId d = 0; d < 2; ++d)
        {
            const auto share = static_cast<double>(lpBytes[d]) / (hpBytes[d] + lpBytes[d]);
            NS_TEST_ASSERT_MSG_EQ_TOL(share, 0.05, 0.00075, "5% LP floor by bytes in each domain");
        }

        bank->SetAttribute("EnableLpMinGuarantee", BooleanValue(false));
        NS_TEST_ASSERT_MSG_EQ(bank->SelectNextDataQueue({}, {}), hp[0], "Ablation uses strict HP");
        bank->SetAttribute("EnableLpMinGuarantee", BooleanValue(true));
        bank->SetAttribute("LpMinShare", DoubleValue(1.0));
        NS_TEST_ASSERT_MSG_EQ(bank->SelectNextDataQueue({}, {}), lp[0], "Configurable LP floor");
        const auto lpLimited = [&](Ptr<UbIngressQueue> q) { return q == lp[0] || q == lp[1]; };
        NS_TEST_ASSERT_MSG_EQ(bank->SelectNextDataQueue({}, lpLimited),
                              hp[0],
                              "Send HP when LP has no credit even at a 100% LP floor");
    }
};

class NexusTopoVoqTestSuite : public TestSuite
{
  public:
    NexusTopoVoqTestSuite()
        : TestSuite("ub-nexus-topo-voq-test", Type::UNIT)
    {
        AddTestCase(new TopologyTest("W1 host topology and directed paths", true, false, false));
        AddTestCase(new TopologyTest("W2 shared IIO bottleneck", true, true, false));
        AddTestCase(new TopologyTest("W3 separate GPU branches", false, false, false));
        AddTestCase(new TopologyTest("16-host leaf-spine keeps each RNIC's domains local",
                                     true,
                                     false,
                                     true));
        AddTestCase(new DynamicThresholdTest());
        AddTestCase(new NativeVoqTest());
        AddTestCase(new SchedulerTest());
    }
};

static NexusTopoVoqTestSuite g_nexusTopoVoqTestSuite;

} // namespace
} // namespace ns3
