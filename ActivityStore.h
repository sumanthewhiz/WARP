#pragma once
// ActivityStore - persistence layer for WARP (schema v6).
//
//   * ONE writer thread owns the writer connection. Producers never touch SQLite: they enqueue typed
//     records (bounded queue, never blocks the caller). The writer batches jobs into
//     BEGIN IMMEDIATE ... COMMIT transactions with cached prepared statements, one SAVEPOINT per job,
//     and calls registered IWriterSink objects inside the same transaction.
//   * Reads use a small pool of read-only connections (WAL: readers never block the writer).
//   * Every activity row is linked to the SUBJECT it is about (a document, image, app or web page)
//     and to the subject summary that was current for it. Subjects, their summary versions and the
//     windowed context summaries live in the same database (SummaryStore.cpp).
//   * Schema v6 is created fresh. A database from an older WARP is archived next to the new file
//     (warp.db.v<N>-<time>) and never migrated. PRAGMA quick_check runs at open; a corrupt file is
//     quarantined and recreated.
//   * Retention, scoped purge and secure clear (secure_delete + WAL truncate + VACUUM) run on the
//     writer thread, so they can never race with in-flight inserts. Purge floors make sure that
//     records reported later about purged time or purged items are never stored again.

#include <windows.h>
#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <thread>
#include <atomic>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <future>
#include <cstdint>

#include "EventContext.h"

struct sqlite3;
struct sqlite3_stmt;

static const uint32_t EVENT_TYPE_FILE       = 0x01;
static const uint32_t EVENT_TYPE_APP_LAUNCH = 0x02;
static const uint32_t EVENT_TYPE_BROWSING   = 0x04;
static const uint32_t EVENT_TYPE_APP_FOCUS  = 0x08;
static const uint32_t EVENT_TYPE_ALL        = 0x0F;

constexpr int kStoreSchemaVersion = 7;

// Subject kinds (bit flags for filters).
enum SubjectKindFlag : uint32_t
{
    SUBJECT_DOCUMENT = 0x01,
    SUBJECT_IMAGE    = 0x02,
    SUBJECT_APP      = 0x04,
    SUBJECT_WEB      = 0x08,
    SUBJECT_ALL      = 0x0F,
};
uint32_t SubjectKindBit(const std::string& kind);   // "document" -> SUBJECT_DOCUMENT; 0 if unknown
const char* SubjectKindName(uint32_t bit);

// ---------------- Read-side rows ----------------
struct FileActivity
{
    ObservationEvidence evidence;
    int64_t      id = 0;
    int64_t      timestampUtc = 0;
    int64_t      eventMs = 0;
    std::wstring action;            // OPEN, CREATE, MODIFY, DELETE, RENAME, DOWNLOAD
    std::wstring path;
    std::wstring oldPath;
    std::wstring source;            // etw, rdcw, shell, usn, recent, mru
    std::wstring sourceExe;
    std::string  entityKey;
    double       confidence = 1.0;
    bool         isDir = false;
    std::wstring originUrl;
};

struct AppLaunchActivity
{
    ObservationEvidence evidence;
    int64_t eventMs = 0;
    int64_t      id = 0;
    int64_t      timestampUtc = 0;
    std::wstring exeName;
    std::wstring exePath;
    DWORD        pid = 0;
    std::wstring creatorExe;
    std::wstring aumid;
    double       confidence = 1.0;
};

struct BrowsingActivity
{
    ObservationEvidence evidence;
    int64_t eventMs = 0;
    int64_t      id = 0;
    int64_t      timestampUtc = 0;
    std::wstring browser;
    std::wstring title;
    std::wstring url;               // canonical, privacy-filtered
    std::wstring host;
    std::wstring docId;
    std::string  entityKey;
    int          dwellSecs = 0;     // dwell of the PREVIOUS page shown in the same window (windowId)
    int64_t      windowId = 0;      // browser top-level window (0 = unknown)
    double       confidence = 1.0;
};

struct AppFocusActivity
{
    ObservationEvidence evidence;
    int64_t startMs = 0, endMs = 0;
    int64_t      id = 0;
    int64_t      timestampUtc = 0;  // session END (seconds)
    int64_t      startTs = 0;       // session start (seconds)
    int64_t      endTs = 0;         // session end (seconds)
    std::wstring exeName;
    std::wstring exePath;
    std::wstring windowTitle;
    std::wstring aumid;
    int          durationSecs = 0;  // wall-clock length
    int          activeSecs = -1;   // interaction-active; -1 = unknown, never wall time
    int          passiveSecs = -1;  // device-wide passive presence, not proven document attention
    int          idleSecs = -1;
    int          unknownSecs = 0;
    std::string  attentionStatus;   // measured | unknown
    std::string  docKey;            // resolved document/URL entity key ("" if unresolved)
    std::wstring docDisplay;
    std::string  docType;           // file | url | webdoc | ""
    std::string  docResolution;     // unresolved | ambiguous | filename_candidate | browser_window | ...
    double       confidence = 1.0;
};

