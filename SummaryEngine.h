#pragma once
// SummaryEngine - produces the per-item and windowed context summaries.
//
// Inputs
//   * Subject signals from the store writer (IWriterSink): a document or image was explicitly
//     opened, edited by an attributed process or used in a resolved foreground session; an app was
//     launched or used; a web page was visited.
//   * Web page text captured by WebCapture after the page stayed in the foreground, and the text of
//     app windows read by AppContentCapture after the person spent a while on them (kept in memory
//     only, never persisted; only the summary is stored).
//   * Context requests from the API / UI.
// Work
//   One engine thread processes a prioritized queue (on-demand context > fresh items > digests >
//   backlog). Content is extracted in the sandboxed content worker and summarized by Qwen3.5 in the
//   sandboxed inference worker (see WorkerIpc.h); both inherit WARP's single-CPU affinity, so all of
//   WARP never uses more than one processor at a time. Known apps use the shipped catalog. Every
//   failure path ends in a deterministic summary, so every subject gets one.
// Output
//   Summary versions written to the store (linked to the activity rows they describe) and context
//   summaries (on demand, a periodically refreshed current window and hourly digests).

#include "ActivityStore.h"
#include "SummaryPrompts.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace WorkerIpc { class WorkerProcess; }

// Captured text of a web page (from the browser's accessibility tree).
struct PageText
{
    std::wstring url;           // canonical URL (privacy filtered)
    std::wstring docId;
    std::wstring title;
    std::wstring host;
    std::wstring browser;
    std::wstring text;          // visible top-level text, bounded
    int64_t      capturedMs = 0;
};

// Captured text of an application window (UI Automation), for the subject the store gives that window.
struct AppText
{
    std::string  subjectKey;    // ActivityStore::SubjectForAppWindow, else SubjectForApp
    std::string  episodeId;     // focus episode it was read in (its rows link the summary)
    std::wstring windowTitle;   // normalized window title
    std::wstring text;          // visible text, bounded
    int64_t      capturedMs = 0;
};

class SummaryEngine : public IWriterSink
{
public:
    struct Config
    {
        std::wstring appDir;            // folder of WARP!.exe (llama.cpp runtime, models\)
        std::wstring dataDir;           // %LOCALAPPDATA%\WARP
        std::wstring workerTempDir;     // TEMP for workers (low-integrity writable)
        std::string  modelSetting = "qwen3.5-2b";   // SummaryModel
        bool         enabled = true;
        bool         onBattery = true;  // allowed to run on battery
        bool         documents = true, images = true, apps = true, web = true;
        bool         appContent = true;     // summarize what app windows showed (SummarizeAppContent)
        int          maxDocumentChars = 3000;
        int          contextRefreshMinutes = 15;
        int          modelIdleSeconds = 300;
        int          contextSize = 4096;
        int          imageMaxTokens = 256;
        std::wstring workerExe;         // tests: worker executable override (default: this exe)
        bool         sandbox = true;
        // False when WARP could not pin itself to one logical processor (CpuLimit): no worker is
        // started then, so summarizing can never add a second busy processor.
        bool         cpuLimited = true;
    };

    struct ContextRequest
    {
        int64_t  startMs = 0, endMs = 0;
        uint32_t kinds = SUBJECT_ALL;
        DWORD    waitMs = 0;            // how long the caller may wait for a fresh model summary
        bool     refresh = false;       // ignore a cached summary
    };

    struct ContextItemOut
    {
        WindowSubject item;
        bool          used = false;     // included in the model input
    };

    struct ContextResult
    {
        std::string status;             // ready | pending | empty | unavailable | paused
        bool        cached = false;
        int64_t     startMs = 0, endMs = 0;
        std::string scope;
        std::string signature;
        std::string brief, detailed, method;   // method: model | mixed (one text from the model) | extractive
        std::string model;
        int64_t     id = 0, generatedMs = 0;
        std::vector<WindowSubject> items;      // the selected inputs, most significant first
        int         pendingItems = 0;          // selected items still waiting for their own summary
        bool        stale = false;             // written a little earlier for this period length; items have changed since
        bool        updating = false;          // a newer summary is being written
    };

