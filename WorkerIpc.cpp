#include "framework.h"
#include "WorkerIpc.h"
#include "CpuLimit.h"

#include <sddl.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <cwctype>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")

namespace
{
    void PutU32(std::string& s, uint32_t v)
    {
        s.push_back((char)(v & 0xFF));
        s.push_back((char)((v >> 8) & 0xFF));
        s.push_back((char)((v >> 16) & 0xFF));
        s.push_back((char)((v >> 24) & 0xFF));
    }

    uint32_t GetU32(const char* p)
    {
        const unsigned char* u = reinterpret_cast<const unsigned char*>(p);
        return (uint32_t)u[0] | ((uint32_t)u[1] << 8) | ((uint32_t)u[2] << 16) | ((uint32_t)u[3] << 24);
    }

    bool ReadExact(HANDLE h, char* dst, size_t n)
    {
        size_t done = 0;
        while (done < n)
        {
            DWORD chunk = (DWORD)(std::min<size_t>)(n - done, 1u << 20);
            DWORD got = 0;
            if (!ReadFile(h, dst + done, chunk, &got, nullptr) || got == 0) return false;
            done += got;
        }
        return true;
    }

    // Standard CommandLineToArgvW-compatible quoting.
    void AppendArg(std::wstring& cmd, const std::wstring& arg)
    {
        if (!cmd.empty()) cmd.push_back(L' ');
        if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        {
            cmd += arg;
            return;
        }
        cmd.push_back(L'"');
        for (size_t i = 0;; ++i)
        {
            size_t backslashes = 0;
            while (i < arg.size() && arg[i] == L'\\') { ++i; ++backslashes; }
            if (i == arg.size()) { cmd.append(backslashes * 2, L'\\'); break; }
            if (arg[i] == L'"') { cmd.append(backslashes * 2 + 1, L'\\'); cmd.push_back(L'"'); }
            else { cmd.append(backslashes, L'\\'); cmd.push_back(arg[i]); }
        }
        cmd.push_back(L'"');
    }

    std::wstring ThisExe()
    {
        std::wstring buf(32768, L'\0');
        DWORD n = GetModuleFileNameW(nullptr, &buf[0], (DWORD)buf.size());
        buf.resize(n);
        return buf;
    }

    std::wstring DirOf(const std::wstring& path)
    {
        size_t p = path.find_last_of(L"\\/");
        return p == std::wstring::npos ? std::wstring() : path.substr(0, p);
    }

    std::wstring RandomHex(size_t bytes)
    {
        std::vector<unsigned char> b(bytes);
        if (BCryptGenRandom(nullptr, b.data(), (ULONG)b.size(), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        {
            const ULONGLONG t = GetTickCount64() ^ ((ULONGLONG)GetCurrentProcessId() << 32);
            for (size_t i = 0; i < bytes; ++i) b[i] = (unsigned char)(t >> ((i % 8) * 8));
        }
        static const wchar_t* hex = L"0123456789abcdef";
        std::wstring s;
        for (unsigned char c : b) { s.push_back(hex[c >> 4]); s.push_back(hex[c & 15]); }
        return s;
    }

    std::wstring CurrentUserSidString()
    {
        HANDLE tok = nullptr;
        std::wstring out;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return out;
        DWORD len = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
        std::vector<BYTE> buf(len ? len : 1);
        if (len && GetTokenInformation(tok, TokenUser, buf.data(), len, &len))
        {
            LPWSTR s = nullptr;
            if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &s)) { out = s; LocalFree(s); }
        }
        CloseHandle(tok);
        return out;
    }

