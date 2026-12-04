// SPDX-License-Identifier: GPL-2.0-only
#include "ub-nexus-host-controller.h"

#include "ub-nexus-local-pacer.h"
#include "ub-nexus-loop2-direct-cnp.h"
#include "ub-nexus-topo-table.h"
#include "ub-nexus-voq-bank.h"

#include "ns3/abort.h"
#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/simulator.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ns3
{
namespace
{

uint64_t
RoundRate(long double bps)
{
    constexpr auto maxRate = std::numeric_limits<uint64_t>::max();
    const long double rounded = std::round(bps);
    return rounded >= maxRate ? maxRate : static_cast<uint64_t>(rounded);
}

uint64_t
FlowKey(uint32_t source, uint32_t dest)
{
    return (uint64_t{source} << 32) | dest;
}

struct HopTraffic
{
    double hpArrival{0};
    double hpDrain{0};
    double hpBacklog{0};
    double rnicDrain{0};
    double lpDrain{0};
    uint64_t hpHeadroom{std::numeric_limits<uint64_t>::max()};
};

} // namespace

NS_OBJECT_ENSURE_REGISTERED(UbNexusHostController);

UbNexusHostController::UbNexusHostController() = default;

UbNexusHostController::~UbNexusHostController() = default;

TypeId
UbNexusHostController::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::UbNexusHostController")
            .SetParent<Object>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbNexusHostController>()
            .AddAttribute("EnableHostYield",
                          "Enable Loop-3 local pacing.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusHostController::m_enableHostYield),
                          MakeBooleanChecker())
            .AddAttribute("EnableCausalAttribution",
                          "Require evidence of local contention before applying a cap.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusHostController::m_enableCausalAttribution),
                          MakeBooleanChecker())
            .AddAttribute("EnableHysteresis",
                          "Hold caps through brief relief and recover them in linear steps.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusHostController::m_enableHysteresis),
                          MakeBooleanChecker())
            .AddAttribute("SamplePeriod",
                          "Loop-3 control window.",
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UbNexusHostController::m_samplePeriod),
                          MakeTimeChecker(TimeStep(1)))
            .AddAttribute("EnableYieldHysteresis",
                          "Per-object alias of EnableHysteresis.",
                          TypeId::ATTR_GET | TypeId::ATTR_SET,
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusHostController::m_enableHysteresis),
                          MakeBooleanChecker())
            .AddAttribute("SlowPathPeriod",
                          "Per-object alias of SamplePeriod.",
                          TypeId::ATTR_GET | TypeId::ATTR_SET,
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UbNexusHostController::m_samplePeriod),
                          MakeTimeChecker(TimeStep(1)))
            .AddAttribute("BacklogClearTime",
                          "Target time to drain the residual HP backlog.",
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UbNexusHostController::m_backlogClearTime),
                          MakeTimeChecker(TimeStep(1)))
            .AddAttribute("HopUtilThreshold",
                          "Line utilization above which a downstream hop is saturated.",
                          DoubleValue(0.80),
                          MakeDoubleAccessor(&UbNexusHostController::m_hopUtilThreshold),
                          MakeDoubleChecker<double>(0, 1))
            .AddAttribute("LocalShareThreshold",
                          "Local share above which local traffic contributes to saturation.",
                          DoubleValue(0.30),
                          MakeDoubleAccessor(&UbNexusHostController::m_localShareThreshold),
                          MakeDoubleChecker<double>(0, 1))
            .AddAttribute("LpResidualThreshold",
                          "Maximum residual network LP fraction before Loop-3 can yield.",
                          DoubleValue(0.10),
                          MakeDoubleAccessor(&UbNexusHostController::m_lpResidualThreshold),
                          MakeDoubleChecker<double>(0, 1))
            .AddAttribute("YieldMinShare",
                          "Local rate floor as a fraction of hop line rate.",
                          DoubleValue(0.20),
                          MakeDoubleAccessor(&UbNexusHostController::m_yieldMinShare),
                          MakeDoubleChecker<double>(0, 1))
            .AddAttribute("YieldHoldTime",
                          "Clear time required before recovery, with a minimum of two windows.",
                          TimeValue(MicroSeconds(100)),
                          MakeTimeAccessor(&UbNexusHostController::m_yieldHoldTime),
                          MakeTimeChecker(Seconds(0)))
            .AddAttribute("YieldRecoveryStepRatio",
                          "Fraction of line rate restored per recovery window.",
                          DoubleValue(0.15),
                          MakeDoubleAccessor(&UbNexusHostController::m_yieldRecoveryStepRatio),
                          MakeDoubleChecker<double>(std::numeric_limits<double>::min(), 1))
            .AddAttribute("IdleAutoStopWindows",
                          "Consecutive idle windows required to disarm sampling after recovery.",
                          UintegerValue(5),
                          MakeUintegerAccessor(&UbNexusHostController::m_idleAutoStopWindows),
                          MakeUintegerChecker<uint32_t>(1));
    return tid;
}

