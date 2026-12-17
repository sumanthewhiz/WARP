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
#define WARP_PRODUCT_VERSION "7.0.0"

// ---------- Theme system ----------
struct Theme
{
    COLORREF bg;
    COLORREF panel;
    COLORREF text;
    COLORREF accent;
    COLORREF btnBg;
    COLORREF btnHot;
    COLORREF btnBorder;
    COLORREF btnBorderHot;
    COLORREF btnFocusBg;
    COLORREF response;
    COLORREF responseText;
    COLORREF separator;
};

static const Theme THEME_LIGHT = {
    RGB(243, 243, 243),     // bg
    RGB(255, 255, 255),     // panel
    RGB(30, 30, 30),        // text
    RGB(0, 122, 204),       // accent
    RGB(225, 225, 228),     // btnBg
    RGB(200, 200, 205),     // btnHot
    RGB(190, 190, 195),     // btnBorder
    RGB(0, 122, 204),       // btnBorderHot
    RGB(210, 210, 215),     // btnFocusBg
    RGB(255, 255, 255),     // response
    RGB(20, 20, 20),        // responseText
    RGB(0, 122, 204),       // separator
};

static const Theme THEME_DARK = {
    RGB(30, 30, 30),        // bg
    RGB(45, 45, 48),        // panel
    RGB(220, 220, 220),     // text
    RGB(0, 122, 204),       // accent
    RGB(62, 62, 66),        // btnBg
    RGB(80, 80, 85),        // btnHot
    RGB(70, 70, 74),        // btnBorder
    RGB(0, 122, 204),       // btnBorderHot
    RGB(55, 55, 60),        // btnFocusBg
    RGB(38, 38, 42),        // response
    RGB(180, 220, 255),     // responseText
    RGB(0, 122, 204),       // separator
};

static bool   g_isDarkMode = false;   // default: light
static Theme  g_theme      = THEME_LIGHT;

// ---------- GDI objects (recreated on theme switch) ----------
static HBRUSH g_hBrBg       = nullptr;
static HBRUSH g_hBrPanel    = nullptr;
static HBRUSH g_hBrResponse = nullptr;
static HFONT  g_hFontUI     = nullptr;
static HFONT  g_hFontTitle  = nullptr;
static HFONT  g_hFontMono   = nullptr;

static void RecreateThemeBrushes()
{
    if (g_hBrBg)       { DeleteObject(g_hBrBg);       g_hBrBg = nullptr; }
    if (g_hBrPanel)    { DeleteObject(g_hBrPanel);     g_hBrPanel = nullptr; }
    if (g_hBrResponse) { DeleteObject(g_hBrResponse);  g_hBrResponse = nullptr; }

    g_hBrBg       = CreateSolidBrush(g_theme.bg);
    g_hBrPanel    = CreateSolidBrush(g_theme.panel);
    g_hBrResponse = CreateSolidBrush(g_theme.response);
}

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

// Child window handles for repositioning on resize
static HWND g_hStatusLabel   = nullptr;
static HWND g_hBtnStatus     = nullptr;
static HWND g_hBtnClear      = nullptr;
static HWND g_hBtnTheme      = nullptr;
static HWND g_hWindowLabel   = nullptr;
static HWND g_hWindowCombo   = nullptr;
static HWND g_hKindsLabel    = nullptr;
static HWND g_hChkDocs       = nullptr;
static HWND g_hChkImages     = nullptr;
static HWND g_hChkApps       = nullptr;
static HWND g_hChkWeb        = nullptr;
static HWND g_hChkDetailed   = nullptr;
static HWND g_hChkRaw        = nullptr;
static HWND g_hBtnActivity   = nullptr;
static HWND g_hBtnContext    = nullptr;
static HWND g_hBtnHistory    = nullptr;
static HWND g_hEditSearch    = nullptr;
static HWND g_hBtnSearch     = nullptr;
static HWND g_hResponseLabel = nullptr;
static HWND g_hResponse      = nullptr;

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
void                CreateUIControls(HWND hWnd, HINSTANCE hInstance);
void                LayoutControls(HWND hWnd);
// Readable rendering of a successful API response (nullptr = raw JSON).
using ResultRenderer = std::function<std::wstring(const WarpJson::Value&)>;
void                SendApiQuery(HWND hWnd, const std::string& jsonRequest, ResultRenderer render = nullptr,
                                 const wchar_t* busyText = nullptr);
void                OnViewButton(HWND hWnd, int id);
void                ToggleTheme(HWND hWnd);
void                ClearHistory(HWND hWnd);
void                ApplyPauseState();
bool                SetCapturePaused(int64_t untilUtc);
void                PurgeRecent(HWND hWnd, int64_t seconds, const wchar_t* label);
static int          RunCli(int argc, wchar_t** argv, bool& handled);