enum class TimeWindow { Minutes15, Minutes30, Hours1, Hours2, Hours6, Hours24, Days7, Days15, Days30 };

// ---------------- Write-side records ----------------
struct FileEventRecord
{
    int64_t      eventMs = 0;       // when it happened (UTC ms); 0 => now
    std::wstring action;
    std::wstring path;
    std::wstring oldPath;
    std::wstring source = L"etw";
    bool         isDir = false;
    std::wstring originUrl;         // download origin (Zone.Identifier), canonical
    std::string  presence;
    EventContext ctx;
};

struct LaunchEventRecord
{
    int64_t      eventMs = 0;
    std::wstring exeName;
    std::wstring exePath;
    DWORD        pid = 0;
    DWORD        creatorPid = 0;
    std::wstring creatorExe;
    DWORD        sessionId = 0;
    std::wstring aumid;
    EventContext ctx;
};

struct ProcessExitRecord
{
    int64_t      eventMs = 0;
    DWORD        pid = 0;
    int64_t      startMs = 0;
};

struct BrowseEventRecord
{
    std::wstring source = L"uia";
    int64_t      eventMs = 0;
    std::wstring browser;
    std::wstring title;
    std::wstring url;               // canonical URL (already privacy filtered) or empty
    std::wstring host;
    std::wstring docId;
    std::wstring docKind;
    int          dwellSecs = 0;     // dwell of the PREVIOUS page in this tab/window, if known
    int64_t      windowId = 0;      // browser top-level window the page was shown in (0 = unknown)
    std::string  presence;
    EventContext ctx;
};

struct FocusEventRecord
{
    int64_t      startMs = 0;
    int64_t      endMs = 0;
    std::wstring exeName;
    std::wstring exePath;
    std::wstring windowTitle;
    std::wstring windowClass;
    std::wstring desktopId;
    std::wstring aumid;
    int          activeSecs = -1;
    int          idleSecs = 0;
    int          passiveSecs = 0;
    int          unknownSecs = 0;
    std::string  docKey;            // entity key of the document/URL this session was about
    std::wstring docDisplay;
    std::string  docType;           // file | url | webdoc
    std::string  docResolution = "unresolved";
    std::string  presence;
    EventContext ctx;               // captured at session START
};

struct PresenceRecord { int64_t startMs = 0; int64_t endMs = 0; std::string state; ObservationEvidence evidence; };
struct ClipboardRecord { int64_t eventMs = 0; std::wstring ownerExe; std::wstring formats; };
struct PrintRecord { int64_t eventMs = 0; std::wstring document; std::wstring printer; DWORD pages = 0; };

// ---------------- Subjects and summaries ----------------
// What an activity record is about. Computed by the writer for every stored activity row.
struct SubjectRef
{
    std::string  key;               // document/image: file key; app: app key; web: page key
    std::string  kind;              // document | image | app | web ("" = no subject)
    std::wstring display;           // file name, app name or page title
    std::wstring locator;           // path, exe path or canonical URL
    std::wstring host;              // web pages: lowercase host
    std::wstring aumid;             // apps
    std::wstring context;           // apps: what the window was showing, from its title (a chat, folder, mailbox)
};

// Delivered to sinks (writer thread) after an activity row was stored and linked to its subject.
struct SubjectSignal
{
    enum Kind { Open, Edit, Focus, Launch, Visit, Other };
    Kind         signal = Other;
    int64_t      subjectId = 0;
    SubjectRef   subject;
    int64_t      eventMs = 0;
    int          activeSecs = 0;    // focus sessions
    bool         qualified = false; // explicit open / attributed edit / resolved focus with activity
    bool         created = false;   // first time this subject was seen
    int64_t      currentSummaryId = 0;
    std::string  state;             // subject state before this signal
    std::wstring app;               // exe path of the app involved, if any
};

