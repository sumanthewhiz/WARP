#include "framework.h"
#include "SummaryEngine.h"
#include "ContentSketch.h"
#include "AppCatalog.h"
#include "ContentExtract.h"
#include "CpuLimit.h"
#include "EntityKey.h"
#include "Evidence.h"
#include "Json.h"
#include "Logger.h"
#include "Settings.h"
#include "WorkerIpc.h"

#include <shlobj.h>
#include <winver.h>
#include <algorithm>
#include <chrono>
#include <cmath>

#pragma comment(lib, "version.lib")

namespace
{
    int64_t NowMs() { return StoreUtil::NowMs(); }

    std::wstring ExeDir()
    {
        wchar_t buf[MAX_PATH * 2] = {};
        GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
        std::wstring p = buf;
        const size_t s = p.find_last_of(L'\\');
        return s == std::wstring::npos ? std::wstring() : p.substr(0, s);
    }

    bool FileExists(const std::wstring& p)
    {
        const DWORD a = GetFileAttributesW(p.c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }

    uint64_t FileBytes(const std::wstring& p)
    {
        WIN32_FILE_ATTRIBUTE_DATA d = {};
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
        return ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    }

    std::string U8(const std::wstring& w) { return WarpJson::WideToUtf8(w); }

    int UtcOffsetMinutes()
    {
        FILETIME utc, local;
        GetSystemTimeAsFileTime(&utc);
        if (!FileTimeToLocalFileTime(&utc, &local)) return 0;
        const int64_t u = ((int64_t)utc.dwHighDateTime << 32) | utc.dwLowDateTime;
        const int64_t l = ((int64_t)local.dwHighDateTime << 32) | local.dwLowDateTime;
        return (int)((l - u) / 600000000LL);
    }

    // "C:\Users\me\OneDrive\Docs\Plan.docx" -> "OneDrive\Docs" (profile-relative when possible).
    std::string ShortFolder(const std::wstring& path)
    {
        static const std::wstring profile = []()
        {
            PWSTR p = nullptr;
            std::wstring s;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &p)) && p) s = p;
            if (p) CoTaskMemFree(p);
            return s;
        }();
        const size_t slash = path.find_last_of(L"\\/");
        std::wstring folder = slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
        if (!profile.empty() && folder.size() > profile.size() && _wcsnicmp(folder.c_str(), profile.c_str(), profile.size()) == 0 &&
            folder[profile.size()] == L'\\')
            folder = folder.substr(profile.size() + 1);
        if (folder.size() > 120) folder = L"..." + folder.substr(folder.size() - 117);
        return U8(folder);
    }

    bool IsRemotePath(const std::wstring& path)
    {
        if (path.size() >= 2 && (path[0] == L'\\' || path[0] == L'/') && (path[1] == L'\\' || path[1] == L'/')) return true;
        if (path.size() < 3 || path[1] != L':') return false;
        const wchar_t root[4] = { path[0], L':', L'\\', 0 };
        const UINT type = GetDriveTypeW(root);
        return type == DRIVE_REMOTE || type == DRIVE_CDROM || type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN;
    }

    bool IsCloudPlaceholder(const WIN32_FILE_ATTRIBUTE_DATA& fad)
    {
        return (fad.dwFileAttributes & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0;
    }

    // Files whose content is never read: online-only cloud files (reading would download them), empty
    // files and network locations (reading may block). Returns the reason, or "" when it may be read.
    // The engine and the one-shot `--summarize-file` path share this rule.
    std::string NotReadReason(const WIN32_FILE_ATTRIBUTE_DATA& fad, const std::wstring& path)
    {
        if (IsCloudPlaceholder(fad)) return "cloud file is not available offline";
        if (fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0) return "empty file";
        if (IsRemotePath(path)) return "network location is not read";
        return std::string();
    }

    struct VersionInfo { std::wstring description, product, company, version; };

    VersionInfo ReadVersionInfo(const std::wstring& exe)
    {
        VersionInfo vi;
        DWORD handle = 0;
        const DWORD size = GetFileVersionInfoSizeExW(FILE_VER_GET_NEUTRAL, exe.c_str(), &handle);
        if (!size || size > (1u << 20)) return vi;
        std::vector<BYTE> buf(size);
        if (!GetFileVersionInfoExW(FILE_VER_GET_NEUTRAL, exe.c_str(), 0, size, buf.data())) return vi;
        struct LangCp { WORD lang, cp; }* tr = nullptr;
        UINT trLen = 0;
        std::vector<std::wstring> prefixes;
        if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&tr), &trLen) && tr)
            for (UINT i = 0; i < trLen / sizeof(LangCp) && i < 4; ++i)
            {
                wchar_t p[64];
                swprintf_s(p, L"\\StringFileInfo\\%04x%04x\\", tr[i].lang, tr[i].cp);
                prefixes.push_back(p);
            }
        prefixes.push_back(L"\\StringFileInfo\\040904b0\\");
        prefixes.push_back(L"\\StringFileInfo\\040904e4\\");
        auto get = [&](const wchar_t* name)
        {
            for (const std::wstring& pre : prefixes)
            {
                wchar_t* v = nullptr;
                UINT len = 0;
                if (VerQueryValueW(buf.data(), (pre + name).c_str(), reinterpret_cast<void**>(&v), &len) && v && len > 1)
                {
                    std::wstring s(v, wcsnlen(v, len));
                    while (!s.empty() && iswspace(s.back())) s.pop_back();
                    if (!s.empty()) return s.size() > 200 ? s.substr(0, 200) : s;
                }
            }
            return std::wstring();
        };
        vi.description = get(L"FileDescription");
        vi.product = get(L"ProductName");
        vi.company = get(L"CompanyName");
        vi.version = get(L"FileVersion");
        return vi;
    }

    std::string ScopeOf(uint32_t kinds)
    {
        kinds &= SUBJECT_ALL;
        if (!kinds || kinds == SUBJECT_ALL) return "all";
        std::string s;
        for (uint32_t bit : { SUBJECT_DOCUMENT, SUBJECT_IMAGE, SUBJECT_APP, SUBJECT_WEB })
            if (kinds & bit) { if (!s.empty()) s += ","; s += SubjectKindName(bit); }
        return s;
    }

    SummaryPrompts::Kind PromptKind(const std::string& kind)
    {
        SummaryPrompts::Kind k = SummaryPrompts::Kind::Document;
        SummaryPrompts::ParseKind(kind, k);
        return k;
    }

    // Activity worth describing in a context summary. Shell surfaces and momentary app flashes are left out.
    bool Significant(const WindowSubject& w)
    {
        if (w.subject.kind == "app")
        {
            const AppCatalog::Entry* e = AppCatalog::Find(w.subject.locator, w.subject.aumid);
            if (e && e->role == "system") return w.activeSecs >= 120;
            return w.activeSecs >= 20 || w.launches > 0;
        }
        return w.score >= 3;
    }

    // A browser or a document viewer used as itself (no window context): its pages / documents are the
    // activity, so beside them the app adds nothing but its catalog description.
    bool RedundantApp(const WindowSubject& w, bool havePages, bool haveFiles)
    {
        if (w.subject.kind != "app" || !w.subject.context.empty()) return false;
        const AppCatalog::Entry* e = AppCatalog::Find(w.subject.locator, w.subject.aumid);
        if (!e) return false;
        return (e->role == "browser" && havePages) || (e->role == "content" && haveFiles);
    }

    // Coverage first (the most significant item of each kind present), then by significance.
    std::vector<WindowSubject> Select(const std::vector<WindowSubject>& all, size_t maxItems)
    {
        bool havePages = false, haveFiles = false;
        for (const WindowSubject& w : all)
        {
            if (!Significant(w)) continue;
            havePages = havePages || w.subject.kind == "web";
            haveFiles = haveFiles || w.subject.kind == "document" || w.subject.kind == "image";
        }
        std::vector<WindowSubject> pool;
        for (const WindowSubject& w : all)
            if (Significant(w) && !RedundantApp(w, havePages, haveFiles)) pool.push_back(w);
        std::vector<WindowSubject> out;
        std::set<int64_t> taken;
        for (const char* kind : { "document", "web", "app", "image" })
            for (const WindowSubject& w : pool)
                if (w.subject.kind == kind) { if (out.size() < maxItems) { out.push_back(w); taken.insert(w.subject.id); } break; }
        for (const WindowSubject& w : pool)
        {
            if (out.size() >= maxItems) break;
            if (taken.insert(w.subject.id).second) out.push_back(w);
        }
        std::sort(out.begin(), out.end(), [](const WindowSubject& a, const WindowSubject& b)
        {
            if (a.score != b.score) return a.score > b.score;
            return a.subject.id < b.subject.id;
        });
        return out;
    }

    // Cache key of a context summary: the period length, the items and the summary version of each. The
    // order and the engagement (minutes of use, opens, ...) are left out on purpose: time spent growing by a
    // few minutes does not change what the period was about, so it must not cost a new summary.
    std::string Signature(const std::string& scope, int64_t windowMs, const std::vector<WindowSubject>& items)
    {
        std::vector<std::string> parts;
        for (const WindowSubject& w : items) parts.push_back(w.subject.key + "#" + std::to_string(w.subject.summaryId));
        std::sort(parts.begin(), parts.end());
        std::string s = scope + "|" + std::to_string(windowMs / 60000) + "|" + std::to_string(SummaryPrompts::kPromptVersion);
        for (const std::string& p : parts) s += "|" + p;
        return Evidence::Fingerprint(s).substr(0, 32);
    }

    // How old an overview of the same period length may be to stand in while a newer one is written:
    // a quarter of the period, between 3 minutes and 2 hours.
    int64_t StaleLimitMs(int64_t windowMs) { return (std::max)(3LL * 60000, (std::min)(windowMs / 4, 2LL * 3600000)); }
    // An overview of a period length is rewritten at most this often while an earlier one can be shown.
    constexpr int64_t kContextRewriteMs = 10 * 60000;

    SummaryPrompts::ContextInput ContextInputFor(int64_t startMs, int64_t endMs, const std::vector<WindowSubject>& items)
    {
        SummaryPrompts::ContextInput in;
        in.startMs = startMs;
        in.endMs = endMs;
        in.utcOffsetMinutes = UtcOffsetMinutes();
        for (const WindowSubject& w : items)
        {
            SummaryPrompts::ContextItem c;
            c.kind = PromptKind(w.subject.kind);
            c.name = U8(w.subject.display);
            c.brief = w.subject.brief;
            c.detailed = w.subject.detailed;
            if (w.subject.kind != "app" && !w.app.empty()) c.app = U8(w.app);
            c.activeSecs = w.activeSecs;
            c.opens = w.opens;
            c.edits = w.edits;
            c.visits = w.visits;
            c.launches = w.launches;
            in.items.push_back(std::move(c));
        }
        return in;
    }

    std::string ItemsJson(const std::vector<WindowSubject>& items)
    {
        std::string out;
        WarpJson::Writer w(out);
        w.BeginArray();
        for (const WindowSubject& i : items)
            w.BeginObject().KV("subject_key", i.subject.key).KV("kind", i.subject.kind).KV("display", i.subject.display)
             .KV("summary_id", i.subject.summaryId).KV("active_secs", i.activeSecs).KV("opens", i.opens).KV("edits", i.edits)
             .KV("visits", i.visits).KV("launches", i.launches).KV("score", i.score).EndObject();
        w.EndArray();
        return out;
    }

    // Content worker error codes -> the reason recorded with a metadata summary.
    std::string ExtractionReason(const std::string& code)
    {
        static const std::map<std::string, std::string> kReasons = {
            { "password_protected", "password protected" }, { "no_filter", "no text filter installed for this file type" },
            { "empty", "no text content" }, { "binary", "not a text file" }, { "too_large", "file too large" },
            { "placeholder", "cloud file is not available offline" }, { "access_denied", "access denied" },
            { "not_found", "file not available" }, { "read_failed", "content could not be read" },
            { "unsupported", "unsupported file type" }, { "no_codec", "no image codec installed for this format" },
            { "decode_failed", "image could not be decoded" }, { "bad_response", "content could not be read" } };
        auto it = kReasons.find(code);
        return it == kReasons.end() ? code : it->second;
    }

    // How long a visited page may take to deliver its text before it is summarized from its title.
    constexpr int64_t kPageTextWaitMs = 45000;
    // A page whose content changed is summarized again at most this often.
    constexpr int64_t kResummarizeMs = 30 * 60000;
    // An app window whose text changed is summarized again at most this often (a chat or a mailbox changes often).
    constexpr int64_t kAppResummarizeMs = 10 * 60000;
    // How long an app window's text waits for its subject: the window becomes a subject with its focus episode's
    // first stored row (the episode's first checkpoint, or its end).
    constexpr int64_t kAppSubjectWaitMs = 3 * 60000;

    // FILETIME (100 ns since 1601) -> UTC milliseconds since 1970 (0 if before 1970).
    int64_t FileTimeMs(uint64_t ft)
    {
        const uint64_t epoch = 116444736000000000ULL;
        return ft > epoch ? (int64_t)((ft - epoch) / 10000) : 0;
    }

    // The text read now is the content the current summary was written from (or a near-duplicate of it).
    bool SameAsSummarized(const SubjectInfo& s, const ContentSketch::Sketch& now)
    {
        ContentSketch::Sketch before;
        return !s.contentSketch.empty() && ContentSketch::Parse(s.contentSketch, before) && ContentSketch::SameContent(before, now);
    }

    // The summary of a known app: the shipped catalog text (no model involved).
    SummaryWrite CatalogSummary(const AppCatalog::Entry& e, const std::string& key, int64_t subjectId, int64_t triggerMs)
    {
        SummaryWrite w;
        w.subjectKey = key;
        w.subjectId = subjectId;
        w.fingerprint = "catalog:" + e.id + ":" + std::to_string(AppCatalog::Version());
        w.brief = e.brief;
        w.detailed = e.detailed;
        w.method = "catalog";
        w.source = "catalog";
        w.triggerMs = triggerMs;
        return w;
    }

    // The end of an app window's text within maxChars, from a line or word start: what is open in an app (the conversation,
    // the message, a terminal's newest output) comes after its navigation.
    std::wstring TailText(const std::wstring& text, size_t maxChars, bool& truncated)
    {
        truncated = text.size() > maxChars;
        if (!truncated) return text;
        size_t start = text.size() - maxChars;
        const size_t line = text.find(L'\n', start);
        if (line != std::wstring::npos && line - start < 300) start = line + 1;
        else
        {
            const size_t space = text.find(L' ', start);
            if (space != std::wstring::npos && space - start < 60) start = space + 1;
        }
        if (start < text.size() && text[start] >= 0xDC00 && text[start] <= 0xDFFF) ++start;
        return text.substr(start);
    }

    // An app window's summary from what its title says it showed, without the model ("Chat with A and B in
    // Microsoft Teams"). Replaced once the window's text has been read and summarized.
    SummaryWrite TitleSummary(const std::wstring& context, const std::wstring& locator, const std::wstring& aumid,
                              const std::string& key, int64_t subjectId, int64_t triggerMs)
    {
        const std::wstring app = ActivityStore::SubjectForApp(locator, aumid, std::wstring()).display;
        const SummaryPrompts::ItemSummary t = SummaryPrompts::TitleItem(WarpJson::WideToUtf8(app), WarpJson::WideToUtf8(context));
        SummaryWrite w;
        w.subjectKey = key;
        w.subjectId = subjectId;
        w.fingerprint = "title";
        w.brief = t.brief;
        w.detailed = t.detailed;
        w.method = "title";
        w.source = "title";
        w.triggerMs = triggerMs;
        return w;
    }

    bool KindEnabled(const SummaryEngine::Config& c, const std::string& kind)
    {
        if (kind == "document") return c.documents;
        if (kind == "image") return c.images;
        if (kind == "app") return c.apps;
        if (kind == "web") return c.web;
        return false;
    }

    std::string Hex16(uint64_t v)
    {
        char b[24];
        sprintf_s(b, "%llx", (unsigned long long)v);
        return b;
    }
}