// ---------- Owner-draw button helper ----------
static void DrawModernButton(LPDRAWITEMSTRUCT dis)
{
    BOOL isHot = (dis->itemState & ODS_SELECTED) || (dis->itemState & ODS_HOTLIGHT);
    BOOL isFocused = (dis->itemState & ODS_FOCUS);

    COLORREF bg = isHot ? g_theme.btnHot : g_theme.btnBg;
    if (isFocused && !isHot) bg = g_theme.btnFocusBg;

    HBRUSH hBr = CreateSolidBrush(bg);
    FillRect(dis->hDC, &dis->rcItem, hBr);
    DeleteObject(hBr);

    // Accent border
    HPEN hPen = CreatePen(PS_SOLID, 1, isHot ? g_theme.btnBorderHot : g_theme.btnBorder);
    HPEN hOldPen = (HPEN)SelectObject(dis->hDC, hPen);
    HBRUSH hOldBr = (HBRUSH)SelectObject(dis->hDC, GetStockObject(NULL_BRUSH));
    RoundRect(dis->hDC, dis->rcItem.left, dis->rcItem.top,
              dis->rcItem.right, dis->rcItem.bottom, 4, 4);
    SelectObject(dis->hDC, hOldBr);
    SelectObject(dis->hDC, hOldPen);
    DeleteObject(hPen);

    // Text
    wchar_t text[128] = {};
    GetWindowTextW(dis->hwndItem, text, 128);
    SetBkMode(dis->hDC, TRANSPARENT);
    SetTextColor(dis->hDC, g_theme.text);
    SelectObject(dis->hDC, g_hFontUI);
    DrawTextW(dis->hDC, text, -1, &dis->rcItem,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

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
        else if (MessageBoxW(nullptr,
                     L"WARP needs a one-time installation (administrator approval) to run at every sign-in and "
                     L"to capture file and app activity.\n\nInstall now? Choose No to run without file/app capture.",
                     L"WARP", MB_YESNO | MB_ICONQUESTION) == IDYES)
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

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);
    MyRegisterClass(hInstance);

    if (!InitInstance(hInstance, SW_HIDE))
    {
        WARP_LOG_ERROR("main", "main window could not be created");
        return FALSE;
    }

    // PRIV-3: first-run disclosure / consent. Declining starts WARP paused (resume from the tray).
    if (!cfg.consentAcknowledged)
    {
        int r = MessageBoxW(g_hWnd,
            L"WARP records which files, apps and web pages you use on this PC (names, titles, paths and URLs) "
            L"and keeps this history locally to help apps such as Search understand what matters to you.\n\n"
            L"To describe your activity, WARP reads the text of the documents and web pages and the content of "
            L"the images you open, and writes short summaries with an AI model that runs only on this PC. The "
            L"content itself is never stored or sent anywhere - only the summaries are kept. WARP never records "
            L"keystrokes or screenshots.\n\n"
            L"Private browsing windows, sign-in pages and excluded apps, sites and folders are never recorded or "
            L"read. You can pause, turn summaries off or delete history at any time.\n\nStart recording now?",
            L"WARP - Activity history", MB_YESNO | MB_ICONINFORMATION | MB_SETFOREGROUND);
        Settings::Instance().SetConsentAcknowledged(true);
        if (r != IDYES) Settings::Instance().SetPausedUntil(INT64_MAX);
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
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    StopSubsystems();

    // Cleanup GDI
    if (g_hBrBg)       DeleteObject(g_hBrBg);
    if (g_hBrPanel)    DeleteObject(g_hBrPanel);
    if (g_hBrResponse) DeleteObject(g_hBrResponse);
    if (g_hFontUI)     DeleteObject(g_hFontUI);
    if (g_hFontTitle)  DeleteObject(g_hFontTitle);
    if (g_hFontMono)   DeleteObject(g_hFontMono);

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

    // Create GDI objects
    RecreateThemeBrushes();

    g_hFontUI = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

    g_hFontTitle = CreateFontW(-20, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

    g_hFontMono = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, FIXED_PITCH, L"Cascadia Mono");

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

    CreateUIControls(g_hWnd, hInstance);
    AddTrayIcon(g_hWnd);

    ShowWindow(g_hWnd, nCmdShow);
    UpdateWindow(g_hWnd);
    return TRUE;
}

// ---------- Create all child controls ----------
namespace
{
    HWND MakeLabel(HWND parent, HINSTANCE inst, const wchar_t* text)
    {
        HWND h = CreateWindowW(L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                               0, 0, 0, 0, parent, nullptr, inst, nullptr);
        SendMessageW(h, WM_SETFONT, (WPARAM)g_hFontUI, TRUE);
        return h;
    }

    HWND MakeButton(HWND parent, HINSTANCE inst, const wchar_t* text, int id)
    {
        HWND h = CreateWindowW(L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                               0, 0, 0, 0, parent, (HMENU)(INT_PTR)id, inst, nullptr);
        SendMessageW(h, WM_SETFONT, (WPARAM)g_hFontUI, TRUE);
        return h;
    }

    HWND MakeCheck(HWND parent, HINSTANCE inst, const wchar_t* text, int id, bool checked)
    {
        HWND h = CreateWindowW(L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
                               0, 0, 0, 0, parent, (HMENU)(INT_PTR)id, inst, nullptr);
        SendMessageW(h, WM_SETFONT, (WPARAM)g_hFontUI, TRUE);
        if (checked) SendMessageW(h, BM_SETCHECK, BST_CHECKED, 0);
        return h;
    }

    // Enter in the search box runs the search.
    LRESULT CALLBACK SearchEditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR)
    {
        if (msg == WM_KEYDOWN && wp == VK_RETURN)
        {
            PostMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(IDB_SEARCH, BN_CLICKED), 0);
            return 0;
        }
        if (msg == WM_CHAR && (wp == L'\r' || wp == L'\n')) return 0;    // no beep
        return DefSubclassProc(h, msg, wp, lp);
    }

    struct WindowChoice { const wchar_t* label; int64_t secs; };
    const WindowChoice kWindows[] = {
        { L"Last 15 minutes", 900 },      { L"Last 30 minutes", 1800 }, { L"Last hour", 3600 },
        { L"Last 2 hours", 7200 },        { L"Last 6 hours", 21600 },   { L"Last 24 hours", 86400 },
        { L"Last 7 days", 7 * 86400 },    { L"Last 30 days", 30 * 86400 } };
    const int kDefaultWindow = 2;          // last hour
}

