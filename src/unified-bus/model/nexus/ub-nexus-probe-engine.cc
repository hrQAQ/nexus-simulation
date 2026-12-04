// SPDX-License-Identifier: GPL-2.0-only
#include "ub-nexus-probe-engine.h"

#include "ns3/abort.h"
#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/enum.h"
#include "ns3/log.h"
#include "ns3/packet.h"
#include "ns3/simulator.h"
#include "ns3/ub-datalink.h"
#include "ns3/ub-ldst-packet-utils.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("UbNexusProbeEngine");
NS_OBJECT_ENSURE_REGISTERED(UbNexusProbeEngine);

namespace
{

constexpr auto PROBE_HEADER_CONFIG = UbDatalinkHeaderConfig::PACKET_CNA24;

Ptr<Packet>
BuildProbePacket(const UbNexusProbeTag& tag, uint32_t wireBytes)
{
    const bool reply = tag.isReply == 1;
    const UbLdstAddress rnic{tag.rnicNodeId};
    const UbLdstAddress dest{tag.destNodeId};

    // The tag carries the PCIe semantics. The existing UB headers let a transit
    // switch route the frame through its standard queues and account for its bytes.
    auto packet = Create<Packet>();
    UbDummyTransactionHeader transaction;
    transaction.SetUbTransactionOpcode(reply ? UbTransactionOpcode::READ_RESPONSE
                                             : UbTransactionOpcode::READ);
    packet->AddHeader(transaction);
    AddLdstNetworkHeader(packet,
                         {reply ? dest : rnic, reply ? rnic : dest, 0, UB_PRIORITY_DEFAULT},
                         PROBE_HEADER_CONFIG);
    UbDataLink::AddPacketHeader(packet,
                                false,
                                false,
                                UB_PRIORITY_DEFAULT,
                                UB_PRIORITY_DEFAULT,
                                RoutingType::PER_FLOW_SHORTEST_PATHS,
                                PROBE_HEADER_CONFIG);
    NS_ABORT_MSG_IF(packet->GetSize() > wireBytes, "ProbePacketBytes is smaller than UB headers");
    packet->AddPaddingAtEnd(wireBytes - packet->GetSize());
    packet->AddPacketTag(tag);
    return packet;
}

double
ClampUtilization(double utilization)
{
    return std::isnan(utilization) ? 0.0 : std::clamp(utilization, 0.0, 1.0);
}

} // namespace