struct SummaryEngine::ContextTask
{
    std::string signature, scope, kind = "window";
    int64_t startMs = 0, endMs = 0;
    uint32_t kinds = SUBJECT_ALL;
    std::vector<WindowSubject> brief, detailed;      // inputs
    bool done = false;
    bool interrupted = false;                        // cut short by a pause or shutdown; nothing was stored
    ContextSummaryRow row;
};

SummaryEngine::SummaryEngine() {}
SummaryEngine::~SummaryEngine() { Stop(); }

int64_t SummaryEngine::LocalHourStart(int64_t nowMs, int utcOffsetMinutes)
{
    const int64_t hour = 3600000;
    const int64_t local = nowMs + (int64_t)utcOffsetMinutes * 60000;
    return nowMs - ((local % hour) + hour) % hour;
}

bool SummaryEngine::ResolveModel(const std::wstring& appDirIn, const std::string& setting, std::wstring& model, std::wstring& mmproj,
                                 std::string& name, std::string& reason)
{
    const std::wstring appDir = appDirIn.empty() ? ExeDir() : appDirIn;
    struct Candidate { const char* name; const wchar_t* dir; const wchar_t* gguf; };
    static const Candidate k2b = { "qwen3.5-2b", L"qwen3.5-2b", L"Qwen3.5-2B-Q4_K_M.gguf" };
    static const Candidate k08 = { "qwen3.5-0.8b", L"qwen3.5-0.8b", L"Qwen3.5-0.8B-Q4_K_M.gguf" };
    const bool wantSmall = setting == "qwen3.5-0.8b";
    for (const Candidate* c : { wantSmall ? &k08 : &k2b, wantSmall ? &k2b : &k08 })
    {
        const std::wstring dir = appDir + L"\\models\\" + c->dir;
        if (!FileExists(dir + L"\\" + c->gguf)) continue;
        model = dir + L"\\" + c->gguf;
        mmproj = FileExists(dir + L"\\mmproj-F16.gguf") ? dir + L"\\mmproj-F16.gguf" : std::wstring();
        name = c->name;
        reason.clear();
        if (std::string(c->name) != (wantSmall ? "qwen3.5-0.8b" : "qwen3.5-2b"))
            reason = std::string("configured model not installed; using ") + c->name;
        if (!FileExists(appDir + L"\\llama.dll")) { reason = "llama.cpp runtime (llama.dll) not installed"; return false; }
        return true;
    }
    reason = "no Qwen3.5 model installed under models\\";
    return false;
}

bool SummaryEngine::Start(ActivityStore* store, const Config& cfg)
{
    Stop();
    m_store = store;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        m_cfg = cfg;
        if (m_cfg.appDir.empty()) m_cfg.appDir = ExeDir();
    }
    m_modelResolved = ResolveModel(m_cfg.appDir, m_cfg.modelSetting, m_modelPath, m_mmprojPath, m_modelName, m_modelReason);
    m_cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_stop = false;
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status = Status();
        m_status.appCatalogEntries = (int)AppCatalog::Count();
    }
    m_lastRecoveryMs = 0;
    m_lastRefreshMs = NowMs();
    m_running = true;
    m_thread = std::thread(&SummaryEngine::Loop, this);
    WARP_LOG_INFO("summary", "engine started (model=%s, %s)", m_modelName.empty() ? "none" : m_modelName.c_str(),
                  m_modelReason.empty() ? "ok" : m_modelReason.c_str());
    return true;
}

void SummaryEngine::Stop()
{
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        if (!m_thread.joinable()) return;
        m_stop = true;
        for (auto& kv : m_contextTasks)
        {
            kv.second->interrupted = true;
            kv.second->done = true;
        }
    }
    if (m_cancel) SetEvent(m_cancel);
    m_cv.notify_all();
    m_doneCv.notify_all();
    m_thread.join();
    StopWorkers();
    if (m_cancel) { CloseHandle(m_cancel); m_cancel = nullptr; }
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_queue.clear();
        m_queuedKeys.clear();
        m_contextTasks.clear();
    }
    m_running = false;
}

void SummaryEngine::UpdateConfig(const Config& cfg)
{
    bool modelChanged = false;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        modelChanged = cfg.modelSetting != m_cfg.modelSetting;
        const std::wstring appDir = m_cfg.appDir;
        m_cfg = cfg;
        if (m_cfg.appDir.empty()) m_cfg.appDir = appDir;
    }
    if (modelChanged)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_modelResolved = false;     // re-resolved (and the worker restarted) by the engine thread
    }
    m_cv.notify_all();
}

void SummaryEngine::SetPaused(bool paused)
{
    const bool was = m_paused.exchange(paused);
    if (paused && !was && m_cancel) SetEvent(m_cancel);
    m_cv.notify_all();
}

bool SummaryEngine::Blocked()
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    bool battery = false;
    if (!cfg.onBattery)
    {
        SYSTEM_POWER_STATUS ps = {};
        battery = GetSystemPowerStatus(&ps) && ps.ACLineStatus == 0;
    }
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.onBatteryBlocked = battery;
        m_status.paused = m_paused.load();
        m_status.enabled = cfg.enabled;
    }
    return !cfg.enabled || m_paused.load() || battery;
}

// ---------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------
void SummaryEngine::Push(Job j)
{
    const std::string dedupe = std::to_string((int)j.type) + "|" + j.key;
    auto it = m_queuedKeys.find(dedupe);
    if (it != m_queuedKeys.end())
    {
        for (Job& q : m_queue)
            if (q.seq == it->second)
            {
                q.priority = (std::min)(q.priority, j.priority);
                q.triggerMs = (std::max)(q.triggerMs, j.triggerMs);
                q.notBeforeMs = (std::min)(q.notBeforeMs, j.notBeforeMs);
                if (j.page) q.page = j.page;          // the newest page text wins
                if (j.app) q.app = j.app;             // the newest window text wins
                if (j.subjectId) q.subjectId = j.subjectId;
                return;
            }
        m_queuedKeys.erase(it);
    }
    j.seq = ++m_seq;
    m_queuedKeys[dedupe] = j.seq;
    m_queue.push_back(std::move(j));
    // Bounded: drop the oldest backlog work first (it is recovered from the store later).
    while (m_queue.size() > 3000)
    {
        auto victim = m_queue.end();
        for (auto q = m_queue.begin(); q != m_queue.end(); ++q)
            if (q->type != Job::Context && (victim == m_queue.end() || q->priority > victim->priority ||
                (q->priority == victim->priority && q->triggerMs < victim->triggerMs)))
                victim = q;
        if (victim == m_queue.end()) break;
        m_queuedKeys.erase(std::to_string((int)victim->type) + "|" + victim->key);
        m_queue.erase(victim);
    }
    m_cv.notify_one();
}

