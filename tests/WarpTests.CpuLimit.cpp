// CpuLimit: which logical processor WARP pins itself to, that the pin really holds a busy process to one
// processor at a time, and how the balancer moves WARP (and its workers, together) off a processor other
// programs keep busy.
#include "WarpTests.h"
#include "CpuLimit.h"
#include "Json.h"
#include "WorkerIpc.h"

namespace
{
    CpuLimit::LogicalCpu Cpu(BYTE number, BYTE efficiencyClass, bool parked = false, WORD group = 0)
    {
        CpuLimit::LogicalCpu c;
        c.group = group;
        c.number = number;
        c.efficiencyClass = efficiencyClass;
        c.parked = parked;
        return c;
    }
}

TEST(CpuLimit, HomogeneousCpuPicksTheHighestProcessor)
{
    std::vector<CpuLimit::LogicalCpu> cpus;
    for (BYTE i = 0; i < 12; ++i) cpus.push_back(Cpu(i, 0));
    const CpuLimit::Selection s = CpuLimit::Choose(cpus, 0, 0xFFF, -1);
    REQUIRE(s.ok);
    CHECK_EQ((int)s.number, 11);                 // CPU 0 services the most interrupts
    CHECK_EQ(s.mask, (DWORD_PTR)0x800);
    CHECK(!s.heterogeneous);
    CHECK_EQ(std::string(s.reason), std::string("auto"));
}

TEST(CpuLimit, HybridCpuPrefersTheMostEfficientUnparkedCore)
{
    // P-cores 0-7 (class 1), E-cores 8-15 (class 0); E-core 15 is parked.
    std::vector<CpuLimit::LogicalCpu> cpus;
    for (BYTE i = 0; i < 8; ++i) cpus.push_back(Cpu(i, 1));
    for (BYTE i = 8; i < 16; ++i) cpus.push_back(Cpu(i, 0, i == 15));
    const CpuLimit::Selection s = CpuLimit::Choose(cpus, 0, 0xFFFF, -1);
    REQUIRE(s.ok);
    CHECK_EQ((int)s.number, 14);
    CHECK_EQ((int)s.efficiencyClass, 0);
    CHECK(s.heterogeneous);
    CHECK_EQ(std::string(s.reason), std::string("auto-efficient"));
    // All efficient cores parked: still an efficient core (parking is transient), the highest one.
    for (auto& c : cpus) if (c.efficiencyClass == 0) c.parked = true;
    CHECK_EQ((int)CpuLimit::Choose(cpus, 0, 0xFFFF, -1).number, 15);
}

TEST(CpuLimit, RespectsTheProcessAffinityAndTheConfiguredCore)
{
    std::vector<CpuLimit::LogicalCpu> cpus;
    for (BYTE i = 0; i < 8; ++i) cpus.push_back(Cpu(i, 0));
    // Only CPUs 1-3 allowed (e.g. a parent job restricted us).
    CpuLimit::Selection s = CpuLimit::Choose(cpus, 0, 0x0E, -1);
    REQUIRE(s.ok);
    CHECK_EQ((int)s.number, 3);
    // A configured, allowed core wins.
    s = CpuLimit::Choose(cpus, 0, 0xFF, 2);
    CHECK_EQ((int)s.number, 2);
    CHECK_EQ(std::string(s.reason), std::string("configured"));
    // A configured core outside the affinity is ignored.
    s = CpuLimit::Choose(cpus, 0, 0x0E, 6);
    CHECK_EQ((int)s.number, 3);
    // Processors of another group are not candidates.
    std::vector<CpuLimit::LogicalCpu> twoGroups = { Cpu(0, 0, false, 1), Cpu(1, 0, false, 1), Cpu(5, 0, false, 0) };
    s = CpuLimit::Choose(twoGroups, 0, 0xFF, -1);
    CHECK_EQ((int)s.number, 5);
    // Nothing allowed: no selection.
    CHECK(!CpuLimit::Choose(cpus, 0, 0, -1).ok);
}

