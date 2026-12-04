// SPDX-License-Identifier: GPL-2.0-only

#include "ub-nexus-rnic-agent.h"

#include "ub-nexus-host-controller.h"
#include "ub-nexus-local-pacer.h"
#include "ub-nexus-loop1-controller.h"
#include "ub-nexus-loop2-direct-cnp.h"
#include "ub-nexus-probe-engine.h"
#include "ub-nexus-topo-table.h"
#include "ub-nexus-voq-bank.h"

#include "ns3/boolean.h"
#include "ns3/names.h"
#include "ns3/node-list.h"
#include "ns3/ub-cbfc.h"
#include "ns3/ub-ingress-queue.h"
#include "ns3/ub-ldst-instance.h"
#include "ns3/ub-port.h"
#include "ns3/ub-switch-allocator.h"
#include "ns3/ub-switch.h"
#include "ns3/ub-utils.h"

#include <algorithm>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(UbNexusRnicAgent);

namespace
{

Ptr<UbPacketQueue>
CreateGeneratedQueue(Ptr<UbPort> port, uint8_t vl)
{
    auto queue = CreateObject<UbPacketQueue>();
    const uint32_t id = port->GetIfIndex();
    queue->SetInPortId(id);
    queue->SetOutPortId(id);
    queue->SetIngressPriority(vl);
    port->GetNode()->GetObject<UbSwitch>()->RegisterTpWithAllocator(queue, id, vl);
    return queue;
}

class NexusRnicQueueTag : public Tag
{
  public:
    static TypeId GetTypeId()
    {
        static TypeId tid = TypeId("ns3::NexusRnicQueueTag")
                                .SetParent<Tag>()
                                .AddConstructor<NexusRnicQueueTag>();
        return tid;
    }

    TypeId GetInstanceTypeId() const override { return GetTypeId(); }
    uint32_t GetSerializedSize() const override { return 2; }
    void Serialize(TagBuffer buffer) const override { buffer.WriteU16(domain); }
    void Deserialize(TagBuffer buffer) override { domain = buffer.ReadU16(); }
    void Print(std::ostream& stream) const override { stream << "domain=" << domain; }

    NexusDomainId domain{NEXUS_INVALID_DOMAIN};
};

NS_OBJECT_ENSURE_REGISTERED(NexusRnicQueueTag);

} // namespace

TypeId
UbNexusRnicAgent::GetTypeId()
{
    static TypeId tid = TypeId("ns3::UbNexusRnicAgent")
                            .SetParent<Object>()
                            .SetGroupName("UnifiedBus")
                            .AddConstructor<UbNexusRnicAgent>();
    return tid;
}

