// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_NEXUS_LOOP2_DIRECT_CNP_H
#define UB_NEXUS_LOOP2_DIRECT_CNP_H

#include "ns3/callback.h"
#include "ns3/object.h"
#include "ns3/packet.h"
#include "ns3/random-variable-stream.h"
#include "ns3/ub-nexus-types.h"

#include <functional>
#include <unordered_map>
#include <vector>

namespace ns3
{

class UbNexusTopoTable;

class UbNexusLoop2DirectCnp : public Object
{
  public:
    static TypeId GetTypeId();

    struct Thresholds
    {
        uint64_t kMin;
        uint64_t kMax;
        uint64_t kCrit;
        uint64_t tMax;
    };

    using EmitCallback = Callback<void, Ptr<Packet>, uint8_t>;
    using DownstreamSharedHops = std::function<uint64_t(NexusDomainId)>;

    void Init(uint32_t rnicNodeId,
              uint32_t netPortId,
              Ptr<UbNexusTopoTable> topo,
              EmitCallback emitCnpCb);

    // The emitter owns the RNIC port. The hop lookup also permits standalone policy tests.
    void Init(DownstreamSharedHops sharedHops, EmitCallback emitCnpCb);

    bool EvaluateAndMaybeEmit(const NexusCnpTriggerMeta& meta,
                              const std::vector<NexusDomainSnapshot>& allSnapshots,
                              const std::function<bool(NexusDomainId)>& isDomainCongested,
                              uint64_t saturatedSharedHopMask);

    static Ptr<Packet> BuildDirectCnpPacket(const NexusCnpTriggerMeta& meta,
                                            uint8_t ecn = 1,
                                            bool location = false);

    // A byte budget below four cannot represent three positive internal thresholds.
    Thresholds ComputeThresholds(uint64_t tMaxBytes) const;
    uint64_t GetEmittedLpCnpCount() const;
    uint64_t GetEmittedHpCnpCount() const;
    int64_t AssignStreams(int64_t stream);

  private:
    void DoDispose() override;
    static double RedProbability(const NexusDomainSnapshot& snapshot, const Thresholds& limits);
    double SharedHopPressure(const NexusDomainSnapshot& trigger,
                             const std::vector<NexusDomainSnapshot>& snapshots,
                             const std::function<bool(NexusDomainId)>& isDomainCongested,
                             uint64_t saturatedSharedHopMask) const;

    bool m_enableDirectCnp{true};
    bool m_enableSharedHopLinkage{true};
    bool m_enableHpCritGuard{true};
    bool m_requireDualGateConfirmation{true};
    double m_kMinRatio{0.20};
    double m_kMaxRatio{0.65};
    double m_kCritRatio{0.85};
    uint64_t m_kMinFloorBytes{16384};
    Time m_minInterval{MicroSeconds(50)};
    Ptr<UniformRandomVariable> m_random{CreateObject<UniformRandomVariable>()};
    DownstreamSharedHops m_sharedHops;
    EmitCallback m_emitCnp;
    std::unordered_map<NexusFlowKey, Time, NexusFlowKeyHash> m_lastCnp;
    uint64_t m_emittedLp{0};
    uint64_t m_emittedHp{0};
};

} // namespace ns3

#endif // UB_NEXUS_LOOP2_DIRECT_CNP_H
