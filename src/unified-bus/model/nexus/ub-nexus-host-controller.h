// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_NEXUS_HOST_CONTROLLER_H
#define UB_NEXUS_HOST_CONTROLLER_H

#include "ub-nexus-types.h"

#include "ns3/callback.h"
#include "ns3/data-rate.h"
#include "ns3/event-id.h"
#include "ns3/object.h"

#include <map>
#include <vector>

namespace ns3
{

class UbNexusLocalPacer;
class UbNexusLoop2DirectCnp;
class UbNexusTopoTable;
class UbNexusVoqBank;

/** Demand-driven Loop-3 controller for one RNIC's directed host topology. */
class UbNexusHostController : public Object
{
  public:
    struct HopStats
    {
        NexusCulpritKind culprit{NexusCulpritKind::NONE};
        double localShare{0};
        double deltaRNeedBps{0};
        DataRate capBps{0}; //!< The hop's line rate represents an unrestricted cap.
    };

    UbNexusHostController();
    ~UbNexusHostController() override;

    static TypeId GetTypeId();
    void Init(uint32_t rnicNodeId,
              Ptr<UbNexusTopoTable> topo,
              Ptr<UbNexusVoqBank> voqBank,
              Callback<bool, NexusDomainId> isDomainCongestedCb,
              Callback<void, uint64_t> publishSharedHopsCb);
    /** Pass the configured Loop-2 instance to share its K_crit thresholds. */
    void Init(uint32_t rnicNodeId,
              Ptr<UbNexusTopoTable> topo,
              Ptr<UbNexusVoqBank> voqBank,
              Callback<bool, NexusDomainId> isDomainCongestedCb,
              Callback<void, uint64_t> publishSharedHopsCb,
              Ptr<UbNexusLoop2DirectCnp> loop2);

    /** The controller owns the pacer's activity callback and caps for the host routes. */
    void AttachLocalPacer(uint32_t deviceNodeId, Ptr<UbNexusLocalPacer> pacer);
    /** Report RNIC packet activity, including LP-only arrivals. The pacer reports its own activity. */
    void NotifyActivity();
    void NotifyHostActivity();
    /** Sample the current window. Direct steps require simulation time to have advanced. */
    void RunControlStep();

    HopStats GetHopStats(NexusHopId h) const;
    NexusCulpritKind GetHopCulprit(NexusHopId h) const;
    DataRate GetHopLocalCap(NexusHopId h) const;
    double GetHopLocalShare(NexusHopId h) const;
    /** Number of restrictive SetRateCap calls issued to local pacers. */
    uint64_t GetRateCapUpdateCount() const;
    bool IsSampling() const;

  private:
    struct Hop
    {
        DataRate bandwidth;
        std::vector<NexusDomainId> domains;
        HopStats stats;
        Time clearDuration;
        Time slack;
        DataRate deficit;
        // Last observed contribution, kept fixed through the hold and recovery.
        std::map<uint64_t, double> weights;
        double totalWeight{0};
    };

    struct Flow
    {
        std::vector<NexusHopId> hops;
        double localRateBps{0};
        DataRate cap;
        DataRate link;
        DataRate deficit;
    };

    struct Pacer
    {
        Ptr<UbNexusLocalPacer> object;
        Time initialSlack;
        Time appliedSlack;
        Time initialObservationWindow;
        std::map<uint32_t, Flow> flows;
    };

    void DoDispose() override;
    void SelectContributors(NexusHopId h, Hop& hop);
    void ApplyCaps();

    Ptr<UbNexusVoqBank> m_voqBank;
    Ptr<UbNexusLoop2DirectCnp> m_loop2;
    Ptr<UbNexusTopoTable> m_topo;
    Callback<bool, NexusDomainId> m_isDomainCongested;
    Callback<void, uint64_t> m_publishSharedHops;
    std::map<NexusHopId, Hop> m_hops;
    std::map<uint32_t, Pacer> m_pacers;

    EventId m_sampleEvent;
    Time m_lastVoqReset;
    Time m_lastSample;
    bool m_firstSample{true};
    bool m_activeThisWindow{false};
    uint32_t m_idleWindows{0};
    uint64_t m_rateCapUpdates{0};

    bool m_enableHostYield{true};
    bool m_enableCausalAttribution{true};
    bool m_enableHysteresis{true};
    Time m_samplePeriod;
    Time m_observationPeriod;
    Time m_backlogClearTime;
    double m_hopUtilThreshold{0.80};
    double m_localShareThreshold{0.30};
    double m_lpResidualThreshold{0.10};
    double m_yieldMinShare{0.20};
    Time m_yieldHoldTime;
    double m_yieldRecoveryStepRatio{0.15};
    uint32_t m_idleAutoStopWindows{5};
};

} // namespace ns3

#endif // UB_NEXUS_HOST_CONTROLLER_H