TypeId
UbNexusProbeEngine::GetTypeId()
{
    using Mode = NexusReversePollutionMode;
    static TypeId tid =
        TypeId("ns3::UbNexusProbeEngine")
            .SetParent<Object>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbNexusProbeEngine>()
            .AddAttribute("ProbeIntervalBytes",
                          "Dispatched bytes per probe opportunity.",
                          UintegerValue(8192),
                          MakeUintegerAccessor(&UbNexusProbeEngine::m_intervalBytes),
                          MakeUintegerChecker<uint32_t>(1))
            .AddAttribute("ProbeTagPoolSize",
                          "Shared pool of probe-only tags across domains.",
                          UintegerValue(32),
                          MakeUintegerAccessor(&UbNexusProbeEngine::m_poolSize),
                          MakeUintegerChecker<uint32_t>(1, uint32_t{UINT16_MAX} + 1))
            .AddAttribute("MaxInflightPerDomain",
                          "Maximum number of outstanding probes for one domain.",
                          UintegerValue(4),
                          MakeUintegerAccessor(&UbNexusProbeEngine::m_maxInflight),
                          MakeUintegerChecker<uint16_t>(1))
            .AddAttribute("MaxTagsPerDomain",
                          "Override MaxInflightPerDomain when nonzero.",
                          UintegerValue(0),
                          MakeUintegerAccessor(&UbNexusProbeEngine::m_maxTagsOverride),
                          MakeUintegerChecker<uint16_t>())
            .AddAttribute("ProbePacketBytes",
                          "Total serialized size of each probe frame.",
                          UintegerValue(28),
                          MakeUintegerAccessor(&UbNexusProbeEngine::m_packetBytes),
                          MakeUintegerChecker<uint32_t>(28))
            .AddAttribute("ProbeZeroPostedCredit",
                          "Allow the CBFC hook to use the independent probe credit pool.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusProbeEngine::m_zeroPostedCredit),
                          MakeBooleanChecker())
            .AddAttribute("ProbeTimeout",
                          "Reclaim a tag if its completion does not return within this time.",
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UbNexusProbeEngine::m_timeout),
                          MakeTimeChecker(TimeStep(1)))
            .AddAttribute("GatedProbeInterval",
                          "Probe interval while a gated domain still has queued data.",
                          TimeValue(MicroSeconds(2)),
                          MakeTimeAccessor(&UbNexusProbeEngine::m_keepaliveInterval),
                          MakeTimeChecker(TimeStep(1)))
            .AddAttribute(
                "ReverseD2bBypass",
                "Mark completions for the bypass path and remove synthetic reverse delay.",
                BooleanValue(false),
                MakeBooleanAccessor(&UbNexusProbeEngine::m_reverseBypass),
                MakeBooleanChecker())
            .AddAttribute("ReversePollutionMode",
                          "Synthetic delay applied at the destination before returning a CplD.",
                          EnumValue(Mode::NONE),
                          MakeEnumAccessor<Mode>(&UbNexusProbeEngine::m_pollutionMode),
                          MakeEnumChecker(Mode::NONE,
                                          "NONE",
                                          Mode::CONSTANT,
                                          "CONSTANT",
                                          Mode::PERIODIC_BURST,
                                          "PERIODIC_BURST",
                                          Mode::D2H_LOAD_COUPLED,
                                          "D2H_LOAD_COUPLED"))
            .AddAttribute("ReversePollutionDelay",
                          "Constant delay, full-load delay, and default burst delay.",
                          TimeValue(MicroSeconds(4)),
                          MakeTimeAccessor(&UbNexusProbeEngine::m_pollutionDelay),
                          MakeTimeChecker(Seconds(0)))
            .AddAttribute("ReversePollutionPeriod",
                          "Default period for periodic reverse pollution.",
                          TimeValue(MicroSeconds(200)),
                          MakeTimeAccessor(&UbNexusProbeEngine::m_pollutionPeriod),
                          MakeTimeChecker(TimeStep(1)))
            .AddAttribute("ReversePollutionDutyCycle",
                          "Default fraction of the period occupied by each burst.",
                          DoubleValue(0.5),
                          MakeDoubleAccessor(&UbNexusProbeEngine::m_pollutionDuty),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("BurstPeriod",
                          "Override the burst period when positive.",
                          TimeValue(Seconds(0)),
                          MakeTimeAccessor(&UbNexusProbeEngine::m_burstPeriod),
                          MakeTimeChecker(Seconds(0)))
            .AddAttribute("BurstDuration",
                          "Override the duty-cycle-derived duration when nonnegative.",
                          TimeValue(Time(-1)),
                          MakeTimeAccessor(&UbNexusProbeEngine::m_burstDuration),
                          MakeTimeChecker(Time(-1)))
            .AddAttribute("BurstDelay",
                          "Override ReversePollutionDelay for bursts when nonnegative.",
                          TimeValue(Time(-1)),
                          MakeTimeAccessor(&UbNexusProbeEngine::m_burstDelay),
                          MakeTimeChecker(Time(-1)))
            .AddAttribute("ReverseD2hCapacityBps",
                          "Full-load D2H bit/s. Zero derives the rate from the destination hop.",
                          DoubleValue(0.0),
                          MakeDoubleAccessor(&UbNexusProbeEngine::m_reverseCapacityBps),
                          MakeDoubleChecker<double>(0.0))
            .AddTraceSource("ProbeSent",
                            "Domain and sequence of an admitted probe before injection.",
                            MakeTraceSourceAccessor(&UbNexusProbeEngine::m_probeSent),
                            "ns3::UbNexusProbeEngine::ProbeSentTracedCallback")
            .AddTraceSource("ProbeReply",
                            "RTT sample from a matched probe completion.",
                            MakeTraceSourceAccessor(&UbNexusProbeEngine::m_probeReply),
                            "ns3::UbNexusProbeEngine::ProbeReplyTracedCallback");
    return tid;
}

