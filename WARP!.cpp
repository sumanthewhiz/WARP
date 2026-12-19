// WARP!.cpp : entry point - process model, wiring, tray UI and command line.
//
// Process model:
//   * Started at logon by a per-user scheduled task ("--headless"); restarted by the task and
//     by Windows Error Reporting after a crash (CrashHandler); one instance per user (mutex).
//   * The first thing wWinMain does is pin the process to ONE logical processor (CpuLimit). The
//     same executable also runs the sandboxed helper processes ("--content-worker" reads documents
//     and images, "--inference-worker" runs the Qwen3.5 model); they inherit that processor and
//     run in job objects limited to it, so WARP as a whole never uses more than one CPU at a time.
//   * The message pump starts first; storage, the summary engine and capture start on a worker
//     thread; only the WinEvent hooks live on the UI thread. All DB writes go through the
//     ActivityStore writer thread.
//   * Session/power lifecycle: WM_ENDSESSION flushes and stops; presence (lock, sleep, away,
//     passive) comes from PresenceMonitor and never pauses capture.

#include "framework.h"
#include "WARP!.h"
#include "ActivityStore.h"
#include "SummaryEngine.h"
#include "AppCatalog.h"
#include "ContentExtract.h"
#include "InferenceWorker.h"
#include "CpuLimit.h"
#include "ApiServer.h"
#include "FileCapture.h"
#include "LaunchCapture.h"
#include "WebCapture.h"
#include "FocusTracker.h"
#include "AppContentCapture.h"
#include "DocResolver.h"
#include "PresenceMonitor.h"
#include "ClipboardMonitor.h"
#include "PrintMonitor.h"
#include "ForegroundChangeBroker.h"
#include "EventContext.h"
#include "EntityKey.h"
#include "Settings.h"
#include "Logger.h"
#include "CrashHandler.h"
#include "Installer.h"
#include "Json.h"
#include "MainWindow.h"

#include <string>
#include <shlobj.h>
#include <sddl.h>
#include <aclapi.h>
#include <atomic>
#include <thread>
#include <vector>
#include <ctime>
#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>

#pragma comment(lib, "advapi32.lib")

#define MAX_LOADSTRING 100
#define WARP_PRODUCT_VERSION "7.1.0"

// ---------- Global Variables ----------
HINSTANCE hInst;
WCHAR szTitle[MAX_LOADSTRING];
WCHAR szWindowClass[MAX_LOADSTRING];
NOTIFYICONDATAW nid = {};
HWND g_hWnd = nullptr;

// Subsystems
ActivityStore       g_store;
SummaryEngine       g_engine;
ApiServer           g_api;
FileCapture         g_files;
LaunchCapture       g_launch;
WebCapture          g_web;
FocusTracker        g_focus;
AppContentCapture   g_appContent;     // what app windows show (UI Automation), for their summaries
ClipboardMonitor    g_clipboard;
PrintMonitor        g_print;

// Runtime state
static std::wstring       g_dataDir;
static bool               g_headless = false;
static HANDLE             g_instanceMutex = nullptr;
static HANDLE             g_shutdownEvent = nullptr;
static std::thread        g_shutdownWatcher;
static std::thread        g_startThread;
static std::thread        g_supervisorThread;             // capture heartbeats, off the UI thread
static HANDLE             g_supervisorStop = nullptr;     // manual-reset
static std::atomic<bool>  g_subsystemsUp{ false };
static std::atomic<bool>  g_stopping{ false };
static std::atomic<int>   g_presenceState{ 0 };        // PresenceState as int
static std::atomic<int64_t> g_presenceSinceMs{ 0 };
static std::mutex          g_presenceEvidenceMutex;
static std::string         g_presenceEpisode;
static int                 g_presenceRevision = 0;
static bool                g_presenceEvidencePaused = false;
static bool               g_capturePausedApplied = false;
static UINT               g_wmTaskbarCreated = 0;
static int64_t            g_startedUtc = 0;
static CpuLimit::State    g_cpu;                      // the single logical processor WARP runs on
static std::wstring       g_workerTempDir;            // TEMP of the low-integrity workers

// Forward declarations
ATOM                MyRegisterClass(HINSTANCE hInstance);
BOOL                InitInstance(HINSTANCE, int);
LRESULT CALLBACK    WndProc(HWND, UINT, WPARAM, LPARAM);
void                AddTrayIcon(HWND hWnd);
void                UpdateTrayTip();
void                RemoveTrayIcon();
void                ShowTrayMenu(HWND hWnd);
void                MinimizeToTray(HWND hWnd);
void                RestoreFromTray(HWND hWnd);
std::wstring        GetDatabasePath();
void                StartSubsystems();          // worker thread: storage, models, API, capture
void                StartUiSubsystems();        // UI thread: hooks
void                StopSubsystems();
void                ApplyPauseState();
bool                SetCapturePaused(int64_t untilUtc);
static int          RunCli(int argc, wchar_t** argv, bool& handled);