void
UbNexusHostController::Init(uint32_t rnicNodeId,
                            Ptr<UbNexusTopoTable> topo,
                            Ptr<UbNexusVoqBank> voqBank,
                            Callback<bool, NexusDomainId> isDomainCongestedCb,
                            Callback<void, uint64_t> publishSharedHopsCb)
{
    Init(rnicNodeId, topo, voqBank, isDomainCongestedCb, publishSharedHopsCb, nullptr);
}

void
UbNexusHostController::Init(uint32_t rnicNodeId,
                            Ptr<UbNexusTopoTable> topo,
                            Ptr<UbNexusVoqBank> voqBank,
                            Callback<bool, NexusDomainId> isDomainCongestedCb,
                            Callback<void, uint64_t> publishSharedHopsCb,
                            Ptr<UbNexusLoop2DirectCnp> loop2)
{
    NS_ABORT_MSG_IF(m_topo || !topo || !voqBank || isDomainCongestedCb.IsNull(),
                    "Invalid host controller initialization on RNIC " << rnicNodeId);
    m_topo = topo;
    m_voqBank = voqBank;
    m_isDomainCongested = isDomainCongestedCb;
    m_publishSharedHops = publishSharedHopsCb;
    m_loop2 = loop2 ? loop2 : CreateObject<UbNexusLoop2DirectCnp>();

    for (NexusHopId h = 0; h < std::numeric_limits<uint64_t>::digits; ++h)
    {
        const auto* info = topo->GetHop(h);
        if (info && !info->isRootPcieHop && info->bandwidth.GetBitRate() > 0)
        {
            auto& hop = m_hops[h];
            hop.bandwidth = info->bandwidth;
            hop.stats.capBps = info->bandwidth;
            hop.domains = topo->GetDomainsOnHop(h);
        }
    }

    m_observationPeriod = m_samplePeriod;
    m_lastVoqReset = m_lastSample = Simulator::Now();
    m_voqBank->ResetWindowRates();
}

void
UbNexusHostController::AttachLocalPacer(uint32_t deviceNodeId, Ptr<UbNexusLocalPacer> pacer)
{
    NS_ABORT_MSG_IF(!m_topo || !pacer || m_pacers.contains(deviceNodeId),
                    "Attach a unique local pacer after initializing the host controller");
    auto& attached = m_pacers[deviceNodeId];
    attached.object = pacer;
    TimeValue slack;
    pacer->GetAttribute("HpSlackBudget", slack);
    attached.initialSlack = slack.Get();
    attached.appliedSlack = attached.initialSlack;
    TimeValue window;
    pacer->GetAttribute("ObservationWindow", window);
    attached.initialObservationWindow = window.Get();
    pacer->SetAttribute("ObservationWindow", TimeValue(m_observationPeriod));
    for (auto dest : m_topo->GetHostDeviceNodes())
    {
        auto path = m_topo->FindLocalFlowHops(deviceNodeId, dest);
        std::erase_if(path, [this](NexusHopId h) { return !m_hops.contains(h); });
        if (!path.empty())
        {
            attached.flows[dest].hops = std::move(path);
        }
    }
    pacer->SetActivityCallback(MakeCallback(&UbNexusHostController::NotifyActivity, this));
}

