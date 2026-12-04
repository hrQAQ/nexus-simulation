// SPDX-License-Identifier: GPL-2.0-only

#include "ub-node-test-fixture.h"

#include "ns3/config.h"
#include "ns3/names.h"
#include "ns3/test.h"
#include "ns3/ub-cbfc.h"
#include "ns3/ub-dcqcn.h"
#include "ns3/ub-function.h"
#include "ns3/ub-ldst-instance.h"
#include "ns3/ub-nexus-host-controller.h"
#include "ns3/ub-nexus-loop1-controller.h"
#include "ns3/ub-nexus-loop2-direct-cnp.h"
#include "ns3/ub-nexus-probe-engine.h"
#include "ns3/ub-nexus-rnic-agent.h"
#include "ns3/ub-nexus-voq-bank.h"
#include "ns3/ub-queue-manager.h"
#include "ns3/ub-tp-connection-manager.h"
#include "ns3/ub-transport-channel-manager.h"
#include "ns3/ub-utils.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <set>

namespace ns3
{
namespace
{

enum NodeId : uint32_t
{
    SENDER,
    SECOND_SENDER,
    TOR,
    RNIC,
    PCIE,
    GPU,
    DRAM,
    CPU,
    NODE_COUNT
};

struct NexusResult
{
    uint64_t pfc{0};
    uint64_t drops{0};
    uint64_t duplicates{0};
    uint64_t hpCnp{0};
    uint64_t lpCnp{0};
    uint64_t capUpdates{0};
    uint64_t probeReplies{0};
    uint64_t healthyAlarms{0};
    uint64_t slowAlarms{0};
    double p99Us{0.0};
    double healthyGbps{0.0};
    double minCapGbps{64.0};
    double maxDeficitGbps{0.0};
    double minSlowSenderGbps{400.0};
    uint64_t localCulpritSamples{0};
    Time minRtt{Time::Max()};
    Time end;
    bool recovered{false};
};

class NexusE2eTest : public TestCase
{
  public:
    NexusE2eTest()
        : TestCase("Nexus receive loops on a shared-VC0 host with real TP and LDST")
    {
    }

  private:
    enum Load
    {
        HEALTHY,
        LP_HOL,
        ALL_HP,
        LOCAL_STORE,
        ADAPTIVE_STORE
    };

    struct Flow
    {
        Ptr<UbFunction> function;
        uint32_t source;
        uint32_t dest;
        uint32_t jetty;
    };

    void BuildTopology()
    {
        const std::vector<utils::UbStructuredNodeConfig> nodes{
            {SENDER, "DEVICE", 1, "", ""},
            {SECOND_SENDER, "DEVICE", 1, "", ""},
            {TOR, "SWITCH", 3, "", ""},
            {RNIC, "SWITCH", 2, "", ""},
            {PCIE, "SWITCH", 4, "", ""},
            {GPU, "DEVICE", 1, "", ""},
            {DRAM, "DEVICE", 1, "", ""},
            {CPU, "DEVICE", 1, "", ""},
        };
        const std::vector<utils::UbStructuredLinkConfig> links{
            {SENDER, 0, TOR, 0, "400Gbps", "150ns"},
            {SECOND_SENDER, 0, TOR, 1, "400Gbps", "150ns"},
            {TOR, 2, RNIC, 0, "400Gbps", "150ns"},
            {RNIC, 1, PCIE, 0, "400Gbps", "50ns"},
            {PCIE, 1, GPU, 0, "400Gbps", "50ns"},
            {PCIE, 2, DRAM, 0, "64Gbps", "50ns"},
            {PCIE, 3, CPU, 0, "252Gbps", "50ns"},
        };
        utils::UbPortFlowControlOverrides fc;
        for (size_t l = 0; l < links.size(); ++l)
        {
            const auto& link = links[l];
            const bool host = l >= 3;
            const UbPortFlowControlConfig config{
                host ? FcType::CBFC_SINGLE_VC0 : FcType::PFC_FIXED,
                host ? std::optional<int32_t>(144) : std::nullopt};
            fc[link.node1][link.port1] = config;
            fc[link.node2][link.port2] = config;
        }
        auto setup = utils::UbUtils::Get();
        setup->CreateNode(nodes, fc);
        setup->CreateTopo(links, Seconds(0), 0);

        // Each row gives the outgoing port on the unique shortest path to the column.
        constexpr int routes[NODE_COUNT][NODE_COUNT] = {
            {-1, 0, 0, 0, 0, 0, 0, 0},
            {0, -1, 0, 0, 0, 0, 0, 0},
            {0, 1, -1, 2, 2, 2, 2, 2},
            {0, 0, 0, -1, 1, 1, 1, 1},
            {0, 0, 0, 0, -1, 1, 2, 3},
            {0, 0, 0, 0, 0, -1, 0, 0},
            {0, 0, 0, 0, 0, 0, -1, 0},
            {0, 0, 0, 0, 0, 0, 0, -1},
        };
        for (uint32_t from = 0; from < NODE_COUNT; ++from)
        {
            for (uint32_t to = 0; to < NODE_COUNT; ++to)
            {
                if (routes[from][to] >= 0)
                {
                    AddShortestRoute(NodeList::GetNode(from), to, 0, routes[from][to]);
                }
            }
        }
        Names::Add("GPU_0", NodeList::GetNode(GPU));
        Names::Add("DRAM_0", NodeList::GetNode(DRAM));
        Names::Add("CPU_0", NodeList::GetNode(CPU));
    }

