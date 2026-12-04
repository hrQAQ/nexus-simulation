// SPDX-License-Identifier: GPL-2.0-only

#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/enum.h"
#include "ns3/simulator.h"
#include "ns3/test.h"
#include "ns3/ub-nexus-local-pacer.h"
#include "ns3/uinteger.h"

namespace ns3
{
namespace
{

using Pacer = UbNexusLocalPacer;
using State = NexusYieldState;

constexpr uint32_t SOURCE = 2;
constexpr uint32_t DEST = 7;

// Gen4 effective link rate in the N4 numerical example: 25 GB/s.
const DataRate LINK("200Gbps");

class LocalPacerTest : public TestCase
{
  protected:
    explicit LocalPacerTest(const std::string& name)
        : TestCase(name)
    {
    }

    struct Dispatch
    {
        Pacer::PendingLdstTask task;
        uint32_t bytes;
        Time at;
    };

    Ptr<Pacer> NewPacer(bool cpu = false)
    {
        auto pacer = CreateObject<Pacer>();
        pacer->Init(SOURCE, cpu, LINK, MakeCallback(&LocalPacerTest::DispatchChunk, this));
        pacer->SetCompletionCallback(MakeCallback(&LocalPacerTest::CompleteTask, this));
        return pacer;
    }

    Pacer::PendingLdstTask Task(uint32_t id, uint32_t bytes)
    {
        Pacer::PendingLdstTask task;
        task.src = SOURCE;
        task.dest = DEST;
        task.totalSize = bytes;
        task.remainingSize = bytes;
        task.taskId = id;
        task.threadIds = {1, 3};
        task.address = 0x1000;
        task.priority = 4;
        task.srcPortId = 5;
        task.hasSrcPortId = true;
        task.dstPortId = 9;
        task.hasDstPortId = true;
        return task;
    }

    void CheckState(Ptr<Pacer> pacer, State state)
    {
        NS_TEST_ASSERT_MSG_EQ(static_cast<unsigned>(pacer->GetCurrentState(DEST)),
                              static_cast<unsigned>(state),
                              "Unexpected pacing state");
    }

    void DispatchChunk(const Pacer::PendingLdstTask& task, uint32_t bytes)
    {
        m_dispatched.push_back({task, bytes, Simulator::Now()});
    }

    void CompleteTask(uint32_t id)
    {
        m_completed.push_back(id);
    }

    void DoTeardown() override
    {
        Simulator::Destroy();
    }

    std::vector<Dispatch> m_dispatched;
    std::vector<uint32_t> m_completed;
};

class BypassTest : public LocalPacerTest
{
  public:
    BypassTest()
        : LocalPacerTest("State 0 leaves the original STORE on the immediate LDST path")
    {
    }

    void DoRun() override
    {
        auto pacer = NewPacer();
        pacer->SetAttribute("HpDeficitDeadZoneRatio", DoubleValue(0.02));
        const uint32_t bytes = 10'000'000;

        const auto submit = [&](uint32_t id) {
            auto task = Task(id, bytes);
            if (!pacer->InterceptLdstTask(task))
            {
                // Mirrors the LDST call-site contract for a bypassed request.
                DispatchChunk(task, task.totalSize);
            }
        };
        pacer->SetRateCap(DEST, DataRate(0), LINK);
        submit(1);
        pacer->SetRateCap(DEST, LINK, LINK);
        submit(2);
        pacer->SetRateCap(DEST, DataRate("100Gbps"), LINK, DataRate("1Gbps"));
        submit(3);

        CheckState(pacer, State::STATE0_BYPASS);
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.size(), 3, "Every bypass should release synchronously");
        for (const auto& dispatch : m_dispatched)
        {
            NS_TEST_ASSERT_MSG_EQ(dispatch.bytes, bytes, "STORE must remain whole");
            NS_TEST_ASSERT_MSG_EQ(dispatch.at, Seconds(0), "Bypass must add no delay");
        }
        const auto stats = pacer->GetFlowStats(DEST);
        NS_TEST_ASSERT_MSG_EQ(stats.stateCounts[0], 3, "Count each bypass once");
        NS_TEST_ASSERT_MSG_EQ(stats.totalLaunchOverhead, Seconds(0), "Bypass must add no launch");
        NS_TEST_ASSERT_MSG_EQ(pacer->GetSplitChunkCount(), 0, "Bypass must add no chunks");
        NS_TEST_ASSERT_MSG_EQ(pacer->HasActiveWork(), false, "Bypass is owned by LDST");
        const double expectedBps = 8.0 * 3 * bytes / 50e-6;
        NS_TEST_ASSERT_MSG_EQ_TOL(stats.localRateBps / expectedBps, 1.0, 1e-9,
                                  "Include bypass bytes in the local injection window");
        NS_TEST_ASSERT_MSG_EQ(pacer->GetFlowStats(DEST + 1).localRateBps, 0,
                              "One destination must not contaminate another");
        Simulator::Schedule(MicroSeconds(50), [this, pacer]() {
            NS_TEST_ASSERT_MSG_EQ(pacer->GetFlowStats(DEST).localRateBps, 0,
                                  "Samples expire at the trailing window boundary");
        });
        Simulator::Run();
    }
};

class InterTaskTest : public LocalPacerTest
{
  public:
    InterTaskTest()
        : LocalPacerTest("State 1 paces whole tasks at the configured cap")
    {
    }

