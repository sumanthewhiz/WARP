#include "framework.h"
#include "CpuLimit.h"
#include "Logger.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <thread>

namespace
{
    std::mutex g_mtx;
    CpuLimit::State g_state;
    std::set<HANDLE> g_jobs;                  // g_mtx
    std::thread g_balancer;
    HANDLE g_balancerStop = nullptr;
    CpuLimit::BalancerStats g_balancerStats;  // g_mtx
    DWORD_PTR g_allowed = 0;                  // processors WARP may move to (its affinity before pinning)

    // NtQuerySystemInformation(SystemProcessorPerformanceInformation): per-processor times of group 0.
    struct ProcessorTimes { LARGE_INTEGER idle, kernel, user, reserved1[2]; ULONG reserved2; };
    bool SampleProcessors(std::vector<std::pair<uint64_t, uint64_t>>& out)
    {
        using QueryFn = LONG(WINAPI*)(int, PVOID, ULONG, PULONG);
        static const QueryFn query = reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
        if (!query) return false;
        ProcessorTimes buf[64] = {};
        ULONG len = 0;
        if (query(8 /* SystemProcessorPerformanceInformation */, buf, sizeof(buf), &len) < 0) return false;
        out.clear();
        for (ULONG i = 0; i < len / sizeof(ProcessorTimes); ++i)
            out.emplace_back((uint64_t)buf[i].idle.QuadPart, (uint64_t)(buf[i].kernel.QuadPart + buf[i].user.QuadPart));
        return !out.empty();
    }

    uint64_t FileTimeValue(const FILETIME& f) { return ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime; }

    // CPU time used so far by this process and every tracked worker job (100 ns units).
    uint64_t WarpCpuTime()
    {
        uint64_t t = 0;
        FILETIME c, e, k, u;
        if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) t += FileTimeValue(k) + FileTimeValue(u);
        std::lock_guard<std::mutex> lock(g_mtx);
        for (HANDLE job : g_jobs)
        {
            JOBOBJECT_BASIC_ACCOUNTING_INFORMATION ai = {};
            if (QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &ai, sizeof(ai), nullptr))
                t += (uint64_t)ai.TotalUserTime.QuadPart + (uint64_t)ai.TotalKernelTime.QuadPart;
        }
        return t;
    }

    WORD ProcessGroup()
    {
        USHORT groups[4] = {};
        USHORT count = (USHORT)(sizeof(groups) / sizeof(groups[0]));
        if (GetProcessGroupAffinity(GetCurrentProcess(), &count, groups) && count > 0) return groups[0];
        GROUP_AFFINITY ga = {};
        if (GetThreadGroupAffinity(GetCurrentThread(), &ga)) return ga.Group;
        return 0;
    }

    int LowestSetBit(DWORD_PTR m)
    {
        for (int i = 0; i < (int)(sizeof(DWORD_PTR) * 8); ++i)
            if (m & ((DWORD_PTR)1 << i)) return i;
        return -1;
    }

    int HighestSetBit(DWORD_PTR m)
    {
        for (int i = (int)(sizeof(DWORD_PTR) * 8) - 1; i >= 0; --i)
            if (m & ((DWORD_PTR)1 << i)) return i;
        return -1;
    }

    // WARP is built only as a 64-bit process, so the native registry view is the 64-bit view.
    bool ReadDword(HKEY root, const wchar_t* sub, DWORD& out)
    {
        DWORD v = 0, cb = sizeof(v);
        if (RegGetValueW(root, sub, L"CpuCore", RRF_RT_REG_DWORD, nullptr, &v, &cb) != ERROR_SUCCESS) return false;
        out = v;
        return true;
    }
}

namespace CpuLimit
{
    int BitCount(DWORD_PTR mask)
    {
        int n = 0;
        while (mask) { mask &= mask - 1; ++n; }
        return n;
    }

