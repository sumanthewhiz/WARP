// Worker processes: the framed pipe protocol, the sandbox every worker runs in, and how the parent
// handles hangs, cancellation, crashes and memory exhaustion. The workers are this test executable
// started with "--test-worker" (RunTestWorker below), so the tests exercise the real WorkerIpc
// launch path (restricted token, job object, mitigations, single-processor affinity).
#include "WarpTests.h"
#include "CpuLimit.h"
#include "Json.h"
#include "WorkerIpc.h"

#include <atomic>
#include <set>
#include <thread>

namespace
{
    WorkerIpc::Frame Reply(const std::string& header, const std::string& payload = std::string())
    {
        WorkerIpc::Frame f;
        f.header = header;
        f.payload = payload;
        return f;
    }

    // Runs `ms` of busy work on `threads` threads; reports the CPU time used and the processors seen.
    std::string Spin(int ms, int threads)
    {
        std::atomic<bool> stop{ false };
        std::vector<std::thread> pool;
        std::vector<std::set<DWORD>> seen((size_t)threads);
        for (int t = 0; t < threads; ++t)
            pool.emplace_back([&, t]
            {
                volatile uint64_t x = 0;
                while (!stop.load(std::memory_order_relaxed))
                {
                    for (int i = 0; i < 20000; ++i) x = x * 2862933555777941757ULL + 3037000493ULL;
                    seen[(size_t)t].insert(GetCurrentProcessorNumber());
                }
            });
        const ULONGLONG t0 = GetTickCount64();
        Sleep((DWORD)ms);
        stop = true;
        for (auto& th : pool) th.join();
        const ULONGLONG wall = GetTickCount64() - t0;
        FILETIME c, e, k, u;
        GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
        const uint64_t cpu100ns = (((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime);
        std::set<DWORD> all;
        for (const auto& s : seen) all.insert(s.begin(), s.end());
        std::string out;
        WarpJson::Writer w(out);
        w.BeginObject().KV("ok", true).KV("wall_ms", (int64_t)wall).KV("cpu_ms", (int64_t)(cpu100ns / 10000))
         .KV("processors_seen", (int64_t)all.size()).EndObject();
        return out;
    }

    std::string WhoAmI(const WarpJson::Value& req)
    {
        HANDLE tok = nullptr;
        OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok);
        // Administrators must be deny-only (or absent) in a worker token, even when WARP itself is elevated.
    BYTE adminSid[SECURITY_MAX_SID_SIZE] = {};
    DWORD adminSize = sizeof(adminSid);
    BOOL isAdmin = TRUE;
    if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adminSid, &adminSize) || !CheckTokenMembership(nullptr, adminSid, &isAdmin))
        isAdmin = TRUE;
        DWORD privCount = 0;
        if (tok)
        {
            DWORD len = 0;
            GetTokenInformation(tok, TokenPrivileges, nullptr, 0, &len);
            std::vector<BYTE> buf(len ? len : 1);
            if (len && GetTokenInformation(tok, TokenPrivileges, buf.data(), len, &len))
                privCount = reinterpret_cast<TOKEN_PRIVILEGES*>(buf.data())->PrivilegeCount;
            CloseHandle(tok);
        }
        BOOL inJob = FALSE;
        IsProcessInJob(GetCurrentProcess(), nullptr, &inJob);
        DWORD_PTR proc = 0, sys = 0;
        GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);

        // A worker must not be able to start another process.
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        wchar_t cmd[] = L"cmd.exe /c exit 0";
        const BOOL spawned = CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        if (spawned)
        {
            TerminateProcess(pi.hProcess, 0);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        // Nor write where a medium-integrity process keeps its data (the parent passes such a folder).
        bool wroteOutside = false;
        const std::wstring probeDir = WarpJson::Utf8ToWide(req.get("probe_dir").asString());
        if (!probeDir.empty())
        {
            const std::wstring f = probeDir + L"\\worker-write-probe.txt";
            HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE)
            {
                wroteOutside = true;
                CloseHandle(h);
                DeleteFileW(f.c_str());
            }
        }
        wchar_t temp[MAX_PATH + 1] = {};
        GetTempPathW(MAX_PATH, temp);
        std::string out;
        WarpJson::Writer w(out);
        w.BeginObject().KV("ok", true).KV("integrity", WorkerIpc::CurrentIntegrity()).KV("elevated", WorkerIpc::CurrentProcessElevated())
         .KV("admin_member", isAdmin != FALSE).KV("privileges", (int64_t)privCount).KV("in_job", inJob != FALSE)
         .KV("affinity_bits", (int64_t)CpuLimit::BitCount(proc)).KV("priority", (int64_t)GetPriorityClass(GetCurrentProcess()))
         .KV("spawned_child", spawned != FALSE).KV("wrote_outside", wroteOutside).KV("temp", std::wstring(temp)).EndObject();
        return out;
    }

    WorkerIpc::Frame Launch(WorkerIpc::WorkerProcess& w, std::string& error, SIZE_T memoryLimit = 0, bool sandbox = true)
    {
        WorkerIpc::LaunchOptions o;
        o.exePath = wt::ThisExe();
        o.mode = L"--test-worker";
        o.memoryLimitBytes = memoryLimit;
        o.sandbox = sandbox;
        WorkerIpc::Frame none;
        if (!w.Start(o, error))
        {
            none.header = "start failed";
            std::printf("    worker start failed: %s\n", error.c_str());
        }
        return none;
    }

    WarpJson::Value Header(const WorkerIpc::Frame& f)
    {
        WarpJson::ParseResult pr = WarpJson::Parse(f.header);
        return pr.ok ? pr.value : WarpJson::Value();
    }

    WorkerIpc::WorkerProcess::Result Call(WorkerIpc::WorkerProcess& w, const std::string& header, WorkerIpc::Frame& resp,
                                          DWORD timeoutMs = 20000, HANDLE cancel = nullptr, DWORD grace = 2000)
    {
        WorkerIpc::Frame req;
        req.header = header;
        return w.Call(req, resp, timeoutMs, cancel, grace);
    }
}