    void DoRun() override
    {
        auto pacer = NewPacer();
        const DataRate cap("20Gbps");
        const uint32_t bytes = 100'000;
        const uint32_t count = 250;
        pacer->SetRateCap(DEST, cap, LINK);
        for (uint32_t id = 0; id < count; ++id)
        {
            NS_TEST_ASSERT_MSG_EQ(pacer->InterceptLdstTask(Task(id, bytes)), true,
                                  "State 1 should own task scheduling");
        }

        CheckState(pacer, State::STATE1_INTER_TASK_PACE);
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.size(), count, "Every task should be released once");
        for (uint32_t id = 0; id < count; ++id)
        {
            NS_TEST_ASSERT_MSG_EQ(m_dispatched.at(id).task.taskId, id, "Keep per-flow FIFO order");
            NS_TEST_ASSERT_MSG_EQ(m_dispatched.at(id).bytes, bytes, "Task must be whole");
            pacer->OnChunkCompleted(id);
        }
        const double elapsed = (m_dispatched.back().at - m_dispatched.front().at).GetSeconds();
        const double observed = 8.0 * bytes * (count - 1) / elapsed;
        NS_TEST_ASSERT_MSG_EQ_TOL(observed / cap.GetBitRate(), 1.0, 0.0199,
                                  "Steady-state pacing rate must be within 2% of the cap");
        NS_TEST_ASSERT_MSG_EQ(pacer->GetFlowStats(DEST).stateCounts[1], count,
                              "Count State 1 tasks");
        NS_TEST_ASSERT_MSG_EQ(pacer->GetSplitChunkCount(), 0, "State 1 must never split");
        NS_TEST_ASSERT_MSG_EQ(pacer->GetTotalLaunchOverhead(), Seconds(0), "No extra launches");
        NS_TEST_ASSERT_MSG_EQ(m_completed.size(), count, "Preserve unsplit task completion");
        NS_TEST_ASSERT_MSG_EQ(pacer->HasActiveWork(), false, "All tasks have completed");
    }
};

class SplitAndCompletionTest : public LocalPacerTest
{
  public:
    SplitAndCompletionTest()
        : LocalPacerTest("Adaptive split uses the analytic floor and completes once after all ACKs")
    {
    }

    void DoRun() override
    {
        auto pacer = NewPacer();
        pacer->SetAttribute("MaxSplitOverheadRatio", DoubleValue(0.1));
        const uint32_t chunk = 1'350'000;
        NS_TEST_ASSERT_MSG_EQ(pacer->ComputeAdaptiveChunkBytes(LINK), chunk,
                              "At 25 GB/s, 6 us and 10%, the floor is 1.35 MB");
        pacer->SetAttribute("HpSlackBudget", TimeValue(MicroSeconds(300)));
        NS_TEST_ASSERT_MSG_EQ(pacer->ComputeAdaptiveChunkBytes(LINK), 4 * 1024 * 1024,
                              "Nominal chunk size is bounded by MaxChunkBytes");
        pacer->SetAttribute("HpSlackBudget", TimeValue(MicroSeconds(15)));

        pacer->SetRateCap(DEST, DataRate("100Gbps"), LINK);
        const auto task = Task(42, 4 * chunk + 1);
        NS_TEST_ASSERT_MSG_EQ(pacer->InterceptLdstTask(task), true, "Pacer should own the copy");
        CheckState(pacer, State::STATE2_ADAPTIVE_SPLIT);

        // Allow the first chunk to finish while the remaining chunks are queued.
        Simulator::Schedule(MicroSeconds(1), [this, pacer]() {
            pacer->OnChunkCompleted(42);
            NS_TEST_ASSERT_MSG_EQ(m_completed.empty(), true, "Queued chunks still need ACKs");
            NS_TEST_ASSERT_MSG_EQ(pacer->HasPendingChunksForTask(42), true, "Task stays active");
        });
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.size(), 5, "Expect four full chunks and a tail");
        for (uint32_t i = 0; i < 5; ++i)
        {
            const auto& dispatch = m_dispatched.at(i);
            NS_TEST_ASSERT_MSG_EQ(dispatch.bytes, (i < 4 ? chunk : 1),
                                  "Exact chunk and tail sizes");
            NS_TEST_ASSERT_MSG_EQ(dispatch.at, MicroSeconds(i * 108), "Apply per-chunk cap");
            NS_TEST_ASSERT_MSG_EQ(dispatch.task.taskId, task.taskId, "Keep original task identity");
            NS_TEST_ASSERT_MSG_EQ(dispatch.task.address, task.address + i * chunk,
                                  "Advance address by released bytes");
            NS_TEST_ASSERT_MSG_EQ(dispatch.task.srcPortId, task.srcPortId, "Keep source port");
            NS_TEST_ASSERT_MSG_EQ(dispatch.task.dstPortId, task.dstPortId, "Keep destination port");
            NS_TEST_ASSERT_MSG_EQ(dispatch.task.threadIds.size(), (i < 4 ? 2 : 1),
                                  "Avoid a zero-byte LDST segment on the tail");
        }
        NS_TEST_ASSERT_MSG_EQ(pacer->GetSplitChunkCount(), 5, "Count released split chunks");
        NS_TEST_ASSERT_MSG_EQ(pacer->GetTotalLaunchOverhead(), MicroSeconds(4 * 6),
                              "Charge precisely 6 us for each additional launch");
        NS_TEST_ASSERT_MSG_EQ(pacer->GetFlowStats(DEST).totalLaunchOverhead, MicroSeconds(24),
                              "Expose launch cost by source and destination");

