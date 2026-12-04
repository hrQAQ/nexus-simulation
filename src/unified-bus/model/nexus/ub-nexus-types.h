// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_NEXUS_TYPES_H
#define UB_NEXUS_TYPES_H

#include "ns3/nstime.h"
#include "ns3/tag.h"
#include "ns3/ub-datatype.h"

#include <cstddef>
#include <cstdint>
#include <iosfwd>

namespace ns3
{

using NexusDomainId = uint16_t;
using NexusHopId = uint16_t;
constexpr NexusDomainId NEXUS_INVALID_DOMAIN = UINT16_MAX;
constexpr NexusHopId NEXUS_INVALID_HOP = UINT16_MAX;

enum class NexusTrafficClass : uint8_t
{
    HP = 0,
    LP = 1
};

enum class NexusCulpritKind : uint8_t
{
    NONE = 0,
    NETWORK_DOMINATED = 1,
    HOST_LOCAL_INVOLVED = 2
};

enum class NexusYieldState : uint8_t
{
    STATE0_BYPASS = 0,
    STATE1_INTER_TASK_PACE = 1,
    STATE2_ADAPTIVE_SPLIT = 2
};

enum class NexusReversePollutionMode : uint8_t
{
    NONE = 0,
    CONSTANT = 1,
    PERIODIC_BURST = 2,
    D2H_LOAD_COUPLED = 3
};

struct NexusFlowKey
{
    uint32_t srcIp{0};
    uint32_t dstIp{0};
    uint32_t srcTpn{0};
    uint32_t dstTpn{0};
    uint8_t vl{0};
    bool operator==(const NexusFlowKey& o) const = default;
};

struct NexusFlowKeyHash
{
    std::size_t operator()(const NexusFlowKey& k) const noexcept;
};

struct NexusCnpTriggerMeta
{
    NexusFlowKey flow;
    uint16_t udpSport{0};
    uint16_t udpDport{0};
    RoutingType routingType{RoutingType::PER_FLOW_SHORTEST_PATHS};
    NexusDomainId domainId{NEXUS_INVALID_DOMAIN};
    NexusTrafficClass trafficClass{NexusTrafficClass::LP};
};

struct NexusProbeReply
{
    NexusDomainId domainId{NEXUS_INVALID_DOMAIN};
    uint64_t probeSeq{0};
    uint16_t tagId{0};
    Time sendTime{Seconds(0)};
    Time recvTime{Seconds(0)};
    Time rtt{Seconds(0)};
};

struct NexusDomainSnapshot
{
    NexusDomainId domainId{NEXUS_INVALID_DOMAIN};
    uint64_t hpQueueBytes{0};
    uint64_t lpQueueBytes{0};
    uint64_t totalQueueBytes{0};
    uint64_t dtMaxBytes{0};      // T_d^max(t)
    double queueGrowthBps{0.0}; // q_dot_d (bytes/s)
    double hpArrivalBps{0.0};   // R_arr,d^HP (bits/s)
    double hpDrainBps{0.0};     // R_drain,d^HP (bits/s)
    double lpDrainBps{0.0};     // R_drain,d^LP (bits/s)
};

// Tag carried by RO=1 MRd (isReply=false) and CplD (isReply=true) probe frames.
class UbNexusProbeTag : public Tag
{
  public:
    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;
    uint32_t GetSerializedSize() const override; // 28 bytes fixed
    void Serialize(TagBuffer i) const override;
    void Deserialize(TagBuffer i) override;
    void Print(std::ostream& os) const override;

    uint32_t rnicNodeId{UINT32_MAX};
    uint32_t destNodeId{UINT32_MAX};
    NexusDomainId domainId{NEXUS_INVALID_DOMAIN};
    uint16_t tagId{0};
    uint64_t probeSeq{0};
    uint64_t sendTimeNs{0};      // 61-bit nanosecond timestamp in the serialized tag
    uint8_t isReply{0};         // 0 = MRd forward, 1 = CplD reverse
    uint8_t relaxedOrdering{1}; // RO=1
    uint8_t d2bBypass{0};       // 1 = bypass reverse MWr queue
};

} // namespace ns3

#endif // UB_NEXUS_TYPES_H
