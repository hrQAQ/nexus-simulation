// SPDX-License-Identifier: GPL-2.0-only
#include "ub-nexus-local-pacer.h"

#include "ns3/abort.h"
#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/enum.h"
#include "ns3/simulator.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(UbNexusLocalPacer);

TypeId
UbNexusLocalPacer::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::UbNexusLocalPacer")
            .SetParent<Object>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbNexusLocalPacer>()
            .AddAttribute("EnableAdaptiveSplit",
                          "Enable adaptive GPU copy splitting when SplitMode is ADAPTIVE.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbNexusLocalPacer::m_enableAdaptiveSplit),
                          MakeBooleanChecker())
            .AddAttribute("SplitMode",
                          "Select cost-aware splitting, fixed-size splitting, or pacing only.",
                          EnumValue(ADAPTIVE),
                          MakeEnumAccessor<SplitMode>(&UbNexusLocalPacer::m_splitMode),
                          MakeEnumChecker(ADAPTIVE, "ADAPTIVE",
                                          FIXED_CHUNK, "FIXED_CHUNK",
                                          NO_SPLIT, "NO_SPLIT"))
            .AddAttribute("LaunchOverhead",
                          "Launch delay incurred by each additional chunk.",
                          TimeValue(MicroSeconds(6)),
                          MakeTimeAccessor(&UbNexusLocalPacer::m_launchOverhead),
                          MakeTimeChecker(Seconds(0)))
            .AddAttribute("MaxSplitOverheadRatio",
                          "Maximum fraction of wire serialization plus extra launch time "
                          "spent on launches.",
                          DoubleValue(0.05),
                          MakeDoubleAccessor(&UbNexusLocalPacer::m_maxSplitOverheadRatio),
                          MakeDoubleChecker<double>(0, 1))
            .AddAttribute("HpSlackBudget",
                          "HP blocking time budget used to select the adaptive chunk size.",
                          TimeValue(MicroSeconds(15)),
                          MakeTimeAccessor(&UbNexusLocalPacer::m_hpSlackBudget),
                          MakeTimeChecker(Seconds(0)))
            .AddAttribute("MinChunkBytes",
                          "Minimum nominal size for adaptive chunks.",
                          UintegerValue(65536),
                          MakeUintegerAccessor(&UbNexusLocalPacer::m_minChunkBytes),
                          MakeUintegerChecker<uint32_t>(1))
            .AddAttribute("MaxChunkBytes",
                          "Maximum nominal size for adaptive chunks.",
                          UintegerValue(4194304),
                          MakeUintegerAccessor(&UbNexusLocalPacer::m_maxChunkBytes),
                          MakeUintegerChecker<uint32_t>(1))
            .AddAttribute("FixedChunkBytes",
                          "Nominal chunk size in FIXED_CHUNK mode.",
                          UintegerValue(256 * 1024),
                          MakeUintegerAccessor(&UbNexusLocalPacer::m_fixedChunkBytes),
                          MakeUintegerChecker<uint32_t>(1))
            .AddAttribute("HpDeficitDeadZoneRatio",
                          "Bypass when the HP deficit is below this fraction of link rate.",
                          DoubleValue(0),
                          MakeDoubleAccessor(&UbNexusLocalPacer::m_hpDeficitDeadZoneRatio),
                          MakeDoubleChecker<double>(0, 1))
            .AddAttribute("ObservationWindow",
                          "Trailing time window for local submission rate telemetry.",
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UbNexusLocalPacer::m_observationWindow),
                          MakeTimeChecker(TimeStep(1)));
    return tid;
}

void
UbNexusLocalPacer::Init(uint32_t nodeId,
                       bool isCpuNode,
                       DataRate linkRate,
                       DispatchCallback dispatchChunkCb)
{
    NS_ABORT_MSG_IF(dispatchChunkCb.IsNull() || linkRate.GetBitRate() == 0,
                    "Local pacer requires a dispatcher and a nonzero link rate");
    NS_ABORT_MSG_IF(!m_dispatchChunk.IsNull(), "Local pacer is already initialized");
    m_nodeId = nodeId;
    m_isCpuNode = isCpuNode;
    m_linkRate = linkRate;
    m_dispatchChunk = dispatchChunkCb;
}

