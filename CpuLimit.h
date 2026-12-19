#pragma once
// CpuLimit - keeps every WARP process on ONE logical processor.
//
// WARP's main process calls Apply() first thing in wWinMain, before any thread exists. Child
// processes inherit the process affinity mask, and every worker is additionally created inside a
// job object whose affinity limit is the same single processor, so the whole application (main
// process + content and inference workers) can never execute on more than one CPU at a time.
//
// Selection (auto): among the processors this process may use (its primary processor group and
// current affinity mask), the most energy-efficient class (lowest EfficiencyClass - an E-core on
// hybrid CPUs), preferring unparked processors, then the highest index (CPU 0 services the most
// interrupts). A configured index (setting CpuCore >= 0) wins when it is usable.
//
// Balancing (auto only): a pinned process at low priority cannot use another processor when other
// programs keep its own one busy - it simply waits, even with every other processor idle. The
// balancer samples per-processor load every 2 seconds; when other work has kept WARP's processor
// mostly busy for two samples in a row and another allowed processor is clearly idle, WARP's worker
// jobs and then the main process move there (at most once every 10 seconds). WARP still runs on one
// processor at a time: each move changes a one-bit mask, workers first.

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace CpuLimit
{
    struct LogicalCpu
    {
        WORD group = 0;
        BYTE number = 0;            // processor number within its group (affinity bit)
        BYTE efficiencyClass = 0;   // higher = faster / less efficient
        bool parked = false;
    };

    struct Selection
    {
        bool ok = false;
        WORD group = 0;
        BYTE number = 0;
        DWORD_PTR mask = 0;
        BYTE efficiencyClass = 0;
        bool heterogeneous = false; // more than one efficiency class among the candidates
        const char* reason = "none";// configured | auto | auto-efficient | fallback
    };

    // Pure selection logic (unit tested). `allowed` is the process affinity mask within `group`.
    Selection Choose(const std::vector<LogicalCpu>& cpus, WORD group, DWORD_PTR allowed, int configuredIndex);

    // Logical processors reported by GetSystemCpuSetInformation (empty on failure).
    std::vector<LogicalCpu> Enumerate();

    struct State
    {
        bool applied = false;
        DWORD_PTR mask = 0;
        int index = -1;             // processor number within the group
        WORD group = 0;
        BYTE efficiencyClass = 0;
        bool heterogeneous = false;
        int systemProcessors = 0;   // logical processors in the system
        std::string reason;
        DWORD error = 0;            // GetLastError() when SetProcessAffinityMask failed
    };

    // Pins the calling process to one logical processor (configuredIndex < 0 = auto).
    State Apply(int configuredIndex);
    // Pins the calling process to `mask` (workers receive the parent's mask). Rejects masks with
    // more than one bit set.
    State ApplyMask(DWORD_PTR mask);
    // What Apply/ApplyMask established in this process (and where the balancer moved it since).
    State Current();
    // Puts this process back on its current processor if something else changed the affinity.
    bool Reassert();
    // Tests: restores a previously saved state (and its affinity when it was applied).
    void Restore(const State& saved);
    // Re-reads the live process affinity: true when exactly one processor is allowed.
    bool Verify(DWORD_PTR* liveMask = nullptr);

    int BitCount(DWORD_PTR mask);

    // ---- balancing ----
    // Busy share (0..1) of each processor between two samples of (idle, total) times; pure.
    std::vector<double> BusyShares(const std::vector<std::pair<uint64_t, uint64_t>>& before,
                                   const std::vector<std::pair<uint64_t, uint64_t>>& after);
    // Where WARP should run next (pure, unit tested). `busy`: busy share per processor including WARP;
    // `allowed`: candidates; `current`: WARP's processor; `warpShare`: the share of one processor WARP itself
    // used. Returns `current` unless other work kept it mostly busy (>= 0.5 of it) and an allowed processor
    // is clearly idler (busy <= 0.3 and at least 0.25 less busy than that other work); ties prefer
    // `preferredClass` (efficiency class per processor, may be empty), then the highest index.
    int PickProcessor(const std::vector<double>& busy, DWORD_PTR allowed, int current, double warpShare,
                      const std::vector<BYTE>& efficiencyClass = std::vector<BYTE>(), int preferredClass = -1);

    // Moves this process and every tracked job to one processor of the process group (one-bit mask).
    bool MoveTo(int index);
    // Worker job objects that follow the moves (WorkerIpc registers them while they live).
    void TrackJob(HANDLE job);
    void UntrackJob(HANDLE job);
    // Starts / stops the balancer thread (only when Apply chose automatically and the system has a single
    // processor group). Safe to call more than once.
    void StartBalancer();
    void StopBalancer();
    struct BalancerStats
    {
        bool running = false;
        int moves = 0;
        int64_t lastMoveMs = 0;     // UTC ms of the last move (0 = none)
        double othersBusy = 0;      // other programs' share of WARP's processor in the last sample
    };
    BalancerStats GetBalancerStats();
    // Reads HKCU\Software\WARP\CpuCore (REG_DWORD, -1/absent = auto) without loading Settings, so
    // wWinMain can pin the process before anything else runs. Policy (HKLM) wins.
    int ConfiguredIndexFromRegistry();
}