void SummaryEngine::OnSubjectSignal(WriterContext&, const SubjectSignal& s)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    if (!cfg.enabled || s.subject.kind.empty()) return;
    const int64_t now = NowMs();
    const bool fresh = now - s.eventMs < 15 * 60000;
    Job j;
    j.key = s.subject.key;
    j.subjectId = s.subjectId;
    j.triggerMs = s.eventMs;
    j.priority = fresh ? P_FRESH : P_BACKLOG;
    if (s.subject.kind == "app")
    {
        if (!cfg.apps || (s.currentSummaryId && s.state == "ready")) return;
        // A window that showed something its title names: summarized from its title right away (a non-blocking store
        // write, no model); the window's text, once read, replaces that.
        if (!s.subject.context.empty())
        {
            if (s.currentSummaryId || m_paused.load() || !m_store) return;
            SummaryWrite w = TitleSummary(s.subject.context, s.subject.locator, s.subject.aumid, s.subject.key, s.subjectId, s.eventMs);
            w.expectedSummaryId = 0;
            m_store->WriteSummary(w);
            return;
        }
        // A known app's summary is the catalog text: written right away (a non-blocking store write), so
        // it never waits in the queue behind minutes of model work.
        if (const AppCatalog::Entry* e = AppCatalog::Find(s.subject.locator, s.subject.aumid))
        {
            SummaryWrite w = CatalogSummary(*e, s.subject.key, s.subjectId, s.eventMs);
            w.expectedSummaryId = 0;
            if (!s.currentSummaryId && !m_paused.load() && m_store && m_store->WriteSummary(w))
            {
                std::lock_guard<std::mutex> lk(m_statusMtx);
                ++m_status.catalogHits;
                return;
            }
        }
        j.type = Job::Subject;
    }
    else if (s.subject.kind == "web")
    {
        if (!cfg.web || s.currentSummaryId) return;
        // Without page text (a brief visit) the page still gets a summary from its title and site.
        j.type = Job::WebMetadata;
        j.notBeforeMs = now + kPageTextWaitMs;
        j.priority = P_BACKLOG;
    }
    else
    {
        if ((s.subject.kind == "document" && !cfg.documents) || (s.subject.kind == "image" && !cfg.images)) return;
        if (!s.qualified && s.currentSummaryId) return;
        if (!s.qualified && !s.created && s.state != "pending") return;
        j.type = Job::Subject;
    }
    std::lock_guard<std::mutex> lk(m_mtx);
    if (m_stop) return;
    Push(std::move(j));
}

void SummaryEngine::OnClearAll(WriterContext& w) { OnPurge(w); }

void SummaryEngine::OnPurge(WriterContext&)
{
    // Captured page and window text may belong to purged items: drop every queued text now.
    std::lock_guard<std::mutex> lk(m_mtx);
    for (auto it = m_queue.begin(); it != m_queue.end();)
    {
        if (it->type == Job::Page || it->type == Job::WebMetadata || it->type == Job::AppContent)
        {
            m_queuedKeys.erase(std::to_string((int)it->type) + "|" + it->key);
            it = m_queue.erase(it);
        }
        else ++it;
    }
    m_lastChecked.clear();
}

void SummaryEngine::OnWithhold(WriterContext&, const std::string& key)
{
    // Only work about the withheld document goes: page and window text captured for other items stays queued.
    std::lock_guard<std::mutex> lk(m_mtx);
    for (auto it = m_queue.begin(); it != m_queue.end();)
    {
        if (it->key == key)
        {
            m_queuedKeys.erase(std::to_string((int)it->type) + "|" + it->key);
            it = m_queue.erase(it);
        }
        else ++it;
    }
}

void SummaryEngine::SubmitPageText(PageText page)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    if (!cfg.enabled || !cfg.web || page.url.empty() || m_paused.load()) return;
    Job j;
    j.type = Job::Page;
    j.key = StoreUtil::WebEntityKey(page.url, page.docId, page.title);
    j.triggerMs = page.capturedMs ? page.capturedMs : NowMs();
    j.priority = P_FRESH;
    j.page = std::make_shared<PageText>(std::move(page));
    std::lock_guard<std::mutex> lk(m_mtx);
    if (m_stop) return;
    Push(std::move(j));
}

void SummaryEngine::SubmitAppText(AppText text)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    if (!cfg.enabled || !cfg.apps || !cfg.appContent || text.subjectKey.empty() || m_paused.load()) return;
    Job j;
    j.type = Job::AppContent;
    j.key = text.subjectKey;
    j.triggerMs = text.capturedMs ? text.capturedMs : NowMs();
    j.priority = P_FRESH;
    j.app = std::make_shared<AppText>(std::move(text));
    std::lock_guard<std::mutex> lk(m_mtx);
    if (m_stop) return;
    Push(std::move(j));
}

// ---------------------------------------------------------------------
// Engine thread
// ---------------------------------------------------------------------
bool SummaryEngine::PopJob(Job& out, std::unique_lock<std::mutex>&)
{
    const int64_t now = NowMs();
    auto best = m_queue.end();
    for (auto it = m_queue.begin(); it != m_queue.end(); ++it)
    {
        if (it->notBeforeMs > now) continue;
        if (best == m_queue.end() || it->priority < best->priority ||
            (it->priority == best->priority && it->triggerMs > best->triggerMs))
            best = it;
    }
    if (best == m_queue.end()) return false;
    out = std::move(*best);
    m_queuedKeys.erase(std::to_string((int)out.type) + "|" + out.key);
    m_queue.erase(best);
    return true;
}

void SummaryEngine::Loop()
{
    SetThreadDescription(GetCurrentThread(), L"WARP summarizer");
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;)
    {
        Job job;
        bool have = false;
        {
            std::unique_lock<std::mutex> lk(m_mtx);
            if (m_stop) break;
            const bool blocked = Blocked();
            if (!blocked) have = PopJob(job, lk);
            else
            {
                // While blocked only context requests are answered (with deterministic summaries). Hourly
                // digests are stored, so they wait for the model - unless summaries are turned off.
                bool summariesOn = false;
                {
                    std::lock_guard<std::mutex> c(m_cfgMtx);
                    summariesOn = m_cfg.enabled;
                }
                for (auto it = m_queue.begin(); it != m_queue.end(); ++it)
                    if (it->type == Job::Context && !(summariesOn && it->context && it->context->kind == "hourly"))
                    {
                        job = std::move(*it);
                        m_queuedKeys.erase(std::to_string((int)job.type) + "|" + job.key);
                        m_queue.erase(it);
                        have = true;
                        break;
                    }
            }
            if (!have)
            {
                m_cv.wait_for(lk, std::chrono::seconds(5));
                if (m_stop) break;
            }
        }
        if (have)
        {
            ResetEvent(m_cancel);
            m_wrote = false;
#ifdef WARP_UNIT_TESTS
            if (m_beforeJob) m_beforeJob();
#endif
            try { Process(job); }
            catch (const std::exception& e)
            {
                WARP_LOG_ERROR("summary", "job failed: %s", e.what());
                std::lock_guard<std::mutex> lk(m_statusMtx);
                ++m_status.failures;
                m_status.lastError = e.what();
            }
            catch (...) { WARP_LOG_ERROR("summary", "job failed: unknown exception"); }
            // The next job reads the store: let this job's writes commit first, or a second trigger for the
            // same item would not see the summary just written and summarize it again.
            if (m_wrote && m_store) m_store->RunSync([](WriterContext&) {}, 10000);
            {
                std::lock_guard<std::mutex> lk(m_statusMtx);
                m_status.currentJob.clear();
            }
        }
        if (NowMs() - m_lastHousekeepingMs >= 30000)
        {
            m_lastHousekeepingMs = NowMs();
            try { Housekeeping(); }
            catch (...) { WARP_LOG_ERROR("summary", "housekeeping failed"); }
        }
    }
    CoUninitialize();
}

// Engine-thread writes (never from the writer thread: Loop waits for them to commit).
void SummaryEngine::StoreSummary(const SummaryWrite& w)
{
    if (m_store && m_store->WriteSummary(w)) m_wrote = true;
}

void SummaryEngine::StoreState(const SubjectStateWrite& st)
{
    if (m_store && m_store->WriteSubjectState(st)) m_wrote = true;
}

void SummaryEngine::Process(Job& j)
{
    switch (j.type)
    {
    case Job::Subject: ProcessSubject(j); break;
    case Job::Page: ProcessPage(j); break;
    case Job::WebMetadata: ProcessWebMetadata(j); break;
    case Job::Context: ProcessContext(j); break;
    case Job::AppContent: ProcessAppContent(j); break;
    }
}

void SummaryEngine::NoteReused()
{
    std::lock_guard<std::mutex> lk(m_statusMtx);
    ++m_status.reused;
}

void SummaryEngine::Housekeeping()
{
    const int64_t now = NowMs();
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    // Idle workers release their memory (the model mapping and caches).
    if (m_inference && m_inference->IsRunning() && now - m_inferenceLastUseMs > (int64_t)cfg.modelIdleSeconds * 1000)
    {
        m_inference->Stop();
        WARP_LOG_INFO("summary", "model unloaded after %d s idle", cfg.modelIdleSeconds);
    }
    if (m_content && m_content->IsRunning() && now - m_contentLastUseMs > 30000) m_content->Stop();
    {
        // Worker state is published here (engine thread) so GetStatus never touches the worker objects.
        std::lock_guard<std::mutex> lk(m_statusMtx);
        const bool loaded = m_inference && m_inference->IsRunning();
        if (!loaded && (m_status.modelState == "ready" || m_status.modelState == "running")) m_status.modelState = "idle";
        m_status.inferencePid = loaded ? m_inference->Pid() : 0;
        m_status.contentPid = (m_content && m_content->IsRunning()) ? m_content->Pid() : 0;
    }
    if (!m_modelResolved)
    {
        std::wstring model, mmproj;
        std::string name, reason;
        const bool resolved = ResolveModel(cfg.appDir, cfg.modelSetting, model, mmproj, name, reason);
        if (model != m_modelPath && m_inference) m_inference->Stop();
        std::lock_guard<std::mutex> lk(m_statusMtx);   // GetStatus reads these from other threads
        m_modelResolved = resolved;
        m_modelPath = model;
        m_mmprojPath = mmproj;
        m_modelName = name;
        m_modelReason = reason;
        m_inferenceFailures = 0;
        m_inferenceRetryAtMs = 0;
    }
    if (!cfg.enabled || m_paused.load() || !m_store || !m_store->IsOpen()) return;

    // Recovery: subjects still waiting for a summary (dropped work, restarts, retries that are due).
    if (now - m_lastRecoveryMs > 10 * 60000)
    {
        m_lastRecoveryMs = now;
        const auto pending = m_store->PendingSubjects(now - 7LL * 86400000, now, 300);
        std::lock_guard<std::mutex> lk(m_mtx);
        for (const SubjectInfo& s : pending)
        {
            if (!KindEnabled(cfg, s.kind)) continue;
            Job j;
            j.type = s.kind == "web" ? Job::WebMetadata : Job::Subject;
            j.key = s.key;
            j.subjectId = s.id;
            j.triggerMs = s.lastMs;
            j.priority = P_BACKLOG;
            // A page visited moments ago may still deliver its text: keep the same wait as a fresh visit.
            if (j.type == Job::WebMetadata) j.notBeforeMs = (std::max)(now, s.lastMs + kPageTextWaitMs);
            Push(std::move(j));
        }
    }
    // Hourly digest of the last complete local clock hour.
    const int64_t hour = 3600000;
    const int64_t thisHour = LocalHourStart(now, UtcOffsetMinutes());
    if (now - thisHour >= 2 * 60000 && m_lastDigestHourMs != thisHour)
    {
        m_lastDigestHourMs = thisHour;
        if (!m_store->HasContextSummary("hourly", "all", thisHour - hour, thisHour))
        {
            ContextRequest r;
            r.startMs = thisHour - hour;
            r.endMs = thisHour;
            std::shared_ptr<ContextTask> task;
            ContextResult res = BuildContext(r, task);
            if (task)
            {
                task->kind = "hourly";
                std::lock_guard<std::mutex> lk(m_mtx);
                Job j;
                j.type = Job::Context;
                j.key = "hourly:" + task->signature;
                j.priority = P_DIGEST;
                j.triggerMs = thisHour;
                j.context = task;
                Push(std::move(j));
            }
        }
    }
    // Current window: refreshed in the background when its main inputs changed.
    if (cfg.contextRefreshMinutes > 0 && now - m_lastRefreshMs >= (int64_t)cfg.contextRefreshMinutes * 60000)
    {
        m_lastRefreshMs = now;
        const auto items = Select(m_store->WindowSubjects(now - hour, now, SUBJECT_ALL, 64), 20);
        const std::string inputs = Signature("all", hour, items);
        if (!items.empty() && inputs != m_lastRefreshCoarse)
        {
            m_lastRefreshCoarse = inputs;
            ContextRequest r;
            r.startMs = now - hour;
            r.endMs = now;
            std::shared_ptr<ContextTask> task;
            BuildContext(r, task);
            ContextSummaryRow existing;
            if (task && !m_store->FindContextSummary(task->scope, task->signature, existing))
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                int64_t& last = m_contextQueuedMs[task->scope + "|" + std::to_string(hour / 60000)];
                if (!m_contextTasks.count(task->signature) && now - last >= kContextRewriteMs)
                {
                    last = now;
                    m_contextTasks[task->signature] = task;
                    Job j;
                    j.type = Job::Context;
                    j.key = task->signature;
                    j.priority = P_DIGEST;
                    j.triggerMs = now;
                    j.context = task;
                    Push(std::move(j));
                }
            }
        }
    }
}