void
UbNexusHostController::NotifyActivity()
{
    if (!m_voqBank)
    {
        return;
    }
    m_activeThisWindow = true;
    if (!m_sampleEvent.IsPending())
    {
        m_firstSample = true;
        m_lastSample = Simulator::Now();
        m_sampleEvent =
            Simulator::Schedule(m_samplePeriod, &UbNexusHostController::RunControlStep, this);
    }
}

void
UbNexusHostController::NotifyHostActivity()
{
    NotifyActivity();
}

void
UbNexusHostController::SelectContributors(NexusHopId h, Hop& hop)
{
    hop.weights.clear();
    hop.totalWeight = 0;
    for (const auto& [src, pacer] : m_pacers)
    {
        for (const auto& [dest, flow] : pacer.flows)
        {
            if (std::find(flow.hops.begin(), flow.hops.end(), h) != flow.hops.end())
            {
                hop.weights.emplace(FlowKey(src, dest), flow.localRateBps);
                hop.totalWeight += flow.localRateBps;
            }
        }
    }
    if (hop.totalWeight == 0)
    {
        // Always-Yield also sets a cap on idle matching routes.
        for (auto& [key, weight] : hop.weights)
        {
            weight = 1;
            ++hop.totalWeight;
        }
    }
}

void
UbNexusHostController::RunControlStep()
{
    const auto now = Simulator::Now();
    const auto elapsed = now - m_lastSample;
    if (!m_voqBank || !elapsed.IsStrictlyPositive())
    {
        return;
    }
    if (m_sampleEvent.IsPending())
    {
        Simulator::Remove(m_sampleEvent);
    }

    const auto snapshots = m_voqBank->GetAllDomainSnapshots();
    // An idle timer may have slept between windows. Retain the first waking packet
    // even when the RNIC reports activity after accounting for it.
    const double scale = (now - m_lastVoqReset).GetSeconds() / elapsed.GetSeconds();
    m_voqBank->ResetWindowRates();
    m_lastVoqReset = m_lastSample = now;

    std::vector<bool> confirmed(snapshots.size());
    std::vector<uint64_t> headroom(snapshots.size());
    bool active = m_activeThisWindow;
    m_activeThisWindow = false;
    for (const auto& snap : snapshots)
    {
        active |= snap.hpArrivalBps > 0 || snap.hpDrainBps > 0 || snap.lpDrainBps > 0 ||
                  snap.queueGrowthBps != 0;
        if (snap.hpQueueBytes > 0 && m_isDomainCongested(snap.domainId))
        {
            confirmed[snap.domainId] = true;
            const auto critical = m_loop2->ComputeThresholds(snap.dtMaxBytes).kCrit;
            headroom[snap.domainId] = critical - std::min(critical, snap.hpQueueBytes);
        }
    }

    // Pacer telemetry uses an open left boundary. Include submissions at the
    // wake timestamp in the first window, then use the normal trailing interval.
    const auto observation = elapsed + (m_firstSample ? TimeStep(1) : TimeStep(0));
    const double localScale = observation.GetSeconds() / elapsed.GetSeconds();
    m_firstSample = false;
    std::map<NexusHopId, double> localRate;
    for (auto& [src, pacer] : m_pacers)
    {
        if (m_observationPeriod != observation)
        {
            pacer.object->SetAttribute("ObservationWindow", TimeValue(observation));
        }
        for (auto& [dest, flow] : pacer.flows)
        {
            flow.localRateBps = pacer.object->GetFlowStats(dest).localRateBps * localScale;
            active |= flow.localRateBps > 0;
            for (auto h : flow.hops)
            {
                localRate[h] += flow.localRateBps;
            }
        }
    }
    m_observationPeriod = observation;
    m_idleWindows = active ? 0 : std::min(m_idleWindows, m_idleAutoStopWindows - 1) + 1;
    const bool idle = m_idleWindows >= m_idleAutoStopWindows;
    uint64_t saturatedSharedHops = 0;
    bool limited = false;
    for (auto& [h, hop] : m_hops)
    {
        HopTraffic traffic;
        for (auto d : hop.domains)
        {
            if (d >= snapshots.size())
            {
                continue;
            }
            const auto& snap = snapshots[d];
            traffic.rnicDrain += (snap.hpDrainBps + snap.lpDrainBps) * scale;
            traffic.lpDrain += snap.lpDrainBps * scale;
            if (confirmed[d])
            {
                traffic.hpArrival += snap.hpArrivalBps * scale;
                traffic.hpDrain += snap.hpDrainBps * scale;
                traffic.hpBacklog += snap.hpQueueBytes;
                traffic.hpHeadroom = std::min(traffic.hpHeadroom, headroom[d]);
            }
        }

        const auto bandwidth = hop.bandwidth.GetBitRate();
        const double local = localRate[h];
        const double total = traffic.rnicDrain + local;
        const bool saturated = total > m_hopUtilThreshold * bandwidth;
        if (saturated && hop.domains.size() > 1)
        {
            saturatedSharedHops |= uint64_t{1} << h;
        }
        auto& stats = hop.stats;
        stats.localShare = local / std::max(1.0, total);
        const bool hpThreat = traffic.hpBacklog > 0;
        const bool localInvolved =
            m_enableCausalAttribution ? saturated && stats.localShare > m_localShareThreshold
                                      : saturated || hpThreat;
        stats.culprit = (saturated || hpThreat) ? NexusCulpritKind::NETWORK_DOMINATED
                                               : NexusCulpritKind::NONE;
        if (localInvolved)
        {
            stats.culprit = NexusCulpritKind::HOST_LOCAL_INVOLVED;
        }
        stats.deltaRNeedBps = 0;
        if (hpThreat && traffic.lpDrain <= m_lpResidualThreshold * bandwidth)
        {
            const double backlogBps = 8 * traffic.hpBacklog / m_backlogClearTime.GetSeconds();
            stats.deltaRNeedBps = std::max(0.0, traffic.hpArrival - traffic.hpDrain + backlogBps);
        }

        if (m_enableHostYield && !idle && localInvolved && stats.deltaRNeedBps > 0)
        {
            const auto floor = std::max<uint64_t>(1, RoundRate(m_yieldMinShare * bandwidth));
            const auto target = RoundRate(std::max<double>(floor, local - stats.deltaRNeedBps));
            // A positive deficit may tighten a cap. Only the recovery path can relax it.
            stats.capBps = DataRate(std::min(target, stats.capBps.GetBitRate()));
            hop.clearDuration = Seconds(0);
            hop.deficit = DataRate(std::max<uint64_t>(1, RoundRate(stats.deltaRNeedBps)));
            // Time to consume the tightest confirmed domain's remaining HP headroom.
            const double slackSeconds = 8.0 * traffic.hpHeadroom / stats.deltaRNeedBps;
            hop.slack = slackSeconds < Time::Max().GetSeconds() ? Seconds(slackSeconds)
                                                              : Time::Max();
            SelectContributors(h, hop);
        }
        else if (stats.capBps < hop.bandwidth)
        {
            if (!m_enableHostYield)
            {
                stats.capBps = hop.bandwidth;
            }
            else if (stats.deltaRNeedBps == 0 || idle)
            {
                const auto holdTime = std::max(m_yieldHoldTime, 2 * m_samplePeriod);
                hop.clearDuration += std::min(elapsed, m_samplePeriod);
                if (!m_enableHysteresis)
                {
                    stats.capBps = hop.bandwidth;
                }
                else if (hop.clearDuration >= holdTime)
                {
                    const auto current = stats.capBps.GetBitRate();
                    const auto step =
                        std::max<uint64_t>(1, RoundRate(m_yieldRecoveryStepRatio * bandwidth));
                    stats.capBps = DataRate(current + std::min(step, bandwidth - current));
                }
            }
            else
            {
                hop.clearDuration = Seconds(0);
            }
        }
        limited |= stats.capBps < hop.bandwidth;
    }

    ApplyCaps();
    if (!m_publishSharedHops.IsNull())
    {
        m_publishSharedHops(saturatedSharedHops);
    }
    if (m_voqBank && (!idle || limited) && !m_sampleEvent.IsPending())
    {
        m_sampleEvent =
            Simulator::Schedule(m_samplePeriod, &UbNexusHostController::RunControlStep, this);
    }
}

