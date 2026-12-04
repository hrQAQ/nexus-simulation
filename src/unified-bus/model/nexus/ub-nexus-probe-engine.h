// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_NEXUS_PROBE_ENGINE_H
#define UB_NEXUS_PROBE_ENGINE_H

#include "ub-nexus-topo-table.h"

#include "ns3/callback.h"
#include "ns3/event-id.h"
#include "ns3/object.h"
#include "ns3/traced-callback.h"

#include <map>
#include <optional>

namespace ns3
{

class Packet;

struct NexusProbeStats
{
    uint64_t sent{0};
    uint64_t completed{0};
    uint64_t timedOut{0};
    uint32_t inFlight{0};
    Time p50Rtt;
    Time p99Rtt;
    std::optional<Time> minIdleRtt;
};

/** Independent MRd/CplD write-fence probes over the simulated UB path. */
class UbNexusProbeEngine : public Object
{
  public:
    using ReplyCallback = Callback<void, const NexusProbeReply&>;
    using ForwardCallback = Callback<void, Ptr<Packet>>;
    // Node and ingress port identify the receiving switch and reverse path.
    // The injector can select the D2b path by inspecting the tag on the CplD.
    using ReverseCallback = Callback<void, uint32_t, uint32_t, Ptr<Packet>>;

    using ProbeSentTracedCallback = void (*)(NexusDomainId, uint64_t);
    using ProbeReplyTracedCallback = void (*)(const NexusProbeReply&);

    static TypeId GetTypeId();

    void Init(uint32_t rnicNodeId,
              uint32_t pciePortId,
              Ptr<UbNexusTopoTable> topo,
              ReplyCallback onReplyCb,
              ForwardCallback injectForwardProbeCb);
    void SetReverseProbeCallback(ReverseCallback callback);

    void OnBytesDispatched(NexusDomainId d, uint32_t bytes);
    void OnDataPacketDequeued(NexusDomainId d, uint32_t bytes);
    /** Returns the new per-domain sequence, or zero when admission fails. */
    uint64_t IssueImmediateProbe(NexusDomainId d);
    /**
     * Update effective keepalive demand after gate or VOQ transitions.
     * Pass isGated && hasQueuedData (Loop-1's ShouldSendGatedKeepaliveProbe).
     */
    void EnsureGatedKeepalive(NexusDomainId d, bool demand);
    bool HandleProbeArrivalAtDest(uint32_t currentNodeId, uint32_t ingressPort, Ptr<Packet> packet);
    /** Use live D2H bit/s at receive time. Supply ingressPort when the injector needs it. */
    bool HandleForwardProbeAtDest(uint32_t destNodeId,
                                  Ptr<Packet> packet,
                                  double localD2hLoadBps,
                                  uint32_t ingressPort = UINT32_MAX);
    bool HandleReplyAtRnic(Ptr<Packet> packet);
    bool HandleProbeReplyAtRnic(Ptr<Packet> packet);

    Time ComputeExtraReversePollutionDelay(uint32_t destNodeId, NexusDomainId d) const;
    void SetReverseD2hUtilization(NexusDomainId d, double util);
    /** Mark whether replies for d currently describe an idle forward queue. */
    void SetDomainIdle(NexusDomainId d, bool idle);
    NexusProbeStats GetStats(NexusDomainId d) const;
    bool GetProbeZeroPostedCredit() const;

  private:
    struct Domain
    {
        uint64_t nextSeq{1};
        uint32_t remainderBytes{0};
        bool idle{false};
        bool gatedDemand{false};
        double reverseUtilization{0.0};
        EventId keepalive;
        NexusProbeStats stats;
        std::map<Time, uint64_t> rttCounts;
    };

    struct Probe
    {
        NexusDomainId domainId;
        uint32_t destNodeId;
        uint64_t seq;
        Time sendTime;
        EventId timeout;
    };

    void DoDispose() override;
    Time GetReverseDelay(double utilization) const;
    void OnGatedTimer(NexusDomainId d);
    void ScheduleGatedTimer(NexusDomainId d, Domain& domain);
    void ExpireProbe(uint16_t tagId);
    void SendReverseProbe(uint64_t eventId,
                          uint32_t destNodeId,
                          uint32_t ingressPort,
                          Ptr<Packet> packet);
    bool ReceiveForwardProbe(uint32_t destNodeId,
                             uint32_t ingressPort,
                             Ptr<Packet> packet,
                             std::optional<double> loadBps);

    uint32_t m_rnicNodeId{UINT32_MAX};
    Ptr<UbNexusTopoTable> m_topo;
    ReplyCallback m_reply;
    ForwardCallback m_forward;
    ReverseCallback m_reverse;
    TracedCallback<NexusDomainId, uint64_t> m_probeSent;
    TracedCallback<const NexusProbeReply&> m_probeReply;

    std::map<NexusDomainId, Domain> m_domains;
    std::map<uint16_t, Probe> m_inFlight;
    std::map<uint64_t, EventId> m_reverseEvents;
    uint64_t m_nextReverseEvent{0};

    uint32_t m_intervalBytes;
    uint32_t m_poolSize;
    uint16_t m_maxInflight;
    uint16_t m_maxTagsOverride;
    uint32_t m_packetBytes;
    bool m_zeroPostedCredit;
    Time m_timeout;
    Time m_keepaliveInterval;
    bool m_reverseBypass;
    NexusReversePollutionMode m_pollutionMode;
    Time m_pollutionDelay;
    Time m_pollutionPeriod;
    double m_pollutionDuty;
    Time m_burstPeriod;
    Time m_burstDuration;
    Time m_burstDelay;
    double m_reverseCapacityBps;
};

} // namespace ns3

#endif // UB_NEXUS_PROBE_ENGINE_H