// ---------------------------------------------------------------------
// Workers and the model
// ---------------------------------------------------------------------
void SummaryEngine::StopWorkers()
{
    if (m_inference) m_inference->Stop();
    if (m_content) m_content->Stop();
}

bool SummaryEngine::ModelUsable(std::string& reason)
{
    if (!m_modelResolved) { reason = m_modelReason.empty() ? "model not installed" : m_modelReason; return false; }
    if (m_inferenceRetryAtMs > NowMs())
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        reason = "model unavailable after repeated failures (" + m_status.lastError + ")";
        return false;
    }
    return true;
}

bool SummaryEngine::EnsureInference(std::string& error)
{
    if (m_inference && m_inference->IsRunning()) return true;
    if (!ModelUsable(error)) return false;
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    if (!cfg.cpuLimited)
    {
        error = "the single-processor limit is not in force";
        return false;
    }
    if (!m_inference) m_inference = std::make_unique<WorkerIpc::WorkerProcess>();
    WorkerIpc::LaunchOptions o;
    o.exePath = cfg.workerExe;
    o.mode = L"--inference-worker";
    o.options = { { L"runtime", cfg.appDir }, { L"model", m_modelPath }, { L"ctx", std::to_wstring(cfg.contextSize) },
                  { L"image-max-tokens", std::to_wstring(cfg.imageMaxTokens) } };
    if (!m_mmprojPath.empty()) o.options.emplace_back(L"mmproj", m_mmprojPath);
    o.memoryLimitBytes = (SIZE_T)(FileBytes(m_modelPath) + FileBytes(m_mmprojPath) + (1536ull << 20));
    o.priorityClass = BELOW_NORMAL_PRIORITY_CLASS;
    o.sandbox = cfg.sandbox;
    o.tempDir = cfg.workerTempDir;
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.modelState = "loading";
    }
    std::string err;
    bool ok = m_inference->Start(o, err);
    if (ok)
    {
        WarpJson::ParseResult hello = WarpJson::Parse(m_inference->Sandbox().hello);
        if (!hello.ok || !hello.value.get("runtime").asBool(false))
        {
            err = "llama.cpp runtime failed to load: " + (hello.ok ? hello.value.get("error").asString() : std::string("bad handshake"));
            m_inference->Stop(0);
            ok = false;
            m_inferenceFailures = 99;   // not transient: wait for the long retry
        }
    }
    if (!ok)
    {
        ++m_inferenceFailures;
        const int64_t backoff = (std::min<int64_t>)(30000LL << (std::min)(m_inferenceFailures, 6), 30LL * 60000);
        m_inferenceRetryAtMs = NowMs() + backoff;
        error = err;
        WARP_LOG_ERROR("summary", "inference worker failed to start: %s", err.c_str());
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.lastError = err;
        m_status.modelState = "unavailable";
        return false;
    }
    m_inferenceFailures = 0;
    m_inferenceLastUseMs = NowMs();
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.modelState = "ready";
        m_status.inferencePid = m_inference->Pid();
        m_status.inferenceIntegrity = m_inference->Sandbox().integrity;
    }
    WARP_LOG_INFO("summary", "inference worker started (pid %lu, integrity %s%s)", m_inference->Pid(),
                  m_inference->Sandbox().integrity.c_str(),
                  m_inference->Sandbox().degraded.empty() ? "" : (", " + m_inference->Sandbox().degraded).c_str());
    return true;
}

bool SummaryEngine::EnsureContent(std::string& error)
{
    if (m_content && m_content->IsRunning() && m_contentRequests < 32) return true;
    if (m_content) m_content->Stop();
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    if (!cfg.cpuLimited)
    {
        error = "the single-processor limit is not in force";
        return false;
    }
    if (!m_content) m_content = std::make_unique<WorkerIpc::WorkerProcess>();
    WorkerIpc::LaunchOptions o;
    o.exePath = cfg.workerExe;
    o.mode = L"--content-worker";
    o.memoryLimitBytes = (SIZE_T)(1024ull << 20);
    o.priorityClass = BELOW_NORMAL_PRIORITY_CLASS;
    o.sandbox = cfg.sandbox;
    o.tempDir = cfg.workerTempDir;
    std::string err;
    if (!m_content->Start(o, err))
    {
        error = "content worker failed to start: " + err;
        WARP_LOG_ERROR("summary", "%s", error.c_str());
        return false;
    }
    m_contentRequests = 0;
    return true;
}

bool SummaryEngine::ExtractText(const std::wstring& path, int maxChars, SummaryPrompts::ItemInput& in, std::string& source,
                                bool& truncated, std::string& error)
{
    truncated = false;
    std::string err;
    if (!EnsureContent(err))
    {
        error = "worker:" + err;
        return false;
    }
    WorkerIpc::Frame req, resp;
    {
        WarpJson::Writer w(req.header);
        w.BeginObject().KV("op", "extract_text").KV("path", path).KV("max_chars", (int64_t)maxChars).EndObject();
    }
    ++m_contentRequests;
    const WorkerIpc::WorkerProcess::Result r = m_content->Call(req, resp, 90000, m_cancel, 3000);
    m_contentLastUseMs = NowMs();
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.contentPid = m_content->Pid();
        m_status.contentIntegrity = m_content->Sandbox().integrity;
    }
    if (r != WorkerIpc::WorkerProcess::Result::Ok)
    {
        error = std::string("worker:") + WorkerIpc::WorkerProcess::ResultName(r);
        return false;
    }
    WarpJson::ParseResult pr = WarpJson::Parse(resp.header);
    if (!pr.ok)
    {
        error = "bad_response";
        return false;
    }
    if (!pr.value.get("ok").asBool(false))
    {
        error = pr.value.get("error").asString();
        if (error.empty()) error = "read_failed";
        return false;
    }
    in.title = pr.value.get("title").asString();
    in.content = pr.value.get("text").asString();
    source = pr.value.get("source").asString();
    truncated = pr.value.get("truncated").asBool(false);
    return true;
}

bool SummaryEngine::DecodePicture(const std::wstring& path, SummaryPrompts::ItemInput& in, std::string& rgb, int& width, int& height,
                                  std::string& error)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    std::string err;
    if (!EnsureContent(err))
    {
        error = "worker:" + err;
        return false;
    }
    WorkerIpc::Frame req, resp;
    // Qwen3.5 vision: one image token per 32x32 pixels (16 px patches, 2x2 merge).
    const int maxPixels = (std::max)(64, cfg.imageMaxTokens) * 32 * 32;
    {
        WarpJson::Writer w(req.header);
        w.BeginObject().KV("op", "decode_image").KV("path", path).KV("max_side", (int64_t)1024).KV("max_pixels", (int64_t)maxPixels).EndObject();
    }
    ++m_contentRequests;
    const WorkerIpc::WorkerProcess::Result r = m_content->Call(req, resp, 60000, m_cancel, 3000);
    m_contentLastUseMs = NowMs();
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.contentPid = m_content->Pid();
        m_status.contentIntegrity = m_content->Sandbox().integrity;
    }
    if (r != WorkerIpc::WorkerProcess::Result::Ok)
    {
        error = std::string("worker:") + WorkerIpc::WorkerProcess::ResultName(r);
        return false;
    }
    WarpJson::ParseResult pr = WarpJson::Parse(resp.header);
    if (!pr.ok)
    {
        error = "bad_response";
        return false;
    }
    if (!pr.value.get("ok").asBool(false))
    {
        error = pr.value.get("error").asString();
        if (error.empty()) error = "decode_failed";
        return false;
    }
    width = (int)pr.value.get("width").asInt64(0);
    height = (int)pr.value.get("height").asInt64(0);
    in.width = (int)pr.value.get("source_width").asInt64(0);
    in.height = (int)pr.value.get("source_height").asInt64(0);
    if (width <= 0 || height <= 0 || resp.payload.size() != (size_t)width * (size_t)height * 3)
    {
        error = "decode_failed";
        return false;
    }
    rgb = std::move(resp.payload);
    return true;
}