struct SubjectInfo
{
    int64_t      id = 0;
    std::string  key, kind;
    std::wstring display, locator, host, aumid;
    std::wstring context;           // apps: the window-title context of this app item ("" = the app itself)
    int64_t      firstMs = 0, lastMs = 0;
    std::string  state;             // pending | ready | failed | unsupported | skipped
    std::string  stateDetail;
    int          attempts = 0;
    int64_t      nextAttemptMs = 0;
    std::string  fingerprint;       // version identity summarized by the current summary
    int64_t      changeSeq = 0;
    // Current summary (summaryId == 0: none yet)
    int64_t      summaryId = 0;
    std::string  brief, detailed, method, source, model, contentHash;
    int64_t      summaryCreatedMs = 0;
    int64_t      summaryTriggerMs = 0;
    bool         truncated = false;
    int64_t      sourceModifiedMs = 0;  // documents / images: last-write time (UTC ms) of the version summarized
    std::string  contentSketch;     // pages / app windows: near-duplicate sketch of the text summarized
};

struct SummaryWrite
{
    std::string  subjectKey;
    int64_t      subjectId = 0;     // the subject row the work was started for (0 = look up by key)
    std::string  fingerprint;       // input version identity (size:mtime, page hash, app version, ...)
    std::string  contentHash;       // SHA-256 of the normalized model input
    std::string  brief, detailed;
    std::string  method;            // model | catalog | metadata | extractive
    std::string  source;            // ifilter | ooxml | plaintext | wic | uia | title | catalog | version_info
    std::string  model;
    int          promptVersion = 0;
    int64_t      inputChars = 0;
    bool         truncated = false;
    int64_t      triggerMs = 0;
    int64_t      durationMs = 0;
    std::string  statsJson;         // tokens / timings (JSON object text)
    int64_t      sourceModifiedMs = 0;  // documents / images: the file's last-write time (UTC ms) summarized
    std::string  contentSketch;     // pages / app windows: ContentSketch of the text summarized
    std::string  stateDetail;       // e.g. "metadata only: password protected"
    // >= 0: applied only while the subject's current summary is still this one (0 = none yet). Fallback and
    // catalog writes are decided on the state the engine read; writes are queued, so a summary written in
    // the meantime (e.g. the model's) must never be superseded by such a decision. -1: unconditional.
    int64_t      expectedSummaryId = -1;
    // App windows: the focus episode whose window text was summarized. Its focus rows (and the later rows of the
    // same episode) link this version.
    std::string  episodeId;
    // False: a version of what one visit showed, not of the subject (an app whose title names only the app,
    // such as "WhatsApp"): stored and linked to `episodeId`'s rows only; the subject's current summary is kept.
    bool         makeCurrent = true;
};

struct SubjectStateWrite
{
    std::string  subjectKey;
    int64_t      subjectId = 0;
    std::string  state;             // pending | failed | unsupported | skipped
    std::string  detail;
    int64_t      nextAttemptMs = 0;
    bool         countAttempt = false;
    bool         resetAttempts = false;
    std::string  fingerprint;       // optional: record the version just checked (no change)
};

// One subject's engagement inside a time window (context summaries).
struct WindowSubject
{
    SubjectInfo  subject;
    int          activeSecs = 0;
    int          opens = 0, edits = 0, visits = 0, launches = 0, sessions = 0;
    int          dwellSecs = 0;
    int64_t      lastMs = 0;
    std::wstring app;               // most used app for it (documents / pages)
    double       score = 0;
};

// One row of the unified activity timeline (QueryActivity), joined with its subject and the
// summary version linked to the row.
struct ActivityItem
{
    std::string  type;              // file | launch | browse | focus
    int64_t      id = 0;
    int64_t      startMs = 0, endMs = 0;
    std::string  action;            // OPEN, MODIFY, ... | launch | visit | focus
    std::wstring app;               // exe name / browser
    std::wstring title;             // window title / page title
    std::wstring path;              // file path / URL
    int          activeSecs = -1;
    int64_t      subjectId = 0;
    std::string  subjectKey, subjectKind, subjectState;
    std::wstring subjectDisplay, subjectLocator;
    int64_t      summaryId = 0;     // version linked to this row (0 = none yet)
    std::string  brief, detailed, method;
    std::wstring subjectContext;    // apps: window-title context
    int64_t      sourceModifiedMs = 0;  // the linked version's file last-write time (documents / images)
};