void CreateUIControls(HWND hWnd, HINSTANCE hInstance)
{
    g_hStatusLabel = CreateWindowW(L"STATIC",
        L"\x25CF  Your friend WARP is trying to understand your needs in the background!",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS,
        0, 0, 0, 0, hWnd, (HMENU)IDC_STATUS_TEXT, hInstance, nullptr);
    SendMessageW(g_hStatusLabel, WM_SETFONT, (WPARAM)g_hFontTitle, TRUE);

    g_hBtnStatus = MakeButton(hWnd, hInstance, L"Status", IDB_SHOW_STATUS);
    g_hBtnClear  = MakeButton(hWnd, hInstance, L"Clear History", IDB_CLEAR_HISTORY);
    g_hBtnTheme  = MakeButton(hWnd, hInstance, L"Dark Mode", IDB_TOGGLE_THEME);

    g_hWindowLabel = MakeLabel(hWnd, hInstance, L"Time window");
    g_hWindowCombo = CreateWindowExW(0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST | CBS_HASSTRINGS,
        0, 0, 0, 0, hWnd, (HMENU)IDC_WINDOW_COMBO, hInstance, nullptr);
    SendMessageW(g_hWindowCombo, WM_SETFONT, (WPARAM)g_hFontUI, TRUE);
    for (const WindowChoice& c : kWindows) SendMessageW(g_hWindowCombo, CB_ADDSTRING, 0, (LPARAM)c.label);
    SendMessageW(g_hWindowCombo, CB_SETCURSEL, kDefaultWindow, 0);

    g_hKindsLabel  = MakeLabel(hWnd, hInstance, L"Include");
    g_hChkDocs     = MakeCheck(hWnd, hInstance, L"Documents", IDC_CHK_DOCUMENTS, true);
    g_hChkImages   = MakeCheck(hWnd, hInstance, L"Images", IDC_CHK_IMAGES, true);
    g_hChkApps     = MakeCheck(hWnd, hInstance, L"Apps", IDC_CHK_APPS, true);
    g_hChkWeb      = MakeCheck(hWnd, hInstance, L"Web pages", IDC_CHK_WEB, true);
    g_hChkDetailed = MakeCheck(hWnd, hInstance, L"Detailed", IDC_CHK_DETAILED, false);
    g_hChkRaw      = MakeCheck(hWnd, hInstance, L"Raw JSON", IDC_CHK_RAW_JSON, false);

    g_hBtnActivity = MakeButton(hWnd, hInstance, L"Show Activity", IDB_SHOW_ACTIVITY);
    g_hBtnContext  = MakeButton(hWnd, hInstance, L"Summarize Context", IDB_SUMMARIZE_CONTEXT);
    g_hBtnHistory  = MakeButton(hWnd, hInstance, L"Context History", IDB_CONTEXT_HISTORY);
    g_hEditSearch  = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
        0, 0, 0, 0, hWnd, (HMENU)IDC_EDIT_SEARCH, hInstance, nullptr);
    SendMessageW(g_hEditSearch, WM_SETFONT, (WPARAM)g_hFontUI, TRUE);
    SendMessageW(g_hEditSearch, EM_SETCUEBANNER, TRUE, (LPARAM)L"Search names and summaries...");
    SendMessageW(g_hEditSearch, EM_LIMITTEXT, 256, 0);
    SetWindowSubclass(g_hEditSearch, SearchEditProc, 1, 0);
    g_hBtnSearch   = MakeButton(hWnd, hInstance, L"Search", IDB_SEARCH);

    g_hResponseLabel = MakeLabel(hWnd, hInstance, L"Results");
    g_hResponse = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
        0, 0, 0, 0, hWnd, (HMENU)IDC_RESPONSE, hInstance, nullptr);
    SendMessageW(g_hResponse, WM_SETFONT, (WPARAM)g_hFontUI, TRUE);
    SendMessageW(g_hResponse, EM_SETLIMITTEXT, 0, 0);
    SetWindowTextW(g_hResponse,
        L"Choose a time window, then:\r\n\r\n"
        L"  \x2022 Show Activity - what you worked on, with a short summary of each document, image, app and web page.\r\n"
        L"  \x2022 Summarize Context - an overview of the whole period, written from those summaries.\r\n"
        L"  \x2022 Context History - the hourly and on-demand overviews WARP has kept.\r\n"
        L"  \x2022 Search - find items by name or by what their summary says.\r\n\r\n"
        L"Summaries are written by an AI model that runs only on this PC, on a single processor core.");

    LayoutControls(hWnd);
}

// ---------- Position controls based on client size ----------
void LayoutControls(HWND hWnd)
{
    RECT rc;
    GetClientRect(hWnd, &rc);
    const int W = rc.right - rc.left, H = rc.bottom - rc.top;
    const int pad = 16, gap = 8, buttonH = 30;

    // Header: title on the left, buttons on the right.
    int x = W - pad;
    const struct { HWND h; int w; } header[] = { { g_hBtnTheme, 110 }, { g_hBtnClear, 120 }, { g_hBtnStatus, 90 } };
    for (const auto& b : header)
    {
        x -= b.w;
        MoveWindow(b.h, x, pad, b.w, buttonH, TRUE);
        x -= gap;
    }
    MoveWindow(g_hStatusLabel, pad, pad, (std::max)(100, x - pad), buttonH, TRUE);

    // Controls below the separator (drawn at y = 52 by WM_ERASEBKGND), left to right, wrapping.
    const int rowH = 30;
    int y = 66, cx = pad;
    auto place = [&](HWND h, int w, int height, int gapBefore, bool newRow)
    {
        if (newRow || (cx > pad && cx + gapBefore + w > W - pad))
        {
            cx = pad;
            y += rowH + 10;
        }
        else if (cx > pad) cx += gapBefore;
        // A combo box's height includes its drop-down list; centre on the visible part.
        MoveWindow(h, cx, y + (rowH - (std::min)(height, 26)) / 2, w, height, TRUE);
        cx += w;
    };
    place(g_hWindowLabel, 82, 26, 0, false);
    place(g_hWindowCombo, 150, 320, 4, false);
    place(g_hKindsLabel, 54, 26, 28, false);
    place(g_hChkDocs, 100, 26, 4, false);
    place(g_hChkImages, 76, 26, 8, false);
    place(g_hChkApps, 62, 26, 8, false);
    place(g_hChkWeb, 96, 26, 8, false);
    place(g_hChkDetailed, 84, 26, 28, false);
    place(g_hChkRaw, 92, 26, 8, false);
    place(g_hBtnActivity, 130, buttonH, 0, true);
    place(g_hBtnContext, 160, buttonH, gap, false);
    place(g_hBtnHistory, 140, buttonH, gap, false);
    const int searchW = (std::max)(180, (std::min)(440, W - pad - cx - 28 - gap - 90));
    place(g_hEditSearch, searchW, 26, 28, false);
    place(g_hBtnSearch, 90, buttonH, gap, false);

    y += rowH + 14;
    MoveWindow(g_hResponseLabel, pad, y, 300, 20, TRUE);
    y += 24;
    MoveWindow(g_hResponse, pad, y, (std::max)(100, W - 2 * pad), (std::max)(60, H - y - pad), TRUE);
}

// ---------- Requests from the UI (run off the UI thread; the text is posted back) ----------
// WM_QUERY_RESULT: lParam = new wchar_t[] (the window deletes it), wParam = 1 for monospace (raw JSON).
static const UINT WM_QUERY_RESULT = WM_USER + 50;

namespace
{
    std::wstring W(const std::string& s) { return WarpJson::Utf8ToWide(s); }

    std::wstring LocalTime(int64_t ms, const wchar_t* format)
    {
        if (ms <= 0) return std::wstring();
        const time_t t = (time_t)(ms / 1000);
        struct tm lt = {};
        if (localtime_s(&lt, &t) != 0) return std::wstring();
        wchar_t buf[96] = {};
        wcsftime(buf, 96, format, &lt);
        return buf;
    }

    std::wstring Duration(int64_t secs)
    {
        if (secs < 60) return std::to_wstring((std::max<int64_t>)(secs, 0)) + L" s";
        if (secs < 3600) return std::to_wstring(secs / 60) + L" min";
        if (secs < 2 * 86400)
        {
            const int64_t m = (secs % 3600) / 60;
            return std::to_wstring(secs / 3600) + L" h" + (m ? L" " + std::to_wstring(m) + L" min" : std::wstring());
        }
        return std::to_wstring(secs / 86400) + L" days";
    }

    // "1 page read" / "3 pages read".
    std::wstring Count(int64_t n, const wchar_t* one, const wchar_t* many)
    {
        return std::to_wstring(n) + L" " + (n == 1 ? one : many);
    }

