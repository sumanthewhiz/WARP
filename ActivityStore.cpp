#include "framework.h"
#include "ActivityStore.h"
#include "Attention.h"
#include "sqlite3.h"
#include "EntityKey.h"
#include "UrlCanonicalizer.h"
#include "Logger.h"
#include "Json.h"

#include <ctime>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <utility>

// =====================================================================
// StoreUtil
// =====================================================================
namespace StoreUtil
{
    std::string W2U(const std::wstring& w)
    {
        if (w.empty()) return std::string();
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return std::string();
        std::string s((size_t)n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
        return s;
    }

    std::wstring U2W(const char* s)
    {
        if (!s || !*s) return std::wstring();
        int len = (int)strlen(s);
        int n = MultiByteToWideChar(CP_UTF8, 0, s, len, nullptr, 0);
        if (n <= 0) return std::wstring();
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s, len, &w[0], n);
        return w;
    }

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

    std::string AppEntityKey(const std::wstring& exePath, const std::wstring& aumid)
    {
        return !aumid.empty() ? EntityKey::AppKey(aumid) : EntityKey::AppKey(exePath);
    }

    std::string WebEntityKey(const std::wstring& canonicalUrl, const std::wstring& docId, const std::wstring& title)
    {
        return EntityKey::WebKey(canonicalUrl, docId, title);
    }
}

uint32_t SubjectKindBit(const std::string& kind)
{
    if (kind == "document") return SUBJECT_DOCUMENT;
    if (kind == "image") return SUBJECT_IMAGE;
    if (kind == "app") return SUBJECT_APP;
    if (kind == "web") return SUBJECT_WEB;
    return 0;
}

const char* SubjectKindName(uint32_t bit)
{
    switch (bit)
    {
    case SUBJECT_DOCUMENT: return "document";
    case SUBJECT_IMAGE: return "image";
    case SUBJECT_APP: return "app";
    case SUBJECT_WEB: return "web";
    default: return "";
    }
}

using StoreUtil::W2U;
using StoreUtil::U2W;

// =====================================================================
// SQL helpers
// =====================================================================
namespace
{
    bool Exec(sqlite3* db, const char* sql, std::string* errOut = nullptr)
    {
        char* err = nullptr;
        int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
        if (rc != SQLITE_OK)
        {
            if (errOut) *errOut = err ? err : sqlite3_errstr(rc);
            if (err) sqlite3_free(err);
            return false;
        }
        if (err) sqlite3_free(err);
        return true;
    }

    std::string QueryText(sqlite3* db, const char* sql)
    {
        std::string out;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK)
            return std::string("prepare failed: ") + sqlite3_errmsg(db);
        if (sqlite3_step(st) == SQLITE_ROW)
        {
            const unsigned char* t = sqlite3_column_text(st, 0);
            out = t ? reinterpret_cast<const char*>(t) : "";
        }
        sqlite3_finalize(st);
        return out;
    }

    int64_t QueryInt(sqlite3* db, const char* sql, int64_t def = 0)
    {
        int64_t v = def;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return def;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    }

    void BindText(sqlite3_stmt* st, int idx, const std::wstring& w)
    {
        if (w.empty()) { sqlite3_bind_null(st, idx); return; }
        std::string u = W2U(w);
        sqlite3_bind_text(st, idx, u.c_str(), (int)u.size(), SQLITE_TRANSIENT);
    }

    void BindText(sqlite3_stmt* st, int idx, const std::string& u)
    {
        if (u.empty()) { sqlite3_bind_null(st, idx); return; }
        sqlite3_bind_text(st, idx, u.c_str(), (int)u.size(), SQLITE_TRANSIENT);
    }

    void BindId(sqlite3_stmt* st, int idx, int64_t id)
    {
        if (id > 0) sqlite3_bind_int64(st, idx, id); else sqlite3_bind_null(st, idx);
    }

    std::wstring ColW(sqlite3_stmt* st, int i)
    {
        return U2W(reinterpret_cast<const char*>(sqlite3_column_text(st, i)));
    }

    std::string ColU(sqlite3_stmt* st, int i)
    {
        const unsigned char* t = sqlite3_column_text(st, i);
        return t ? std::string(reinterpret_cast<const char*>(t)) : std::string();
    }

    // Bind the 9 EventContext columns starting at parameter `startIdx`.
    void BindEventContext(sqlite3_stmt* st, int startIdx, const EventContext& ctx)
    {
        if (ctx.sourcePid) sqlite3_bind_int64(st, startIdx + 0, ctx.sourcePid); else sqlite3_bind_null(st, startIdx + 0);
        BindText(st, startIdx + 1, ctx.sourceExe);
        if (ctx.foregroundPid) sqlite3_bind_int64(st, startIdx + 2, ctx.foregroundPid); else sqlite3_bind_null(st, startIdx + 2);
        BindText(st, startIdx + 3, ctx.foregroundExe);
        if (ctx.msSinceInput != 0xFFFFFFFFu) sqlite3_bind_int64(st, startIdx + 4, ctx.msSinceInput); else sqlite3_bind_null(st, startIdx + 4);
        if (ctx.parentPid) sqlite3_bind_int64(st, startIdx + 5, ctx.parentPid); else sqlite3_bind_null(st, startIdx + 5);
        BindText(st, startIdx + 6, ctx.parentExe);
        if (ctx.createdWindowMs) sqlite3_bind_int64(st, startIdx + 7, ctx.createdWindowMs); else sqlite3_bind_null(st, startIdx + 7);
        sqlite3_bind_double(st, startIdx + 8, ctx.confidence);
    }

    int64_t FileSize(const std::wstring& p)
    {
        WIN32_FILE_ATTRIBUTE_DATA d = {};
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
        return ((int64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    }

    const char* const kContextCols =
        "source_pid INTEGER, source_exe TEXT, foreground_pid INTEGER, foreground_exe TEXT, ms_since_input INTEGER, "
        "parent_pid INTEGER, parent_exe TEXT, created_window_ms INTEGER, confidence REAL DEFAULT 1.0, ";

    // Documents that are never recorded (password-protected / encrypted): hashes of their subject keys and of their
    // names without the extension (to recognize window titles that name them).
    const char* const kWithheldTable =
        "CREATE TABLE withheld (key_hash TEXT PRIMARY KEY, reason TEXT NOT NULL, since_ms INTEGER NOT NULL, "
        "name_hash TEXT NOT NULL DEFAULT '') WITHOUT ROWID;";

    // "size:mtime" fingerprints of documents and images carry the FILETIME in hex: UTC milliseconds, 0 if none.
    int64_t FingerprintModifiedMs(const std::string& fingerprint)
    {
        const size_t colon = fingerprint.find(':');
        if (colon == std::string::npos || colon == 0) return 0;
        const size_t end = fingerprint.find(':', colon + 1);
        const std::string hex = fingerprint.substr(colon + 1, end == std::string::npos ? std::string::npos : end - colon - 1);
        if (hex.empty() || hex.size() > 16 || hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return 0;
        const uint64_t ft = std::stoull(hex, nullptr, 16);
        const uint64_t epoch = 116444736000000000ULL;        // 1601-01-01 to 1970-01-01 in 100 ns units
        return ft > epoch ? (int64_t)((ft - epoch) / 10000) : 0;
    }

    // Schema v7, created fresh. A v6 database is migrated in place (MigrateV6); anything older is archived.
    std::vector<std::string> SchemaV7()
    {
        std::vector<std::string> s;
        s.push_back("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT) WITHOUT ROWID;");
        s.push_back(std::string("CREATE TABLE file_activity (id INTEGER PRIMARY KEY AUTOINCREMENT, timestamp INTEGER NOT NULL, action TEXT NOT NULL, "
            "path TEXT NOT NULL, old_path TEXT, ") + kContextCols +
            "entity_key TEXT, event_ms INTEGER, source TEXT, presence TEXT, is_dir INTEGER DEFAULT 0, origin_url TEXT, "
            "subject_id INTEGER, summary_id INTEGER);");
        s.push_back(std::string("CREATE TABLE app_launch_activity (id INTEGER PRIMARY KEY AUTOINCREMENT, timestamp INTEGER NOT NULL, "
            "exe_name TEXT NOT NULL, exe_path TEXT NOT NULL, pid INTEGER NOT NULL, ") + kContextCols +
            "entity_key TEXT, event_ms INTEGER, source TEXT, creator_pid INTEGER, creator_exe TEXT, aumid TEXT, session_id INTEGER, "
            "exit_ts INTEGER, lifetime_secs INTEGER, subject_id INTEGER, summary_id INTEGER);");
        s.push_back(std::string("CREATE TABLE browsing_activity (id INTEGER PRIMARY KEY AUTOINCREMENT, timestamp INTEGER NOT NULL, "
            "browser TEXT NOT NULL, title TEXT NOT NULL, url TEXT, ") + kContextCols +
            "entity_key TEXT, event_ms INTEGER, source TEXT, host TEXT, doc_id TEXT, doc_kind TEXT, dwell_secs INTEGER, presence TEXT, "
            "window_id INTEGER, subject_id INTEGER, summary_id INTEGER);");
        s.push_back(std::string("CREATE TABLE app_focus_activity (id INTEGER PRIMARY KEY AUTOINCREMENT, timestamp INTEGER NOT NULL, "
            "exe_name TEXT NOT NULL, exe_path TEXT NOT NULL, window_title TEXT NOT NULL, duration_secs INTEGER NOT NULL, ") + kContextCols +
            "entity_key TEXT, event_ms INTEGER, source TEXT, start_ts INTEGER, end_ts INTEGER, active_secs INTEGER, idle_secs INTEGER, "
            "doc_key TEXT, doc_display TEXT, doc_type TEXT, window_class TEXT, desktop_id TEXT, aumid TEXT, presence TEXT, "
            "passive_secs INTEGER, unknown_secs INTEGER, doc_resolution TEXT, subject_id INTEGER, summary_id INTEGER);");
        s.push_back("CREATE TABLE presence_interval (id INTEGER PRIMARY KEY AUTOINCREMENT, start_ts INTEGER NOT NULL, end_ts INTEGER NOT NULL, state TEXT NOT NULL);");
        s.push_back("CREATE TABLE clipboard_activity (id INTEGER PRIMARY KEY AUTOINCREMENT, timestamp INTEGER NOT NULL, event_ms INTEGER, owner_exe TEXT, formats TEXT);");
        s.push_back("CREATE TABLE print_activity (id INTEGER PRIMARY KEY AUTOINCREMENT, timestamp INTEGER NOT NULL, event_ms INTEGER, document TEXT, printer TEXT, pages INTEGER);");
        const char* const indexes[] = {
            "CREATE INDEX idx_file_ts ON file_activity(timestamp);",
            "CREATE INDEX idx_file_entity ON file_activity(entity_key);",
            "CREATE INDEX idx_file_subject ON file_activity(subject_id);",
            "CREATE INDEX idx_app_ts ON app_launch_activity(timestamp);",
            "CREATE INDEX idx_app_entity ON app_launch_activity(entity_key);",
            "CREATE INDEX idx_app_pid ON app_launch_activity(pid);",
            "CREATE INDEX idx_app_subject ON app_launch_activity(subject_id);",
            "CREATE INDEX idx_browse_ts ON browsing_activity(timestamp);",
            "CREATE INDEX idx_browse_entity ON browsing_activity(entity_key);",
            "CREATE INDEX idx_browse_host ON browsing_activity(host);",
            "CREATE INDEX idx_browse_subject ON browsing_activity(subject_id);",
            "CREATE INDEX idx_focus_ts ON app_focus_activity(timestamp);",
            "CREATE INDEX idx_focus_end ON app_focus_activity(end_ts);",
            "CREATE INDEX idx_focus_doc ON app_focus_activity(doc_key);",
            "CREATE INDEX idx_focus_entity ON app_focus_activity(entity_key);",
            "CREATE INDEX idx_focus_subject ON app_focus_activity(subject_id);",
            "CREATE INDEX idx_presence_end ON presence_interval(end_ts);",
            "CREATE INDEX idx_clip_ts ON clipboard_activity(timestamp);",
            "CREATE INDEX idx_print_ts ON print_activity(timestamp);",
        };
        for (const char* i : indexes) s.push_back(i);

        // Provenance and evidence (Evidence.cpp).
        s.push_back("CREATE TABLE observation (id TEXT PRIMARY KEY, kind TEXT NOT NULL, row_id INTEGER NOT NULL, event_ms INTEGER NOT NULL, "
            "received_ms INTEGER NOT NULL, payload TEXT NOT NULL, change_seq INTEGER NOT NULL, UNIQUE(kind, row_id)) WITHOUT ROWID;");
        s.push_back("CREATE INDEX idx_observation_time ON observation(kind, event_ms);");
        s.push_back("CREATE TABLE activity_episode (episode_id TEXT NOT NULL, revision INTEGER NOT NULL, kind TEXT NOT NULL, "
            "start_ms INTEGER NOT NULL, end_ms INTEGER NOT NULL, entity_key TEXT NOT NULL, app_key TEXT NOT NULL, display TEXT NOT NULL, "
            "title TEXT NOT NULL, exposure_ms INTEGER NOT NULL, active_ms INTEGER, passive_ms INTEGER, idle_ms INTEGER, "
            "unknown_ms INTEGER NOT NULL, state TEXT NOT NULL, raw_id INTEGER NOT NULL, received_ms INTEGER NOT NULL, payload TEXT NOT NULL, "
            "PRIMARY KEY(episode_id, revision)) WITHOUT ROWID;");
        s.push_back("CREATE INDEX idx_episode_interval ON activity_episode(end_ms, start_ms);");
        s.push_back("CREATE INDEX idx_episode_raw ON activity_episode(kind, raw_id);");
        s.push_back("CREATE TABLE source_coverage (source TEXT NOT NULL, instance TEXT NOT NULL, start_ms INTEGER NOT NULL, "
            "end_ms INTEGER NOT NULL, state TEXT NOT NULL, reason TEXT NOT NULL, dropped INTEGER NOT NULL, received_ms INTEGER NOT NULL, "
            "PRIMARY KEY(source, instance, start_ms)) WITHOUT ROWID;");
        s.push_back("CREATE INDEX idx_coverage_interval ON source_coverage(end_ms, start_ms);");
        s.push_back("CREATE TABLE artifact_alias (path_key TEXT NOT NULL, from_ms INTEGER NOT NULL, to_ms INTEGER NOT NULL DEFAULT 0, "
            "artifact_id TEXT NOT NULL, physical_id TEXT NOT NULL, basis TEXT NOT NULL, evidence_id TEXT NOT NULL, "
            "closed_received_ms INTEGER NOT NULL DEFAULT 0, PRIMARY KEY(path_key, from_ms)) WITHOUT ROWID;");
        s.push_back("CREATE INDEX idx_artifact_id ON artifact_alias(artifact_id);");
        s.push_back("CREATE INDEX idx_artifact_physical ON artifact_alias(physical_id, to_ms);");
        s.push_back("CREATE INDEX idx_artifact_evidence ON artifact_alias(evidence_id);");
        s.push_back("CREATE TABLE privacy_scope (kind INTEGER NOT NULL, scope_hash TEXT NOT NULL, from_ms INTEGER NOT NULL, "
            "to_ms INTEGER NOT NULL, PRIMARY KEY(kind, scope_hash)) WITHOUT ROWID;");
        s.push_back("CREATE TABLE evidence_relation (id TEXT PRIMARY KEY, from_key TEXT NOT NULL, to_key TEXT NOT NULL, kind TEXT NOT NULL, "
            "start_ms INTEGER NOT NULL, end_ms INTEGER NOT NULL, received_ms INTEGER NOT NULL, quality REAL NOT NULL, source TEXT NOT NULL, "
            "basis TEXT NOT NULL) WITHOUT ROWID;");
        s.push_back("CREATE INDEX idx_relation_time ON evidence_relation(end_ms, start_ms);");
        s.push_back("CREATE INDEX idx_relation_from ON evidence_relation(from_key);");
        s.push_back("CREATE INDEX idx_relation_to ON evidence_relation(to_key);");
        s.push_back("CREATE TABLE relation_support (relation_id TEXT NOT NULL, support_id TEXT NOT NULL, PRIMARY KEY(relation_id, support_id)) WITHOUT ROWID;");
        s.push_back("CREATE INDEX idx_relation_support ON relation_support(support_id);");
        s.push_back("CREATE TRIGGER relation_delete AFTER DELETE ON evidence_relation BEGIN "
            "DELETE FROM relation_support WHERE relation_id=old.id; END;");
        s.push_back("CREATE TRIGGER relation_observation_delete AFTER DELETE ON observation BEGIN "
            "DELETE FROM evidence_relation WHERE id IN (SELECT relation_id FROM relation_support WHERE support_id=old.id); END;");
        const char* tables[] = { "file_activity", "app_launch_activity", "browsing_activity", "app_focus_activity", "presence_interval" };
        const char* kinds[] = { "file", "launch", "browse", "focus", "presence" };
        for (int i = 0; i < 5; ++i)
        {
            const std::string kind = kinds[i];
            s.push_back("CREATE TRIGGER evidence_delete_" + kind + " AFTER DELETE ON " + tables[i] + " BEGIN "
                "DELETE FROM activity_episode WHERE kind='" + kind + "' AND raw_id=old.id; "
                "DELETE FROM artifact_alias WHERE evidence_id IN (SELECT id FROM observation WHERE kind='" + kind + "' AND row_id=old.id); "
                "DELETE FROM observation WHERE kind='" + kind + "' AND row_id=old.id; END;");
        }

        // Subjects, summary versions and windowed context summaries (SummaryStore.cpp).
        s.push_back("CREATE TABLE subject (id INTEGER PRIMARY KEY, key TEXT NOT NULL UNIQUE, kind TEXT NOT NULL, display TEXT NOT NULL, "
            "locator TEXT, host TEXT, aumid TEXT, first_ms INTEGER NOT NULL, last_ms INTEGER NOT NULL, current_summary_id INTEGER, "
            "state TEXT NOT NULL DEFAULT 'pending', state_detail TEXT, attempts INTEGER NOT NULL DEFAULT 0, "
            "next_attempt_ms INTEGER NOT NULL DEFAULT 0, fingerprint TEXT, change_seq INTEGER NOT NULL DEFAULT 0, context TEXT);");
        s.push_back("CREATE INDEX idx_subject_last ON subject(last_ms);");
        s.push_back("CREATE INDEX idx_subject_kind_last ON subject(kind, last_ms);");
        s.push_back("CREATE INDEX idx_subject_state ON subject(state, next_attempt_ms);");
        s.push_back("CREATE INDEX idx_subject_host ON subject(host);");
        s.push_back("CREATE TABLE subject_summary (id INTEGER PRIMARY KEY AUTOINCREMENT, subject_id INTEGER NOT NULL, brief TEXT NOT NULL, "
            "detailed TEXT NOT NULL, method TEXT NOT NULL, source TEXT, model TEXT, prompt_version INTEGER, fingerprint TEXT, "
            "content_hash TEXT, input_chars INTEGER, truncated INTEGER NOT NULL DEFAULT 0, trigger_ms INTEGER NOT NULL, "
            "created_ms INTEGER NOT NULL, duration_ms INTEGER, stats TEXT, source_modified_ms INTEGER, content_sketch TEXT);");
        s.push_back("CREATE INDEX idx_summary_subject ON subject_summary(subject_id, id);");
        s.push_back("CREATE TABLE context_summary (id INTEGER PRIMARY KEY AUTOINCREMENT, start_ms INTEGER NOT NULL, end_ms INTEGER NOT NULL, "
            "scope TEXT NOT NULL, kind TEXT NOT NULL, signature TEXT NOT NULL, brief TEXT NOT NULL, detailed TEXT NOT NULL, "
            "method TEXT NOT NULL, model TEXT, prompt_version INTEGER, item_count INTEGER NOT NULL, items TEXT NOT NULL, "
            "created_ms INTEGER NOT NULL, duration_ms INTEGER);");
        s.push_back("CREATE INDEX idx_context_window ON context_summary(kind, end_ms, start_ms);");
        s.push_back("CREATE INDEX idx_context_signature ON context_summary(scope, signature);");
        s.push_back("CREATE TABLE context_summary_subject (context_id INTEGER NOT NULL, subject_id INTEGER NOT NULL, "
            "PRIMARY KEY(context_id, subject_id)) WITHOUT ROWID;");
        s.push_back("CREATE INDEX idx_context_subject ON context_summary_subject(subject_id);");
        s.push_back("CREATE TRIGGER context_delete AFTER DELETE ON context_summary BEGIN "
            "DELETE FROM context_summary_subject WHERE context_id=old.id; END;");
        s.push_back(kWithheldTable);
        return s;
    }

    int64_t ExecDelete(sqlite3* db, const char* sql, int64_t a, int64_t b = 0)
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK)
        {
            WARP_LOG_WARN("store", "prepare failed: %s | %.100s", sqlite3_errmsg(db), sql);
            return 0;
        }
        int n = sqlite3_bind_parameter_count(st);
        if (n >= 1) sqlite3_bind_int64(st, 1, a);
        if (n >= 2) sqlite3_bind_int64(st, 2, b);
        sqlite3_step(st);
        sqlite3_finalize(st);
        return sqlite3_changes(db);
    }

    std::string EscapeLike(const std::string& s)
    {
        std::string out;
        for (char c : s)
        {
            if (c == '^' || c == '%' || c == '_') out += '^';
            out += c;
        }
        return out;
    }
}