    std::string IntegrityOfToken(HANDLE tok)
    {
        DWORD len = 0;
        GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &len);
        if (!len) return "unknown";
        std::vector<BYTE> buf(len);
        if (!GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), len, &len)) return "unknown";
        PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data())->Label.Sid;
        const DWORD rid = *GetSidSubAuthority(sid, (DWORD)(*GetSidSubAuthorityCount(sid) - 1));
        if (rid < SECURITY_MANDATORY_LOW_RID) return "untrusted";
        if (rid < SECURITY_MANDATORY_MEDIUM_RID) return "low";
        if (rid < SECURITY_MANDATORY_HIGH_RID) return "medium";
        if (rid < SECURITY_MANDATORY_SYSTEM_RID) return "high";
        return "system";
    }

    // Copy of this process's environment with TEMP/TMP replaced (sorted, as CreateProcess expects).
    std::vector<wchar_t> BuildEnvironment(const std::wstring& tempDir)
    {
        std::vector<std::wstring> vars;
        if (LPWCH env = GetEnvironmentStringsW())
        {
            for (LPWCH p = env; *p; p += wcslen(p) + 1)
            {
                std::wstring v(p);
                if (!tempDir.empty() && (_wcsnicmp(v.c_str(), L"TEMP=", 5) == 0 || _wcsnicmp(v.c_str(), L"TMP=", 4) == 0)) continue;
                vars.push_back(std::move(v));
            }
            FreeEnvironmentStringsW(env);
        }
        if (!tempDir.empty())
        {
            vars.push_back(L"TEMP=" + tempDir);
            vars.push_back(L"TMP=" + tempDir);
        }
        std::sort(vars.begin(), vars.end(), [](const std::wstring& a, const std::wstring& b)
        {
            const size_t ea = a.find(L'=', 1), eb = b.find(L'=', 1);
            std::wstring na = a.substr(0, ea), nb = b.substr(0, eb);
            return _wcsicmp(na.c_str(), nb.c_str()) < 0;
        });
        std::vector<wchar_t> block;
        for (const std::wstring& v : vars) { block.insert(block.end(), v.begin(), v.end()); block.push_back(0); }
        block.push_back(0);
        if (block.size() == 1) block.push_back(0);
        return block;
    }

    HANDLE MakeRestrictedToken(bool lowIntegrity, std::string& error)
    {
        HANDLE self = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT, &self))
        {
            error = "OpenProcessToken failed (" + std::to_string(GetLastError()) + ")";
            return nullptr;
        }
        BYTE admins[SECURITY_MAX_SID_SIZE] = {}, localAdmin[SECURITY_MAX_SID_SIZE] = {};
        DWORD cb1 = sizeof(admins), cb2 = sizeof(localAdmin);
        SID_AND_ATTRIBUTES deny[2] = {};
        DWORD denyCount = 0;
        if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins, &cb1)) deny[denyCount++].Sid = admins;
        if (CreateWellKnownSid(WinLocalAccountAndAdministratorSid, nullptr, localAdmin, &cb2)) deny[denyCount++].Sid = localAdmin;
        HANDLE restricted = nullptr;
        BOOL ok = CreateRestrictedToken(self, DISABLE_MAX_PRIVILEGE, denyCount, deny, 0, nullptr, 0, nullptr, &restricted);
        CloseHandle(self);
        if (!ok)
        {
            error = "CreateRestrictedToken failed (" + std::to_string(GetLastError()) + ")";
            return nullptr;
        }
        BYTE label[SECURITY_MAX_SID_SIZE] = {};
        DWORD cb = sizeof(label);
        if (!CreateWellKnownSid(lowIntegrity ? WinLowLabelSid : WinMediumLabelSid, nullptr, label, &cb))
        {
            error = "integrity SID unavailable";
            CloseHandle(restricted);
            return nullptr;
        }
        TOKEN_MANDATORY_LABEL tml = {};
        tml.Label.Attributes = SE_GROUP_INTEGRITY;
        tml.Label.Sid = label;
        if (!SetTokenInformation(restricted, TokenIntegrityLevel, &tml, (DWORD)(sizeof(tml) + GetLengthSid(label))))
        {
            error = "lowering the integrity level failed (" + std::to_string(GetLastError()) + ")";
            CloseHandle(restricted);
            return nullptr;
        }
        return restricted;
    }

    std::atomic<unsigned> g_pipeCounter{ 0 };
}

