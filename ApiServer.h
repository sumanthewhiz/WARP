#pragma once
// ApiServer - WARP's local consumer API (v3).
//
// Transport: a message-mode named pipe per interactive session, \\.\pipe\WarpFileActivityAPI-<SessionId>,
// with an explicit DACL (owning user, SYSTEM and Administrators; network denied; medium mandatory
// label), PIPE_REJECT_REMOTE_CLIENTS, FILE_FLAG_FIRST_PIPE_INSTANCE squatting detection, caller
// identification (PID / session / image) with policy allow-lists and scopes, a bounded worker pool,
// per-connection deadlines and 1 MiB request limit. One JSON object per message.
//
// Operations (see API.md): Ping, GetStatus, QueryActivity, GetSubjectSummaries, SearchActivity,
// GetContextSummary, ListContextSummaries, WaitForChanges, GetSearchContext, ScoreCandidates,
// Purge, Pause, Resume.

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Json.h"
#include "ContextIntelligence.h"

class ActivityStore;
class SummaryEngine;

struct ApiClient
{
    bool         inProcess = false;   // WARP's own UI / CLI (all scopes)
    DWORD        pid = 0;
    DWORD        sessionId = 0;
    std::wstring exePath;
    bool         activityScope = true;  // may read titles / URLs / paths / summaries
    bool         controlScope = false;  // may Purge / Pause / Resume

    static ApiClient InProcess();
};

class ApiServer
{
public:
    static constexpr int kApiVersion = 3;
    static constexpr size_t kMaxRequestBytes = 1024 * 1024;

    struct Deps
    {
        ActivityStore* store = nullptr;
        SummaryEngine* engine = nullptr;
        // Current presence state ("active", "passive", "away", ...) for the search context.
        std::function<std::string()> presence;
        // Writes extra members (capture health, CPU limit, ...) into the open GetStatus object.
        // `full` is true for WARP's own CLI / tray: only then may paths and error texts be included.
        std::function<void(WarpJson::Writer&, bool full)> statusProvider;
        // Pause capture until `untilUtc` (INT64_MAX = until resumed, 0 = resume now). False if locked by policy.
        std::function<bool(int64_t untilUtc)> setPaused;
        std::string productVersion;
    };

    struct Stats
    {
        uint64_t requests = 0, errors = 0, rejected = 0, busy = 0;
        int      activeConnections = 0;
        bool     pipeOwned = false;
    };

    ApiServer();
    ~ApiServer();

    // Sets the dependencies without listening (in-process callers and tests); Start() calls it.
    void Configure(const Deps& deps);
    bool Start(const Deps& deps);
    void Stop();

    // Handles one request (any thread). Used by the pipe workers and in-process callers.
    std::string Handle(const std::string& requestUtf8, const ApiClient& client);
    Stats GetStats() const;

    static std::wstring SessionPipeName(DWORD sessionId);

private:
    friend struct ApiServerPipeTest;
    struct Listener
    {
        std::wstring name;
        HANDLE       pipe = INVALID_HANDLE_VALUE;
        HANDLE       evt = nullptr;
        OVERLAPPED   ov = {};
        bool         preConnected = false;
        bool         owned = false;
        int64_t      retryAtMs = 0;
        std::atomic<int> live{ 0 };        // instances alive (listening or being served)
    };
    struct Conn { HANDLE pipe; Listener* listener; };

    void AcceptLoop();
    bool CreateInstance(Listener& l);
    void WorkerLoop();
    void Serve(HANDLE pipe, Listener* l);
    bool ReadMessage(HANDLE pipe, HANDLE evt, std::string& out, DWORD timeoutMs, bool& tooLarge);
    bool WriteMessage(HANDLE pipe, HANDLE evt, const std::string& data, DWORD timeoutMs);
    ApiClient IdentifyClient(HANDLE pipe, std::string& rejectCode);

    // ---- request handlers (return complete JSON documents) ----
    std::string Dispatch(const WarpJson::Value& req, const ApiClient& c);
    std::string QueryActivity(const WarpJson::Value& req);
    std::string GetSubjectSummaries(const WarpJson::Value& req);
    std::string SearchActivity(const WarpJson::Value& req);
    std::string GetContextSummary(const WarpJson::Value& req);
    std::string ListContextSummaries(const WarpJson::Value& req);
    std::string WaitForChanges(const WarpJson::Value& req);
    std::string GetSearchContext(const WarpJson::Value& req);
    std::string ScoreCandidates(const WarpJson::Value& req);
    std::string GetStatus(const ApiClient& c);
    std::string Purge(const WarpJson::Value& req);
    std::string Pause(const WarpJson::Value& req, bool resume);

    static std::string Error(const char* code, const std::string& message,
                             const WarpJson::Value& details = WarpJson::Value());

    Deps m_deps;
    std::atomic<bool> m_running{ false };
    HANDLE m_stopEvent = nullptr;
    std::thread m_acceptThread;
    std::vector<std::thread> m_workers;
    Listener m_session;
    PSECURITY_DESCRIPTOR m_sd = nullptr;
    int64_t m_startedUtc = 0;
    DWORD m_sessionId = 0;
    std::wstring m_selfExe;

    std::mutex m_qMtx;
    std::condition_variable m_qCv;
    std::deque<Conn> m_queue;

    std::atomic<int> m_longPolls{ 0 };
    mutable std::mutex m_statsMtx;
    Stats m_stats;
    struct FrozenSearch
    {
        ContextIntelligence::Frame frame;
        uint64_t epoch = 0;
        int64_t expiresMs = 0;
        std::string privacy;
    };
    std::mutex m_searchMtx;
    std::map<std::string, FrozenSearch> m_searchFrames;
};
