#include "framework.h"
#include "ApiServer.h"
#include "ActivityStore.h"
#include "EntityKey.h"
#include "SummaryEngine.h"
#include "Settings.h"
#include "Logger.h"

#include <sddl.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <set>

#pragma comment(lib, "advapi32.lib")

using WarpJson::Value;
using WarpJson::Writer;

namespace
{
    const int    kWorkerCount     = 8;
    const size_t kMaxQueued       = 64;
    const int    kMaxLongPolls    = 4;
    const DWORD  kFirstReadMs     = 5000;
    const DWORD  kIdleReadMs      = 10000;    // keep-alive: also lets slow clients finish reading
    const DWORD  kWriteMs         = 30000;
    const int    kMaxRequestsPerConnection = 256;

    int64_t NowMs()
    {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u;
        u.LowPart = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        return (int64_t)((u.QuadPart - 116444736000000000ULL) / 10000ULL);
    }
    int64_t NowUtc() { return NowMs() / 1000; }

    std::wstring LowerW(std::wstring s)
    {
        for (wchar_t& c : s) c = (wchar_t)std::towlower(c);
        return s;
    }

    std::wstring FileNameOf(const std::wstring& path)
    {
        size_t p = path.find_last_of(L"\\/");
        return p == std::wstring::npos ? path : path.substr(p + 1);
    }

    bool ListContains(const std::vector<std::wstring>& list, const std::wstring& lowerName)
    {
        for (const std::wstring& s : list)
            if (LowerW(s) == lowerName) return true;
        return false;
    }

    std::wstring CurrentUserSid(bool& elevated)
    {
        elevated = false;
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
        TOKEN_ELEVATION te = {};
        DWORD rl = 0;
        if (GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &rl)) elevated = te.TokenIsElevated != 0;
        CloseHandle(tok);
        return out;
    }

    std::wstring SelfExePath()
    {
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
        return std::wstring(buf, n);
    }
}

ApiClient ApiClient::InProcess()
{
    ApiClient c;
    c.inProcess = true;
    c.pid = GetCurrentProcessId();
    ProcessIdToSessionId(c.pid, &c.sessionId);
    c.activityScope = true;
    c.controlScope = true;
    return c;
}

ApiServer::ApiServer()
{
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_session.evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

ApiServer::~ApiServer()
{
    Stop();
    if (m_session.evt) CloseHandle(m_session.evt);
    if (m_stopEvent) CloseHandle(m_stopEvent);
    if (m_sd) LocalFree(m_sd);
}

std::wstring ApiServer::SessionPipeName(DWORD sessionId)
{
    return L"\\\\.\\pipe\\WarpFileActivityAPI-" + std::to_wstring(sessionId);
}

void ApiServer::Configure(const Deps& deps)
{
    { std::lock_guard<std::mutex> lock(m_searchMtx); m_searchFrames.clear(); }
    m_deps = deps;
    m_startedUtc = NowUtc();
    ProcessIdToSessionId(GetCurrentProcessId(), &m_sessionId);
    m_selfExe = SelfExePath();
    m_session.name = SessionPipeName(m_sessionId);
}

bool ApiServer::Start(const Deps& deps)
{
    if (m_running.load()) return true;
    Configure(deps);

    // Explicit DACL (API-1): network denied first; SYSTEM/Administrators full; the owning user (and,
    // by policy, AppContainer clients) get FILE_GENERIC_READ | FILE_GENERIC_WRITE (0x12019F) - what
    // every standard client requests (GENERIC_READ|GENERIC_WRITE, .NET NamedPipeClientStream InOut).
    // That includes FILE_CREATE_PIPE_INSTANCE, so name squatting is handled by
    // FILE_FLAG_FIRST_PIPE_INSTANCE at startup, remote rejection, caller identification and
    // clients checking GetNamedPipeServerProcessId. Medium label (low when packaged AppContainer
    // clients are allowed by policy).
    bool elevated = false;
    std::wstring sid = CurrentUserSid(elevated);
    (void)elevated;
    WarpSettings s = Settings::Instance().Get();
    std::wstring sddl = L"D:P(D;;GA;;;NU)(A;;GA;;;SY)(A;;GA;;;BA)";
    if (!sid.empty())
        sddl += L"(A;;0x12019f;;;" + sid + L")";
    if (s.apiAllowAppContainerClients) sddl += L"(A;;0x12019f;;;AC)";
    sddl += s.apiAllowAppContainerClients ? L"S:(ML;;NW;;;LW)" : L"S:(ML;;NW;;;ME)";
    if (m_sd) { LocalFree(m_sd); m_sd = nullptr; }
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &m_sd, nullptr))
    {
        WARP_LOG_WARN("api", "explicit pipe security descriptor rejected (%lu); retrying without label", GetLastError());
        std::wstring noLabel = sddl.substr(0, sddl.find(L"S:"));
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(noLabel.c_str(), SDDL_REVISION_1, &m_sd, nullptr))
        {
            WARP_LOG_ERROR("api", "cannot build pipe security descriptor (%lu); API disabled", GetLastError());
            return false;
        }
    }

    ResetEvent(m_stopEvent);
    m_running = true;
    for (int i = 0; i < kWorkerCount; ++i)
        m_workers.emplace_back(&ApiServer::WorkerLoop, this);
    m_acceptThread = std::thread(&ApiServer::AcceptLoop, this);
    WARP_LOG_INFO("api", "API v%d listening on %S", kApiVersion, m_session.name.c_str());
    return true;
}

void ApiServer::Stop()
{
    if (!m_running.exchange(false)) return;
    SetEvent(m_stopEvent);
    if (m_acceptThread.joinable()) m_acceptThread.join();
    {
        std::lock_guard<std::mutex> lk(m_qMtx);   // no worker may sit between its predicate check and wait()
    }
    m_qCv.notify_all();
    for (std::thread& t : m_workers)
        if (t.joinable()) t.join();
    m_workers.clear();
    std::lock_guard<std::mutex> lk(m_qMtx);
    for (Conn& c : m_queue)
    {
        DisconnectNamedPipe(c.pipe);
        CloseHandle(c.pipe);
        if (c.listener) --c.listener->live;
    }
    m_queue.clear();
}

ApiServer::Stats ApiServer::GetStats() const
{
    std::lock_guard<std::mutex> lk(m_statsMtx);
    return m_stats;
}