// =================================================================
namespace
{
    std::wstring UserSidString()
    {
        std::wstring out;
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return out;
        DWORD len = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
        std::vector<BYTE> buf(len ? len : 1);
        if (len && GetTokenInformation(tok, TokenUser, buf.data(), len, &len))
        {
            LPWSTR s = nullptr;
            if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &s))
            {
                out = s;
                LocalFree(s);
            }
        }
        CloseHandle(tok);
        return out;
    }

    bool IsElevated()
    {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
        TOKEN_ELEVATION te = {};
        DWORD len = 0;
        bool e = GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &len) && te.TokenIsElevated;
        CloseHandle(tok);
        return e;
    }

    // PRIV-2: the data directory (DB, logs, dumps) is readable only by the user, SYSTEM and
    // Administrators (protected DACL, no inherited "Users" access) and EFS-encrypted when the
    // edition supports it.
    bool PrepareSecureDirectory(const std::wstring& dir, bool encrypt)
    {
        std::wstring sid = UserSidString();
        std::wstring sddl = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
        if (!sid.empty()) sddl += L"(A;OICI;FA;;;" + sid + L")";
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr))
            return CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
        SECURITY_ATTRIBUTES sa = { sizeof(sa), sd, FALSE };
        bool ok = CreateDirectoryW(dir.c_str(), &sa) != FALSE;
        if (!ok && GetLastError() == ERROR_ALREADY_EXISTS)
        {
            BOOL present = FALSE, defaulted = FALSE;
            PACL dacl = nullptr;
            if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present)
                SetNamedSecurityInfoW(const_cast<LPWSTR>(dir.c_str()), SE_FILE_OBJECT,
                                      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, dacl, nullptr);
            ok = true;
        }
        LocalFree(sd);
        if (ok && encrypt)
        {
            DWORD attrs = GetFileAttributesW(dir.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_ENCRYPTED))
                EncryptFileW(dir.c_str());                  // best effort (EFS needs Pro/Enterprise)
        }
        return ok;
    }

    std::wstring ExeDir()
    {
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
        std::wstring p(buf, n);
        size_t s = p.find_last_of(L"\\/");
        return s == std::wstring::npos ? p : p.substr(0, s);
    }

    // TEMP for the low-integrity workers (IFilters and codecs may write temporary files there).
    // LocalLow is writable at low integrity; a reparse point there is never followed.
    std::wstring WorkerTempDir()
    {
        PWSTR low = nullptr;
        std::wstring dir;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppDataLow, KF_FLAG_CREATE, nullptr, &low)) && low)
        {
            const std::wstring parent = std::wstring(low) + L"\\WARP";
            dir = parent + L"\\worker-tmp";
            CreateDirectoryW(parent.c_str(), nullptr);
            CreateDirectoryW(dir.c_str(), nullptr);
            for (const std::wstring& p : { parent, dir })
            {
                const DWORD a = GetFileAttributesW(p.c_str());
                if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT))
                    dir.clear();
            }
        }
        if (low) CoTaskMemFree(low);
        return dir;
    }

    SummaryEngine::Config EngineConfigFrom(const WarpSettings& s)
    {
        SummaryEngine::Config c;
        c.appDir = ExeDir();
        c.dataDir = g_dataDir;
        c.workerTempDir = g_workerTempDir;
        c.modelSetting = s.summaryModel;
        c.enabled = s.summariesEnabled;
        c.onBattery = s.summarizeOnBattery;
        c.documents = s.summarizeDocuments;
        c.images = s.summarizeImages;
        c.apps = s.summarizeApps;
        c.appContent = s.summarizeAppContent;
        c.web = s.summarizeWebPages;
        c.maxDocumentChars = s.maxDocumentChars;
        c.contextRefreshMinutes = s.contextRefreshMinutes;
        c.modelIdleSeconds = s.modelIdleSeconds;
        c.cpuLimited = g_cpu.applied;
        return c;
    }

    std::wstring ArgValue(int argc, wchar_t** argv, const wchar_t* name)
    {
        for (int i = 1; i + 1 < argc; ++i)
            if (_wcsicmp(argv[i], name) == 0) return argv[i + 1];
        return std::wstring();
    }

    bool HasArg(int argc, wchar_t** argv, const wchar_t* name)
    {
        for (int i = 1; i < argc; ++i)
            if (_wcsicmp(argv[i], name) == 0) return true;
        return false;
    }

    // Writes CLI output to redirected stdout (scripts, CI), else the parent console, else a message box.
    void CliPrint(const std::wstring& text)
    {
        const std::wstring line = text + L"\r\n";
        auto writeTo = [&line](HANDLE out) -> bool
        {
            if (out == nullptr || out == INVALID_HANDLE_VALUE) return false;
            DWORD w = 0, mode = 0;
            if (GetConsoleMode(out, &mode))       // a console: UTF-16 keeps non-ASCII paths and titles readable
                return WriteConsoleW(out, line.c_str(), (DWORD)line.size(), &w, nullptr) != FALSE;
            if (GetFileType(out) == FILE_TYPE_UNKNOWN) return false;
            const std::string u = WarpJson::WideToUtf8(line);   // file, pipe or NUL: UTF-8
            return WriteFile(out, u.data(), (DWORD)u.size(), &w, nullptr) != FALSE;
        };
        if (writeTo(GetStdHandle(STD_OUTPUT_HANDLE))) return;
        if (AttachConsole(ATTACH_PARENT_PROCESS) || GetConsoleWindow())
        {
            if (writeTo(GetStdHandle(STD_OUTPUT_HANDLE))) return;
            HANDLE con = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            const bool ok = writeTo(con);
            if (con != INVALID_HANDLE_VALUE) CloseHandle(con);
            if (ok) return;
        }
        MessageBoxW(nullptr, text.c_str(), L"WARP", MB_OK | MB_ICONINFORMATION);
    }

    // Sends one request to the running instance in this session (same exe => control scope).
    std::string PipeRequest(const std::string& req)
    {
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        std::wstring name = ApiServer::SessionPipeName(session);
        HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return std::string();
        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
        DWORD n = 0;
        WriteFile(h, req.data(), (DWORD)req.size(), &n, nullptr);
        std::string resp;
        std::vector<char> buf(65536);
        for (;;)
        {
            if (ReadFile(h, buf.data(), (DWORD)buf.size(), &n, nullptr)) { resp.append(buf.data(), n); break; }
            if (GetLastError() != ERROR_MORE_DATA) break;
            resp.append(buf.data(), n);
        }
        CloseHandle(h);
        return resp;
    }
}