        for (uint32_t completion = 0; completion < 3; ++completion)
        {
            pacer->OnChunkCompleted(task.taskId);
            NS_TEST_ASSERT_MSG_EQ(m_completed.empty(), true,
                                  "Never finish while one chunk is owed");
        }
        pacer->OnChunkCompleted(task.taskId);
        pacer->OnChunkCompleted(task.taskId);
        NS_TEST_ASSERT_MSG_EQ(m_completed.size(), 1,
                              "Finish exactly once, even after a late report");
        NS_TEST_ASSERT_MSG_EQ(m_completed.at(0), task.taskId, "Finish the original task ID");
        NS_TEST_ASSERT_MSG_EQ(pacer->HasActiveWork(), false, "No work remains");
    }
};

class SplitAblationTest : public LocalPacerTest
{
  public:
    SplitAblationTest()
        : LocalPacerTest("Small deficits avoid blind splitting and split modes are selectable")
    {
    }

    void DoRun() override
    {
        const auto task = Task(10, 8 * 1024 * 1024);
        auto adaptive = NewPacer();
        adaptive->SetRateCap(DEST, DataRate("98Gbps"), LINK, DataRate("2Gbps"));
        NS_TEST_ASSERT_MSG_EQ(adaptive->InterceptLdstTask(task), true, "Small deficit still paces");
        CheckState(adaptive, State::STATE1_INTER_TASK_PACE);

        auto fixed = NewPacer();
        fixed->SetAttribute("SplitMode", EnumValue(Pacer::FIXED_CHUNK));
        fixed->SetRateCap(DEST, DataRate("98Gbps"), LINK, DataRate("2Gbps"));
        NS_TEST_ASSERT_MSG_EQ(fixed->InterceptLdstTask(task), true, "Fixed mode accepts copy");
        CheckState(fixed, State::STATE2_ADAPTIVE_SPLIT);

        auto disabled = NewPacer();
        disabled->SetAttribute("EnableAdaptiveSplit", BooleanValue(false));
        disabled->SetRateCap(DEST, DataRate("100Gbps"), LINK);
        NS_TEST_ASSERT_MSG_EQ(disabled->InterceptLdstTask(task), true,
                              "Disabled split still paces");
        CheckState(disabled, State::STATE1_INTER_TASK_PACE);

        auto noSplit = NewPacer();
        noSplit->SetAttribute("SplitMode", EnumValue(Pacer::NO_SPLIT));
        noSplit->SetRateCap(DEST, DataRate("100Gbps"), LINK);
        NS_TEST_ASSERT_MSG_EQ(noSplit->InterceptLdstTask(task), true, "NO_SPLIT still paces");
        CheckState(noSplit, State::STATE1_INTER_TASK_PACE);

        auto cpu = NewPacer(true);
        cpu->SetRateCap(DEST, DataRate("100Gbps"), LINK);
        NS_TEST_ASSERT_MSG_EQ(cpu->InterceptLdstTask(task), true, "CPU STORE still paces");
        CheckState(cpu, State::STATE1_INTER_TASK_PACE);
        auto h2d = task;
        h2d.taskId = 11;
        h2d.isGpuCopy = true;
        NS_TEST_ASSERT_MSG_EQ(cpu->InterceptLdstTask(h2d), true, "Explicit H2D copy is eligible");
        CheckState(cpu, State::STATE2_ADAPTIVE_SPLIT);

        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(adaptive->GetTotalLaunchOverhead(), Seconds(0),
                              "Splitting cost outweighs a 1% yield");
        NS_TEST_ASSERT_MSG_EQ(fixed->GetSplitChunkCount(), 32, "Blind split uses 256 KiB chunks");
        NS_TEST_ASSERT_MSG_EQ(fixed->GetTotalLaunchOverhead(), MicroSeconds(31 * 6),
                              "Blind splitting incurs 186 us of modeled launch overhead");
        NS_TEST_ASSERT_MSG_EQ(disabled->GetSplitChunkCount(), 0,
                              "Bool ablation disables splitting");
        NS_TEST_ASSERT_MSG_EQ(noSplit->GetSplitChunkCount(), 0, "Enum ablation disables splitting");

        // At this rate the token bucket refills before each extra launch can finish.
        m_dispatched.clear();
        auto launchLimited = NewPacer();
        launchLimited->SetAttribute("SplitMode", EnumValue(Pacer::FIXED_CHUNK));
        launchLimited->SetAttribute("FixedChunkBytes", UintegerValue(1000));
        launchLimited->SetRateCap(DEST, DataRate("100Gbps"), LINK);
        NS_TEST_ASSERT_MSG_EQ(launchLimited->InterceptLdstTask(Task(99, 2500)), true,
                              "Fixed-size ablation should dispatch three chunks");
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.size(), 3, "Expected two full chunks and one tail");
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.at(1).at - m_dispatched.at(0).at, MicroSeconds(6),
                              "The second chunk waits for launch even when tokens are ready");
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.at(2).at - m_dispatched.at(1).at, MicroSeconds(6),
                              "The tail also pays one additional launch");
    }
};