bool SummaryEngine::Generate(const SummaryPrompts::ModelRequest& req, const std::string& rgb, int width, int height,
                             std::string& text, std::string& stats, std::string& error, bool& cancelled)
{
    cancelled = false;
    text.clear();
    if (!EnsureInference(error)) return false;
    WorkerIpc::Frame f, resp;
    {
        WarpJson::Writer w(f.header);
        w.BeginObject().KV("op", "generate").KV("head", req.head).KV("doc", req.doc).KV("tail", req.tail)
         .KV("grammar", req.grammar).KV("max_tokens", req.maxTokens);
        if (req.image) w.Key("image").BeginObject().KV("width", width).KV("height", height).EndObject();
        w.EndObject();
    }
    if (req.image) f.payload = rgb;
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.modelState = "running";
    }
    const auto t0 = std::chrono::steady_clock::now();
    const DWORD timeout = (req.image ? 480000 : 360000) + 120000;
    const WorkerIpc::WorkerProcess::Result r = m_inference->Call(f, resp, timeout, m_cancel, 8000);
    m_inferenceLastUseMs = NowMs();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.modelState = m_inference->IsRunning() ? "ready" : "idle";
        m_status.lastModelSeconds = secs;
        m_status.inferencePid = m_inference->Pid();
        m_status.inferencePeakCommit = (std::max)(m_status.inferencePeakCommit, m_inference->PeakCommitBytes());
    }
    if (r != WorkerIpc::WorkerProcess::Result::Ok)
    {
        cancelled = r == WorkerIpc::WorkerProcess::Result::Cancelled;
        error = std::string("inference ") + WorkerIpc::WorkerProcess::ResultName(r);
        if (!cancelled)
        {
            ++m_inferenceFailures;
            if (m_inferenceFailures >= 3) m_inferenceRetryAtMs = NowMs() + 10 * 60000;
        }
        return false;
    }
    WarpJson::ParseResult pr = WarpJson::Parse(resp.header);
    if (!pr.ok) { error = "inference: unreadable response"; return false; }
    if (!pr.value.get("ok").asBool(false))
    {
        error = pr.value.get("error").asString();
        cancelled = error == "cancelled";
        const std::string detail = pr.value.get("detail").asString();
        if (error == "model_load_failed" || error == "runtime_unavailable")
        {
            m_inferenceRetryAtMs = NowMs() + 30 * 60000;
            m_inference->Stop(0);
        }
        if (!detail.empty()) error += ": " + detail.substr(0, 300);
        return false;
    }
    m_inferenceFailures = 0;
    text = pr.value.get("text").asString();
    WarpJson::Writer w(stats);
    w.BeginObject().KV("prompt_tokens", pr.value.get("prompt_tokens").asInt64(0)).KV("doc_tokens", pr.value.get("doc_tokens").asInt64(0))
     .KV("doc_truncated", pr.value.get("doc_truncated").asBool(false)).KV("gen_tokens", pr.value.get("gen_tokens").asInt64(0))
     .KV("prompt_ms", pr.value.get("prompt_ms").asInt64(0)).KV("gen_ms", pr.value.get("gen_ms").asInt64(0))
     .KV("image_ms", pr.value.get("image_ms").asInt64(0)).KV("stop", pr.value.get("stop").asString()).KV("wall_ms", (int64_t)(secs * 1000))
     .EndObject();
    return true;
}

// ---------------------------------------------------------------------
// Per-item summaries
// ---------------------------------------------------------------------
void SummaryEngine::WriteFallback(const SubjectInfo& s, const SummaryPrompts::ItemInput& in, const std::string& fingerprint,
                                  const std::string& detail, int64_t triggerMs, const std::string& source, int64_t sourceModifiedMs,
                                  const std::string& contentSketch)
{
    bool extractive = false;
    SummaryPrompts::ItemSummary sum = SummaryPrompts::FallbackItem(in, extractive);
    SummaryWrite w;
    w.subjectKey = s.key;
    w.subjectId = s.id;
    w.fingerprint = fingerprint;
    w.brief = sum.brief;
    w.detailed = sum.detailed;
    w.method = extractive ? "extractive" : "metadata";
    w.source = source;
    w.promptVersion = SummaryPrompts::kPromptVersion;
    w.inputChars = (int64_t)in.content.size();
    w.triggerMs = triggerMs;
    w.stateDetail = detail;
    w.sourceModifiedMs = sourceModifiedMs;
    w.contentSketch = contentSketch;
    w.expectedSummaryId = s.summaryId;   // decided on this state: never supersede a summary written meanwhile
    StoreSummary(w);
    std::lock_guard<std::mutex> lk(m_statusMtx);
    ++m_status.fallbacks;
}

void SummaryEngine::WithholdProtected(const SubjectInfo& s, const std::string& reason)
{
    int64_t rows = 0;
    if (m_store && !m_store->Withhold(s.key, reason, rows))
        WARP_LOG_WARN("summary", "a protected document could not be withheld (store busy); retried at its next use");
    std::lock_guard<std::mutex> lk(m_statusMtx);
    ++m_status.withheld;
}

void SummaryEngine::Fail(const SubjectInfo& s, const std::string& error, bool countAttempt)
{
    SubjectStateWrite st;
    st.subjectKey = s.key;
    st.subjectId = s.id;
    st.state = "failed";
    st.detail = error.substr(0, 300);
    st.countAttempt = countAttempt;
    const int attempts = s.attempts + (countAttempt ? 1 : 0);
    st.nextAttemptMs = NowMs() + (std::min<int64_t>)(5LL * 60000 << (std::min)(attempts, 8), 24LL * 3600000);
    StoreState(st);
    std::lock_guard<std::mutex> lk(m_statusMtx);
    ++m_status.failures;
    m_status.lastError = error.substr(0, 300);
}

void SummaryEngine::ProcessSubject(const Job& j)
{
    SubjectInfo s;
    if (!m_store->GetSubject(j.key, s)) return;   // purged meanwhile
    {
        Config cfg;
        {
            std::lock_guard<std::mutex> lk(m_cfgMtx);
            cfg = m_cfg;
        }
        if (!KindEnabled(cfg, s.kind)) return;    // turned off since it was queued: stays pending
    }
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.currentJob = s.kind + ": " + U8(s.display);
    }
    if (s.kind == "document") ProcessDocument(s, j);
    else if (s.kind == "image") ProcessImage(s, j);
    else if (s.kind == "app") ProcessApp(s, j);
    else if (s.kind == "web") ProcessWebMetadata(j);
}

void SummaryEngine::ProcessDocument(const SubjectInfo& s, const Job& j)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    const std::wstring path = s.locator;
    const int64_t now = NowMs();
    SummaryPrompts::ItemInput in;
    in.kind = SummaryPrompts::Kind::Document;
    in.name = U8(s.display);
    in.typeLabel = ContentExtract::TypeLabel(ContentExtract::ExtensionOf(path));
    in.location = ShortFolder(path);
    const int64_t trigger = j.triggerMs ? j.triggerMs : now;

    if (path.empty() || Settings::Instance().IsExcludedPath(path))
    {
        SubjectStateWrite st;
        st.subjectKey = s.key;
        st.state = "skipped";
        st.detail = "excluded by settings";
        StoreState(st);
        std::lock_guard<std::mutex> lk(m_statusMtx);
        ++m_status.skipped;
        return;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
    {
        if (!s.summaryId) WriteFallback(s, in, std::string(), "file not available", trigger, "metadata");
        return;
    }
    const bool placeholder = IsCloudPlaceholder(fad);
    const uint64_t size = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    const uint64_t mtime = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime;
    const std::string fingerprint = std::to_string(size) + ":" + Hex16(mtime) + (placeholder ? ":cloud" : "");
    const int64_t modifiedMs = FileTimeMs(mtime);
    std::string modelReason;
    const bool modelOk = ModelUsable(modelReason);
    // Unchanged since the last summary (and that summary used the model when the model is available).
    if (s.summaryId && s.fingerprint == fingerprint && (s.method == "model" || !modelOk))
    {
        NoteReused();
        return;
    }
    // Re-summarize a changed document at most every 10 minutes (autosave bursts).
    if (s.summaryId && s.method == "model" && now - s.summaryCreatedMs < 10 * 60000)
    {
        Job later = j;
        later.notBeforeMs = s.summaryCreatedMs + 10 * 60000;
        later.priority = P_BACKLOG;
        std::lock_guard<std::mutex> lk(m_mtx);
        Push(std::move(later));
        return;
    }
    const std::string notRead = NotReadReason(fad, path);
    if (!notRead.empty())
    {
        if (!s.summaryId || s.fingerprint != fingerprint) WriteFallback(s, in, fingerprint, notRead, trigger, "metadata", modifiedMs);
        return;
    }
    std::string source, code;
    bool truncated = false;
    if (!ExtractText(path, cfg.maxDocumentChars, in, source, truncated, code))
    {
        if (code == "worker:cancelled") return;
        if (code == "password_protected")
        {
            WithholdProtected(s, code);
            return;
        }
        if (code.rfind("worker:", 0) == 0)
        {
            // A crash or hang while parsing this file: after repeated failures settle for a metadata summary.
            if (s.attempts >= 2) WriteFallback(s, in, fingerprint, "content could not be read (" + code.substr(7) + ")", trigger, "metadata", modifiedMs);
            else Fail(s, "content extraction " + code.substr(7), true);
            return;
        }
        WriteFallback(s, in, fingerprint, ExtractionReason(code), trigger, "metadata", modifiedMs);
        return;
    }
    const std::string text = in.content;
    const std::string hash = Evidence::Fingerprint(text);
    if (s.summaryId && s.contentHash == hash && (s.method == "model" || !modelOk))
    {
        SubjectStateWrite st;   // content unchanged (e.g. saved without edits): remember the new version only
        st.subjectKey = s.key;
        st.fingerprint = fingerprint;
        st.state = "ready";
        StoreState(st);
        NoteReused();
        return;
    }
    if (!modelOk)
    {
        WriteFallback(s, in, fingerprint, "model unavailable: " + modelReason, trigger, source, modifiedMs);
        return;
    }
    std::string out, stats, gerr;
    bool cancelled = false;
    const auto t0 = std::chrono::steady_clock::now();
    if (!Generate(SummaryPrompts::BuildItemRequest(in), std::string(), 0, 0, out, stats, gerr, cancelled))
    {
        if (cancelled) { std::lock_guard<std::mutex> lk(m_mtx); Job again = j; again.priority = P_BACKLOG; Push(std::move(again)); return; }
        if (s.attempts >= 2) WriteFallback(s, in, fingerprint, "model failed: " + gerr, trigger, source, modifiedMs);
        else Fail(s, gerr, true);
        return;
    }
    SummaryPrompts::ItemSummary sum;
    std::string why;
    if (!SummaryPrompts::ParseItemOutput(out, sum, why))
    {
        WARP_LOG_WARN("summary", "document summary rejected (%s)", why.c_str());
        WriteFallback(s, in, fingerprint, "model output rejected: " + why, trigger, source, modifiedMs);
        return;
    }
    SummaryWrite w;
    w.subjectKey = s.key;
    w.subjectId = s.id;
    w.fingerprint = fingerprint;
    w.sourceModifiedMs = modifiedMs;
    w.contentHash = hash;
    w.brief = sum.brief;
    w.detailed = sum.detailed;
    w.method = "model";
    w.source = source;
    w.model = m_modelName;
    w.promptVersion = SummaryPrompts::kPromptVersion;
    w.inputChars = (int64_t)WarpJson::Utf8ToWide(text).size();
    w.truncated = truncated;
    w.triggerMs = trigger;
    w.durationMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    w.statsJson = stats;
    StoreSummary(w);
    std::lock_guard<std::mutex> lk(m_statusMtx);
    ++m_status.summarized;
    m_status.lastSummaryMs = NowMs();
}