struct ContextSummaryRow
{
    int64_t      id = 0;
    int64_t      startMs = 0, endMs = 0;
    std::string  scope;             // "all" or comma-joined kinds
    std::string  kind;              // window | hourly
    std::string  signature;
    std::string  brief, detailed;
    std::string  method;            // model | extractive | mixed
    std::string  model;
    int          promptVersion = 0;
    int          itemCount = 0;
    std::string  itemsJson;
    int64_t      createdMs = 0, durationMs = 0;
    std::vector<int64_t> subjectIds;
};

// ---------------- Writer plumbing ----------------
class WriterContext
{
public:
    sqlite3* db = nullptr;
    int64_t  nowMs = 0;                       // batch timestamp
    sqlite3_stmt* Stmt(const char* sql);      // cached per SQL text (pointer identity)
    int64_t NextChangeSeq();
    int64_t CurrentChangeSeq() const;
private:
    friend class ActivityStore;
    std::unordered_map<const char*, sqlite3_stmt*> m_cache;
    std::atomic<int64_t>* m_seq = nullptr;
};

class IWriterSink
{
public:
    virtual ~IWriterSink() = default;
    // Writer thread, AFTER the transaction that stored the row committed - the subject is visible to
    // readers - and never for work that was rolled back. Must not block.
    virtual void OnSubjectSignal(WriterContext&, const SubjectSignal&) {}
    // The next three run inside the transaction of the job that causes them.
    virtual void OnClearAll(WriterContext&) {}
    virtual void OnPurge(WriterContext&) {}       // any purge: in-memory state about purged items must go
    // A document was withheld (everything about it deleted): in-memory state and queued work about it must go.
    virtual void OnWithhold(WriterContext&, const std::string& /*key*/) {}
    virtual void OnRollback(WriterContext&) {}    // a batch or a failed job was rolled back
};

class ActivityStore
{
public:
    ActivityStore();
    ~ActivityStore();

    // Opens (creating if needed), integrity-checks, creates the schema, opens the read pool and
    // starts the writer.
    bool Open(const std::wstring& dbPath);
    void Close();                              // drains (bounded), stops writer, closes connections
    bool IsOpen() const { return m_open.load(); }
    std::wstring Path() const { return m_path; }
    std::wstring ArchivedPath() const { return m_archivedPath; }   // older-schema database moved aside, if any

    void AddSink(IWriterSink* sink);           // call before Open
    void SetRetention(int rawDays, int summaryDays);

    // ---- async writes: never block; return false if dropped (queue full / closed) ----
    bool RecordFile(FileEventRecord r);
    bool RecordLaunch(LaunchEventRecord r);
    bool RecordProcessExit(ProcessExitRecord r);
    bool RecordBrowse(BrowseEventRecord r);
    bool RecordFocus(FocusEventRecord r);
    bool RecordPresence(PresenceRecord r);
    bool RecordClipboard(ClipboardRecord r);
    bool RecordPrint(PrintRecord r);
    bool RecordPageEpisode(EpisodeRecord r);
    bool RecordCoverage(SourceCoverage r);

    struct EvidenceSet
    {
        std::vector<FileActivity> files;
        std::vector<AppLaunchActivity> launches;
        std::vector<BrowsingActivity> browsing;
        std::vector<AppFocusActivity> focus;
        std::vector<EpisodeRecord> episodes;
        std::vector<SourceCoverage> coverage;
        std::vector<EvidenceRelation> relations;
        std::vector<ArtifactAlias> aliases;
        int64_t relationsAvailableMs = 0;
        int64_t startMs = 0, endMs = 0, asOfMs = 0, watermark = 0, availableStartMs = 0;
        bool available = false, truncated = false, partial = true, privacyRedacted = false, searchOnly = false;
    };
    EvidenceSet ReadEvidence(int64_t startMs, int64_t endMs, int64_t asOfMs = 0, int limitPerType = 20000, bool searchOnly = false);
    static std::string EvidenceJson(const EvidenceSet& evidence, int limitPerType = 256);

    using WriteJob = std::function<void(WriterContext&)>;
    bool Enqueue(WriteJob job, bool critical = false);
    bool RunSync(WriteJob job, DWORD timeoutMs = 30000);   // waits until committed

    // ---- reads (pooled read-only connections) ----
    class ReadLease
    {
    public:
        ReadLease() = default;
        ReadLease(ActivityStore* s, sqlite3* db) : m_store(s), m_db(db) {}
        ReadLease(ReadLease&& o) noexcept : m_store(o.m_store), m_db(o.m_db) { o.m_store = nullptr; o.m_db = nullptr; }
        ReadLease& operator=(ReadLease&& o) noexcept;
        ReadLease(const ReadLease&) = delete;
        ReadLease& operator=(const ReadLease&) = delete;
        ~ReadLease();
        sqlite3* get() const { return m_db; }
        explicit operator bool() const { return m_db != nullptr; }
    private:
        ActivityStore* m_store = nullptr;
        sqlite3*       m_db = nullptr;
    };
    ReadLease AcquireReader(DWORD timeoutMs = 10000);