    Flow Connect(uint32_t source, uint32_t dest, uint8_t vl, uint32_t id)
    {
        auto tx = NodeList::GetNode(source)->GetObject<UbController>();
        auto rx = NodeList::GetNode(dest)->GetObject<UbController>();
        const uint32_t txTpn = 2 * id + 17;
        const uint32_t rxTpn = txTpn + 1;
        Connection connection;
        connection.ownerNodeId = source;
        connection.node1 = source;
        connection.port1 = 0;
        connection.tpn1 = txTpn;
        connection.node2 = dest;
        connection.port2 = 0;
        connection.tpn2 = rxTpn;
        connection.priority = vl;
        connection.metrics = 0;
        tx->GetTpConnManager()->AddUnilateralConnection(connection, source);
        rx->GetTpConnManager()->AddUnilateralConnection(connection, dest);
        auto txCc = UbCongestionControl::Create(UB_DEVICE);
        if (id == 1)
        {
            m_slowSender = DynamicCast<UbHostDcqcn>(txCc);
        }
        NS_ABORT_MSG_IF(!tx->GetTransportChannelManager()->CreateTp(
                            source, dest, 0, 0, vl, txTpn, rxTpn,
                            txCc),
                        "Cannot create the Nexus E2E TX TP");
        NS_ABORT_MSG_IF(!rx->GetTransportChannelManager()->CreateTp(
                            dest, source, 0, 0, vl, rxTpn, txTpn,
                            UbCongestionControl::Create(UB_DEVICE)),
                        "Cannot create the Nexus E2E RX TP");
        m_endpoints.emplace_back(tx->GetTransportChannelManager(), txTpn);
        m_endpoints.emplace_back(rx->GetTransportChannelManager(), rxTpn);
        rx->GetTransportChannelManager()->GetTp(rxTpn)->TraceConnectWithoutContext(
            "TpRecvNotify", MakeCallback(&NexusE2eTest::OnReceive, this));
        auto function = tx->GetUbFunction();
        function->CreateJetty(source, dest, id);
        NS_ABORT_MSG_IF(!tx->GetUbTransaction()->JettyBindTp(source, dest, id, false, {txTpn}),
                        "Cannot bind the Nexus E2E jetty");
        function->GetJetty(id)->SetClientCallback(MakeCallback(&NexusE2eTest::OnWriteDone, this));
        return {function, source, dest, id};
    }

    void Submit(const Flow& flow, uint32_t bytes, uint32_t taskId)
    {
        m_releases[taskId] = Simulator::Now();
        auto wqe = flow.function->CreateWqe(flow.source, flow.dest, bytes, taskId,
                                            UbTransactionOpcode::WRITE);
        flow.function->PushWqeToJetty(wqe, flow.jetty);
    }