// =====================================================================
// WriterContext
// =====================================================================
sqlite3_stmt* WriterContext::Stmt(const char* sql)
{
    auto it = m_cache.find(sql);
    if (it != m_cache.end())
    {
        sqlite3_reset(it->second);
        sqlite3_clear_bindings(it->second);
        return it->second;
    }
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &st, nullptr) != SQLITE_OK)
    {
        WARP_LOG_ERROR("store", "prepare failed: %s | %.120s", sqlite3_errmsg(db), sql);
        return nullptr;
    }
    m_cache[sql] = st;
    return st;
}

int64_t WriterContext::NextChangeSeq() { return m_seq ? ++(*m_seq) : 0; }
int64_t WriterContext::CurrentChangeSeq() const { return m_seq ? m_seq->load() : 0; }

// =====================================================================
// Open / close / schema
// =====================================================================
ActivityStore::ActivityStore() {}
ActivityStore::~ActivityStore() { Close(); }

void ActivityStore::AddSink(IWriterSink* sink)
{
    if (sink) m_sinks.push_back(sink);
}

void ActivityStore::SetRetention(int rawDays, int summaryDays)
{
    m_rawRetentionDays = (std::max)(1, (std::min)(rawDays, 3650));
    m_summaryRetentionDays = (std::max)(m_rawRetentionDays.load(), (std::min)(summaryDays, 3650));
}

bool ActivityStore::OpenConnection(sqlite3** db, bool writer)
{
    *db = nullptr;
    std::string u = W2U(m_path);
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    int rc = sqlite3_open_v2(u.c_str(), db, flags, nullptr);
    if (rc != SQLITE_OK)
    {
        WARP_LOG_ERROR("store", "sqlite3_open_v2 failed (%d): %s", rc, *db ? sqlite3_errmsg(*db) : "?");
        if (*db) sqlite3_close(*db);
        *db = nullptr;
        return false;
    }
    sqlite3_busy_timeout(*db, 5000);
    if (writer)
    {
        Exec(*db, "PRAGMA journal_mode=WAL;");
        Exec(*db, "PRAGMA secure_delete=ON;");
        Exec(*db, "PRAGMA journal_size_limit=67108864;");
    }
    Exec(*db, "PRAGMA synchronous=NORMAL;");
    Exec(*db, "PRAGMA temp_store=MEMORY;");
    if (!writer)
        Exec(*db, "PRAGMA query_only=1;");
    EntityKey::RegisterSqliteFunctions(*db);
    return true;
}

bool ActivityStore::CheckIntegrityOrQuarantine()
{
    std::string res = QueryText(m_wdb, "PRAGMA quick_check(1);");
    if (res == "ok")
    {
        std::lock_guard<std::mutex> lk(m_statsMtx);
        m_stats.integrity = "ok";
        return true;
    }
    WARP_LOG_ERROR("store", "integrity check failed (%s) - quarantining database", res.c_str());
    sqlite3_close(m_wdb);
    m_wdb = nullptr;
    wchar_t stamp[32] = {};
    swprintf_s(stamp, L".corrupt-%lld", (long long)StoreUtil::NowUtc());
    for (const wchar_t* sfx : { L"", L"-wal", L"-shm" })
        MoveFileExW((m_path + sfx).c_str(), (m_path + stamp + sfx).c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!OpenConnection(&m_wdb, true))
        return false;
    std::lock_guard<std::mutex> lk(m_statsMtx);
    m_stats.integrity = "recovered (" + res + ")";
    return true;
}

bool ActivityStore::CreateSchema()
{
    std::string err;
    if (!Exec(m_wdb, "BEGIN IMMEDIATE;", &err))
    {
        WARP_LOG_ERROR("store", "schema BEGIN failed: %s", err.c_str());
        return false;
    }
    for (const std::string& sql : SchemaV7())
    {
        if (!Exec(m_wdb, sql.c_str(), &err))
        {
            WARP_LOG_ERROR("store", "schema step failed: %s | %.160s", err.c_str(), sql.c_str());
            Exec(m_wdb, "ROLLBACK;");
            return false;
        }
    }
    // FTS5 is optional: without it subject search falls back to LIKE queries.
    const bool fts = Exec(m_wdb, "CREATE VIRTUAL TABLE summary_fts USING fts5(display, brief, detailed, "
                                 "tokenize = 'unicode61 remove_diacritics 2');");
    const std::string now = std::to_string(StoreUtil::NowMs());
    const std::string meta = "INSERT INTO meta (key, value) VALUES ('fts_available', '" + std::string(fts ? "1" : "0") + "'), "
                             "('schema_created_ms', '" + now + "'), ('evidence_available_from', '" + now + "'), "
                             "('relations_available_from', '" + now + "');";
    if (!Exec(m_wdb, meta.c_str(), &err) || !Exec(m_wdb, ("PRAGMA user_version = " + std::to_string(kStoreSchemaVersion) + ";").c_str(), &err) ||
        !Exec(m_wdb, "COMMIT;", &err))
    {
        WARP_LOG_ERROR("store", "schema commit failed: %s", err.c_str());
        Exec(m_wdb, "ROLLBACK;");
        return false;
    }
    return true;
}

bool ActivityStore::MigrateV6()
{
    std::string err;
    if (!Exec(m_wdb, "BEGIN IMMEDIATE;", &err)) { WARP_LOG_ERROR("store", "v7 migration BEGIN failed: %s", err.c_str()); return false; }
    static const char* const kSteps[] = {
        "ALTER TABLE subject ADD COLUMN context TEXT;",
        "ALTER TABLE subject_summary ADD COLUMN source_modified_ms INTEGER;",
        "ALTER TABLE subject_summary ADD COLUMN content_sketch TEXT;",
    };
    bool ok = true;
    for (const char* sql : kSteps) ok = ok && Exec(m_wdb, sql, &err);
    ok = ok && Exec(m_wdb, kWithheldTable, &err);
    if (ok)
    {
        // The file version each existing document / image summary was written from.
        std::vector<std::pair<int64_t, int64_t>> modified;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(m_wdb, "SELECT m.id, m.fingerprint FROM subject_summary m JOIN subject s ON s.id = m.subject_id "
                                      "WHERE s.kind IN ('document', 'image');", -1, &st, nullptr) == SQLITE_OK)
        {
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                const int64_t ms = FingerprintModifiedMs(ColU(st, 1));
                if (ms > 0) modified.emplace_back(sqlite3_column_int64(st, 0), ms);
            }
            sqlite3_finalize(st);
        }
        if (sqlite3_prepare_v2(m_wdb, "UPDATE subject_summary SET source_modified_ms = ?2 WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK)
        {
            for (const auto& m : modified)
            {
                sqlite3_reset(st);
                sqlite3_bind_int64(st, 1, m.first);
                sqlite3_bind_int64(st, 2, m.second);
                ok = ok && sqlite3_step(st) == SQLITE_DONE;
            }
            sqlite3_finalize(st);
        }
    }
    ok = ok && Exec(m_wdb, ("PRAGMA user_version = " + std::to_string(kStoreSchemaVersion) + ";").c_str(), &err) && Exec(m_wdb, "COMMIT;", &err);
    if (!ok)
    {
        WARP_LOG_ERROR("store", "v7 migration failed: %s", err.c_str());
        Exec(m_wdb, "ROLLBACK;");
        return false;
    }
    WARP_LOG_INFO("store", "schema v6 database migrated to v7 in place");
    return true;
}

bool ActivityStore::PrepareSchema()
{
    const int64_t version = QueryInt(m_wdb, "PRAGMA user_version;", 0);
    if (version == kStoreSchemaVersion) return true;
    const int64_t tables = QueryInt(m_wdb, "SELECT COUNT(*) FROM sqlite_master WHERE type='table';", 0);
    if (version == 0 && tables == 0) return CreateSchema();
    if (version == 6) return MigrateV6();
    // A database written by an older (or newer) WARP: keep it aside, untouched, and start fresh.
    sqlite3_close(m_wdb);
    m_wdb = nullptr;
    const std::wstring stamp = L".v" + std::to_wstring(version) + L"-" + std::to_wstring(StoreUtil::NowUtc());
    for (const wchar_t* sfx : { L"", L"-wal", L"-shm" })
        MoveFileExW((m_path + sfx).c_str(), (m_path + stamp + sfx).c_str(), MOVEFILE_REPLACE_EXISTING);
    m_archivedPath = m_path + stamp;
    WARP_LOG_INFO("store", "schema v%lld database archived as %s; creating schema v%d", (long long)version,
                  W2U(m_archivedPath).c_str(), kStoreSchemaVersion);
    if (!OpenConnection(&m_wdb, true)) return false;
    return CreateSchema();
}

