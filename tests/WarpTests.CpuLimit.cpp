// CpuLimit: which logical processor WARP pins itself to, and that the pin really holds a busy
// process to one processor at a time.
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