    void OnReceive(uint32_t, uint32_t psn, uint32_t, uint32_t, uint32_t srcTpn,
                   uint32_t, PacketType type, uint32_t, uint32_t, std::string, UbPacketTraceTag)
    {
        if (type == PacketType::PACKET && !m_received.emplace(srcTpn, psn).second)
        {
            ++m_result.duplicates;
        }
    }

    void CloseIdleEndpoints()
    {
        // Close the application-owned TP sessions. Existing DCQCN recovery timers
        // belong to these sessions, while the Nexus timers must drain on their own.
        for (auto& [manager, tpn] : m_endpoints)
        {
            manager->DestroyTp(tpn);
        }
        m_endpoints.clear();
    }

    void OnWriteDone(uint32_t taskId, uint32_t)
    {
        if (++m_writeCompletions == m_expectedWrites)
        {
            Simulator::ScheduleNow(&NexusE2eTest::CloseIdleEndpoints, this);
        }
        if (taskId < 1000)
        {
            m_healthyLatencies.push_back(Simulator::Now() - m_releases.at(taskId));
            m_lastHealthy = Simulator::Now();
        }
    }

    void OnComputeStarted(uint32_t, uint32_t)
    {
        m_computeStart = Simulator::Now();
    }

    void OnComputeCompleted(uint32_t, uint32_t)
    {
        m_computeDuration = Simulator::Now() - m_computeStart;
        ++m_computeCompletions;
    }

    void ScheduleCompute()
    {
        auto gpu = NodeList::GetNode(GPU);
        auto app = CreateObject<UbApp>();
        gpu->AddApplication(app);
        app->TraceConnectWithoutContext("ComputeTaskStartsNotify",
                                        MakeCallback(&NexusE2eTest::OnComputeStarted, this));
        app->TraceConnectWithoutContext("ComputeTaskCompletesNotify",
                                        MakeCallback(&NexusE2eTest::OnComputeCompleted, this));
        TrafficRecord compute;
        compute.taskId = 900001;
        compute.phaseId = compute.taskId;
        compute.sourceNode = GPU;
        compute.destNode = GPU;
        compute.opType = "COMPUTE";
        compute.delay = "0ns";
        compute.priority = 1;
        compute.dataSize = 7000; // ns for COMPUTE
        auto traffic = UbTrafficGen::Get();
        traffic->AddTask(compute);
        traffic->ScheduleNextTasks();
    }

    void OnStoreDone(uint32_t taskId)
    {
        if (!m_completedStores.insert(taskId).second)
        {
            ++m_duplicateStoreCompletions;
        }
    }

    void SubmitStore(uint32_t source, uint32_t taskId)
    {
        auto ldst = NodeList::GetNode(source)->GetObject<UbLdstInstance>();
        ldst->HandleLdstTask(source, DRAM, 64 * 1024, taskId, 1,
                             UbMemOperationType::STORE, {0, 1}, 0);
    }

    void OnPause(uint32_t, uint32_t, uint16_t, uint64_t count)
    {
        m_result.pfc = count;
    }

    void Sample(Ptr<UbNexusRnicAgent> agent, NexusDomainId healthy, NexusDomainId slow)
    {
        m_result.healthyAlarms += agent->GetLoop1()->IsDomainCongested(healthy);
        m_result.slowAlarms += agent->GetLoop1()->IsDomainCongested(slow);
        const auto* domain = agent->GetTopology()->GetDomain(slow);
        const auto stats = agent->GetHostController()->GetHopStats(domain->hops.back());
        m_result.minCapGbps = std::min(m_result.minCapGbps, stats.capBps.GetBitRate() / 1e9);
        m_result.maxDeficitGbps = std::max(m_result.maxDeficitGbps, stats.deltaRNeedBps / 1e9);
        m_result.localCulpritSamples += stats.culprit == NexusCulpritKind::HOST_LOCAL_INVOLVED;
        if (m_slowSender)
        {
            m_result.minSlowSenderGbps = std::min(m_result.minSlowSenderGbps,
                                                m_slowSender->GetCurrentRateForTest().GetBitRate() / 1e9);
        }
    }