namespace WorkerIpc
{
    std::string Encode(const Frame& f)
    {
        std::string out;
        out.reserve(12 + f.header.size() + f.payload.size());
        PutU32(out, kMagic);
        PutU32(out, (uint32_t)f.header.size());
        PutU32(out, (uint32_t)f.payload.size());
        out += f.header;
        out += f.payload;
        return out;
    }

    Decoder::Status Decoder::Feed(const char* data, size_t n)
    {
        if (!m_error.empty()) return Status::Error;
        if (n) m_buf.append(data, n);
        return Poll();
    }

    Decoder::Status Decoder::Poll()
    {
        if (!m_error.empty()) return Status::Error;
        if (m_ready) return Status::Ready;
        if (m_buf.size() < 12) return Status::NeedMore;
        if (GetU32(m_buf.data()) != kMagic) { m_error = "bad frame magic"; return Status::Error; }
        const uint32_t hl = GetU32(m_buf.data() + 4), pl = GetU32(m_buf.data() + 8);
        if (hl > kMaxHeader) { m_error = "frame header too large"; return Status::Error; }
        if (pl > kMaxPayload) { m_error = "frame payload too large"; return Status::Error; }
        const size_t total = 12 + (size_t)hl + (size_t)pl;
        if (m_buf.size() < total) return Status::NeedMore;
        m_frame.header.assign(m_buf, 12, hl);
        m_frame.payload.assign(m_buf, 12 + (size_t)hl, pl);
        m_buf.erase(0, total);
        m_ready = true;
        return Status::Ready;
    }

    Frame Decoder::Take()
    {
        m_ready = false;
        Frame f = std::move(m_frame);
        m_frame = Frame();
        return f;
    }

    bool ReadFrame(HANDLE h, Frame& out, std::string& error)
    {
        char head[12];
        if (!ReadExact(h, head, sizeof(head))) { error = "eof"; return false; }
        if (GetU32(head) != kMagic) { error = "bad frame magic"; return false; }
        const uint32_t hl = GetU32(head + 4), pl = GetU32(head + 8);
        if (hl > kMaxHeader || pl > kMaxPayload) { error = "frame too large"; return false; }
        out.header.assign(hl, '\0');
        out.payload.assign(pl, '\0');
        if (hl && !ReadExact(h, &out.header[0], hl)) { error = "eof"; return false; }
        if (pl && !ReadExact(h, &out.payload[0], pl)) { error = "eof"; return false; }
        return true;
    }

    bool WriteFrame(HANDLE h, const Frame& f)
    {
        const std::string bytes = Encode(f);
        size_t done = 0;
        while (done < bytes.size())
        {
            DWORD chunk = (DWORD)(std::min<size_t>)(bytes.size() - done, 1u << 20), wrote = 0;
            if (!WriteFile(h, bytes.data() + done, chunk, &wrote, nullptr) || wrote == 0) return false;
            done += wrote;
        }
        return true;
    }

    std::wstring WorkerArgs::Option(const wchar_t* name) const
    {
        for (const auto& kv : options)
            if (_wcsicmp(kv.first.c_str(), name) == 0) return kv.second;
        return std::wstring();
    }

    bool ParseWorkerArgs(int argc, wchar_t** argv, WorkerArgs& out)
    {
        out = WorkerArgs();
        for (int i = 1; i < argc; ++i)
        {
            std::wstring a = argv[i];
            if (a.size() < 3 || a.compare(0, 2, L"--") != 0) continue;
            std::wstring name = a.substr(2);
            if (name == L"content-worker" || name == L"inference-worker" || name == L"test-worker") continue;
            if (i + 1 >= argc) return false;
            std::wstring value = argv[++i];
            wchar_t* end = nullptr;
            if (name == L"ipc") out.ipc = (HANDLE)(uintptr_t)wcstoull(value.c_str(), &end, 10);
            else if (name == L"abort") out.abort = (HANDLE)(uintptr_t)wcstoull(value.c_str(), &end, 10);
            else if (name == L"affinity") out.affinity = (DWORD_PTR)wcstoull(value.c_str(), &end, 16);
            else if (name == L"parent") out.parentPid = (DWORD)wcstoul(value.c_str(), &end, 10);
            else out.options.emplace_back(name, value);
        }
        if (!out.ipc || GetFileType(out.ipc) != FILE_TYPE_PIPE) return false;
        if (out.abort && WaitForSingleObject(out.abort, 0) == WAIT_FAILED) return false;
        return true;
    }

