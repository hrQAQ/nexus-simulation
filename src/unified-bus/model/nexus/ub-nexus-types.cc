// SPDX-License-Identifier: GPL-2.0-only
#include "ub-nexus-types.h"

#include "ns3/abort.h"
#include "ns3/object-base.h"

#include <array>
#include <ostream>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(UbNexusProbeTag);

namespace
{

constexpr unsigned int IS_REPLY_BIT = 61;
constexpr unsigned int RELAXED_ORDERING_BIT = 62;
constexpr unsigned int D2B_BYPASS_BIT = 63;
constexpr uint64_t SEND_TIME_MASK = (uint64_t{1} << IS_REPLY_BIT) - 1;

} // namespace

std::size_t
NexusFlowKeyHash::operator()(const NexusFlowKey& k) const noexcept
{
    std::size_t hash = 0;
    for (uint32_t field : std::array<uint32_t, 5>{k.srcIp, k.dstIp, k.srcTpn, k.dstTpn, k.vl})
    {
        hash ^= field + std::size_t{0x9e3779b9} + (hash << 6) + (hash >> 2);
    }
    return hash;
}

TypeId
UbNexusProbeTag::GetTypeId()
{
    static TypeId tid = TypeId("ns3::UbNexusProbeTag")
                            .SetParent<Tag>()
                            .SetGroupName("UnifiedBus")
                            .AddConstructor<UbNexusProbeTag>();
    return tid;
}

TypeId
UbNexusProbeTag::GetInstanceTypeId() const
{
    return GetTypeId();
}

uint32_t
UbNexusProbeTag::GetSerializedSize() const
{
    return 28;
}

void
UbNexusProbeTag::Serialize(TagBuffer i) const
{
    NS_ABORT_MSG_IF(sendTimeNs > SEND_TIME_MASK, "Nexus probe timestamp exceeds 61 bits");
    NS_ABORT_MSG_IF(isReply > 1 || relaxedOrdering > 1 || d2bBypass > 1,
                    "Nexus probe flags must be 0 or 1");

    i.WriteU32(rnicNodeId);
    i.WriteU32(destNodeId);
    i.WriteU16(domainId);
    i.WriteU16(tagId);
    i.WriteU64(probeSeq);
    i.WriteU64(sendTimeNs | (uint64_t{isReply} << IS_REPLY_BIT) |
               (uint64_t{relaxedOrdering} << RELAXED_ORDERING_BIT) |
               (uint64_t{d2bBypass} << D2B_BYPASS_BIT));
}

void
UbNexusProbeTag::Deserialize(TagBuffer i)
{
    rnicNodeId = i.ReadU32();
    destNodeId = i.ReadU32();
    domainId = i.ReadU16();
    tagId = i.ReadU16();
    probeSeq = i.ReadU64();
    const uint64_t timestampAndFlags = i.ReadU64();
    sendTimeNs = timestampAndFlags & SEND_TIME_MASK;
    isReply = (timestampAndFlags >> IS_REPLY_BIT) & 1;
    relaxedOrdering = (timestampAndFlags >> RELAXED_ORDERING_BIT) & 1;
    d2bBypass = (timestampAndFlags >> D2B_BYPASS_BIT) & 1;
}

void
UbNexusProbeTag::Print(std::ostream& os) const
{
    os << "rnicNodeId=" << rnicNodeId << " destNodeId=" << destNodeId << " domainId=" << domainId
       << " tagId=" << tagId << " probeSeq=" << probeSeq << " sendTimeNs=" << sendTimeNs
       << " isReply=" << unsigned{isReply} << " relaxedOrdering=" << unsigned{relaxedOrdering}
       << " d2bBypass=" << unsigned{d2bBypass};
}

} // namespace ns3