void
UbNexusProbeEngine::Init(uint32_t rnicNodeId,
                         uint32_t pciePortId,
                         Ptr<UbNexusTopoTable> topo,
                         ReplyCallback onReplyCb,
                         ForwardCallback injectForwardProbeCb)
{
    NS_ABORT_MSG_IF(m_topo || !topo || injectForwardProbeCb.IsNull(), "Invalid probe engine Init");
    if (topo->GetDomainCount() == 0)
    {
        topo->BuildFromTopology(rnicNodeId, pciePortId);
    }
    m_rnicNodeId = rnicNodeId;
    m_topo = topo;
    m_reply = onReplyCb;
    m_forward = injectForwardProbeCb;
}

void
UbNexusProbeEngine::SetReverseProbeCallback(ReverseCallback callback)
{
    m_reverse = callback;
}

void
UbNexusProbeEngine::OnBytesDispatched(NexusDomainId d, uint32_t bytes)
{
    if (!m_topo || !m_topo->GetDomain(d))
    {
        return;
    }

    auto& domain = m_domains[d];
    const uint64_t total = uint64_t{domain.remainderBytes} + bytes;
    domain.remainderBytes = total % m_intervalBytes;
    // Keep the byte phase when admission fails. Old transmission opportunities
    // cannot create a burst of stale probes on the next packet.
    for (uint64_t opportunities = total / m_intervalBytes; opportunities > 0; --opportunities)
    {
        if (IssueImmediateProbe(d) == 0)
        {
            break;
        }
    }
}

void
UbNexusProbeEngine::OnDataPacketDequeued(NexusDomainId d, uint32_t bytes)
{
    OnBytesDispatched(d, bytes);
}

uint64_t
UbNexusProbeEngine::IssueImmediateProbe(NexusDomainId d)
{
    const auto* info = m_topo ? m_topo->GetDomain(d) : nullptr;
    if (!info || m_inFlight.size() >= m_poolSize)
    {
        return 0;
    }

    auto& domain = m_domains[d];
    const uint16_t domainLimit = m_maxTagsOverride ? m_maxTagsOverride : m_maxInflight;
    if (domain.stats.inFlight >= domainLimit)
    {
        return 0;
    }

    // Find the lowest free tag in the probe-only namespace.
    uint32_t slot = 0;
    for (const auto& [id, probe] : m_inFlight)
    {
        if (id != slot)
        {
            break;
        }
        ++slot;
    }
    const auto tagId = static_cast<uint16_t>(slot);
    const Time now = Simulator::Now();
    const uint64_t seq = domain.nextSeq++;
    UbNexusProbeTag tag;
    tag.rnicNodeId = m_rnicNodeId;
    tag.destNodeId = info->destNodeId;
    tag.domainId = d;
    tag.tagId = tagId;
    tag.probeSeq = seq;
    tag.sendTimeNs = now.GetNanoSeconds();
    auto packet = BuildProbePacket(tag, m_packetBytes);
    m_inFlight.emplace(
        tagId,
        Probe{d,
              tag.destNodeId,
              seq,
              now,
              Simulator::Schedule(m_timeout, &UbNexusProbeEngine::ExpireProbe, this, tagId)});
    ++domain.stats.sent;
    ++domain.stats.inFlight;

    auto inject = m_forward;
    m_probeSent(d, seq);
    if (m_topo)
    {
        inject(packet);
    }
    return seq;
}

void
UbNexusProbeEngine::ExpireProbe(uint16_t tagId)
{
    auto it = m_inFlight.find(tagId);
    auto& stats = m_domains.at(it->second.domainId).stats;
    ++stats.timedOut;
    --stats.inFlight;
    m_inFlight.erase(it);
}

void
UbNexusProbeEngine::EnsureGatedKeepalive(NexusDomainId d, bool demand)
{
    if (!m_topo || !m_topo->GetDomain(d))
    {
        return;
    }
    auto& domain = m_domains[d];
    domain.gatedDemand = demand;
    if (demand)
    {
        ScheduleGatedTimer(d, domain);
    }
    else
    {
        domain.keepalive.Remove();
    }
}

void
UbNexusProbeEngine::ScheduleGatedTimer(NexusDomainId d, Domain& domain)
{
    if (domain.gatedDemand && !domain.keepalive.IsPending())
    {
        domain.keepalive =
            Simulator::Schedule(m_keepaliveInterval, &UbNexusProbeEngine::OnGatedTimer, this, d);
    }
}