    std::wstring KindLabel(const std::string& kind)
    {
        if (kind == "document") return L"Document";
        if (kind == "image") return L"Image";
        if (kind == "app") return L"App";
        if (kind == "web") return L"Web page";
        return W(kind);
    }

    std::wstring WindowLabel(int64_t secs)
    {
        for (const WindowChoice& c : kWindows)
            if (c.secs == secs) return c.label;
        return L"Last " + Duration(secs);
    }

    // How a summary was produced, when it was not written by the model from the content.
    std::wstring MethodNote(const std::string& method)
    {
        if (method.empty() || method == "model") return std::wstring();
        if (method == "catalog") return L" [app catalog]";
        if (method == "metadata") return L" [from name and type - content not read]";
        if (method == "extractive") return L" [excerpt - model unavailable]";
        if (method == "mixed") return L" [partly written by the model]";
        return L" [" + W(method) + L"]";
    }

    // "WINWORD.EXE" -> "Microsoft Word" when the catalog knows the app.
    std::wstring AppName(const std::string& exe)
    {
        if (exe.empty()) return std::wstring();
        if (const AppCatalog::Entry* e = AppCatalog::FindByExe(W(exe))) return W(e->name);
        return W(exe);
    }

    std::wstring Verb(const std::string& action)
    {
        static const std::map<std::string, const wchar_t*> verbs = {
            { "open", L"opened" }, { "read", L"opened" }, { "modify", L"edited" }, { "write", L"edited" },
            { "create", L"created" }, { "rename", L"renamed" }, { "delete", L"deleted" }, { "launch", L"launched" },
            { "visit", L"visited" }, { "print", L"printed" } };
        auto it = verbs.find(action);
        return it == verbs.end() ? W(action) : it->second;
    }

    // Pretty JSON (escape-aware) for the raw view.
    std::string PrettyJson(const std::string& s)
    {
        std::string out;
        out.reserve(s.size() * 2);
        int indent = 0;
        bool inString = false, escape = false;
        auto newline = [&]() { out += "\r\n"; out.append((size_t)(std::max)(indent, 0) * 2, ' '); };
        for (size_t i = 0; i < s.size(); ++i)
        {
            const char c = s[i];
            if (inString)
            {
                out += c;
                if (escape) escape = false;
                else if (c == '\\') escape = true;
                else if (c == '"') inString = false;
                continue;
            }
            switch (c)
            {
            case '"': inString = true; out += c; break;
            case '{': case '[':
            {
                const char close = c == '{' ? '}' : ']';
                size_t j = i + 1;
                while (j < s.size() && (s[j] == ' ' || s[j] == '\t' || s[j] == '\r' || s[j] == '\n')) ++j;
                if (j < s.size() && s[j] == close) { out += c; out += close; i = j; break; }   // empty: one line
                out += c;
                ++indent;
                newline();
                break;
            }
            case '}': case ']': --indent; newline(); out += c; break;
            case ',': out += c; newline(); break;
            case ':': out += ": "; break;
            case ' ': case '\t': case '\r': case '\n': break;
            default: out += c;
            }
        }
        return out;
    }

    // Appends "  // 2026-12-17 10:42:05" (local time) to timestamp members of pretty JSON: keys ending in
    // "_ms" holding Unix milliseconds, and "now" / "*_utc" / "paused_until" holding Unix seconds.
    std::string AnnotateTimestamps(const std::string& pretty)
    {
        std::string out;
        out.reserve(pretty.size() + pretty.size() / 4);
        size_t start = 0;
        for (;;)
        {
            size_t end = pretty.find("\r\n", start);
            const bool last = end == std::string::npos;
            if (last) end = pretty.size();
            std::string line = pretty.substr(start, end - start);
            const size_t q1 = line.find('"');
            const size_t q2 = q1 == std::string::npos ? q1 : line.find('"', q1 + 1);
            if (q2 != std::string::npos && q2 + 1 < line.size() && line[q2 + 1] == ':')
            {
                const std::string key = line.substr(q1 + 1, q2 - q1 - 1);
                size_t vp = q2 + 2;
                while (vp < line.size() && line[vp] == ' ') ++vp;
                size_t ve = vp;
                while (ve < line.size() && line[ve] >= '0' && line[ve] <= '9') ++ve;
                if (ve > vp && (ve == line.size() || line[ve] == ','))
                {
                    const int64_t v = _strtoi64(line.c_str() + vp, nullptr, 10);
                    const bool msKey = key.size() > 3 && key.compare(key.size() - 3, 3, "_ms") == 0;
                    const bool secKey = key == "now" || key == "paused_until" ||
                                        (key.size() > 4 && key.compare(key.size() - 4, 4, "_utc") == 0);
                    int64_t ms = 0;
                    if (msKey && v >= 1000000000000LL && v < 100000000000000LL) ms = v;
                    else if (secKey && v >= 1000000000LL && v < 100000000000LL) ms = v * 1000;
                    if (ms)
                    {
                        const std::wstring ts = LocalTime(ms, L"%Y-%m-%d %H:%M:%S");
                        if (!ts.empty()) line += "  // " + WarpJson::WideToUtf8(ts);
                    }
                }
            }
            out += line;
            if (last) break;
            out += "\r\n";
            start = end + 2;
        }
        return out;
    }