// =====================================================================
// Listening (API-2)
// =====================================================================
bool ApiServer::CreateInstance(Listener& l)
{
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        const bool first = l.live.load() == 0;
        DWORD openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
        SECURITY_ATTRIBUTES sa = { sizeof(sa), m_sd, FALSE };
        HANDLE h = CreateNamedPipeW(l.name.c_str(), openMode,
                                    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                    PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, &sa);
        if (h == INVALID_HANDLE_VALUE)
        {
            DWORD e = GetLastError();
            if (first && (e == ERROR_ACCESS_DENIED || e == ERROR_PIPE_BUSY))
            {
                if (l.owned || l.retryAtMs == 0)
                    WARP_LOG_WARN("api", "pipe %S is owned by another process (another WARP instance or a squatter)", l.name.c_str());
                l.owned = false;
            }
            else
            {
                WARP_LOG_WARN("api", "CreateNamedPipe(%S) failed: %lu", l.name.c_str(), e);
            }
            l.retryAtMs = NowMs() + (first ? 10000 : 1000);
            std::lock_guard<std::mutex> lk(m_statsMtx);
            m_stats.pipeOwned = l.owned;
            return false;
        }
        if (first && !l.owned) WARP_LOG_INFO("api", "serving %S", l.name.c_str());
        l.owned = true;
        ++l.live;
        {
            std::lock_guard<std::mutex> lk(m_statsMtx);
            m_stats.pipeOwned = true;
        }
        l.pipe = h;
        l.preConnected = false;
        ZeroMemory(&l.ov, sizeof(l.ov));
        l.ov.hEvent = l.evt;
        ResetEvent(l.evt);
        if (ConnectNamedPipe(h, &l.ov))
        {
            l.preConnected = true;
            SetEvent(l.evt);
            return true;
        }
        DWORD e = GetLastError();
        if (e == ERROR_IO_PENDING) return true;
        if (e == ERROR_PIPE_CONNECTED)
        {
            l.preConnected = true;          // client connected between create and connect
            SetEvent(l.evt);
            return true;
        }
        // ERROR_NO_DATA: a client connected and already left (e.g. an availability probe). Re-arm.
        DisconnectNamedPipe(h);
        CloseHandle(h);
        --l.live;
        l.pipe = INVALID_HANDLE_VALUE;
        if (e != ERROR_NO_DATA)
        {
            WARP_LOG_WARN("api", "ConnectNamedPipe(%S) failed: %lu", l.name.c_str(), e);
            l.retryAtMs = NowMs() + 1000;
            return false;
        }
    }
    l.retryAtMs = NowMs() + 100;
    return false;
}

void ApiServer::AcceptLoop()
{
    SetThreadDescription(GetCurrentThread(), L"WARP api accept");
    Listener* ls[1] = { &m_session };
    for (Listener* l : ls) CreateInstance(*l);

    while (m_running.load())
    {
        HANDLE hs[3];
        Listener* who[3];
        DWORD n = 0;
        hs[n] = m_stopEvent; who[n++] = nullptr;
        for (Listener* l : ls)
            if (l->pipe != INVALID_HANDLE_VALUE) { hs[n] = l->evt; who[n++] = l; }
        DWORD wr = WaitForMultipleObjects(n, hs, FALSE, 1000);
        if (!m_running.load() || wr == WAIT_OBJECT_0) break;
        if (wr > WAIT_OBJECT_0 && wr < WAIT_OBJECT_0 + n)
        {
            Listener* l = who[wr - WAIT_OBJECT_0];
            DWORD dummy = 0;
            BOOL ok = l->preConnected ? TRUE : GetOverlappedResult(l->pipe, &l->ov, &dummy, FALSE);
            HANDLE connected = l->pipe;
            l->pipe = INVALID_HANDLE_VALUE;
            CreateInstance(*l);                     // re-arm BEFORE serving (API-2)
            if (!ok)
            {
                DisconnectNamedPipe(connected);
                CloseHandle(connected);
                --l->live;
            }
            else
            {
                bool queued = false;
                {
                    std::lock_guard<std::mutex> lk(m_qMtx);
                    if (m_queue.size() < kMaxQueued)
                    {
                        m_queue.push_back(Conn{ connected, l });
                        queued = true;
                    }
                }
                if (queued) m_qCv.notify_one();
                else
                {
                    // Tell the client why instead of a silent disconnect; closing (not disconnecting)
                    // keeps the reply readable after this end is gone.
                    HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    if (evt)
                    {
                        WriteMessage(connected, evt, Error("busy", "the server is busy; retry shortly"), 1000);
                        CloseHandle(evt);
                    }
                    CloseHandle(connected);
                    --l->live;
                    std::lock_guard<std::mutex> lk(m_statsMtx);
                    ++m_stats.busy;
                }
            }
        }
        int64_t now = NowMs();
        for (Listener* l : ls)
            if (l->pipe == INVALID_HANDLE_VALUE && now >= l->retryAtMs) CreateInstance(*l);
    }

    for (Listener* l : ls)
    {
        if (l->pipe == INVALID_HANDLE_VALUE) continue;
        CancelIoEx(l->pipe, &l->ov);
        DWORD dummy = 0;
        GetOverlappedResult(l->pipe, &l->ov, &dummy, TRUE);
        CloseHandle(l->pipe);
        l->pipe = INVALID_HANDLE_VALUE;
        --l->live;
    }
}

void ApiServer::WorkerLoop()
{
    SetThreadDescription(GetCurrentThread(), L"WARP api worker");
    for (;;)
    {
        Conn c{};
        {
            std::unique_lock<std::mutex> lk(m_qMtx);
            m_qCv.wait(lk, [this] { return !m_queue.empty() || !m_running.load(); });
            if (m_queue.empty()) return;
            c = m_queue.front();
            m_queue.pop_front();
        }
        {
            std::lock_guard<std::mutex> lk(m_statsMtx);
            ++m_stats.activeConnections;
        }
        Serve(c.pipe, c.listener);
        std::lock_guard<std::mutex> lk(m_statsMtx);
        --m_stats.activeConnections;
    }
}

// =====================================================================
// Per-connection I/O (API-3, API-5)
// =====================================================================
bool ApiServer::ReadMessage(HANDLE pipe, HANDLE evt, std::string& out, DWORD timeoutMs, bool& tooLarge)
{
    out.clear();
    tooLarge = false;
    std::vector<char> buf(65536);
    for (;;)
    {
        OVERLAPPED ov = {};
        ov.hEvent = evt;
        ResetEvent(evt);
        DWORD n = 0;
        BOOL ok = ReadFile(pipe, buf.data(), (DWORD)buf.size(), &n, &ov);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && err == ERROR_IO_PENDING)
        {
            HANDLE hs[2] = { evt, m_stopEvent };
            DWORD wr = WaitForMultipleObjects(2, hs, FALSE, timeoutMs);
            if (wr != WAIT_OBJECT_0)
            {
                CancelIoEx(pipe, &ov);
                GetOverlappedResult(pipe, &ov, &n, TRUE);
                return false;
            }
            ok = GetOverlappedResult(pipe, &ov, &n, FALSE);
            err = ok ? ERROR_SUCCESS : GetLastError();
        }
        else if (!ok && err == ERROR_MORE_DATA)
        {
            ok = GetOverlappedResult(pipe, &ov, &n, FALSE);
            err = ok ? ERROR_SUCCESS : GetLastError();
        }
        if (n > 0)
        {
            if (out.size() + n > kMaxRequestBytes)
            {
                tooLarge = true;
                return false;
            }
            out.append(buf.data(), n);
        }
        if (ok) return !out.empty();
        if (err == ERROR_MORE_DATA) continue;      // rest of the same message
        return false;                              // ERROR_BROKEN_PIPE: client closed
    }
}