TEST(CpuLimit, WithoutCpuSetInformationUsesTheAffinityMask)
{
    const std::vector<CpuLimit::LogicalCpu> none;
    CpuLimit::Selection s = CpuLimit::Choose(none, 0, 0x3C, -1);
    REQUIRE(s.ok);
    CHECK_EQ((int)s.number, 5);
    CHECK_EQ(std::string(s.reason), std::string("fallback"));
    s = CpuLimit::Choose(none, 0, 0x3C, 3);
    CHECK_EQ((int)s.number, 3);
    CHECK_EQ(std::string(s.reason), std::string("configured"));
}

TEST(CpuLimit, BitCountAndRealTopology)
{
    CHECK_EQ(CpuLimit::BitCount(0), 0);
    CHECK_EQ(CpuLimit::BitCount(0x800), 1);
    CHECK_EQ(CpuLimit::BitCount(0xF0F0), 8);
    const auto cpus = CpuLimit::Enumerate();
    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    // CPU sets describe every logical processor of the system.
    CHECK(cpus.empty() || cpus.size() >= (size_t)si.dwNumberOfProcessors);
    DWORD_PTR proc = 0, sys = 0;
    REQUIRE(GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys));
    const CpuLimit::Selection s = CpuLimit::Choose(cpus, 0, proc, -1);
    REQUIRE(s.ok);
    CHECK(proc & s.mask);
    CHECK_EQ(CpuLimit::BitCount(s.mask), 1);
}

TEST(CpuLimit, ApplyMaskRejectsMoreThanOneProcessor)
{
    const CpuLimit::State bad = CpuLimit::ApplyMask(0x3);
    CHECK(!bad.applied);
}

TEST(CpuLimit, PinnedProcessRunsOnOneProcessorAtATime)
{
    // The whole-process guarantee, measured: a child pinned by the same code path WARP uses at startup
    // runs six busy threads; it may never accumulate more CPU time than wall-clock time.
    WorkerIpc::WorkerProcess w;
    WorkerIpc::LaunchOptions o;
    o.exePath = wt::ThisExe();
    o.mode = L"--test-worker";
    o.sandbox = false;                              // the limit must hold without the sandbox too
    o.priorityClass = NORMAL_PRIORITY_CLASS;        // this test is about affinity; don't let background work starve it
    DWORD_PTR proc = 0, sys = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
    const CpuLimit::Selection pick = CpuLimit::Choose(CpuLimit::Enumerate(), 0, proc, -1);
    REQUIRE(pick.ok);
    o.affinity = pick.mask;
    std::string err;
    REQUIRE(w.Start(o, err));
    WorkerIpc::Frame req, resp;
    req.header = "{\"op\":\"spin\",\"ms\":2000,\"threads\":6}";
    REQUIRE(w.Call(req, resp, 30000) == WorkerIpc::WorkerProcess::Result::Ok);
    const WarpJson::ParseResult pr = WarpJson::Parse(resp.header);
    REQUIRE(pr.ok);
    const double wall = (double)pr.value.get("wall_ms").asInt64(0), cpu = (double)pr.value.get("cpu_ms").asInt64(0);
    std::printf("    pinned to CPU %d: %.0f ms CPU in %.0f ms wall, %lld processor(s) seen\n", (int)pick.number, cpu, wall,
                (long long)pr.value.get("processors_seen").asInt64(0));
    CHECK(cpu <= wall * 1.10 + 50);
    // It did run. Its share of the processor depends on whatever else Windows schedules there (efficiency
    // cores also carry background work), so only a floor that proves the threads ran is asserted.
    CHECK(cpu >= 100);
    CHECK_EQ(pr.value.get("processors_seen").asInt64(0), (int64_t)1);
}

TEST(CpuLimit, BusySharesComeFromIdleAndTotalTimes)
{
    const std::vector<std::pair<uint64_t, uint64_t>> before = { { 0, 0 }, { 0, 0 }, { 0, 0 }, { 500, 1000 } };
    const std::vector<std::pair<uint64_t, uint64_t>> after = { { 100, 1000 }, { 900, 1000 }, { 1000, 1000 }, { 400, 1000 } };
    const std::vector<double> busy = CpuLimit::BusyShares(before, after);
    REQUIRE(busy.size() == 4);
    CHECK_NEAR(busy[0], 0.9, 1e-9);
    CHECK_NEAR(busy[1], 0.1, 1e-9);
    CHECK_NEAR(busy[2], 0.0, 1e-9);
    CHECK_NEAR(busy[3], 0.0, 1e-9);                 // counters that did not advance (a parked processor): idle, never negative
    CHECK(CpuLimit::BusyShares(before, {}).empty());
}

