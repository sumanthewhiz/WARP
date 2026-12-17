#include "framework.h"
#include "CpuLimit.h"

#include <algorithm>
#include <mutex>

namespace
{
    std::mutex g_mtx;
    CpuLimit::State g_state;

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