class PacerLifecycleTest : public LocalPacerTest
{
  public:
    PacerLifecycleTest()
        : LocalPacerTest("Cap changes reschedule backlog and disposal cancels pending releases")
    {
    }

    void DoRun() override
    {
        auto pacer = NewPacer();
        pacer->SetRateCap(DEST, DataRate("8Gbps"), LINK);
        for (uint32_t id = 0; id < 4; ++id)
        {
            NS_TEST_ASSERT_MSG_EQ(pacer->InterceptLdstTask(Task(id, 100'000)), true, "Queue task");
        }
        Simulator::Schedule(MicroSeconds(20), [pacer]() {
            pacer->SetRateCap(DEST, DataRate("16Gbps"), LINK);
        });
        Simulator::Schedule(MicroSeconds(70), [pacer]() { pacer->ClearRateCap(DEST); });
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.size(), 4, "Clearing a cap drains the backlog");
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.at(0).at, Seconds(0), "Idle bucket can dispatch now");
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.at(1).at, MicroSeconds(60), "Rescale unsettled debt");
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.at(2).at, MicroSeconds(70), "Clear the old pacing debt");
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.at(3).at, MicroSeconds(70), "Clear the old pacing debt");
        CheckState(pacer, State::STATE0_BYPASS);

        auto stopped = NewPacer();
        stopped->SetRateCap(DEST, DataRate("8Gbps"), LINK);
        NS_TEST_ASSERT_MSG_EQ(stopped->InterceptLdstTask(Task(20, 100'000)), true, "Queue task");
        stopped->Dispose();
        Simulator::Run();
        NS_TEST_ASSERT_MSG_EQ(m_dispatched.size(), 4, "Disposal cancels further dispatch");
        NS_TEST_ASSERT_MSG_EQ(stopped->HasActiveWork(), false, "Disposal clears outstanding work");
    }
};

class LocalPacerTestSuite : public TestSuite
{
  public:
    LocalPacerTestSuite()
        : TestSuite("ub-nexus-local-pacer-test", Type::UNIT)
    {
        AddTestCase(new BypassTest, TestCase::Duration::QUICK);
        AddTestCase(new InterTaskTest, TestCase::Duration::QUICK);
        AddTestCase(new SplitAndCompletionTest, TestCase::Duration::QUICK);
        AddTestCase(new SplitAblationTest, TestCase::Duration::QUICK);
        AddTestCase(new PacerLifecycleTest, TestCase::Duration::QUICK);
    }
};

static LocalPacerTestSuite g_localPacerSuite;

} // namespace
} // namespace ns3