void
UbNexusLocalPacer::SetCompletionCallback(Callback<void, uint32_t> cb)
{
    m_complete = cb;
}

void
UbNexusLocalPacer::SetActivityCallback(Callback<void> cb)
{
    m_activity = cb;
}

void
UbNexusLocalPacer::SetRateCap(uint32_t destNodeId, DataRate capRate, DataRate linkRate)
{
    const uint64_t link =
        linkRate.GetBitRate() > 0 ? linkRate.GetBitRate() : m_linkRate.GetBitRate();
    const uint64_t cap = capRate.GetBitRate();
    const uint64_t deficit = cap > 0 && cap < link ? link - cap : 0;
    SetRateCap(destNodeId, capRate, DataRate(link), DataRate(deficit));
}

void
UbNexusLocalPacer::SetRateCap(uint32_t destNodeId,
                             DataRate capRate,
                             DataRate linkRate,
                             DataRate hpDeficit)
{
    auto& flow = m_flows[destNodeId];
    flow.linkRate = linkRate.GetBitRate() > 0 ? linkRate : m_linkRate;
    flow.hpDeficit = hpDeficit;
    const uint64_t link = flow.linkRate.GetBitRate();
    const uint64_t cap = capRate.GetBitRate();
    const bool bypass = cap == 0 || cap >= link || hpDeficit.GetBitRate() == 0 ||
                        hpDeficit.GetBitRate() < m_hpDeficitDeadZoneRatio * link;
    const DataRate effectiveCap = bypass ? DataRate(0) : capRate;
    if (effectiveCap == flow.capRate)
    {
        return;
    }

    Refill(flow, Simulator::Now());
    flow.capRate = effectiveCap;
    if (bypass)
    {
        flow.state = NexusYieldState::STATE0_BYPASS;
        flow.debtBits = 0;
    }
    else if (flow.state == NexusYieldState::STATE0_BYPASS)
    {
        flow.state = NexusYieldState::STATE1_INTER_TASK_PACE;
    }
    ScheduleRelease(destNodeId, flow);
}

void
UbNexusLocalPacer::ClearRateCap(uint32_t destNodeId)
{
    auto found = m_flows.find(destNodeId);
    if (found != m_flows.end())
    {
        SetRateCap(destNodeId, DataRate(0), found->second.linkRate);
    }
}

DataRate
UbNexusLocalPacer::GetRateCap(uint32_t destNodeId) const
{
    const auto it = m_flows.find(destNodeId);
    return it == m_flows.end() ? DataRate(0) : it->second.capRate;
}

NexusYieldState
UbNexusLocalPacer::GetCurrentState(uint32_t destNodeId) const
{
    auto found = m_flows.find(destNodeId);
    return found == m_flows.end() ? NexusYieldState::STATE0_BYPASS : found->second.state;
}

uint32_t
UbNexusLocalPacer::ComputeAdaptiveChunkBytes(DataRate linkRate) const
{
    NS_ABORT_MSG_IF(m_minChunkBytes > m_maxChunkBytes, "Adaptive chunk bounds are inverted");
    const long double bytesPerSecond = linkRate.GetBitRate() / 8.0L;
    const long double launchBytes = m_launchOverhead.GetSeconds() * bytesPerSecond;
    const long double budget = m_maxSplitOverheadRatio;
    if (budget == 0 && launchBytes > 0)
    {
        return 0;
    }

    const long double costFloor = budget > 0 ? std::ceil((1 - budget) / budget * launchBytes) : 0;
    const long double lower = std::max<long double>(m_minChunkBytes, costFloor);
    if (lower > m_maxChunkBytes)
    {
        return 0; // No chunk can satisfy both limits.
    }

    const long double slackBytes = std::floor(m_hpSlackBudget.GetSeconds() * bytesPerSecond);
    return static_cast<uint32_t>(
        std::clamp<long double>(slackBytes, lower, m_maxChunkBytes));
}