void
UbNexusRnicAgent::Init(Ptr<UbSwitch> sw, uint32_t pciePort)
{
    const auto node = sw->GetObject<Node>();
    const auto id = node->GetId();
    const uint32_t netPort = 1 - pciePort;
    m_switch = PeekPointer(sw);
    m_pciePort = DynamicCast<UbPort>(node->GetDevice(pciePort));
    m_netPort = DynamicCast<UbPort>(node->GetDevice(netPort));
    m_cbfc = DynamicCast<UbCbfc>(m_pciePort->GetFlowControl());
    NS_ABORT_MSG_IF(m_cbfc->GetFcType() != FcType::CBFC_SINGLE_VC0,
                    "Nexus v2 requires a single-VC0 RNIC PCIe port");
    NS_ABORT_MSG_IF(!DynamicCast<UbRoundRobinAllocator>(sw->GetAllocator()),
                    "Nexus v2 requires the SP allocator on the RNIC");

    m_topo = CreateObject<UbNexusTopoTable>();
    m_topo->BuildFromTopology(id, pciePort);
    const auto count = m_topo->GetDomainCount();
    NS_ABORT_MSG_IF(count == 0, "Nexus RNIC has no downstream domains");

    m_voq = CreateObject<UbNexusVoqBank>();
    m_voq->Init(id, netPort, pciePort, sw->GetAllocator(), count);

    m_probe = CreateObject<UbNexusProbeEngine>();
    m_probe->Init(id,
                  pciePort,
                  m_topo,
                  MakeCallback(&UbNexusRnicAgent::OnProbeReply, this),
                  MakeCallback(&UbNexusRnicAgent::InjectForwardProbe, this));
    m_probe->SetReverseProbeCallback(MakeCallback(&UbNexusRnicAgent::InjectReverseProbe, this));
    m_loop1 = CreateObject<UbNexusLoop1Controller>();
    std::vector<Time> idleRtt;
    for (NexusDomainId d = 0; d < count; ++d)
    {
        idleRtt.push_back(m_topo->GetDomain(d)->idleRttBase);
    }
    m_loop1->Init(count,
                  idleRtt,
                  MakeCallback(&UbNexusProbeEngine::IssueImmediateProbe, PeekPointer(m_probe)),
                  MakeCallback(&UbNexusRnicAgent::WakePcie, this));
    m_probe->TraceConnectWithoutContext(
        "ProbeSent", MakeCallback(&UbNexusLoop1Controller::OnProbeSent, PeekPointer(m_loop1)));

    m_loop2 = CreateObject<UbNexusLoop2DirectCnp>();
    m_loop2->Init(id, netPort, m_topo, MakeCallback(&UbNexusRnicAgent::EmitCnp, this));
    m_host = CreateObject<UbNexusHostController>();
    m_host->Init(id,
                 m_topo,
                 m_voq,
                 MakeCallback(&UbNexusLoop1Controller::IsDomainCongested, PeekPointer(m_loop1)),
                 MakeCallback(&UbNexusRnicAgent::OnHostSample, this),
                 m_loop2);

    BooleanValue hostYield;
    m_host->GetAttribute("EnableHostYield", hostYield);
    if (hostYield.Get())
    {
        AttachLocalPacers();
    }

    m_cbfc->EnableNexusProbes();
    m_cbfc->SetVc0RestoreCallback(MakeCallback(&UbNexusRnicAgent::OnVc0CreditRestored, this));
    m_cnpCounts.resize(count);
    m_traceEnabled = utils::UbUtils::IsTraceEnabled();
    if (m_traceEnabled)
    {
        m_lastAlarmState.resize(count);
    }
}

void
UbNexusRnicAgent::AttachLocalPacers()
{
    for (auto id : m_topo->GetHostDeviceNodes())
    {
        auto device = NodeList::GetNode(id);
        auto ldst = device->GetObject<UbLdstInstance>();
        if (!ldst || ldst->GetNexusLocalPacer())
        {
            continue;
        }
        const auto* domain = m_topo->GetDomain(m_topo->ResolveDestNode(id));
        const auto bandwidth = m_topo->GetHop(domain->hops.back())->bandwidth;
        const bool isCpu = !domain->isGpu && !domain->isDram &&
                           Names::FindName(device).find("GPU") == std::string::npos;
        auto pacer = CreateObject<UbNexusLocalPacer>();
        ldst->SetNexusLocalPacer(pacer, isCpu, bandwidth);
        m_host->AttachLocalPacer(id, pacer);
        m_pacers.emplace(id, pacer);
    }
}

NexusDomainId
UbNexusRnicAgent::ResolveDomain(Ptr<Packet> packet) const
{
    switch (m_switch->GetPacketType(packet))
    {
    case UB_URMA_DATA_PACKET:
    {
        ParsedURMAHeaders headers;
        m_switch->ParseURMAPacketHeader(packet, headers);
        return m_topo->ResolveDestNode(utils::IpToNodeId(headers.ipv4Header.GetDestination()));
    }
    case UB_LDST_DATA_PACKET:
    {
        ParsedLdstHeaders headers;
        m_switch->ParseLdstPacketHeader(packet, headers);
        return m_topo->ResolveDestNode(headers.network.destination.nodeId);
    }
    case UB_CTP_DATA_PACKET:
    {
        ParsedCtpHeaders headers;
        RoutingKey key{};
        m_switch->ParseCtpPacketHeader(packet, headers);
        m_switch->GetCtpRoutingKey(headers, key);
        return m_topo->ResolveDestNode(utils::IpToNodeId(Ipv4Address(key.dip)));
    }
    default:
        return NEXUS_INVALID_DOMAIN;
    }
}