    // ---- readable views ----
    std::wstring RenderActivity(const WarpJson::Value& v, int64_t windowSecs, bool detailed)
    {
        // Consecutive events of the same item (newest first) are shown as one entry.
        struct Entry
        {
            std::string key, kind, state, brief, detailedText, method;
            std::wstring display, app;
            std::vector<std::wstring> verbs;
            int64_t lastMs = 0, activeSecs = 0;
            bool summarized = false;
        };
        std::vector<Entry> entries;
        size_t events = 0;
        for (const WarpJson::Value& r : v.get("activities").items())
        {
            ++events;
            const WarpJson::Value& subject = r.get("subject");
            const std::string key = subject.get("key").asString();
            if (entries.empty() || entries.back().key != key)
            {
                entries.emplace_back();
                Entry& e = entries.back();
                e.key = key;
                e.kind = subject.get("kind").asString();
                e.state = subject.get("state").asString();
                e.display = W(subject.get("display").asString());
                e.lastMs = r.get("end_ms").asInt64(0);
            }
            Entry& e = entries.back();
            const std::string action = r.get("action").asString();
            if (action == "focus") e.activeSecs += (std::max<int64_t>)(0, r.get("active_secs").asInt64(0));
            else
            {
                const std::wstring verb = Verb(action);
                if (std::find(e.verbs.begin(), e.verbs.end(), verb) == e.verbs.end()) e.verbs.push_back(verb);
            }
            if (e.app.empty() && e.kind != "app" && r.get("type").asString() == "focus") e.app = AppName(r.get("app").asString());
            const WarpJson::Value& summary = r.get("summary");
            if (!e.summarized && summary.isObject())
            {
                e.summarized = true;
                e.brief = summary.get("brief").asString();
                e.detailedText = summary.get("detailed").asString();
                e.method = summary.get("method").asString();
            }
        }
        std::wstring out = L"Activity \x2014 " + WindowLabel(windowSecs);
        if (entries.empty())
            return out + L"\r\n\r\nNothing was recorded in this period (or everything was excluded, private or deleted).";
        out += L"  \x00B7  " + std::to_wstring(entries.size()) + (entries.size() == 1 ? L" item" : L" items") + L" from " +
               std::to_wstring(events) + (events == 1 ? L" event" : L" events") + L"\r\n";
        std::wstring day;
        for (const Entry& e : entries)
        {
            const std::wstring d = LocalTime(e.lastMs, L"%A, %d %B");
            if (d != day)
            {
                out += L"\r\n" + d + L"\r\n";
                day = d;
            }
            out += L"\r\n  " + LocalTime(e.lastMs, L"%H:%M") + L"   " + KindLabel(e.kind) + L"  \x00B7  " + e.display + L"\r\n";
            std::wstring what;
            for (const std::wstring& verb : e.verbs) what += (what.empty() ? L"" : L", ") + verb;
            if (e.activeSecs > 0) what += (what.empty() ? L"used " : L", used ") + Duration(e.activeSecs);
            if (!e.app.empty()) what += (what.empty() ? L"in " : L" in ") + e.app;
            if (!what.empty()) out += L"            " + what + L"\r\n";
            if (!e.summarized)
                out += e.state == "skipped" ? L"            (not summarized - excluded)\r\n" : L"            (summary pending)\r\n";
            else
            {
                out += L"            " + W(e.brief) + MethodNote(e.method) + L"\r\n";
                if (detailed && !e.detailedText.empty() && e.detailedText != e.brief)
                    out += L"            " + W(e.detailedText) + L"\r\n";
            }
        }
        if (!v.get("next_cursor").isNull())
            out += L"\r\nShowing the most recent " + std::to_wstring(events) + L" events - choose a shorter window to see the rest.\r\n";
        return out;
    }

    std::wstring RenderContext(const WarpJson::Value& v, int64_t windowSecs)
    {
        const WarpJson::Value& c = v.get("context");
        const std::string status = c.get("status").asString();
        std::wstring out = L"Context \x2014 " + WindowLabel(windowSecs) + L"\r\n";
        if (status == "empty") return out + L"\r\nNo activity was recorded in this period.";
        if (status == "paused") return out + L"\r\nRecording and summarizing are paused. Resume from the tray menu.";
        if (status == "unavailable")
            return out + L"\r\nContext summaries are unavailable (summaries are turned off, or WARP is still starting).";
        const std::string method = c.get("method").asString();
        std::wstring meta;
        if (method == "model" || method == "mixed") meta = L"Written by " + W(c.get("model").asString());
        else meta = L"Assembled from the item summaries (the model did not write this one)";
        if (c.get("generated_ms").asInt64(0) > 0) meta += L" at " + LocalTime(c.get("generated_ms").asInt64(0), L"%H:%M");
        if (c.get("cached").asBool(false)) meta += L" (cached)";
        out += meta + L"\r\n";
        if (status == "pending")
            out += L"\r\nStill summarizing in the background - try again in a minute. Preliminary summary:\r\n";
        else if (c.get("pending_items").asInt64(0) > 0)
            out += L"\r\n" + Count(c.get("pending_items").asInt64(0), L"item is", L"items are") +
                   L" still being summarized; the summary will improve when they are done.\r\n";
        out += L"\r\nIn brief\r\n  " + W(c.get("brief").asString()) + L"\r\n";
        out += L"\r\nIn detail\r\n  " + W(c.get("detailed").asString()) + L"\r\n";
        const auto& items = c.get("items").items();
        if (!items.empty())
        {
            out += L"\r\nBased on " + std::to_wstring(items.size()) + (items.size() == 1 ? L" item" : L" items") + L"\r\n";
            for (const WarpJson::Value& i : items)
            {
                std::wstring use;
                auto add = [&use](int64_t n, const wchar_t* one, const wchar_t* many)
                {
                    if (n <= 0) return;
                    use += (use.empty() ? L"" : L", ") + (n == 1 ? std::wstring(one) : std::to_wstring(n) + L" " + many);
                };
                if (i.get("active_secs").asInt64(0) > 0) use = Duration(i.get("active_secs").asInt64(0));
                add(i.get("opens").asInt64(0), L"opened", L"opens");
                add(i.get("edits").asInt64(0), L"edited", L"edits");
                add(i.get("visits").asInt64(0), L"visited", L"visits");
                add(i.get("launches").asInt64(0), L"launched", L"launches");
                out += L"  \x2022 " + KindLabel(i.get("kind").asString()) + L"  \x00B7  " + W(i.get("display").asString());
                if (!use.empty()) out += L"  (" + use + L")";
                out += L"\r\n";
                if (i.get("summary_status").asString() == "ready") out += L"      " + W(i.get("brief").asString()) + L"\r\n";
                else out += L"      (summary pending)\r\n";
            }
        }
        return out;
    }

    std::wstring RenderHistory(const WarpJson::Value& v)
    {
        const auto& rows = v.get("summaries").items();
        std::wstring out = L"Context history";
        if (rows.empty()) return out + L"\r\n\r\nNo context summaries yet. WARP writes one every hour and whenever one is requested.";
        out += L"  \x00B7  " + Count((int64_t)rows.size(), L"summary", L"summaries") + L", newest first\r\n";
        std::wstring day;
        for (const WarpJson::Value& r : rows)
        {
            const int64_t s = r.get("start_ms").asInt64(0), e = r.get("end_ms").asInt64(0);
            const std::wstring d = LocalTime(e, L"%A, %d %B");
            if (d != day)
            {
                out += L"\r\n" + d + L"\r\n";
                day = d;
            }
            const std::string kind = r.get("kind").asString();
            out += L"\r\n  " + LocalTime(s, L"%H:%M") + L"\x2013" + LocalTime(e, L"%H:%M") + L"   " +
                   (kind == "hourly" ? L"Hourly digest" : L"On demand") + L"  \x00B7  " + Count(r.get("item_count").asInt64(0), L"item", L"items") +
                   MethodNote(r.get("method").asString()) + L"\r\n";
            out += L"            " + W(r.get("brief").asString()) + L"\r\n";
        }
        return out;
    }