void
UbNexusHostController::ApplyCaps()
{
    for (auto& [src, pacer] : m_pacers)
    {
        Time slack = Time::Max();
        for (auto& [dest, flow] : pacer.flows)
        {
            DataRate cap;
            DataRate link;
            DataRate deficit;
            for (auto h : flow.hops)
            {
                const auto& hop = m_hops.at(h);
                const auto weight = hop.weights.find(FlowKey(src, dest));
                if (hop.stats.capBps == hop.bandwidth || weight == hop.weights.end() ||
                    weight->second == 0)
                {
                    continue;
                }
                slack = std::min(slack, hop.slack);
                const auto share = weight->second / hop.totalWeight;
                const DataRate candidate(
                    std::max<uint64_t>(1, RoundRate(share * hop.stats.capBps.GetBitRate())));
                if (cap.GetBitRate() == 0 || candidate < cap)
                {
                    cap = candidate;
                    link = hop.bandwidth;
                    deficit = hop.deficit;
                }
            }
            if (cap == flow.cap && link == flow.link && deficit == flow.deficit)
            {
                continue;
            }
            if (cap.GetBitRate() == 0 || cap >= link)
            {
                pacer.object->ClearRateCap(dest);
            }
            else
            {
                pacer.object->SetRateCap(dest, cap, link, deficit);
                ++m_rateCapUpdates;
            }
            flow.cap = cap;
            flow.link = link;
            flow.deficit = deficit;
        }

        // The pacer exposes a source-wide budget. Honor the tightest capped route.
        const auto budget = slack == Time::Max() ? pacer.initialSlack : slack;
        if (budget != pacer.appliedSlack)
        {
            pacer.object->SetAttribute("HpSlackBudget", TimeValue(budget));
            pacer.appliedSlack = budget;
        }
    }
}