Ptr<UbPacketQueue>
UbNexusRnicAgent::OnRnicForwardEnqueue(Ptr<Packet> packet,
                                       uint32_t inPort,
                                       uint32_t outPort,
                                       uint32_t priority)
{
    if (inPort != m_netPort->GetIfIndex() || outPort != m_pciePort->GetIfIndex())
    {
        return nullptr;
    }
    NexusRnicQueueTag tag;
    tag.domain = ResolveDomain(packet);
    if (tag.domain == NEXUS_INVALID_DOMAIN)
    {
        return nullptr;
    }
    packet->AddPacketTag(tag);
    auto queue = m_voq->EnqueuePacket(tag.domain, m_voq->ClassifyVl(priority), priority, packet);
    m_managedQueues.insert(PeekPointer(queue));
    return queue;
}

void
UbNexusRnicAgent::OnRnicPostEnqueue(Ptr<Packet> packet, uint32_t inPort, uint32_t outPort,
                                    uint32_t priority)
{
    NexusRnicQueueTag tag;
    if (inPort != m_netPort->GetIfIndex() || outPort != m_pciePort->GetIfIndex() ||
        !packet->PeekPacketTag(tag))
    {
        return;
    }
    m_host->NotifyActivity();
    m_loop1->OnDomainQueueUpdated(m_voq->GetDomainSnapshot(tag.domain),
                                  m_cbfc->GetVc0FreeCreditRatio());
    RefreshProbeState();

    if (m_switch->GetPacketType(packet) != UB_URMA_DATA_PACKET)
    {
        return;
    }
    ParsedURMAHeaders headers;
    m_switch->ParseURMAPacketHeader(packet, headers);
    if (headers.transportHeader.GetTPOpcode() !=
        static_cast<uint8_t>(TpOpcode::TP_OPCODE_RELIABLE_TA))
    {
        return;
    }
    NexusCnpTriggerMeta meta;
    meta.flow = {headers.ipv4Header.GetSource().Get(),
                 headers.ipv4Header.GetDestination().Get(),
                 headers.transportHeader.GetSrcTpn(),
                 headers.transportHeader.GetDestTpn(),
                 static_cast<uint8_t>(priority)};
    meta.udpSport = headers.udpHeader.GetSourcePort();
    meta.udpDport = headers.udpHeader.GetDestinationPort();
    meta.routingType = headers.datalinkPacketHeader.GetRoutingType();
    meta.domainId = tag.domain;
    meta.trafficClass = m_voq->ClassifyVl(priority);
    if (m_loop2->EvaluateAndMaybeEmit(
            meta,
            m_voq->GetAllDomainSnapshots(),
            [this](NexusDomainId d) { return m_loop1->IsDomainCongested(d); },
            m_sharedHops))
    {
        ++m_cnpCounts[tag.domain][static_cast<size_t>(meta.trafficClass)];
        utils::UbUtils::DcqcnCnpNotify(m_netPort->GetNode()->GetId(), meta.flow.srcTpn,
                                      "DIRECT_TX", 1, false);
        TraceDomain(m_voq->GetDomainSnapshot(tag.domain), m_cbfc->GetVc0FreeCreditRatio());
    }
}

void
UbNexusRnicAgent::OnRnicDequeue(Ptr<Packet> packet, uint32_t inPort, uint32_t outPort,
                                uint32_t priority)
{
    NexusRnicQueueTag tag;
    if (inPort != m_netPort->GetIfIndex() || outPort != m_pciePort->GetIfIndex() ||
        !packet->RemovePacketTag(tag))
    {
        return;
    }
    m_voq->OnPacketDequeued(tag.domain, m_voq->ClassifyVl(priority), packet->GetSize());
    m_loop1->OnDomainQueueUpdated(m_voq->GetDomainSnapshot(tag.domain),
                                  m_cbfc->GetVc0FreeCreditRatio());
    RefreshProbeState();
    m_probe->OnBytesDispatched(tag.domain, packet->GetSize());
}