bool ActivityStore::Open(const std::wstring& dbPath)
{
    if (m_open.load()) return true;
    ++m_evidenceEpoch;
    ++m_purgeGeneration;
    m_evidenceDirty = false;
    m_purgeDirty = false;
    m_path = dbPath;
    m_archivedPath.clear();
    m_stopping = false;

    if (!OpenConnection(&m_wdb, true))
    {
        m_wdb = nullptr;
        const std::wstring to = m_path + L".corrupt-" + std::to_wstring(StoreUtil::NowUtc());
        MoveFileExW(m_path.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
        if (!OpenConnection(&m_wdb, true))
            return false;
    }
    // A database of an older WARP that is only archived is never read: no integrity check (minutes on a
    // large WARP 6 file) - it is moved aside untouched.
    const int64_t onDiskVersion = QueryInt(m_wdb, "PRAGMA user_version;", 0);
    const bool archiveOnly = onDiskVersion != 0 && onDiskVersion != kStoreSchemaVersion && onDiskVersion != 6;
    if (!archiveOnly && !CheckIntegrityOrQuarantine())
        return false;
    if (!PrepareSchema())
    {
        WARP_LOG_ERROR("store", "schema could not be created; quarantining database and starting fresh");
        if (m_wdb) { sqlite3_close(m_wdb); m_wdb = nullptr; }
        const std::wstring stamp = L".schema-failed-" + std::to_wstring(StoreUtil::NowUtc());
        for (const wchar_t* sfx : { L"", L"-wal", L"-shm" })
            MoveFileExW((m_path + sfx).c_str(), (m_path + stamp + sfx).c_str(), MOVEFILE_REPLACE_EXISTING);
        if (!OpenConnection(&m_wdb, true) || !CreateSchema())
        {
            WARP_LOG_ERROR("store", "fresh database could not be initialized; store not opened");
            if (m_wdb) { sqlite3_close(m_wdb); m_wdb = nullptr; }
            return false;
        }
        std::lock_guard<std::mutex> lk(m_statsMtx);
        m_stats.integrity = "recovered (schema creation failed; previous file quarantined)";
    }

    m_resetSeq = QueryInt(m_wdb, "SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'reset_seq';", 0);
    const int64_t highWater = QueryInt(m_wdb, "SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'change_seq_hw';", 0);
    const int64_t subjectSeq = QueryInt(m_wdb, "SELECT MAX(change_seq) FROM subject;", 0);
    // The sequence never moves backwards: not across a clear-all and not below cursors handed out earlier.
    m_seq = (std::max)((std::max)(highWater, subjectSeq), m_resetSeq.load());
    m_committedSeq = m_seq.load();
    m_ftsAvailable = QueryText(m_wdb, "SELECT value FROM meta WHERE key = 'fts_available';") == "1";
    LoadFloors();
    LoadWithheld();
    {
        std::lock_guard<std::mutex> lk(m_statsMtx);
        m_stats.schemaVersion = (int)QueryInt(m_wdb, "PRAGMA user_version;", 0);
    }
    for (int i = 0; i < kReaderCount; ++i)
    {
        sqlite3* r = nullptr;
        if (OpenConnection(&r, false))
        {
            m_readers.push_back(r);
            m_freeReaders.push_back(r);
        }
    }
    m_ctx.db = m_wdb;
    m_ctx.m_seq = &m_seq;
    m_open = true;
    m_writer = std::thread(&ActivityStore::WriterLoop, this);
    WARP_LOG_INFO("store", "opened %s (schema v%d, change_seq=%lld, readers=%d, fts=%d, withheld=%zu)",
                  W2U(m_path).c_str(), (int)QueryInt(m_wdb, "PRAGMA user_version;", 0),
                  (long long)m_seq.load(), (int)m_readers.size(), m_ftsAvailable ? 1 : 0, WithheldCount());
    // Documents earlier versions recorded although they are password-protected are withheld now.
    Enqueue([this](WriterContext& w)
    {
        std::vector<std::string> keys;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(w.db, "SELECT key FROM subject WHERE kind = 'document' AND state_detail = 'password protected';",
                               -1, &st, nullptr) == SQLITE_OK)
        {
            while (sqlite3_step(st) == SQLITE_ROW) keys.push_back(ColU(st, 0));
            sqlite3_finalize(st);
        }
        for (const std::string& k : keys) DoWithhold(w, k, "password_protected");
        if (!keys.empty()) WARP_LOG_INFO("store", "%zu password-protected document(s) recorded earlier were removed", keys.size());
    }, true);
    return true;
}

void ActivityStore::Close()
{
    if (!m_open.load() && !m_writer.joinable())
    {
        if (m_wdb) { sqlite3_close(m_wdb); m_wdb = nullptr; }
        return;
    }
    m_stopDeadlineMs = StoreUtil::NowMs() + 5000;
    ++m_evidenceEpoch;
    m_stopping = true;
    m_qCv.notify_all();
    if (m_writer.joinable()) m_writer.join();
    {
        std::lock_guard<std::mutex> lk(m_seqMtx);
        m_open = false;
    }
    {
        std::lock_guard<std::mutex> lk(m_readMtx);   // waiting AcquireReader() calls give up now
    }
    m_readCv.notify_all();
    FinalizeWriterStatements();
    {
        std::unique_lock<std::mutex> lk(m_readMtx);
        m_readCv.wait_for(lk, std::chrono::seconds(5), [this] { return m_freeReaders.size() == m_readers.size(); });
        for (sqlite3* r : m_readers) sqlite3_close_v2(r);
        m_readers.clear();
        m_freeReaders.clear();
    }
    if (m_wdb)
    {
        Exec(m_wdb, "PRAGMA wal_checkpoint(PASSIVE);");
        sqlite3_close_v2(m_wdb);
        m_wdb = nullptr;
    }
    m_seqCv.notify_all();
}

void ActivityStore::FinalizeWriterStatements()
{
    for (auto& kv : m_ctx.m_cache)
        if (kv.second) sqlite3_finalize(kv.second);
    m_ctx.m_cache.clear();
}

// =====================================================================
// Writer thread
// =====================================================================
void ActivityStore::WriterLoop()
{
    SetThreadDescription(GetCurrentThread(), L"WARP store writer");
    std::vector<Job> batch;
    batch.reserve(kBatchMax);
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lk(m_qMtx);
            m_qCv.wait_for(lk, std::chrono::milliseconds(1000), [this] { return !m_queue.empty() || m_stopping.load(); });
            if (m_queue.empty())
            {
                if (m_stopping.load()) break;
                continue;
            }
            // Give bursts a moment to accumulate so they commit as one transaction.
            if (!m_stopping.load() && m_queue.size() < 64)
                m_qCv.wait_for(lk, std::chrono::milliseconds(40), [this] { return m_queue.size() >= 64 || m_stopping.load(); });
            while (!m_queue.empty() && batch.size() < kBatchMax)
            {
                Job j = std::move(m_queue.front());
                m_queue.pop_front();
                // Bounded shutdown: past the deadline only critical jobs (clear/purge/RunSync) still run.
                if (m_stopping.load() && !j.critical && StoreUtil::NowMs() > m_stopDeadlineMs.load())
                {
                    std::lock_guard<std::mutex> sl(m_statsMtx);
                    ++m_stats.dropped;
                    continue;
                }
                batch.push_back(std::move(j));
            }
        }
        RunBatch(batch);
        batch.clear();
    }
}

void ActivityStore::RunBatch(std::vector<Job>& batch)
{
    if (batch.empty()) return;
    m_ctx.nowMs = StoreUtil::NowMs();
    bool inTxn = false;
    int64_t seqAtTxnStart = m_seq.load();
    uint64_t okJobs = 0, failedJobs = 0;
    std::vector<std::shared_ptr<std::promise<bool>>> pending;   // completions awaiting commit
    m_jobSignals.clear();
    m_batchSignals.clear();

    auto deliver = [this](std::vector<SubjectSignal>& signals)
    {
        std::vector<SubjectSignal> out;
        out.swap(signals);
        for (const SubjectSignal& sig : out)
            for (IWriterSink* s : m_sinks)
            {
                try { s->OnSubjectSignal(m_ctx, sig); }
                catch (...) { WARP_LOG_ERROR("store", "a sink failed to take a subject signal"); }
            }
    };

    auto publishSeq = [this]()
    {
        {
            std::lock_guard<std::mutex> lk(m_seqMtx);
            m_committedSeq = m_seq.load();
        }
        m_seqCv.notify_all();
    };

    auto commit = [&]()
    {
        // Persist the sequence high-water mark with the rows it covers.
        if (inTxn && m_seq.load() > seqAtTxnStart)
        {
            sqlite3_stmt* hw = m_ctx.Stmt("INSERT OR REPLACE INTO meta (key, value) VALUES ('change_seq_hw', ?1);");
            if (hw)
            {
                const std::string v = std::to_string(m_seq.load());
                sqlite3_bind_text(hw, 1, v.c_str(), (int)v.size(), SQLITE_TRANSIENT);
                sqlite3_step(hw);
            }
        }
        // A cached SELECT left on a row keeps a read transaction open past COMMIT (checkpoints would fail).
        for (auto& kv : m_ctx.m_cache)
            if (kv.second) sqlite3_reset(kv.second);
        if (!inTxn) return;
        bool ok = Exec(m_wdb, "COMMIT;");
        if (!ok)
        {
            WARP_LOG_ERROR("store", "COMMIT failed: %s", sqlite3_errmsg(m_wdb));
            Exec(m_wdb, "ROLLBACK;");
            m_seq = seqAtTxnStart;
            m_evidenceDirty = false;
            m_purgeDirty = false;
            m_resetSeq = QueryInt(m_wdb, "SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'reset_seq';", 0);
            if (m_floorsDirty) { m_floors = m_floorsCommitted; m_floorsDirty = false; }
            m_batchSignals.clear();                  // nothing of the batch exists
            m_episodeSummaries.clear();              // may name versions that were rolled back
            for (IWriterSink* s : m_sinks) s->OnRollback(m_ctx);
            std::lock_guard<std::mutex> lk(m_statsMtx);
            ++m_stats.writeErrors;
        }
        else
        {
            if (m_evidenceDirty) { ++m_evidenceEpoch; m_evidenceDirty = false; }
            if (m_purgeDirty) { ++m_purgeGeneration; m_purgeDirty = false; }
            if (m_floorsDirty) { m_floorsCommitted = m_floors; m_floorsDirty = false; }
            publishSeq();
            std::lock_guard<std::mutex> lk(m_statsMtx);
            m_stats.lastCommitUtc = m_ctx.nowMs / 1000;
            ++m_stats.batches;
        }
        for (auto& p : pending) { try { p->set_value(ok); } catch (...) {} }
        pending.clear();
        inTxn = false;
        if (ok) deliver(m_batchSignals);
    };

    auto runJob = [&](Job& j) -> bool
    {
        try { j.fn(m_ctx); return true; }
        catch (const std::exception& e) { WARP_LOG_ERROR("store", "write job failed: %s", e.what()); }
        catch (...) { WARP_LOG_ERROR("store", "write job failed: unknown exception"); }
        return false;
    };

    for (Job& j : batch)
    {
        if (j.noTxn)
        {
            commit();
            bool ok = runJob(j);
            ok ? ++okJobs : ++failedJobs;
            if (ok) deliver(m_jobSignals);          // ran in autocommit mode: already durable
            else m_jobSignals.clear();
            if (m_evidenceDirty) { ++m_evidenceEpoch; m_evidenceDirty = false; }
            publishSeq();
            if (j.done) { try { j.done->set_value(ok); } catch (...) {} }
            continue;
        }
        if (!inTxn)
        {
            inTxn = Exec(m_wdb, "BEGIN IMMEDIATE;");
            seqAtTxnStart = m_seq.load();
            if (!inTxn)
            {
                WARP_LOG_ERROR("store", "BEGIN failed: %s", sqlite3_errmsg(m_wdb));
                ++failedJobs;
                if (j.done) { try { j.done->set_value(false); } catch (...) {} }
                continue;
            }
        }
        // Per-job savepoint: a failing job is rolled back alone instead of poisoning the batch.
        Exec(m_wdb, "SAVEPOINT job;");
        const bool evidenceDirtyBefore = m_evidenceDirty, purgeDirtyBefore = m_purgeDirty;
        bool ok = runJob(j);
        if (ok)
        {
            Exec(m_wdb, "RELEASE job;");
            m_batchSignals.insert(m_batchSignals.end(), std::make_move_iterator(m_jobSignals.begin()),
                                  std::make_move_iterator(m_jobSignals.end()));
            m_jobSignals.clear();
            ++okJobs;
        }
        else
        {
            m_jobSignals.clear();                   // the job's rows were rolled back
            Exec(m_wdb, "ROLLBACK TO job;");
            Exec(m_wdb, "RELEASE job;");
            m_evidenceDirty = evidenceDirtyBefore;
            m_purgeDirty = purgeDirtyBefore;
            m_episodeSummaries.clear();
            for (IWriterSink* s : m_sinks) s->OnRollback(m_ctx);
            ++failedJobs;
        }
        if (j.done)
        {
            if (ok) pending.push_back(j.done);
            else { try { j.done->set_value(false); } catch (...) {} }
        }
    }
    commit();

    std::lock_guard<std::mutex> lk(m_statsMtx);
    m_stats.written += okJobs;
    m_stats.writeErrors += failedJobs;
}

bool ActivityStore::Enqueue(WriteJob job, bool critical)
{
    if (!m_open.load() || m_stopping.load()) return false;
    {
        std::lock_guard<std::mutex> lk(m_qMtx);
        if (!critical && m_queue.size() >= kQueueCapacity)
        {
            std::lock_guard<std::mutex> sl(m_statsMtx);
            ++m_stats.dropped;
            return false;
        }
        Job j;
        j.fn = std::move(job);
        j.critical = critical;
        m_queue.push_back(std::move(j));
    }
    {
        std::lock_guard<std::mutex> sl(m_statsMtx);
        ++m_stats.enqueued;
    }
    m_qCv.notify_one();
    return true;
}

bool ActivityStore::Submit(Job job, DWORD timeoutMs)
{
    if (!m_open.load() || m_stopping.load()) return false;
    auto done = std::make_shared<std::promise<bool>>();
    std::future<bool> fut = done->get_future();
    job.done = done;
    job.critical = true;
    {
        std::lock_guard<std::mutex> lk(m_qMtx);
        m_queue.push_back(std::move(job));
    }
    m_qCv.notify_one();
    if (fut.wait_for(std::chrono::milliseconds(timeoutMs)) != std::future_status::ready)
        return false;
    try { return fut.get(); }
    catch (...) { return false; }
}