    void PrepareWorkerProcess(const WorkerArgs& args)
    {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (args.affinity) CpuLimit::ApplyMask(args.affinity);
    }

    std::string CurrentIntegrity()
    {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return "unknown";
        std::string s = IntegrityOfToken(tok);
        CloseHandle(tok);
        return s;
    }

    bool CurrentProcessElevated()
    {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
        TOKEN_ELEVATION e = {};
        DWORD cb = sizeof(e);
        const bool elevated = GetTokenInformation(tok, TokenElevation, &e, cb, &cb) && e.TokenIsElevated;
        CloseHandle(tok);
        return elevated;
    }

    const char* WorkerProcess::ResultName(Result r)
    {
        switch (r)
        {
        case Result::Ok: return "ok";
        case Result::Timeout: return "timeout";
        case Result::Exited: return "exited";
        case Result::Cancelled: return "cancelled";
        case Result::ProtocolError: return "protocol_error";
        case Result::IoError: return "io_error";
        case Result::NotRunning: return "not_running";
        }
        return "unknown";
    }

    WorkerProcess::~WorkerProcess() { Stop(0); }

    void WorkerProcess::CloseHandles()
    {
        if (m_job) CpuLimit::UntrackJob(m_job);
        for (HANDLE* h : { &m_pipe, &m_abort, &m_process, &m_job, &m_ioEvent })
            if (*h) { CloseHandle(*h); *h = nullptr; }
        m_pid = 0;
        m_decoder = Decoder();
    }

    void WorkerProcess::Kill()
    {
        if (m_job) TerminateJobObject(m_job, 1);
        else if (m_process) TerminateProcess(m_process, 1);
        if (m_process) WaitForSingleObject(m_process, 5000);
        CloseHandles();
    }

    void WorkerProcess::Stop(DWORD graceMs)
    {
        if (!m_process) { CloseHandles(); return; }
        if (m_pipe) { CloseHandle(m_pipe); m_pipe = nullptr; }   // worker reads EOF and exits
        if (graceMs && WaitForSingleObject(m_process, graceMs) == WAIT_OBJECT_0) { CloseHandles(); return; }
        Kill();
    }

    bool WorkerProcess::IsRunning() const
    {
        return m_process && m_pipe && WaitForSingleObject(m_process, 0) == WAIT_TIMEOUT;
    }

    DWORD WorkerProcess::ExitCode() const
    {
        DWORD code = STILL_ACTIVE;
        if (m_process) GetExitCodeProcess(m_process, &code);
        return code;
    }

    uint64_t WorkerProcess::PeakCommitBytes() const
    {
        if (!m_job) return 0;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        if (!QueryInformationJobObject(m_job, JobObjectExtendedLimitInformation, &li, sizeof(li), nullptr)) return 0;
        return (uint64_t)li.PeakProcessMemoryUsed;
    }