    struct Status
    {
        bool        enabled = false, running = false, paused = false, onBatteryBlocked = false;
        std::string modelState;         // unavailable | idle | loading | ready | running
        std::string model, modelFile, mmprojFile, unavailableReason;
        std::string currentJob;         // e.g. "document: Report.docx"
        size_t      queued = 0, queuedFresh = 0, queuedBacklog = 0, queuedContext = 0;
        uint64_t    summarized = 0, fallbacks = 0, failures = 0, contexts = 0, catalogHits = 0, skipped = 0;
        uint64_t    withheld = 0;       // protected documents found and withheld since start
        uint64_t    reused = 0;         // items used again whose content had not changed (no model work)
        std::string lastError;
        DWORD       inferencePid = 0, contentPid = 0;
        std::string inferenceIntegrity, contentIntegrity;
        uint64_t    inferencePeakCommit = 0;
        int64_t     lastSummaryMs = 0;
        double      lastModelSeconds = 0;
        int         appCatalogEntries = 0;
    };

    SummaryEngine();
    ~SummaryEngine();

    bool Start(ActivityStore* store, const Config& cfg);
    void Stop();
    void UpdateConfig(const Config& cfg);           // settings reload
    void SetPaused(bool paused);                    // capture paused => no summarizing, cancel current work

    // IWriterSink (writer thread; never blocks)
    void OnSubjectSignal(WriterContext& w, const SubjectSignal& s) override;
    void OnClearAll(WriterContext& w) override;
    void OnPurge(WriterContext& w) override;
    void OnWithhold(WriterContext& w, const std::string& key) override;

    // Any thread; never blocks. The text is held in memory until summarized, then dropped.
    void SubmitPageText(PageText page);
    void SubmitAppText(AppText text);

    ContextResult GetContext(const ContextRequest& r);
    Status GetStatus();

    // One-shot summary of a document or image without a store (CLI `--summarize-file`, evaluation
    // and smoke tests): the same sandboxed workers, prompts, validation and fallbacks as the engine.
    // Returns a JSON object.
    static std::string SummarizeFileOnce(const Config& cfg, const std::wstring& path);

    // Start (UTC ms) of the local clock hour containing `nowMs`. Hourly digests cover local hours, so a
    // user at UTC+5:30 gets 13:00-14:00 rather than 13:30-14:30.
    static int64_t LocalHourStart(int64_t nowMs, int utcOffsetMinutes);

    // Model resolution (exposed for tests / status): SummaryModel -> GGUF + projector paths.
    static bool ResolveModel(const std::wstring& appDir, const std::string& setting, std::wstring& model,
                             std::wstring& mmproj, std::string& name, std::string& reason);

private:
    enum Priority { P_CONTEXT = 0, P_FRESH = 1, P_DIGEST = 2, P_BACKLOG = 3 };
    struct ContextTask;
    struct Job
    {
        enum Type { Subject, Page, WebMetadata, Context, AppContent } type = Subject;
        int priority = P_FRESH;
        int64_t triggerMs = 0;
        int64_t notBeforeMs = 0;
        uint64_t seq = 0;
        std::string key;                 // subject key (Subject/Page/WebMetadata) or context signature
        int64_t subjectId = 0;
        std::shared_ptr<PageText> page;
        std::shared_ptr<AppText> app;
        std::shared_ptr<ContextTask> context;
    };

    void Loop();
    bool PopJob(Job& out, std::unique_lock<std::mutex>& lk);
    void Push(Job j);                    // m_mtx held
    void Process(Job& j);
    void ProcessSubject(const Job& j);
    void ProcessDocument(const SubjectInfo& s, const Job& j);
    void ProcessImage(const SubjectInfo& s, const Job& j);
    void ProcessApp(const SubjectInfo& s, const Job& j);
    void ProcessPage(const Job& j);
    void ProcessWebMetadata(const Job& j);
    void ProcessAppContent(const Job& j);
    void NoteReused();
    void ProcessContext(const Job& j);
    void StoreSummary(const SummaryWrite& w);          // engine thread; Loop flushes after the job
    void StoreState(const SubjectStateWrite& st);
    void ForgetContextTask(const std::shared_ptr<ContextTask>& task);   // m_mtx held
    void Housekeeping();                 // hourly digests, current-window refresh, recovery, idle workers