// CLI verbs: --install, --uninstall [--remove-data], --start, --status, --pause <minutes>, --resume,
// --purge-hours <n>, --purge-domain <host>, --purge-path <folder>, --context [minutes],
// --activity [minutes], --search <text>, --summarize-file <path> [--model <name>] [--max-chars <n>].
static int RunCli(int argc, wchar_t** argv, bool& handled)
{
    handled = true;
    const bool install = HasArg(argc, argv, L"--install");
    const bool uninstall = HasArg(argc, argv, L"--uninstall");
    if ((install || uninstall) && !IsElevated())
    {
        // Installing a highest-privilege logon task and writing Program Files needs elevation.
        wchar_t exe[MAX_PATH * 2] = {};
        GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
        std::wstring params = install ? L"--install" : (HasArg(argc, argv, L"--remove-data") ? L"--uninstall --remove-data" : L"--uninstall");
        SHELLEXECUTEINFOW sei = { sizeof(sei) };
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"runas";
        sei.lpFile = exe;
        sei.lpParameters = params.c_str();
        sei.nShow = SW_HIDE;
        if (!ShellExecuteExW(&sei)) { CliPrint(L"Administrator approval is required."); return 1; }
        DWORD code = 1;
        if (sei.hProcess)
        {
            WaitForSingleObject(sei.hProcess, INFINITE);
            GetExitCodeProcess(sei.hProcess, &code);
            CloseHandle(sei.hProcess);
        }
        return (int)code;
    }
    if (install)
    {
        Installer::Result r = Installer::Install(true);
        CliPrint(r.ok ? L"WARP installed and started: " + r.message : L"Install failed: " + r.message);
        return r.ok ? 0 : 1;
    }
    if (uninstall)
    {
        Installer::Result r = Installer::Uninstall(true, HasArg(argc, argv, L"--remove-data"));
        CliPrint(r.ok ? L"WARP uninstalled. " + r.message : L"Uninstall failed: " + r.message);
        return r.ok ? 0 : 1;
    }
    if (HasArg(argc, argv, L"--start"))
    {
        // Starts the installed logon task now (elevated agent, no UAC prompt).
        Installer::Result r = Installer::StartTask();
        CliPrint(r.ok ? L"WARP started." : L"Start failed: " + r.message);
        return r.ok ? 0 : 1;
    }
    if (HasArg(argc, argv, L"--summarize-file"))
    {
        // One-shot summary of a document or image with the installed model - the same sandboxed
        // workers, prompts and checks as the agent; no running agent is needed. Exit code 0 when the
        // model wrote the summary, 3 when a fallback was used.
        const std::wstring path = ArgValue(argc, argv, L"--summarize-file");
        if (path.empty() || path.rfind(L"--", 0) == 0)
        {
            CliPrint(L"usage: WARP!.exe --summarize-file <path> [--model qwen3.5-2b|qwen3.5-0.8b] [--max-chars <500-16000>]");
            return 1;
        }
        Settings::Instance().Load();
        g_workerTempDir = WorkerTempDir();
        SummaryEngine::Config c = EngineConfigFrom(Settings::Instance().Get());
        if (HasArg(argc, argv, L"--model")) c.modelSetting = WarpJson::WideToUtf8(ArgValue(argc, argv, L"--model"));
        if (HasArg(argc, argv, L"--max-chars"))
            c.maxDocumentChars = (std::max)(500, (std::min)(16000, _wtoi(ArgValue(argc, argv, L"--max-chars").c_str())));
        const std::string out = SummaryEngine::SummarizeFileOnce(c, path);
        CliPrint(WarpJson::Utf8ToWide(out));
        const WarpJson::ParseResult pr = WarpJson::Parse(out);
        return pr.ok && pr.value.get("method").asString() == "model" ? 0 : 3;
    }
    auto minutesArg = [&](const wchar_t* name, int fallback)
    {
        const int v = _wtoi(ArgValue(argc, argv, name).c_str());
        return (int64_t)(v > 0 ? (std::min)(v, 31 * 24 * 60) : fallback);
    };
    std::string req;
    if (HasArg(argc, argv, L"--status")) req = "{\"op\":\"GetStatus\"}";
    else if (HasArg(argc, argv, L"--context"))
        req = "{\"op\":\"GetContextSummary\",\"window_secs\":" + std::to_string(minutesArg(L"--context", 60) * 60) +
              ",\"wait_ms\":120000,\"include_items\":true}";
    else if (HasArg(argc, argv, L"--activity"))
        req = "{\"op\":\"QueryActivity\",\"window_secs\":" + std::to_string(minutesArg(L"--activity", 60) * 60) +
              ",\"limit\":500,\"include_detailed\":true}";
    else if (HasArg(argc, argv, L"--search"))
    {
        std::string out;
        WarpJson::Writer w(out);
        w.BeginObject().KV("op", "SearchActivity").KV("query", ArgValue(argc, argv, L"--search")).KV("limit", 50).EndObject();
        req = out;
    }
    else if (HasArg(argc, argv, L"--resume")) req = "{\"op\":\"Resume\"}";
    else if (HasArg(argc, argv, L"--pause"))
        req = "{\"op\":\"Pause\",\"minutes\":" + std::to_string(_wtoi(ArgValue(argc, argv, L"--pause").c_str()) > 0 ? _wtoi(ArgValue(argc, argv, L"--pause").c_str()) : 60) + "}";
    else if (HasArg(argc, argv, L"--purge-hours"))
    {
        int64_t now = (int64_t)time(nullptr);
        req = "{\"op\":\"Purge\",\"start\":" + std::to_string(now - (int64_t)_wtoi(ArgValue(argc, argv, L"--purge-hours").c_str()) * 3600) +
              ",\"end\":" + std::to_string(now + 60) + "}";
    }
    else if (HasArg(argc, argv, L"--purge-domain") || HasArg(argc, argv, L"--purge-path"))
    {
        std::string out;
        WarpJson::Writer w(out);
        w.BeginObject().KV("op", "Purge");
        if (HasArg(argc, argv, L"--purge-domain")) w.KV("domain", ArgValue(argc, argv, L"--purge-domain"));
        if (HasArg(argc, argv, L"--purge-path")) w.KV("path_prefix", ArgValue(argc, argv, L"--purge-path"));
        w.EndObject();
        req = out;
    }
    else
    {
        handled = false;
        return 0;
    }
    std::string resp = PipeRequest(req);
    CliPrint(resp.empty() ? L"WARP is not running in this session." : WarpJson::Utf8ToWide(resp));
    return resp.empty() ? 2 : 0;
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance,
                     _In_opt_ HINSTANCE hPrevInstance,
                     _In_ LPWSTR    lpCmdLine,
                     _In_ int       nCmdShow)
{
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);
    UNREFERENCED_PARAMETER(nCmdShow);

    // SEC-1: never resolve DLLs from the current directory or PATH.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    HeapSetInformation(nullptr, HeapEnableTerminationOnCorruption, nullptr, 0);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    // Sandboxed helper processes (this same executable) are dispatched before anything else runs:
    // no crash handler, no single-instance mutex, no settings, no window.
    if (argv && argc >= 2 && (_wcsicmp(argv[1], L"--content-worker") == 0 || _wcsicmp(argv[1], L"--inference-worker") == 0))
    {
        const int rc = _wcsicmp(argv[1], L"--content-worker") == 0 ? ContentExtract::RunWorker(argc, argv)
                                                                  : InferenceWorker::RunWorker(argc, argv);
        LocalFree(argv);
        return rc;
    }
    // One logical processor for all of WARP, applied before any other thread exists; the workers
    // inherit it (and their job objects enforce it again).
    g_cpu = CpuLimit::Apply(CpuLimit::ConfiguredIndexFromRegistry());
    {
        bool handled = false;
        int rc = argv ? RunCli(argc, argv, handled) : 0;
        if (handled)
        {
            LocalFree(argv);
            return rc;
        }
    }
    g_headless = argv && HasArg(argc, argv, L"--headless") && !HasArg(argc, argv, L"--show");
    std::wstring dataDirArg = argv ? ArgValue(argc, argv, L"--data-dir") : std::wstring();
    bool restarted = argv && HasArg(argc, argv, L"--restarted");
    if (argv) LocalFree(argv);
    // Per-monitor DPI awareness and common controls 6, before any window or dialog exists.
    MainWindow::PrepareProcess();

    // RUN-3: one instance per user. A second launch just surfaces the first one's window.
    LoadStringW(hInstance, IDS_APP_TITLE, szTitle, MAX_LOADSTRING);
    LoadStringW(hInstance, IDC_WARP, szWindowClass, MAX_LOADSTRING);
    std::wstring mutexName = L"Local\\WARP-" + UserSidString();
    g_instanceMutex = CreateMutexW(nullptr, TRUE, mutexName.c_str());
    const DWORD mutexErr = GetLastError();
    // ERROR_ACCESS_DENIED: the running instance is elevated (logon task) and this one is not.
    if ((g_instanceMutex && mutexErr == ERROR_ALREADY_EXISTS) || (!g_instanceMutex && mutexErr == ERROR_ACCESS_DENIED))
    {
        HWND existing = FindWindowW(szWindowClass, nullptr);
        if (existing && !g_headless) PostMessageW(existing, WM_APP_SHOW, 0, 0);
        if (g_instanceMutex) CloseHandle(g_instanceMutex);
        return 0;
    }

    // Manual, unelevated launch: kernel ETW capture needs the elevated logon task. Start the
    // installed task (no UAC prompt), or offer the one-time install; otherwise run degraded.
    if (!g_headless && !IsElevated())
    {
        if (Installer::IsTaskInstalled())
        {
            if (g_instanceMutex) { CloseHandle(g_instanceMutex); g_instanceMutex = nullptr; }
            Installer::Result r = Installer::StartTask();
            if (r.ok) return 0;
            g_instanceMutex = CreateMutexW(nullptr, TRUE, mutexName.c_str());
        }
        else if (MainWindow::AskInstall())
        {
            wchar_t exe[MAX_PATH * 2] = {};
            GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
            SHELLEXECUTEINFOW sei = { sizeof(sei) };
            sei.lpVerb = L"runas";
            sei.lpFile = exe;
            sei.lpParameters = L"--install";
            sei.nShow = SW_HIDE;
            if (g_instanceMutex) { CloseHandle(g_instanceMutex); g_instanceMutex = nullptr; }
            if (ShellExecuteExW(&sei)) return 0;
            g_instanceMutex = CreateMutexW(nullptr, TRUE, mutexName.c_str());
        }
    }

    Settings::Instance().Load();
    WarpSettings cfg = Settings::Instance().Get();

    if (!dataDirArg.empty()) g_dataDir = dataDirArg;
    else
    {
        wchar_t appData[MAX_PATH] = {};
        SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, appData);
        g_dataDir = std::wstring(appData) + L"\\WARP";
    }
    PrepareSecureDirectory(g_dataDir, cfg.encryptDataDir);
    PrepareSecureDirectory(g_dataDir + L"\\logs", false);
    PrepareSecureDirectory(g_dataDir + L"\\dumps", false);

    Log::Init(g_dataDir + L"\\logs", (Log::Level)(std::max)(0, (std::min)(3, cfg.logLevel)));
    CrashHandler::Install(g_dataDir + L"\\dumps", L"--headless --restarted");
    g_startedUtc = (int64_t)time(nullptr);
    WARP_LOG_INFO("main", "WARP %s starting (pid=%lu, session=%lu, headless=%d, restarted=%d, elevated=%d)",
                  WARP_PRODUCT_VERSION, GetCurrentProcessId(), EventContextUtil::OwnSessionId(),
                  g_headless ? 1 : 0, restarted ? 1 : 0, IsElevated() ? 1 : 0);
    if (g_cpu.applied)
        WARP_LOG_INFO("main", "limited to logical processor %d (group %u, mask 0x%llx, efficiency class %u, %s; %d processors)",
                      g_cpu.index, (unsigned)g_cpu.group, (unsigned long long)g_cpu.mask, (unsigned)g_cpu.efficiencyClass,
                      g_cpu.reason.c_str(), g_cpu.systemProcessors);
    else
        WARP_LOG_ERROR("main", "the single-processor limit could not be applied (error %lu); summarizing is disabled",
                       g_cpu.error);
    g_workerTempDir = WorkerTempDir();

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    {
        MainWindow::Host host;
        host.call = [](const std::string& request) { return g_api.Handle(request, ApiClient::InProcess()); };
        host.ready = []() { return g_subsystemsUp.load(); };
        host.paused = []() { return Settings::Instance().IsPaused((int64_t)time(nullptr)); };
        host.setPausedUntil = [](int64_t untilUtc) { return SetCapturePaused(untilUtc); };
        host.clearAll = []() { return g_store.ClearAll(); };   // PRIV-4: secure wipe; the engine drops its work (OnClearAll)
        host.exit = []() { if (g_hWnd) PostMessageW(g_hWnd, WM_COMMAND, IDM_TRAY_EXIT, 0); };
        host.appName = [](const std::string& exe)
        {
            const AppCatalog::Entry* e = exe.empty() ? nullptr : AppCatalog::FindByExe(WarpJson::Utf8ToWide(exe));
            return WarpJson::Utf8ToWide(e ? e->name : exe);
        };
        host.version = WarpJson::Utf8ToWide(WARP_PRODUCT_VERSION);
        host.dataDir = g_dataDir;
        MainWindow::Init(hInstance, std::move(host));
    }
    MyRegisterClass(hInstance);

    if (!InitInstance(hInstance, SW_HIDE))
    {
        WARP_LOG_ERROR("main", "main window could not be created");
        return FALSE;
    }

    // PRIV-3: first-run disclosure / consent. Declining starts WARP paused (resume from the window or the tray).
    if (!cfg.consentAcknowledged)
    {
        const bool record = MainWindow::AskConsent(g_hWnd);
        Settings::Instance().SetConsentAcknowledged(true);
        if (!record) Settings::Instance().SetPausedUntil(INT64_MAX);
    }

    // Installer / uninstaller asks a running agent to exit through this event.
    g_shutdownEvent = CreateEventW(nullptr, TRUE, FALSE, Installer::ShutdownEventName());
    if (g_shutdownEvent)
    {
        g_shutdownWatcher = std::thread([]() {
            HANDLE hs[1] = { g_shutdownEvent };
            if (WaitForMultipleObjects(1, hs, FALSE, INFINITE) == WAIT_OBJECT_0 && !g_stopping.load() && g_hWnd)
                PostMessageW(g_hWnd, WM_APP_SHUTDOWN, 0, 0);
        });
    }

    // RUN-7: pump first; storage, models and capture start on a worker.
    g_startThread = std::thread([]() {
        SetThreadDescription(GetCurrentThread(), L"WARP startup");
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        StartSubsystems();
        CoUninitialize();
    });
    SetTimer(g_hWnd, IDT_EVICTION_TIMER, 6 * 60 * 60 * 1000, nullptr);
    SetTimer(g_hWnd, IDT_SUPERVISOR_TIMER, 30 * 1000, nullptr);
    if (!g_headless) RestoreFromTray(g_hWnd);

    MSG msg;
    while (GetMessage(&msg, nullptr, 0, 0))
    {
        if (MainWindow::PreTranslate(msg)) continue;     // keyboard navigation and shortcuts of the window
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    StopSubsystems();

    MainWindow::Shutdown();

    if (g_shutdownEvent)
    {
        SetEvent(g_shutdownEvent);
        if (g_shutdownWatcher.joinable()) g_shutdownWatcher.join();
        CloseHandle(g_shutdownEvent);
    }
    WARP_LOG_INFO("main", "WARP stopped");
    Log::Shutdown();
    CoUninitialize();
    if (g_instanceMutex) CloseHandle(g_instanceMutex);
    return (int)msg.wParam;
}