uint32_t
UbNexusLocalPacer::SelectChunkBytes(const PendingLdstTask& task, const Flow& flow) const
{
    if ((m_isCpuNode && !task.isGpuCopy) || m_splitMode == NO_SPLIT)
    {
        return task.totalSize;
    }
    if (m_splitMode == FIXED_CHUNK)
    {
        return std::min(task.totalSize, m_fixedChunkBytes);
    }

    const long double bytesPerSecond = flow.linkRate.GetBitRate() / 8.0L;
    const long double slackBytes = m_hpSlackBudget.GetSeconds() * bytesPerSecond;
    if (!m_enableAdaptiveSplit || task.totalSize <= m_maxChunkBytes || task.totalSize <= slackBytes)
    {
        return task.totalSize;
    }

    const uint32_t chunkBytes = ComputeAdaptiveChunkBytes(flow.linkRate);
    if (chunkBytes == 0 || chunkBytes >= task.totalSize)
    {
        return task.totalSize;
    }

    const uint32_t extraChunks = (task.totalSize - 1) / chunkBytes;
    const long double launchSeconds = extraChunks * m_launchOverhead.GetSeconds();
    const long double wireSeconds = task.totalSize / bytesPerSecond;
    const long double splitCost = launchSeconds / (launchSeconds + wireSeconds);
    const long double yield = flow.hpDeficit.GetBitRate() /
                              static_cast<long double>(flow.linkRate.GetBitRate());
    return yield > splitCost ? chunkBytes : task.totalSize;
}

bool
UbNexusLocalPacer::InterceptLdstTask(const PendingLdstTask& task)
{
    if (task.type != UbMemOperationType::STORE || task.totalSize == 0 ||
        task.src != m_nodeId || m_dispatchChunk.IsNull())
    {
        return false;
    }

    auto& flow = m_flows[task.dest];
    if (flow.capRate.GetBitRate() == 0)
    {
        ++flow.stateCounts[static_cast<size_t>(NexusYieldState::STATE0_BYPASS)];
        RecordInjection(flow, task.totalSize);
        if (!m_activity.IsNull())
        {
            m_activity();
        }
        return false;
    }

    const uint32_t chunkBytes = SelectChunkBytes(task, flow);
    const uint32_t chunks = 1 + (task.totalSize - 1) / chunkBytes;
    const bool split = chunks > 1;
    NS_ABORT_MSG_IF(
        split && task.address > std::numeric_limits<uint64_t>::max() - (task.totalSize - 1),
        "LDST split task address range overflows");
    NS_ABORT_MSG_IF(!m_progress.emplace(task.taskId, TaskProgress{chunks}).second,
                    "Duplicate active local pacer task ID");
    flow.state = split ? NexusYieldState::STATE2_ADAPTIVE_SPLIT
                       : NexusYieldState::STATE1_INTER_TASK_PACE;
    ++flow.stateCounts[static_cast<size_t>(flow.state)];
    flow.pending.push_back({task, chunkBytes, split ? m_launchOverhead : Seconds(0)});
    flow.pending.back().task.remainingSize = task.totalSize;
    if (!flow.releaseEvent.IsPending())
    {
        ScheduleRelease(task.dest, flow);
    }
    return true;
}

void
UbNexusLocalPacer::Refill(Flow& flow, Time now)
{
    const long double elapsed = (now - flow.lastRefill).GetSeconds();
    flow.debtBits = std::max(0.0L, flow.debtBits - elapsed * flow.capRate.GetBitRate());
    flow.lastRefill = now;
}

void
UbNexusLocalPacer::ScheduleRelease(uint32_t dest, Flow& flow)
{
    if (flow.releaseEvent.IsPending())
    {
        Simulator::Remove(flow.releaseEvent);
    }
    if (flow.pending.empty())
    {
        return;
    }

    const Time now = Simulator::Now();
    Refill(flow, now);
    Time delay = Seconds(0);
    if (flow.capRate.GetBitRate() > 0 && flow.debtBits > 0)
    {
        const Time refillTime =
            Seconds(static_cast<double>(flow.debtBits / flow.capRate.GetBitRate()));
        delay = std::max(TimeStep(1), refillTime);
    }
    const auto& queued = flow.pending.front();
    if (queued.task.remainingSize < queued.task.totalSize)
    {
        delay = std::max(delay, flow.lastRelease + queued.launchOverhead - now);
    }
    flow.releaseEvent = Simulator::Schedule(delay, &UbNexusLocalPacer::Release, this, dest);
}