bool ApiServer::WriteMessage(HANDLE pipe, HANDLE evt, const std::string& data, DWORD timeoutMs)
{
    OVERLAPPED ov = {};
    ov.hEvent = evt;
    ResetEvent(evt);
    DWORD n = 0;
    BOOL ok = WriteFile(pipe, data.data(), (DWORD)data.size(), &n, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING)
    {
        HANDLE hs[2] = { evt, m_stopEvent };
        DWORD wr = WaitForMultipleObjects(2, hs, FALSE, timeoutMs);
        if (wr != WAIT_OBJECT_0)
        {
            CancelIoEx(pipe, &ov);
            GetOverlappedResult(pipe, &ov, &n, TRUE);
            return false;
        }
        ok = GetOverlappedResult(pipe, &ov, &n, FALSE);
    }
    return ok && n == data.size();
}

ApiClient ApiServer::IdentifyClient(HANDLE pipe, std::string& rejectCode)
{
    ApiClient c;
    rejectCode.clear();
    GetNamedPipeClientProcessId(pipe, &c.pid);
    if (!GetNamedPipeClientSessionId(pipe, &c.sessionId)) c.sessionId = (DWORD)-1;
    if (c.pid)
    {
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, c.pid);
        if (hp)
        {
            wchar_t buf[MAX_PATH * 2] = {};
            DWORD len = (DWORD)(sizeof(buf) / sizeof(buf[0]));
            if (QueryFullProcessImageNameW(hp, 0, buf, &len)) c.exePath.assign(buf, len);
            CloseHandle(hp);
        }
    }
    WarpSettings s = Settings::Instance().Get();
    std::wstring name = LowerW(FileNameOf(c.exePath));
    if (!s.apiAllowedClients.empty() && (name.empty() || !ListContains(s.apiAllowedClients, name)))
        rejectCode = "unauthorized";
    c.activityScope = !s.apiRestrictActivityScope || (!name.empty() && ListContains(s.apiActivityClients, name));
    c.controlScope = !c.exePath.empty() && LowerW(c.exePath) == LowerW(m_selfExe);
    return c;
}

void ApiServer::Serve(HANDLE pipe, Listener* l)
{
    HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::string reject;
    ApiClient c = IdentifyClient(pipe, reject);
    if (!reject.empty())
    {
        std::lock_guard<std::mutex> lk(m_statsMtx);
        ++m_stats.rejected;
    }
    for (int i = 0; i < kMaxRequestsPerConnection && m_running.load(); ++i)
    {
        std::string req;
        bool tooLarge = false;
        if (!ReadMessage(pipe, evt, req, i == 0 ? kFirstReadMs : kIdleReadMs, tooLarge))
        {
            if (tooLarge)
                WriteMessage(pipe, evt, Error("request_too_large", "requests are limited to 1 MiB"), 5000);
            break;
        }
        std::string resp;
        if (!reject.empty())
            resp = Error("unauthorized", "this client is not in the API allow-list (policy ApiAllowedClients)");
        else
            resp = Handle(req, c);
        if (!WriteMessage(pipe, evt, resp, kWriteMs)) break;
        if (!reject.empty()) break;
        // Keep-alive must not starve queued clients: hand the worker over (the client reconnects).
        bool othersWaiting = false;
        {
            std::lock_guard<std::mutex> lk(m_qMtx);
            othersWaiting = !m_queue.empty();
        }
        if (othersWaiting) break;
    }
    // CloseHandle only: DisconnectNamedPipe would discard a reply the client has not read yet (every
    // connection gets a fresh instance, so there is nothing to reuse).
    CloseHandle(pipe);
    if (evt) CloseHandle(evt);
    if (l) --l->live;
}

// =====================================================================
// Request handling
// =====================================================================
namespace
{
    const char* const kActivityOps[] = {
        "QueryActivity", "GetSubjectSummaries", "SearchActivity", "GetContextSummary", "ListContextSummaries",
        "GetSearchContext", "ScoreCandidates",
    };
    const char* const kControlOps[] = { "Purge", "Pause", "Resume" };

    bool In(const char* const* list, size_t n, const std::string& s)
    {
        for (size_t i = 0; i < n; ++i) if (s == list[i]) return true;
        return false;
    }

    int64_t ClampI(int64_t v, int64_t lo, int64_t hi) { return v < lo ? lo : (v > hi ? hi : v); }

    // "kinds": ["document","image","app","web"] -> bit mask (0 = invalid entry present).
    bool ParseKinds(const Value& v, uint32_t& kinds)
    {
        kinds = SUBJECT_ALL;
        if (v.isNull()) return true;
        if (!v.isArray()) return false;
        if (v.size() == 0) return true;
        kinds = 0;
        for (const Value& k : v.items())
        {
            const uint32_t bit = k.isString() ? SubjectKindBit(k.asString()) : 0;
            if (!bit) return false;
            kinds |= bit;
        }
        return true;
    }

    // Time window from start/end (UTC seconds) or window_secs. Returns false with a message when invalid.
    bool ParseWindow(const Value& req, int64_t defaultSecs, int64_t maxSecs, int64_t& startMs, int64_t& endMs, std::string& message)
    {
        const int64_t now = NowUtc();
        if (req.has("start") || req.has("end"))
        {
            if (!req.get("start").isInteger() || (req.has("end") && !req.get("end").isInteger()))
            {
                message = "'start' and 'end' must be integer UTC Unix seconds";
                return false;
            }
            const int64_t start = req.get("start").asInt64(0);
            const int64_t end = req.has("end") ? req.get("end").asInt64(now) : now;
            if (start < 0 || end <= start || end - start > maxSecs)
            {
                message = "use 0 <= start < end with a window of at most " + std::to_string(maxSecs / 86400) + " days";
                return false;
            }
            startMs = start * 1000;
            endMs = end * 1000 + 999;
            return true;
        }
        const Value& wv = req.get("window_secs");
        if (!wv.isNull() && !wv.isInteger()) { message = "'window_secs' must be an integer"; return false; }
        const int64_t secs = ClampI(wv.asInt64(defaultSecs), 60, maxSecs);
        endMs = NowMs();
        startMs = endMs - secs * 1000;
        return true;
    }