ATOM MyRegisterClass(HINSTANCE hInstance)
{
    WNDCLASSEXW wcex = {};
    wcex.cbSize        = sizeof(WNDCLASSEX);
    wcex.style         = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc   = WndProc;
    wcex.hInstance     = hInstance;
    wcex.hIcon         = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_WARP));
    wcex.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wcex.hbrBackground = nullptr;  // We paint everything ourselves
    wcex.lpszClassName = szWindowClass;
    wcex.hIconSm       = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_SMALL));
    return RegisterClassExW(&wcex);
}

BOOL InitInstance(HINSTANCE hInstance, int nCmdShow)
{
    hInst = hInstance;

    g_hWnd = CreateWindowExW(
        WS_EX_APPWINDOW,
        szWindowClass, szTitle,
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 1024, 700,
        nullptr, nullptr, hInstance, nullptr);

    if (!g_hWnd)
        return FALSE;

    // RUN-4: be told about logoff/shutdown ordering and Explorer restarts.
    SetProcessShutdownParameters(0x3FF, SHUTDOWN_NORETRY);
    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(g_hWnd, g_wmTaskbarCreated, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g_hWnd, WM_APP_SHOW, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g_hWnd, WM_TRAYICON, MSGFLT_ALLOW, nullptr);   // Explorer (medium IL) -> elevated tray callback

    MainWindow::Create(g_hWnd);
    AddTrayIcon(g_hWnd);

    ShowWindow(g_hWnd, nCmdShow);
    UpdateWindow(g_hWnd);
    return TRUE;
}

// =================================================================
LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (g_wmTaskbarCreated != 0 && message == g_wmTaskbarCreated)
    {
        AddTrayIcon(hWnd);                 // Explorer restarted: the icon must be re-added (RUN-8)
        UpdateTrayTip();
        return 0;
    }
    LRESULT handled = 0;
    if (MainWindow::HandleMessage(hWnd, message, wParam, lParam, handled)) return handled;
    switch (message)
    {
    case WM_TRAYICON:
        if (lParam == WM_RBUTTONUP)
            ShowTrayMenu(hWnd);
        else if (lParam == WM_LBUTTONDBLCLK)
            RestoreFromTray(hWnd);
        break;

    case WM_APP_START_UI:
        StartUiSubsystems();
        break;

    case WM_APP_READY:
        UpdateTrayTip();
        break;

    case WM_APP_SHOW:
        RestoreFromTray(hWnd);
        break;

    case WM_APP_SHUTDOWN:
        RemoveTrayIcon();
        DestroyWindow(hWnd);
        break;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        // RUN-4: logoff / shutdown - flush the open focus session and in-flight writes now;
        // the process may be terminated right after this message returns.
        if (wParam)
        {
            WARP_LOG_INFO("main", "session ending (flags=0x%llx): flushing", (unsigned long long)lParam);
            StopSubsystems();
        }
        return 0;

    case WM_COMMAND:
    {
        int wmId = LOWORD(wParam);
        if (wmId == IDM_TRAY_OPEN)
            RestoreFromTray(hWnd);
        else if (wmId == IDM_TRAY_EXIT)
        {
            RemoveTrayIcon();
            DestroyWindow(hWnd);
        }
        else if (wmId == IDM_TRAY_STATUS)
            MainWindow::Show(MainWindow::Tab::Status);
        else if (wmId == IDM_TRAY_PAUSE_1H)
        {
            SetCapturePaused((int64_t)time(nullptr) + 3600);
            MainWindow::OnRecordingChanged();
        }
        else if (wmId == IDM_TRAY_PAUSE_TOMORROW)
        {
            time_t now = time(nullptr);
            struct tm lt = {};
            localtime_s(&lt, &now);
            lt.tm_mday += 1;
            lt.tm_hour = 6;
            lt.tm_min = 0;
            lt.tm_sec = 0;
            SetCapturePaused((int64_t)mktime(&lt));
            MainWindow::OnRecordingChanged();
        }
        else if (wmId == IDM_TRAY_RESUME)
        {
            SetCapturePaused(0);
            MainWindow::OnRecordingChanged();
        }
        else if (wmId == IDM_TRAY_PURGE_15M)
            MainWindow::DeleteActivity(15 * 60, L"the last 15 minutes");
        else if (wmId == IDM_TRAY_PURGE_1H)
            MainWindow::DeleteActivity(3600, L"the last hour");
        else if (wmId == IDM_TRAY_PURGE_TODAY)
        {
            time_t now = time(nullptr);
            struct tm lt = {};
            localtime_s(&lt, &now);
            lt.tm_hour = 0;
            lt.tm_min = 0;
            lt.tm_sec = 0;
            MainWindow::DeleteActivity((std::max<int64_t>)(60, (int64_t)now - (int64_t)mktime(&lt)), L"today");
        }
        else if (wmId == IDM_TRAY_PURGE_ALL)
            MainWindow::DeleteActivity(0, L"everything");
        else
            return DefWindowProc(hWnd, message, wParam, lParam);
    }
    break;

    case WM_SYSCOMMAND:
        if (wParam == SC_MINIMIZE || wParam == SC_CLOSE)
        {
            MinimizeToTray(hWnd);
            return 0;
        }
        return DefWindowProc(hWnd, message, wParam, lParam);

    case WM_CLOSE:
        MinimizeToTray(hWnd);
        return 0;

    case WM_TIMER:
        if (wParam == IDT_EVICTION_TIMER)
        {
            // Retention, tombstones, rollup refresh, incremental vacuum - all on the store's
            // writer thread (RUN-7, DATA-4); the UI thread never blocks on the database.
            if (g_subsystemsUp.load()) g_store.ScheduleMaintenance();
        }
        else if (wParam == IDT_SUPERVISOR_TIMER)
        {
            // RUN-5 supervisor (UI part): apply pause expiry and refresh the tray health. Capture
            // heartbeats run on the supervisor thread so ETW restarts never stall the hooks.
            if (g_subsystemsUp.load()) ApplyPauseState();
            UpdateTrayTip();
        }
        break;

    case WM_DESTROY:
        KillTimer(hWnd, IDT_EVICTION_TIMER);
        KillTimer(hWnd, IDT_SUPERVISOR_TIMER);
        RemoveTrayIcon();
        PostQuitMessage(0);
        break;

    default:
        return DefWindowProc(hWnd, message, wParam, lParam);
    }
    return 0;
}