    std::wstring RenderSearch(const WarpJson::Value& v, const std::wstring& query, bool detailed)
    {
        const auto& rows = v.get("results").items();
        std::wstring out = L"Search \x201C" + query + L"\x201D";
        if (rows.empty()) return out + L"\r\n\r\nNo matching items.";
        out += L"  \x00B7  " + std::to_wstring(rows.size()) + (rows.size() == 1 ? L" result" : L" results") + L"\r\n";
        for (const WarpJson::Value& r : rows)
        {
            const WarpJson::Value& s = r.get("subject");
            out += L"\r\n  " + KindLabel(s.get("kind").asString()) + L"  \x00B7  " + W(s.get("display").asString()) +
                   L"   (last used " + LocalTime(s.get("last_seen_ms").asInt64(0), L"%a %d %b %H:%M") + L")\r\n";
            if (!s.get("locator").asString().empty() && s.get("locator").asString() != s.get("display").asString())
                out += L"      " + W(s.get("locator").asString()) + L"\r\n";
            const WarpJson::Value& m = r.get("summary");
            if (!m.isObject()) out += L"      (summary pending)\r\n";
            else
            {
                out += L"      " + W(m.get("brief").asString()) + MethodNote(m.get("method").asString()) + L"\r\n";
                if (detailed && m.get("detailed").asString() != m.get("brief").asString())
                    out += L"      " + W(m.get("detailed").asString()) + L"\r\n";
            }
        }
        return out;
    }

    std::wstring RenderStatus(const WarpJson::Value& v)
    {
        std::wstring out = L"WARP " + W(v.get("version").asString()) + L"  \x00B7  up " + Duration(v.get("uptime_secs").asInt64(0));
        if (v.get("paused").asBool(false))
        {
            const int64_t until = v.get("paused_until").asInt64(0);
            out += until >= 4102444800LL ? L"  \x00B7  paused" : L"  \x00B7  paused until " + LocalTime(until * 1000, L"%a %H:%M");
        }
        else out += L"  \x00B7  recording";
        out += L"\r\n\r\n";

        const WarpJson::Value& cpu = v.get("cpu");
        if (cpu.isObject())
        {
            if (cpu.get("limited").asBool(false))
                out += L"Processor: WARP and its workers are limited to one logical processor (#" +
                       std::to_wstring(cpu.get("processor").asInt64(0)) + L" of " + std::to_wstring(cpu.get("system_processors").asInt64(0)) +
                       L", " + W(cpu.get("selection").asString()) + L")\r\n";
            else out += L"Processor: the single-processor limit could not be applied - summarizing is disabled\r\n";
        }

        const WarpJson::Value& s = v.get("summaries");
        if (s.isObject())
        {
            out += L"Summaries: ";
            if (!s.get("enabled").asBool(false)) out += L"turned off";
            else
            {
                out += (s.get("model").asString().empty() ? std::wstring(L"no model") : W(s.get("model").asString())) + L" (" +
                       W(s.get("model_state").asString()) + L")";
                if (s.get("blocked_on_battery").asBool(false)) out += L", waiting for AC power";
            }
            out += L"\r\n   " + std::to_wstring(s.get("summarized").asInt64(0)) + L" written by the model, " +
                   std::to_wstring(s.get("catalog_hits").asInt64(0)) + L" from the app catalog, " +
                   std::to_wstring(s.get("fallbacks").asInt64(0)) + L" from metadata, " +
                   Count(s.get("failures").asInt64(0), L"failure", L"failures") + L", " +
                   Count(s.get("context_summaries").asInt64(0), L"context summary", L"context summaries") + L"\r\n";
            out += L"   Queue: " + std::to_wstring(s.get("queued").asInt64(0)) + L" (" + std::to_wstring(s.get("queued_fresh").asInt64(0)) +
                   L" new, " + std::to_wstring(s.get("queued_backlog").asInt64(0)) + L" backlog)";
            if (!s.get("current_job").asString().empty()) out += L"  \x00B7  now: " + W(s.get("current_job").asString());
            out += L"\r\n";
            if (!s.get("unavailable_reason").asString().empty()) out += L"   Unavailable: " + W(s.get("unavailable_reason").asString()) + L"\r\n";
            const WarpJson::Value& w = s.get("workers");
            if (w.get("inference_pid").asInt64(0) || w.get("content_pid").asInt64(0))
            {
                out += L"   Workers:";
                if (w.get("inference_pid").asInt64(0))
                    out += L" model pid " + std::to_wstring(w.get("inference_pid").asInt64(0)) + L" (" + W(w.get("inference_integrity").asString()) +
                           L" integrity, peak " + std::to_wstring(w.get("inference_peak_commit_bytes").asInt64(0) >> 20) + L" MB)";
                if (w.get("content_pid").asInt64(0))
                    out += L"  content pid " + std::to_wstring(w.get("content_pid").asInt64(0)) + L" (" + W(w.get("content_integrity").asString()) + L" integrity)";
                out += L"\r\n";
            }
            if (!s.get("last_error").asString().empty()) out += L"   Last problem: " + W(s.get("last_error").asString()) + L"\r\n";
        }

        const WarpJson::Value& st = v.get("store");
        if (st.isObject())
            out += L"Storage: " + Count(st.get("subjects").asInt64(0), L"item", L"items") + L", " +
                   Count(st.get("summaries").asInt64(0), L"summary", L"summaries") + L", " +
                   Count(st.get("context_summaries").asInt64(0), L"context summary", L"context summaries") + L"  \x00B7  " +
                   std::to_wstring((st.get("db_bytes").asInt64(0) + st.get("wal_bytes").asInt64(0)) >> 20) + L" MB  \x00B7  kept " +
                   std::to_wstring(st.get("raw_retention_days").asInt64(0)) + L" days (events) / " +
                   std::to_wstring(st.get("summary_retention_days").asInt64(0)) + L" days (summaries)\r\n";

        const WarpJson::Value& cap = v.get("capture");
        if (cap.isObject())
        {
            auto mark = [](bool enabled, bool ok) { return !enabled ? std::wstring(L"off") : ok ? std::wstring(L"\x2713") : std::wstring(L"\x2717"); };
            const WarpJson::Value& f = cap.get("files");
            const WarpJson::Value& l = cap.get("launches");
            const WarpJson::Value& web = cap.get("web");
            out += L"Capture: files " + mark(f.get("enabled").asBool(false), f.get("etw_running").asBool(false) || f.get("usn_running").asBool(false)) +
                   L"  \x00B7  launches " + mark(l.get("enabled").asBool(false), l.get("etw_running").asBool(false)) +
                   L"  \x00B7  web " + mark(web.get("enabled").asBool(false), web.get("running").asBool(false) && web.get("uia_available").asBool(false)) +
                   L" (" + Count(web.get("page_texts").asInt64(0), L"page read", L"pages read") + L")" +
                   L"  \x00B7  focus " + mark(cap.get("focus_enabled").asBool(false), true) + L"\r\n";
        }
        const WarpJson::Value& p = v.get("presence");
        if (p.isObject()) out += L"Presence: " + W(p.get("state").asString()) + L"\r\n";
        out += L"\r\nTick \"Raw JSON\" for every detail.";
        return out;
    }