bool ActivityStore::RunSync(WriteJob job, DWORD timeoutMs)
{
    Job j;
    j.fn = std::move(job);
    return Submit(std::move(j), timeoutMs);
}

bool ActivityStore::EnqueueRecord(WriteJob job)
{
    return Enqueue(std::move(job), false);
}

// =====================================================================
// Purge floors (writer thread)
// =====================================================================
namespace
{
    // Does purge floor (kind, v) cover a record with these identities? (Time ranges cover every record.)
    bool FloorCovers(int kind, const std::string& v, const std::string& key, const std::string& key2,
                     const std::string& host, const std::string& fileKey, const std::string& fileKey2, bool hashed = false)
    {
        auto equals = [&](const std::string& value) { return !value.empty() && (hashed ? Evidence::Fingerprint(value) == v : value == v); };
        if (hashed)
        {
            if (kind == 1) return equals(key) || equals(key2);
            if (kind == 2)
            {
                if (equals(host)) return true;
                for (auto dot = host.find('.'); dot != std::string::npos; dot = host.find('.', dot + 1))
                    if (equals(host.substr(dot + 1))) return true;
                return false;
            }
            if (kind == 3)
            {
                for (const auto& path : { fileKey, fileKey2 })
                {
                    if (equals(path)) return true;
                    for (auto slash = path.find('\\'); slash != std::string::npos; slash = path.find('\\', slash + 1))
                        if (equals(path.substr(0, slash)) || equals(path.substr(0, slash + 1))) return true;
                }
                return false;
            }
        }
        auto under = [&v](const std::string& k)
        {
            return !k.empty() && k.size() >= v.size() && k.compare(0, v.size(), v) == 0 &&
                   (k.size() == v.size() || v.back() == '\\' || k[v.size()] == '\\');
        };
        switch (kind)
        {
        case 0: return true;
        case 1: return !v.empty() && (key == v || key2 == v);
        case 2:
            return !v.empty() && !host.empty() &&
                   (host == v || (host.size() > v.size() && host[host.size() - v.size() - 1] == '.' &&
                                  host.compare(host.size() - v.size(), v.size(), v) == 0));
        case 3: return !v.empty() && (under(fileKey) || under(fileKey2));
        default: return false;
        }
    }

    // Lowercase host of an http(s) URL, else empty.
    std::string UrlHost(const std::wstring& url)
    {
        const size_t p = url.find(L"://");
        if (p == std::wstring::npos || p > 8) return std::string();
        const size_t s = p + 3;
        const size_t e = url.find_first_of(L"/?#", s);
        std::wstring h = url.substr(s, e == std::wstring::npos ? std::wstring::npos : e - s);
        const size_t at = h.rfind(L'@');
        if (at != std::wstring::npos) h.erase(0, at + 1);
        const size_t colon = h.rfind(L':');
        if (colon != std::wstring::npos && h.find(L']') == std::wstring::npos) h.erase(colon);
        return EntityKey::Key(h);
    }

    const char* const kInsFile =
        "INSERT INTO file_activity (timestamp, action, path, old_path, "
        "source_pid, source_exe, foreground_pid, foreground_exe, ms_since_input, parent_pid, parent_exe, created_window_ms, confidence, "
        "entity_key, event_ms, source, presence, is_dir, origin_url, subject_id, summary_id) "
        "VALUES (?,?,?,?, ?,?,?,?,?,?,?,?,?, ?,?,?,?,?,?,?,?);";
    const char* const kInsLaunch =
        "INSERT INTO app_launch_activity (timestamp, exe_name, exe_path, pid, "
        "source_pid, source_exe, foreground_pid, foreground_exe, ms_since_input, parent_pid, parent_exe, created_window_ms, confidence, "
        "entity_key, event_ms, source, creator_pid, creator_exe, aumid, session_id, subject_id, summary_id) "
        "VALUES (?,?,?,?, ?,?,?,?,?,?,?,?,?, ?,?,?,?,?,?,?,?,?);";
    const char* const kInsBrowse =
        "INSERT INTO browsing_activity (timestamp, browser, title, url, "
        "source_pid, source_exe, foreground_pid, foreground_exe, ms_since_input, parent_pid, parent_exe, created_window_ms, confidence, "
        "entity_key, event_ms, source, host, doc_id, doc_kind, dwell_secs, presence, window_id, subject_id, summary_id) "
        "VALUES (?,?,?,?, ?,?,?,?,?,?,?,?,?, ?,?,?,?,?,?,?,?,?,?,?);";
    const char* const kInsFocus =
        "INSERT INTO app_focus_activity (timestamp, exe_name, exe_path, window_title, duration_secs, "
        "source_pid, source_exe, foreground_pid, foreground_exe, ms_since_input, parent_pid, parent_exe, created_window_ms, confidence, "
        "entity_key, event_ms, source, start_ts, end_ts, active_secs, idle_secs, doc_key, doc_display, doc_type, window_class, desktop_id, aumid, presence, "
        "passive_secs, unknown_secs, doc_resolution, subject_id, summary_id) "
        "VALUES (?,?,?,?,?, ?,?,?,?,?,?,?,?,?, ?,?,?,?,?,?,?,?,?,?,?,?,?,?, ?,?,?,?,?);";
    const char* const kInsPresence = "INSERT INTO presence_interval (start_ts, end_ts, state) VALUES (?,?,?);";
    const char* const kInsClip = "INSERT INTO clipboard_activity (timestamp, event_ms, owner_exe, formats) VALUES (?,?,?,?);";
    const char* const kInsPrint = "INSERT INTO print_activity (timestamp, event_ms, document, printer, pages) VALUES (?,?,?,?,?);";
    const char* const kProcExit =
        "UPDATE app_launch_activity SET exit_ts = ?1, lifetime_secs = MAX(0, ?1 - timestamp) "
        "WHERE id = (SELECT id FROM app_launch_activity WHERE pid = ?2 AND exit_ts IS NULL AND event_ms >= ?3 ORDER BY id DESC LIMIT 1);";

    int64_t EffectiveMs(int64_t ms, int64_t batchNowMs) { return ms > 0 ? ms : batchNowMs; }
}

bool ActivityStore::Suppressed(int64_t ms, const RecordIds& ids) const
{
    for (const PurgeFloor& f : m_floors)
        if (ms >= f.fromMs && ms <= f.toMs && FloorCovers(f.kind, f.value, ids.key, ids.key2, ids.host, ids.fileKey, ids.fileKey2, f.hashed))
            return true;
    return false;
}

std::vector<std::pair<int64_t, int64_t>> ActivityStore::UnpurgedParts(int64_t startMs, int64_t endMs, const RecordIds& ids) const
{
    std::vector<std::pair<int64_t, int64_t>> parts;
    parts.emplace_back(startMs, endMs);
    for (const PurgeFloor& f : m_floors)
    {
        if (parts.empty()) break;
        if (endMs < f.fromMs || startMs > f.toMs) continue;
        if (!FloorCovers(f.kind, f.value, ids.key, ids.key2, ids.host, ids.fileKey, ids.fileKey2, f.hashed)) continue;
        std::vector<std::pair<int64_t, int64_t>> next;
        for (const auto& p : parts)
        {
            if (p.second < f.fromMs || p.first > f.toMs) { next.push_back(p); continue; }
            if (p.first < f.fromMs) next.emplace_back(p.first, f.fromMs - 1);
            if (p.second > f.toMs) next.emplace_back(f.toMs + 1, p.second);
        }
        parts.swap(next);
    }
    return parts;
}

void ActivityStore::AddFloor(WriterContext& w, PurgeFloor f)
{
    if (f.toMs < f.fromMs) return;
    m_floorsDirty = true;
    if (f.kind != 0)
    {
        if (!f.hashed) { f.value = Evidence::Fingerprint(f.value); f.hashed = true; }
        auto st = w.Stmt("INSERT INTO privacy_scope(kind,scope_hash,from_ms,to_ms) VALUES(?,?,?,?) "
            "ON CONFLICT(kind,scope_hash) DO UPDATE SET from_ms=MIN(from_ms,excluded.from_ms),to_ms=MAX(to_ms,excluded.to_ms)");
        if (!st) throw std::runtime_error(sqlite3_errmsg(w.db));
        sqlite3_bind_int(st, 1, f.kind);
        BindText(st, 2, f.value);
        sqlite3_bind_int64(st, 3, f.fromMs);
        sqlite3_bind_int64(st, 4, f.toMs);
        if (sqlite3_step(st) != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(w.db));
        Exec(w.db, "DELETE FROM privacy_scope WHERE (kind,scope_hash) NOT IN "
            "(SELECT kind,scope_hash FROM privacy_scope ORDER BY to_ms DESC LIMIT 64)");
        for (auto& previous : m_floors)
            if (previous.kind == f.kind && previous.hashed && previous.value == f.value)
            {
                previous.fromMs = (std::min)(previous.fromMs, f.fromMs);
                previous.toMs = (std::max)(previous.toMs, f.toMs);
                return;
            }
        size_t scoped = 0;
        for (const PurgeFloor& x : m_floors) if (x.kind != 0) ++scoped;
        if (scoped >= 64)
        {
            for (auto it = m_floors.begin(); it != m_floors.end(); ++it)
                if (it->kind != 0) { m_floors.erase(it); break; }   // the oldest scoped floor
        }
        m_floors.push_back(std::move(f));
        return;
    }
    // Time ranges: merged, newest 64 kept, persisted so a restart (USN journal replay) honors them too.
    std::vector<PurgeFloor> ranges, scopedFloors;
    for (PurgeFloor& x : m_floors) (x.kind == 0 ? ranges : scopedFloors).push_back(std::move(x));
    ranges.push_back(std::move(f));
    std::sort(ranges.begin(), ranges.end(), [](const PurgeFloor& l, const PurgeFloor& r) { return l.fromMs < r.fromMs; });
    std::vector<PurgeFloor> merged;
    for (PurgeFloor& r : ranges)
    {
        if (!merged.empty() && r.fromMs <= merged.back().toMs + 1)
            merged.back().toMs = (std::max)(merged.back().toMs, r.toMs);
        else
            merged.push_back(std::move(r));
    }
    if (merged.size() > 64) merged.erase(merged.begin(), merged.end() - 64);
    std::string v;
    for (const PurgeFloor& r : merged) v += std::to_string(r.fromMs) + ":" + std::to_string(r.toMs) + " ";
    m_floors = std::move(merged);
    for (PurgeFloor& x : scopedFloors) m_floors.push_back(std::move(x));
    sqlite3_stmt* st = w.Stmt("INSERT OR REPLACE INTO meta (key, value) VALUES ('purged_ranges', ?1);");
    if (st) { BindText(st, 1, v); sqlite3_step(st); }
}

void ActivityStore::LoadFloors()
{
    m_floors.clear();
    m_floorsCommitted.clear();
    m_floorsDirty = false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(m_wdb, "SELECT value FROM meta WHERE key = 'purged_ranges';", -1, &st, nullptr) != SQLITE_OK) return;
    std::string v;
    if (sqlite3_step(st) == SQLITE_ROW) v = ColU(st, 0);
    sqlite3_finalize(st);
    size_t pos = 0;
    while (pos < v.size())
    {
        size_t sp = v.find(' ', pos);
        if (sp == std::string::npos) sp = v.size();
        const std::string item = v.substr(pos, sp - pos);
        pos = sp + 1;
        const size_t colon = item.find(':');
        if (colon == std::string::npos) continue;
        PurgeFloor f;
        f.fromMs = std::strtoll(item.c_str(), nullptr, 10);
        f.toMs = std::strtoll(item.c_str() + colon + 1, nullptr, 10);
        if (f.toMs >= f.fromMs) m_floors.push_back(std::move(f));
    }
    if (sqlite3_prepare_v2(m_wdb, "SELECT kind,scope_hash,from_ms,to_ms FROM privacy_scope ORDER BY to_ms", -1, &st, nullptr) == SQLITE_OK)
    {
        while (sqlite3_step(st) == SQLITE_ROW)
            m_floors.push_back({ sqlite3_column_int(st, 0), ColU(st, 1), sqlite3_column_int64(st, 2), sqlite3_column_int64(st, 3), true });
        sqlite3_finalize(st);
    }
    m_floorsCommitted = m_floors;
}

// =====================================================================
// Typed records
// =====================================================================
bool ActivityStore::RecordFile(FileEventRecord r)
{
    Evidence::Prepare(r.ctx.evidence);
    if (r.ctx.evidence.replayed) r.presence = "unknown";
    // Password-protected and encrypted documents are never recorded: known ones are dropped here, and an
    // encrypted Office file seen for the first time is withheld before anything about it is written.
    if (!r.isDir)
    {
        if (IsWithheld(EntityKey::FileKey(r.path)) || (!r.oldPath.empty() && IsWithheld(EntityKey::FileKey(r.oldPath)))) return true;
        if (r.action != L"DELETE" && LooksProtected(r.path))
        {
            const std::string key = EntityKey::FileKey(r.path);
            return Enqueue([this, key](WriterContext& w) { DoWithhold(w, key, "encrypted_package"); }, true);
        }
    }
    return EnqueueRecord([this, r = std::move(r)](WriterContext& w)
    {
        sqlite3_stmt* st = w.Stmt(kInsFile);
        if (!st) return;
        int64_t ms = EffectiveMs(r.eventMs, w.nowMs);
        const std::string key = EntityKey::FileKey(r.path);
        if (!r.isDir && IsWithheld(key)) return;   // withheld after this record was queued
        if (!m_floors.empty())
        {
            RecordIds ids;
            ids.key = key;
            ids.fileKey = key;
            if (!r.oldPath.empty()) ids.key2 = ids.fileKey2 = EntityKey::FileKey(r.oldPath);
            ids.host = UrlHost(r.originUrl);
            if (Suppressed(ms, ids)) return;   // reported after a purge of that time or item
            if (!r.ctx.evidence.cloudUrl.empty())
            {
                ids.host = UrlHost(EntityKey::FromUtf8(r.ctx.evidence.cloudUrl));
                if (Suppressed(ms, ids)) return;
            }
        }
        if (EvidenceExists(w, r.ctx.evidence)) return;

        // Subject: documents and images only. Explicit opens and attributed edits create the subject;
        // any other file event is linked only when the subject already exists.
        SubjectSignal sig;
        sig.subject = SubjectForFile(r.path, r.isDir);
        // A Recent-items / MRU entry without its own open time says only that the file was used at SOME
        // point: it is not activity at the poll time, so it neither creates nor engages a subject.
        if (r.ctx.evidence.timestampKind == "recency_observation") sig.subject = SubjectRef();
        const bool explicitOpen = r.action == L"OPEN" && (r.source == L"recent" || r.source == L"mru" || r.source == L"shell");
        const bool attributedEdit = (r.action == L"MODIFY" || r.action == L"CREATE") && r.ctx.evidence.actorQuality >= .5 &&
                                    !r.ctx.evidence.replayed;
        sig.signal = r.action == L"OPEN" ? SubjectSignal::Open : (r.action == L"MODIFY" || r.action == L"CREATE") ? SubjectSignal::Edit : SubjectSignal::Other;
        sig.qualified = (explicitOpen || attributedEdit) && r.ctx.evidence.redaction == "none";
        sig.eventMs = ms;
        sig.app = r.ctx.sourceExe;
        int64_t summaryId = 0;
        if (!sig.subject.kind.empty())
        {
            if (sig.qualified) sig.subjectId = UpsertSubject(w, sig.subject, ms, summaryId, sig.created, sig.state);
            else
            {
                SubjectInfo existing;
                auto q = w.Stmt("SELECT id, current_summary_id, state FROM subject WHERE key=?1");
                BindText(q, 1, sig.subject.key);
                if (sqlite3_step(q) == SQLITE_ROW)
                {
                    sig.subjectId = sqlite3_column_int64(q, 0);
                    summaryId = sqlite3_column_int64(q, 1);
                    sig.state = ColU(q, 2);
                }
                sqlite3_reset(q);
            }
        }
        sig.currentSummaryId = summaryId;

        st = w.Stmt(kInsFile);
        sqlite3_bind_int64(st, 1, ms / 1000);
        BindText(st, 2, r.action);
        BindText(st, 3, r.path);
        BindText(st, 4, r.oldPath);
        BindEventContext(st, 5, r.ctx);
        BindText(st, 14, key);
        sqlite3_bind_int64(st, 15, ms);
        BindText(st, 16, r.source);
        BindText(st, 17, r.presence);
        sqlite3_bind_int(st, 18, r.isDir ? 1 : 0);
        BindText(st, 19, r.originUrl);
        BindId(st, 20, sig.subjectId);
        BindId(st, 21, summaryId);
        if (sqlite3_step(st) != SQLITE_DONE)
            throw std::runtime_error(sqlite3_errmsg(w.db));
        const int64_t rowId = sqlite3_last_insert_rowid(w.db);
        FileEventRecord copy = r;
        copy.eventMs = ms;
        ResolveArtifact(w, copy);
        PersistEvidence(w, "file", rowId, ms, copy.ctx.evidence);
        RelateFile(w, copy);
        if (sig.subjectId) SignalSubject(w, std::move(sig));
    });
}