// "--test-worker": the operations the sandbox tests need.
int RunTestWorker(int argc, wchar_t** argv)
{
    WorkerIpc::WorkerArgs args;
    if (!WorkerIpc::ParseWorkerArgs(argc, argv, args)) return 2;
    WorkerIpc::PrepareWorkerProcess(args);
    {
        std::string hello;
        WarpJson::Writer w(hello);
        w.BeginObject().KV("hello", true).KV("mode", "test").KV("integrity", WorkerIpc::CurrentIntegrity()).EndObject();
        if (!WorkerIpc::WriteFrame(args.ipc, Reply(hello))) return 4;
    }
    for (;;)
    {
        WorkerIpc::Frame req;
        std::string err;
        if (!WorkerIpc::ReadFrame(args.ipc, req, err)) break;
        WarpJson::ParseResult pr = WarpJson::Parse(req.header);
        const std::string op = pr.ok ? pr.value.get("op").asString() : std::string();
        WorkerIpc::Frame resp;
        if (op == "echo") resp = Reply("{\"ok\":true,\"text\":\"" + WarpJson::Escape(pr.value.get("text").asString()) + "\"}", req.payload);
        else if (op == "sleep")
        {
            // Honours the abort event (like the inference worker between tokens) unless told not to.
            const bool ignoreAbort = pr.value.get("ignore_abort").asBool(false);
            const ULONGLONG until = GetTickCount64() + (ULONGLONG)pr.value.get("ms").asInt64(0);
            bool aborted = false;
            while (GetTickCount64() < until)
            {
                if (!ignoreAbort && WaitForSingleObject(args.abort, 10) == WAIT_OBJECT_0) { aborted = true; break; }
                if (ignoreAbort) Sleep(10);
            }
            resp = Reply(aborted ? "{\"ok\":false,\"error\":\"cancelled\"}" : "{\"ok\":true}");
        }
        else if (op == "crash")
        {
            volatile int* p = nullptr;
            *p = 1;                                  // access violation: the job kills the process
        }
        else if (op == "spin") resp = Reply(Spin((int)pr.value.get("ms").asInt64(500), (int)pr.value.get("threads").asInt64(4)));
        else if (op == "alloc")
        {
            const size_t mb = (size_t)pr.value.get("mb").asInt64(0);
            void* p = VirtualAlloc(nullptr, mb << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            resp = Reply(p ? "{\"ok\":true,\"allocated\":true}" : "{\"ok\":true,\"allocated\":false}");
            if (p) VirtualFree(p, 0, MEM_RELEASE);
        }
        else if (op == "whoami") resp = Reply(WhoAmI(pr.value));
        else if (op == "garbage")
        {
            const char junk[] = "not a frame at all";
            DWORD n = 0;
            WriteFile(args.ipc, junk, sizeof(junk), &n, nullptr);
            continue;
        }
        else resp = Reply("{\"ok\":false,\"error\":\"unknown op\"}");
        if (!WorkerIpc::WriteFrame(args.ipc, resp)) break;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Frame codec (pure)
// ---------------------------------------------------------------------------------------------
TEST(Worker, FramesRoundTripInAnySplit)
{
    WorkerIpc::Frame a;
    a.header = "{\"op\":\"echo\",\"text\":\"h\\u00e9llo\"}";
    a.payload = std::string("\0\1\2binary\xff", 10);
    WorkerIpc::Frame b;
    b.header = "{}";
    const std::string bytes = WorkerIpc::Encode(a) + WorkerIpc::Encode(b);
    for (size_t chunk : { (size_t)1, (size_t)3, (size_t)7, bytes.size() })
    {
        WorkerIpc::Decoder d;
        std::vector<WorkerIpc::Frame> got;
        for (size_t i = 0; i < bytes.size(); i += chunk)
        {
            WorkerIpc::Decoder::Status st = d.Feed(bytes.data() + i, (std::min)(chunk, bytes.size() - i));
            while (st == WorkerIpc::Decoder::Status::Ready)
            {
                got.push_back(d.Take());
                st = d.Poll();
            }
            REQUIRE(st != WorkerIpc::Decoder::Status::Error);
        }
        REQUIRE(got.size() == 2);
        CHECK_EQ(got[0].header, a.header);
        CHECK_EQ(got[0].payload, a.payload);
        CHECK_EQ(got[1].header, b.header);
        CHECK(got[1].payload.empty());
        CHECK_EQ(d.Buffered(), (size_t)0);
    }
}

TEST(Worker, DecoderRejectsBadMagicAndOversizedFrames)
{
    {
        WorkerIpc::Decoder d;
        const char junk[12] = { 'J', 'U', 'N', 'K', 0, 0, 0, 0, 0, 0, 0, 0 };
        CHECK(d.Feed(junk, sizeof(junk)) == WorkerIpc::Decoder::Status::Error);
        CHECK(!d.Error().empty());
    }
    {
        WorkerIpc::Decoder d;
        uint32_t hdr[3] = { WorkerIpc::kMagic, WorkerIpc::kMaxHeader + 1, 0 };
        CHECK(d.Feed(reinterpret_cast<const char*>(hdr), sizeof(hdr)) == WorkerIpc::Decoder::Status::Error);
    }
    {
        WorkerIpc::Decoder d;
        uint32_t hdr[3] = { WorkerIpc::kMagic, 2, WorkerIpc::kMaxPayload + 1 };
        CHECK(d.Feed(reinterpret_cast<const char*>(hdr), sizeof(hdr)) == WorkerIpc::Decoder::Status::Error);
    }

}

TEST(Worker, ArgumentsParseAndRejectHandlesThatAreNotThePipe)
{
    HANDLE rd = nullptr, wr = nullptr;
    REQUIRE(CreatePipe(&rd, &wr, nullptr, 0));
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(ev);
    auto parse = [](std::vector<std::wstring> args, WorkerIpc::WorkerArgs& out)
    {
        std::vector<wchar_t*> argv;
        for (auto& s : args) argv.push_back(&s[0]);
        return WorkerIpc::ParseWorkerArgs((int)argv.size(), argv.data(), out);
    };
    const std::wstring pipe = std::to_wstring((uintptr_t)rd), event = std::to_wstring((uintptr_t)ev);
    WorkerIpc::WorkerArgs a;
    REQUIRE(parse({ L"WARP!.exe", L"--content-worker", L"--ipc", pipe, L"--abort", event, L"--affinity", L"800",
                    L"--parent", L"42", L"--model", L"C:\\m.gguf" }, a));
    CHECK(a.ipc == rd);
    CHECK(a.abort == ev);
    CHECK_EQ(a.affinity, (DWORD_PTR)0x800);
    CHECK_EQ(a.parentPid, (DWORD)42);
    CHECK_EQ(a.Option(L"model"), std::wstring(L"C:\\m.gguf"));
    CHECK(a.Option(L"missing").empty());
    WorkerIpc::WorkerArgs b;
    CHECK(!parse({ L"WARP!.exe", L"--content-worker", L"--abort", event }, b));             // no pipe
    CHECK(!parse({ L"WARP!.exe", L"--content-worker", L"--ipc", event }, b));               // not a pipe
    CHECK(!parse({ L"WARP!.exe", L"--content-worker", L"--ipc", pipe, L"--abort" }, b));    // dangling option
    CHECK(!parse({ L"WARP!.exe", L"--content-worker", L"--ipc", pipe, L"--abort", L"999999" }, b));   // not an event
    CloseHandle(ev);
    CloseHandle(rd);
    CloseHandle(wr);
}

// ---------------------------------------------------------------------------------------------
// Live workers
// ---------------------------------------------------------------------------------------------
TEST(Worker, SandboxedWorkerIsDeElevatedConfinedAndSingleProcessor)
{
    WorkerIpc::WorkerProcess w;
    std::string err;
    Launch(w, err);
    REQUIRE(w.IsRunning());
    const WorkerIpc::SandboxInfo& sb = w.Sandbox();
    CHECK(sb.restrictedToken);
    CHECK(sb.jobAssigned);
    CHECK(sb.integrity == "low" || sb.integrity == "medium");
    // The data folder of a normal (medium) process: a low-integrity worker cannot write there.
    wt::TempDir medium;
    std::string req;
    WarpJson::Writer jw(req);
    jw.BeginObject().KV("op", "whoami").KV("probe_dir", medium.Path()).EndObject();
    WorkerIpc::Frame resp;
    REQUIRE(Call(w, req, resp) == WorkerIpc::WorkerProcess::Result::Ok);
    const WarpJson::Value v = Header(resp);
    CHECK(v.get("ok").asBool(false));
    CHECK(!v.get("elevated").asBool(true));
    CHECK(!v.get("admin_member").asBool(true));
    CHECK(v.get("in_job").asBool(false));
    CHECK_EQ(v.get("affinity_bits").asInt64(0), (int64_t)1);
    CHECK(!v.get("spawned_child").asBool(true));
    CHECK(v.get("privileges").asInt64(99) <= 1);                      // SeChangeNotify at most
    CHECK_EQ(v.get("priority").asInt64(0), (int64_t)BELOW_NORMAL_PRIORITY_CLASS);
    if (v.get("integrity").asString() == "low") CHECK(!v.get("wrote_outside").asBool(true));
    w.Stop();
    CHECK(!w.IsRunning());
}

TEST(Worker, EchoKeepsBinaryPayloadsIntact)
{
    WorkerIpc::WorkerProcess w;
    std::string err;
    Launch(w, err);
    REQUIRE(w.IsRunning());
    std::string payload(3u << 20, '\0');
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = (char)(i * 131 + (i >> 9));
    WorkerIpc::Frame req, resp;
    req.header = "{\"op\":\"echo\",\"text\":\"pixels\"}";
    req.payload = payload;
    REQUIRE(w.Call(req, resp, 30000) == WorkerIpc::WorkerProcess::Result::Ok);
    const WarpJson::Value echoed = Header(resp);   // keep the value alive: asString() returns a reference
    CHECK_EQ(echoed.get("text").asString(), std::string("pixels"));
    CHECK(resp.payload == payload);
}

TEST(Worker, HungWorkerIsKilledAtTheTimeout)
{
    WorkerIpc::WorkerProcess w;
    std::string err;
    Launch(w, err);
    REQUIRE(w.IsRunning());
    const ULONGLONG t0 = GetTickCount64();
    WorkerIpc::Frame resp;
    CHECK(Call(w, "{\"op\":\"sleep\",\"ms\":60000,\"ignore_abort\":true}", resp, 700) == WorkerIpc::WorkerProcess::Result::Timeout);
    CHECK(GetTickCount64() - t0 < 10000);
    CHECK(!w.IsRunning());
    // A fresh start works after a kill.
    Launch(w, err);
    REQUIRE(w.IsRunning());
    CHECK(Call(w, "{\"op\":\"echo\",\"text\":\"again\"}", resp) == WorkerIpc::WorkerProcess::Result::Ok);
}

TEST(Worker, CancellationAbortsCooperativelyOrKills)
{
    WorkerIpc::WorkerProcess w;
    std::string err;
    Launch(w, err);
    REQUIRE(w.IsRunning());
    HANDLE cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread t([cancel] { Sleep(300); SetEvent(cancel); });
    WorkerIpc::Frame resp;
    // Cooperative: the worker sees the abort event and answers within the grace period.
    CHECK(Call(w, "{\"op\":\"sleep\",\"ms\":60000}", resp, 60000, cancel, 3000) == WorkerIpc::WorkerProcess::Result::Ok);
    t.join();
    const WarpJson::Value answer = Header(resp);
    CHECK_EQ(answer.get("error").asString(), std::string("cancelled"));
    CHECK(w.IsRunning());
    // Uncooperative: killed when the grace period ends.
    ResetEvent(cancel);
    std::thread t2([cancel] { Sleep(300); SetEvent(cancel); });
    const ULONGLONG t0 = GetTickCount64();
    CHECK(Call(w, "{\"op\":\"sleep\",\"ms\":60000,\"ignore_abort\":true}", resp, 60000, cancel, 500) ==
          WorkerIpc::WorkerProcess::Result::Cancelled);
    t2.join();
    CHECK(GetTickCount64() - t0 < 10000);
    CHECK(!w.IsRunning());
    CloseHandle(cancel);
}

TEST(Worker, CrashIsReportedAndDoesNotTakeDownTheParent)
{
    WorkerIpc::WorkerProcess w;
    std::string err;
    Launch(w, err);
    REQUIRE(w.IsRunning());
    WorkerIpc::Frame resp;
    CHECK(Call(w, "{\"op\":\"crash\"}", resp) == WorkerIpc::WorkerProcess::Result::Exited);
    CHECK(!w.IsRunning());
    CHECK(Call(w, "{\"op\":\"echo\"}", resp) == WorkerIpc::WorkerProcess::Result::NotRunning);
}

TEST(Worker, GarbageOnThePipeIsAProtocolError)
{
    WorkerIpc::WorkerProcess w;
    std::string err;
    Launch(w, err);
    REQUIRE(w.IsRunning());
    WorkerIpc::Frame resp;
    CHECK(Call(w, "{\"op\":\"garbage\"}", resp, 5000) == WorkerIpc::WorkerProcess::Result::ProtocolError);
    CHECK(!w.IsRunning());
}

TEST(Worker, MemoryCapStopsRunawayAllocations)
{
    WorkerIpc::WorkerProcess w;
    std::string err;
    Launch(w, err, (SIZE_T)256 << 20);
    REQUIRE(w.IsRunning());
    WorkerIpc::Frame resp;
    REQUIRE(Call(w, "{\"op\":\"alloc\",\"mb\":64}", resp) == WorkerIpc::WorkerProcess::Result::Ok);
    CHECK(Header(resp).get("allocated").asBool(false));
    REQUIRE(Call(w, "{\"op\":\"alloc\",\"mb\":1024}", resp) == WorkerIpc::WorkerProcess::Result::Ok);
    CHECK(!Header(resp).get("allocated").asBool(true));
    CHECK(w.PeakCommitBytes() < ((uint64_t)300 << 20));
}

TEST(Worker, BusyThreadsNeverUseMoreThanOneProcessor)
{
    // Four busy threads for 1.5 s in a worker: the job's single-processor affinity must hold them to
    // one logical processor - CPU time cannot exceed wall time (allowing for timer granularity).
    WorkerIpc::WorkerProcess w;
    std::string err;
    Launch(w, err);
    REQUIRE(w.IsRunning());
    WorkerIpc::Frame resp;
    REQUIRE(Call(w, "{\"op\":\"spin\",\"ms\":1500,\"threads\":4}", resp, 30000) == WorkerIpc::WorkerProcess::Result::Ok);
    const WarpJson::Value v = Header(resp);
    const double wall = (double)v.get("wall_ms").asInt64(0), cpu = (double)v.get("cpu_ms").asInt64(0);
    std::printf("    worker: %lld ms CPU in %lld ms wall on %lld processor(s)\n", (long long)cpu, (long long)wall,
                (long long)v.get("processors_seen").asInt64(0));
    CHECK(wall >= 1400);
    CHECK(cpu <= wall * 1.10 + 50);
    CHECK_EQ(v.get("processors_seen").asInt64(0), (int64_t)1);
}
