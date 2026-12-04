// SPDX-License-Identifier: GPL-2.0-only

#include "ub-nexus-topo-table.h"

#include "ns3/abort.h"
#include "ns3/names.h"
#include "ns3/node-list.h"
#include "ns3/ub-cbfc.h"
#include "ns3/ub-link.h"
#include "ns3/ub-port.h"
#include "ns3/ub-switch.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <string>
#include <utility>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(UbNexusTopoTable);

TypeId
UbNexusTopoTable::GetTypeId()
{
    static TypeId tid = TypeId("ns3::UbNexusTopoTable")
                            .SetParent<Object>()
                            .SetGroupName("UnifiedBus")
                            .AddConstructor<UbNexusTopoTable>();
    return tid;
}

void
UbNexusTopoTable::BuildFromTopology(uint32_t rnicNodeId, uint32_t pciePortId)
{
    m_domains.clear();
    m_hops.clear();
    m_destinations.clear();
    m_outgoing.clear();
    m_domainsOnHop.clear();

    NS_ABORT_MSG_IF(rnicNodeId >= NodeList::GetNNodes(), "Invalid Nexus RNIC node");
    auto rnic = NodeList::GetNode(rnicNodeId);
    NS_ABORT_MSG_IF(pciePortId >= rnic->GetNDevices(), "Invalid Nexus RNIC PCIe port");

    std::deque<uint32_t> pending{rnicNodeId};
    Predecessors predecessors{{rnicNodeId, NEXUS_INVALID_HOP}};
    while (!pending.empty())
    {
        const auto nodeId = pending.front();
        pending.pop_front();
        auto node = NodeList::GetNode(nodeId);
        auto sw = node->GetObject<UbSwitch>();
        if (nodeId != rnicNodeId && sw && sw->GetNodeType() == UB_DEVICE)
        {
            // UbSwitch only distinguishes SWITCH and DEVICE. Use explicit names if supplied.
            const auto name = Names::FindName(node);
            NexusDomainInfo domain;
            domain.domainId = static_cast<NexusDomainId>(m_domains.size());
            domain.destNodeId = nodeId;
            domain.isDram = name == "DRAM" || name.find("DRAM_") != std::string::npos;
            domain.isGpu = name == "GPU" || name.find("GPU_") != std::string::npos;
            domain.hops = ReconstructPath(rnicNodeId, nodeId, predecessors);
            for (auto id : domain.hops)
            {
                domain.idleRttBase += 2 * m_hops.at(id).propDelay;
            }
            AddDomain(std::move(domain));
        }

        for (uint32_t portId = 0; portId < node->GetNDevices(); ++portId)
        {
            const bool isRnic = nodeId == rnicNodeId;
            if (isRnic && portId != pciePortId)
            {
                continue;
            }
            auto port = DynamicCast<UbPort>(node->GetDevice(portId));
            if (!port || !DynamicCast<UbCbfc>(port->GetFlowControl()))
            {
                continue;
            }
            auto link = DynamicCast<UbLink>(port->GetChannel());
            if (!link || link->GetNDevices() != 2)
            {
                continue;
            }
            auto peer = link->GetDestination(port);
            if (!peer || !DynamicCast<UbCbfc>(peer->GetFlowControl()))
            {
                continue;
            }
            const auto peerId = peer->GetNode()->GetId();
            if (peerId == rnicNodeId && peer->GetIfIndex() != pciePortId)
            {
                continue;
            }
            const auto hop = static_cast<NexusHopId>(m_hops.size());
            AddHop({hop,
                    nodeId,
                    portId,
                    peerId,
                    peer->GetIfIndex(),
                    port->GetDataRate(),
                    link->GetDelay(),
                    isRnic});
            if (predecessors.try_emplace(peerId, hop).second)
            {
                pending.push_back(peerId);
            }
        }
    }

    UpdateSharedMasks();
}

void
UbNexusTopoTable::AddManualDomainForTest(const NexusDomainInfo& info,
                                       const std::vector<NexusHopInfo>& hops)
{
    for (const auto& hop : hops)
    {
        AddHop(hop);
    }
    AddDomain(info);
    UpdateSharedMasks();
}

void
UbNexusTopoTable::AddHop(const NexusHopInfo& hop)
{
    NS_ABORT_MSG_IF(hop.hopId >= std::numeric_limits<uint64_t>::digits,
                    "Nexus host has more directed hops than fit in its 64-bit path bitmap");
    if (m_hops.try_emplace(hop.hopId, hop).second)
    {
        m_outgoing[hop.fromNode].push_back(hop.hopId);
    }
}

void
UbNexusTopoTable::AddDomain(NexusDomainInfo info)
{
    NS_ABORT_MSG_IF(info.domainId == NEXUS_INVALID_DOMAIN ||
                        m_domains.contains(info.domainId) ||
                        m_destinations.contains(info.destNodeId),
                    "Invalid or duplicate Nexus destination domain");
    for (auto hop : info.hops)
    {
        NS_ABORT_MSG_IF(!m_hops.contains(hop), "Nexus domain path references an unknown hop");
        info.pathBitmap |= uint64_t{1} << hop;
    }
    m_destinations.emplace(info.destNodeId, info.domainId);
    m_domains.emplace(info.domainId, std::move(info));
}