void SummaryEngine::ProcessImage(const SubjectInfo& s, const Job& j)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    const std::wstring path = s.locator;
    const int64_t now = NowMs();
    const int64_t trigger = j.triggerMs ? j.triggerMs : now;
    SummaryPrompts::ItemInput in;
    in.kind = SummaryPrompts::Kind::Image;
    in.name = U8(s.display);
    in.typeLabel = ContentExtract::TypeLabel(ContentExtract::ExtensionOf(path));
    in.location = ShortFolder(path);
    if (path.empty() || Settings::Instance().IsExcludedPath(path))
    {
        SubjectStateWrite st;
        st.subjectKey = s.key;
        st.state = "skipped";
        st.detail = "excluded by settings";
        StoreState(st);
        return;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
    {
        if (!s.summaryId) WriteFallback(s, in, std::string(), "file not available", trigger, "metadata");
        return;
    }
    const bool placeholder = IsCloudPlaceholder(fad);
    const uint64_t size = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    const uint64_t mtime = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime;
    const std::string fingerprint = std::to_string(size) + ":" + Hex16(mtime) + (placeholder ? ":cloud" : "");
    const int64_t modifiedMs = FileTimeMs(mtime);
    std::string modelReason;
    const bool modelOk = ModelUsable(modelReason) && !m_mmprojPath.empty();
    if (modelReason.empty() && m_mmprojPath.empty()) modelReason = "vision projector not installed";
    if (s.summaryId && s.fingerprint == fingerprint && (s.method == "model" || !modelOk))
    {
        NoteReused();
        return;
    }
    if (s.summaryId && s.method == "model" && now - s.summaryCreatedMs < 10 * 60000)
    {
        Job later = j;
        later.notBeforeMs = s.summaryCreatedMs + 10 * 60000;
        later.priority = P_BACKLOG;
        std::lock_guard<std::mutex> lk(m_mtx);
        Push(std::move(later));
        return;
    }
    const std::string notRead = NotReadReason(fad, path);
    if (!notRead.empty() || !modelOk)
    {
        if (!s.summaryId || s.fingerprint != fingerprint)
            WriteFallback(s, in, fingerprint, !notRead.empty() ? notRead : "model unavailable: " + modelReason, trigger, "metadata", modifiedMs);
        return;
    }
    std::string rgb, code;
    int w = 0, h = 0;
    if (!DecodePicture(path, in, rgb, w, h, code))
    {
        if (code == "worker:cancelled") return;
        if (code.rfind("worker:", 0) == 0)
        {
            if (s.attempts >= 2) WriteFallback(s, in, fingerprint, "image could not be decoded (" + code.substr(7) + ")", trigger, "metadata", modifiedMs);
            else Fail(s, "image decoding " + code.substr(7), true);
            return;
        }
        WriteFallback(s, in, fingerprint, ExtractionReason(code), trigger, "metadata", modifiedMs);
        return;
    }
    const std::string hash = Evidence::Fingerprint(rgb);
    if (s.summaryId && s.contentHash == hash && s.method == "model")
    {
        SubjectStateWrite st;
        st.subjectKey = s.key;
        st.fingerprint = fingerprint;
        st.state = "ready";
        StoreState(st);
        return;
    }
    std::string out, stats, gerr;
    bool cancelled = false;
    const auto t0 = std::chrono::steady_clock::now();
    if (!Generate(SummaryPrompts::BuildItemRequest(in), rgb, w, h, out, stats, gerr, cancelled))
    {
        if (cancelled) { std::lock_guard<std::mutex> lk(m_mtx); Job again = j; again.priority = P_BACKLOG; Push(std::move(again)); return; }
        if (s.attempts >= 2) WriteFallback(s, in, fingerprint, "model failed: " + gerr, trigger, "wic", modifiedMs);
        else Fail(s, gerr, true);
        return;
    }
    SummaryPrompts::ItemSummary sum;
    std::string why;
    if (!SummaryPrompts::ParseItemOutput(out, sum, why))
    {
        WARP_LOG_WARN("summary", "image summary rejected (%s)", why.c_str());
        WriteFallback(s, in, fingerprint, "model output rejected: " + why, trigger, "wic", modifiedMs);
        return;
    }
    SummaryWrite sw;
    sw.subjectKey = s.key;
    sw.subjectId = s.id;
    sw.fingerprint = fingerprint;
    sw.sourceModifiedMs = modifiedMs;
    sw.contentHash = hash;
    sw.brief = sum.brief;
    sw.detailed = sum.detailed;
    sw.method = "model";
    sw.source = "wic";
    sw.model = m_modelName;
    sw.promptVersion = SummaryPrompts::kPromptVersion;
    sw.inputChars = (int64_t)rgb.size();
    sw.triggerMs = trigger;
    sw.durationMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    sw.statsJson = stats;
    StoreSummary(sw);
    std::lock_guard<std::mutex> lk(m_statusMtx);
    ++m_status.summarized;
    m_status.lastSummaryMs = NowMs();
}

void SummaryEngine::ProcessApp(const SubjectInfo& s, const Job& j)
{
    const int64_t trigger = j.triggerMs ? j.triggerMs : NowMs();
    if (!s.context.empty())
    {
        // A window subject: its title summary until its text is read (ProcessAppContent).
        if (s.summaryId) return;
        SummaryWrite w = TitleSummary(s.context, s.locator, s.aumid, s.key, s.id, trigger);
        w.expectedSummaryId = 0;
        StoreSummary(w);
        return;
    }
    if (const AppCatalog::Entry* e = AppCatalog::Find(s.locator, s.aumid))
    {
        SummaryWrite w = CatalogSummary(*e, s.key, s.id, trigger);
        if (s.summaryId && s.fingerprint == w.fingerprint) return;
        w.expectedSummaryId = s.summaryId;
        StoreSummary(w);
        std::lock_guard<std::mutex> lk(m_statusMtx);
        ++m_status.catalogHits;
        return;
    }
    // Unknown app: summarized once per version from its version information.
    const VersionInfo vi = s.locator.empty() ? VersionInfo() : ReadVersionInfo(s.locator);
    const std::string fingerprint = "version:" + U8(vi.version.empty() ? std::to_wstring(FileBytes(s.locator)) : vi.version);
    std::string modelReason;
    const bool modelOk = ModelUsable(modelReason);
    if (s.summaryId && s.fingerprint == fingerprint && (s.method == "model" || !modelOk)) return;
    SummaryPrompts::ItemInput in;
    in.kind = SummaryPrompts::Kind::App;
    in.name = U8(!vi.product.empty() && vi.product.size() < 60 ? vi.product : s.display);
    in.location = U8(vi.company);
    in.title = U8(vi.description);
    std::string meta;
    if (!vi.description.empty()) meta += "Description: " + U8(vi.description) + "\n";
    if (!vi.product.empty()) meta += "Product: " + U8(vi.product) + "\n";
    meta += "Executable: " + U8(EntityKey::BaseName(s.locator.empty() ? s.display : s.locator)) + "\n";
    if (!vi.version.empty()) meta += "Version: " + U8(vi.version) + "\n";
    in.content = meta;
    // Without any descriptive metadata the model would only guess from the file name.
    if (!modelOk || (vi.description.empty() && vi.product.empty()))
    {
        WriteFallback(s, in, fingerprint, modelOk ? "no application metadata" : "model unavailable: " + modelReason, trigger, "version_info");
        return;
    }
    std::string out, stats, gerr;
    bool cancelled = false;
    const auto t0 = std::chrono::steady_clock::now();
    if (!Generate(SummaryPrompts::BuildItemRequest(in), std::string(), 0, 0, out, stats, gerr, cancelled))
    {
        if (cancelled) { std::lock_guard<std::mutex> lk(m_mtx); Job again = j; again.priority = P_BACKLOG; Push(std::move(again)); return; }
        if (s.attempts >= 2) WriteFallback(s, in, fingerprint, "model failed: " + gerr, trigger, "version_info");
        else Fail(s, gerr, true);
        return;
    }
    SummaryPrompts::ItemSummary sum;
    std::string why;
    if (!SummaryPrompts::ParseItemOutput(out, sum, why))
    {
        WriteFallback(s, in, fingerprint, "model output rejected: " + why, trigger, "version_info");
        return;
    }
    SummaryWrite w;
    w.subjectKey = s.key;
    w.subjectId = s.id;
    w.fingerprint = fingerprint;
    w.contentHash = Evidence::Fingerprint(meta);
    w.brief = sum.brief;
    w.detailed = sum.detailed;
    w.method = "model";
    w.source = "version_info";
    w.model = m_modelName;
    w.promptVersion = SummaryPrompts::kPromptVersion;
    w.inputChars = (int64_t)meta.size();
    w.triggerMs = trigger;
    w.durationMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    w.statsJson = stats;
    StoreSummary(w);
    std::lock_guard<std::mutex> lk(m_statusMtx);
    ++m_status.summarized;
    m_status.lastSummaryMs = NowMs();
}

void SummaryEngine::ProcessAppContent(const Job& j)
{
    if (!j.app) return;
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    if (!cfg.apps || !cfg.appContent) return;
    SubjectInfo s;
    if (!m_store->GetSubject(j.key, s))
    {
        // The window becomes a subject with its focus episode's first stored row: wait for it a little.
        if (NowMs() - j.triggerMs < kAppSubjectWaitMs)
        {
            Job again = j;
            again.notBeforeMs = NowMs() + 10000;
            std::lock_guard<std::mutex> lk(m_mtx);
            Push(std::move(again));
        }
        return;
    }
    if (s.kind != "app") return;
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.currentJob = "app: " + U8(s.display);
    }
    bool truncated = false;
    const std::wstring normalized = TailText(ContentExtract::NormalizeText(j.app->text), (size_t)cfg.maxDocumentChars, truncated);
    if (normalized.size() < 40) return;          // nothing beyond what the title says
    const std::string content = U8(normalized);
    const std::string hash = Evidence::Fingerprint(content);
    const ContentSketch::Sketch sketch = ContentSketch::Compute(normalized);
    const bool window = !s.context.empty();
    // Compared with: a window subject's current summary; for an app whose title names only the app ("WhatsApp"),
    // the newest version written from its text - what an earlier visit showed.
    SubjectInfo prev;
    bool havePrev = false;
    if (window)
    {
        havePrev = s.summaryId && !s.contentSketch.empty();
        if (havePrev) prev = s;
    }
    else havePrev = m_store->LatestContentSummary(s.id, prev);
    if (havePrev && (prev.contentHash == hash || SameAsSummarized(prev, sketch)))
    {
        if (!window && m_store->LinkEpisodeSummary(j.app->episodeId, s.id, prev.summaryId)) m_wrote = true;
        NoteReused();
        return;
    }
    // Changed: summarized again, but a window that keeps changing (a busy chat) at most every 10 minutes.
    if (havePrev && NowMs() - prev.summaryCreatedMs < kAppResummarizeMs) return;
    // Without the model the window keeps its title summary: its text is never stored.
    std::string modelReason;
    if (!ModelUsable(modelReason)) return;
    SummaryPrompts::ItemInput in;
    in.kind = SummaryPrompts::Kind::App;
    in.appWindow = true;
    in.name = U8(ActivityStore::SubjectForApp(s.locator, s.aumid, std::wstring()).display);
    if (const AppCatalog::Entry* e = AppCatalog::Find(s.locator, s.aumid)) in.appAbout = e->brief;
    in.window = U8(window ? s.context : j.app->windowTitle);
    in.content = content;
    std::string out, stats, gerr;
    bool cancelled = false;
    const auto t0 = std::chrono::steady_clock::now();
    if (!Generate(SummaryPrompts::BuildItemRequest(in), std::string(), 0, 0, out, stats, gerr, cancelled))
    {
        if (cancelled)
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            Job again = j;
            again.priority = P_BACKLOG;
            Push(std::move(again));
        }
        else WARP_LOG_INFO("summary", "app window not summarized: %s", gerr.c_str());
        return;
    }
    SummaryPrompts::ItemSummary sum;
    std::string why;
    if (!SummaryPrompts::ParseItemOutput(out, sum, why))
    {
        WARP_LOG_INFO("summary", "app window summary rejected: %s", why.c_str());
        return;
    }
    SummaryWrite w;
    w.subjectKey = s.key;
    w.subjectId = s.id;
    w.fingerprint = hash;
    w.contentHash = hash;
    w.contentSketch = ContentSketch::Format(sketch);
    w.brief = sum.brief;
    w.detailed = sum.detailed;
    w.method = "model";
    w.source = "uia";
    w.model = m_modelName;
    w.promptVersion = SummaryPrompts::kPromptVersion;
    w.inputChars = (int64_t)normalized.size();
    w.truncated = truncated;
    w.triggerMs = j.triggerMs;
    w.durationMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    w.statsJson = stats;
    w.episodeId = j.app->episodeId;
    w.makeCurrent = window;                      // a bare app keeps its own summary; the visit's rows get this one
    StoreSummary(w);
    std::lock_guard<std::mutex> lk(m_statusMtx);
    ++m_status.summarized;
    m_status.lastSummaryMs = NowMs();
}