    NexusResult RunScenario(std::string policy, Load load, bool pollution = false)
    {
        Config::Reset();
        GlobalValue::Bind("UB_CC_ENABLED", BooleanValue(true));
        GlobalValue::Bind("UB_CC_ALGO", StringValue("DCQCN"));
        Config::SetDefault("ns3::UbSwitchDcqcn::NetworkOnly", BooleanValue(true));
        Config::SetDefault("ns3::UbSwitchDcqcn::HostCcProbability", DoubleValue(0.0));
        Config::SetDefault("ns3::UbHostDcqcn::LineRate", DataRateValue(DataRate("400Gbps")));
        Config::SetDefault("ns3::UbHostDcqcn::InitialRate", DataRateValue(DataRate("400Gbps")));
        Config::SetDefault("ns3::UbQueueManager::SharedPoolBytes", UintegerValue(8 << 20));
        Config::SetDefault("ns3::UbQueueManager::HeadroomPerPortBytes", UintegerValue(256 << 10));
        Config::SetDefault("ns3::UbPort::PfcUpThld", IntegerValue(256 << 10));
        Config::SetDefault("ns3::UbPort::PfcLowThld", IntegerValue(128 << 10));
        Config::SetDefault("ns3::UbSwitch::NexusRnicQueuePolicy", StringValue(policy));
        Config::SetDefault("ns3::UbSwitchAllocator::EnableDeadlockCheck", BooleanValue(false));
        Config::SetDefault("ns3::UbNexusVoqBank::TotalBufferBytes", UintegerValue(256 << 10));
        Config::SetDefault("ns3::UbNexusVoqBank::GuardBufferBytes", UintegerValue(32 << 10));
        Config::SetDefault("ns3::UbNexusVoqBank::DtAlpha", DoubleValue(1.0));
        Config::SetDefault("ns3::UbNexusLoop2DirectCnp::DirectCnpMinInterval",
                           TimeValue(MicroSeconds(10)));
        Config::SetDefault("ns3::UbNexusLoop1Controller::RttDeltaThreshold",
                           TimeValue(NanoSeconds(250)));
        Config::SetDefault("ns3::UbNexusProbeEngine::ProbeIntervalBytes", UintegerValue(8192));
        if (pollution)
        {
            Config::SetDefault("ns3::UbNexusProbeEngine::ReversePollutionMode",
                               StringValue("CONSTANT"));
            Config::SetDefault("ns3::UbNexusProbeEngine::ReversePollutionDelay",
                               TimeValue(MicroSeconds(4)));
        }

        m_result = {};
        m_received.clear();
        m_releases.clear();
        m_healthyLatencies.clear();
        m_completedStores.clear();
        m_writeCompletions = 0;
        m_expectedWrites = 0;
        m_endpoints.clear();
        m_duplicateStoreCompletions = 0;
        m_lastHealthy = Seconds(0);
        m_slowSender = nullptr;
        utils::UbUtils::ResetRuntimeDropDiagnostics();
        BuildTopology();
        UbNexusRuntime::InstallAll();
        UbNexusRuntime::InstallAll();
        auto sw = NodeList::GetNode(RNIC)->GetObject<UbSwitch>();
        auto agent = sw->GetNexusRnicAgent();
        NS_TEST_EXPECT_MSG_EQ(static_cast<bool>(agent), (policy == "NEXUS_V2"), "RNIC opt-in");
        DynamicCast<UbPort>(NodeList::GetNode(RNIC)->GetDevice(0))->TraceConnectWithoutContext(
            "TxPfcPause", MakeCallback(&NexusE2eTest::OnPause, this));

        const auto healthy = Connect(SENDER, GPU, 1, 0);
        constexpr uint32_t healthyBytes = 48 * 1024;
        constexpr uint32_t healthyTasks = 32;
        for (uint32_t i = 0; i < healthyTasks; ++i)
        {
            Simulator::Schedule(MicroSeconds(8 + 5 * i), &NexusE2eTest::Submit, this,
                                healthy, healthyBytes, i);
        }
        uint32_t additionalWrites = 0;
        uint32_t stores = 0;
        if (load != HEALTHY && load != ADAPTIVE_STORE)
        {
            const auto slow = Connect(SECOND_SENDER, DRAM, load == LP_HOL ? 7 : 1, 1);
            const uint32_t bytes = load == LP_HOL ? 128 * 1024 : 48 * 1024;
            const uint32_t period = load == ALL_HP ? 4 : load == LOCAL_STORE ? 8 : 12;
            for (uint32_t t = 0; t < (load == ALL_HP ? 124u : 180u); t += period)
            {
                Simulator::Schedule(MicroSeconds(t), &NexusE2eTest::Submit, this,
                                    slow, bytes, 1000 + additionalWrites++);
            }
        }
        if (load == LOCAL_STORE || load == ADAPTIVE_STORE)
        {
            const uint32_t source = load == LOCAL_STORE ? CPU : GPU;
            auto ldst = NodeList::GetNode(source)->GetObject<UbLdstInstance>();
            ldst->SetClientCallback(MakeCallback(&NexusE2eTest::OnStoreDone, this));
            if (load == ADAPTIVE_STORE)
            {
                auto pacer = ldst->GetNexusLocalPacer();
                pacer->SetAttribute("MinChunkBytes", UintegerValue(16 * 1024));
                pacer->SetAttribute("MaxChunkBytes", UintegerValue(32 * 1024));
                pacer->SetAttribute("HpSlackBudget", TimeValue(MicroSeconds(5)));
                pacer->SetAttribute("MaxSplitOverheadRatio", DoubleValue(0.75));
                pacer->SetRateCap(DRAM, DataRate("4Gbps"), DataRate("64Gbps"));
                Simulator::ScheduleNow(&NexusE2eTest::SubmitStore, this, source, stores++);
                ScheduleCompute();
            }
            else
            {
                for (uint32_t t = 0; t < 180; t += 10)
                {
                    Simulator::Schedule(MicroSeconds(t), &NexusE2eTest::SubmitStore,
                                        this, source, stores++);
                }
            }
        }

        NexusDomainId dHealthy{NEXUS_INVALID_DOMAIN}, dSlow{NEXUS_INVALID_DOMAIN};
        if (agent)
        {
            dHealthy = agent->GetTopology()->ResolveDestNode(GPU);
            dSlow = agent->GetTopology()->ResolveDestNode(DRAM);
            for (uint32_t t = 2; t <= 220; t += 2)
            {
                Simulator::Schedule(MicroSeconds(t), &NexusE2eTest::Sample,
                                    this, agent, dHealthy, dSlow);
            }
        }
        m_expectedWrites = healthyTasks + additionalWrites;
        Simulator::Run();
        m_result.end = Simulator::Now();
        m_result.drops = utils::UbUtils::GetRuntimePacketDropCount();
        NS_TEST_EXPECT_MSG_EQ(m_writeCompletions, healthyTasks + additionalWrites,
                              "All native TP writes complete");
        NS_TEST_EXPECT_MSG_EQ(m_completedStores.size(), stores, "All original LDST tasks complete");
        NS_TEST_EXPECT_MSG_EQ(m_duplicateStoreCompletions, 0u, "LDST task callbacks are unique");
        NS_TEST_EXPECT_MSG_EQ(m_result.drops, 0u, utils::UbUtils::GetRuntimePacketDropReason());
        NS_TEST_EXPECT_MSG_EQ(m_result.duplicates, 0u, "No duplicate TP deliveries");
        NS_TEST_EXPECT_MSG_LT(m_result.end, MilliSeconds(5), "Simulation drains on its own");
        if (!m_healthyLatencies.empty())
        {
            m_result.healthyGbps =
                8.0 * healthyBytes * m_healthyLatencies.size() /
                ((m_lastHealthy - MicroSeconds(8)).GetSeconds() * 1e9);
            std::sort(m_healthyLatencies.begin(), m_healthyLatencies.end());
            m_result.p99Us = m_healthyLatencies.back().GetSeconds() * 1e6;
        }
        NS_TEST_EXPECT_MSG_EQ(sw->GetQueueManager()->GetSwitchBufferOccupancy().total_buffered_bytes,
                              0u, "RNIC byte accounting returns to zero");
        if (load == ADAPTIVE_STORE)
        {
            auto pacer = NodeList::GetNode(GPU)->GetObject<UbLdstInstance>()->GetNexusLocalPacer();
            NS_TEST_EXPECT_MSG_EQ(pacer->GetSplitChunkCount(), 2u, "Adaptive split reaches native LDST");
            NS_TEST_EXPECT_MSG_EQ(pacer->GetTotalLaunchOverhead(), MicroSeconds(6),
                                  "One extra GPU launch costs exactly 6 us");
            NS_TEST_EXPECT_MSG_EQ(m_computeCompletions, 1u, "COMPUTE completes while STORE is paced");
            NS_TEST_EXPECT_MSG_EQ(m_computeDuration, MicroSeconds(7), "COMPUTE keeps its native timing");
            std::cout << "Nexus LDST chunks=" << pacer->GetSplitChunkCount()
                      << " launch_us=" << pacer->GetTotalLaunchOverhead().GetMicroSeconds()
                      << " original_completions=" << m_completedStores.size()
                      << " compute_us=" << m_computeDuration.GetMicroSeconds() << '\n';
        }
        if (agent)
        {
            m_result.hpCnp = agent->GetLoop2()->GetEmittedHpCnpCount();
            m_result.lpCnp = agent->GetLoop2()->GetEmittedLpCnpCount();
            m_result.capUpdates = agent->GetHostController()->GetRateCapUpdateCount();
            const auto probes = agent->GetProbeEngine()->GetStats(dHealthy);
            m_result.probeReplies = probes.completed;
            m_result.minRtt = probes.minIdleRtt.value_or(probes.p50Rtt);
            NS_TEST_EXPECT_MSG_GT(probes.completed, 0u, "Actual MRd and CplD traverse the host");
            NS_TEST_EXPECT_MSG_EQ(agent->GetHostController()->IsSampling(), false,
                                  "Loop-3 demand timer disarms");
            for (const auto& snapshot : agent->GetVoqBank()->GetAllDomainSnapshots())
            {
                NS_TEST_EXPECT_MSG_EQ(snapshot.totalQueueBytes, 0u, "Every Nexus queue drains");
            }
            const auto hop = agent->GetTopology()->GetDomain(dSlow)->hops.back();
            m_result.recovered =
                agent->GetHostController()->GetHopLocalCap(hop) == DataRate("64Gbps");
        }

        std::cout << "Nexus E2E " << policy << " load=" << load << " pollution=" << pollution
                  << " HP_Gbps=" << m_result.healthyGbps << " HP_p99_us=" << m_result.p99Us
                  << " TX_PFC=" << m_result.pfc << " drops=" << m_result.drops
                  << " duplicate_TP=" << m_result.duplicates << " HP_CNP=" << m_result.hpCnp
                  << " LP_CNP=" << m_result.lpCnp << " replies=" << m_result.probeReplies
                  << " healthy_alarm_samples=" << m_result.healthyAlarms
                  << " slow_alarm_samples=" << m_result.slowAlarms
                  << " min_RTT_ns=" << (agent ? m_result.minRtt.GetNanoSeconds() : 0)
                  << " cap_updates=" << m_result.capUpdates << " min_cap_Gbps=" << m_result.minCapGbps
                  << " local_culprit_samples=" << m_result.localCulpritSamples
                  << " max_deficit_Gbps=" << m_result.maxDeficitGbps
                  << " min_slow_sender_Gbps=" << m_result.minSlowSenderGbps
                  << " recovered=" << m_result.recovered
                  << " end_us=" << m_result.end.GetMicroSeconds() << '\n';
        Simulator::Destroy();
        Names::Clear();
        return m_result;
    }