    // limit <= 0 => unlimited (in-process callers); beforeId > 0 => rows with id < beforeId (paging)
    std::vector<FileActivity>      QueryFiles(int64_t startUtc, int64_t endUtc, int limit = 0, int64_t beforeId = 0, double minConfidence = 0.0, sqlite3* snapshot = nullptr, int64_t asOfMs = INT64_MAX, bool searchOnly = false);
    std::vector<AppLaunchActivity> QueryLaunches(int64_t startUtc, int64_t endUtc, int limit = 0, int64_t beforeId = 0, double minConfidence = 0.0, sqlite3* snapshot = nullptr, int64_t asOfMs = INT64_MAX);
    std::vector<BrowsingActivity>  QueryBrowsing(int64_t startUtc, int64_t endUtc, int limit = 0, int64_t beforeId = 0, double minConfidence = 0.0, sqlite3* snapshot = nullptr, int64_t asOfMs = INT64_MAX);
    // Focus sessions OVERLAPPING [startUtc, endUtc] (by start/end), newest first.
    std::vector<AppFocusActivity>  QueryFocus(int64_t startUtc, int64_t endUtc, int limit = 0, int64_t beforeId = 0, double minConfidence = 0.0, sqlite3* snapshot = nullptr, int64_t asOfMs = INT64_MAX);
    static int64_t WindowToSeconds(TimeWindow w);

    // ---- subjects and summaries (SummaryStore.cpp) ----
    // Subject classification shared by the writer, the summary engine and the API.
    static SubjectRef SubjectForFile(const std::wstring& path, bool isDir);
    static SubjectRef SubjectForApp(const std::wstring& exePath, const std::wstring& aumid, const std::wstring& exeName);
    // A window that shows a file: an app that shows documents or images (the catalog's content apps: Office, PDF
    // readers, editors, image apps), or a title that names a document or image file. Such a window is summarized
    // from its file when FocusTracker resolves it, and otherwise is never read and never a subject of its own -
    // the file could be in an excluded folder or password protected. Pure.
    static bool ShowsAFile(const std::wstring& exePath, const std::wstring& aumid, const std::wstring& exeName,
                           const std::wstring& windowTitle);
    // An app window that shows something its title names (a chat, a mail folder or message, a folder, a terminal
    // session): its own subject, keyed "<app key>#<context>", with `context` = what it showed ("Chat with A and B").
    // Empty when the title names only the app or nothing specific, for windows that show a file (ShowsAFile), and
    // for browsers (pages are their own subjects) and Windows shell surfaces.
    static SubjectRef SubjectForAppWindow(const std::wstring& exePath, const std::wstring& aumid, const std::wstring& exeName,
                                          const std::wstring& windowTitle);
    // Active seconds a focus episode needs before its window becomes its own subject (SubjectForAppWindow);
    // shorter glances stay with the app.
    static constexpr int kAppWindowMinActiveSecs = 10;
    static SubjectRef SubjectForPage(const std::wstring& url, const std::wstring& docId, const std::wstring& title, const std::wstring& host);

    bool GetSubject(const std::string& key, SubjectInfo& out);
    bool GetSubjectById(int64_t id, SubjectInfo& out);
    std::vector<SubjectInfo> GetSubjects(const std::vector<std::string>& keys);
    // Subjects still waiting for a summary, newest activity first (engine recovery after restart).
    std::vector<SubjectInfo> PendingSubjects(int64_t sinceMs, int64_t nowMs, int limit);
    // Full-text search over subject names and summaries (BM25 order).
    std::vector<SubjectInfo> SearchSubjects(const std::string& query, uint32_t kinds, int limit);
    // Engagement per subject inside [startMs, endMs], most significant first.
    std::vector<WindowSubject> WindowSubjects(int64_t startMs, int64_t endMs, uint32_t kinds, int limit);
    // Unified timeline (newest first) of stored activity rows that have a subject of one of `kinds`.
    // Cursor: rows strictly older than (beforeMs, beforeType, beforeId).
    std::vector<ActivityItem> QueryActivity(int64_t startMs, int64_t endMs, uint32_t kinds, int limit,
                                            int64_t beforeMs = 0, const std::string& beforeType = std::string(), int64_t beforeId = 0);
    // Summary rows by id (current or historical versions).
    std::vector<SubjectInfo> SummariesById(const std::vector<int64_t>& summaryIds);
    // The subject's newest summary of captured text (a version with a content sketch: a page or an app window),
    // current or not. False when it has none.
    bool LatestContentSummary(int64_t subjectId, SubjectInfo& out);