    void WriteSubject(Writer& w, const SubjectInfo& s)
    {
        w.Key("subject").BeginObject().KV("key", s.key).KV("kind", s.kind).KV("display", s.display);
        if (!s.context.empty()) w.KV("context", s.context);
        if (!s.locator.empty()) w.KV("locator", s.locator);
        if (!s.host.empty()) w.KV("host", s.host);
        w.KV("first_seen_ms", s.firstMs).KV("last_seen_ms", s.lastMs).KV("state", s.state);
        if (!s.stateDetail.empty()) w.KV("state_detail", s.stateDetail);
        w.EndObject();
        if (!s.summaryId) { w.KNull("summary"); return; }
        w.Key("summary").BeginObject().KV("id", s.summaryId).KV("brief", s.brief).KV("detailed", s.detailed)
         .KV("method", s.method);
        if (!s.source.empty()) w.KV("source", s.source);
        if (!s.model.empty()) w.KV("model", s.model);
        if (s.sourceModifiedMs > 0) w.KV("modified_ms", s.sourceModifiedMs);
        w.KV("truncated_input", s.truncated).KV("generated_ms", s.summaryCreatedMs).EndObject();
    }

    std::string SearchPrivacyStamp()
    {
        std::string values;
        for (const auto& value : Settings::Instance().Describe())
            values += WarpJson::WideToUtf8(value.first) + "=" + WarpJson::WideToUtf8(value.second) + "\n";
        return Evidence::Fingerprint(values);
    }

    bool AbsoluteSearchPath(const std::string& value)
    {
        if (value.empty() || value.size() > 32768 || value.find('\0') != std::string::npos) return false;
        auto path = WarpJson::Utf8ToWide(value);
        return (path.size() >= 3 && iswalpha(path[0]) && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')) ||
            (path.size() > 2 && path[0] == L'\\' && path[1] == L'\\');
    }
}

std::string ApiServer::Error(const char* code, const std::string& message, const Value& details)
{
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", false);
    w.Key("error").BeginObject().KV("code", code).KV("message", message);
    if (!details.isNull()) w.Key("details").Value(details);
    w.EndObject();
    w.EndObject();
    return out;
}

std::string ApiServer::Handle(const std::string& request, const ApiClient& client)
{
    {
        std::lock_guard<std::mutex> lk(m_statsMtx);
        ++m_stats.requests;
    }
    std::string resp;
    try
    {
        WarpJson::ParseResult pr = WarpJson::Parse(request, 32);
        if (!pr.ok)
            resp = Error("invalid_json", pr.error + " (offset " + std::to_string(pr.errorOffset) + ")");
        else if (!pr.value.isObject())
            resp = Error("invalid_request", "the request must be a JSON object");
        else
            resp = Dispatch(pr.value, client);
    }
    catch (const std::bad_alloc&) { resp = Error("internal_error", "out of memory"); }
    catch (const std::exception& e) { resp = Error("internal_error", e.what()); }
    catch (...) { resp = Error("internal_error", "unexpected failure"); }

    static const std::string kErrPrefix = "{\"api_version\":" + std::to_string(kApiVersion) + ",\"ok\":false";
    if (resp.compare(0, kErrPrefix.size(), kErrPrefix) == 0)
    {
        std::lock_guard<std::mutex> lk(m_statsMtx);
        ++m_stats.errors;
    }
    return resp;
}

std::string ApiServer::Dispatch(const Value& req, const ApiClient& c)
{
    if (!req.get("op").isString() || req.get("op").asString().empty())
        return Error("invalid_request", "every request needs an 'op' string (see API.md)");
    const std::string op = req.get("op").asString();

    // Health ops answer even when the store is down - that is exactly when they are needed.
    if (op == "Ping")
    {
        std::string out;
        Writer w(out);
        w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).KV("pong", true)
         .KV("now", NowUtc()).KV("version", m_deps.productVersion)
         .KV("store_open", m_deps.store && m_deps.store->IsOpen()).EndObject();
        return out;
    }
    if (op == "GetStatus") return GetStatus(c);

    if (In(kControlOps, sizeof(kControlOps) / sizeof(kControlOps[0]), op) && !c.controlScope && !c.inProcess)
        return Error("forbidden", "control operations are only available to WARP itself");
    if (In(kActivityOps, sizeof(kActivityOps) / sizeof(kActivityOps[0]), op) && !c.activityScope)
        return Error("forbidden", "the activity scope is not granted to this client (policy ApiActivityClients)");
    if (!m_deps.store || !m_deps.store->IsOpen())
        return Error("unavailable", "the activity store is not open");

    if (op == "QueryActivity")         return QueryActivity(req);
    if (op == "GetSubjectSummaries")   return GetSubjectSummaries(req);
    if (op == "SearchActivity")        return SearchActivity(req);
    if (op == "GetContextSummary")     return GetContextSummary(req);
    if (op == "ListContextSummaries")  return ListContextSummaries(req);
    if (op == "WaitForChanges")        return WaitForChanges(req);
    if (op == "GetSearchContext")      return GetSearchContext(req);
    if (op == "ScoreCandidates")       return ScoreCandidates(req);
    if (op == "Purge")                 return Purge(req);
    if (op == "Pause")                 return Pause(req, false);
    if (op == "Resume")                return Pause(req, true);
    return Error("unknown_op", "unknown op '" + op + "' (API v3; see API.md)");
}