void
UbNexusLocalPacer::Release(uint32_t dest)
{
    auto& flow = m_flows.at(dest);
    auto& queued = flow.pending.front();
    PendingLdstTask chunk = queued.task;
    const uint32_t offset = chunk.totalSize - chunk.remainingSize;
    const uint32_t bytes = std::min(queued.chunkBytes, chunk.remainingSize);
    if (queued.chunkBytes < chunk.totalSize)
    {
        ++m_splitChunkCount;
        // LDST divides bytes evenly across the selected threads. A short tail must
        // not create zero-byte segments, which cannot receive an ACK.
        if (chunk.threadIds.size() > bytes)
        {
            chunk.threadIds.resize(bytes);
        }
        if (offset > 0)
        {
            m_totalLaunchOverhead += queued.launchOverhead;
            flow.totalLaunchOverhead += queued.launchOverhead;
        }
    }
    chunk.address += offset;
    queued.task.remainingSize -= bytes;
    if (queued.task.remainingSize == 0)
    {
        flow.pending.pop_front();
    }

    ++m_progress.at(chunk.taskId).inFlightChunks;
    flow.lastRelease = Simulator::Now();
    flow.lastRefill = flow.lastRelease;
    // The token bucket has one launch's worth of credit and never banks idle time.
    flow.debtBits = flow.capRate.GetBitRate() > 0 ? 8.0L * bytes : 0;
    ScheduleRelease(dest, flow);
    RecordInjection(flow, bytes);
    m_dispatchChunk(chunk, bytes);
    if (!m_activity.IsNull())
    {
        m_activity();
    }
}

void
UbNexusLocalPacer::OnChunkCompleted(uint32_t taskId)
{
    auto it = m_progress.find(taskId);
    if (it == m_progress.end() || it->second.inFlightChunks == 0)
    {
        return;
    }
    --it->second.inFlightChunks;
    if (--it->second.remainingChunks == 0)
    {
        m_progress.erase(it);
        if (!m_complete.IsNull())
        {
            m_complete(taskId);
        }
    }
}

bool
UbNexusLocalPacer::HasPendingChunksForTask(uint32_t taskId) const
{
    return m_progress.contains(taskId);
}

bool
UbNexusLocalPacer::HasActiveWork() const
{
    return !m_progress.empty();
}

void
UbNexusLocalPacer::RecordInjection(Flow& flow, uint32_t bytes)
{
    const Time now = Simulator::Now();
    const Time cutoff = now - m_observationWindow;
    while (!flow.samples.empty() && flow.samples.front().at <= cutoff)
    {
        flow.samples.pop_front();
    }
    if (!flow.samples.empty() && flow.samples.back().at == now)
    {
        flow.samples.back().bytes += bytes;
    }
    else
    {
        flow.samples.push_back({now, bytes});
    }
}

UbNexusLocalPacer::FlowStats
UbNexusLocalPacer::GetFlowStats(uint32_t destNodeId) const
{
    auto found = m_flows.find(destNodeId);
    if (found == m_flows.end())
    {
        return {};
    }

    const auto& flow = found->second;
    const Time cutoff = Simulator::Now() - m_observationWindow;
    uint64_t bytes = 0;
    for (auto it = flow.samples.rbegin(); it != flow.samples.rend() && it->at > cutoff; ++it)
    {
        bytes += it->bytes;
    }
    return {8.0 * bytes / m_observationWindow.GetSeconds(),
            flow.totalLaunchOverhead,
            flow.stateCounts};
}

uint64_t
UbNexusLocalPacer::GetSplitChunkCount() const
{
    return m_splitChunkCount;
}

Time
UbNexusLocalPacer::GetTotalLaunchOverhead() const
{
    return m_totalLaunchOverhead;
}

void
UbNexusLocalPacer::DoDispose()
{
    for (auto& [dest, flow] : m_flows)
    {
        if (flow.releaseEvent.IsPending())
        {
            Simulator::Remove(flow.releaseEvent);
        }
    }
    m_flows.clear();
    m_progress.clear();
    m_dispatchChunk.Nullify();
    m_complete.Nullify();
    m_activity.Nullify();
    Object::DoDispose();
}

} // namespace ns3