    bool WriteSummary(const SummaryWrite& s);           // async; links activity rows and updates search
    // Async: the focus rows of `episodeId` (of `subjectId`) link the existing version `summaryId` (an app window that
    // showed again what an earlier visit's version describes).
    bool LinkEpisodeSummary(const std::string& episodeId, int64_t subjectId, int64_t summaryId);
    bool WriteSubjectState(const SubjectStateWrite& s); // async

    bool FindContextSummary(const std::string& scope, const std::string& signature, ContextSummaryRow& out);
    bool GetContextSummaryById(int64_t id, ContextSummaryRow& out);
    std::vector<ContextSummaryRow> ListContextSummaries(int64_t startMs, int64_t endMs, const std::string& kind, int limit);
    bool HasContextSummary(const std::string& kind, const std::string& scope, int64_t startMs, int64_t endMs);
    // The newest stored "window" summary of `scope` whose period is windowMs long (+-2 min) and ended within
    // [endFromMs, endToMs].
    bool FindRecentContextSummary(const std::string& scope, int64_t windowMs, int64_t endFromMs, int64_t endToMs, ContextSummaryRow& out);
    // Synchronous (the engine waits for it so API callers can read the row immediately). Returns the row id.
    int64_t WriteContextSummary(const ContextSummaryRow& row, DWORD timeoutMs = 10000);

    // ---- maintenance & privacy ----
    bool ScheduleMaintenance();                       // retention + checkpoint + incremental vacuum (async)
    bool ClearAll(DWORD timeoutMs = 120000);          // secure wipe of everything (sync)
    struct PurgeSpec
    {
        int64_t      startUtc = 0;                    // 0 = unbounded
        int64_t      endUtc   = 0;                    // 0 = unbounded
        std::string  entityKey;                       // purge one item (file, app, page) everywhere
        std::wstring domain;                          // purge a web host (and subdomains)
        std::wstring pathPrefix;                      // purge files under a folder
    };
    bool Purge(const PurgeSpec& spec, int64_t& rowsDeleted, DWORD timeoutMs = 120000);
    // Generation that changes with every purge / clear: work started before may describe deleted data.
    uint64_t PurgeGeneration() const { return m_purgeGeneration.load(); }

    // ---- withheld documents: never recorded ----
    // Deletes everything recorded about the item (as Purge by entity key does) and keeps it out from now on:
    // later records that name it are dropped before anything is written. Used for password-protected and
    // encrypted documents. Focus rows whose window title names the document (FocusTracker did not match the window
    // to the file) are deleted too, and such rows are not recorded again. Synchronous.
    bool Withhold(const std::string& key, const std::string& reason, int64_t& rowsDeleted, DWORD timeoutMs = 30000);
    bool IsWithheld(const std::string& key) const;      // any thread
    // Whether a window title names a withheld document (by its name without the extension). Any thread.
    bool IsWithheldTitle(const std::wstring& exeName, const std::wstring& windowTitle) const;
    size_t WithheldCount() const;
    // A document that must never be recorded, judged before recording without parsing it: an Office Open XML
    // file stored as an OLE compound file is encrypted (a password to open, or rights management). Local,
    // non-placeholder files only; results are cached per path, size and last-write time.
    bool LooksProtected(const std::wstring& path);

    // ---- change feed ----
    int64_t CurrentChangeSeq() const { return m_committedSeq.load(); }
    int64_t ResetSeq() const { return m_resetSeq.load(); }
    uint64_t EvidenceEpoch() const { return m_evidenceEpoch.load(); }
    bool    WaitForChange(int64_t afterSeq, DWORD timeoutMs);   // true if CurrentChangeSeq() > afterSeq

    // ---- meta key/value ----
    bool GetMeta(const std::string& key, std::string& value);
    void SetMeta(const std::string& key, const std::string& value);   // async