    // Model calls; false + reason on failure. `cancelled` is set when the work was abandoned.
    bool Generate(const SummaryPrompts::ModelRequest& req, const std::string& rgb, int width, int height,
                  std::string& text, std::string& stats, std::string& error, bool& cancelled);
    bool EnsureInference(std::string& error);
    bool EnsureContent(std::string& error);
    // Content worker requests. On failure `error` is the worker's error code (password_protected,
    // no_filter, ...) or "worker:<result>" when the worker itself failed (crash, timeout).
    bool ExtractText(const std::wstring& path, int maxChars, SummaryPrompts::ItemInput& in, std::string& source,
                     bool& truncated, std::string& error);
    bool DecodePicture(const std::wstring& path, SummaryPrompts::ItemInput& in, std::string& rgb, int& width, int& height,
                       std::string& error);
    void StopWorkers();
    bool ModelUsable(std::string& reason);
    bool Blocked();                      // paused / disabled / on battery

    void WriteFallback(const SubjectInfo& s, const SummaryPrompts::ItemInput& in, const std::string& fingerprint,
                       const std::string& detail, int64_t triggerMs, const std::string& source, int64_t sourceModifiedMs = 0,
                       const std::string& contentSketch = std::string());
    // A password-protected or encrypted document: everything about it is deleted and it is never recorded again.
    void WithholdProtected(const SubjectInfo& s, const std::string& reason);
    void Fail(const SubjectInfo& s, const std::string& error, bool countAttempt);

    // Context selection / signature (pure helpers live in the .cpp)
    ContextResult BuildContext(const ContextRequest& r, std::shared_ptr<ContextTask>& task);

    ActivityStore* m_store = nullptr;
    Config m_cfg;
    std::mutex m_cfgMtx;

    std::thread m_thread;
    std::mutex m_mtx;
    std::condition_variable m_cv;
    std::condition_variable m_doneCv;    // context completions
    std::deque<Job> m_queue;             // unordered; PopJob picks the best ready job
    std::unordered_map<std::string, uint64_t> m_queuedKeys;   // key -> seq of the queued job (dedupe)
    std::map<std::string, std::shared_ptr<ContextTask>> m_contextTasks;   // signature -> task
    uint64_t m_seq = 0;
    bool m_stop = false;
    std::atomic<bool> m_paused{ false };
    std::atomic<bool> m_running{ false };
    HANDLE m_cancel = nullptr;           // manual-reset: abandon the current model call

    std::unique_ptr<WorkerIpc::WorkerProcess> m_inference;
    std::unique_ptr<WorkerIpc::WorkerProcess> m_content;
    int64_t m_inferenceLastUseMs = 0, m_contentLastUseMs = 0;
    int m_contentRequests = 0;
    int m_inferenceFailures = 0;
    int64_t m_inferenceRetryAtMs = 0;
    std::wstring m_modelPath, m_mmprojPath;
    std::string m_modelName, m_modelReason;
    std::atomic<bool> m_modelResolved{ false };   // written by UpdateConfig (any thread) and the engine thread

    int64_t m_lastHousekeepingMs = 0, m_lastRecoveryMs = 0, m_lastRefreshMs = 0;
    std::string m_lastRefreshCoarse;
    bool m_wrote = false;                // the running job wrote to the store (engine thread only)
    int64_t m_lastDigestHourMs = 0;
    std::map<std::string, int64_t> m_contextQueuedMs;   // "scope|minutes" -> last time a rewrite was queued (m_mtx)
    std::unordered_map<std::string, int64_t> m_lastChecked;   // subject key -> last time its file was checked

    std::mutex m_statusMtx;
    Status m_status;

#ifdef WARP_UNIT_TESTS
    friend struct SummaryEngineTestAccess;
    std::function<void()> m_beforeJob;   // tests: runs on the engine thread before each job (set before Start)
#endif
};