    bool WorkerProcess::Start(const LaunchOptions& o, std::string& error)
    {
        Stop(0);
        m_sandbox = SandboxInfo();
        std::string e;
        if (!o.sandbox)
        {
            if (Launch(o, false, true, e) || Launch(o, false, false, e)) return true;
            error = e;
            return false;
        }
        if (o.preferLowIntegrity)
        {
            if (Launch(o, true, true, e) || Launch(o, true, false, e)) return true;
            // A handshake that only timed out (a busy processor, a slow disk) says nothing about whether low
            // integrity works: one more, patient attempt before running the worker at medium integrity.
            if (e.find("(timeout") != std::string::npos && Launch(o, true, true, e, 120000)) return true;
            m_sandbox.degraded = "low integrity unavailable: " + e;
        }
        std::string e2;
        if (Launch(o, false, true, e2) || Launch(o, false, false, e2))
        {
            if (m_sandbox.degraded.empty() && o.preferLowIntegrity) m_sandbox.degraded = "low integrity unavailable";
            return true;
        }
        error = e2.empty() ? e : e2;
        return false;
    }

    bool WorkerProcess::Launch(const LaunchOptions& o, bool lowIntegrity, bool uiLimits, std::string& error, DWORD handshakeMs)
    {
        CloseHandles();
        const std::wstring exe = o.exePath.empty() ? ThisExe() : o.exePath;
        DWORD_PTR affinity = o.affinity ? o.affinity : CpuLimit::Current().mask;
        if (CpuLimit::BitCount(affinity) != 1)
        {
            // A worker never runs on more than one processor: without a single-processor mask from the
            // caller, use the highest processor this process may run on.
            DWORD_PTR processMask = 0, systemMask = 0;
            GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask);
            const DWORD_PTR from = affinity ? affinity : processMask;
            affinity = 0;
            for (int bit = (int)(sizeof(DWORD_PTR) * 8) - 1; bit >= 0 && !affinity; --bit)
                if (from & ((DWORD_PTR)1 << bit)) affinity = (DWORD_PTR)1 << bit;
            if (!affinity)
            {
                error = "no processor available for the worker";
                return false;
            }
        }