    struct Stats
    {
        uint64_t enqueued = 0, dropped = 0, written = 0, batches = 0, writeErrors = 0;
        size_t   queueDepth = 0;
        int64_t  lastCommitUtc = 0;
        int64_t  dbBytes = 0, walBytes = 0;
        int      schemaVersion = 0;
        std::string integrity;      // "ok", "recovered", or error text
        int64_t  changeSeq = 0, resetSeq = 0;
        int      rawRetentionDays = 30, summaryRetentionDays = 395;
        int64_t  subjects = 0, summaries = 0, contextSummaries = 0;
        size_t   withheld = 0;      // documents kept out of the store (password-protected / encrypted)
    };
    Stats GetStats() const;
    // Counts subjects / summaries / context summaries (read connection).
    void CountSummaries(int64_t& subjects, int64_t& summaries, int64_t& contextSummaries);

private:
#ifdef WARP_UNIT_TESTS
    friend struct EvidenceReadTestAccess;
    friend struct StoreTestAccess;
    std::function<void()> m_evidenceReadBarrier;
#endif
    struct Job
    {
        WriteJob fn;
        bool     critical = false;                       // bypasses queue capacity
        bool     noTxn = false;                          // must run outside a transaction (VACUUM, checkpoint)
        std::shared_ptr<std::promise<bool>> done;        // signalled after commit (RunSync)
    };

    bool Submit(Job job, DWORD timeoutMs);               // enqueue + wait for completion

    bool OpenConnection(sqlite3** db, bool writer);
    bool CheckIntegrityOrQuarantine();
    bool PrepareSchema();                                // create v7, migrate v6 in place, archive anything older
    bool CreateSchema();
    bool MigrateV6();                                    // v6 -> v7: new columns and the withheld table
    void LoadWithheld();
    int64_t DoWithhold(WriterContext& w, const std::string& key, const std::string& reason);   // rows removed
    int64_t ScrubWithheldTitles(WriterContext& w, const std::wstring& stem);                   // rows removed
    bool EvidenceExists(WriterContext& w, const ObservationEvidence& e);
    void PersistEvidence(WriterContext& w, const char* kind, int64_t rowId, int64_t eventMs, const ObservationEvidence& e);
    void PersistEpisode(WriterContext& w, const EpisodeRecord& r, int64_t rowId = 0);
    void PersistRelation(WriterContext& w, EvidenceRelation r);
    void RelateFile(WriterContext& w, const FileEventRecord& r);
    void RelateFocus(WriterContext& w, const FocusEventRecord& r);
    void ResolveArtifact(WriterContext& w, FileEventRecord& r);
    void PruneEvidence(WriterContext& w);
    void PurgeEvidence(WriterContext& w, const PurgeSpec& spec);
    void WriterLoop();
    void RunBatch(std::vector<Job>& batch);
    void ReleaseReader(sqlite3* db);
    void FinalizeWriterStatements();
    bool EnqueueRecord(WriteJob job);
    void DoMaintenance(WriterContext& w);
    void DoClearAll(WriterContext& w);
    int64_t DoPurge(WriterContext& w, const PurgeSpec& spec, bool notifySinks = true);

    // ---- subject plumbing (writer thread; SummaryStore.cpp) ----
    // Inserts or refreshes the subject row; returns its id and the current summary id (0 = none).
    int64_t UpsertSubject(WriterContext& w, const SubjectRef& s, int64_t eventMs, int64_t& summaryId, bool& created, std::string& state);
    void SignalSubject(WriterContext& w, SubjectSignal signal);
    void DoWriteSummary(WriterContext& w, const SummaryWrite& s);
    void DoWriteSubjectState(WriterContext& w, const SubjectStateWrite& s);
    void DeleteSubjects(WriterContext& w, const std::string& whereSql, const std::vector<std::string>& args);
    void DeleteOrphanSubjects(WriterContext& w, int64_t olderThanMs);
    void PurgeSummaries(WriterContext& w, const PurgeSpec& spec);
    void SummaryMaintenance(WriterContext& w);
    // Focus episode -> the version describing what that visit's window showed, for an app whose title names only
    // the app. Written (or matched to an earlier visit's) before the episode's first row may be stored: every row
    // of the episode takes it. Writer thread only; bounded; versions in it are never pruned.
    struct EpisodeSummary { int64_t subjectId = 0, summaryId = 0, sinceMs = 0; };
    std::unordered_map<std::string, EpisodeSummary> m_episodeSummaries;
    void RememberEpisodeSummary(WriterContext& w, const std::string& episodeId, int64_t subjectId, int64_t summaryId);
    int64_t EpisodeSummaryFor(WriterContext& w, const std::string& episodeId, int64_t subjectId);