void
UbNexusProbeEngine::OnGatedTimer(NexusDomainId d)
{
    IssueImmediateProbe(d);
    if (m_topo)
    {
        ScheduleGatedTimer(d, m_domains.at(d));
    }
}

bool
UbNexusProbeEngine::HandleProbeArrivalAtDest(uint32_t currentNodeId,
                                             uint32_t ingressPort,
                                             Ptr<Packet> packet)
{
    return ReceiveForwardProbe(currentNodeId, ingressPort, packet, std::nullopt);
}

bool
UbNexusProbeEngine::HandleForwardProbeAtDest(uint32_t destNodeId,
                                             Ptr<Packet> packet,
                                             double localD2hLoadBps,
                                             uint32_t ingressPort)
{
    return ReceiveForwardProbe(destNodeId, ingressPort, packet, localD2hLoadBps);
}

bool
UbNexusProbeEngine::ReceiveForwardProbe(uint32_t destNodeId,
                                        uint32_t ingressPort,
                                        Ptr<Packet> packet,
                                        std::optional<double> loadBps)
{
    UbNexusProbeTag tag;
    if (!packet || !packet->PeekPacketTag(tag) || tag.isReply != 0 ||
        tag.destNodeId != destNodeId || !tag.relaxedOrdering)
    {
        return false;
    }

    NS_ABORT_MSG_IF(m_reverse.IsNull(), "The probe destination needs a reverse injector");
    Time delay;
    if (!m_reverseBypass && loadBps &&
        m_pollutionMode == NexusReversePollutionMode::D2H_LOAD_COUPLED)
    {
        double capacity = m_reverseCapacityBps;
        const auto* domain = m_topo ? m_topo->GetDomain(tag.domainId) : nullptr;
        if (capacity == 0 && domain && domain->destNodeId == destNodeId && !domain->hops.empty())
        {
            capacity = m_topo->GetHop(domain->hops.back())->bandwidth.GetBitRate();
        }
        NS_ABORT_MSG_IF(capacity <= 0, "Set ReverseD2hCapacityBps or provide the destination hop");
        delay = GetReverseDelay(ClampUtilization(*loadBps / capacity));
    }
    else
    {
        delay = ComputeExtraReversePollutionDelay(destNodeId, tag.domainId);
    }
    tag.isReply = 1;
    tag.d2bBypass = m_reverseBypass;
    auto completion = BuildProbePacket(tag, m_packetBytes);
    if (delay.IsZero())
    {
        auto inject = m_reverse;
        inject(destNodeId, ingressPort, completion);
    }
    else
    {
        const uint64_t id = m_nextReverseEvent++;
        m_reverseEvents.emplace(id,
                                Simulator::Schedule(delay,
                                                    &UbNexusProbeEngine::SendReverseProbe,
                                                    this,
                                                    id,
                                                    destNodeId,
                                                    ingressPort,
                                                    completion));
    }
    return true;
}

void
UbNexusProbeEngine::SendReverseProbe(uint64_t eventId,
                                     uint32_t destNodeId,
                                     uint32_t ingressPort,
                                     Ptr<Packet> packet)
{
    m_reverseEvents.erase(eventId);
    auto inject = m_reverse;
    if (!inject.IsNull())
    {
        inject(destNodeId, ingressPort, packet);
    }
}

Time
UbNexusProbeEngine::ComputeExtraReversePollutionDelay(uint32_t destNodeId, NexusDomainId d) const
{
    const auto* domain = m_topo ? m_topo->GetDomain(d) : nullptr;
    if (m_reverseBypass || (domain && domain->destNodeId != destNodeId))
    {
        return Seconds(0);
    }

    const auto it = m_domains.find(d);
    const double load = it == m_domains.end() ? 0.0 : it->second.reverseUtilization;
    return GetReverseDelay(load);
}