UbNexusHostController::HopStats
UbNexusHostController::GetHopStats(NexusHopId h) const
{
    const auto found = m_hops.find(h);
    return found == m_hops.end() ? HopStats{} : found->second.stats;
}

NexusCulpritKind
UbNexusHostController::GetHopCulprit(NexusHopId h) const
{
    return GetHopStats(h).culprit;
}

DataRate
UbNexusHostController::GetHopLocalCap(NexusHopId h) const
{
    return GetHopStats(h).capBps;
}

double
UbNexusHostController::GetHopLocalShare(NexusHopId h) const
{
    return GetHopStats(h).localShare;
}

uint64_t
UbNexusHostController::GetRateCapUpdateCount() const
{
    return m_rateCapUpdates;
}

bool
UbNexusHostController::IsSampling() const
{
    return m_sampleEvent.IsPending();
}

void
UbNexusHostController::DoDispose()
{
    if (m_sampleEvent.IsPending())
    {
        Simulator::Remove(m_sampleEvent);
    }
    for (auto& [src, pacer] : m_pacers)
    {
        pacer.object->SetActivityCallback(Callback<void>());
        for (const auto& [dest, flow] : pacer.flows)
        {
            if (flow.cap.GetBitRate() > 0)
            {
                pacer.object->ClearRateCap(dest);
            }
        }
        pacer.object->SetAttribute("HpSlackBudget", TimeValue(pacer.initialSlack));
        pacer.object->SetAttribute("ObservationWindow", TimeValue(pacer.initialObservationWindow));
    }
    m_pacers.clear();
    m_hops.clear();
    m_isDomainCongested.Nullify();
    m_publishSharedHops.Nullify();
    m_loop2 = nullptr;
    m_voqBank = nullptr;
    m_topo = nullptr;
    Object::DoDispose();
}

} // namespace ns3
