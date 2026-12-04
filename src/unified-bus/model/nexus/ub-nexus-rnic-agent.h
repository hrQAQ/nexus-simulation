// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_NEXUS_RNIC_AGENT_H
#define UB_NEXUS_RNIC_AGENT_H

#include "ub-nexus-types.h"

#include "ns3/object.h"

#include <array>
#include <map>
#include <optional>
#include <set>
#include <vector>

namespace ns3
{

class Node;
class Packet;
class UbCbfc;
class UbIngressQueue;
class UbNexusHostController;
class UbNexusLocalPacer;
class UbNexusLoop1Controller;
class UbNexusLoop2DirectCnp;
class UbNexusProbeEngine;
class UbNexusTopoTable;
class UbNexusVoqBank;
class UbPacketQueue;
class UbPort;
class UbSwitch;

class UbNexusRnicAgent : public Object
{
  public:
    static TypeId GetTypeId();

    void Init(Ptr<UbSwitch> sw, uint32_t pciePort);
    Ptr<UbPacketQueue> OnRnicForwardEnqueue(Ptr<Packet> packet,
                                           uint32_t inPort,
                                           uint32_t outPort,
                                           uint32_t priority);
    void OnRnicPostEnqueue(Ptr<Packet> packet, uint32_t inPort, uint32_t outPort, uint32_t priority);
    void OnRnicDequeue(Ptr<Packet> packet, uint32_t inPort, uint32_t outPort, uint32_t priority);
    Ptr<UbIngressQueue> SelectNextPcieQueue(Ptr<UbPort> port);
    Ptr<UbIngressQueue> SelectGeneratedQueue(Ptr<UbPort> port) const;
    bool IsManagedQueue(const UbIngressQueue* queue) const;
    void OnVc0CreditRestored();
    std::optional<uint32_t> GetProbeOutput(uint32_t node, const UbNexusProbeTag& tag) const;
    bool InterceptProbePacket(Ptr<UbPort> port, Ptr<Packet> packet);

    bool HasPendingControlWork() const;
    Ptr<UbNexusTopoTable> GetTopology() const;
    Ptr<UbNexusVoqBank> GetVoqBank() const;
    Ptr<UbNexusProbeEngine> GetProbeEngine() const;
    Ptr<UbNexusLoop1Controller> GetLoop1() const;
    Ptr<UbNexusLoop2DirectCnp> GetLoop2() const;
    Ptr<UbNexusHostController> GetHostController() const;

  private:
    void DoDispose() override;
    NexusDomainId ResolveDomain(Ptr<Packet> packet) const;
    void OnProbeReply(const NexusProbeReply& reply);
    void RefreshProbeState();
    void WakePcie();
    void InjectForwardProbe(Ptr<Packet> packet);
    void InjectReverseProbe(uint32_t node, uint32_t ingressPort, Ptr<Packet> packet);
    void EmitCnp(Ptr<Packet> packet, uint8_t vl);
    void OnHostSample(uint64_t sharedHops);
    void TraceDomain(const NexusDomainSnapshot& snapshot, double ratio) const;
    void AttachLocalPacers();

    UbSwitch* m_switch{nullptr};
    Ptr<UbPort> m_pciePort;
    Ptr<UbPort> m_netPort;
    Ptr<UbCbfc> m_cbfc;
    Ptr<UbNexusTopoTable> m_topo;
    Ptr<UbNexusVoqBank> m_voq;
    Ptr<UbNexusLoop1Controller> m_loop1;
    Ptr<UbNexusLoop2DirectCnp> m_loop2;
    Ptr<UbNexusProbeEngine> m_probe;
    Ptr<UbNexusHostController> m_host;
    Ptr<UbPacketQueue> m_forwardProbes;
    std::map<uint8_t, Ptr<UbPacketQueue>> m_directCnps;
    std::set<const UbIngressQueue*> m_managedQueues;
    std::map<uint32_t, Ptr<UbNexusLocalPacer>> m_pacers;
    std::map<uint32_t, std::pair<Time, uint64_t>> m_reverseSamples;
    std::vector<std::array<uint64_t, 2>> m_cnpCounts;
    std::vector<std::pair<bool, bool>> m_lastAlarmState;
    bool m_traceEnabled{false};
    uint64_t m_sharedHops{0};
};

class UbNexusRuntime
{
  public:
    static void InstallAll();
    static Ptr<UbNexusRnicAgent> Install(Ptr<Node> node);
    static bool HasPendingControlWork();
    static bool ProbeExemptsPostedCredit(Ptr<Packet> packet);
};

} // namespace ns3

#endif // UB_NEXUS_RNIC_AGENT_H