    int64_t SelectedWindowSecs()
    {
        const int sel = (int)SendMessageW(g_hWindowCombo, CB_GETCURSEL, 0, 0);
        return sel >= 0 && sel < (int)(sizeof(kWindows) / sizeof(kWindows[0])) ? kWindows[sel].secs : kWindows[kDefaultWindow].secs;
    }

    // "kinds": the checked item types (all when none is checked).
    void WriteKinds(WarpJson::Writer& w)
    {
        const struct { HWND h; const char* kind; } boxes[] = {
            { g_hChkDocs, "document" }, { g_hChkImages, "image" }, { g_hChkApps, "app" }, { g_hChkWeb, "web" } };
        int checked = 0;
        for (const auto& b : boxes) if (SendMessageW(b.h, BM_GETCHECK, 0, 0) == BST_CHECKED) ++checked;
        w.Key("kinds").BeginArray();
        for (const auto& b : boxes)
            if (!checked || SendMessageW(b.h, BM_GETCHECK, 0, 0) == BST_CHECKED) w.String(std::string(b.kind));
        w.EndArray();
    }
}

void SendApiQuery(HWND hWnd, const std::string& jsonRequest, ResultRenderer render, const wchar_t* busyText)
{
    const bool raw = !render || SendMessageW(g_hChkRaw, BM_GETCHECK, 0, 0) == BST_CHECKED;
    SendMessageW(g_hResponse, WM_SETFONT, (WPARAM)g_hFontUI, FALSE);
    SetWindowTextW(g_hResponse, busyText ? busyText : L"Working...");
    std::thread([hWnd, jsonRequest, render, raw]() {
        std::wstring text;
        bool mono = false;
        if (!g_subsystemsUp.load())
            text = L"WARP is still starting up - try again in a moment.";
        else
        {
            const std::string response = g_api.Handle(jsonRequest, ApiClient::InProcess());
            const WarpJson::ParseResult pr = WarpJson::Parse(response);
            if (raw || !pr.ok)
            {
                text = W(AnnotateTimestamps(PrettyJson(response)));
                mono = true;
            }
            else if (!pr.value.get("ok").asBool(false))
                text = L"Error: " + W(pr.value.get("error").get("message").asString()) + L" (" +
                       W(pr.value.get("error").get("code").asString()) + L")";
            else
                text = render(pr.value);
        }
        wchar_t* copy = new wchar_t[text.size() + 1];
        wmemcpy(copy, text.c_str(), text.size() + 1);
        if (!PostMessageW(hWnd, WM_QUERY_RESULT, mono ? 1 : 0, (LPARAM)copy)) delete[] copy;
    }).detach();
}