void SummaryEngine::ProcessWebMetadata(const Job& j)
{
    SubjectInfo s;
    if (!m_store->GetSubject(j.key, s) || s.summaryId) return;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        if (!m_cfg.web) return;
    }
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        if (m_queuedKeys.count(std::to_string((int)Job::Page) + "|" + j.key)) return;   // page text is on its way
    }
    SummaryPrompts::ItemInput in;
    in.kind = SummaryPrompts::Kind::Web;
    in.name = U8(s.display);
    in.location = U8(s.host);
    WriteFallback(s, in, "title", "page text not captured", j.triggerMs ? j.triggerMs : NowMs(), "title");
}

void SummaryEngine::ProcessPage(const Job& j)
{
    if (!j.page) return;
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    SubjectInfo s;
    if (!m_store->GetSubject(j.key, s))
    {
        // The visit may still be in the writer queue: retry once shortly, then drop the text.
        if (NowMs() - j.triggerMs < 20000)
        {
            Job again = j;
            again.notBeforeMs = NowMs() + 5000;
            std::lock_guard<std::mutex> lk(m_mtx);
            Push(std::move(again));
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.currentJob = "web: " + U8(s.display);
    }
    bool truncated = false;
    const std::wstring normalized = ContentExtract::TruncateText(ContentExtract::NormalizeText(j.page->text), (size_t)cfg.maxDocumentChars, truncated);
    SummaryPrompts::ItemInput in;
    in.kind = SummaryPrompts::Kind::Web;
    in.name = U8(j.page->title.empty() ? s.display : j.page->title);
    in.location = U8(j.page->host.empty() ? s.host : j.page->host);
    in.content = U8(normalized);
    const std::string hash = Evidence::Fingerprint(in.content);
    const ContentSketch::Sketch sketch = ContentSketch::Compute(normalized);
    const std::string sketchText = ContentSketch::Format(sketch);
    const int64_t now = NowMs();
    std::string modelReason;
    const bool modelOk = ModelUsable(modelReason);
    // Unchanged since its summary (word for word, or only counters, clocks and small edits): reuse it - unless
    // that summary could not use the model and the model is available now.
    const bool same = s.summaryId && (s.contentHash == hash || SameAsSummarized(s, sketch));
    if (same && (s.method == "model" || (!modelOk && s.method != "metadata")))
    {
        NoteReused();
        return;
    }
    // Changed: summarized again, but a page that keeps changing (a feed, a live page) at most every 30 minutes.
    if (s.summaryId && s.method == "model" && now - s.summaryCreatedMs < kResummarizeMs) return;
    if (normalized.size() < 80)
    {
        if (!s.summaryId) WriteFallback(s, in, hash, "page has too little text", j.triggerMs, "uia", 0, sketchText);
        return;
    }
    if (!modelOk)
    {
        if (!s.summaryId || s.method == "metadata")
            WriteFallback(s, in, hash, "model unavailable: " + modelReason, j.triggerMs, "uia", 0, sketchText);
        return;
    }
    std::string out, stats, gerr;
    bool cancelled = false;
    const auto t0 = std::chrono::steady_clock::now();
    if (!Generate(SummaryPrompts::BuildItemRequest(in), std::string(), 0, 0, out, stats, gerr, cancelled))
    {
        if (cancelled) { std::lock_guard<std::mutex> lk(m_mtx); Job again = j; again.priority = P_BACKLOG; Push(std::move(again)); return; }
        if (!s.summaryId) WriteFallback(s, in, hash, "model failed: " + gerr, j.triggerMs, "uia", 0, sketchText);
        return;
    }
    SummaryPrompts::ItemSummary sum;
    std::string why;
    if (!SummaryPrompts::ParseItemOutput(out, sum, why))
    {
        if (!s.summaryId || s.method != "model") WriteFallback(s, in, hash, "model output rejected: " + why, j.triggerMs, "uia", 0, sketchText);
        return;
    }
    SummaryWrite w;
    w.subjectKey = s.key;
    w.subjectId = s.id;
    w.fingerprint = hash;
    w.contentHash = hash;
    w.contentSketch = sketchText;
    w.brief = sum.brief;
    w.detailed = sum.detailed;
    w.method = "model";
    w.source = "uia";
    w.model = m_modelName;
    w.promptVersion = SummaryPrompts::kPromptVersion;
    w.inputChars = (int64_t)normalized.size();
    w.truncated = truncated;
    w.triggerMs = j.triggerMs;
    w.durationMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    w.statsJson = stats;
    StoreSummary(w);
    std::lock_guard<std::mutex> lk(m_statusMtx);
    ++m_status.summarized;
    m_status.lastSummaryMs = NowMs();
}

// ---------------------------------------------------------------------
// Context summaries
// ---------------------------------------------------------------------
SummaryEngine::ContextResult SummaryEngine::BuildContext(const ContextRequest& r, std::shared_ptr<ContextTask>& task)
{
    ContextResult res;
    task.reset();
    res.startMs = r.startMs;
    res.endMs = r.endMs;
    res.scope = ScopeOf(r.kinds);
    if (!m_store || !m_store->IsOpen()) { res.status = "unavailable"; return res; }
    const std::vector<WindowSubject> all = m_store->WindowSubjects(r.startMs, r.endMs, r.kinds, 96);
    const std::vector<WindowSubject> briefItems = Select(all, 20);
    const std::vector<WindowSubject> detailedItems = Select(all, 10);
    res.items = briefItems;
    for (const WindowSubject& w : briefItems) if (!w.subject.summaryId) ++res.pendingItems;
    if (briefItems.empty())
    {
        res.status = "empty";
        res.brief = res.detailed = "No activity was recorded in this period.";
        res.method = "extractive";
        return res;
    }
    res.signature = Signature(res.scope, r.endMs - r.startMs, briefItems);
    task = std::make_shared<ContextTask>();
    task->signature = res.signature;
    task->scope = res.scope;
    task->startMs = r.startMs;
    task->endMs = r.endMs;
    task->kinds = r.kinds;
    task->brief = briefItems;
    task->detailed = detailedItems;
    // Deterministic text from the item summaries, available immediately.
    res.brief = SummaryPrompts::FallbackContext(ContextInputFor(r.startMs, r.endMs, briefItems), false);
    res.detailed = SummaryPrompts::FallbackContext(ContextInputFor(r.startMs, r.endMs, detailedItems), true);
    res.method = "extractive";
    return res;
}

SummaryEngine::ContextResult SummaryEngine::GetContext(const ContextRequest& r)
{
    std::shared_ptr<ContextTask> task;
    ContextResult res = BuildContext(r, task);
    if (!task) return res;
    ContextSummaryRow cached;
    if (!r.refresh && m_store->FindContextSummary(res.scope, res.signature, cached))
    {
        res.status = "ready";
        res.cached = true;
        res.brief = cached.brief;
        res.detailed = cached.detailed;
        res.method = cached.method;
        res.model = cached.model;
        res.id = cached.id;
        res.generatedMs = cached.createdMs;
        return res;
    }
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(m_cfgMtx);
        cfg = m_cfg;
    }
    if (!cfg.enabled) { res.status = "unavailable"; return res; }
    if (m_paused.load()) { res.status = "paused"; return res; }
    // The overview written a little earlier for a period of the same length stands in while a newer one
    // is written - so a caller is never left with only the assembled text when the model wrote one minutes ago.
    const int64_t windowMs = r.endMs - r.startMs;
    ContextSummaryRow recent;
    const bool haveRecent = !r.refresh &&
        m_store->FindRecentContextSummary(res.scope, windowMs, r.endMs - StaleLimitMs(windowMs), r.endMs + 60000, recent);
    std::unique_lock<std::mutex> lk(m_mtx);
    if (m_stop) { res.status = "unavailable"; return res; }
    bool queued = true;
    auto existing = m_contextTasks.find(res.signature);
    if (existing == m_contextTasks.end())
    {
        // A period that ends now (its items keep changing) is rewritten at most every 10 minutes per period length while
        // an earlier overview can be shown. An earlier period (yesterday afternoon) always gets its own.
        const int64_t staleMs = StaleLimitMs(windowMs);
        const bool current = r.endMs >= NowMs() - staleMs;
        int64_t& last = m_contextQueuedMs[res.scope + "|" + std::to_string(windowMs / 60000)];
        if (current && haveRecent && NowMs() - last < kContextRewriteMs)
        {
            queued = false;
            // The rewrite of this period queued a little earlier (for slightly different items) may still be running:
            // it is the newer overview this caller waits for. Never one of another period.
            for (const auto& kv : m_contextTasks)
            {
                const ContextTask& t = *kv.second;
                if (!t.done && t.kind == "window" && t.scope == res.scope && (t.endMs - t.startMs) / 60000 == windowMs / 60000 &&
                    t.endMs >= r.endMs - staleMs && t.endMs <= r.endMs + 60000)
                {
                    task = kv.second;
                    queued = true;
                    break;
                }
            }
        }
        else
        {
            if (current) last = NowMs();
            m_contextTasks[res.signature] = task;
            Job j;
            j.type = Job::Context;
            j.key = res.signature;
            j.priority = P_CONTEXT;
            j.triggerMs = NowMs();
            j.context = task;
            Push(std::move(j));
        }
    }
    else
    {
        task = existing->second;
        // An on-demand request makes a queued background refresh urgent.
        for (Job& q : m_queue) if (q.type == Job::Context && q.key == res.signature) q.priority = P_CONTEXT;
    }
    // ...as does a caller waiting for the rewrite it shares.
    if (queued && r.waitMs > 0)
        for (Job& q : m_queue) if (q.type == Job::Context && q.context == task) q.priority = P_CONTEXT;
    if (r.waitMs > 0 && queued)
        m_doneCv.wait_for(lk, std::chrono::milliseconds(r.waitMs), [&] { return task->done || m_stop; });
    if (haveRecent && !(queued && task->done && task->row.id))
    {
        res.status = "ready";
        res.stale = true;
        res.updating = queued && !task->done;
        res.brief = recent.brief;
        res.detailed = recent.detailed;
        res.method = recent.method;
        res.model = recent.model;
        res.id = recent.id;
        res.generatedMs = recent.createdMs;
        return res;
    }
    if (task->done && task->row.id)
    {
        res.status = "ready";
        res.brief = task->row.brief;
        res.detailed = task->row.detailed;
        res.method = task->row.method;
        res.model = task->row.model;
        res.id = task->row.id;
        res.generatedMs = task->row.createdMs;
    }
    else if (task->done && task->interrupted) res.status = m_stop ? "unavailable" : "paused";
    else res.status = task->done ? "ready" : "pending";
    return res;
}

// Only the task itself leaves the map: a digest is never in it, so another request with the same
// signature may be (m_mtx held).
void SummaryEngine::ForgetContextTask(const std::shared_ptr<ContextTask>& task)
{
    auto it = m_contextTasks.find(task->signature);
    if (it != m_contextTasks.end() && it->second == task) m_contextTasks.erase(it);
}

