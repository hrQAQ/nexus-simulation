// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_NEXUS_VOQ_BANK_H
#define UB_NEXUS_VOQ_BANK_H

#include "ub-nexus-types.h"

#include "ns3/object.h"
#include "ns3/ub-ingress-queue.h"

#include <array>
#include <functional>
#include <map>
#include <optional>
#include <vector>

namespace ns3
{

/** Per-destination HP/LP queues for RNIC data forwarding. */
class UbNexusVoqBank : public Object
{
  public:
    static TypeId GetTypeId();

    void Init(uint32_t rnicNodeId,
              uint32_t netPortId,
              uint32_t pciePortId,
              Ptr<UbSwitchAllocator> allocator,
              uint32_t domainCount);

    /** Push into the native queue. The caller owns queue-manager admission and PFC. */
    Ptr<UbPacketQueue> EnqueuePacket(NexusDomainId d,
                                     NexusTrafficClass cls,
                                     uint8_t vl,
                                     Ptr<Packet> packet);
    /** Account for a committed dequeue, after the allocator has popped the native queue. */
    void OnPacketDequeued(NexusDomainId d, NexusTrafficClass cls, uint32_t pktBytes);

    uint64_t GetFreeBufferBytes() const;
    /** Congestion-control threshold. Existing reservations stay valid as the threshold moves. */
    uint64_t GetDynamicThresholdBytes(NexusDomainId d) const;
    NexusDomainSnapshot GetDomainSnapshot(NexusDomainId d) const;
    std::vector<NexusDomainSnapshot> GetAllDomainSnapshots() const;
    /** Start exact byte accounting for a caller-sampled window. Read the old window first. */
    void ResetWindowRates();
    Ptr<UbIngressQueue> SelectNextDataQueue(
        const std::function<bool(NexusDomainId)>& isDomainBlocked,
        const std::function<bool(Ptr<UbIngressQueue>)>& isFcLimited);
    NexusTrafficClass ClassifyVl(uint8_t vl) const;

  private:
    using VlQueues = std::map<uint8_t, Ptr<UbPacketQueue>>;

    struct RateBytes
    {
        double growth{0};
        double hpArrival{0};
        double hpDrain{0};
        double lpDrain{0};
        Time updated;
    };

    struct DomainVoq
    {
        std::array<VlQueues, 2> queues;
        std::array<uint64_t, 2> bytes{};
        RateBytes rates;
        double lpCreditBytes{0};
    };

    struct Selection
    {
        NexusDomainId domainId;
        NexusTrafficClass cls;
        uint32_t packetBytes;
        uint32_t readyLpBytes;
    };

    void DoDispose() override;
    uint64_t GetAvailableBufferBytes() const;
    void DecayRates(RateBytes& rates, Time now) const;

    uint32_t m_netPortId{0};
    uint32_t m_pciePortId{0};
    Ptr<UbSwitchAllocator> m_allocator;
    std::vector<DomainVoq> m_domains;
    bool m_initialized{false};
    uint64_t m_queuedBytes{0};
    NexusDomainId m_nextDomain{0};
    std::optional<Selection> m_selection;
    std::optional<Time> m_windowStart;

    uint64_t m_totalBufferBytes{0};
    uint64_t m_guardBufferBytes{0};
    double m_dtAlpha{0};
    bool m_enableDynamicThreshold{true};
    bool m_enableLpMinGuarantee{true};
    double m_lpMinShare{0};
    uint32_t m_lpGuaranteeBurstCapBytes{0};
    uint8_t m_hpMaxPriority{0};
    Time m_rateEwmaWindow;
};

} // namespace ns3

#endif // UB_NEXUS_VOQ_BANK_H
