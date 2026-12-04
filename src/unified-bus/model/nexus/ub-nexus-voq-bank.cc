// SPDX-License-Identifier: GPL-2.0-only

#include "ub-nexus-voq-bank.h"

#include "ns3/abort.h"
#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/simulator.h"
#include "ns3/ub-switch-allocator.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ns3
{
namespace
{

constexpr size_t HP = static_cast<size_t>(NexusTrafficClass::HP);
constexpr size_t LP = static_cast<size_t>(NexusTrafficClass::LP);

} // namespace

NS_OBJECT_ENSURE_REGISTERED(UbNexusVoqBank);

TypeId
UbNexusVoqBank::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::UbNexusVoqBank")
            .SetParent<Object>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbNexusVoqBank>()
            .AddAttribute("TotalBufferBytes",
                          "Total on-chip buffer modeled by the VOQ bank.",
                          UintegerValue(2097152),
                          MakeUintegerAccessor(&UbNexusVoqBank::m_totalBufferBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("GuardBufferBytes",
                          "Bytes reserved outside the dynamically shared buffer.",
                          UintegerValue(262144),
                          MakeUintegerAccessor(&UbNexusVoqBank::m_guardBufferBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("DtAlpha",
                          "Dynamic threshold multiplier applied to free buffer bytes.",
                          DoubleValue(2.0),
                          MakeDoubleAccessor(&UbNexusVoqBank::m_dtAlpha),
                          MakeDoubleChecker<double>(0.0))
            .AddAttribute("EnableDynamicThreshold",
                          "Use a dynamic threshold instead of a fixed per-domain share.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusVoqBank::m_enableDynamicThreshold),
                          MakeBooleanChecker())
            .AddAttribute("EnableLpMinGuarantee",
                          "Reserve a minimum LP share when both classes can send.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusVoqBank::m_enableLpMinGuarantee),
                          MakeBooleanChecker())
            .AddAttribute("LpMinShare",
                          "Minimum byte share for LP during contention.",
                          DoubleValue(0.05),
                          MakeDoubleAccessor(&UbNexusVoqBank::m_lpMinShare),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("LpGuaranteeBurstCapBytes",
                          "LP credit cap, rounded up to one eligible LP head if needed.",
                          UintegerValue(4096),
                          MakeUintegerAccessor(&UbNexusVoqBank::m_lpGuaranteeBurstCapBytes),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("HpMaxPriority",
                          "Largest VL classified as HP. Control frames bypass the data bank.",
                          UintegerValue(1),
                          MakeUintegerAccessor(&UbNexusVoqBank::m_hpMaxPriority),
                          MakeUintegerChecker<uint8_t>())
            .AddAttribute("RateEwmaWindow",
                          "EWMA time constant for snapshots before explicit window sampling.",
                          TimeValue(MicroSeconds(10)),
                          MakeTimeAccessor(&UbNexusVoqBank::m_rateEwmaWindow),
                          MakeTimeChecker(TimeStep(1)));
    return tid;
}

void
UbNexusVoqBank::Init(uint32_t rnicNodeId,
                   uint32_t netPortId,
                   uint32_t pciePortId,
                   Ptr<UbSwitchAllocator> allocator,
                   uint32_t domainCount)
{
    NS_ABORT_MSG_IF(m_initialized || netPortId == pciePortId || domainCount > NEXUS_INVALID_DOMAIN,
                    "Invalid Nexus VOQ bank initialization on RNIC " << rnicNodeId);
    m_initialized = true;
    m_netPortId = netPortId;
    m_pciePortId = pciePortId;
    m_allocator = allocator;
    m_domains.resize(domainCount);
}

Ptr<UbPacketQueue>
UbNexusVoqBank::EnqueuePacket(NexusDomainId d,
                             NexusTrafficClass cls,
                             uint8_t vl,
                             Ptr<Packet> packet)
{
    const auto trafficClass = static_cast<size_t>(cls);
    NS_ABORT_MSG_IF(d >= m_domains.size() || trafficClass > LP || !packet,
                    "Invalid Nexus VOQ enqueue");
    auto& domain = m_domains[d];
    auto& queue = domain.queues[trafficClass][vl];
    if (!queue)
    {
        queue = CreateObject<UbPacketQueue>();
        queue->SetInPortId(m_netPortId);
        queue->SetOutPortId(m_pciePortId);
        queue->SetIngressPriority(vl);
        if (m_allocator)
        {
            m_allocator->RegisterUbIngressQueue(queue, m_pciePortId, vl);
        }
    }

    const auto bytes = packet->GetSize();
    queue->Push(packet);
    domain.bytes[trafficClass] += bytes;
    m_queuedBytes += bytes;
    DecayRates(domain.rates, Simulator::Now());
    domain.rates.growth += bytes;
    if (trafficClass == HP)
    {
        domain.rates.hpArrival += bytes;
    }
    return queue;
}

void
UbNexusVoqBank::OnPacketDequeued(NexusDomainId d, NexusTrafficClass cls, uint32_t pktBytes)
{
    const auto trafficClass = static_cast<size_t>(cls);
    NS_ABORT_MSG_IF(d >= m_domains.size() || trafficClass > LP ||
                        m_domains[d].bytes[trafficClass] < pktBytes,
                    "Nexus VOQ dequeue accounting underflow");
    auto& domain = m_domains[d];
    domain.bytes[trafficClass] -= pktBytes;
    m_queuedBytes -= pktBytes;
    DecayRates(domain.rates, Simulator::Now());
    domain.rates.growth -= pktBytes;
    (trafficClass == HP ? domain.rates.hpDrain : domain.rates.lpDrain) += pktBytes;

    if (m_selection && m_selection->domainId == d && m_selection->cls == cls &&
        m_selection->packetBytes == pktBytes)
    {
        const auto lpHeadBytes = m_selection->readyLpBytes;
        if (m_enableLpMinGuarantee && trafficClass == HP && lpHeadBytes > 0)
        {
            const double cap = std::max(m_lpGuaranteeBurstCapBytes, lpHeadBytes);
            domain.lpCreditBytes = std::min(cap, domain.lpCreditBytes + m_lpMinShare * pktBytes);
        }
        m_selection.reset();
    }
    if (trafficClass == LP)
    {
        domain.lpCreditBytes =
            std::max(0.0, domain.lpCreditBytes - (1.0 - m_lpMinShare) * pktBytes);
        if (domain.bytes[LP] == 0)
        {
            domain.lpCreditBytes = 0.0;
        }
    }
    m_nextDomain = (d + 1) % m_domains.size();
}

uint64_t
UbNexusVoqBank::GetAvailableBufferBytes() const
{
    return m_totalBufferBytes - std::min(m_totalBufferBytes, m_guardBufferBytes);
}

uint64_t
UbNexusVoqBank::GetFreeBufferBytes() const
{
    const auto available = GetAvailableBufferBytes();
    return available - std::min(available, m_queuedBytes);
}

uint64_t
UbNexusVoqBank::GetDynamicThresholdBytes(NexusDomainId d) const
{
    if (d >= m_domains.size())
    {
        return 0;
    }
    if (!m_enableDynamicThreshold)
    {
        return GetAvailableBufferBytes() / m_domains.size();
    }

    const long double threshold = m_dtAlpha * static_cast<long double>(GetFreeBufferBytes());
    constexpr auto maxBytes = std::numeric_limits<uint64_t>::max();
    return threshold >= maxBytes ? maxBytes : static_cast<uint64_t>(threshold);
}

void
UbNexusVoqBank::DecayRates(RateBytes& rates, Time now) const
{
    if (m_windowStart || now == rates.updated)
    {
        return;
    }
    const double decay = std::exp(-(now - rates.updated).GetSeconds() /
                                  m_rateEwmaWindow.GetSeconds());
    rates.growth *= decay;
    rates.hpArrival *= decay;
    rates.hpDrain *= decay;
    rates.lpDrain *= decay;
    rates.updated = now;
}

NexusDomainSnapshot
UbNexusVoqBank::GetDomainSnapshot(NexusDomainId d) const
{
    NexusDomainSnapshot snapshot;
    if (d >= m_domains.size())
    {
        return snapshot;
    }
    const auto& domain = m_domains[d];
    snapshot.domainId = d;
    snapshot.hpQueueBytes = domain.bytes[HP];
    snapshot.lpQueueBytes = domain.bytes[LP];
    snapshot.totalQueueBytes = domain.bytes[HP] + domain.bytes[LP];
    snapshot.dtMaxBytes = GetDynamicThresholdBytes(d);

    const auto now = Simulator::Now();
    auto rates = domain.rates;
    DecayRates(rates, now);
    const auto interval = m_windowStart ? now - *m_windowStart : m_rateEwmaWindow;
    if (interval.IsStrictlyPositive())
    {
        const double seconds = interval.GetSeconds();
        snapshot.queueGrowthBps = rates.growth / seconds;
        snapshot.hpArrivalBps = 8.0 * rates.hpArrival / seconds;
        snapshot.hpDrainBps = 8.0 * rates.hpDrain / seconds;
        snapshot.lpDrainBps = 8.0 * rates.lpDrain / seconds;
    }
    return snapshot;
}

std::vector<NexusDomainSnapshot>
UbNexusVoqBank::GetAllDomainSnapshots() const
{
    std::vector<NexusDomainSnapshot> snapshots;
    snapshots.reserve(m_domains.size());
    for (NexusDomainId d = 0; d < m_domains.size(); ++d)
    {
        snapshots.push_back(GetDomainSnapshot(d));
    }
    return snapshots;
}

void
UbNexusVoqBank::ResetWindowRates()
{
    m_windowStart = Simulator::Now();
    for (auto& domain : m_domains)
    {
        domain.rates = {};
    }
}

Ptr<UbIngressQueue>
UbNexusVoqBank::SelectNextDataQueue(const std::function<bool(NexusDomainId)>& isDomainBlocked,
                                    const std::function<bool(Ptr<UbIngressQueue>)>& isFcLimited)
{
    const auto findReady = [&](const VlQueues& queues) -> Ptr<UbPacketQueue> {
        for (const auto& [vl, queue] : queues)
        {
            if (!queue->IsEmpty() && (!isFcLimited || !isFcLimited(queue)))
            {
                return queue;
            }
        }
        return nullptr;
    };

    m_selection.reset();
    for (size_t offset = 0; offset < m_domains.size(); ++offset)
    {
        const auto d = static_cast<NexusDomainId>((m_nextDomain + offset) % m_domains.size());
        if (isDomainBlocked && isDomainBlocked(d))
        {
            continue;
        }
        const auto& domain = m_domains[d];
        auto hp = findReady(domain.queues[HP]);
        auto lp = findReady(domain.queues[LP]);
        if (!hp && !lp)
        {
            continue;
        }

        const auto lpBytes = lp ? lp->GetNextPacketSize() : 0;
        const bool lpHasQuota = m_enableLpMinGuarantee && m_lpMinShare > 0 &&
                                (m_lpMinShare == 1.0 || domain.lpCreditBytes >= lpBytes);
        const bool serveLp = lp && (!hp || lpHasQuota);
        auto selected = serveLp ? lp : hp;
        m_selection = Selection{d,
                                serveLp ? NexusTrafficClass::LP : NexusTrafficClass::HP,
                                selected->GetNextPacketSize(),
                                lpBytes};
        return selected;
    }
    return nullptr;
}

NexusTrafficClass
UbNexusVoqBank::ClassifyVl(uint8_t vl) const
{
    return vl <= m_hpMaxPriority ? NexusTrafficClass::HP : NexusTrafficClass::LP;
}

void
UbNexusVoqBank::DoDispose()
{
    if (m_allocator)
    {
        for (const auto& domain : m_domains)
        {
            for (const auto& queues : domain.queues)
            {
                for (const auto& [vl, queue] : queues)
                {
                    m_allocator->UnregisterUbIngressQueue(queue, m_pciePortId, vl);
                }
            }
        }
        m_allocator = nullptr;
    }
    m_domains.clear();
    m_queuedBytes = 0;
    m_selection.reset();
    Object::DoDispose();
}

} // namespace ns3