// =================================================================
void AddTrayIcon(HWND hWnd)
{
    nid.cbSize = sizeof(NOTIFYICONDATAW);
    nid.hWnd = hWnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAYICON;
    nid.hIcon = LoadIcon(hInst, MAKEINTRESOURCE(IDI_WARP));
    wcscpy_s(nid.szTip, L"WARP - starting");
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        if (Shell_NotifyIconW(NIM_ADD, &nid)) break;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        Sleep(200);
    }
}

// Tray tooltip reflects health (RUN-5): recording / paused / degraded.
void UpdateTrayTip()
{
    if (!nid.hWnd) return;
    std::wstring tip;
    const int64_t now = (int64_t)time(nullptr);
    WarpSettings cfg = Settings::Instance().Get();
    if (!g_subsystemsUp.load())
        tip = L"WARP - starting";
    else if (Settings::Instance().IsPaused(now))
    {
        if (cfg.pausedUntilUtc == INT64_MAX) tip = L"WARP - paused (resume from this menu)";
        else
        {
            time_t t = (time_t)cfg.pausedUntilUtc;
            struct tm lt = {};
            localtime_s(&lt, &t);
            wchar_t buf[64] = {};
            wcsftime(buf, 64, L"%a %H:%M", &lt);
            tip = std::wstring(L"WARP - paused until ") + buf;
        }
    }
    else
    {
        std::wstring problems;
        FileCapture::Stats fs = g_files.GetStats();
        LaunchCapture::Stats ls = g_launch.GetStats();
        ActivityStore::Stats ss = g_store.GetStats();
        if (cfg.captureFiles && !fs.etwRunning && !fs.usnRunning) problems += L" files";
        if (cfg.captureAppLaunch && !ls.etwRunning) problems += L" launches";
        if (!g_store.IsOpen()) problems += L" storage";
        if (ss.dropped > 0 && ss.queueDepth > 10000) problems += L" backlog";
        if (!g_cpu.applied) problems += L" cpu-limit";
        else if (cfg.summariesEnabled && g_engine.GetStatus().modelState == "unavailable") problems += L" summaries";
        tip = problems.empty() ? L"WARP - recording your activity" : L"WARP - degraded:" + problems;
    }
    if (tip.size() >= 127) tip.resize(127);
    wcscpy_s(nid.szTip, tip.c_str());
    nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &nid);
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
}

void RemoveTrayIcon()
{
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

void ShowTrayMenu(HWND hWnd)
{
    POINT pt;
    GetCursorPos(&pt);
    const bool paused = Settings::Instance().IsPaused((int64_t)time(nullptr));

    HMENU hPurge = CreatePopupMenu();
    AppendMenuW(hPurge, MF_STRING, IDM_TRAY_PURGE_15M, L"Last 15 minutes");
    AppendMenuW(hPurge, MF_STRING, IDM_TRAY_PURGE_1H, L"Last hour");
    AppendMenuW(hPurge, MF_STRING, IDM_TRAY_PURGE_TODAY, L"Today");
    AppendMenuW(hPurge, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hPurge, MF_STRING, IDM_TRAY_PURGE_ALL, L"Everything...");

    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, IDM_TRAY_OPEN, L"Open");
    AppendMenuW(hMenu, MF_STRING, IDM_TRAY_STATUS, L"Status");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    if (paused)
        AppendMenuW(hMenu, MF_STRING, IDM_TRAY_RESUME, L"Resume recording");
    else
    {
        AppendMenuW(hMenu, MF_STRING, IDM_TRAY_PAUSE_1H, L"Pause for 1 hour");
        AppendMenuW(hMenu, MF_STRING, IDM_TRAY_PAUSE_TOMORROW, L"Pause until tomorrow");
    }
    AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hPurge, L"Delete activity");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, IDM_TRAY_EXIT, L"Exit");

    SetForegroundWindow(hWnd);
    TrackPopupMenu(hMenu, TPM_BOTTOMALIGN | TPM_LEFTALIGN,
                   pt.x, pt.y, 0, hWnd, nullptr);
    PostMessage(hWnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);        // also destroys the submenu
}

void MinimizeToTray(HWND hWnd)
{
    ShowWindow(hWnd, SW_HIDE);
}

// Applies the effective pause state (user pause / policy) to every capture source.
namespace { std::string PresenceName(); }

static void CheckpointPresence(const char* reason, bool close, const std::string& state, bool paused)
{
    std::lock_guard<std::mutex> lock(g_presenceEvidenceMutex);
    const int64_t now = StoreUtil::NowMs();
    PresenceRecord r;
    r.startMs = g_presenceSinceMs.exchange(now); r.endMs = now; r.state = state;
    if (g_presenceEpisode.empty()) g_presenceEpisode = Evidence::NewId("presence");
    r.evidence.episodeId = g_presenceEpisode; r.evidence.revision = ++g_presenceRevision;
    r.evidence.id = g_presenceEpisode + ":" + std::to_string(g_presenceRevision);
    r.evidence.timestampKind = "presence_sample"; r.evidence.boundaryReason = reason; r.evidence.open = !close;
    r.evidence.observedMs = now; r.evidence.actorMethod = "device_presence";
    if (r.startMs>0 && r.endMs>r.startMs && !g_presenceEvidencePaused &&
        Settings::Instance().Get().capturePresence) g_store.RecordPresence(std::move(r));
    g_presenceEvidencePaused = paused;
    if (close) { g_presenceEpisode.clear(); g_presenceRevision = 0; }
}

static void CheckpointCoverage()
{
    static std::mutex mutex;
    static int64_t since = 0;
    static std::map<std::string,std::pair<std::string,uint64_t>> previous;
    static uint64_t previousWebWithheld = 0;
    std::lock_guard<std::mutex> lock(mutex);
    const int64_t now = StoreUtil::NowMs();
    const auto cfg = Settings::Instance().Get();
    const bool paused = Settings::Instance().IsPaused(now/1000);
    const auto files = g_files.GetStats();
    const auto launch = g_launch.GetStats();
    const auto web = g_web.GetStats();
    const auto store = g_store.GetStats();
    auto state = [&](bool enabled, bool running) -> std::string {
        return !enabled ? "disabled" : paused ? "paused" : running ? "healthy" : "unavailable";
    };
    std::map<std::string,std::pair<std::string,uint64_t>> current = {
        {"files",{state(cfg.captureFiles,files.etwRunning && (files.usnRunning || files.rdcwRoots>0)),files.queueDropped+files.etwEventsLost+files.etwBuffersLost+files.rdcwOverflows}},
        {"launch",{state(cfg.captureAppLaunch,launch.etwRunning),launch.eventsLost}},
        {"browser",{state(cfg.captureWeb,web.running && web.uiaAvailable),web.queueDropped+web.uiaTimeouts+web.uiaFailures}},
        {"focus",{state(cfg.captureFocus,true),0}},
        {"presence",{state(cfg.capturePresence,true),0}},
        {"storage",{g_store.IsOpen() ? "healthy" : "unavailable",store.dropped+store.writeErrors}}
    };
    if (files.etwUnconfirmed && current["files"].first=="healthy") current["files"].first="degraded";
    for (const auto& pair:current)
    {
        if (!since) break;
        const auto old=previous.find(pair.first);
        SourceCoverage c; c.source=pair.first; c.startMs=since; c.endMs=now;
        c.state=old==previous.end() ? "unknown" : old->second.first;
        c.dropped=old==previous.end() || pair.second.second<old->second.second ? 0 : pair.second.second-old->second.second;
        if (c.dropped) { c.state="degraded"; c.reason="lost_or_failed_observations"; }
        else if (pair.second.first!=c.state) { c.state="degraded"; c.reason="state_transition_within_checkpoint"; }
        else c.reason=c.state=="healthy" ? "collector_available_not_complete_recall" : c.state;
        if (c.source=="browser" && web.privateDropped+web.excludedDropped>previousWebWithheld)
        { c.state="privacy_withheld"; c.reason="private_or_excluded_content"; }
        g_store.RecordCoverage(std::move(c));
    }
    since=now; previous=std::move(current);
    previousWebWithheld=web.privateDropped+web.excludedDropped;
}

