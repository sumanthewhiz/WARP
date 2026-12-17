// Test runner for WarpTests.exe (see WarpTests.h).
#include "WarpTests.h"
#include "ContentExtract.h"
#include "InferenceWorker.h"
#include "Json.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <thread>

namespace
{
    int g_failures = 0;
}

int RunSearchReplay(const std::wstring& input, const std::wstring& output);
int RunTestWorker(int argc, wchar_t** argv);      // WarpTests.Worker.cpp

namespace wt
{
    std::vector<TestCase>& Registry()
    {
        static std::vector<TestCase> r;
        return r;
    }

    void Fail(const char* file, int line, const std::string& message)
    {
        ++g_failures;
        const char* base = std::strrchr(file, '\\');
        std::printf("    %s(%d): %s\n", base ? base + 1 : file, line, message.c_str());
        std::fflush(stdout);
    }

    std::string Narrow(const std::wstring& w)
    {
        if (w.empty()) return std::string();
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        std::string s((size_t)(n > 0 ? n : 0), '\0');
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
        return s;
    }

    int64_t NowMs()
    {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        ULONGLONG t = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        return (int64_t)((t - 116444736000000000ULL) / 10000ULL);
    }

    int64_t NowUtc() { return NowMs() / 1000; }

    void Skip(const std::string& reason) { throw Skipped{ reason }; }

    std::wstring ThisExe()
    {
        std::vector<wchar_t> buf(32768);
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
        return std::wstring(buf.data(), n);
    }

    std::wstring RepoRoot()
    {
        static const std::wstring root = []
        {
            std::filesystem::path p = std::filesystem::path(ThisExe()).parent_path();
            for (int i = 0; i < 8 && !p.empty(); ++i, p = p.parent_path())
            {
                std::error_code ec;
                if (std::filesystem::exists(p / L"data" / L"app_catalog.json", ec)) return p.wstring();
                if (p == p.parent_path()) break;
            }
            return std::wstring();
        }();
        return root;
    }

    std::wstring Fixture(const std::wstring& relative) { return RepoRoot() + L"\\tests\\fixtures\\" + relative; }

    std::wstring ModelAppDir()
    {
        auto usable = [](const std::filesystem::path& d)
        {
            std::error_code ec;
            return std::filesystem::exists(d / L"llama.dll", ec) &&
                   (std::filesystem::exists(d / L"models" / L"qwen3.5-0.8b" / L"Qwen3.5-0.8B-Q4_K_M.gguf", ec) ||
                    std::filesystem::exists(d / L"models" / L"qwen3.5-2b" / L"Qwen3.5-2B-Q4_K_M.gguf", ec));
        };
        wchar_t env[4096] = {};
        if (GetEnvironmentVariableW(L"WARP_TEST_APPDIR", env, 4096) && usable(env)) return env;
#if defined(_M_ARM64)
        const wchar_t* platform = L"ARM64";
#else
        const wchar_t* platform = L"x64";
#endif
        const std::filesystem::path guess = std::filesystem::path(RepoRoot()) / L"build" / platform / L"Release";
        return !RepoRoot().empty() && usable(guess) ? guess.wstring() : std::wstring();
    }

    std::wstring RequireModels()
    {
        const std::wstring dir = ModelAppDir();
        if (!dir.empty()) return dir;
        wchar_t env[8] = {};
        if (GetEnvironmentVariableW(L"WARP_TEST_REQUIRE_MODELS", env, 8) && env[0] == L'1')
        {
            Fail(__FILE__, __LINE__, "WARP_TEST_REQUIRE_MODELS=1 but no llama.dll + Qwen3.5 model was found (set WARP_TEST_APPDIR)");
            throw Abort();
        }
        Skip("no llama.cpp runtime / Qwen3.5 model (set WARP_TEST_APPDIR)");
    }

    TempDir::TempDir()
    {
        static std::atomic<int> counter{ 0 };
        wchar_t tmp[MAX_PATH + 1] = {};
        DWORD n = GetTempPathW(MAX_PATH, tmp);
        std::wstring base = n ? std::wstring(tmp, n) : std::wstring(L".\\");
        wchar_t longBuf[MAX_PATH + 1] = {};
        if (GetLongPathNameW(base.c_str(), longBuf, MAX_PATH)) base = longBuf;
        if (!base.empty() && base.back() != L'\\') base.push_back(L'\\');
        m_path = base + L"warp-tests-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++counter) +
                 L"-" + std::to_wstring(GetTickCount64());
        std::error_code ec;
        std::filesystem::create_directories(m_path, ec);
    }

    TempDir::~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(m_path, ec);
    }
}