        // Private duplex pipe: one instance, local only, DACL = this user + SYSTEM.
        const std::wstring name = L"\\\\.\\pipe\\WARP-worker-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(++g_pipeCounter) + L"-" + RandomHex(12);
        std::wstring sddl = L"D:P(A;;GA;;;SY)";
        const std::wstring user = CurrentUserSidString();
        if (!user.empty()) sddl += L"(A;;GA;;;" + user + L")";
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr))
        {
            error = "pipe security descriptor failed";
            return false;
        }
        SECURITY_ATTRIBUTES serverSa = { sizeof(serverSa), sd, FALSE };
        m_pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                  PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                  1, 1u << 16, 1u << 16, 0, &serverSa);
        LocalFree(sd);
        if (m_pipe == INVALID_HANDLE_VALUE) { m_pipe = nullptr; error = "CreateNamedPipe failed (" + std::to_string(GetLastError()) + ")"; return false; }
        SECURITY_ATTRIBUTES inherit = { sizeof(inherit), nullptr, TRUE };
        HANDLE client = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, &inherit, OPEN_EXISTING,
                                    SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (client == INVALID_HANDLE_VALUE) { error = "pipe client open failed (" + std::to_string(GetLastError()) + ")"; CloseHandles(); return false; }
        m_ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        {
            OVERLAPPED ov = {};
            ov.hEvent = m_ioEvent;
            if (!ConnectNamedPipe(m_pipe, &ov))
            {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) { DWORD n = 0; GetOverlappedResult(m_pipe, &ov, &n, TRUE); }
                else if (err != ERROR_PIPE_CONNECTED) { error = "pipe connect failed"; CloseHandle(client); CloseHandles(); return false; }
            }
        }
        m_abort = CreateEventW(&inherit, TRUE, FALSE, nullptr);
        if (!m_abort || !m_ioEvent) { error = "event creation failed"; CloseHandle(client); CloseHandles(); return false; }

        // Job: kill on close, no children, memory cap, single CPU, low priority, no error dialogs.
        m_job = CreateJobObjectW(nullptr, nullptr);
        if (!m_job) { error = "CreateJobObject failed"; CloseHandle(client); CloseHandles(); return false; }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS |
                                              JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION | JOB_OBJECT_LIMIT_PRIORITY_CLASS;
        li.BasicLimitInformation.ActiveProcessLimit = 1;
        li.BasicLimitInformation.PriorityClass = o.priorityClass;
        if (affinity)
        {
            li.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_AFFINITY;
            li.BasicLimitInformation.Affinity = affinity;
        }
        if (o.memoryLimitBytes)
        {
            li.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
            li.ProcessMemoryLimit = o.memoryLimitBytes;
        }
        if (!SetInformationJobObject(m_job, JobObjectExtendedLimitInformation, &li, sizeof(li)))
        {
            error = "job limits failed (" + std::to_string(GetLastError()) + ")";
            CloseHandle(client);
            CloseHandles();
            return false;
        }
        // A worker on WARP's processor follows it when the balancer moves WARP (an explicit mask stays put).
        if (!o.affinity) CpuLimit::TrackJob(m_job);
        if (uiLimits)
        {
            JOBOBJECT_BASIC_UI_RESTRICTIONS ui = {};
            ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS |
                                     JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                                     JOB_OBJECT_UILIMIT_WRITECLIPBOARD | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS;
            if (!SetInformationJobObject(m_job, JobObjectBasicUIRestrictions, &ui, sizeof(ui))) uiLimits = false;
        }

        HANDLE token = nullptr;
        if (o.sandbox)
        {
            token = MakeRestrictedToken(lowIntegrity, error);
            if (!token)
            {
                CloseHandle(client);
                CloseHandles();
                return false;
            }
        }

        std::wstring cmd;
        AppendArg(cmd, exe);
        AppendArg(cmd, o.mode);
        AppendArg(cmd, L"--ipc");
        AppendArg(cmd, std::to_wstring((uintptr_t)client));
        AppendArg(cmd, L"--abort");
        AppendArg(cmd, std::to_wstring((uintptr_t)m_abort));
        wchar_t aff[32] = {};
        swprintf_s(aff, L"%llx", (unsigned long long)affinity);
        AppendArg(cmd, L"--affinity");
        AppendArg(cmd, aff);
        AppendArg(cmd, L"--parent");
        AppendArg(cmd, std::to_wstring(GetCurrentProcessId()));
        for (const auto& kv : o.options)
        {
            AppendArg(cmd, L"--" + kv.first);
            AppendArg(cmd, kv.second);
        }
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(0);
        std::vector<wchar_t> env = BuildEnvironment(o.tempDir);
        const std::wstring cwd = DirOf(exe);

        HANDLE inheritList[2] = { client, m_abort };
        DWORD64 mitigations = PROCESS_CREATION_MITIGATION_POLICY_HEAP_TERMINATE_ALWAYS_ON |
                              PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_ALWAYS_ON |
                              PROCESS_CREATION_MITIGATION_POLICY_HIGH_ENTROPY_ASLR_ALWAYS_ON |
                              PROCESS_CREATION_MITIGATION_POLICY_STRICT_HANDLE_CHECKS_ALWAYS_ON |
                              PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
                              PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
                              PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON;
        DWORD childPolicy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;

        BOOL created = FALSE;
        DWORD createErr = 0;
        PROCESS_INFORMATION pi = {};
        bool inJobAtCreation = false;
        // Attempt 0: everything; 1: without mitigation/child policies; 2: without the job attribute.
        for (int attempt = 0; attempt < 3 && !created; ++attempt)
        {
            const bool withPolicies = attempt == 0 && o.sandbox;
            const bool withJob = attempt < 2;
            DWORD attrCount = 1 + (withJob ? 1 : 0) + (withPolicies ? 2 : 0);
            SIZE_T size = 0;
            InitializeProcThreadAttributeList(nullptr, attrCount, 0, &size);
            std::vector<BYTE> attrBuf(size);
            auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
            if (!InitializeProcThreadAttributeList(attrs, attrCount, 0, &size)) { createErr = GetLastError(); continue; }
            UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inheritList, sizeof(inheritList), nullptr, nullptr);
            if (withJob) UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &m_job, sizeof(m_job), nullptr, nullptr);
            if (withPolicies)
            {
                UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitigations, sizeof(mitigations), nullptr, nullptr);
                UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, &childPolicy, sizeof(childPolicy), nullptr, nullptr);
            }
            STARTUPINFOEXW si = {};
            si.StartupInfo.cb = sizeof(si);
            si.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
            si.StartupInfo.wShowWindow = SW_HIDE;
            si.lpAttributeList = attrs;
            // DETACHED_PROCESS: no console at all - a console host would be a child process, which the
            // child-process mitigation (rightly) refuses for console-subsystem builds of the worker.
            const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | DETACHED_PROCESS | CREATE_SUSPENDED;
            if (token)
                created = CreateProcessAsUserW(token, exe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE, flags, env.data(),
                                               cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
            else
                created = CreateProcessW(exe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE, flags, env.data(),
                                         cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
            if (!created) createErr = GetLastError();
            DeleteProcThreadAttributeList(attrs);
            if (created)
            {
                inJobAtCreation = withJob;
                m_sandbox.mitigations = withPolicies;
                m_sandbox.childProcessBlocked = withPolicies;
            }
        }
        if (token) CloseHandle(token);
        CloseHandle(client);
        if (!created)
        {
            error = "worker process creation failed (" + std::to_string(createErr) + ")";
            CloseHandles();
            return false;
        }
        if (!inJobAtCreation && !AssignProcessToJobObject(m_job, pi.hProcess))
        {
            error = "job assignment failed (" + std::to_string(GetLastError()) + ")";
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            CloseHandles();
            return false;
        }
        m_process = pi.hProcess;
        m_pid = pi.dwProcessId;
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        m_sandbox.restrictedToken = o.sandbox;
        m_sandbox.jobAssigned = true;
        m_sandbox.uiRestricted = uiLimits;

        // Handshake: the worker reports the integrity level it actually runs at.
        Frame hello;
        Frame none;
        Result r = Call(none, hello, handshakeMs, nullptr, 0);
        if (r != Result::Ok || hello.header.find("\"hello\"") == std::string::npos)
        {
            error = std::string("worker handshake failed (") + ResultName(r) + ", exit " + std::to_string(ExitCode()) + ")";
            Kill();
            return false;
        }
        const size_t p = hello.header.find("\"integrity\":\"");
        if (p != std::string::npos)
        {
            const size_t s = p + 13, e = hello.header.find('"', s);
            if (e != std::string::npos) m_sandbox.integrity = hello.header.substr(s, e - s);
        }
        if (m_sandbox.integrity.empty()) m_sandbox.integrity = "unknown";
        m_sandbox.hello = hello.header;
        return true;
    }

    bool WorkerProcess::WriteAll(const std::string& bytes, DWORD timeoutMs, Result& result)
    {
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        size_t done = 0;
        while (done < bytes.size())
        {
            OVERLAPPED ov = {};
            ov.hEvent = m_ioEvent;
            ResetEvent(m_ioEvent);
            const DWORD chunk = (DWORD)(std::min<size_t>)(bytes.size() - done, 1u << 20);
            DWORD wrote = 0;
            if (!WriteFile(m_pipe, bytes.data() + done, chunk, nullptr, &ov) && GetLastError() != ERROR_IO_PENDING)
            {
                result = GetLastError() == ERROR_NO_DATA || GetLastError() == ERROR_BROKEN_PIPE ? Result::Exited : Result::IoError;
                Kill();
                return false;
            }
            HANDLE hs[2] = { m_ioEvent, m_process };
            const ULONGLONG now = GetTickCount64();
            const DWORD wait = now >= deadline ? 0 : (DWORD)(std::min<ULONGLONG>)(deadline - now, 0x7FFFFFFF);
            const DWORD w = WaitForMultipleObjects(2, hs, FALSE, wait);
            if (w != WAIT_OBJECT_0)
            {
                CancelIoEx(m_pipe, &ov);
                GetOverlappedResult(m_pipe, &ov, &wrote, TRUE);
                result = w == WAIT_TIMEOUT ? Result::Timeout : Result::Exited;
                Kill();
                return false;
            }
            if (!GetOverlappedResult(m_pipe, &ov, &wrote, FALSE) || wrote == 0)
            {
                result = Result::Exited;
                Kill();
                return false;
            }
            done += wrote;
        }
        return true;
    }

    WorkerProcess::Result WorkerProcess::Call(const Frame& request, Frame& response, DWORD timeoutMs, HANDLE cancel, DWORD cancelGraceMs)
    {
        if (!m_process || !m_pipe) return Result::NotRunning;
        if (WaitForSingleObject(m_process, 0) == WAIT_OBJECT_0) { CloseHandles(); return Result::Exited; }
        if (m_decoder.Buffered()) { Kill(); return Result::ProtocolError; }
        ResetEvent(m_abort);
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        if (!request.header.empty())
        {
            Result wr = Result::Ok;
            if (!WriteAll(Encode(request), timeoutMs, wr)) return wr;
        }
        bool cancelled = false;
        ULONGLONG cancelDeadline = 0;
        std::vector<char> buf(1u << 16);
        for (;;)
        {
            Decoder::Status st = m_decoder.Poll();
            if (st == Decoder::Status::Ready) { response = m_decoder.Take(); return Result::Ok; }
            if (st == Decoder::Status::Error) { Kill(); return Result::ProtocolError; }
            OVERLAPPED ov = {};
            ov.hEvent = m_ioEvent;
            ResetEvent(m_ioEvent);
            DWORD got = 0;
            if (!ReadFile(m_pipe, buf.data(), (DWORD)buf.size(), nullptr, &ov))
            {
                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING && err != ERROR_MORE_DATA)
                {
                    Kill();
                    return err == ERROR_BROKEN_PIPE ? Result::Exited : Result::IoError;
                }
            }
            for (;;)
            {
                HANDLE hs[3] = { m_ioEvent, m_process, cancel };
                const DWORD n = (cancel && !cancelled) ? 3 : 2;
                const ULONGLONG limit = cancelled ? (std::min)(cancelDeadline, deadline + cancelGraceMs) : deadline;
                const ULONGLONG now = GetTickCount64();
                const DWORD wait = now >= limit ? 0 : (DWORD)(std::min<ULONGLONG>)(limit - now, 0x7FFFFFFF);
                const DWORD w = WaitForMultipleObjects(n, hs, FALSE, wait);
                if (w == WAIT_OBJECT_0) break;
                if (w == WAIT_OBJECT_0 + 2)
                {
                    cancelled = true;
                    SetEvent(m_abort);
                    cancelDeadline = GetTickCount64() + cancelGraceMs;
                    continue;
                }
                CancelIoEx(m_pipe, &ov);
                GetOverlappedResult(m_pipe, &ov, &got, TRUE);
                if (got && m_decoder.Feed(buf.data(), got) == Decoder::Status::Ready)
                {
                    response = m_decoder.Take();
                    return Result::Ok;
                }
                if (w == WAIT_OBJECT_0 + 1) { CloseHandles(); return Result::Exited; }
                Kill();
                if (w == WAIT_TIMEOUT) return cancelled ? Result::Cancelled : Result::Timeout;
                return Result::IoError;
            }
            if (!GetOverlappedResult(m_pipe, &ov, &got, FALSE))
            {
                const DWORD err = GetLastError();
                if (err != ERROR_MORE_DATA)
                {
                    Kill();
                    return err == ERROR_BROKEN_PIPE ? Result::Exited : Result::IoError;
                }
            }
            if (got && m_decoder.Feed(buf.data(), got) == Decoder::Status::Error) { Kill(); return Result::ProtocolError; }
        }
    }
}
