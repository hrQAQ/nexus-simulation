// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_NEXUS_TOPO_TABLE_H
#define UB_NEXUS_TOPO_TABLE_H

#include "ub-nexus-types.h"

#include "ns3/data-rate.h"
#include "ns3/object.h"

#include <map>
#include <vector>

namespace ns3
{

struct NexusHopInfo
{
    NexusHopId hopId{NEXUS_INVALID_HOP};
    uint32_t fromNode{0};
    uint32_t fromPort{0};
    uint32_t toNode{0};
    uint32_t toPort{0};
    DataRate bandwidth;
    Time propDelay;
    bool isRootPcieHop{false};
};

struct NexusDomainInfo
{
    NexusDomainId domainId{NEXUS_INVALID_DOMAIN};
    uint32_t destNodeId{0};
    bool isDram{false};
    bool isGpu{false};
    uint64_t pathBitmap{0};
    uint64_t downstreamSharedMask{0};
    std::vector<NexusHopId> hops;
    Time idleRttBase;
};

/** A static, directed view of one RNIC's CBFC-connected host. */
class UbNexusTopoTable : public Object
{
  public:
    static TypeId GetTypeId();

    void BuildFromTopology(uint32_t rnicNodeId, uint32_t pciePortId);
    void AddManualDomainForTest(const NexusDomainInfo& info, const std::vector<NexusHopInfo>& hops);

    NexusDomainId ResolveDestNode(uint32_t destNodeId) const;
    const NexusDomainInfo* GetDomain(NexusDomainId d) const;
    const NexusHopInfo* GetHop(NexusHopId h) const;
    uint32_t GetDomainCount() const;
    uint32_t GetHopCount() const;

    /** All domains using the hop, including the common RNIC egress hop. */
    std::vector<NexusDomainId> GetDomainsOnHop(NexusHopId h) const;
    /** Domains sharing the directed hop, excluding the common RNIC egress hop. */
    std::vector<NexusDomainId> GetDomainsSharingHop(NexusHopId h) const;
    uint64_t GetSharedHops(NexusDomainId d1, NexusDomainId d2) const;
    std::vector<NexusDomainId> GetDomainsSharingDownstreamHop(NexusDomainId d) const;
    std::vector<NexusHopId> FindLocalFlowHops(uint32_t srcNodeId, uint32_t dstNodeId) const;
    std::vector<uint32_t> GetHostDeviceNodes() const;

  private:
    using Predecessors = std::map<uint32_t, NexusHopId>;

    void AddHop(const NexusHopInfo& hop);
    void AddDomain(NexusDomainInfo info);
    void UpdateSharedMasks();
    std::vector<NexusHopId> ReconstructPath(uint32_t srcNodeId,
                                           uint32_t dstNodeId,
                                           const Predecessors& predecessors) const;

    std::map<NexusDomainId, NexusDomainInfo> m_domains;
    std::map<NexusHopId, NexusHopInfo> m_hops;
    std::map<uint32_t, NexusDomainId> m_destinations;
    std::map<uint32_t, std::vector<NexusHopId>> m_outgoing;
    std::map<NexusHopId, std::vector<NexusDomainId>> m_domainsOnHop;
};

} // namespace ns3

#endif // UB_NEXUS_TOPO_TABLE_H