Ptr<UbIngressQueue>
UbNexusRnicAgent::SelectNextPcieQueue(Ptr<UbPort> port)
{
    if (port != m_pciePort)
    {
        return nullptr;
    }
    const double ratio = m_cbfc->GetVc0FreeCreditRatio();
    return m_voq->SelectNextDataQueue(
        [this, ratio](NexusDomainId d) { return m_loop1->IsDomainGated(d, ratio); },
        [this](Ptr<UbIngressQueue> queue) { return m_cbfc->IsFcLimited(queue); });
}

Ptr<UbIngressQueue>
UbNexusRnicAgent::SelectGeneratedQueue(Ptr<UbPort> port) const
{
    if (port == m_pciePort && m_forwardProbes && !m_forwardProbes->IsEmpty() &&
        !m_cbfc->IsFcLimited(m_forwardProbes))
    {
        return m_forwardProbes;
    }
    if (port == m_netPort)
    {
        for (const auto& [vl, queue] : m_directCnps)
        {
            if (!queue->IsEmpty() && !port->GetFlowControl()->IsFcLimited(queue))
            {
                return queue;
            }
        }
    }
    return nullptr;
}

bool
UbNexusRnicAgent::IsManagedQueue(const UbIngressQueue* queue) const
{
    return m_managedQueues.contains(queue);
}

void
UbNexusRnicAgent::OnVc0CreditRestored()
{
    m_loop1->OnVc0CreditRestored(m_cbfc->GetVc0FreeCreditRatio());
    RefreshProbeState();
}

void
UbNexusRnicAgent::WakePcie()
{
    RefreshProbeState();
    m_pciePort->TriggerTransmit();
}

void
UbNexusRnicAgent::RefreshProbeState()
{
    const double ratio = m_cbfc->GetVc0FreeCreditRatio();
    for (NexusDomainId d = 0; d < m_topo->GetDomainCount(); ++d)
    {
        const auto snapshot = m_voq->GetDomainSnapshot(d);
        m_probe->SetDomainIdle(d, snapshot.totalQueueBytes == 0);
        m_probe->EnsureGatedKeepalive(d, m_loop1->ShouldSendGatedKeepaliveProbe(d, ratio));
        if (m_traceEnabled)
        {
            const auto state = std::make_pair(m_loop1->IsDomainCongested(d),
                                              m_loop1->IsDomainGated(d, ratio));
            if (state != m_lastAlarmState[d])
            {
                m_lastAlarmState[d] = state;
                TraceDomain(snapshot, ratio);
            }
        }
    }
}

void
UbNexusRnicAgent::OnProbeReply(const NexusProbeReply& reply)
{
    m_loop1->OnProbeReply(reply,
                          m_voq->GetDomainSnapshot(reply.domainId),
                          m_cbfc->GetVc0FreeCreditRatio());
    RefreshProbeState();
}

std::optional<uint32_t>
UbNexusRnicAgent::GetProbeOutput(uint32_t node, const UbNexusProbeTag& tag) const
{
    const auto* domain = m_topo->GetDomain(tag.domainId);
    if (!domain || domain->destNodeId != tag.destNodeId)
    {
        return std::nullopt;
    }
    for (auto h : domain->hops)
    {
        const auto* hop = m_topo->GetHop(h);
        if (tag.isReply && hop->toNode == node)
        {
            return hop->toPort;
        }
        if (!tag.isReply && hop->fromNode == node)
        {
            return hop->fromPort;
        }
    }
    return std::nullopt;
}

bool
UbNexusRnicAgent::InterceptProbePacket(Ptr<UbPort> port, Ptr<Packet> packet)
{
    UbNexusProbeTag tag;
    if (!packet->PeekPacketTag(tag) || tag.rnicNodeId != m_netPort->GetNode()->GetId())
    {
        return false;
    }
    const auto node = port->GetNode()->GetId();
    if (tag.isReply && port == m_pciePort)
    {
        // A timed-out probe is still a control frame terminating at this RNIC.
        m_probe->HandleReplyAtRnic(packet);
        return true;
    }
    if (!tag.isReply && tag.destNodeId == node)
    {
        const auto now = Simulator::Now();
        const auto txBytes = port->GetTxBytes();
        auto& previous = m_reverseSamples[node];
        const auto elapsed = now - previous.first;
        const double rate = elapsed.IsStrictlyPositive()
                                ? 8.0 * (txBytes - previous.second) / elapsed.GetSeconds()
                                : 0.0;
        previous = {now, txBytes};
        return m_probe->HandleForwardProbeAtDest(node, packet, rate, port->GetIfIndex());
    }
    return false;
}