bool ActivityStore::RecordLaunch(LaunchEventRecord r)
{
    Evidence::Prepare(r.ctx.evidence);
    return EnqueueRecord([this, r = std::move(r)](WriterContext& w)
    {
        int64_t ms = EffectiveMs(r.eventMs, w.nowMs);
        const std::string key = StoreUtil::AppEntityKey(r.exePath, r.aumid);
        if (!m_floors.empty())
        {
            RecordIds ids;
            ids.key = key;
            if (Suppressed(ms, ids)) return;
        }
        if (EvidenceExists(w, r.ctx.evidence)) return;
        SubjectSignal sig;
        sig.subject = SubjectForApp(r.exePath, r.aumid, r.exeName);
        sig.signal = SubjectSignal::Launch;
        sig.qualified = r.ctx.confidence >= .5 && r.ctx.evidence.redaction == "none";
        sig.eventMs = ms;
        sig.app = r.exePath;
        int64_t summaryId = 0;
        if (!sig.subject.kind.empty() && sig.qualified)
            sig.subjectId = UpsertSubject(w, sig.subject, ms, summaryId, sig.created, sig.state);
        sig.currentSummaryId = summaryId;

        sqlite3_stmt* st = w.Stmt(kInsLaunch);
        if (!st) return;
        sqlite3_bind_int64(st, 1, ms / 1000);
        BindText(st, 2, r.exeName);
        BindText(st, 3, r.exePath);
        sqlite3_bind_int64(st, 4, r.pid);
        BindEventContext(st, 5, r.ctx);
        BindText(st, 14, key);
        sqlite3_bind_int64(st, 15, ms);
        BindText(st, 16, std::string("etw"));
        if (r.creatorPid) sqlite3_bind_int64(st, 17, r.creatorPid); else sqlite3_bind_null(st, 17);
        BindText(st, 18, r.creatorExe);
        BindText(st, 19, r.aumid);
        sqlite3_bind_int64(st, 20, r.sessionId);
        BindId(st, 21, sig.subjectId);
        BindId(st, 22, summaryId);
        if (sqlite3_step(st) != SQLITE_DONE)
            throw std::runtime_error(sqlite3_errmsg(w.db));
        PersistEvidence(w, "launch", sqlite3_last_insert_rowid(w.db), ms, r.ctx.evidence);
        if (sig.subjectId) SignalSubject(w, std::move(sig));
    });
}

bool ActivityStore::RecordProcessExit(ProcessExitRecord r)
{
    return EnqueueRecord([this, r](WriterContext& w)
    {
        sqlite3_stmt* st = w.Stmt(kProcExit);
        if (!st) return;
        int64_t ms = EffectiveMs(r.eventMs, w.nowMs);
        if (!m_floors.empty() && Suppressed(ms, RecordIds{})) return;
        sqlite3_bind_int64(st, 1, ms / 1000);
        sqlite3_bind_int64(st, 2, r.pid);
        sqlite3_bind_int64(st, 3, r.startMs > 0 ? r.startMs - 5000 : 0);
        sqlite3_step(st);
    });
}

bool ActivityStore::RecordBrowse(BrowseEventRecord r)
{
    Evidence::Prepare(r.ctx.evidence);
    return EnqueueRecord([this, r = std::move(r)](WriterContext& w)
    {
        int64_t ms = EffectiveMs(r.eventMs, w.nowMs);
        const std::string key = StoreUtil::WebEntityKey(r.url, r.docId, r.title);
        if (!m_floors.empty())
        {
            RecordIds ids;
            ids.key = key;
            ids.host = r.host.empty() ? UrlHost(r.url) : EntityKey::Key(r.host);
            if (Suppressed(ms, ids)) return;
        }
        if (EvidenceExists(w, r.ctx.evidence)) return;
        SubjectSignal sig;
        sig.subject = SubjectForPage(r.url, r.docId, r.title, r.host);
        sig.signal = SubjectSignal::Visit;
        sig.qualified = !r.url.empty() && r.ctx.evidence.redaction == "none";
        sig.eventMs = ms;
        sig.app = r.browser;
        int64_t summaryId = 0;
        if (!sig.subject.kind.empty() && sig.qualified)
            sig.subjectId = UpsertSubject(w, sig.subject, ms, summaryId, sig.created, sig.state);
        sig.currentSummaryId = summaryId;

        sqlite3_stmt* st = w.Stmt(kInsBrowse);
        if (!st) return;
        sqlite3_bind_int64(st, 1, ms / 1000);
        BindText(st, 2, r.browser);
        BindText(st, 3, r.title);
        BindText(st, 4, r.url);
        BindEventContext(st, 5, r.ctx);
        BindText(st, 14, key);
        sqlite3_bind_int64(st, 15, ms);
        BindText(st, 16, r.source);
        BindText(st, 17, r.host);
        BindText(st, 18, r.docId);
        BindText(st, 19, r.docKind);
        sqlite3_bind_int(st, 20, r.dwellSecs);
        BindText(st, 21, r.presence);
        if (r.windowId) sqlite3_bind_int64(st, 22, r.windowId); else sqlite3_bind_null(st, 22);
        BindId(st, 23, sig.subjectId);
        BindId(st, 24, summaryId);
        if (sqlite3_step(st) != SQLITE_DONE)
            throw std::runtime_error(sqlite3_errmsg(w.db));
        PersistEvidence(w, "browse", sqlite3_last_insert_rowid(w.db), ms, r.ctx.evidence);
        if (sig.subjectId) SignalSubject(w, std::move(sig));
    });
}

bool ActivityStore::RecordFocus(FocusEventRecord r)
{
    Evidence::Prepare(r.ctx.evidence);
    // Time spent in a password-protected or encrypted document is not recorded at all (not even as the app).
    if (r.docType == "file" && !r.docKey.empty())
    {
        if (IsWithheld(r.docKey)) return true;
        if (!r.docDisplay.empty() && LooksProtected(r.docDisplay))
        {
            const std::string key = r.docKey;
            return Enqueue([this, key](WriterContext& w) { DoWithhold(w, key, "encrypted_package"); }, true);
        }
    }
    // A window not matched to its file whose title names a withheld document.
    if (r.docKey.empty() && IsWithheldTitle(r.exeName, r.windowTitle)) return true;
    return EnqueueRecord([this, r = std::move(r)](WriterContext& w)
    {
        auto insert = [this, &w](FocusEventRecord f, int64_t startMs, int64_t endMs)
        {
            if (f.docType == "file" && !f.docKey.empty() && IsWithheld(f.docKey)) return;
            int64_t priorActiveMs = 0;      // active time of the episode's earlier rows
            bool priorRows = false;
            if (!f.ctx.evidence.episodeId.empty())
            {
                auto previous = w.Stmt("SELECT MAX(end_ms), COALESCE(SUM(MAX(COALESCE(active_ms, 0), 0)), 0), COUNT(*) "
                                       "FROM activity_episode WHERE episode_id=?1");
                BindText(previous, 1, f.ctx.evidence.episodeId);
                int64_t prior = 0;
                if (sqlite3_step(previous) == SQLITE_ROW)
                {
                    prior = sqlite3_column_int64(previous, 0);
                    priorActiveMs = sqlite3_column_int64(previous, 1);
                    priorRows = sqlite3_column_int64(previous, 2) > 0;
                }
                sqlite3_reset(previous);
                if (prior > startMs)
                {
                    if (prior >= endMs) return;
                    f.activeSecs = Attention::Clip(f.activeSecs, startMs, endMs, prior, endMs);
                    f.passiveSecs = Attention::Clip(f.passiveSecs, startMs, endMs, prior, endMs);
                    f.idleSecs = Attention::Clip(f.idleSecs, startMs, endMs, prior, endMs);
                    startMs = prior;
                }
            }
            if (startMs != f.startMs || endMs != f.endMs)
                f.ctx.evidence.id += ":" + std::to_string(startMs) + ":" + std::to_string(endMs);
            if (EvidenceExists(w, f.ctx.evidence)) return;
            int duration = (int)((std::max)(int64_t(0), endMs - startMs) / 1000);
            f.activeSecs = f.activeSecs < 0 ? -1 : (std::min)(duration, f.activeSecs);
            int remaining = duration - (std::max)(0, f.activeSecs);
            f.passiveSecs = (std::max)(0, (std::min)(remaining, f.passiveSecs));
            remaining -= f.passiveSecs;
            f.idleSecs = (std::max)(0, (std::min)(remaining, f.idleSecs));
            f.unknownSecs = remaining - f.idleSecs;
            if (f.docResolution == "ambiguous" || f.docResolution == "withheld" || f.docResolution == "excluded" ||
                f.ctx.evidence.redaction != "none")
            {
                f.docKey.clear();
                f.docDisplay.clear();
                f.docType.clear();
                if (f.docResolution != "ambiguous" || f.ctx.evidence.redaction != "none") f.windowTitle.clear();
            }
            if (f.docKey.empty() && IsWithheldTitle(f.exeName, f.windowTitle)) return;   // withheld after it was queued

            // Subject: the resolved document / image / page; else the window, when its title names what it shows (a chat,
            // a folder, a message) and the episode has had some attention; else the app itself.
            SubjectSignal sig;
            bool windowSubject = false;
            if (!f.docKey.empty() && f.docType == "file")
            {
                sig.subject = SubjectForFile(f.docDisplay.empty() ? EntityKey::FromUtf8(f.docKey) : f.docDisplay, false);
                if (!sig.subject.kind.empty()) sig.subject.key = f.docKey;   // the key FocusTracker resolved
            }
            else if (!f.docKey.empty() && (f.docType == "url" || f.docType == "webdoc"))
            {
                sig.subject.key = f.docKey;
                sig.subject.kind = "web";
                sig.subject.locator = f.docDisplay;
                sig.subject.host = EntityKey::FromUtf8(UrlHost(f.docDisplay));
            }
            const int64_t episodeActiveSecs = priorActiveMs / 1000 + (std::max)(0, f.activeSecs);
            if (sig.subject.kind.empty())
            {
                sig.subject = SubjectForApp(f.exePath, f.aumid, f.exeName);
                if (!sig.subject.kind.empty() && f.ctx.evidence.redaction == "none" && !f.windowTitle.empty() &&
                    episodeActiveSecs >= kAppWindowMinActiveSecs)
                {
                    SubjectRef window = SubjectForAppWindow(f.exePath, f.aumid, f.exeName, f.windowTitle);
                    if (!window.kind.empty())
                    {
                        sig.subject = std::move(window);
                        windowSubject = true;
                    }
                }
            }
            sig.signal = SubjectSignal::Focus;
            sig.activeSecs = (std::max)(0, f.activeSecs);
            // A window subject is qualified by its episode's attention, which this row may complete with a few seconds.
            sig.qualified = (windowSubject || f.activeSecs >= 2) && f.ctx.evidence.redaction == "none";
            sig.eventMs = endMs;
            sig.app = f.exePath;
            int64_t summaryId = 0;
            if (!sig.subject.kind.empty())
            {
                if (sig.qualified) sig.subjectId = UpsertSubject(w, sig.subject, endMs, summaryId, sig.created, sig.state);
                else
                {
                    auto q = w.Stmt("SELECT id, current_summary_id, state FROM subject WHERE key=?1");
                    BindText(q, 1, sig.subject.key);
                    if (sqlite3_step(q) == SQLITE_ROW)
                    {
                        sig.subjectId = sqlite3_column_int64(q, 0);
                        summaryId = sqlite3_column_int64(q, 1);
                        sig.state = ColU(q, 2);
                    }
                    sqlite3_reset(q);
                }
            }
            sig.currentSummaryId = summaryId;
            int64_t rowSummaryId = summaryId;
            if (sig.subjectId && windowSubject && priorRows && priorActiveMs / 1000 < kAppWindowMinActiveSecs)
            {
                // The episode just became a window subject: its earlier rows (still under the app) move with it.
                auto move = w.Stmt("UPDATE app_focus_activity SET subject_id = ?1, summary_id = ?2 WHERE id IN "
                                   "(SELECT raw_id FROM activity_episode WHERE kind = 'focus' AND episode_id = ?3) "
                                   "AND subject_id IS NOT NULL AND subject_id <> ?1;");
                if (move)
                {
                    sqlite3_bind_int64(move, 1, sig.subjectId);
                    if (summaryId) sqlite3_bind_int64(move, 2, summaryId); else sqlite3_bind_null(move, 2);
                    BindText(move, 3, f.ctx.evidence.episodeId);
                    if (sqlite3_step(move) != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(w.db));
                    sqlite3_reset(move);
                }
            }
            else if (sig.subjectId && sig.subject.kind == "app" && sig.subject.context.empty())
            {
                // An app whose title names only the app: what this episode's window showed is a version of this visit.
                // It may have been written (or matched to an earlier visit's) before any of the episode's rows was
                // stored; otherwise the later rows take the link of the earlier ones.
                int64_t visit = EpisodeSummaryFor(w, f.ctx.evidence.episodeId, sig.subjectId);
                if (!visit && priorRows)
                {
                    auto inherit = w.Stmt("SELECT f.summary_id FROM activity_episode e JOIN app_focus_activity f ON f.id = e.raw_id "
                                          "JOIN subject_summary m ON m.id = f.summary_id WHERE e.episode_id = ?1 AND e.kind = 'focus' "
                                          "AND f.subject_id = ?2 AND COALESCE(m.content_sketch, '') <> '' ORDER BY e.revision DESC LIMIT 1;");
                    if (inherit)
                    {
                        BindText(inherit, 1, f.ctx.evidence.episodeId);
                        sqlite3_bind_int64(inherit, 2, sig.subjectId);
                        if (sqlite3_step(inherit) == SQLITE_ROW) visit = sqlite3_column_int64(inherit, 0);
                        sqlite3_reset(inherit);
                    }
                }
                if (visit) rowSummaryId = visit;
            }

            sqlite3_stmt* st = w.Stmt(kInsFocus);
            if (!st) return;
            sqlite3_bind_int64(st, 1, endMs / 1000);
            BindText(st, 2, f.exeName);
            BindText(st, 3, f.exePath);
            sqlite3_bind_text(st, 4, W2U(f.windowTitle).c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 5, duration);
            BindEventContext(st, 6, f.ctx);
            BindText(st, 15, StoreUtil::AppEntityKey(f.exePath, f.aumid));
            sqlite3_bind_int64(st, 16, endMs);
            BindText(st, 17, std::string("focus"));
            sqlite3_bind_int64(st, 18, startMs / 1000);
            sqlite3_bind_int64(st, 19, endMs / 1000);
            if (f.activeSecs < 0) sqlite3_bind_null(st, 20);
            else sqlite3_bind_int(st, 20, f.activeSecs);
            sqlite3_bind_int(st, 21, f.idleSecs);
            BindText(st, 22, f.docKey);
            BindText(st, 23, f.docDisplay);
            BindText(st, 24, f.docType);
            BindText(st, 25, f.windowClass);
            BindText(st, 26, f.desktopId);
            BindText(st, 27, f.aumid);
            BindText(st, 28, f.presence);
            sqlite3_bind_int(st, 29, f.passiveSecs);
            sqlite3_bind_int(st, 30, f.unknownSecs);
            BindText(st, 31, f.docResolution);
            BindId(st, 32, sig.subjectId);
            BindId(st, 33, rowSummaryId);
            if (sqlite3_step(st) != SQLITE_DONE)
                throw std::runtime_error(sqlite3_errmsg(w.db));
            const int64_t rowId = sqlite3_last_insert_rowid(w.db);
            f.ctx.evidence.resolution = f.docResolution;
            PersistEvidence(w, "focus", rowId, endMs, f.ctx.evidence);
            EpisodeRecord episode;
            episode.id = f.ctx.evidence.episodeId.empty() ? f.ctx.evidence.id : f.ctx.evidence.episodeId;
            episode.kind = "focus";
            episode.revision = f.ctx.evidence.revision;
            episode.startMs = startMs;
            episode.endMs = endMs;
            episode.entityKey = f.docKey;
            episode.appKey = StoreUtil::AppEntityKey(f.exePath, f.aumid);
            episode.display = f.docDisplay;
            episode.title = f.windowTitle;
            episode.exposureMs = (std::max)(int64_t(0), endMs - startMs);
            episode.activeMs = f.activeSecs < 0 ? -1 : int64_t(f.activeSecs) * 1000;
            episode.passiveMs = int64_t(f.passiveSecs) * 1000;
            episode.idleMs = int64_t(f.idleSecs) * 1000;
            episode.unknownMs = episode.exposureMs - (std::max)(int64_t(0), episode.activeMs) - episode.passiveMs - episode.idleMs;
            episode.evidence = f.ctx.evidence;
            episode.state = f.presence;
            PersistEpisode(w, episode, rowId);
            FocusEventRecord copy = f;
            copy.endMs = endMs;
            copy.startMs = startMs;
            RelateFocus(w, copy);
            if (sig.subjectId) SignalSubject(w, std::move(sig));
        };

        const int64_t endMs = EffectiveMs(r.endMs, w.nowMs);
        const int64_t startMs = r.startMs > 0 ? r.startMs : endMs;
        if (m_floors.empty())
        {
            insert(r, startMs, endMs);
            return;
        }
        RecordIds ids;
        ids.key = StoreUtil::AppEntityKey(r.exePath, r.aumid);
        ids.key2 = r.docKey;
        if (r.docType == "file") ids.fileKey = r.docKey;
        else ids.host = UrlHost(r.docDisplay);
        if (startMs > endMs)                           // malformed interval: judged by its end
        {
            if (!Suppressed(endMs, ids)) insert(r, startMs, endMs);
            return;
        }
        const std::vector<std::pair<int64_t, int64_t>> parts = UnpurgedParts(startMs, endMs, ids);
        if (parts.size() == 1 && parts[0].first == startMs && parts[0].second == endMs)
        {
            insert(r, startMs, endMs);
            return;
        }
        // A session that was still open during a purge keeps only its parts outside what was purged.
        for (const auto& p : parts)
        {
            FocusEventRecord piece = r;
            piece.activeSecs = Attention::Clip(r.activeSecs, startMs, endMs, p.first, p.second);
            piece.idleSecs = Attention::Clip(r.idleSecs, startMs, endMs, p.first, p.second);
            piece.passiveSecs = Attention::Clip(r.passiveSecs, startMs, endMs, p.first, p.second);
            piece.unknownSecs = Attention::Clip(r.unknownSecs, startMs, endMs, p.first, p.second);
            insert(piece, p.first, p.second);
        }
    });
}