std::string ApiServer::QueryActivity(const Value& req)
{
    int64_t startMs = 0, endMs = 0;
    std::string message;
    if (!ParseWindow(req, 3600, 31LL * 86400, startMs, endMs, message)) return Error("invalid_request", message);
    uint32_t kinds = SUBJECT_ALL;
    if (!ParseKinds(req.get("kinds"), kinds)) return Error("invalid_request", "'kinds' must list document, image, app and/or web");
    if (req.has("limit") && !req.get("limit").isInteger()) return Error("invalid_request", "'limit' must be an integer");
    const int limit = (int)ClampI(req.get("limit").asInt64(100), 1, 500);
    const bool detailed = req.get("include_detailed").asBool(false);
    int64_t beforeMs = 0, beforeId = 0;
    std::string beforeType;
    if (req.has("cursor"))
    {
        // Opaque to clients: "<end_ms>:<type>:<id>" of the last row of the previous page.
        const std::string cur = req.get("cursor").asString();
        const size_t a = cur.find(':'), b = a == std::string::npos ? std::string::npos : cur.find(':', a + 1);
        if (!req.get("cursor").isString() || b == std::string::npos) return Error("invalid_request", "'cursor' is not a cursor returned by QueryActivity");
        beforeMs = _strtoi64(cur.substr(0, a).c_str(), nullptr, 10);
        beforeType = cur.substr(a + 1, b - a - 1);
        beforeId = _strtoi64(cur.substr(b + 1).c_str(), nullptr, 10);
        if (beforeMs <= 0 || beforeId <= 0 || (beforeType != "file" && beforeType != "launch" && beforeType != "browse" && beforeType != "focus"))
            return Error("invalid_request", "'cursor' is not a cursor returned by QueryActivity");
    }
    const auto rows = m_deps.store->QueryActivity(startMs, endMs, kinds, limit + 1, beforeMs, beforeType, beforeId);
    const bool more = (int)rows.size() > limit;
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).KV("start_ms", startMs).KV("end_ms", endMs)
     .Key("activities").BeginArray();
    for (size_t i = 0; i < rows.size() && (int)i < limit; ++i)
    {
        const ActivityItem& a = rows[i];
        w.BeginObject().KV("type", a.type).KV("id", a.id).KV("start_ms", a.startMs).KV("end_ms", a.endMs).KV("action", a.action);
        if (!a.app.empty()) w.KV("app", a.app);
        if (!a.title.empty()) w.KV("title", a.title);
        if (!a.path.empty()) w.KV("path", a.path);
        if (a.activeSecs >= 0) w.KV("active_secs", (int64_t)a.activeSecs);
        w.Key("subject").BeginObject().KV("key", a.subjectKey).KV("kind", a.subjectKind).KV("display", a.subjectDisplay)
         .KV("state", a.subjectState);
        if (!a.subjectContext.empty()) w.KV("context", a.subjectContext);
        if (!a.subjectLocator.empty()) w.KV("locator", a.subjectLocator);
        w.EndObject();
        if (!a.summaryId) w.KNull("summary");
        else
        {
            w.Key("summary").BeginObject().KV("id", a.summaryId).KV("brief", a.brief);
            if (detailed) w.KV("detailed", a.detailed);
            w.KV("method", a.method);
            if (a.sourceModifiedMs > 0) w.KV("modified_ms", a.sourceModifiedMs);
            w.EndObject();
        }
        w.EndObject();
    }
    w.EndArray();
    if (more)
    {
        const ActivityItem& last = rows[(size_t)limit - 1];
        w.KV("next_cursor", std::to_string(last.endMs) + ":" + last.type + ":" + std::to_string(last.id));
    }
    else w.KNull("next_cursor");
    w.EndObject();
    return out;
}

std::string ApiServer::GetSubjectSummaries(const Value& req)
{
    const Value& keys = req.get("keys");
    if (!keys.isArray() || keys.size() == 0 || keys.size() > 256)
        return Error("invalid_request", "'keys' must be an array of 1..256 paths, URLs, app ids or subject keys");
    std::vector<std::string> inputs, normalized;
    for (const Value& k : keys.items())
    {
        if (!k.isString() || k.asString().empty() || k.asString().size() > 32768)
            return Error("invalid_request", "every entry of 'keys' must be a non-empty string");
        inputs.push_back(k.asString());
        normalized.push_back(EntityKey::NormalizeKey(WarpJson::Utf8ToWide(k.asString())));
    }
    const auto found = m_deps.store->GetSubjects(normalized);
    std::map<std::string, const SubjectInfo*> byKey;
    for (const SubjectInfo& s : found) byKey[s.key] = &s;
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).Key("results").BeginArray();
    for (size_t i = 0; i < inputs.size(); ++i)
    {
        w.BeginObject().KV("input", inputs[i]).KV("key", normalized[i]);
        auto it = byKey.find(normalized[i]);
        w.KV("found", it != byKey.end());
        if (it != byKey.end()) WriteSubject(w, *it->second);
        w.EndObject();
    }
    w.EndArray().EndObject();
    return out;
}

std::string ApiServer::SearchActivity(const Value& req)
{
    if (!req.get("query").isString() || req.get("query").asString().empty() || req.get("query").asString().size() > 1024)
        return Error("invalid_request", "'query' must be a non-empty string of at most 1024 UTF-8 bytes");
    uint32_t kinds = SUBJECT_ALL;
    if (!ParseKinds(req.get("kinds"), kinds)) return Error("invalid_request", "'kinds' must list document, image, app and/or web");
    const int limit = (int)ClampI(req.get("limit").asInt64(20), 1, 100);
    const auto hits = m_deps.store->SearchSubjects(req.get("query").asString(), kinds, limit);
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).Key("results").BeginArray();
    for (const SubjectInfo& s : hits)
    {
        w.BeginObject();
        WriteSubject(w, s);
        w.EndObject();
    }
    w.EndArray().EndObject();
    return out;
}

std::string ApiServer::GetContextSummary(const Value& req)
{
    if (!m_deps.engine) return Error("unavailable", "the summary engine is not running");
    int64_t startMs = 0, endMs = 0;
    std::string message;
    if (!ParseWindow(req, 3600, 31LL * 86400, startMs, endMs, message)) return Error("invalid_request", message);
    uint32_t kinds = SUBJECT_ALL;
    if (!ParseKinds(req.get("kinds"), kinds)) return Error("invalid_request", "'kinds' must list document, image, app and/or web");
    if (req.has("wait_ms") && !req.get("wait_ms").isInteger()) return Error("invalid_request", "'wait_ms' must be an integer");
    SummaryEngine::ContextRequest r;
    r.startMs = startMs;
    r.endMs = endMs;
    r.kinds = kinds;
    r.waitMs = (DWORD)ClampI(req.get("wait_ms").asInt64(0), 0, 120000);
    r.refresh = req.get("refresh").asBool(false);
    const SummaryEngine::ContextResult res = m_deps.engine->GetContext(r);
    const bool includeItems = req.get("include_items").asBool(true);
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).Key("context").BeginObject()
     .KV("status", res.status).KV("cached", res.cached).KV("start_ms", res.startMs).KV("end_ms", res.endMs)
     .KV("scope", res.scope).KV("brief", res.brief).KV("detailed", res.detailed).KV("method", res.method)
     .KV("stale", res.stale).KV("updating", res.updating);
    if (!res.model.empty()) w.KV("model", res.model);
    if (res.id) w.KV("id", res.id).KV("generated_ms", res.generatedMs);
    if (!res.signature.empty()) w.KV("signature", res.signature);
    w.KV("item_count", (int64_t)res.items.size()).KV("pending_items", (int64_t)res.pendingItems);
    if (includeItems)
    {
        w.Key("items").BeginArray();
        for (const WindowSubject& i : res.items)
        {
            w.BeginObject().KV("key", i.subject.key).KV("kind", i.subject.kind).KV("display", i.subject.display)
             .KV("active_secs", (int64_t)i.activeSecs).KV("opens", (int64_t)i.opens).KV("edits", (int64_t)i.edits)
             .KV("visits", (int64_t)i.visits).KV("launches", (int64_t)i.launches).KV("last_ms", i.lastMs);
            if (!i.app.empty()) w.KV("app", i.app);
            if (!i.subject.context.empty()) w.KV("context", i.subject.context);
            w.KV("summary_status", i.subject.summaryId ? "ready" : "pending");
            if (i.subject.summaryId) w.KV("brief", i.subject.brief);
            w.EndObject();
        }
        w.EndArray();
    }
    w.EndObject().EndObject();
    return out;
}

