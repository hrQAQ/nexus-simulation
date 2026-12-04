// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_NEXUS_LOCAL_PACER_H
#define UB_NEXUS_LOCAL_PACER_H

#include "ub-nexus-types.h"

#include "ns3/callback.h"
#include "ns3/data-rate.h"
#include "ns3/event-id.h"
#include "ns3/object.h"

#include <array>
#include <deque>
#include <unordered_map>
#include <vector>

namespace ns3
{

/** Task-level pacing for STORE traffic from one local device. */
class UbNexusLocalPacer : public Object
{
  public:
    enum SplitMode
    {
        ADAPTIVE,
        FIXED_CHUNK,
        NO_SPLIT
    };

    struct PendingLdstTask
    {
        uint32_t src{0};
        uint32_t dest{0};
        uint32_t totalSize{0};
        uint32_t remainingSize{0};
        uint32_t taskId{0};
        uint32_t priority{0};
        UbMemOperationType type{UbMemOperationType::STORE};
        std::vector<uint32_t> threadIds;
        uint64_t address{0};
        uint32_t srcPortId{0};
        bool hasSrcPortId{false};
        uint32_t dstPortId{0};
        bool hasDstPortId{false};
        bool isGpuCopy{false}; //!< Explicit H2D classification for a CPU source.
    };

    struct FlowStats
    {
        double localRateBps{0};
        Time totalLaunchOverhead;
        std::array<uint64_t, 3> stateCounts{};
    };

    using DispatchCallback = Callback<void, const PendingLdstTask&, uint32_t>;

    static TypeId GetTypeId();
    void Init(uint32_t nodeId, bool isCpuNode, DataRate linkRate, DispatchCallback dispatchChunkCb);
    void SetCompletionCallback(Callback<void, uint32_t> cb);
    void SetActivityCallback(Callback<void> cb);

    // The three-argument form uses linkRate - capRate as the deficit estimate.
    void SetRateCap(uint32_t destNodeId, DataRate capRate, DataRate linkRate);
    void SetRateCap(uint32_t destNodeId, DataRate capRate, DataRate linkRate, DataRate hpDeficit);
    void ClearRateCap(uint32_t destNodeId);
    DataRate GetRateCap(uint32_t destNodeId) const;
    NexusYieldState GetCurrentState(uint32_t destNodeId) const;
    // Returns zero when the launch budget and the chunk size bounds cannot both be met.
    uint32_t ComputeAdaptiveChunkBytes(DataRate linkRate) const;

    // false leaves the original submission with LDST. true routes completion through the pacer.
    bool InterceptLdstTask(const PendingLdstTask& task);
    // Dispatch receives the original ID, the chunk address and remaining bytes including that
    // chunk. Map each native LDST chunk ID to its original task ID before reporting it here.
    // Report once per chunk, after all of that chunk's LDST segments have completed.
    void OnChunkCompleted(uint32_t taskId);
    bool HasPendingChunksForTask(uint32_t taskId) const;
    bool HasActiveWork() const;

    // A pacer represents one source node, so destNodeId selects a (source, destination) pair.
    FlowStats GetFlowStats(uint32_t destNodeId) const;
    uint64_t GetSplitChunkCount() const;
    Time GetTotalLaunchOverhead() const;

  protected:
    void DoDispose() override;

  private:
    struct QueuedTask
    {
        PendingLdstTask task;
        uint32_t chunkBytes;
        Time launchOverhead;
    };

    struct TaskProgress
    {
        uint32_t remainingChunks;
        uint32_t inFlightChunks{0};
    };

    struct InjectionSample
    {
        Time at;
        uint64_t bytes;
    };

    struct Flow
    {
        DataRate linkRate;
        DataRate capRate;
        DataRate hpDeficit;
        NexusYieldState state{NexusYieldState::STATE0_BYPASS};
        std::deque<QueuedTask> pending;
        EventId releaseEvent;
        long double debtBits{0};
        Time lastRefill;
        Time lastRelease;
        std::deque<InjectionSample> samples;
        Time totalLaunchOverhead;
        std::array<uint64_t, 3> stateCounts{};
    };

    uint32_t SelectChunkBytes(const PendingLdstTask& task, const Flow& flow) const;
    void Refill(Flow& flow, Time now);
    void ScheduleRelease(uint32_t dest, Flow& flow);
    void Release(uint32_t dest);
    void RecordInjection(Flow& flow, uint32_t bytes);

    uint32_t m_nodeId{0};
    bool m_isCpuNode{false};
    DataRate m_linkRate;
    DispatchCallback m_dispatchChunk;
    Callback<void, uint32_t> m_complete;
    Callback<void> m_activity;
    std::unordered_map<uint32_t, Flow> m_flows;
    std::unordered_map<uint32_t, TaskProgress> m_progress;
    uint64_t m_splitChunkCount{0};
    Time m_totalLaunchOverhead;

    bool m_enableAdaptiveSplit;
    SplitMode m_splitMode;
    Time m_launchOverhead;
    Time m_hpSlackBudget;
    Time m_observationWindow;
    double m_maxSplitOverheadRatio;
    double m_hpDeficitDeadZoneRatio;
    uint32_t m_minChunkBytes;
    uint32_t m_maxChunkBytes;
    uint32_t m_fixedChunkBytes;
};

} // namespace ns3

#endif // UB_NEXUS_LOCAL_PACER_H
