// SPDX-License-Identifier: GPL-2.0-only
#include "ub-nexus-loop1-controller.h"

#include "ns3/abort.h"
#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/enum.h"
#include "ns3/simulator.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>
#include <tuple>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(UbNexusLoop1Controller);

TypeId
UbNexusLoop1Controller::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::UbNexusLoop1Controller")
            .SetParent<Object>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbNexusLoop1Controller>()
            .AddAttribute("EnableDualGate",
                          "Use both signals in DUAL_GATE mode. False selects RTT_ONLY.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLoop1Controller::m_enableDualGate),
                          MakeBooleanChecker())
            .AddAttribute("EnableRttFloor",
                          "Learn a per-domain RTT floor while its VOQ is below the low threshold.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLoop1Controller::m_enableRttFloor),
                          MakeBooleanChecker())
            .AddAttribute("EnableProbeEpochLock",
                          "Reject replies sent before the current congestion or gate epoch.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLoop1Controller::m_enableProbeEpochLock),
                          MakeBooleanChecker())
            .AddAttribute("EnableCreditRebound",
                          "Trial-pause one candidate when several active domains report congestion.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLoop1Controller::m_enableCreditRebound),
                          MakeBooleanChecker())
            .AddAttribute("EnableVc0ReserveGate",
                          "Reserve scarce VC0 credits by pausing congested domains.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLoop1Controller::m_enableVc0ReserveGate),
                          MakeBooleanChecker())
            .AddAttribute("TriggerMode",
                          "Per-domain congestion signal for the Loop-1 detector.",
                          EnumValue(TriggerMode::DUAL_GATE),
                          MakeEnumAccessor<TriggerMode>(&UbNexusLoop1Controller::m_triggerMode),
                          MakeEnumChecker(TriggerMode::DUAL_GATE,
                                          "DUAL_GATE",
                                          TriggerMode::RTT_ONLY,
                                          "RTT_ONLY",
                                          TriggerMode::VOQ_ONLY,
                                          "VOQ_ONLY",
                                          TriggerMode::GLOBAL_CREDIT_OR,
                                          "GLOBAL_CREDIT_OR"))
            .AddAttribute("RttDeltaThreshold",
                          "Excess RTT must strictly exceed this threshold to signal congestion.",
                          TimeValue(NanoSeconds(600)),
                          MakeTimeAccessor(&UbNexusLoop1Controller::m_rttDeltaThreshold),
                          MakeTimeChecker(Seconds(0)))
            .AddAttribute("RttClearRatio",
                          "Fraction of RttDeltaThreshold used to clear the RTT signal.",
                          DoubleValue(0.70),
                          MakeDoubleAccessor(&UbNexusLoop1Controller::m_rttClearRatio),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("VoqThresholdBytes",
                          "Minimum local VOQ backlog for the forward queue signal.",
                          UintegerValue(8192),
                          MakeUintegerAccessor(&UbNexusLoop1Controller::m_voqThresholdBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("VoqLowThresholdBytes",
                          "Exclusive low-queue threshold for RTT floor updates and VOQ clear.",
                          UintegerValue(4096),
                          MakeUintegerAccessor(&UbNexusLoop1Controller::m_voqLowThresholdBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("RttFloorAlphaUp",
                          "RTT floor EWMA weight for rising samples.",
                          DoubleValue(0.05),
                          MakeDoubleAccessor(&UbNexusLoop1Controller::m_rttFloorAlphaUp),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("RttFloorAlphaDown",
                          "RTT floor EWMA weight for falling samples.",
                          DoubleValue(0.25),
                          MakeDoubleAccessor(&UbNexusLoop1Controller::m_rttFloorAlphaDown),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("ConsecutiveExceedCount",
                          "Consecutive qualifying probe replies needed to declare congestion.",
                          UintegerValue(2),
                          MakeUintegerAccessor(&UbNexusLoop1Controller::m_consecutiveExceedCount),
                          MakeUintegerChecker<uint32_t>(1))
            .AddAttribute("Vc0ReserveRatio",
                          "Apply credit reservation below this free VC0 credit ratio.",
                          DoubleValue(0.50),
                          MakeDoubleAccessor(&UbNexusLoop1Controller::m_vc0ReserveRatio),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("Vc0CriticalRatio",
                          "Start a trial below this free VC0 credit ratio.",
                          DoubleValue(0.50),
                          MakeDoubleAccessor(&UbNexusLoop1Controller::m_vc0CriticalRatio),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("EpochLockTimeout",
                          "Release the epoch barrier if the expected probe reply fails to arrive.",
                          TimeValue(MicroSeconds(20)),
                          MakeTimeAccessor(&UbNexusLoop1Controller::m_epochLockTimeout),
                          MakeTimeChecker(Seconds(0)))
            .AddAttribute("CreditReboundDelta",
                          "Minimum increase in free VC0 credit attributable to a trial pause.",
                          DoubleValue(0.15),
                          MakeDoubleAccessor(&UbNexusLoop1Controller::m_creditReboundDelta),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("TieBreakerMaxWindow",
                          "Maximum duration of one candidate's pause.",
                          TimeValue(MicroSeconds(3)),
                          MakeTimeAccessor(&UbNexusLoop1Controller::m_tieBreakerMaxWindow),
                          MakeTimeChecker(TimeStep(1)))
            .AddAttribute("TieBreakerCooldown",
                          "Delay before another set of candidate trials can begin.",
                          TimeValue(MicroSeconds(5)),
                          MakeTimeAccessor(&UbNexusLoop1Controller::m_tieBreakerCooldown),
                          MakeTimeChecker(Seconds(0)));
    return tid;
}

void
UbNexusLoop1Controller::Init(uint32_t domainCount,
                             const std::vector<Time>& idleRttBase,
                             Callback<uint64_t, NexusDomainId> issueEpochProbeCb,
                             Callback<void> wakeTxCb)
{
    NS_ABORT_MSG_IF(domainCount > NEXUS_INVALID_DOMAIN || domainCount != idleRttBase.size(),
                    "Loop-1 needs an idle RTT baseline for each valid domain");
    m_trialTimeout.Remove();
    m_wakeEvent.Remove();
    m_domains.assign(domainCount, Domain{});
    for (uint32_t d = 0; d < domainCount; ++d)
    {
        m_domains[d].idleRttBase = idleRttBase[d];
        m_domains[d].rttFloorTicks = idleRttBase[d].GetTimeStep();
    }
    m_issueEpochProbe = issueEpochProbeCb;
    m_wakeTx = wakeTxCb;
    m_vc0FreeRatio = 1.0;
    m_activeDomains = 0;
    m_activeAlarms = 0;
    m_drainDomain = NEXUS_INVALID_DOMAIN;
    m_trialDomain = NEXUS_INVALID_DOMAIN;
    m_retryAfter = Simulator::Now();
    m_tieBreakerTriggerCount = 0;
}

void
UbNexusLoop1Controller::DoDispose()
{
    m_trialTimeout.Remove();
    m_wakeEvent.Remove();
    m_issueEpochProbe.Nullify();
    m_wakeTx.Nullify();
    Object::DoDispose();
}

void
UbNexusLoop1Controller::OnProbeSent(NexusDomainId d, uint64_t probeSeq)
{
    if (d < m_domains.size())
    {
        auto& latest = m_domains[d].latestSentSeq;
        latest = std::max(latest.value_or(probeSeq), probeSeq);
    }
}

void
UbNexusLoop1Controller::OnProbeReply(const NexusProbeReply& reply,
                                     const NexusDomainSnapshot& snap,
                                     double vc0FreeRatio)
{
    if (reply.domainId >= m_domains.size() || snap.domainId != reply.domainId)
    {
        return;
    }
    OnProbeSent(reply.domainId, reply.probeSeq);
    UpdateCredit(vc0FreeRatio);
    UpdateSnapshot(snap);

    const bool accepted = AcceptEpochReply(reply);
    const bool wasPaused = reply.domainId == m_trialDomain;
    if (accepted)
    {
        ObserveRtt(reply);
    }
    // Paused samples describe the trial. A successful trial takes precedence
    // over concurrent per-domain alarms from the trial window.
    if (!AdvanceTrial(accepted ? &reply : nullptr) && accepted && !wasPaused)
    {
        Classify(reply.domainId);
    }
    RefreshDrainGuard();
    MaybeStartTrial();
}

void
UbNexusLoop1Controller::OnDomainQueueUpdated(const NexusDomainSnapshot& snap, double vc0FreeRatio)
{
    if (snap.domainId >= m_domains.size())
    {
        return;
    }
    UpdateCredit(vc0FreeRatio);
    UpdateSnapshot(snap);
    AdvanceTrial(nullptr);
    RefreshDrainGuard();
    MaybeStartTrial();
}

void
UbNexusLoop1Controller::OnVc0CreditRestored(double vc0FreeRatio)
{
    UpdateCredit(vc0FreeRatio);
    AdvanceTrial(nullptr);
    RefreshDrainGuard();
    MaybeStartTrial();
}

void
UbNexusLoop1Controller::UpdateCredit(double vc0FreeRatio)
{
    const bool lifted = m_vc0FreeRatio < m_vc0ReserveRatio && vc0FreeRatio >= m_vc0ReserveRatio;
    m_vc0FreeRatio = vc0FreeRatio;
    if (m_enableVc0ReserveGate && lifted)
    {
        WakeTx();
    }
}

void
UbNexusLoop1Controller::UpdateSnapshot(const NexusDomainSnapshot& snap)
{
    auto& domain = m_domains[snap.domainId];
    const bool wasActive = domain.queueBytes > 0;
    domain.queueBytes = snap.totalQueueBytes;
    domain.queueGrowthBps = snap.queueGrowthBps;
    if (!wasActive && domain.queueBytes > 0)
    {
        ++m_activeDomains;
        m_activeAlarms += domain.congested;
    }
    else if (wasActive && domain.queueBytes == 0)
    {
        --m_activeDomains;
        m_activeAlarms -= domain.congested;
    }
}

void
UbNexusLoop1Controller::ObserveRtt(const NexusProbeReply& reply)
{
    auto& domain = m_domains[reply.domainId];
    const double sample = reply.rtt.GetTimeStep();
    if (m_enableRttFloor && domain.queueBytes < m_voqLowThresholdBytes)
    {
        const double alpha =
            sample < domain.rttFloorTicks ? m_rttFloorAlphaDown : m_rttFloorAlphaUp;
        domain.rttFloorTicks =
            domain.hasRtt ? std::lerp(domain.rttFloorTicks, sample, alpha) : sample;
    }
    domain.hasRtt = true;
    domain.lastRtt = reply.rtt;
    const double floor = m_enableRttFloor ? domain.rttFloorTicks : domain.idleRttBase.GetTimeStep();
    domain.deltaRttTicks = std::max(0.0, sample - floor);
}

void
UbNexusLoop1Controller::Classify(NexusDomainId d)
{
    auto& domain = m_domains[d];
    const double threshold = m_rttDeltaThreshold.GetTimeStep();
    const bool rttHigh = domain.deltaRttTicks > threshold;
    const bool rttLow = domain.deltaRttTicks <= m_rttClearRatio * threshold;
    const bool voqHigh = domain.queueBytes >= m_voqThresholdBytes;
    const bool voqLow = domain.queueBytes < m_voqLowThresholdBytes;
    const auto mode = m_triggerMode == TriggerMode::DUAL_GATE && !m_enableDualGate
                          ? TriggerMode::RTT_ONLY
                          : m_triggerMode;

    bool enter = false;
    bool clear = false;
    switch (mode)
    {
    case TriggerMode::DUAL_GATE:
        enter = rttHigh && voqHigh;
        clear = rttLow || voqLow;
        break;
    case TriggerMode::RTT_ONLY:
        enter = rttHigh;
        clear = rttLow;
        break;
    case TriggerMode::VOQ_ONLY:
        enter = voqHigh;
        clear = voqLow;
        break;
    case TriggerMode::GLOBAL_CREDIT_OR:
        enter = voqHigh || m_vc0FreeRatio < m_vc0ReserveRatio;
        clear = voqLow && m_vc0FreeRatio >= m_vc0ReserveRatio;
        break;
    }

    if (domain.congested)
    {
        if (clear)
        {
            SetCongested(d, false);
        }
    }
    else
    {
        domain.exceedCount = enter ? domain.exceedCount + 1 : 0;
        if (domain.exceedCount >= m_consecutiveExceedCount)
        {
            SetCongested(d, true);
        }
    }
}

void
UbNexusLoop1Controller::SetCongested(NexusDomainId d, bool congested)
{
    auto& domain = m_domains[d];
    domain.exceedCount = 0;
    if (domain.congested == congested)
    {
        return;
    }
    domain.congested = congested;
    if (domain.queueBytes > 0)
    {
        if (congested)
        {
            ++m_activeAlarms;
        }
        else
        {
            --m_activeAlarms;
        }
    }
    if (m_enableProbeEpochLock)
    {
        LockEpoch(d, RequestEpochProbe(d, false));
    }
    WakeTx();
}

uint64_t
UbNexusLoop1Controller::RequestEpochProbe(NexusDomainId d, bool requireNewProbe)
{
    const auto& domain = m_domains[d];
    if (!requireNewProbe && domain.latestSentSeq > domain.latestReplySeq)
    {
        return *domain.latestSentSeq;
    }
    const uint64_t nextExpected = domain.latestSentSeq ? *domain.latestSentSeq + 1 : 0;
    if (!m_issueEpochProbe.IsNull() && domain.queueBytes > 0)
    {
        const uint64_t issued = m_issueEpochProbe(d);
        if (issued >= nextExpected)
        {
            OnProbeSent(d, issued);
            return issued;
        }
    }
    return nextExpected;
}

void
UbNexusLoop1Controller::LockEpoch(NexusDomainId d, uint64_t seq)
{
    auto& domain = m_domains[d];
    domain.lockSeq = seq;
    domain.lockDeadline = Simulator::Now() + m_epochLockTimeout;
    domain.epochConfirmed = false;
}

bool
UbNexusLoop1Controller::AcceptEpochReply(const NexusProbeReply& reply)
{
    auto& domain = m_domains[reply.domainId];
    if (m_enableProbeEpochLock && domain.lockSeq)
    {
        if (!domain.epochConfirmed && Simulator::Now() >= domain.lockDeadline)
        {
            domain.lockSeq.reset();
        }
        else if (reply.probeSeq < *domain.lockSeq)
        {
            return false;
        }
        else
        {
            domain.epochConfirmed = true;
        }
    }
    domain.latestReplySeq = std::max(domain.latestReplySeq.value_or(reply.probeSeq), reply.probeSeq);
    return true;
}

void
UbNexusLoop1Controller::RefreshDrainGuard()
{
    NexusDomainId drainDomain = NEXUS_INVALID_DOMAIN;
    if (m_activeDomains > 1 && m_activeDomains == m_activeAlarms)
    {
        // Retain one work-conserving path when every nonempty domain has an alarm.
        for (uint32_t d = 0; d < m_domains.size(); ++d)
        {
            if (m_domains[d].queueBytes > 0 &&
                (drainDomain == NEXUS_INVALID_DOMAIN ||
                 m_domains[d].deltaRttTicks < m_domains[drainDomain].deltaRttTicks))
            {
                drainDomain = d;
            }
        }
    }
    if (m_drainDomain == drainDomain)
    {
        return;
    }
    const auto previous = m_drainDomain;
    m_drainDomain = drainDomain;
    if (m_enableVc0ReserveGate && m_trialDomain == NEXUS_INVALID_DOMAIN &&
        m_vc0FreeRatio < m_vc0ReserveRatio)
    {
        if (m_enableProbeEpochLock)
        {
            for (const auto d : {previous, drainDomain})
            {
                if (d != NEXUS_INVALID_DOMAIN && m_domains[d].congested)
                {
                    LockEpoch(d, RequestEpochProbe(d, false));
                }
            }
        }
        WakeTx();
    }
}

void
UbNexusLoop1Controller::MaybeStartTrial()
{
    if (!m_enableVc0ReserveGate || !m_enableCreditRebound || m_trialDomain != NEXUS_INVALID_DOMAIN ||
        m_vc0FreeRatio >= std::min(m_vc0CriticalRatio, m_vc0ReserveRatio) || m_activeAlarms < 2 ||
        Simulator::Now() < m_retryAfter)
    {
        return;
    }
    for (auto& domain : m_domains)
    {
        domain.tried = false;
    }
    ++m_tieBreakerTriggerCount;
    StartTrial(FindTrialCandidate());
}

NexusDomainId
UbNexusLoop1Controller::FindTrialCandidate() const
{
    NexusDomainId candidate = NEXUS_INVALID_DOMAIN;
    for (uint32_t d = 0; d < m_domains.size(); ++d)
    {
        const auto& domain = m_domains[d];
        if (!domain.congested || domain.queueBytes == 0 || domain.tried)
        {
            continue;
        }
        const auto rank = [](const Domain& x) {
            return std::tie(x.queueGrowthBps, x.queueBytes, x.deltaRttTicks);
        };
        if (candidate == NEXUS_INVALID_DOMAIN || rank(domain) > rank(m_domains[candidate]))
        {
            candidate = d;
        }
    }
    return candidate;
}

void
UbNexusLoop1Controller::StartTrial(NexusDomainId d)
{
    SetTrialDomain(d);
    m_domains[d].tried = true;
    m_vc0Before = m_vc0FreeRatio;
    m_trialProbeSeq = RequestEpochProbe(d, true);
    if (m_enableProbeEpochLock)
    {
        LockEpoch(d, m_trialProbeSeq);
    }
    m_trialTimeout =
        Simulator::Schedule(m_tieBreakerMaxWindow, &UbNexusLoop1Controller::EndTrialWindow, this);
}

void
UbNexusLoop1Controller::SetTrialDomain(NexusDomainId d)
{
    const auto previous = m_trialDomain;
    m_trialDomain = d;
    if (m_enableProbeEpochLock && m_enableVc0ReserveGate &&
        m_vc0FreeRatio < m_vc0ReserveRatio)
    {
        for (uint32_t id = 0; id < m_domains.size(); ++id)
        {
            const bool wasBlocked = previous == NEXUS_INVALID_DOMAIN
                                        ? id != m_drainDomain && m_domains[id].congested
                                        : id == previous;
            // StartTrial establishes a fresh epoch for the new candidate.
            if (id != d && wasBlocked != IsDomainBlocked(id, m_vc0FreeRatio))
            {
                LockEpoch(id, RequestEpochProbe(id, false));
            }
        }
    }
    WakeTx();
}

bool
UbNexusLoop1Controller::AdvanceTrial(const NexusProbeReply* reply)
{
    if (m_trialDomain == NEXUS_INVALID_DOMAIN)
    {
        return false;
    }
    const bool trialReply =
        reply && reply->domainId == m_trialDomain && reply->probeSeq >= m_trialProbeSeq;
    if (HasCreditRebounded() && m_enableVc0ReserveGate && m_enableCreditRebound &&
        m_domains[m_trialDomain].queueBytes > 0)
    {
        FinishTrial(true);
        return true;
    }
    else if (trialReply || m_vc0FreeRatio >= m_vc0ReserveRatio ||
             m_domains[m_trialDomain].queueBytes == 0 || !m_enableVc0ReserveGate ||
             !m_enableCreditRebound)
    {
        FinishTrial(false);
    }
    return trialReply;
}

bool
UbNexusLoop1Controller::HasCreditRebounded() const
{
    return m_vc0FreeRatio >= m_vc0Before + m_creditReboundDelta;
}

void
UbNexusLoop1Controller::FinishTrial(bool rebounded)
{
    const auto paused = m_trialDomain;
    m_trialTimeout.Remove();

    if (rebounded)
    {
        for (uint32_t d = 0; d < m_domains.size(); ++d)
        {
            if (d != paused)
            {
                SetCongested(d, false);
            }
        }
    }
    else if (m_enableVc0ReserveGate && m_enableCreditRebound &&
             m_vc0FreeRatio < m_vc0ReserveRatio && m_activeAlarms >= 2)
    {
        const auto next = FindTrialCandidate();
        if (next != NEXUS_INVALID_DOMAIN)
        {
            StartTrial(next);
            return;
        }
    }

    m_retryAfter = Simulator::Now() + m_tieBreakerCooldown;
    RefreshDrainGuard();
    SetTrialDomain(NEXUS_INVALID_DOMAIN);
}

void
UbNexusLoop1Controller::EndTrialWindow()
{
    FinishTrial(HasCreditRebounded());
}

void
UbNexusLoop1Controller::WakeTx()
{
    if (!m_wakeTx.IsNull() && !m_wakeEvent.IsPending())
    {
        m_wakeEvent = Simulator::ScheduleNow(m_wakeTx);
    }
}

bool
UbNexusLoop1Controller::IsDomainBlocked(NexusDomainId d, double vc0FreeRatio) const
{
    if (!m_enableVc0ReserveGate || d >= m_domains.size() || vc0FreeRatio >= m_vc0ReserveRatio)
    {
        return false;
    }
    if (m_enableCreditRebound && m_trialDomain != NEXUS_INVALID_DOMAIN)
    {
        return d == m_trialDomain;
    }
    return d != m_drainDomain && m_domains[d].congested;
}

bool
UbNexusLoop1Controller::IsDomainGated(NexusDomainId d, double vc0FreeRatio) const
{
    return IsDomainBlocked(d, vc0FreeRatio);
}

bool
UbNexusLoop1Controller::IsDomainCongested(NexusDomainId d) const
{
    return d < m_domains.size() && m_domains[d].congested;
}

bool
UbNexusLoop1Controller::ShouldSendGatedKeepaliveProbe(NexusDomainId d, double vc0FreeRatio) const
{
    return IsDomainBlocked(d, vc0FreeRatio) && m_domains[d].queueBytes > 0;
}

Time
UbNexusLoop1Controller::GetRttFloor(NexusDomainId d) const
{
    const auto& domain = m_domains.at(d);
    return m_enableRttFloor ? TimeStep(std::llround(domain.rttFloorTicks)) : domain.idleRttBase;
}

Time
UbNexusLoop1Controller::GetLastRtt(NexusDomainId d) const
{
    return m_domains.at(d).lastRtt;
}

uint64_t
UbNexusLoop1Controller::GetTieBreakerTriggerCount() const
{
    return m_tieBreakerTriggerCount;
}

} // namespace ns3