void
UbNexusRnicAgent::InjectForwardProbe(Ptr<Packet> packet)
{
    if (!m_forwardProbes)
    {
        m_forwardProbes = CreateGeneratedQueue(m_pciePort, UB_PRIORITY_DEFAULT);
        m_managedQueues.insert(PeekPointer(m_forwardProbes));
    }
    m_forwardProbes->Push(packet);
    m_pciePort->TriggerTransmit();
}

void
UbNexusRnicAgent::InjectReverseProbe(uint32_t nodeId, uint32_t ingressPort, Ptr<Packet> packet)
{
    auto node = NodeList::GetNode(nodeId);
    auto port = DynamicCast<UbPort>(node->GetDevice(ingressPort));
    UbNexusProbeTag tag;
    packet->PeekPacketTag(tag);
    const auto priority = tag.d2bBypass ? 1 : UB_PRIORITY_DEFAULT;
    node->GetObject<UbSwitch>()->PushPacketToVoq(packet, ingressPort, priority, ingressPort);
    port->TriggerTransmit();
}

void
UbNexusRnicAgent::EmitCnp(Ptr<Packet> packet, uint8_t vl)
{
    auto& queue = m_directCnps[vl];
    if (!queue)
    {
        queue = CreateGeneratedQueue(m_netPort, vl);
        m_managedQueues.insert(PeekPointer(queue));
    }
    queue->Push(packet);
    m_netPort->TriggerTransmit();
}

void
UbNexusRnicAgent::OnHostSample(uint64_t sharedHops)
{
    m_sharedHops = sharedHops;
    if (!m_traceEnabled)
    {
        return;
    }
    const auto id = m_netPort->GetNode()->GetId();
    const auto ratio = m_cbfc->GetVc0FreeCreditRatio();
    for (const auto& snap : m_voq->GetAllDomainSnapshots())
    {
        TraceDomain(snap, ratio);
    }
    for (NexusHopId h = 0; h < m_topo->GetHopCount(); ++h)
    {
        const auto* hop = m_topo->GetHop(h);
        if (hop->isRootPcieHop || m_topo->GetDomainsOnHop(h).empty())
        {
            continue;
        }
        const auto stats = m_host->GetHopStats(h);
        auto state = NexusYieldState::STATE0_BYPASS;
        Time launchOverhead;
        for (auto& [src, pacer] : m_pacers)
        {
            for (auto dest : m_topo->GetHostDeviceNodes())
            {
                const auto path = m_topo->FindLocalFlowHops(src, dest);
                if (std::find(path.begin(), path.end(), h) != path.end())
                {
                    state = std::max(state, pacer->GetCurrentState(dest));
                    launchOverhead += pacer->GetFlowStats(dest).totalLaunchOverhead;
                }
            }
        }
        utils::UbUtils::NexusLoop3Notify(id, h, stats.culprit, stats.localShare,
                                        stats.deltaRNeedBps, stats.capBps.GetBitRate(),
                                        state, launchOverhead);
    }
}

void
UbNexusRnicAgent::TraceDomain(const NexusDomainSnapshot& snapshot, double ratio) const
{
    if (m_traceEnabled)
    {
        const auto d = snapshot.domainId;
        utils::UbUtils::NexusAgentNotify(m_netPort->GetNode()->GetId(), snapshot,
                                        m_loop1->GetLastRtt(d),
                                        m_loop1->GetRttFloor(d),
                                        m_loop1->IsDomainCongested(d),
                                        m_loop1->IsDomainGated(d, ratio),
                                        m_cnpCounts[d][1],
                                        m_cnpCounts[d][0],
                                        ratio,
                                        m_loop1->GetTieBreakerTriggerCount());
    }
}

bool
UbNexusRnicAgent::HasPendingControlWork() const
{
    if (m_host->IsSampling())
    {
        return true;
    }
    for (NexusDomainId d = 0; d < m_topo->GetDomainCount(); ++d)
    {
        if (m_probe->GetStats(d).inFlight > 0)
        {
            return true;
        }
    }
    return false;
}

