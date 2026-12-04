// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_NEXUS_LOOP1_CONTROLLER_H
#define UB_NEXUS_LOOP1_CONTROLLER_H

#include "ub-nexus-types.h"

#include "ns3/callback.h"
#include "ns3/event-id.h"
#include "ns3/object.h"

#include <optional>
#include <vector>

namespace ns3
{

/** Sender-side Nexus congestion detection and conditional VC0 reservation. */
class UbNexusLoop1Controller : public Object
{
  public:
    enum class TriggerMode
    {
        DUAL_GATE,
        RTT_ONLY,
        VOQ_ONLY,
        GLOBAL_CREDIT_OR
    };

    static TypeId GetTypeId();

    /**
     * Bind the immutable domain table and callbacks. The probe callback returns
     * the sent probe sequence (monotonic per domain); return 0 if no tag is free.
     */
    void Init(uint32_t domainCount,
              const std::vector<Time>& idleRttBase,
              Callback<uint64_t, NexusDomainId> issueEpochProbeCb,
              Callback<void> wakeTxCb);
    /** Report regular probe sends so an already outstanding probe can establish the next epoch. */
    void OnProbeSent(NexusDomainId d, uint64_t probeSeq);
    void OnProbeReply(const NexusProbeReply& reply,
                      const NexusDomainSnapshot& snap,
                      double vc0FreeRatio);
    void OnDomainQueueUpdated(const NexusDomainSnapshot& snap, double vc0FreeRatio);
    void OnVc0CreditRestored(double vc0FreeRatio);

    bool IsDomainBlocked(NexusDomainId d, double vc0FreeRatio) const;
    bool IsDomainGated(NexusDomainId d, double vc0FreeRatio) const;
    bool IsDomainCongested(NexusDomainId d) const;
    bool ShouldSendGatedKeepaliveProbe(NexusDomainId d, double vc0FreeRatio) const;
    Time GetRttFloor(NexusDomainId d) const;
    Time GetLastRtt(NexusDomainId d) const;
    uint64_t GetTieBreakerTriggerCount() const;

  private:
    struct Domain
    {
        Time idleRttBase;
        Time lastRtt;
        double rttFloorTicks{0.0};
        double deltaRttTicks{0.0};
        uint64_t queueBytes{0};
        double queueGrowthBps{0.0};
        uint32_t exceedCount{0};
        bool congested{false};
        bool hasRtt{false};
        std::optional<uint64_t> latestSentSeq;
        std::optional<uint64_t> latestReplySeq;
        std::optional<uint64_t> lockSeq;
        Time lockDeadline;
        bool epochConfirmed{false};
        bool tried{false};
    };

    void DoDispose() override;
    void UpdateCredit(double vc0FreeRatio);
    void UpdateSnapshot(const NexusDomainSnapshot& snap);
    void ObserveRtt(const NexusProbeReply& reply);
    void Classify(NexusDomainId d);
    void SetCongested(NexusDomainId d, bool congested);
    uint64_t RequestEpochProbe(NexusDomainId d, bool requireNewProbe);
    void LockEpoch(NexusDomainId d, uint64_t seq);
    bool AcceptEpochReply(const NexusProbeReply& reply);
    void RefreshDrainGuard();
    void WakeTx();

    void MaybeStartTrial();
    void StartTrial(NexusDomainId d);
    void SetTrialDomain(NexusDomainId d);
    bool AdvanceTrial(const NexusProbeReply* reply);
    bool HasCreditRebounded() const;
    void FinishTrial(bool rebounded);
    void EndTrialWindow();
    NexusDomainId FindTrialCandidate() const;

    std::vector<Domain> m_domains;
    Callback<uint64_t, NexusDomainId> m_issueEpochProbe;
    Callback<void> m_wakeTx;
    EventId m_wakeEvent;
    double m_vc0FreeRatio{1.0};
    uint32_t m_activeDomains{0};
    uint32_t m_activeAlarms{0};
    NexusDomainId m_drainDomain{NEXUS_INVALID_DOMAIN};

    NexusDomainId m_trialDomain{NEXUS_INVALID_DOMAIN};
    uint64_t m_trialProbeSeq{0};
    double m_vc0Before{1.0};
    EventId m_trialTimeout;
    Time m_retryAfter;
    uint64_t m_tieBreakerTriggerCount{0};

    bool m_enableDualGate{true};
    bool m_enableRttFloor{true};
    bool m_enableProbeEpochLock{true};
    bool m_enableCreditRebound{true};
    bool m_enableVc0ReserveGate{true};
    TriggerMode m_triggerMode{TriggerMode::DUAL_GATE};
    Time m_rttDeltaThreshold;
    double m_rttClearRatio{0.70};
    uint64_t m_voqThresholdBytes{8192};
    uint64_t m_voqLowThresholdBytes{4096};
    double m_rttFloorAlphaUp{0.05};
    double m_rttFloorAlphaDown{0.25};
    uint32_t m_consecutiveExceedCount{2};
    double m_vc0ReserveRatio{0.50};
    double m_vc0CriticalRatio{0.50};
    Time m_epochLockTimeout;
    double m_creditReboundDelta{0.15};
    Time m_tieBreakerMaxWindow;
    Time m_tieBreakerCooldown;
};

} // namespace ns3

#endif // UB_NEXUS_LOOP1_CONTROLLER_H