std::string ApiServer::ListContextSummaries(const Value& req)
{
    int64_t startMs = 0, endMs = 0;
    std::string message;
    if (!ParseWindow(req, 86400, 400LL * 86400, startMs, endMs, message)) return Error("invalid_request", message);
    const std::string kind = req.get("kind").asString(std::string());
    if (req.has("kind") && kind != "hourly" && kind != "window") return Error("invalid_request", "'kind' must be hourly or window");
    const int limit = (int)ClampI(req.get("limit").asInt64(48), 1, 500);
    const auto rows = m_deps.store->ListContextSummaries(startMs, endMs, kind, limit);
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).Key("summaries").BeginArray();
    for (const ContextSummaryRow& r : rows)
    {
        w.BeginObject().KV("id", r.id).KV("kind", r.kind).KV("scope", r.scope).KV("start_ms", r.startMs).KV("end_ms", r.endMs)
         .KV("brief", r.brief).KV("detailed", r.detailed).KV("method", r.method);
        if (!r.model.empty()) w.KV("model", r.model);
        w.KV("item_count", (int64_t)r.itemCount).KV("generated_ms", r.createdMs);
        WarpJson::ParseResult items = WarpJson::Parse(r.itemsJson);
        if (items.ok) w.Key("items").Value(items.value);
        w.EndObject();
    }
    w.EndArray().EndObject();
    return out;
}

std::string ApiServer::WaitForChanges(const Value& req)
{
    const Value& sv = req.has("since") ? req.get("since") : req.get("since_seq");
    int64_t since = (std::max)((int64_t)0, sv.asInt64(0));
    DWORD timeout = (DWORD)ClampI(req.get("timeout_ms").asInt64(20000), 0, 25000);
    bool changed = false;
    bool throttled = false;
    if (++m_longPolls > kMaxLongPolls) throttled = true;
    else
    {
        // Wait in slices so Stop() never has to wait for a parked long-poll.
        const ULONGLONG deadline = GetTickCount64() + timeout;
        for (;;)
        {
            const ULONGLONG tick = GetTickCount64();
            const DWORD slice = tick >= deadline ? 0 : (DWORD)(std::min<ULONGLONG>)(deadline - tick, 250);
            changed = m_deps.store->WaitForChange(since, slice);
            if (changed || slice == 0 || !m_deps.store->IsOpen() || WaitForSingleObject(m_stopEvent, 0) == WAIT_OBJECT_0)
                break;
        }
    }
    --m_longPolls;
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).KV("changed", changed || m_deps.store->CurrentChangeSeq() > since)
     .KV("current", m_deps.store->CurrentChangeSeq()).KV("reset_seq", m_deps.store->ResetSeq());
    if (throttled) w.KV("retry_after_ms", (int64_t)1000);
    w.EndObject();
    return out;
}

std::string ApiServer::GetSearchContext(const Value& req)
{
    const int64_t now = NowUtc();
    const auto mode = req.get("mode").asString("current");
    if ((req.has("mode") && !req.get("mode").isString()) || (mode != "current" && mode != "interval"))
        return Error("invalid_request", "mode must be current or interval");
    const bool historical = mode == "interval";
    const int64_t end = historical ? req.get("end").asInt64(-1) : now;
    const int64_t start = historical ? req.get("start").asInt64(-1) : now - 900;
    const int64_t asOf = req.get("as_of").asInt64(now);
    if ((historical && (!req.get("start").isInteger() || !req.get("end").isInteger())) ||
        (!historical && (req.has("start") || req.has("end") || req.has("as_of"))) ||
        (req.has("as_of") && !req.get("as_of").isInteger()) || start < 0 ||
        end <= start || end - start > 30LL * 86400 || end > asOf || asOf > now)
        return Error("invalid_request", "Use current, or an interval with 0 <= start < end <= as_of <= now (maximum 30 days).");
    const auto epoch = m_deps.store->EvidenceEpoch();
    const auto privacy = SearchPrivacyStamp();
    const auto evidence = m_deps.store->ReadEvidence(start * 1000, end * 1000, asOf * 1000 + 999, historical ? 20000 : 2048, true);
    const std::string presence = (!historical && m_deps.presence) ? m_deps.presence() : std::string();
    auto frame = ContextIntelligence::BuildSearch(evidence, historical, presence);
    if (!frame.available) return Error("unavailable", "the evidence snapshot could not be read");
    if (epoch != m_deps.store->EvidenceEpoch() || privacy != SearchPrivacyStamp())
        return Error("context_invalidated", "privacy or retained evidence changed; start a new search");
    const auto id = Evidence::NewId("search");
    const int64_t expires = NowMs() + 60000;
    {
        std::lock_guard<std::mutex> lock(m_searchMtx);
        for (auto it = m_searchFrames.begin(); it != m_searchFrames.end();)
            it = it->second.expiresMs < NowMs() || it->second.epoch != epoch ? m_searchFrames.erase(it) : std::next(it);
        if (m_searchFrames.size() >= 32)
        {
            const auto oldest = std::min_element(m_searchFrames.begin(), m_searchFrames.end(),
                [](const auto& a, const auto& b) { return a.second.expiresMs < b.second.expiresMs; });
            m_searchFrames.erase(oldest);
        }
        m_searchFrames.emplace(id, FrozenSearch{ frame, epoch, expires, privacy });
    }
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).KV("context_ref", id)
     .KV("expires_ms", expires).KV("model_on_request_path", false)
     .Key("capabilities").BeginObject().KV("candidate_ids", true).EndObject()
     .Key("context").Raw(ContextIntelligence::Json(frame)).EndObject();
    return out;
}