    Selection Choose(const std::vector<LogicalCpu>& cpus, WORD group, DWORD_PTR allowed, int configuredIndex)
    {
        Selection s;
        if (!allowed) return s;
        const int bits = (int)(sizeof(DWORD_PTR) * 8);
        std::vector<const LogicalCpu*> candidates;
        for (const LogicalCpu& c : cpus)
            if (c.group == group && c.number < bits && (allowed & ((DWORD_PTR)1 << c.number)))
                candidates.push_back(&c);

        auto pick = [&](const LogicalCpu& c, const char* reason)
        {
            s.ok = true;
            s.group = group;
            s.number = c.number;
            s.mask = (DWORD_PTR)1 << c.number;
            s.efficiencyClass = c.efficiencyClass;
            s.reason = reason;
        };

        if (!candidates.empty())
        {
            BYTE lo = 255, hi = 0;
            for (const LogicalCpu* c : candidates) { lo = (std::min)(lo, c->efficiencyClass); hi = (std::max)(hi, c->efficiencyClass); }
            s.heterogeneous = lo != hi;
            if (configuredIndex >= 0)
                for (const LogicalCpu* c : candidates)
                    if ((int)c->number == configuredIndex) { pick(*c, "configured"); return s; }
            const LogicalCpu* best = nullptr;
            for (const LogicalCpu* c : candidates)
            {
                if (c->efficiencyClass != lo) continue;
                if (!best) { best = c; continue; }
                // Unparked first, then the highest processor number.
                if (best->parked != c->parked) { if (!c->parked) best = c; continue; }
                if (c->number > best->number) best = c;
            }
            pick(*best, s.heterogeneous ? "auto-efficient" : "auto");
            return s;
        }

        // No CPU-set information: honour a usable configured index, else the highest allowed bit.
        int index = (configuredIndex >= 0 && configuredIndex < bits && (allowed & ((DWORD_PTR)1 << configuredIndex)))
            ? configuredIndex : HighestSetBit(allowed);
        if (index < 0) return s;
        s.ok = true;
        s.group = group;
        s.number = (BYTE)index;
        s.mask = (DWORD_PTR)1 << index;
        s.reason = index == configuredIndex ? "configured" : "fallback";
        return s;
    }