void
UbNexusTopoTable::UpdateSharedMasks()
{
    m_domainsOnHop.clear();
    uint64_t shared = 0;
    for (const auto& [id, hop] : m_hops)
    {
        const auto bit = uint64_t{1} << id;
        auto& domains = m_domainsOnHop[id];
        for (const auto& [d, domain] : m_domains)
        {
            if (domain.pathBitmap & bit)
            {
                domains.push_back(d);
            }
        }
        if (!hop.isRootPcieHop && domains.size() > 1)
        {
            shared |= bit;
        }
    }
    for (auto& [id, domain] : m_domains)
    {
        domain.downstreamSharedMask = domain.pathBitmap & shared;
    }
}

NexusDomainId
UbNexusTopoTable::ResolveDestNode(uint32_t destNodeId) const
{
    const auto it = m_destinations.find(destNodeId);
    return it == m_destinations.end() ? NEXUS_INVALID_DOMAIN : it->second;
}

const NexusDomainInfo*
UbNexusTopoTable::GetDomain(NexusDomainId d) const
{
    const auto it = m_domains.find(d);
    return it == m_domains.end() ? nullptr : &it->second;
}

const NexusHopInfo*
UbNexusTopoTable::GetHop(NexusHopId h) const
{
    const auto it = m_hops.find(h);
    return it == m_hops.end() ? nullptr : &it->second;
}

uint32_t
UbNexusTopoTable::GetDomainCount() const
{
    return m_domains.size();
}

uint32_t
UbNexusTopoTable::GetHopCount() const
{
    return m_hops.size();
}

std::vector<NexusDomainId>
UbNexusTopoTable::GetDomainsOnHop(NexusHopId h) const
{
    const auto it = m_domainsOnHop.find(h);
    return it == m_domainsOnHop.end() ? std::vector<NexusDomainId>{} : it->second;
}

std::vector<NexusDomainId>
UbNexusTopoTable::GetDomainsSharingHop(NexusHopId h) const
{
    const auto* hop = GetHop(h);
    auto domains = GetDomainsOnHop(h);
    if (!hop || hop->isRootPcieHop || domains.size() < 2)
    {
        domains.clear();
    }
    return domains;
}

uint64_t
UbNexusTopoTable::GetSharedHops(NexusDomainId d1, NexusDomainId d2) const
{
    const auto* first = GetDomain(d1);
    const auto* second = GetDomain(d2);
    return d1 != d2 && first && second
               ? first->downstreamSharedMask & second->downstreamSharedMask
               : 0;
}

std::vector<NexusDomainId>
UbNexusTopoTable::GetDomainsSharingDownstreamHop(NexusDomainId d) const
{
    std::vector<NexusDomainId> result;
    for (const auto& [other, domain] : m_domains)
    {
        if (GetSharedHops(d, other))
        {
            result.push_back(other);
        }
    }
    return result;
}

std::vector<NexusHopId>
UbNexusTopoTable::ReconstructPath(uint32_t srcNodeId,
                                 uint32_t dstNodeId,
                                 const Predecessors& predecessors) const
{
    std::vector<NexusHopId> path;
    for (uint32_t node = dstNodeId; node != srcNodeId;)
    {
        const auto hop = predecessors.at(node);
        path.push_back(hop);
        node = m_hops.at(hop).fromNode;
    }
    std::reverse(path.begin(), path.end());
    return path;
}

std::vector<NexusHopId>
UbNexusTopoTable::FindLocalFlowHops(uint32_t srcNodeId, uint32_t dstNodeId) const
{
    std::deque<uint32_t> pending{srcNodeId};
    Predecessors predecessors{{srcNodeId, NEXUS_INVALID_HOP}};
    while (!pending.empty() && !predecessors.contains(dstNodeId))
    {
        const auto source = pending.front();
        pending.pop_front();
        const auto outgoing = m_outgoing.find(source);
        if (outgoing == m_outgoing.end())
        {
            continue;
        }
        for (auto hop : outgoing->second)
        {
            const auto dst = m_hops.at(hop).toNode;
            if (predecessors.try_emplace(dst, hop).second)
            {
                pending.push_back(dst);
            }
        }
    }
    return predecessors.contains(dstNodeId) ? ReconstructPath(srcNodeId, dstNodeId, predecessors)
                                           : std::vector<NexusHopId>{};
}

std::vector<uint32_t>
UbNexusTopoTable::GetHostDeviceNodes() const
{
    std::vector<uint32_t> nodes;
    nodes.reserve(m_domains.size());
    for (const auto& [id, domain] : m_domains)
    {
        nodes.push_back(domain.destNodeId);
    }
    return nodes;
}

} // namespace ns3