    void DoRun() override
    {
        BooleanValue ccEnabled;
        StringValue ccAlgorithm;
        GlobalValue::GetValueByName("UB_CC_ENABLED", ccEnabled);
        GlobalValue::GetValueByName("UB_CC_ALGO", ccAlgorithm);
        const auto clean = RunScenario("NEXUS_V2", HEALTHY);
        const auto fifo = RunScenario("FIFO", LP_HOL);
        const auto b3 = RunScenario("DOMAIN_RR", LP_HOL);
        const auto nexus = RunScenario("NEXUS_V2", LP_HOL);
        const auto polluted = RunScenario("NEXUS_V2", HEALTHY, true);
        const auto pollutedHol = RunScenario("NEXUS_V2", LP_HOL, true);
        const auto allHp = RunScenario("NEXUS_V2", ALL_HP);
        const auto local = RunScenario("NEXUS_V2", LOCAL_STORE);
        RunScenario("NEXUS_V2", ADAPTIVE_STORE);
        GlobalValue::Bind("UB_CC_ENABLED", ccEnabled);
        GlobalValue::Bind("UB_CC_ALGO", ccAlgorithm);
        Config::Reset();

        NS_TEST_EXPECT_MSG_GT(nexus.healthyGbps, clean.healthyGbps * 0.9, "Healthy HP goodput");
        NS_TEST_EXPECT_MSG_LT(nexus.p99Us, fifo.p99Us / 10, "10x lower healthy HP tail than FIFO");
        NS_TEST_EXPECT_MSG_LT(nexus.p99Us, b3.p99Us / 10, "10x lower healthy HP tail than B3");
        NS_TEST_EXPECT_MSG_LT(nexus.pfc, fifo.pfc / 2, "Less than half the FIFO RNIC pauses");
        NS_TEST_EXPECT_MSG_EQ(polluted.healthyAlarms, 0u, "Constant reverse delay adds no false alarm");
        const auto addedRtt = (polluted.minRtt - clean.minRtt).GetNanoSeconds();
        NS_TEST_EXPECT_MSG_LT_OR_EQ(std::abs(addedRtt - 4000), 50,
                                   "The +4 us offset is visible within serialization jitter");
        NS_TEST_EXPECT_MSG_GT(polluted.healthyGbps, clean.healthyGbps * 0.95,
                              "No healthy GPU collapse under reverse pollution");
        NS_TEST_EXPECT_MSG_EQ(pollutedHol.healthyAlarms, 0u,
                              "Reverse pollution spares the healthy GPU under LP congestion");
        NS_TEST_EXPECT_MSG_GT(pollutedHol.healthyGbps, clean.healthyGbps * 0.9,
                              "Healthy goodput survives combined LP congestion and pollution");
        NS_TEST_EXPECT_MSG_GT(allHp.hpCnp, 0u, "Kcrit acts on HP");
        NS_TEST_EXPECT_MSG_LT(allHp.minSlowSenderGbps, 400.0,
                              "The actual TP sender reacts to Direct-CNP");
        NS_TEST_EXPECT_MSG_EQ(allHp.capUpdates, 0u, "Pure network overload never caps local traffic");
        NS_TEST_EXPECT_MSG_GT(local.localCulpritSamples, 0u, "Attribute the shared hop to local traffic");
        NS_TEST_EXPECT_MSG_GT(local.maxDeficitGbps, 0.0, "Measure a residual HP deficit");
        NS_TEST_EXPECT_MSG_GT(local.capUpdates, 0u, "A local culprit must request a restrictive cap");
        NS_TEST_EXPECT_MSG_LT(local.minCapGbps, 64.0, "The cap tracks the residual HP deficit");
        NS_TEST_EXPECT_MSG_EQ(local.recovered, true, "The cap recovers after withdrawing load");
    }

    NexusResult m_result;
    Ptr<UbHostDcqcn> m_slowSender;
    std::set<std::pair<uint32_t, uint32_t>> m_received;
    std::map<uint32_t, Time> m_releases;
    std::vector<Time> m_healthyLatencies;
    std::set<uint32_t> m_completedStores;
    uint32_t m_writeCompletions{0};
    uint32_t m_expectedWrites{0};
    std::vector<std::pair<Ptr<UbTransportChannelManager>, uint32_t>> m_endpoints;
    uint32_t m_duplicateStoreCompletions{0};
    Time m_lastHealthy;
    Time m_computeStart;
    Time m_computeDuration;
    uint32_t m_computeCompletions{0};
};

class NexusE2eSuite : public TestSuite
{
  public:
    NexusE2eSuite()
        : TestSuite("ub-nexus-e2e-test", Type::SYSTEM)
    {
        AddTestCase(new NexusE2eTest(), TestCase::Duration::QUICK);
    }
};

NexusE2eSuite g_nexusE2eSuite;

} // namespace
} // namespace ns3