    std::vector<LogicalCpu> Enumerate()
    {
        std::vector<LogicalCpu> out;
        ULONG len = 0;
        GetSystemCpuSetInformation(nullptr, 0, &len, GetCurrentProcess(), 0);
        if (!len || len > (1u << 22)) return out;
        std::vector<BYTE> buf(len);
        if (!GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data()), len, &len, GetCurrentProcess(), 0))
            return out;
        for (ULONG off = 0; off + sizeof(DWORD) * 2 <= len;)
        {
            auto* info = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data() + off);
            if (info->Size == 0 || off + info->Size > len) break;
            if (info->Type == CpuSetInformation)
            {
                LogicalCpu c;
                c.group = info->CpuSet.Group;
                c.number = info->CpuSet.LogicalProcessorIndex;
                c.efficiencyClass = info->CpuSet.EfficiencyClass;
                c.parked = info->CpuSet.Parked != 0;
                out.push_back(c);
            }
            off += info->Size;
        }
        return out;
    }

    static State Record(State st)
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        g_state = st;
        return st;
    }

    State Apply(int configuredIndex)
    {
        State st;
        st.systemProcessors = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        DWORD_PTR procMask = 0, sysMask = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) || !procMask)
        {
            st.error = GetLastError();
            st.reason = "affinity unavailable";
            return Record(st);
        }
        const WORD group = ProcessGroup();
        Selection sel = Choose(Enumerate(), group, procMask, configuredIndex);
        if (!sel.ok)
        {
            st.reason = "no usable processor";
            return Record(st);
        }
        st.group = sel.group;
        st.index = sel.number;
        st.mask = sel.mask;
        st.efficiencyClass = sel.efficiencyClass;
        st.heterogeneous = sel.heterogeneous;
        st.reason = sel.reason;
        if (SetProcessAffinityMask(GetCurrentProcess(), sel.mask)) st.applied = true;
        else st.error = GetLastError();
        return Record(st);
    }

    State ApplyMask(DWORD_PTR mask)
    {
        State st;
        st.systemProcessors = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        st.group = ProcessGroup();
        st.reason = "inherited";
        if (BitCount(mask) != 1)
        {
            st.reason = "invalid mask";
            return Record(st);
        }
        st.mask = mask;
        st.index = LowestSetBit(mask);
        if (SetProcessAffinityMask(GetCurrentProcess(), mask)) st.applied = true;
        else st.error = GetLastError();
        return Record(st);
    }

    State Current()
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        return g_state;
    }

    bool Reassert()
    {
        DWORD_PTR mask = 0;
        {
            std::lock_guard<std::mutex> lock(g_mtx);
            if (!g_state.applied || BitCount(g_state.mask) != 1) return false;
            mask = g_state.mask;
        }
        return SetProcessAffinityMask(GetCurrentProcess(), mask) != FALSE;
    }

    void Restore(const State& saved)
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        g_state = saved;
    }

    std::vector<double> BusyShares(const std::vector<std::pair<uint64_t, uint64_t>>& before,
                                   const std::vector<std::pair<uint64_t, uint64_t>>& after)
    {
        std::vector<double> busy;
        for (size_t i = 0; i < before.size() && i < after.size(); ++i)
        {
            const uint64_t total = after[i].second >= before[i].second ? after[i].second - before[i].second : 0;
            const uint64_t idle = after[i].first >= before[i].first ? after[i].first - before[i].first : 0;
            busy.push_back(total == 0 ? 0.0 : (std::max)(0.0, (std::min)(1.0, 1.0 - (double)idle / (double)total)));
        }
        return busy;
    }

    int PickProcessor(const std::vector<double>& busy, DWORD_PTR allowed, int current, double warpShare,
                      const std::vector<BYTE>& efficiencyClass, int preferredClass)
    {
        if (current < 0 || current >= (int)busy.size()) return current;
        const double others = (std::max)(0.0, busy[(size_t)current] - (std::max)(0.0, warpShare));
        if (others < 0.5) return current;
        int best = -1;
        for (int i = 0; i < (int)busy.size() && i < (int)(sizeof(DWORD_PTR) * 8); ++i)
        {
            if (i == current || !(allowed & ((DWORD_PTR)1 << i))) continue;
            if (busy[(size_t)i] > 0.3 || busy[(size_t)i] + 0.25 > others) continue;
            if (best < 0) { best = i; continue; }
            const double d = busy[(size_t)i] - busy[(size_t)best];
            if (d < -0.05) { best = i; continue; }
            if (d > 0.05) continue;
            // About as idle: the preferred (efficient) class, then the higher index.
            const bool iPref = preferredClass >= 0 && (size_t)i < efficiencyClass.size() && efficiencyClass[(size_t)i] == preferredClass;
            const bool bPref = preferredClass >= 0 && (size_t)best < efficiencyClass.size() && efficiencyClass[(size_t)best] == preferredClass;
            if (iPref != bPref) { if (iPref) best = i; continue; }
            if (i > best) best = i;
        }
        return best >= 0 ? best : current;
    }

    void TrackJob(HANDLE job)
    {
        if (!job) return;
        std::lock_guard<std::mutex> lock(g_mtx);
        g_jobs.insert(job);
        // A worker started while WARP was moving follows it: the job gets WARP's current processor.
        if (!g_state.applied || BitCount(g_state.mask) != 1) return;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        if (QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li), nullptr) &&
            (li.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_AFFINITY) && li.BasicLimitInformation.Affinity != g_state.mask)
        {
            li.BasicLimitInformation.Affinity = g_state.mask;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
        }
    }

    void UntrackJob(HANDLE job)
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        g_jobs.erase(job);
    }

    bool MoveTo(int index)
    {
        if (index < 0 || index >= (int)(sizeof(DWORD_PTR) * 8)) return false;
        const DWORD_PTR mask = (DWORD_PTR)1 << index;
        const WORD group = ProcessGroup();
        int efficiencyClass = -1;
        for (const LogicalCpu& c : Enumerate())
            if (c.group == group && c.number == index) efficiencyClass = c.efficiencyClass;
        std::lock_guard<std::mutex> lock(g_mtx);
        const DWORD_PTR previous = g_state.mask;
        auto setJobs = [](DWORD_PTR m)
        {
            for (HANDLE job : g_jobs)
            {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
                if (!QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li), nullptr)) continue;
                li.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_AFFINITY;
                li.BasicLimitInformation.Affinity = m;
                SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
            }
        };
        // Workers first, then this process: one processor each step.
        setJobs(mask);
        if (!SetProcessAffinityMask(GetCurrentProcess(), mask))
        {
            if (BitCount(previous) == 1) setJobs(previous);   // never leave the workers on another processor
            return false;
        }
        g_state.mask = mask;
        g_state.index = index;
        if (efficiencyClass >= 0) g_state.efficiencyClass = (BYTE)efficiencyClass;
        return true;
    }

    void StartBalancer()
    {
        {
            std::lock_guard<std::mutex> lock(g_mtx);
            if (g_balancer.joinable() || !g_state.applied || g_state.reason == "configured" || g_state.reason == "inherited") return;
        }
        if (GetActiveProcessorGroupCount() != 1) return;   // per-processor sampling covers group 0 only
        DWORD_PTR procMask = 0, sysMask = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) || !sysMask) return;
        g_allowed = sysMask;
        g_balancerStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!g_balancerStop) return;
        {
            std::lock_guard<std::mutex> lock(g_mtx);
            g_balancerStats = BalancerStats();
            g_balancerStats.running = true;
        }
        g_balancer = std::thread([]()
        {
            SetThreadDescription(GetCurrentThread(), L"WARP processor balancer");
            // It must notice a busy processor while sharing it: a few microseconds every 2 seconds.
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            std::vector<BYTE> classes;
            int preferred = -1;
            for (const LogicalCpu& c : Enumerate())
                if (c.group == 0)
                {
                    if (classes.size() <= c.number) classes.resize((size_t)c.number + 1, 0);
                    classes[c.number] = c.efficiencyClass;
                }
            preferred = Current().efficiencyClass;
            std::vector<std::pair<uint64_t, uint64_t>> before, after;
            SampleProcessors(before);
            uint64_t warpBefore = WarpCpuTime();
            ULONGLONG tickBefore = GetTickCount64();
            int strikes = 0;
            ULONGLONG lastMove = 0;
            while (WaitForSingleObject(g_balancerStop, 2000) == WAIT_TIMEOUT)
            {
                if (!SampleProcessors(after)) continue;
                const uint64_t warpNow = WarpCpuTime();
                const ULONGLONG tick = GetTickCount64();
                const double wall = (double)(tick - tickBefore) * 10000.0;   // 100 ns units
                const double warpShare = wall > 0 ? (double)(warpNow - warpBefore) / wall : 0.0;
                const std::vector<double> busy = BusyShares(before, after);
                before.swap(after);
                warpBefore = warpNow;
                tickBefore = tick;
                const int current = Current().index;
                if (current < 0 || current >= (int)busy.size()) continue;
                const double others = (std::max)(0.0, busy[(size_t)current] - warpShare);
                {
                    std::lock_guard<std::mutex> lock(g_mtx);
                    g_balancerStats.othersBusy = others;
                }
                const int next = PickProcessor(busy, g_allowed, current, warpShare, classes, preferred);
                strikes = next != current ? strikes + 1 : 0;
                if (strikes < 2 || (lastMove && tick - lastMove < 10000)) continue;
                strikes = 0;
                if (MoveTo(next))
                {
                    lastMove = tick;
                    std::lock_guard<std::mutex> lock(g_mtx);
                    ++g_balancerStats.moves;
                    FILETIME ft;
                    GetSystemTimeAsFileTime(&ft);
                    g_balancerStats.lastMoveMs = (int64_t)((FileTimeValue(ft) - 116444736000000000ULL) / 10000);
                    WARP_LOG_INFO("main", "processor %d was %.0f%% busy with other work: moved to idle processor %d (%.0f%% busy)",
                                  current, others * 100, next, busy[(size_t)next] * 100);
                }
            }
        });
    }

    void StopBalancer()
    {
        if (!g_balancer.joinable()) return;
        SetEvent(g_balancerStop);
        g_balancer.join();
        CloseHandle(g_balancerStop);
        g_balancerStop = nullptr;
        std::lock_guard<std::mutex> lock(g_mtx);
        g_balancerStats.running = false;
    }

    BalancerStats GetBalancerStats()
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        return g_balancerStats;
    }

    bool Verify(DWORD_PTR* liveMask)
    {
        DWORD_PTR procMask = 0, sysMask = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask)) return false;
        if (liveMask) *liveMask = procMask;
        return BitCount(procMask) == 1;
    }

    int ConfiguredIndexFromRegistry()
    {
        DWORD v = 0;
        if (ReadDword(HKEY_LOCAL_MACHINE, L"Software\\Policies\\WARP", v) ||
            ReadDword(HKEY_CURRENT_USER, L"Software\\WARP", v))
        {
            const int i = (int)v;
            return (i >= 0 && i < (int)(sizeof(DWORD_PTR) * 8)) ? i : -1;
        }
        return -1;
    }
}