void
UbNexusRnicAgent::DoDispose()
{
    if (m_cbfc)
    {
        m_cbfc->SetVc0RestoreCallback({});
    }
    for (Ptr<Object> component : {Ptr<Object>(m_host), Ptr<Object>(m_loop1), Ptr<Object>(m_probe),
                                  Ptr<Object>(m_loop2), Ptr<Object>(m_voq), Ptr<Object>(m_topo)})
    {
        if (component)
        {
            component->Dispose();
        }
    }
    m_pacers.clear();
    m_reverseSamples.clear();
    m_cnpCounts.clear();
    m_managedQueues.clear();
    m_forwardProbes = nullptr;
    m_directCnps.clear();
    m_host = nullptr;
    m_loop1 = nullptr;
    m_probe = nullptr;
    m_loop2 = nullptr;
    m_voq = nullptr;
    m_topo = nullptr;
    m_cbfc = nullptr;
    m_pciePort = nullptr;
    m_netPort = nullptr;
    m_switch = nullptr;
    Object::DoDispose();
}

Ptr<UbNexusTopoTable> UbNexusRnicAgent::GetTopology() const { return m_topo; }
Ptr<UbNexusVoqBank> UbNexusRnicAgent::GetVoqBank() const { return m_voq; }
Ptr<UbNexusProbeEngine> UbNexusRnicAgent::GetProbeEngine() const { return m_probe; }
Ptr<UbNexusLoop1Controller> UbNexusRnicAgent::GetLoop1() const { return m_loop1; }
Ptr<UbNexusLoop2DirectCnp> UbNexusRnicAgent::GetLoop2() const { return m_loop2; }
Ptr<UbNexusHostController> UbNexusRnicAgent::GetHostController() const { return m_host; }

Ptr<UbNexusRnicAgent>
UbNexusRuntime::Install(Ptr<Node> node)
{
    auto sw = node->GetObject<UbSwitch>();
    if (!sw || sw->GetNodeType() != UB_SWITCH || !sw->IsNexusRxEnabled())
    {
        return nullptr;
    }
    if (auto existing = sw->GetNexusRnicAgent())
    {
        return existing;
    }
    const auto pcie = sw->FindNexusRnicPciePort();
    if (!pcie)
    {
        return nullptr;
    }
    auto agent = CreateObject<UbNexusRnicAgent>();
    agent->Init(sw, *pcie);
    sw->SetNexusRnicAgent(agent);
    const auto topo = agent->GetTopology();
    for (NexusHopId h = 0; h < topo->GetHopCount(); ++h)
    {
        const auto* hop = topo->GetHop(h);
        if (hop->fromNode != node->GetId())
        {
            auto transit = NodeList::GetNode(hop->fromNode)->GetObject<UbSwitch>();
            transit->RegisterNexusProbeSource(node->GetId(), agent, hop->fromPort);
        }
    }
    return agent;
}

void
UbNexusRuntime::InstallAll()
{
    for (auto it = NodeList::Begin(); it != NodeList::End(); ++it)
    {
        Install(*it);
    }
}

bool
UbNexusRuntime::HasPendingControlWork()
{
    for (auto it = NodeList::Begin(); it != NodeList::End(); ++it)
    {
        auto sw = (*it)->GetObject<UbSwitch>();
        auto agent = sw ? sw->GetNexusRnicAgent() : nullptr;
        if (agent && agent->HasPendingControlWork())
        {
            return true;
        }
    }
    return false;
}

bool
UbNexusRuntime::ProbeExemptsPostedCredit(Ptr<Packet> packet)
{
    UbNexusProbeTag tag;
    if (!packet || !packet->PeekPacketTag(tag) || !tag.relaxedOrdering ||
        tag.rnicNodeId >= NodeList::GetNNodes())
    {
        return false;
    }
    auto sw = NodeList::GetNode(tag.rnicNodeId)->GetObject<UbSwitch>();
    auto agent = sw ? sw->GetNexusRnicAgent() : nullptr;
    return agent && agent->GetProbeEngine()->GetProbeZeroPostedCredit();
}

} // namespace ns3