std::string ApiServer::ScoreCandidates(const Value& req)
{
    if (!req.get("context_ref").isString() || req.get("context_ref").asString().size() > 128 ||
        !req.get("query").isString() || req.get("query").asString().empty() || req.get("query").asString().size() > 1024 ||
        !req.get("candidates").isArray() || req.get("candidates").size() == 0 || req.get("candidates").size() > 256)
        return Error("invalid_request", "Provide a context_ref, query (1..1024 UTF-8 bytes), and 1..256 candidates.");
    const auto intent = req.get("intent").asString("general");
    if ((req.has("intent") && !req.get("intent").isString()) ||
        (intent != "general" && intent != "download" && intent != "open" && intent != "modify"))
        return Error("invalid_request", "intent must be general, download, open, or modify");
    const auto& correlation = req.get("correlation");
    if (req.has("correlation") && (!correlation.isString() ||
        (correlation.asString() != "canonical_key" && correlation.asString() != "candidate_id")))
        return Error("invalid_request", "correlation must be canonical_key (default) or candidate_id.");
    const bool withIds = correlation.asString() == "candidate_id";
    const auto& rows = req.get("candidates").items();
    auto invalid = [&](size_t index, const char* field, const char* reason, const char* message, int64_t duplicate = -1) {
        auto details = Value::Object();
        details.set("candidate_index", Value::Int((int64_t)index));
        details.set("field", Value::String(field));
        details.set("reason", Value::String(reason));
        if (duplicate >= 0) details.set("duplicate_of", Value::Int(duplicate));
        return Error("invalid_request", message, details);
    };
    std::vector<ContextIntelligence::Candidate> candidates;
    std::map<std::string, size_t> identities;
    for (const auto& value : rows)
    {
        const auto index = candidates.size();
        if (!value.isObject())
            return invalid(index, "candidate", "invalid_type", "Each candidate must be an object.");
        if (!value.get("key").isString() || !AbsoluteSearchPath(value.get("key").asString()))
            return invalid(index, "key", "invalid_path", "Each candidate key must be an absolute Windows file path.");
        if (!value.get("base_score").isNumber() || !std::isfinite(value.get("base_score").asDouble()) ||
            value.get("base_score").asDouble() < 0 || value.get("base_score").asDouble() > 200)
            return invalid(index, "base_score", "invalid_base_score", "base_score must be finite and in [0,200].");
        if (value.has("name") && (!value.get("name").isString() || value.get("name").asString().size() > 1024))
            return invalid(index, "name", "invalid_metadata", "name must be a string of at most 1024 UTF-8 bytes.");
        if (value.has("title") && (!value.get("title").isString() || value.get("title").asString().size() > 2048))
            return invalid(index, "title", "invalid_metadata", "title must be a string of at most 2048 UTF-8 bytes.");
        if (value.has("exact") && !value.get("exact").isBool())
            return invalid(index, "exact", "invalid_type", "exact must be a boolean.");
        ContextIntelligence::Candidate candidate;
        if (withIds)
        {
            const auto& id = value.get("candidate_id");
            const auto fields = std::count_if(value.members().begin(), value.members().end(),
                [](const auto& member) { return member.first == "candidate_id"; });
            if (fields != 1 || !id.isString() || id.asString().empty() || id.asString().size() > 128 ||
                id.asString().find('\0') != std::string::npos)
                return invalid(index, "candidate_id", "invalid_candidate_id",
                    "ID correlation requires one nonempty candidate_id string (at most 128 UTF-8 bytes, no NUL) on every candidate.");
            candidate.candidateId = id.asString();
        }
        candidate.key = EntityKey::FileKey(WarpJson::Utf8ToWide(value.get("key").asString()));
        const auto inserted = identities.emplace(withIds ? candidate.candidateId : candidate.key, index);
        if (!inserted.second)
            return invalid(index, withIds ? "candidate_id" : "key",
                withIds ? "duplicate_candidate_id" : "duplicate_canonical_key",
                withIds ? "candidate_id values must be unique within the request." :
                    "Candidate keys must be unique after normalization; use correlation=candidate_id with unique IDs to correlate aliases.",
                (int64_t)inserted.first->second);
        candidate.name = value.get("name").asString();
        candidate.title = value.get("title").asString();
        candidate.baseScore = value.get("base_score").asDouble();
        candidate.exact = value.get("exact").asBool();
        candidates.push_back(std::move(candidate));
    }
    FrozenSearch frozen;
    {
        std::lock_guard<std::mutex> lock(m_searchMtx);
        const auto it = m_searchFrames.find(req.get("context_ref").asString());
        if (it == m_searchFrames.end()) return Error("context_expired", "Start a new search with GetSearchContext.");
        frozen = it->second;
    }
    if (frozen.expiresMs < NowMs()) return Error("context_expired", "The frozen context expired; keep baseline results.");
    if (frozen.epoch != m_deps.store->EvidenceEpoch() || frozen.privacy != SearchPrivacyStamp())
    {
        std::lock_guard<std::mutex> lock(m_searchMtx);
        m_searchFrames.clear();
        return Error("context_invalidated", "Privacy or retention changed; discard derived features.");
    }
    const auto features = ContextIntelligence::Score(frozen.frame, req.get("query").asString(), intent, candidates, NowMs());
    if (frozen.epoch != m_deps.store->EvidenceEpoch() || frozen.privacy != SearchPrivacyStamp())
        return Error("context_invalidated", "Privacy or retention changed while scoring.");
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true)
     .KV("context_ref", req.get("context_ref").asString()).KV("rule_version", "phase-c-rank-1")
     .KV("input_watermark", frozen.frame.watermark).KV("expires_ms", frozen.expiresMs)
     .KV("partial", frozen.frame.partial).KV("max_score_delta", 8).KV("exact_matches_first", true)
     .KV("query_and_candidates_persisted", false).Key("candidates").BeginArray();
    for (const auto& feature : features) ContextIntelligence::Write(w, feature);
    w.EndArray().EndObject();
    return out;
}