void ApplyPauseState()
{
    const bool paused = Settings::Instance().IsPaused((int64_t)time(nullptr));
    if (paused == g_capturePausedApplied) return;
    CheckpointPresence(paused ? "pause" : "resume",true,PresenceName(),paused);
    CheckpointCoverage();
    g_capturePausedApplied = paused;
    g_files.SetPaused(paused);
    g_launch.SetPaused(paused);
    g_web.SetPaused(paused);
    g_focus.SetPaused(paused);
    g_engine.SetPaused(paused);                 // also abandons the summary being written
    WARP_LOG_INFO("main", "capture %s", paused ? "paused" : "resumed");
}

bool SetCapturePaused(int64_t untilUtc)
{
    bool ok = Settings::Instance().SetPausedUntil(untilUtc);
    if (!ok) WARP_LOG_WARN("main", "pause state is locked by policy");
    if (g_subsystemsUp.load()) ApplyPauseState();
    UpdateTrayTip();
    return ok;
}

void RestoreFromTray(HWND)
{
    MainWindow::Show();
}

std::wstring GetDatabasePath()
{
    return g_dataDir + L"\\activity.db";
}

// ---------------------------------------------------------------------------
// UI-thread WinEvent hook for launch correlation (APP-2/APP-3): EVENT_OBJECT_SHOW of a
// top-level window completes a parked process start. OUTOFCONTEXT events are delivered to
// this (pumping) thread; the handler only does a few cheap window checks.
// ---------------------------------------------------------------------------
static HWINEVENTHOOK g_hWinEventHook = nullptr;

static void CALLBACK LaunchWinEventProc(HWINEVENTHOOK /*hHook*/,
                                        DWORD          event,
                                        HWND           hwnd,
                                        LONG           idObject,
                                        LONG           idChild,
                                        DWORD          /*idEventThread*/,
                                        DWORD          /*dwmsEventTime*/)
{
    if (event != EVENT_OBJECT_SHOW)          return;
    if (idObject != OBJID_WINDOW)            return;
    if (idChild  != CHILDID_SELF)            return;
    if (!hwnd)                               return;
    g_launch.OnWindowShown(hwnd);
}

namespace
{
    int64_t NowUtcMs()
    {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        ULONGLONG t = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        return (int64_t)((t - 116444736000000000ULL) / 10000ULL);
    }

    std::string PresenceName()
    {
        return PresenceStateName((PresenceState)g_presenceState.load());
    }

    bool g_taskInstalled = false;

    // Which document is a focus session about (gap analysis §5.3, APP-5, WEB-8)?
    //   browser   -> the page WebCapture last read for that window (canonical URL / doc id),
    //                accepted only if its title is the one the window shows;
    //   documents -> the file the same process recently opened whose name the title carries,
    //                else an explicit recent open (Recent items / Office MRU) with that name.
    bool ResolveDoc(HWND root, DWORD pid, const std::wstring& exePath, const std::wstring& title, FocusTracker::DocInfo& out)
    {
        WebCapture::PageInfo page;
        if (g_web.LookupPage(root, page))
        {
            if (page.isPrivate || page.excluded || !page.privacyKnown) return false;
            if (NowUtcMs()-page.observedMs>30000) { out.resolution="stale"; return false; }
            if (page.url.empty() && page.docId.empty()) return false;
            std::wstring pt = DocResolver::NormalizeTitle(page.title);
            if (!pt.empty() && title.find(pt) == std::wstring::npos && pt.find(title) == std::wstring::npos) return false;
            out.key = StoreUtil::WebEntityKey(page.url, page.docId, page.title);
            out.display = page.url;
            out.type = "url";
            out.resolution = "browser_window";
            out.instance = page.pageInstance;
            out.observedMs = page.observedMs; out.validUntilMs = page.observedMs+30000; out.confidence = 0.9;
            return !out.key.empty();
        }
        std::wstring exeLower = EntityKey::FromUtf8(EntityKey::Key(EntityKey::BaseName(exePath)));
        std::wstring docName = DocResolver::DocNameFromTitle(exeLower, title);
        if (docName.empty()) return false;
        std::wstring path;
        bool ambiguous = false;
        if (!DocResolver::MatchPath(docName, g_files.RecentPathsForPid(pid, 6 * 3600 * 1000, 16), path, &ambiguous))
        {
            if (ambiguous) { out.resolution = "ambiguous"; return false; }
            if (!DocResolver::MatchPath(docName, g_files.RecentExplicitOpens(24 * 3600 * 1000, 64), path, &ambiguous))
            {
                if (ambiguous) out.resolution = "ambiguous";
                return false;
            }
        }
        // Excluded: FocusTracker then records only the app (no title) and the window is never read.
        if (Settings::Instance().IsExcludedPath(path)) { out.resolution = "excluded"; return false; }
        out.key = EntityKey::FileKey(path);
        out.display = path;
        out.type = "file";
        out.resolution = "filename_candidate";
        out.observedMs = NowUtcMs(); out.validUntilMs = out.observedMs+3000; out.confidence = 0.5;
        return !out.key.empty();
    }

    // WEB-1 / PRIV-3: private windows, excluded apps / sites / titles never reach the store.
    FocusTracker::Redaction Redact(HWND root, DWORD /*pid*/, const std::wstring& exePath, const std::wstring& title)
    {
        if (Settings::Instance().IsExcludedApp(exePath)) return FocusTracker::Redaction::DropAll;
        if (g_web.IsPrivateWindow(root)) return FocusTracker::Redaction::DropContent;
        WebCapture::PageInfo page;
        const bool knownPage = g_web.LookupPage(root, page);
        if (knownPage && (page.excluded || !page.privacyKnown)) return FocusTracker::Redaction::DropContent;
        if (!knownPage && WebCapture::IsBrowserProcess(exePath)) return FocusTracker::Redaction::DropContent;
        if (Settings::Instance().IsExcludedTitle(title)) return FocusTracker::Redaction::DropContent;
        return FocusTracker::Redaction::None;
    }