bool ActivityStore::RecordPresence(PresenceRecord r)
{
    Evidence::Prepare(r.evidence);
    return EnqueueRecord([this, r](WriterContext& w)
    {
        const int64_t endMs = EffectiveMs(r.endMs, w.nowMs);
        std::vector<std::pair<int64_t, int64_t>> parts;
        if (m_floors.empty())
            parts.emplace_back(r.startMs, endMs);
        else if (r.startMs > endMs)
        {
            if (!Suppressed(endMs, RecordIds{})) parts.emplace_back(r.startMs, endMs);
        }
        else
            parts = UnpurgedParts(r.startMs, endMs, RecordIds{});
        for (const auto& p : parts)
        {
            ObservationEvidence evidence = r.evidence;
            if (p.first != r.startMs || p.second != endMs)
                evidence.id += ":" + std::to_string(p.first) + ":" + std::to_string(p.second);
            if (EvidenceExists(w, evidence)) continue;
            sqlite3_stmt* st = w.Stmt(kInsPresence);
            if (!st) return;
            sqlite3_bind_int64(st, 1, p.first / 1000);
            sqlite3_bind_int64(st, 2, p.second / 1000);
            BindText(st, 3, r.state);
            if (sqlite3_step(st) != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(w.db));
            const int64_t rowId = sqlite3_last_insert_rowid(w.db);
            PersistEvidence(w, "presence", rowId, p.second, evidence);
            EpisodeRecord episode;
            episode.id = evidence.episodeId.empty() ? evidence.id : evidence.episodeId;
            episode.kind = "presence";
            episode.revision = evidence.revision;
            episode.startMs = p.first;
            episode.endMs = p.second;
            episode.state = r.state;
            episode.exposureMs = (std::max)(int64_t(0), p.second - p.first);
            episode.activeMs = r.state == "active" ? episode.exposureMs : 0;
            episode.passiveMs = r.state == "passive" ? episode.exposureMs : 0;
            episode.idleMs = r.state == "away" || r.state == "locked" || r.state == "asleep" ? episode.exposureMs : 0;
            episode.unknownMs = episode.exposureMs - episode.activeMs - episode.passiveMs - episode.idleMs;
            episode.evidence = evidence;
            PersistEpisode(w, episode, rowId);
        }
    });
}

bool ActivityStore::RecordClipboard(ClipboardRecord r)
{
    return EnqueueRecord([this, r](WriterContext& w)
    {
        sqlite3_stmt* st = w.Stmt(kInsClip);
        if (!st) return;
        int64_t ms = EffectiveMs(r.eventMs, w.nowMs);
        if (!m_floors.empty() && Suppressed(ms, RecordIds{})) return;
        sqlite3_bind_int64(st, 1, ms / 1000);
        sqlite3_bind_int64(st, 2, ms);
        BindText(st, 3, r.ownerExe);
        BindText(st, 4, r.formats);
        sqlite3_step(st);
    });
}

bool ActivityStore::RecordPrint(PrintRecord r)
{
    return EnqueueRecord([this, r](WriterContext& w)
    {
        sqlite3_stmt* st = w.Stmt(kInsPrint);
        if (!st) return;
        int64_t ms = EffectiveMs(r.eventMs, w.nowMs);
        if (!m_floors.empty() && Suppressed(ms, RecordIds{})) return;
        sqlite3_bind_int64(st, 1, ms / 1000);
        sqlite3_bind_int64(st, 2, ms);
        BindText(st, 3, r.document);
        BindText(st, 4, r.printer);
        sqlite3_bind_int64(st, 5, r.pages);
        sqlite3_step(st);
    });
}

// =====================================================================
// Reads
// =====================================================================
ActivityStore::ReadLease& ActivityStore::ReadLease::operator=(ReadLease&& o) noexcept
{
    if (this != &o)
    {
        if (m_store && m_db) m_store->ReleaseReader(m_db);
        m_store = o.m_store;
        m_db = o.m_db;
        o.m_store = nullptr;
        o.m_db = nullptr;
    }
    return *this;
}

ActivityStore::ReadLease::~ReadLease()
{
    if (m_store && m_db) m_store->ReleaseReader(m_db);
}

ActivityStore::ReadLease ActivityStore::AcquireReader(DWORD timeoutMs)
{
    std::unique_lock<std::mutex> lk(m_readMtx);
    if (!m_readCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] { return !m_freeReaders.empty() || !m_open.load(); }))
        return ReadLease();
    if (!m_open.load() || m_freeReaders.empty())
        return ReadLease();
    sqlite3* db = m_freeReaders.back();
    m_freeReaders.pop_back();
    return ReadLease(this, db);
}

void ActivityStore::ReleaseReader(sqlite3* db)
{
    {
        std::lock_guard<std::mutex> lk(m_readMtx);
        // A lease returned after Close() stopped waiting for it refers to a closed connection.
        if (std::find(m_readers.begin(), m_readers.end(), db) != m_readers.end())
            m_freeReaders.push_back(db);
    }
    m_readCv.notify_all();
}

namespace
{
    // Common bindings: ?1 start, ?2 end, ?3 beforeId (0 = none), ?4 minConfidence, ?5 limit (-1 = all)
    void BindRange(sqlite3_stmt* st, int64_t startUtc, int64_t endUtc, int64_t beforeId, double minConf, int limit)
    {
        sqlite3_bind_int64(st, 1, startUtc);
        sqlite3_bind_int64(st, 2, endUtc > 0 ? endUtc : INT64_MAX);
        sqlite3_bind_int64(st, 3, beforeId);
        sqlite3_bind_double(st, 4, minConf);
        sqlite3_bind_int(st, 5, limit > 0 ? limit : -1);
    }
}

std::vector<FileActivity> ActivityStore::QueryFiles(int64_t startUtc, int64_t endUtc, int limit, int64_t beforeId, double minConfidence, sqlite3* snapshot, int64_t asOfMs, bool searchOnly)
{
    std::vector<FileActivity> out;
    ReadLease rl = snapshot ? ReadLease() : AcquireReader();
    sqlite3* db = snapshot ? snapshot : rl.get();
    if (!db) return out;
    const std::string sql =
        "SELECT id, timestamp, COALESCE(event_ms, timestamp * 1000), action, path, old_path, COALESCE(source, 'etw'), source_exe, entity_key, "
        "COALESCE(confidence, 1.0), COALESCE(is_dir, 0), origin_url, "
        "(SELECT payload FROM observation WHERE kind='file' AND row_id=file_activity.id) FROM file_activity "
        "WHERE timestamp >= ?1 AND timestamp <= ?2 AND COALESCE(confidence, 1.0) >= ?4 " +
        std::string(searchOnly ?
            "AND COALESCE(is_dir,0)=0 AND ((action='OPEN' AND source IN ('recent','mru','shell')) OR action='DOWNLOAD' "
            "OR (action IN ('CREATE','MODIFY') AND EXISTS(SELECT 1 FROM observation p WHERE p.kind='file' "
            "AND p.row_id=file_activity.id AND json_extract(p.payload,'$.actor_quality')>=0.5))) "
            "AND EXISTS(SELECT 1 FROM observation p WHERE p.kind='file' AND p.row_id=file_activity.id "
            "AND json_extract(p.payload,'$.replayed')=0 AND json_extract(p.payload,'$.redaction')='none' "
            "AND json_extract(p.payload,'$.timestamp_kind')!='recency_observation') " : "") +
        "AND NOT EXISTS(SELECT 1 FROM observation WHERE kind='file' AND row_id=file_activity.id AND received_ms>?6) "
        "AND (?3 = 0 OR timestamp < (SELECT timestamp FROM file_activity WHERE id = ?3) "
        "     OR (timestamp = (SELECT timestamp FROM file_activity WHERE id = ?3) AND id < ?3)) "
        "ORDER BY timestamp DESC, id DESC LIMIT ?5;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
    { if (snapshot) throw std::runtime_error(sqlite3_errmsg(db)); return out; }
    BindRange(st, startUtc, endUtc, beforeId, minConfidence, limit);
    sqlite3_bind_int64(st, 6, asOfMs);
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        FileActivity f;
        f.id = sqlite3_column_int64(st, 0);
        f.timestampUtc = sqlite3_column_int64(st, 1);
        f.eventMs = sqlite3_column_int64(st, 2);
        f.action = ColW(st, 3);
        f.path = ColW(st, 4);
        f.oldPath = ColW(st, 5);
        f.source = ColW(st, 6);
        f.sourceExe = ColW(st, 7);
        f.entityKey = ColU(st, 8);
        f.confidence = sqlite3_column_double(st, 9);
        f.isDir = sqlite3_column_int(st, 10) != 0;
        f.originUrl = ColW(st, 11);
        f.evidence = Evidence::Parse(ColU(st, 12));
        out.push_back(std::move(f));
    }
    sqlite3_finalize(st);
    return out;
}