Time
UbNexusProbeEngine::GetReverseDelay(double utilization) const
{
    switch (m_pollutionMode)
    {
    case NexusReversePollutionMode::NONE:
        return Seconds(0);
    case NexusReversePollutionMode::CONSTANT:
        return m_pollutionDelay;
    case NexusReversePollutionMode::PERIODIC_BURST: {
        const Time period = m_burstPeriod.IsZero() ? m_pollutionPeriod : m_burstPeriod;
        const Time duration =
            m_burstDuration.IsStrictlyNegative() ? period * m_pollutionDuty : m_burstDuration;
        const Time delay = m_burstDelay.IsStrictlyNegative() ? m_pollutionDelay : m_burstDelay;
        const auto phase = Simulator::Now().GetTimeStep() % period.GetTimeStep();
        return phase < duration.GetTimeStep() ? delay : Seconds(0);
    }
    case NexusReversePollutionMode::D2H_LOAD_COUPLED:
        return m_pollutionDelay * utilization;
    }
    NS_ABORT_MSG("Unknown reverse probe pollution mode");
    return Seconds(0);
}

void
UbNexusProbeEngine::SetReverseD2hUtilization(NexusDomainId d, double util)
{
    m_domains[d].reverseUtilization = ClampUtilization(util);
}

bool
UbNexusProbeEngine::HandleReplyAtRnic(Ptr<Packet> packet)
{
    UbNexusProbeTag tag;
    if (!packet || !packet->PeekPacketTag(tag) || tag.isReply != 1 ||
        tag.rnicNodeId != m_rnicNodeId || !m_topo || !tag.relaxedOrdering)
    {
        return false;
    }

    auto it = m_inFlight.find(tag.tagId);
    if (it == m_inFlight.end() || it->second.seq != tag.probeSeq ||
        it->second.domainId != tag.domainId || it->second.destNodeId != tag.destNodeId)
    {
        return true; // Consume delayed/duplicate completions without touching a reused tag.
    }

    const Time now = Simulator::Now();
    const Time sent = it->second.sendTime;
    const NexusProbeReply reply{tag.domainId, tag.probeSeq, tag.tagId, sent, now, now - sent};
    it->second.timeout.Remove();
    m_inFlight.erase(it);

    auto& domain = m_domains.at(tag.domainId);
    --domain.stats.inFlight;
    ++domain.stats.completed;
    ++domain.rttCounts[reply.rtt];
    if (domain.idle && (!domain.stats.minIdleRtt || reply.rtt < *domain.stats.minIdleRtt))
    {
        domain.stats.minIdleRtt = reply.rtt;
    }

    auto notify = m_reply;
    m_probeReply(reply);
    if (m_topo && !notify.IsNull())
    {
        notify(reply);
    }
    return true;
}

bool
UbNexusProbeEngine::HandleProbeReplyAtRnic(Ptr<Packet> packet)
{
    return HandleReplyAtRnic(packet);
}

void
UbNexusProbeEngine::SetDomainIdle(NexusDomainId d, bool idle)
{
    if (m_topo && m_topo->GetDomain(d))
    {
        m_domains[d].idle = idle;
    }
}

NexusProbeStats
UbNexusProbeEngine::GetStats(NexusDomainId d) const
{
    const auto it = m_domains.find(d);
    if (it == m_domains.end())
    {
        return {};
    }

    auto stats = it->second.stats;
    // Nearest-rank quantiles, coalescing equal RTTs without retaining individual replies.
    const uint64_t rank50 = stats.completed - stats.completed / 2;
    const uint64_t rank99 = stats.completed - stats.completed / 100;
    uint64_t seen = 0;
    for (const auto& [rtt, count] : it->second.rttCounts)
    {
        const uint64_t previous = seen;
        seen += count;
        if (previous < rank50 && rank50 <= seen)
        {
            stats.p50Rtt = rtt;
        }
        if (seen >= rank99)
        {
            stats.p99Rtt = rtt;
            break;
        }
    }
    return stats;
}

bool
UbNexusProbeEngine::GetProbeZeroPostedCredit() const
{
    return m_zeroPostedCredit;
}

void
UbNexusProbeEngine::DoDispose()
{
    for (auto& [d, domain] : m_domains)
    {
        domain.keepalive.Remove();
    }
    for (auto& [tag, probe] : m_inFlight)
    {
        probe.timeout.Remove();
    }
    for (auto& [id, event] : m_reverseEvents)
    {
        event.Remove();
    }
    m_domains.clear();
    m_inFlight.clear();
    m_reverseEvents.clear();
    m_topo = nullptr;
    m_forward.Nullify();
    m_reverse.Nullify();
    m_reply.Nullify();
    Object::DoDispose();
}

} // namespace ns3
