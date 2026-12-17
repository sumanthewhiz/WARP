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
    // What Apply/ApplyMask established in this process.
    State Current();
    // Re-reads the live process affinity: true when exactly one processor is allowed.
    bool Verify(DWORD_PTR* liveMask = nullptr);

    int BitCount(DWORD_PTR mask);
    // Reads HKCU\Software\WARP\CpuCore (REG_DWORD, -1/absent = auto) without loading Settings, so
    // wWinMain can pin the process before anything else runs. Policy (HKLM) wins.
    int ConfiguredIndexFromRegistry();
}