std::vector<AppLaunchActivity> ActivityStore::QueryLaunches(int64_t startUtc, int64_t endUtc, int limit, int64_t beforeId, double minConfidence, sqlite3* snapshot, int64_t asOfMs)
{
    std::vector<AppLaunchActivity> out;
    ReadLease rl = snapshot ? ReadLease() : AcquireReader();
    sqlite3* db = snapshot ? snapshot : rl.get();
    if (!db) return out;
    const char* sql =
        "SELECT id, timestamp, exe_name, exe_path, pid, creator_exe, aumid, COALESCE(confidence, 1.0), COALESCE(event_ms,timestamp*1000), "
        "(SELECT payload FROM observation WHERE kind='launch' AND row_id=app_launch_activity.id) FROM app_launch_activity "
        "WHERE timestamp >= ?1 AND timestamp <= ?2 AND COALESCE(confidence, 1.0) >= ?4 "
        "AND NOT EXISTS(SELECT 1 FROM observation WHERE kind='launch' AND row_id=app_launch_activity.id AND received_ms>?6) "
        "AND (?3 = 0 OR timestamp < (SELECT timestamp FROM app_launch_activity WHERE id = ?3) "
        "     OR (timestamp = (SELECT timestamp FROM app_launch_activity WHERE id = ?3) AND id < ?3)) "
        "ORDER BY timestamp DESC, id DESC LIMIT ?5;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK)
    { if (snapshot) throw std::runtime_error(sqlite3_errmsg(db)); return out; }
    BindRange(st, startUtc, endUtc, beforeId, minConfidence, limit);
    sqlite3_bind_int64(st, 6, asOfMs);
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        AppLaunchActivity a;
        a.id = sqlite3_column_int64(st, 0);
        a.timestampUtc = sqlite3_column_int64(st, 1);
        a.exeName = ColW(st, 2);
        a.exePath = ColW(st, 3);
        a.pid = (DWORD)sqlite3_column_int64(st, 4);
        a.creatorExe = ColW(st, 5);
        a.aumid = ColW(st, 6);
        a.confidence = sqlite3_column_double(st, 7);
        a.eventMs = sqlite3_column_int64(st, 8);
        a.evidence = Evidence::Parse(ColU(st, 9));
        out.push_back(std::move(a));
    }
    sqlite3_finalize(st);
    return out;
}

std::vector<BrowsingActivity> ActivityStore::QueryBrowsing(int64_t startUtc, int64_t endUtc, int limit, int64_t beforeId, double minConfidence, sqlite3* snapshot, int64_t asOfMs)
{
    std::vector<BrowsingActivity> out;
    ReadLease rl = snapshot ? ReadLease() : AcquireReader();
    sqlite3* db = snapshot ? snapshot : rl.get();
    if (!db) return out;
    const char* sql =
        "SELECT id, timestamp, browser, title, url, host, doc_id, entity_key, COALESCE(dwell_secs, 0), COALESCE(confidence, 1.0), "
        "COALESCE(window_id, 0), COALESCE(event_ms,timestamp*1000), "
        "(SELECT payload FROM observation WHERE kind='browse' AND row_id=browsing_activity.id) FROM browsing_activity "
        "WHERE timestamp >= ?1 AND timestamp <= ?2 AND COALESCE(confidence, 1.0) >= ?4 "
        "AND NOT EXISTS(SELECT 1 FROM observation WHERE kind='browse' AND row_id=browsing_activity.id AND received_ms>?6) "
        "AND (?3 = 0 OR timestamp < (SELECT timestamp FROM browsing_activity WHERE id = ?3) "
        "     OR (timestamp = (SELECT timestamp FROM browsing_activity WHERE id = ?3) AND id < ?3)) "
        "ORDER BY timestamp DESC, id DESC LIMIT ?5;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK)
    { if (snapshot) throw std::runtime_error(sqlite3_errmsg(db)); return out; }
    BindRange(st, startUtc, endUtc, beforeId, minConfidence, limit);
    sqlite3_bind_int64(st, 6, asOfMs);
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        BrowsingActivity b;
        b.id = sqlite3_column_int64(st, 0);
        b.timestampUtc = sqlite3_column_int64(st, 1);
        b.browser = ColW(st, 2);
        b.title = ColW(st, 3);
        b.url = ColW(st, 4);
        b.host = ColW(st, 5);
        b.docId = ColW(st, 6);
        b.entityKey = ColU(st, 7);
        b.dwellSecs = sqlite3_column_int(st, 8);
        b.confidence = sqlite3_column_double(st, 9);
        b.windowId = sqlite3_column_int64(st, 10);
        b.eventMs = sqlite3_column_int64(st, 11);
        b.evidence = Evidence::Parse(ColU(st, 12));
        out.push_back(std::move(b));
    }
    sqlite3_finalize(st);
    return out;
}

std::vector<AppFocusActivity> ActivityStore::QueryFocus(int64_t startUtc, int64_t endUtc, int limit, int64_t beforeId, double minConfidence, sqlite3* snapshot, int64_t asOfMs)
{
    std::vector<AppFocusActivity> out;
    ReadLease rl = snapshot ? ReadLease() : AcquireReader();
    sqlite3* db = snapshot ? snapshot : rl.get();
    if (!db) return out;
    const char* sql =
        "SELECT id, timestamp, start_ts, end_ts, exe_name, exe_path, window_title, "
        "duration_secs, active_secs, doc_key, doc_display, doc_type, COALESCE(confidence, 1.0), aumid, passive_secs, idle_secs, unknown_secs, "
        "COALESCE(doc_resolution, 'unresolved'), "
        "(SELECT payload FROM observation WHERE kind='focus' AND row_id=app_focus_activity.id), "
        "COALESCE((SELECT start_ms FROM activity_episode WHERE kind='focus' AND raw_id=app_focus_activity.id LIMIT 1), start_ts*1000), "
        "COALESCE(event_ms, end_ts*1000) FROM app_focus_activity "
        "WHERE end_ts >= ?1 AND start_ts <= ?2 AND COALESCE(confidence, 1.0) >= ?4 "
        "AND NOT EXISTS(SELECT 1 FROM observation WHERE kind='focus' AND row_id=app_focus_activity.id AND received_ms>?6) "
        "AND (?3 = 0 OR end_ts < (SELECT end_ts FROM app_focus_activity WHERE id = ?3) "
        "     OR (end_ts = (SELECT end_ts FROM app_focus_activity WHERE id = ?3) AND id < ?3)) "
        "ORDER BY end_ts DESC, id DESC LIMIT ?5;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK)
    { if (snapshot) throw std::runtime_error(sqlite3_errmsg(db)); return out; }
    BindRange(st, startUtc, endUtc, beforeId, minConfidence, limit);
    sqlite3_bind_int64(st, 6, asOfMs);
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        AppFocusActivity f;
        f.id = sqlite3_column_int64(st, 0);
        f.timestampUtc = sqlite3_column_int64(st, 1);
        f.startTs = sqlite3_column_int64(st, 2);
        f.endTs = sqlite3_column_int64(st, 3);
        f.exeName = ColW(st, 4);
        f.exePath = ColW(st, 5);
        f.windowTitle = ColW(st, 6);
        f.durationSecs = sqlite3_column_int(st, 7);
        f.activeSecs = sqlite3_column_type(st, 8) == SQLITE_NULL ? -1 : sqlite3_column_int(st, 8);
        f.docKey = ColU(st, 9);
        f.docDisplay = ColW(st, 10);
        f.docType = ColU(st, 11);
        f.confidence = sqlite3_column_double(st, 12);
        f.aumid = ColW(st, 13);
        f.passiveSecs = sqlite3_column_type(st, 14) == SQLITE_NULL ? -1 : sqlite3_column_int(st, 14);
        f.idleSecs = sqlite3_column_type(st, 15) == SQLITE_NULL ? -1 : sqlite3_column_int(st, 15);
        f.unknownSecs = (std::max)(0, f.durationSecs - (std::max)(0, f.activeSecs) -
                                    (std::max)(0, f.passiveSecs) - (std::max)(0, f.idleSecs));
        f.attentionStatus = (f.activeSecs < 0 || f.unknownSecs > 0) ? "unknown" : "measured";
        f.docResolution = ColU(st, 17);
        f.evidence = Evidence::Parse(ColU(st, 18));
        f.startMs = sqlite3_column_int64(st, 19);
        f.endMs = sqlite3_column_int64(st, 20);
        out.push_back(std::move(f));
    }
    sqlite3_finalize(st);
    return out;
}

int64_t ActivityStore::WindowToSeconds(TimeWindow w)
{
    switch (w)
    {
    case TimeWindow::Minutes15: return 15LL * 60;
    case TimeWindow::Minutes30: return 30LL * 60;
    case TimeWindow::Hours1:    return 3600LL;
    case TimeWindow::Hours2:    return 2LL * 3600;
    case TimeWindow::Hours6:    return 6LL * 3600;
    case TimeWindow::Hours24:   return 24LL * 3600;
    case TimeWindow::Days7:     return 7LL * 86400;
    case TimeWindow::Days15:    return 15LL * 86400;
    case TimeWindow::Days30:    return 30LL * 86400;
    default:                    return 3600LL;
    }
}

// =====================================================================
// Maintenance, clear, purge
// =====================================================================
void ActivityStore::DoMaintenance(WriterContext& w)
{
    const int64_t now = w.nowMs / 1000;
    const int64_t rawCut = now - (int64_t)m_rawRetentionDays.load() * 86400;
    int64_t n = 0;
    n += ExecDelete(w.db, "DELETE FROM file_activity WHERE timestamp < ?1;", rawCut);
    n += ExecDelete(w.db, "DELETE FROM app_launch_activity WHERE timestamp < ?1;", rawCut);
    n += ExecDelete(w.db, "DELETE FROM browsing_activity WHERE timestamp < ?1;", rawCut);
    n += ExecDelete(w.db, "DELETE FROM app_focus_activity WHERE timestamp < ?1;", rawCut);
    n += ExecDelete(w.db, "DELETE FROM presence_interval WHERE end_ts < ?1;", rawCut);
    n += ExecDelete(w.db, "DELETE FROM clipboard_activity WHERE timestamp < ?1;", rawCut);
    n += ExecDelete(w.db, "DELETE FROM print_activity WHERE timestamp < ?1;", rawCut);
    PruneEvidence(w);
    SummaryMaintenance(w);
    WARP_LOG_INFO("store", "maintenance: %lld raw rows expired (raw=%dd, summaries=%dd)",
                  (long long)n, m_rawRetentionDays.load(), m_summaryRetentionDays.load());
}

bool ActivityStore::ScheduleMaintenance()
{
    bool ok = Enqueue([this](WriterContext& w) { DoMaintenance(w); }, true);
    Job post;
    post.noTxn = true;
    post.critical = true;
    post.fn = [](WriterContext& w)
    {
        Exec(w.db, "PRAGMA incremental_vacuum(4000);");
        Exec(w.db, "PRAGMA wal_checkpoint(TRUNCATE);");
    };
    {
        std::lock_guard<std::mutex> lk(m_qMtx);
        if (m_open.load()) m_queue.push_back(std::move(post));
    }
    m_qCv.notify_one();
    return ok;
}

void ActivityStore::DoClearAll(WriterContext& w)
{
    m_evidenceDirty = true;
    m_purgeDirty = true;
    static const char* const kTables[] = {
        "file_activity", "app_launch_activity", "browsing_activity", "app_focus_activity", "presence_interval",
        "clipboard_activity", "print_activity", "observation", "activity_episode", "source_coverage", "artifact_alias",
        "privacy_scope", "evidence_relation", "relation_support", "subject", "subject_summary", "context_summary",
        "context_summary_subject",
    };
    for (const char* t : kTables)
    {
        const std::string sql = std::string("DELETE FROM ") + t + ";";
        if (!Exec(w.db, sql.c_str())) throw std::runtime_error(sqlite3_errmsg(w.db));
    }
    if (m_ftsAvailable && !Exec(w.db, "DELETE FROM summary_fts;")) throw std::runtime_error(sqlite3_errmsg(w.db));
    m_episodeSummaries.clear();
    const int64_t reset = w.NextChangeSeq();
    m_resetSeq = reset;
    const std::string meta = "INSERT OR REPLACE INTO meta (key, value) VALUES ('reset_seq', '" + std::to_string(reset) + "');";
    Exec(w.db, meta.c_str());
    // Nothing reported later about the time before the clear is stored.
    m_floors.clear();
    PurgeFloor everything;
    everything.toMs = w.nowMs - 1;
    AddFloor(w, std::move(everything));
    for (IWriterSink* s : m_sinks) s->OnClearAll(w);
}

bool ActivityStore::ClearAll(DWORD timeoutMs)
{
    auto job = [this](WriterContext& w)
    {
        // A failed job rolls back to its savepoint: its purge floors and reset marker must go with it.
        std::vector<PurgeFloor> saved = m_floors;
        const bool dirty = m_floorsDirty;
        const int64_t resetSeq = m_resetSeq.load();
        try { DoClearAll(w); }
        catch (...) { m_floors = std::move(saved); m_floorsDirty = dirty; m_resetSeq = resetSeq; throw; }
    };
    if (!RunSync(job, timeoutMs))
        return false;
    Job post;
    post.noTxn = true;
    post.fn = [](WriterContext& w)
    {
        // secure_delete zeroed freed pages; truncate the WAL and rebuild the file so nothing survives.
        Exec(w.db, "PRAGMA wal_checkpoint(TRUNCATE);");
        Exec(w.db, "VACUUM;");
        Exec(w.db, "PRAGMA wal_checkpoint(TRUNCATE);");
    };
    bool ok = Submit(std::move(post), timeoutMs);
    WARP_LOG_INFO("store", "clear-all completed (vacuum ok=%d)", ok ? 1 : 0);
    return true;
}