    // What purges and clears deleted, so records reported LATER about that time or those items are not stored
    // again: Office MRU / Recent-items polls, held safe-saves, a focus session or presence interval that was
    // still open. kind 0: time range [fromMs, toMs] (persisted in meta 'purged_ranges'); 1 entity key; 2 web
    // host (and subdomains); 3 path prefix (file key) - scoped floors cover activity up to the purge time and
    // persist as bounded scope hashes so late replay is also blocked after restart. Writer thread only.
    struct PurgeFloor { int kind = 0; std::string value; int64_t fromMs = 0; int64_t toMs = 0; bool hashed = false; };
    // A record's identities (empty = not applicable): entity keys, lowercase web host, file keys.
    struct RecordIds { std::string key, key2, host, fileKey, fileKey2; };
    std::vector<PurgeFloor>  m_floors;
    std::vector<PurgeFloor>  m_floorsCommitted;   // m_floors as of the last commit (restored when a commit fails)
    bool                     m_floorsDirty = false;
    void AddFloor(WriterContext& w, PurgeFloor f);
    void LoadFloors();
    bool Suppressed(int64_t ms, const RecordIds& ids) const;
    // The parts of [startMs, endMs] outside every floor that covers the record.
    std::vector<std::pair<int64_t, int64_t>> UnpurgedParts(int64_t startMs, int64_t endMs, const RecordIds& ids) const;

    std::wstring             m_path;
    std::wstring             m_archivedPath;
    bool                     m_ftsAvailable = false;   // summary_fts exists (SQLite built with FTS5)
    sqlite3*                 m_wdb = nullptr;
    std::vector<sqlite3*>    m_readers;          // pool
    std::vector<sqlite3*>    m_freeReaders;
    std::mutex               m_readMtx;
    std::condition_variable  m_readCv;

    std::vector<IWriterSink*> m_sinks;
    std::vector<SubjectSignal> m_jobSignals;     // signals of the running write job (writer thread)
    std::vector<SubjectSignal> m_batchSignals;   // signals of released jobs in the open transaction
    std::thread              m_writer;
    mutable std::mutex       m_qMtx;
    std::condition_variable  m_qCv;
    std::deque<Job>          m_queue;
    std::atomic<bool>        m_open{ false };
    std::atomic<bool>        m_stopping{ false };
    std::atomic<int64_t>     m_stopDeadlineMs{ 0 };   // after this, Close() drops non-critical backlog
    WriterContext            m_ctx;

    std::atomic<int64_t>     m_seq{ 0 };
    std::atomic<int64_t>     m_committedSeq{ 0 };
    std::atomic<int64_t>     m_resetSeq{ 0 };
    std::atomic<uint64_t>    m_evidenceEpoch{ 0 };
    std::atomic<uint64_t>    m_purgeGeneration{ 0 };
    bool                     m_evidenceDirty = false; // writer-only; published with COMMIT
    bool                     m_purgeDirty = false;    // writer-only; published with COMMIT
    std::mutex               m_seqMtx;
    std::condition_variable  m_seqCv;

    std::unordered_set<std::string> m_withheld;  // SHA-256 of the keys of withheld documents (m_withheldMtx)
    std::unordered_set<std::string> m_withheldNames;   // SHA-256 of their names without extension (m_withheldMtx)
    mutable std::mutex       m_withheldMtx;
    struct ProbeEntry { uint64_t size = 0, mtime = 0; bool protectedFile = false; };
    std::unordered_map<std::wstring, ProbeEntry> m_probeCache;   // LooksProtected (m_withheldMtx)

    std::atomic<int>         m_rawRetentionDays{ 30 };
    std::atomic<int>         m_summaryRetentionDays{ 395 };

    mutable std::mutex       m_statsMtx;
    Stats                    m_stats;

    static const size_t      kQueueCapacity = 20000;
    static const size_t      kBatchMax = 512;
    static const int         kReaderCount = 3;
};

// Helpers shared by store users.
namespace StoreUtil
{
    std::string  W2U(const std::wstring& w);
    std::wstring U2W(const char* s);
    int64_t      NowMs();
    int64_t      NowUtc();

    // Entity keys shared by every producer/consumer (app: AUMID when known so packaged-app
    // updates don't split history; web: document identity > canonical URL > title).
    std::string  AppEntityKey(const std::wstring& exePath, const std::wstring& aumid);
    std::string  WebEntityKey(const std::wstring& canonicalUrl, const std::wstring& docId, const std::wstring& title);
}