    // Extra GetStatus members (RUN-5): per-source health, presence, models, runtime. Paths, error
    // texts and microphone / camera / media signals only for WARP's own CLI and tray (`full`).
    void WriteStatus(WarpJson::Writer& w, bool full)
    {
        WarpSettings cfg = Settings::Instance().Get();
        FileCapture::Stats f = g_files.GetStats();
        LaunchCapture::Stats l = g_launch.GetStats();
        WebCapture::Stats wb = g_web.GetStats();
        w.Key("capture").BeginObject();
        w.Key("files").BeginObject().KV("enabled", cfg.captureFiles).KV("etw_running", f.etwRunning).KV("usn_running", f.usnRunning)
         .KV("recent_running", f.recentRunning).KV("mru_running", f.mruRunning).KV("emitted", f.emitted).KV("filtered", f.filtered)
         .KV("queue_dropped", f.queueDropped).KV("etw_events_lost", f.etwEventsLost).KV("etw_buffers_lost", f.etwBuffersLost)
         .KV("last_event_ms", f.lastEventMs).KV("session", f.etwSessionName);
        if (full) w.KV("last_error", f.lastError);
        w.EndObject();
        w.Key("launches").BeginObject().KV("enabled", cfg.captureAppLaunch).KV("etw_running", l.etwRunning).KV("starts", l.starts)
         .KV("recorded", l.recorded).KV("with_window", l.withWindow).KV("no_window", l.noWindow).KV("helpers", l.helpers)
         .KV("system", l.system).KV("other_session", l.otherSession).KV("exits", l.exits).KV("events_lost", l.eventsLost)
         .KV("last_event_ms", l.lastEventMs);
        if (full) w.KV("last_error", l.lastError);
        w.EndObject();
        w.Key("web").BeginObject().KV("enabled", cfg.captureWeb).KV("running",wb.running).KV("uia_available",wb.uiaAvailable)
         .KV("pages", wb.pages).KV("private_dropped", wb.privateDropped)
         .KV("excluded_dropped", wb.excludedDropped).KV("uia_requests", wb.uiaRequests).KV("uia_timeouts", wb.uiaTimeouts)
         .KV("uia_failures", wb.uiaFailures).KV("page_texts", wb.pageTexts).KV("page_text_failures", wb.pageTextFailures)
         .KV("last_event_ms", wb.lastEventMs).EndObject();
        const AppContentCapture::Stats ac = g_appContent.GetStats();
        w.Key("app_content").BeginObject().KV("enabled", cfg.summarizeAppContent).KV("running", g_appContent.IsRunning())
         .KV("dwell_seconds", (int64_t)cfg.appContentDwellSeconds).KV("reads", ac.reads).KV("failures", ac.failures)
         .KV("last_read_ms", ac.lastReadMs).EndObject();
        w.KV("focus_enabled", cfg.captureFocus);
        w.EndObject();
        PresenceSnapshot ps = PresenceMonitor::Instance().GetSnapshot();
        w.Key("presence").BeginObject().KV("state", PresenceStateName(ps.state)).KV("since", ps.sinceUtc)
         .KV("ms_since_input", (int64_t)ps.msSinceInput).KV("fullscreen", ps.fullscreen).KV("locked", ps.sessionLocked)
         .KV("on_battery", ps.onBattery);
        if (full) w.KV("media_playing", ps.mediaPlaying).KV("mic_in_use", ps.micInUse).KV("camera_in_use", ps.cameraInUse);
        w.EndObject();
        // The single-processor limit (WARP and its workers) as it is in force right now.
        DWORD_PTR live = 0;
        const bool single = CpuLimit::Verify(&live);
        char mask[32];
        sprintf_s(mask, "0x%llx", (unsigned long long)live);
        const CpuLimit::State cpuNow = CpuLimit::Current();
        const CpuLimit::BalancerStats bal = CpuLimit::GetBalancerStats();
        w.Key("cpu").BeginObject().KV("limited", g_cpu.applied && single).KV("processor", (int64_t)cpuNow.index)
         .KV("group", (int64_t)g_cpu.group).KV("affinity_mask", mask).KV("efficiency_class", (int64_t)cpuNow.efficiencyClass)
         .KV("heterogeneous", g_cpu.heterogeneous).KV("system_processors", (int64_t)g_cpu.systemProcessors)
         .KV("selection", g_cpu.reason).KV("started_on", (int64_t)g_cpu.index).KV("balancing", bal.running)
         .KV("moves", (int64_t)bal.moves).KV("last_move_ms", bal.lastMoveMs)
         .KV("other_work_share", (int64_t)(bal.othersBusy * 100 + 0.5)).EndObject();
        if (full) w.KV("data_dir", g_dataDir);
        w.KV("elevated", IsElevated()).KV("headless", g_headless).KV("logon_task_installed", g_taskInstalled);
    }
}

// Worker thread: everything that does not need the UI thread (RUN-7).
void StartSubsystems()
{
    WarpSettings cfg = Settings::Instance().Get();
    g_taskInstalled = Installer::IsTaskInstalled();

    // ---- app catalog (shipped summaries of known apps, embedded as RCDATA) ----
    std::vector<std::string> catalogProblems;
    if (!AppCatalog::LoadEmbedded(catalogProblems)) WARP_LOG_ERROR("main", "the app catalog could not be loaded");
    for (size_t i = 0; i < catalogProblems.size() && i < 20; ++i)
        WARP_LOG_WARN("main", "app catalog: %s", catalogProblems[i].c_str());
    WARP_LOG_INFO("main", "app catalog: %zu apps (version %d)", AppCatalog::Count(), AppCatalog::Version());

    // ---- storage (single writer; the summary engine listens to subject signals) ----
    g_store.AddSink(&g_engine);
    g_store.SetRetention(cfg.rawRetentionDays, cfg.summaryRetentionDays);
    g_engine.UpdateConfig(EngineConfigFrom(cfg));
    const std::wstring dbPath = GetDatabasePath();
    if (cfg.encryptDataDir)
    {
        DWORD attrs = GetFileAttributesW(dbPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_ENCRYPTED)) EncryptFileW(dbPath.c_str());
    }
    if (!g_store.Open(dbPath))
        WARP_LOG_ERROR("main", "activity store could not be opened; capture continues but nothing is persisted");
    else
        g_store.ScheduleMaintenance();          // retention + leftover deletes from a previous run

    // ---- presence (SIG-1/SIG-2: never pauses capture; tags it and closes focus sessions) ----
    PresenceMonitor& pm = PresenceMonitor::Instance();
    pm.Configure((DWORD)cfg.awayAfterSeconds * 1000);
    g_presenceSinceMs = NowUtcMs();
    g_presenceEvidencePaused = Settings::Instance().IsPaused(StoreUtil::NowUtc());
    pm.AddListener([](PresenceState oldState, PresenceState newState, const PresenceSnapshot& snap) {
        const int64_t now = NowUtcMs();
        CheckpointPresence(PresenceStateName(newState),true,PresenceStateName(oldState),Settings::Instance().IsPaused(now/1000));
        g_presenceState = (int)newState;
        g_focus.OnPresenceChanged(PresenceStateName(newState), snap.lastInputUtc * 1000);
    });
    if (cfg.capturePresence && pm.Start())
        g_presenceState = (int)pm.GetSnapshot().state;

    // ---- capture sources that run on their own threads ----
    g_files.SetCallback([](FileEventRecord&& r) {
        if (r.presence.empty()) r.presence = PresenceName();
        g_store.RecordFile(std::move(r));
    });
    g_files.SetCursorStore(
        [](const std::wstring& volume, std::string& blob) { return g_store.GetMeta("usn:" + EntityKey::Key(volume), blob); },
        [](const std::wstring& volume, const std::string& blob) { g_store.SetMeta("usn:" + EntityKey::Key(volume), blob); });
    g_files.SetCloudCallback([](BrowseEventRecord&& r) { g_store.RecordBrowse(std::move(r)); });
    if (cfg.captureFiles && !g_files.Start())
        WARP_LOG_ERROR("main", "file capture could not start (see earlier errors); the supervisor will keep retrying");

    g_launch.SetCallbacks(
        [](LaunchEventRecord&& r) { g_store.RecordLaunch(std::move(r)); },
        [](ProcessExitRecord&& r) { g_store.RecordProcessExit(std::move(r)); });
    if (cfg.captureAppLaunch || cfg.captureFiles || cfg.captureFocus || cfg.captureWeb) g_launch.Start();

    if (cfg.captureClipboardMetadata)
        g_clipboard.Start([](const ClipboardEvent& e) {
            if (Settings::Instance().IsPaused((int64_t)time(nullptr))) return;   // these monitors have no pause of their own
            if (Settings::Instance().IsExcludedApp(e.ownerExePath)) return;
            ClipboardRecord r;
            r.eventMs = e.utcMs;
            r.ownerExe = e.ownerExePath;
            for (const std::wstring& f : e.formats) r.formats += (r.formats.empty() ? L"" : L",") + f;
            g_store.RecordClipboard(std::move(r));
        });
    if (cfg.capturePrint &&
        !g_print.Start([](const PrintEvent& e) {
            if (Settings::Instance().IsPaused((int64_t)time(nullptr))) return;
            PrintRecord r;
            r.eventMs = e.utcMs;
            r.document = e.documentName;
            r.printer = e.printer;
            r.pages = e.pages;
            g_store.RecordPrint(std::move(r));
        }, true))
        WARP_LOG_WARN("main", "print capture unavailable: %S", g_print.Status().c_str());

    // ---- summaries (Qwen3.5 in sandboxed, single-processor worker processes) ----
    g_engine.Start(&g_store, EngineConfigFrom(cfg));

    // ---- consumer API ----
    ApiServer::Deps deps;
    deps.store = &g_store;
    deps.engine = &g_engine;
    deps.presence = []() { return PresenceName(); };
    deps.statusProvider = [](WarpJson::Writer& w, bool full) { WriteStatus(w, full); };
    deps.setPaused = [](int64_t untilUtc) {
        bool ok = Settings::Instance().SetPausedUntil(untilUtc);
        if (g_hWnd) PostMessageW(g_hWnd, WM_TIMER, IDT_SUPERVISOR_TIMER, 0);     // apply on the UI thread
        return ok;
    };
    deps.productVersion = WARP_PRODUCT_VERSION;
    g_api.Start(deps);

    // ---- hooks must live on the UI thread ----
    if (g_hWnd) PostMessageW(g_hWnd, WM_APP_START_UI, 0, 0);
}