void OnViewButton(HWND hWnd, int id)
{
    const int64_t secs = SelectedWindowSecs();
    const bool detailed = SendMessageW(g_hChkDetailed, BM_GETCHECK, 0, 0) == BST_CHECKED;
    std::string req;
    WarpJson::Writer w(req);
    if (id == IDB_SHOW_ACTIVITY)
    {
        w.BeginObject().KV("op", "QueryActivity").KV("window_secs", secs).KV("limit", 400).KV("include_detailed", detailed);
        WriteKinds(w);
        w.EndObject();
        SendApiQuery(hWnd, req, [secs, detailed](const WarpJson::Value& v) { return RenderActivity(v, secs, detailed); },
                     L"Loading activity...");
    }
    else if (id == IDB_SUMMARIZE_CONTEXT)
    {
        w.BeginObject().KV("op", "GetContextSummary").KV("window_secs", secs).KV("wait_ms", 120000).KV("include_items", true);
        WriteKinds(w);
        w.EndObject();
        SendApiQuery(hWnd, req, [secs](const WarpJson::Value& v) { return RenderContext(v, secs); },
                     L"Summarizing this period...\r\n\r\nA new summary can take a minute or two: the model runs on a single processor core.");
    }
    else if (id == IDB_CONTEXT_HISTORY)
    {
        w.BeginObject().KV("op", "ListContextSummaries").KV("window_secs", (std::max<int64_t>)(secs, 86400)).KV("limit", 200).EndObject();
        SendApiQuery(hWnd, req, [](const WarpJson::Value& v) { return RenderHistory(v); }, L"Loading context history...");
    }
    else if (id == IDB_SEARCH)
    {
        wchar_t buf[300] = {};
        GetWindowTextW(g_hEditSearch, buf, 300);
        std::wstring q = buf;
        while (!q.empty() && iswspace(q.back())) q.pop_back();
        while (!q.empty() && iswspace(q.front())) q.erase(q.begin());
        if (q.empty())
        {
            SetWindowTextW(g_hResponse, L"Type a name or a topic to search for.");
            return;
        }
        w.BeginObject().KV("op", "SearchActivity").KV("query", q).KV("limit", 50);
        WriteKinds(w);
        w.EndObject();
        SendApiQuery(hWnd, req, [q, detailed](const WarpJson::Value& v) { return RenderSearch(v, q, detailed); }, L"Searching...");
    }
    else if (id == IDB_SHOW_STATUS)
        SendApiQuery(hWnd, "{\"op\":\"GetStatus\"}", [](const WarpJson::Value& v) { return RenderStatus(v); }, L"Reading status...");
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
        {
            RestoreFromTray(hWnd);
            OnViewButton(hWnd, IDB_SHOW_STATUS);
        }
        else if (wmId == IDM_TRAY_PAUSE_1H)
            SetCapturePaused((int64_t)time(nullptr) + 3600);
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
        }
        else if (wmId == IDM_TRAY_RESUME)
            SetCapturePaused(0);
        else if (wmId == IDM_TRAY_PURGE_15M)
            PurgeRecent(hWnd, 15 * 60, L"the last 15 minutes");
        else if (wmId == IDM_TRAY_PURGE_1H)
            PurgeRecent(hWnd, 3600, L"the last hour");
        else if (wmId == IDM_TRAY_PURGE_TODAY)
        {
            time_t now = time(nullptr);
            struct tm lt = {};
            localtime_s(&lt, &now);
            lt.tm_hour = 0;
            lt.tm_min = 0;
            lt.tm_sec = 0;
            PurgeRecent(hWnd, (int64_t)now - (int64_t)mktime(&lt), L"today");
        }
        else if (wmId == IDM_TRAY_PURGE_ALL)
            ClearHistory(hWnd);
        else if (wmId == IDB_SHOW_ACTIVITY || wmId == IDB_SUMMARIZE_CONTEXT || wmId == IDB_CONTEXT_HISTORY ||
                 wmId == IDB_SEARCH || wmId == IDB_SHOW_STATUS)
            OnViewButton(hWnd, wmId);
        else if (wmId == IDB_TOGGLE_THEME)
            ToggleTheme(hWnd);
        else if (wmId == IDB_CLEAR_HISTORY)
            ClearHistory(hWnd);
        else
            return DefWindowProc(hWnd, message, wParam, lParam);
    }
    break;

    case WM_QUERY_RESULT:
    {
        wchar_t* text = (wchar_t*)lParam;
        if (text)
        {
            SendMessageW(g_hResponse, WM_SETFONT, (WPARAM)(wParam ? g_hFontMono : g_hFontUI), FALSE);
            SetWindowTextW(g_hResponse, text);
            delete[] text;
        }
    }
    break;

    case WM_DRAWITEM:
    {
        LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lParam;
        if (dis->CtlType == ODT_BUTTON)
        {
            DrawModernButton(dis);
            return TRUE;
        }
    }
    break;

    case WM_CTLCOLORSTATIC:
    {
        HDC hdc = (HDC)wParam;
        SetTextColor(hdc, g_theme.text);
        SetBkColor(hdc, g_theme.bg);
        return (LRESULT)g_hBrBg;
    }

    case WM_CTLCOLOREDIT:
    {
        HDC hdc = (HDC)wParam;
        HWND hCtl = (HWND)lParam;
        if (hCtl == g_hResponse)
        {
            SetTextColor(hdc, g_theme.responseText);
            SetBkColor(hdc, g_theme.response);
            return (LRESULT)g_hBrResponse;
        }
        // Search box
        SetTextColor(hdc, g_theme.text);
        SetBkColor(hdc, g_theme.panel);
        return (LRESULT)g_hBrPanel;
    }

    case WM_ERASEBKGND:
    {
        HDC hdc = (HDC)wParam;
        RECT rc;
        GetClientRect(hWnd, &rc);
        FillRect(hdc, &rc, g_hBrBg);

        // Draw accent separator line below status text
        HPEN hPen = CreatePen(PS_SOLID, 2, g_theme.separator);
        HPEN hOld = (HPEN)SelectObject(hdc, hPen);
        int y = 52;
        MoveToEx(hdc, 16, y, nullptr);
        LineTo(hdc, rc.right - 16, y);
        SelectObject(hdc, hOld);
        DeleteObject(hPen);
        return 1;
    }

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED)
            LayoutControls(hWnd);
        break;

    case WM_GETMINMAXINFO:
    {
        LPMINMAXINFO mmi = (LPMINMAXINFO)lParam;
        mmi->ptMinTrackSize.x = 760;
        mmi->ptMinTrackSize.y = 480;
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

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        BeginPaint(hWnd, &ps);
        EndPaint(hWnd, &ps);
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

void ToggleTheme(HWND hWnd)
{
    g_isDarkMode = !g_isDarkMode;
    g_theme = g_isDarkMode ? THEME_DARK : THEME_LIGHT;
    RecreateThemeBrushes();

    // Update toggle button label
    SetWindowTextW(g_hBtnTheme, g_isDarkMode ? L"Light Mode" : L"Dark Mode");

    // Force full repaint of main window and all children
    RedrawWindow(hWnd, nullptr, nullptr,
                 RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void ClearHistory(HWND hWnd)
{
    int result = MessageBoxW(hWnd,
        L"Are you sure you want to clear all activity history?\n\n"
        L"This permanently and securely deletes everything WARP has recorded "
        L"(activity, item summaries and context summaries).",
        L"WARP - Clear History",
        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);

    if (result == IDYES)
    {
        SetWindowTextW(g_hResponse, L"Clearing...");
        std::thread([hWnd]() {
            // PRIV-4: a secure wipe on the writer thread (secure_delete + WAL truncate + VACUUM); the
            // summary engine drops its queue and in-flight work (OnClearAll), so nothing is resurrected.
            bool ok = g_store.ClearAll();
            const wchar_t* msg = ok ? L"Activity history cleared." : L"Clearing failed - see the log for details.";
            size_t n = wcslen(msg) + 1;
            wchar_t* copy = new wchar_t[n];
            wcscpy_s(copy, n, msg);
            PostMessageW(hWnd, WM_QUERY_RESULT, 0, (LPARAM)copy);
        }).detach();
    }
}

void PurgeRecent(HWND hWnd, int64_t seconds, const wchar_t* label)
{
    std::wstring q = std::wstring(L"Delete everything WARP recorded during ") + label + L"?";
    if (MessageBoxW(hWnd, q.c_str(), L"WARP - Delete activity", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
        return;
    const int64_t now = (int64_t)time(nullptr);
    std::string req = "{\"op\":\"Purge\",\"start\":" + std::to_string(now - (std::max<int64_t>)(1, seconds)) +
                      ",\"end\":" + std::to_string(now + 60) + "}";
    RestoreFromTray(hWnd);
    SendApiQuery(hWnd, req, [](const WarpJson::Value& v) {
        return L"Deleted " + std::to_wstring(v.get("rows_deleted").asInt64(0)) + L" records and the summaries that depended on them.";
    }, L"Deleting...");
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

void RestoreFromTray(HWND hWnd)
{
    ShowWindow(hWnd, SW_SHOW);
    ShowWindow(hWnd, SW_SHOWMAXIMIZED);
    SetForegroundWindow(hWnd);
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
        if (Settings::Instance().IsExcludedPath(path)) return false;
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
        w.Key("cpu").BeginObject().KV("limited", g_cpu.applied && single).KV("processor", (int64_t)g_cpu.index)
         .KV("group", (int64_t)g_cpu.group).KV("affinity_mask", mask).KV("efficiency_class", (int64_t)g_cpu.efficiencyClass)
         .KV("heterogeneous", g_cpu.heterogeneous).KV("system_processors", (int64_t)g_cpu.systemProcessors)
         .KV("selection", g_cpu.reason).EndObject();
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

    g_subsystemsUp = true;
    g_capturePausedApplied = false;
    ApplyPauseState();
    CheckpointCoverage();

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
                DWORD_PTR liveMask = 0;
                if (g_cpu.applied && (!CpuLimit::Verify(&liveMask) || liveMask != g_cpu.mask))
                {
                    WARP_LOG_WARN("main", "processor affinity changed to 0x%llx; restoring 0x%llx",
                                  (unsigned long long)liveMask, (unsigned long long)g_cpu.mask);
                    CpuLimit::ApplyMask(g_cpu.mask);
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