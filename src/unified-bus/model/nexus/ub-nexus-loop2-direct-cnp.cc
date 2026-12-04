// SPDX-License-Identifier: GPL-2.0-only
#include "ub-nexus-loop2-direct-cnp.h"

#ifdef NS3_NEXUS_LOOP2_HAS_TOPO_TABLE
#include "ub-nexus-topo-table.h"
#endif

#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/simulator.h"
#include "ns3/ub-datalink.h"
#include "ns3/ub-header.h"
#include "ns3/ub-port.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <utility>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(UbNexusLoop2DirectCnp);

TypeId
UbNexusLoop2DirectCnp::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::UbNexusLoop2DirectCnp")
            .SetParent<Object>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbNexusLoop2DirectCnp>()
            .AddAttribute("EnableDirectCnp",
                          "Enable network-side Direct-CNP.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLoop2DirectCnp::m_enableDirectCnp),
                          MakeBooleanChecker())
            .AddAttribute("EnableSharedHopLinkage",
                          "Use RED pressure from other domains on a saturated shared hop.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLoop2DirectCnp::m_enableSharedHopLinkage),
                          MakeBooleanChecker())
            .AddAttribute("EnableHpCritGuard",
                          "Send an emergency CNP at the critical threshold on either class.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLoop2DirectCnp::m_enableHpCritGuard),
                          MakeBooleanChecker())
            .AddAttribute("RequireDualGateConfirmation",
                          "Require downstream congestion or shared-hop pressure for normal RED.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLoop2DirectCnp::m_requireDualGateConfirmation),
                          MakeBooleanChecker())
            .AddAttribute("KminRatio",
                          "Fraction of the dynamic byte budget at which RED starts.",
                          DoubleValue(0.20),
                          MakeDoubleAccessor(&UbNexusLoop2DirectCnp::m_kMinRatio),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("KmaxRatio",
                          "Fraction of the dynamic byte budget at which RED reaches certainty.",
                          DoubleValue(0.65),
                          MakeDoubleAccessor(&UbNexusLoop2DirectCnp::m_kMaxRatio),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("KcritRatio",
                          "Fraction of the dynamic byte budget for the emergency guard.",
                          DoubleValue(0.85),
                          MakeDoubleAccessor(&UbNexusLoop2DirectCnp::m_kCritRatio),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("KminFloorBytes",
                          "Minimum RED start threshold, subject to the dynamic byte budget.",
                          UintegerValue(16384),
                          MakeUintegerAccessor(&UbNexusLoop2DirectCnp::m_kMinFloorBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("DirectCnpMinInterval",
                          "Minimum elapsed simulated time between CNPs for the same transport flow.",
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UbNexusLoop2DirectCnp::m_minInterval),
                          MakeTimeChecker(Seconds(0)));
    return tid;
}

#ifdef NS3_NEXUS_LOOP2_HAS_TOPO_TABLE
void
UbNexusLoop2DirectCnp::Init(uint32_t,
                           uint32_t,
                           Ptr<UbNexusTopoTable> topo,
                           EmitCallback emitCnpCb)
{
    Init(
        [topo](NexusDomainId domainId) {
            const auto* domain = topo ? topo->GetDomain(domainId) : nullptr;
            return domain ? domain->downstreamSharedMask : uint64_t{0};
        },
        emitCnpCb);
}
#else
void
UbNexusLoop2DirectCnp::Init(uint32_t, uint32_t, Ptr<UbNexusTopoTable>, EmitCallback emitCnpCb)
{
    // Wave-1 builds this module independently of the topology table.
    Init({}, emitCnpCb);
}
#endif

void
UbNexusLoop2DirectCnp::Init(DownstreamSharedHops sharedHops, EmitCallback emitCnpCb)
{
    m_sharedHops = std::move(sharedHops);
    m_emitCnp = emitCnpCb;
}

void
UbNexusLoop2DirectCnp::DoDispose()
{
    m_emitCnp.Nullify();
    m_sharedHops = {};
    m_lastCnp.clear();
    m_random = nullptr;
    Object::DoDispose();
}

namespace
{

uint64_t
ScaleAndCap(double ratio, uint64_t budget, uint64_t limit)
{
    const auto scaled = ratio * static_cast<double>(budget);
    return scaled >= static_cast<double>(limit) ? limit : static_cast<uint64_t>(scaled);
}

} // namespace

UbNexusLoop2DirectCnp::Thresholds
UbNexusLoop2DirectCnp::ComputeThresholds(uint64_t tMaxBytes) const
{
    if (tMaxBytes < 4)
    {
        return {0, 0, 0, tMaxBytes};
    }

    const auto kMin = std::max(std::clamp(m_kMinFloorBytes, uint64_t{1}, tMaxBytes - 3),
                               ScaleAndCap(m_kMinRatio, tMaxBytes, tMaxBytes - 3));
    const auto kMax = std::max(kMin + 1, ScaleAndCap(m_kMaxRatio, tMaxBytes, tMaxBytes - 2));
    const auto kCrit = std::max(kMax + 1, ScaleAndCap(m_kCritRatio, tMaxBytes, tMaxBytes - 1));
    return {kMin, kMax, kCrit, tMaxBytes};
}

double
UbNexusLoop2DirectCnp::RedProbability(const NexusDomainSnapshot& snapshot,
                                     const Thresholds& limits)
{
    if (limits.kMin == 0 || snapshot.totalQueueBytes <= limits.kMin)
    {
        return 0.0;
    }
    return static_cast<double>(std::min(snapshot.totalQueueBytes, limits.kMax) - limits.kMin) /
           static_cast<double>(limits.kMax - limits.kMin);
}

double
UbNexusLoop2DirectCnp::SharedHopPressure(
    const NexusDomainSnapshot& trigger,
    const std::vector<NexusDomainSnapshot>& snapshots,
    const std::function<bool(NexusDomainId)>& isDomainCongested,
    uint64_t saturatedSharedHopMask) const
{
    if (!m_enableSharedHopLinkage || !m_sharedHops)
    {
        return 0.0;
    }

    const uint64_t triggerHops = m_sharedHops(trigger.domainId);
    uint64_t saturated = saturatedSharedHopMask & triggerHops;
    if (triggerHops == 0)
    {
        return 0.0;
    }

    // Loop-1 can establish saturation even before Loop-3 publishes a hop mask.
    for (const auto& peer : snapshots)
    {
        if (peer.domainId == trigger.domainId)
        {
            continue;
        }
        const uint64_t commonHops = triggerHops & m_sharedHops(peer.domainId);
        if ((commonHops & ~saturated) != 0 && isDomainCongested &&
            isDomainCongested(peer.domainId))
        {
            const auto limits = ComputeThresholds(peer.dtMaxBytes);
            if (limits.kMin != 0 && peer.totalQueueBytes >= limits.kMin)
            {
                saturated |= commonHops;
            }
        }
    }

    double pressure = 0.0;
    for (const auto& peer : snapshots)
    {
        if (peer.domainId != trigger.domainId && (saturated & m_sharedHops(peer.domainId)) != 0)
        {
            pressure = std::max(pressure, RedProbability(peer, ComputeThresholds(peer.dtMaxBytes)));
        }
    }
    return pressure;
}

bool
UbNexusLoop2DirectCnp::EvaluateAndMaybeEmit(
    const NexusCnpTriggerMeta& meta,
    const std::vector<NexusDomainSnapshot>& allSnapshots,
    const std::function<bool(NexusDomainId)>& isDomainCongested,
    uint64_t saturatedSharedHopMask)
{
    if (!m_enableDirectCnp || m_emitCnp.IsNull() || meta.domainId == NEXUS_INVALID_DOMAIN)
    {
        return false;
    }

    const auto trigger = std::find_if(allSnapshots.begin(),
                                      allSnapshots.end(),
                                      [&meta](const NexusDomainSnapshot& snapshot) {
                                          return snapshot.domainId == meta.domainId;
                                      });
    if (trigger == allSnapshots.end())
    {
        return false;
    }
    const auto limits = ComputeThresholds(trigger->dtMaxBytes);
    if (limits.kMin == 0 || trigger->totalQueueBytes < limits.kMin)
    {
        return false;
    }

    const bool hp = meta.trafficClass == NexusTrafficClass::HP;
    const bool emergency = m_enableHpCritGuard && trigger->totalQueueBytes >= limits.kCrit;
    if (hp && !emergency)
    {
        return false;
    }

    const auto now = Simulator::Now();
    const auto last = m_lastCnp.find(meta.flow);
    if (last != m_lastCnp.end() && (now - last->second) < m_minInterval)
    {
        return false;
    }

    if (!emergency)
    {
        const double pressure =
            SharedHopPressure(*trigger, allSnapshots, isDomainCongested, saturatedSharedHopMask);
        if (m_requireDualGateConfirmation && pressure == 0.0 &&
            (!isDomainCongested || !isDomainCongested(meta.domainId)))
        {
            return false;
        }
        const double p = std::max(RedProbability(*trigger, limits), pressure);
        if (p <= 0.0 || (p < 1.0 && m_random->GetValue() >= p))
        {
            return false;
        }
    }

    auto packet = BuildDirectCnpPacket(meta);
    m_lastCnp.insert_or_assign(meta.flow, now);
    ++(hp ? m_emittedHp : m_emittedLp);
    m_emitCnp(packet, meta.flow.vl);
    return true;
}

Ptr<Packet>
UbNexusLoop2DirectCnp::BuildDirectCnpPacket(const NexusCnpTriggerMeta& meta,
                                           uint8_t ecn,
                                           bool location)
{
    auto packet = Create<Packet>();

    UbCnpExtTph cnpHeader;
    cnpHeader.SetEcn(ecn);
    cnpHeader.SetLocation(location);
    packet->AddHeader(cnpHeader);

    UbTransportHeader transportHeader;
    transportHeader.SetLastPacket(false);
    transportHeader.SetTPOpcode(TpOpcode::TP_OPCODE_CNP);
    transportHeader.SetNLP(0);
    transportHeader.SetSrcTpn(meta.flow.dstTpn);
    transportHeader.SetDestTpn(meta.flow.srcTpn);
    transportHeader.SetAckRequest(0);
    transportHeader.SetErrorFlag(0);
    transportHeader.SetPsn(0);
    transportHeader.SetTpMsn(0);
    packet->AddHeader(transportHeader);

    UbPort::AddUdpHeader(packet, meta.udpDport, meta.udpSport);
    UbPort::AddIpv4Header(packet, Ipv4Address(meta.flow.dstIp), Ipv4Address(meta.flow.srcIp));
    UbPort::AddNetHeader(packet);
    UbDataLink::AddPacketHeader(packet,
                                false,
                                false,
                                meta.flow.vl,
                                meta.flow.vl,
                                meta.routingType,
                                UbDatalinkHeaderConfig::PACKET_IPV4);
    return packet;
}

uint64_t
UbNexusLoop2DirectCnp::GetEmittedLpCnpCount() const
{
    return m_emittedLp;
}

uint64_t
UbNexusLoop2DirectCnp::GetEmittedHpCnpCount() const
{
    return m_emittedHp;
}

int64_t
UbNexusLoop2DirectCnp::AssignStreams(int64_t stream)
{
    m_random->SetStream(stream);
    return 1;
}

} // namespace ns3