// UI thread: WinEvent hooks and the capture that depends on them.
void StartUiSubsystems()
{
    if (g_stopping.load() || g_subsystemsUp.load()) return;
    WarpSettings cfg = Settings::Instance().Get();
    ForegroundChangeBroker::Instance().Start();
    // A window switch is proof of a present user: let Away -> Active happen now, not at the next poll.
    ForegroundChangeBroker::Instance().Subscribe([](HWND, DWORD) { PresenceMonitor::Instance().NotifyUserActivity(); });
    g_hWinEventHook = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, LaunchWinEventProc,
                                      0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    g_web.SetCallback([](BrowseEventRecord&& r) {
        if (r.presence.empty()) r.presence = PresenceName();
        g_store.RecordBrowse(std::move(r));
    });
    g_web.SetEpisodeCallback([](EpisodeRecord&& r) { g_store.RecordPageEpisode(std::move(r)); });
    // Text of a page that stayed in the foreground: summarized in memory, never stored.
    g_web.SetPageTextCallback([](WebCapture::PageTextInfo&& p) {
        PageText t;
        t.url = std::move(p.url);
        t.docId = std::move(p.docId);
        t.title = std::move(p.title);
        t.host = std::move(p.host);
        t.browser = std::move(p.browser);
        t.text = std::move(p.text);
        t.capturedMs = p.capturedMs;
        g_engine.SubmitPageText(std::move(t));
    });
    if (cfg.captureWeb) g_web.Start();

    g_focus.SetDocResolver(&ResolveDoc);
    g_focus.SetRedaction(&Redact);
    g_focus.SetCallback([](FocusEventRecord&& r) {
        if (r.presence.empty()) r.presence = PresenceName();
        g_store.RecordFocus(std::move(r));
    });
    if (cfg.captureFocus) g_focus.Start();
    // What app windows show, read after the person has spent a while on them: summarized in memory, never stored.
    g_appContent.Start(&g_focus, []() {
        const WarpSettings live = Settings::Instance().Get();
        AppContentCapture::Options o;
        o.enabled = live.summariesEnabled && live.summarizeApps && live.summarizeAppContent && live.captureFocus &&
                    !Settings::Instance().IsPaused((int64_t)time(nullptr));
        o.dwellSeconds = live.appContentDwellSeconds;
        o.maxChars = (size_t)(std::max)(2000, live.maxDocumentChars * 2);
        return o;
    }, [](AppText&& t) { g_engine.SubmitAppText(std::move(t)); });

    g_subsystemsUp = true;
    g_capturePausedApplied = false;
    ApplyPauseState();
    CheckpointCoverage();

    // Automatic processor choice: keep WARP off a processor other programs are keeping busy.
    if (g_cpu.applied) CpuLimit::StartBalancer();

    // RUN-5 supervisor thread: every 30 s restart dead ETW consumers with backoff, poll lost events,
    // reconcile sources with Settings, and retry a file capture that could not start at all.
    g_supervisorStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_supervisorStop)
    {
        g_supervisorThread = std::thread([]() {
            SetThreadDescription(GetCurrentThread(), L"WARP supervisor");
            int fileRetryTicks = 0;
            while (WaitForSingleObject(g_supervisorStop, 30 * 1000) == WAIT_TIMEOUT)
            {
                if (!g_subsystemsUp.load()) continue;
                // Registry / policy changes apply without a restart: exclusions and pause are read per
                // event, file sources are reconciled by Heartbeat, retention and log level here.
                Settings::Instance().Load();
                const WarpSettings live = Settings::Instance().Get();
                g_store.SetRetention(live.rawRetentionDays, live.summaryRetentionDays);
                g_engine.UpdateConfig(EngineConfigFrom(live));
                // The single-processor limit must stay in force (another tool may have changed the affinity).
                // The processor itself may differ from startup: the balancer moves WARP off busy ones.
                DWORD_PTR liveMask = 0;
                const CpuLimit::State cpuNow = CpuLimit::Current();
                if (g_cpu.applied && (!CpuLimit::Verify(&liveMask) || liveMask != cpuNow.mask))
                {
                    WARP_LOG_WARN("main", "processor affinity changed to 0x%llx; restoring 0x%llx",
                                  (unsigned long long)liveMask, (unsigned long long)cpuNow.mask);
                    CpuLimit::Reassert();
                }
                Log::SetMinLevel((Log::Level)(std::max)(0, (std::min)(3, live.logLevel)));
                g_files.Heartbeat();
                g_launch.Heartbeat();
                g_web.Heartbeat();
                CheckpointPresence("checkpoint",false,PresenceName(),Settings::Instance().IsPaused(StoreUtil::NowUtc()));
                CheckpointCoverage();
                // A running FileCapture restarts its own dead sources in Heartbeat; Start() is only retried
                // when it never started (or stopped) - e.g. capture enabled live, or every source failed.
                if (live.captureFiles && !g_files.IsRunning() && ++fileRetryTicks >= 10)
                {
                    fileRetryTicks = 0;                       // every ~5 minutes
                    if (g_files.Start()) WARP_LOG_INFO("main", "file capture started by the supervisor");
                }
            }
        });
    }
    WARP_LOG_INFO("main", "all subsystems started (startup took %lld s)", (long long)((int64_t)time(nullptr) - g_startedUtc));
    PostMessageW(g_hWnd, WM_APP_READY, 0, 0);
}

void StopSubsystems()
{
    if (g_stopping.exchange(true)) return;
    if (g_startThread.joinable()) g_startThread.join();     // startup must finish before teardown
    g_subsystemsUp = false;
    WARP_LOG_INFO("main", "stopping subsystems");
    if (g_supervisorStop) SetEvent(g_supervisorStop);
    if (g_supervisorThread.joinable()) g_supervisorThread.join();   // no heartbeat races the shutdown
    if (g_supervisorStop) { CloseHandle(g_supervisorStop); g_supervisorStop = nullptr; }

    CpuLimit::StopBalancer();
    g_appContent.Stop();                                     // before the focus tracker it reads from
    g_engine.Stop();                                         // wakes API callers waiting for a summary; stops the workers
    g_api.Stop();
    g_focus.Stop();                                          // emits the open focus session
    g_web.Stop();
    if (g_hWinEventHook)
    {
        UnhookWinEvent(g_hWinEventHook);
        g_hWinEventHook = nullptr;
    }
    ForegroundChangeBroker::Instance().Stop();
    g_launch.Stop();
    g_files.Stop();
    g_clipboard.Stop();
    g_print.Stop();
    PresenceMonitor::Instance().Stop();
    CheckpointPresence("shutdown",true,PresenceName(),true);
    CheckpointCoverage();
    g_store.Close();                                         // drains the writer queue (bounded)
}