int wmain(int argc, wchar_t** argv)
{
    // Like WARP!.exe, this executable is also the sandboxed worker it starts (see WorkerIpc.h).
    if (argc >= 2 && _wcsicmp(argv[1], L"--content-worker") == 0) return ContentExtract::RunWorker(argc, argv);
    if (argc >= 2 && _wcsicmp(argv[1], L"--inference-worker") == 0) return InferenceWorker::RunWorker(argc, argv);
    if (argc >= 2 && _wcsicmp(argv[1], L"--test-worker") == 0) return RunTestWorker(argc, argv);

    std::string filter;
    std::wstring output, report, searchReplay;
    unsigned timeoutSec = 900;
    // Options may be spelled --name, -name or /name.
    auto is = [](const wchar_t* arg, const wchar_t* name)
    {
        while (*arg == L'-' || *arg == L'/') ++arg;
        return _wcsicmp(arg, name) == 0;
    };
    for (int i = 1; i < argc; ++i)
    {
        if (is(argv[i], L"filter") && i + 1 < argc) filter = wt::Narrow(argv[++i]);
        else if (is(argv[i], L"timeout") && i + 1 < argc) timeoutSec = (unsigned)_wtoi(argv[++i]);
        else if (is(argv[i], L"output") && i + 1 < argc) output = argv[++i];
        else if (is(argv[i], L"report") && i + 1 < argc) report = argv[++i];
        else if (is(argv[i], L"search-replay") && i + 1 < argc) searchReplay = argv[++i];
        else if (is(argv[i], L"list"))
        {
            for (const wt::TestCase& t : wt::Registry()) std::printf("%s.%s\n", t.suite, t.name);
            return 0;
        }
    }
    SetConsoleOutputCP(CP_UTF8);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

    // Watchdog: a deadlock (the BUG-1 class of failure) must fail the run instead of hanging CI.
    std::thread([timeoutSec]
    {
        Sleep(timeoutSec * 1000);
        std::printf("\nTIMEOUT: the test run exceeded %u s (deadlock?)\n", timeoutSec);
        std::fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 3);
    }).detach();

    if (!searchReplay.empty())
    {
        try
        {
            if (output.empty()) throw std::runtime_error("/search-replay requires /output");
            return RunSearchReplay(searchReplay, output);
        }
        catch (const std::exception& e) { std::fprintf(stderr, "Replay failed: %s\n", e.what()); return 1; }
    }

    int run = 0, failedTests = 0, skipped = 0;
    auto results = WarpJson::Value::Array();
    for (const wt::TestCase& t : wt::Registry())
    {
        std::string full = std::string(t.suite) + "." + t.name;
        if (!filter.empty() && full.find(filter) == std::string::npos) continue;
        ++run;
        const int before = g_failures;
        std::printf("[ RUN  ] %s\n", full.c_str());
        std::fflush(stdout);
        const auto t0 = std::chrono::steady_clock::now();
        bool skip = false;
        try
        {
            t.fn();
        }
        catch (const wt::Skipped& sk)
        {
            skip = true;
            std::printf("    skipped: %s\n", sk.reason.c_str());
        }
        catch (const wt::Abort&) {}
        catch (const std::exception& e) { wt::Fail(__FILE__, __LINE__, std::string("unhandled exception: ") + e.what()); }
        catch (...) { wt::Fail(__FILE__, __LINE__, "unhandled non-standard exception"); }
        const long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        const bool ok = g_failures == before;
        if (!ok) ++failedTests;
        else if (skip) ++skipped;
        std::printf("[%s] %s (%lld ms)\n", !ok ? " FAIL " : skip ? " SKIP " : "  OK  ", full.c_str(), ms);
        std::fflush(stdout);
        auto result = WarpJson::Value::Object();
        result.set("name", WarpJson::Value::String(full));
        result.set("passed", WarpJson::Value::Bool(ok));
        result.set("skipped", WarpJson::Value::Bool(ok && skip));
        result.set("duration_ms", WarpJson::Value::Int(ms));
        results.push(std::move(result));
    }
    std::printf("\n%d test(s) run, %d failed, %d skipped\n", run, failedTests, skipped);
    if (!report.empty())
    {
        auto value = WarpJson::Value::Object();
        value.set("tests", std::move(results));
        value.set("run", WarpJson::Value::Int(run));
        value.set("failed", WarpJson::Value::Int(failedTests));
        value.set("skipped", WarpJson::Value::Int(skipped));
        std::ofstream out{ std::filesystem::path(report), std::ios::binary };
        out << WarpJson::Serialize(value);
        if (!out) return 2;
    }
    if (run == 0) return 2;
    return failedTests ? 1 : 0;
}