int64_t ActivityStore::DoPurge(WriterContext& w, const PurgeSpec& spec, bool notifySinks)
{
    int64_t n = 0;
    m_evidenceDirty = true;
    m_purgeDirty = true;
    auto bindRun = [&](const char* sql, const std::string& a, const std::string& b = std::string()) -> int64_t
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(w.db, sql, -1, &st, nullptr) != SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(w.db));
        const int pc = sqlite3_bind_parameter_count(st);
        if (pc >= 1) BindText(st, 1, a);
        if (pc >= 2) BindText(st, 2, b);
        const int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(w.db));
        return sqlite3_changes(w.db);
    };

    if (!spec.entityKey.empty())
    {
        // Every path the same artifact was known under (renames, moves) goes with it.
        std::vector<std::string> aliases;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(w.db, "SELECT DISTINCT path_key FROM artifact_alias WHERE artifact_id IN "
            "(SELECT artifact_id FROM artifact_alias WHERE path_key=?1)", -1, &st, nullptr) == SQLITE_OK)
        {
            BindText(st, 1, spec.entityKey);
            while (sqlite3_step(st) == SQLITE_ROW) aliases.push_back(ColU(st, 0));
            sqlite3_finalize(st);
        }
        bindRun("DELETE FROM artifact_alias WHERE artifact_id IN (SELECT artifact_id FROM artifact_alias WHERE path_key=?1)", spec.entityKey);
        for (const auto& alias : aliases)
            if (alias != spec.entityKey) { PurgeSpec linked; linked.entityKey = alias; n += DoPurge(w, linked, notifySinks); }

        const std::string& k = spec.entityKey;
        n += bindRun("DELETE FROM file_activity WHERE entity_key = ?1;", k);
        n += bindRun("DELETE FROM app_launch_activity WHERE entity_key = ?1;", k);
        n += bindRun("DELETE FROM browsing_activity WHERE entity_key = ?1;", k);
        n += bindRun("DELETE FROM app_focus_activity WHERE entity_key = ?1 OR doc_key = ?1;", k);
        AddFloor(w, PurgeFloor{ 1, k, 0, w.nowMs - 1 });
    }
    if (!spec.domain.empty())
    {
        const std::string exact = EntityKey::Key(spec.domain);
        const std::string d = EscapeLike(exact);
        n += bindRun("DELETE FROM browsing_activity WHERE host = ?1 OR host LIKE '%.' || ?2 ESCAPE '^';", exact, d);
        n += bindRun("DELETE FROM browsing_activity WHERE url LIKE 'http%://' || ?1 || '/%' ESCAPE '^' OR url LIKE 'http%://' || ?1 ESCAPE '^' "
                     "OR url LIKE 'http%://%.' || ?1 || '/%' ESCAPE '^';", d);
        // Focus sessions on pages of the site, including document-keyed pages ("gdoc:...") known by their subject host.
        n += bindRun("DELETE FROM app_focus_activity WHERE doc_type IN ('url','webdoc') AND (doc_display LIKE 'http%://' || ?1 || '/%' ESCAPE '^' "
                     "OR doc_display LIKE 'http%://' || ?1 ESCAPE '^' OR doc_display LIKE 'http%://%.' || ?1 || '/%' ESCAPE '^' "
                     "OR doc_key IN (SELECT key FROM subject WHERE kind='web' AND (host = ?2 OR host LIKE '%.' || ?1 ESCAPE '^')));", d, exact);
        AddFloor(w, PurgeFloor{ 2, exact, 0, w.nowMs - 1 });
    }
    if (!spec.pathPrefix.empty())
    {
        std::string exact = EntityKey::FileKey(spec.pathPrefix);
        while (exact.size() > 3 && exact.back() == '\\') exact.pop_back();   // keep "c:\" intact
        std::string p = EscapeLike(exact);
        if (!p.empty() && p.back() == '\\') p.pop_back();                      // drive root: "c:" + "\%"
        n += bindRun("DELETE FROM file_activity WHERE entity_key = ?1 OR entity_key LIKE ?2 || '\\%' ESCAPE '^' "
                     "OR warp_file_key(old_path) = ?1 OR warp_file_key(old_path) LIKE ?2 || '\\%' ESCAPE '^';", exact, p);
        n += bindRun("DELETE FROM app_focus_activity WHERE doc_type = 'file' AND (doc_key = ?1 OR doc_key LIKE ?2 || '\\%' ESCAPE '^');", exact, p);
        AddFloor(w, PurgeFloor{ 3, exact, 0, w.nowMs - 1 });
    }
    if (spec.startUtc > 0 || spec.endUtc > 0)
    {
        const int64_t a = spec.startUtc;
        const int64_t b = spec.endUtc > 0 ? spec.endUtc : INT64_MAX;
        const int64_t nowSec = w.nowMs / 1000;
        auto execInts = [&](const char* sql, std::initializer_list<int64_t> v)
        {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(w.db, sql, -1, &st, nullptr) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(w.db));
            int i = 1;
            for (int64_t x : v) sqlite3_bind_int64(st, i++, x);
            const int rc = sqlite3_step(st);
            sqlite3_finalize(st);
            if (rc != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(w.db));
        };
        // Subjects whose activity is (partly) inside the range: those left without any activity row go too.
        Exec(w.db, "CREATE TEMP TABLE IF NOT EXISTS purge_subjects (id INTEGER PRIMARY KEY);");
        Exec(w.db, "DELETE FROM temp.purge_subjects;");
        execInts("INSERT OR IGNORE INTO temp.purge_subjects (id) "
                 "SELECT subject_id FROM file_activity WHERE subject_id IS NOT NULL AND timestamp BETWEEN ?1 AND ?2 "
                 "UNION SELECT subject_id FROM app_launch_activity WHERE subject_id IS NOT NULL AND timestamp BETWEEN ?1 AND ?2 "
                 "UNION SELECT subject_id FROM browsing_activity WHERE subject_id IS NOT NULL AND timestamp BETWEEN ?1 AND ?2 "
                 "UNION SELECT subject_id FROM app_focus_activity WHERE subject_id IS NOT NULL AND end_ts >= ?1 AND start_ts <= ?2;", { a, b });
        n += ExecDelete(w.db, "DELETE FROM file_activity WHERE timestamp BETWEEN ?1 AND ?2;", a, b);
        n += ExecDelete(w.db, "DELETE FROM app_launch_activity WHERE timestamp BETWEEN ?1 AND ?2;", a, b);
        n += ExecDelete(w.db, "DELETE FROM browsing_activity WHERE timestamp BETWEEN ?1 AND ?2;", a, b);
        // The parts of [s, e] outside the range.
        auto outside = [a, b](int64_t s, int64_t e)
        {
            std::vector<std::pair<int64_t, int64_t>> keep;
            if (s < a) keep.emplace_back(s, (std::min)(e, a - 1));
            if (b < INT64_MAX && e > b) keep.emplace_back((std::max)(s, b + 1), e);
            return keep;
        };
        // Focus sessions overlapping the range keep their parts outside it (seconds scaled to the kept share).
        {
            struct F { int64_t id, s, e; int act, idle, passive, unknown; };
            std::vector<F> rows;
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(w.db, "SELECT id, start_ts, end_ts, COALESCE(active_secs, -1), COALESCE(idle_secs, -1), "
                "COALESCE(passive_secs, -1), COALESCE(unknown_secs, -1) FROM app_focus_activity WHERE end_ts >= ?1 AND start_ts <= ?2;",
                -1, &st, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(st, 1, a);
                sqlite3_bind_int64(st, 2, b);
                while (sqlite3_step(st) == SQLITE_ROW)
                    rows.push_back({ sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1), sqlite3_column_int64(st, 2),
                                     sqlite3_column_int(st, 3), sqlite3_column_int(st, 4), sqlite3_column_int(st, 5), sqlite3_column_int(st, 6) });
                sqlite3_finalize(st);
            }
            for (const F& f : rows)
            {
                const std::vector<std::pair<int64_t, int64_t>> keep = outside(f.s, f.e);
                if (keep.empty())
                {
                    execInts("DELETE FROM app_focus_activity WHERE id = ?1;", { f.id });
                    ++n;
                    continue;
                }
                for (size_t i = 0; i < keep.size(); ++i)
                {
                    const int act = Attention::Clip(f.act, f.s, f.e, keep[i].first, keep[i].second);
                    const int idle = Attention::Clip(f.idle, f.s, f.e, keep[i].first, keep[i].second);
                    const int passive = Attention::Clip(f.passive, f.s, f.e, keep[i].first, keep[i].second);
                    const int unknown = Attention::Clip(f.unknown, f.s, f.e, keep[i].first, keep[i].second);
                    // The second part (the range lies strictly inside the session) is a copy of the row.
                    execInts(i == 0
                        ? "UPDATE app_focus_activity SET timestamp = ?2, duration_secs = ?3, event_ms = ?4, start_ts = ?5, end_ts = ?2, "
                          "active_secs = CASE WHEN ?6<0 THEN NULL ELSE ?6 END, idle_secs = CASE WHEN ?7<0 THEN NULL ELSE ?7 END, "
                          "passive_secs=CASE WHEN ?8<0 THEN NULL ELSE ?8 END, unknown_secs=CASE WHEN ?9<0 THEN NULL ELSE ?9 END WHERE id = ?1;"
                        : "INSERT INTO app_focus_activity (timestamp, exe_name, exe_path, window_title, duration_secs, source_pid, source_exe, "
                          "foreground_pid, foreground_exe, ms_since_input, parent_pid, parent_exe, created_window_ms, confidence, entity_key, "
                          "event_ms, source, start_ts, end_ts, active_secs, idle_secs, doc_key, doc_display, doc_type, window_class, desktop_id, "
                          "aumid, presence, passive_secs, unknown_secs, doc_resolution, subject_id, summary_id) SELECT ?2, exe_name, exe_path, "
                          "window_title, ?3, source_pid, source_exe, foreground_pid, foreground_exe, ms_since_input, parent_pid, parent_exe, "
                          "created_window_ms, confidence, entity_key, ?4, source, ?5, ?2, CASE WHEN ?6<0 THEN NULL ELSE ?6 END, "
                          "CASE WHEN ?7<0 THEN NULL ELSE ?7 END, doc_key, doc_display, doc_type, window_class, desktop_id, aumid, presence, "
                          "CASE WHEN ?8<0 THEN NULL ELSE ?8 END, CASE WHEN ?9<0 THEN NULL ELSE ?9 END, doc_resolution, subject_id, summary_id "
                          "FROM app_focus_activity WHERE id = ?1;",
                        { f.id, keep[i].second, keep[i].second - keep[i].first, keep[i].second * 1000, keep[i].first,
                          (int64_t)act, (int64_t)idle, (int64_t)passive, (int64_t)unknown });
                }
            }
        }
        // Presence intervals keep their parts outside the range.
        {
            struct P { int64_t id, s, e; };
            std::vector<P> rows;
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(w.db, "SELECT id, start_ts, end_ts FROM presence_interval WHERE end_ts >= ?1 AND start_ts <= ?2;",
                                   -1, &st, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(st, 1, a);
                sqlite3_bind_int64(st, 2, b);
                while (sqlite3_step(st) == SQLITE_ROW)
                    rows.push_back({ sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1), sqlite3_column_int64(st, 2) });
                sqlite3_finalize(st);
            }
            for (const P& p : rows)
            {
                const std::vector<std::pair<int64_t, int64_t>> keep = outside(p.s, p.e);
                if (keep.empty())
                {
                    execInts("DELETE FROM presence_interval WHERE id = ?1;", { p.id });
                    ++n;
                    continue;
                }
                if (keep.size() > 1)
                    execInts("INSERT INTO presence_interval (start_ts, end_ts, state) SELECT ?2, ?3, state FROM presence_interval WHERE id = ?1;",
                             { p.id, keep[1].first, keep[1].second });
                execInts("UPDATE presence_interval SET start_ts = ?2, end_ts = ?3 WHERE id = ?1;", { p.id, keep[0].first, keep[0].second });
            }
        }
        n += ExecDelete(w.db, "DELETE FROM clipboard_activity WHERE timestamp BETWEEN ?1 AND ?2;", a, b);
        n += ExecDelete(w.db, "DELETE FROM print_activity WHERE timestamp BETWEEN ?1 AND ?2;", a, b);
        // Records reported later about the purged time (polls, held events, intervals still open) are not stored.
        if (a <= nowSec)
            AddFloor(w, PurgeFloor{ 0, std::string(), a * 1000, b >= nowSec ? w.nowMs - 1 : b * 1000 + 999 });
    }

    PurgeEvidence(w, spec);
    PurgeSummaries(w, spec);
    if (spec.startUtc > 0 || spec.endUtc > 0) Exec(w.db, "DELETE FROM temp.purge_subjects;");
    w.NextChangeSeq();
    if (notifySinks)
        for (IWriterSink* s : m_sinks) s->OnPurge(w);
    return n;
}

bool ActivityStore::Purge(const PurgeSpec& spec, int64_t& rowsDeleted, DWORD timeoutMs)
{
    rowsDeleted = 0;
    auto counter = std::make_shared<int64_t>(0);
    PurgeSpec copy = spec;
    bool ok = RunSync([this, copy, counter](WriterContext& w)
    {
        // A failed job rolls back to its savepoint: its purge floors must go with it.
        std::vector<PurgeFloor> saved = m_floors;
        const bool dirty = m_floorsDirty;
        try { *counter = DoPurge(w, copy); }
        catch (...) { m_floors = std::move(saved); m_floorsDirty = dirty; throw; }
    }, timeoutMs);
    rowsDeleted = *counter;
    if (ok)
    {
        Job post;
        post.noTxn = true;
        post.fn = [](WriterContext& w)
        {
            Exec(w.db, "PRAGMA incremental_vacuum(4000);");
            Exec(w.db, "PRAGMA wal_checkpoint(TRUNCATE);");
        };
        Submit(std::move(post), timeoutMs);
    }
    return ok;
}

// =====================================================================
// Change feed, meta, stats
// =====================================================================
bool ActivityStore::WaitForChange(int64_t afterSeq, DWORD timeoutMs)
{
    std::unique_lock<std::mutex> lk(m_seqMtx);
    return m_seqCv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                            [&] { return m_committedSeq.load() > afterSeq || !m_open.load(); })
           && m_committedSeq.load() > afterSeq;
}

bool ActivityStore::GetMeta(const std::string& key, std::string& value)
{
    ReadLease rl = AcquireReader();
    if (!rl) return false;
    sqlite3_stmt* st = nullptr;
    bool found = false;
    if (sqlite3_prepare_v2(rl.get(), "SELECT value FROM meta WHERE key = ?1;", -1, &st, nullptr) == SQLITE_OK)
    {
        BindText(st, 1, key);
        if (sqlite3_step(st) == SQLITE_ROW)
        {
            value = ColU(st, 0);
            found = true;
        }
        sqlite3_finalize(st);
    }
    return found;
}

void ActivityStore::SetMeta(const std::string& key, const std::string& value)
{
    Enqueue([key, value](WriterContext& w)
    {
        sqlite3_stmt* st = w.Stmt("INSERT OR REPLACE INTO meta (key, value) VALUES (?1, ?2);");
        if (!st) return;
        BindText(st, 1, key);
        BindText(st, 2, value);
        sqlite3_step(st);
    }, true);
}

ActivityStore::Stats ActivityStore::GetStats() const
{
    Stats s;
    {
        std::lock_guard<std::mutex> lk(m_statsMtx);
        s = m_stats;
    }
    {
        std::lock_guard<std::mutex> lk(m_qMtx);
        s.queueDepth = m_queue.size();
    }
    s.dbBytes = FileSize(m_path);
    s.walBytes = FileSize(m_path + L"-wal");
    s.changeSeq = m_committedSeq.load();
    s.resetSeq = m_resetSeq.load();
    s.rawRetentionDays = m_rawRetentionDays.load();
    s.summaryRetentionDays = m_summaryRetentionDays.load();
    s.withheld = WithheldCount();
    return s;
}