std::string ApiServer::GetStatus(const ApiClient& c)
{
    const int64_t now = NowUtc();
    WarpSettings s = Settings::Instance().Get();
    // Settings (exclusion lists name sensitive sites/folders) and log lines (may contain paths) are
    // only for WARP's own CLI / tray; other clients get the health summary.
    const bool full = c.inProcess || c.controlScope;
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).KV("version", m_deps.productVersion)
     .KV("pid", (int64_t)GetCurrentProcessId()).KV("session_id", (int64_t)m_sessionId)
     .KV("started_utc", m_startedUtc).KV("uptime_secs", now - m_startedUtc)
     .KV("paused", Settings::Instance().IsPaused(now)).KV("paused_until", s.pausedUntilUtc)
     .KV("consent_acknowledged", s.consentAcknowledged);

    if (m_deps.store)
    {
        ActivityStore::Stats st = m_deps.store->GetStats();
        int64_t subjects = 0, summaries = 0, contexts = 0;
        if (m_deps.store->IsOpen()) m_deps.store->CountSummaries(subjects, summaries, contexts);
        w.Key("store").BeginObject().KV("open", m_deps.store->IsOpen());
        if (full) w.KV("path", m_deps.store->Path());
        w.KV("schema_version", (int64_t)st.schemaVersion).KV("integrity", st.integrity)
         .KV("db_bytes", st.dbBytes).KV("wal_bytes", st.walBytes).KV("queue_depth", (int64_t)st.queueDepth)
         .KV("enqueued", (uint64_t)st.enqueued).KV("dropped", (uint64_t)st.dropped).KV("written", (uint64_t)st.written)
         .KV("batches", (uint64_t)st.batches).KV("write_errors", (uint64_t)st.writeErrors).KV("last_commit_utc", st.lastCommitUtc)
         .KV("change_seq", st.changeSeq).KV("reset_seq", st.resetSeq)
         .KV("raw_retention_days", (int64_t)st.rawRetentionDays).KV("summary_retention_days", (int64_t)st.summaryRetentionDays)
         .KV("subjects", subjects).KV("summaries", summaries).KV("context_summaries", contexts)
         .KV("withheld", (uint64_t)st.withheld).EndObject();
    }
    if (m_deps.engine)
    {
        const SummaryEngine::Status e = m_deps.engine->GetStatus();
        w.Key("summaries").BeginObject().KV("enabled", e.enabled).KV("running", e.running).KV("paused", e.paused)
         .KV("blocked_on_battery", e.onBatteryBlocked).KV("model_state", e.modelState).KV("model", e.model);
        if (!e.unavailableReason.empty()) w.KV("unavailable_reason", e.unavailableReason);
        if (full)
        {
            w.KV("model_file", e.modelFile).KV("projector_file", e.mmprojFile);
            if (!e.currentJob.empty()) w.KV("current_job", e.currentJob);
            if (!e.lastError.empty()) w.KV("last_error", e.lastError);
        }
        w.KV("queued", (int64_t)e.queued).KV("queued_fresh", (int64_t)e.queuedFresh).KV("queued_backlog", (int64_t)e.queuedBacklog)
         .KV("queued_context", (int64_t)e.queuedContext).KV("summarized", e.summarized).KV("fallbacks", e.fallbacks)
         .KV("failures", e.failures).KV("context_summaries", e.contexts).KV("catalog_hits", e.catalogHits).KV("skipped", e.skipped)
         .KV("reused", e.reused).KV("withheld", e.withheld)
         .KV("last_summary_ms", e.lastSummaryMs).KV("last_model_seconds", e.lastModelSeconds)
         .KV("app_catalog_entries", (int64_t)e.appCatalogEntries)
         .Key("workers").BeginObject().KV("inference_pid", (uint64_t)e.inferencePid).KV("inference_integrity", e.inferenceIntegrity)
         .KV("inference_peak_commit_bytes", e.inferencePeakCommit).KV("content_pid", (uint64_t)e.contentPid)
         .KV("content_integrity", e.contentIntegrity).EndObject().EndObject();
    }

    Stats a = GetStats();
    w.Key("api").BeginObject().KV("requests", (uint64_t)a.requests).KV("errors", (uint64_t)a.errors)
     .KV("rejected", (uint64_t)a.rejected).KV("busy", (uint64_t)a.busy).KV("active_connections", (int64_t)a.activeConnections)
     .KV("pipe", m_session.name).KV("pipe_owned", a.pipeOwned).EndObject();

    if (m_deps.statusProvider) m_deps.statusProvider(w, full);

    w.Key("log").BeginObject()
     .KV("warnings", (uint64_t)Log::CountAtLevel(Log::Level::Warn)).KV("errors", (uint64_t)Log::CountAtLevel(Log::Level::Error));
    if (full)
    {
        w.KV("path", Log::LogFilePath()).Key("recent_problems").BeginArray();
        for (const std::string& p : Log::RecentProblems(10)) w.String(p);
        w.EndArray();
    }
    w.EndObject();

    if (full)
    {
        w.Key("settings").BeginObject();
        for (const auto& kv : Settings::Instance().Describe()) w.KV(WarpJson::WideToUtf8(kv.first), kv.second);
        w.EndObject();
    }
    w.EndObject();
    return out;
}

std::string ApiServer::Purge(const Value& req)
{
    ActivityStore::PurgeSpec spec;
    spec.startUtc = req.get("start").asInt64(0);
    spec.endUtc = req.get("end").asInt64(0);
    spec.entityKey = req.get("entity_key").asString(std::string());
    if (spec.entityKey.empty() && req.has("key")) spec.entityKey = EntityKey::NormalizeKey(WarpJson::Utf8ToWide(req.get("key").asString(std::string())));
    spec.domain = WarpJson::Utf8ToWide(req.get("domain").asString(std::string()));
    spec.pathPrefix = WarpJson::Utf8ToWide(req.get("path_prefix").asString(std::string()));
    const int criteria = ((spec.startUtc > 0 || spec.endUtc > 0) ? 1 : 0) + (spec.entityKey.empty() ? 0 : 1) +
                         (spec.domain.empty() ? 0 : 1) + (spec.pathPrefix.empty() ? 0 : 1);
    if (criteria == 0)
        return Error("invalid_request", "specify start/end, key, entity_key, domain or path_prefix");
    // Criteria are not intersected: one kind per request avoids deleting more than was asked for.
    if (criteria > 1)
        return Error("invalid_request", "specify exactly one of: start/end, key/entity_key, domain, path_prefix");
    if (spec.endUtc > 0 && spec.startUtc > spec.endUtc)
        return Error("invalid_request", "'start' must be <= 'end'");
    int64_t rows = 0;
    bool ok = m_deps.store->Purge(spec, rows);
    WARP_LOG_INFO("api", "purge requested: ok=%d rows=%lld", ok ? 1 : 0, (long long)rows);
    if (!ok) return Error("internal_error", "the purge did not complete (store busy or closed); nothing was reported as deleted");
    {
        std::lock_guard<std::mutex> lock(m_searchMtx);   // frozen search frames may describe purged items
        m_searchFrames.clear();
    }
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", true).KV("rows_deleted", rows).EndObject();
    return out;
}

std::string ApiServer::Pause(const Value& req, bool resume)
{
    if (!m_deps.setPaused) return Error("unavailable", "pause is not supported");
    int64_t until = 0;
    if (!resume)
    {
        if (req.get("indefinite").asBool(false)) until = INT64_MAX;
        else if (req.has("until")) until = req.get("until").asInt64(0);
        else until = NowUtc() + ClampI(req.get("minutes").asInt64(60), 1, 7LL * 24 * 60) * 60;
        if (until <= NowUtc()) return Error("invalid_request", "'until' must be in the future");
    }
    bool ok = m_deps.setPaused(until);
    std::string out;
    Writer w(out);
    w.BeginObject().KV("api_version", (int64_t)kApiVersion).KV("ok", ok).KV("paused", !resume && ok).KV("paused_until", ok ? until : (int64_t)0);
    if (!ok) w.Key("error").BeginObject().KV("code", "locked").KV("message", "pause state is controlled by policy").EndObject();
    w.EndObject();
    return out;
}