TEST(CpuLimit, MovesOnlyWhenOthersKeepItsProcessorBusyAndAnotherIsClearlyIdle)
{
    const DWORD_PTR all = 0xF;
    // Other programs keep processor 0 busy (90%) while 2 idles: move there.
    CHECK_EQ(CpuLimit::PickProcessor({ 0.95, 0.10, 0.05, 0.60 }, all, 0, 0.05), 2);
    // Others use less than half of it: stay.
    CHECK_EQ(CpuLimit::PickProcessor({ 0.40, 0.10, 0.05, 0.60 }, all, 0, 0.05), 0);
    // The load is WARP's own work: moving would not help.
    CHECK_EQ(CpuLimit::PickProcessor({ 0.95, 0.10, 0.05, 0.60 }, all, 0, 0.60), 0);
    // Nothing clearly idler: stay.
    CHECK_EQ(CpuLimit::PickProcessor({ 0.95, 0.40, 0.35, 0.60 }, all, 0, 0.05), 0);
    // Only processors WARP may use: 3 is the only other one and it is busy.
    CHECK_EQ(CpuLimit::PickProcessor({ 0.95, 0.10, 0.05, 0.60 }, 0x9, 0, 0.05), 0);
    // About as idle: the efficient class first, then the higher index.
    CHECK_EQ(CpuLimit::PickProcessor({ 0.90, 0.05, 0.06, 0.07 }, all, 0, 0.0, { 2, 1, 2, 2 }, 1), 1);
    CHECK_EQ(CpuLimit::PickProcessor({ 0.90, 0.05, 0.06, 0.07 }, all, 0, 0.0), 3);
    // Bad input never moves.
    CHECK_EQ(CpuLimit::PickProcessor({}, all, 0, 0.0), 0);
    CHECK_EQ(CpuLimit::PickProcessor({ 0.9, 0.0 }, all, 5, 0.0), 5);
}

TEST(CpuLimit, AMoveTakesTheTrackedWorkersAlong)
{
    DWORD_PTR proc = 0, sys = 0;
    REQUIRE(GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys));
    int a = -1, b = -1;
    for (int i = 0; i < (int)(sizeof(DWORD_PTR) * 8) && b < 0; ++i)
        if (proc & ((DWORD_PTR)1 << i)) { if (a < 0) a = i; else b = i; }
    if (b < 0) wt::Skip("needs two processors");
    const CpuLimit::State saved = CpuLimit::Current();
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    REQUIRE(job != nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_AFFINITY;
    li.BasicLimitInformation.Affinity = (DWORD_PTR)1 << a;
    REQUIRE(SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li)));
    CpuLimit::TrackJob(job);
    const bool moved = CpuLimit::MoveTo(b);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION now = {};
    QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &now, sizeof(now), nullptr);
    DWORD_PTR live = 0, sys2 = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &live, &sys2);
    const CpuLimit::State after = CpuLimit::Current();
    // Put everything back before checking: the rest of the run uses every processor.
    CpuLimit::UntrackJob(job);
    CloseHandle(job);
    SetProcessAffinityMask(GetCurrentProcess(), proc);
    CpuLimit::Restore(saved);
    CHECK(moved);
    CHECK_EQ(now.BasicLimitInformation.Affinity, (DWORD_PTR)1 << b);   // the worker job moved first...
    CHECK_EQ(live, (DWORD_PTR)1 << b);                                   // ...then this process: one processor for both
    CHECK_EQ(after.index, b);
    CHECK_EQ(after.mask, (DWORD_PTR)1 << b);
    for (const CpuLimit::LogicalCpu& c : CpuLimit::Enumerate())
        if (c.group == 0 && c.number == b) CHECK_EQ((int)after.efficiencyClass, (int)c.efficiencyClass);
    CHECK(!CpuLimit::MoveTo(-1));
    CHECK(!CpuLimit::MoveTo(64));
}