void SummaryEngine::ProcessContext(const Job& j)
{
    std::shared_ptr<ContextTask> task = j.context;
    if (!task) return;
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        m_status.currentJob = "context: " + task->scope;
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (task->kind == "hourly")
    {
        // A digest waits behind fresh work: summarize its items as they are now, with the summaries
        // written since it was queued.
        const std::vector<WindowSubject> all = m_store->WindowSubjects(task->startMs, task->endMs, task->kinds, 96);
        if (!all.empty())
        {
            task->brief = Select(all, 20);
            task->detailed = Select(all, 10);
            task->signature = Signature(task->scope, task->endMs - task->startMs, task->brief);
        }
    }
    const SummaryPrompts::ContextInput briefIn = ContextInputFor(task->startMs, task->endMs, task->brief);
    const SummaryPrompts::ContextInput detailedIn = ContextInputFor(task->startMs, task->endMs, task->detailed);
    std::string brief = SummaryPrompts::FallbackContext(briefIn, false);
    std::string detailed = SummaryPrompts::FallbackContext(detailedIn, true);
    int fromModel = 0;
    bool interrupted = false;
    std::string modelReason;
    if (Blocked())
    {
        // Paused or on battery: a digest waits for the model (it is assembled only when summaries are
        // off), and callers waiting for an overview while paused are told so.
        bool summariesOn = false;
        {
            std::lock_guard<std::mutex> c(m_cfgMtx);
            summariesOn = m_cfg.enabled;
        }
        interrupted = task->kind == "hourly" ? summariesOn : m_paused.load();
    }
    else if (ModelUsable(modelReason))
    {
        // Step 1: the detailed summary from the items' 2-3 sentence summaries. Step 2: the brief one condensed
        // from that detail (from the items' one-line summaries when step 1 produced nothing usable).
        bool haveDetail = false;
        for (int part = 0; part < 2 && !interrupted; ++part)
        {
            const bool isDetailed = part == 0;
            const SummaryPrompts::ModelRequest req = isDetailed ? SummaryPrompts::BuildContextRequest(detailedIn, true)
                : haveDetail ? SummaryPrompts::BuildContextBriefFromDetail(briefIn, detailed)
                             : SummaryPrompts::BuildContextRequest(briefIn, false);
            std::string out, stats, err;
            bool cancelled = false;
            if (!Generate(req, std::string(), 0, 0, out, stats, err, cancelled))
            {
                if (cancelled) { interrupted = true; break; }
                WARP_LOG_WARN("summary", "context %s summary failed: %s", isDetailed ? "detailed" : "brief", err.c_str());
                continue;
            }
            std::string text, why;
            if (SummaryPrompts::ParseContextOutput(out, isDetailed, text, why))
            {
                (isDetailed ? detailed : brief) = text;
                haveDetail = haveDetail || isDetailed;
                ++fromModel;
            }
            else WARP_LOG_WARN("summary", "context %s summary rejected (%s)", isDetailed ? "detailed" : "brief", why.c_str());
        }
    }
    if (interrupted)
    {
        // Paused or stopping: a summary cut short is never stored, or the cache would serve half of
        // it as final. Waiting callers get the assembled summary; a digest is written once work resumes.
        WARP_LOG_INFO("summary", "context summary interrupted after %d of 2 parts; %s", fromModel,
                      task->kind == "hourly" ? "the digest is written later" : "nothing stored");
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            if (task->kind == "hourly")
            {
                if (!m_stop) Push(j);
            }
            else
            {
                task->interrupted = true;
                task->done = true;
                ForgetContextTask(task);
            }
        }
        if (task->kind != "hourly") m_lastRefreshCoarse.clear();      // a cut-short refresh runs again
        m_doneCv.notify_all();
        return;
    }
    ContextSummaryRow row;
    row.startMs = task->startMs;
    row.endMs = task->endMs;
    row.scope = task->scope;
    row.kind = task->kind;
    row.signature = task->signature;
    row.brief = brief;
    row.detailed = detailed;
    row.method = fromModel == 2 ? "model" : (fromModel == 0 ? "extractive" : "mixed");
    row.model = fromModel ? m_modelName : std::string();
    row.promptVersion = SummaryPrompts::kPromptVersion;
    row.itemCount = (int)task->brief.size();
    row.itemsJson = ItemsJson(task->brief);
    row.durationMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::set<int64_t> ids;
    for (const WindowSubject& w : task->brief) ids.insert(w.subject.id);
    for (const WindowSubject& w : task->detailed) ids.insert(w.subject.id);
    row.subjectIds.assign(ids.begin(), ids.end());
    // Store only summaries worth keeping: model output, or hourly digests (deterministic when the model is off).
    if (fromModel || task->kind == "hourly") row.id = m_store->WriteContextSummary(row);
    if (!row.id) row.createdMs = NowMs();
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        ++m_status.contexts;
    }
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        task->row = row;
        task->done = true;
        ForgetContextTask(task);
    }
    m_doneCv.notify_all();
}

// ---------------------------------------------------------------------
// One-shot file summary (CLI --summarize-file, evaluation, smoke tests)
// ---------------------------------------------------------------------
std::string SummaryEngine::SummarizeFileOnce(const Config& cfgIn, const std::wstring& pathIn)
{
    SummaryEngine e;
    e.m_cfg = cfgIn;
    if (e.m_cfg.appDir.empty()) e.m_cfg.appDir = ExeDir();
    e.m_modelResolved = ResolveModel(e.m_cfg.appDir, e.m_cfg.modelSetting, e.m_modelPath, e.m_mmprojPath, e.m_modelName, e.m_modelReason);
    e.m_cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    std::wstring path = pathIn;
    {
        std::vector<wchar_t> full(32768);
        const DWORD n = GetFullPathNameW(pathIn.c_str(), (DWORD)full.size(), full.data(), nullptr);
        if (n > 0 && n < full.size()) path.assign(full.data(), n);
    }
    const ContentExtract::Kind ck = ContentExtract::ClassifyPath(path);
    const bool image = ck == ContentExtract::Kind::Image;
    SummaryPrompts::ItemInput in;
    in.kind = image ? SummaryPrompts::Kind::Image : SummaryPrompts::Kind::Document;
    const size_t slash = path.find_last_of(L"\\/");
    in.name = U8(slash == std::wstring::npos ? path : path.substr(slash + 1));
    in.typeLabel = ContentExtract::TypeLabel(ContentExtract::ExtensionOf(path));
    in.location = ShortFolder(path);

    auto msSince = [](std::chrono::steady_clock::time_point t)
    { return (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count(); };
    const auto t0 = std::chrono::steady_clock::now();
    std::string method = "metadata", source = "metadata", detail, stats, code, modelReason, rawOutput;
    SummaryPrompts::ItemSummary sum;
    bool truncated = false, extracted = false;
    int64_t extractMs = 0, modelMs = 0;
    std::string rgb;
    int w = 0, h = 0;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (ck == ContentExtract::Kind::None) detail = "unsupported file type";
    else if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) ||
             !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        detail = "file not available";
    else if (!(detail = NotReadReason(fad, path)).empty()) {}   // never opened, as in the engine
    else
    {
        extracted = image ? e.DecodePicture(path, in, rgb, w, h, code)
                          : e.ExtractText(path, e.m_cfg.maxDocumentChars, in, source, truncated, code);
        extractMs = msSince(t0);
        if (!extracted) detail = code.rfind("worker:", 0) == 0 ? "content worker " + code.substr(7) : ExtractionReason(code);
        else if (image) source = "wic";
    }
    bool modelOk = false;
    if (extracted)
    {
        modelOk = e.ModelUsable(modelReason);
        if (modelOk && image && e.m_mmprojPath.empty())
        {
            modelOk = false;
            modelReason = "vision projector not installed";
        }
        if (!modelOk) detail = "model unavailable: " + modelReason;
    }
    if (modelOk)
    {
        std::string gerr;
        bool cancelled = false;
        const auto t1 = std::chrono::steady_clock::now();
        if (!e.Generate(SummaryPrompts::BuildItemRequest(in), rgb, w, h, rawOutput, stats, gerr, cancelled))
            detail = "model failed: " + gerr;
        else
        {
            std::string why;
            if (SummaryPrompts::ParseItemOutput(rawOutput, sum, why)) method = "model";
            else detail = "model output rejected: " + why;
        }
        modelMs = msSince(t1);
    }
    if (method != "model")
    {
        if (!extracted) in.content.clear();
        bool extractive = false;
        sum = SummaryPrompts::FallbackItem(in, extractive);
        method = extractive ? "extractive" : "metadata";
    }
    const std::string contentIntegrity = e.m_content ? e.m_content->Sandbox().integrity : std::string();
    const std::string inferenceIntegrity = e.m_inference ? e.m_inference->Sandbox().integrity : std::string();
    const uint64_t peak = e.m_inference ? e.m_inference->PeakCommitBytes() : 0;
    e.StopWorkers();
    CloseHandle(e.m_cancel);
    e.m_cancel = nullptr;

    std::string out;
    WarpJson::Writer j(out);
    j.BeginObject().KV("ok", true).KV("path", path).KV("kind", image ? "image" : "document").KV("type", in.typeLabel)
     .KV("method", method).KV("source", source).KV("model", method == "model" ? e.m_modelName : std::string())
     .KV("brief", sum.brief).KV("detailed", sum.detailed).KV("detail", detail).KV("title", in.title)
     .KV("input_chars", (int64_t)WarpJson::Utf8ToWide(in.content).size()).KV("truncated", truncated)
     .KV("image_width", (int64_t)in.width).KV("image_height", (int64_t)in.height)
     .KV("extract_ms", extractMs).KV("model_ms", modelMs).KV("total_ms", msSince(t0))
     .KV("content_integrity", contentIntegrity).KV("inference_integrity", inferenceIntegrity)
     .KV("inference_peak_commit_mb", (int64_t)(peak >> 20)).KV("prompt_version", (int64_t)SummaryPrompts::kPromptVersion);
    j.Key("stats").Raw(stats);
    if (method != "model" && !rawOutput.empty()) j.KV("raw_output", rawOutput.substr(0, 2000));
    j.EndObject();
    return out;
}

SummaryEngine::Status SummaryEngine::GetStatus()
{
    Status s;
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        s = m_status;
    }
    Blocked();
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        s.paused = m_status.paused;
        s.onBatteryBlocked = m_status.onBatteryBlocked;
        s.enabled = m_status.enabled;
    }
    s.running = m_running.load();
    {
        std::lock_guard<std::mutex> lk(m_statusMtx);
        s.model = m_modelName;
        s.modelFile = U8(m_modelPath);
        s.mmprojFile = U8(m_mmprojPath);
        if (!m_modelResolved || m_inferenceRetryAtMs > NowMs())
        {
            s.modelState = "unavailable";
            s.unavailableReason = m_modelReason.empty() ? s.lastError : m_modelReason;
        }
        else if (s.modelState.empty() || s.modelState == "unavailable") s.modelState = "idle";
    }
    if (s.inferencePid == 0 && s.modelState == "ready") s.modelState = "idle";
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        s.queued = m_queue.size();
        for (const Job& j : m_queue)
        {
            if (j.type == Job::Context) ++s.queuedContext;
            else if (j.priority <= P_FRESH) ++s.queuedFresh;
            else ++s.queuedBacklog;
        }
    }
    return s;
}
