// SummaryStore.cpp - ActivityStore members for subjects, summary versions and context summaries.
#include "framework.h"
#include "ActivityStore.h"
#include "AppCatalog.h"
#include "AppContext.h"
#include "ContentExtract.h"
#include "DocResolver.h"
#include "EntityKey.h"
#include "Json.h"
#include "Logger.h"
#include "WebCapture.h"
#include "sqlite3.h"

#include <bcrypt.h>

#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>

using StoreUtil::W2U;
using StoreUtil::U2W;

namespace
{
    void BindText(sqlite3_stmt* st, int idx, const std::string& u)
    {
        if (u.empty()) { sqlite3_bind_null(st, idx); return; }
        sqlite3_bind_text(st, idx, u.c_str(), (int)u.size(), SQLITE_TRANSIENT);
    }

    void BindTextW(sqlite3_stmt* st, int idx, const std::wstring& w) { BindText(st, idx, W2U(w)); }

    std::string ColU(sqlite3_stmt* st, int i)
    {
        const unsigned char* t = sqlite3_column_text(st, i);
        return t ? std::string(reinterpret_cast<const char*>(t)) : std::string();
    }

    std::wstring ColW(sqlite3_stmt* st, int i) { return U2W(reinterpret_cast<const char*>(sqlite3_column_text(st, i))); }

    void Step(sqlite3* db, sqlite3_stmt* st)
    {
        const int rc = sqlite3_step(st);
        if (rc != SQLITE_DONE && rc != SQLITE_ROW) throw std::runtime_error(sqlite3_errmsg(db));
    }

    struct Statement
    {
        sqlite3_stmt* st = nullptr;
        Statement(sqlite3* db, const char* sql)
        {
            if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
        }
        ~Statement() { if (st) sqlite3_finalize(st); }
        operator sqlite3_stmt*() const { return st; }
    };

    // Columns of a subject joined with its current summary (see ReadSubject).
    const char* const kSubjectCols =
        "s.id, s.key, s.kind, s.display, s.locator, s.host, s.aumid, s.first_ms, s.last_ms, s.state, s.state_detail, s.attempts, "
        "s.next_attempt_ms, s.fingerprint, s.change_seq, m.id, m.brief, m.detailed, m.method, m.source, m.model, m.content_hash, "
        "m.created_ms, m.trigger_ms, COALESCE(m.truncated, 0), s.context, COALESCE(m.source_modified_ms, 0), m.content_sketch ";

    SubjectInfo ReadSubject(sqlite3_stmt* st, int c = 0)
    {
        SubjectInfo s;
        s.id = sqlite3_column_int64(st, c + 0);
        s.key = ColU(st, c + 1);
        s.kind = ColU(st, c + 2);
        s.display = ColW(st, c + 3);
        s.locator = ColW(st, c + 4);
        s.host = ColW(st, c + 5);
        s.aumid = ColW(st, c + 6);
        s.firstMs = sqlite3_column_int64(st, c + 7);
        s.lastMs = sqlite3_column_int64(st, c + 8);
        s.state = ColU(st, c + 9);
        s.stateDetail = ColU(st, c + 10);
        s.attempts = sqlite3_column_int(st, c + 11);
        s.nextAttemptMs = sqlite3_column_int64(st, c + 12);
        s.fingerprint = ColU(st, c + 13);
        s.changeSeq = sqlite3_column_int64(st, c + 14);
        s.summaryId = sqlite3_column_int64(st, c + 15);
        s.brief = ColU(st, c + 16);
        s.detailed = ColU(st, c + 17);
        s.method = ColU(st, c + 18);
        s.source = ColU(st, c + 19);
        s.model = ColU(st, c + 20);
        s.contentHash = ColU(st, c + 21);
        s.summaryCreatedMs = sqlite3_column_int64(st, c + 22);
        s.summaryTriggerMs = sqlite3_column_int64(st, c + 23);
        s.truncated = sqlite3_column_int(st, c + 24) != 0;
        s.context = ColW(st, c + 25);
        s.sourceModifiedMs = sqlite3_column_int64(st, c + 26);
        s.contentSketch = ColU(st, c + 27);
        return s;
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

    std::wstring Lower(std::wstring s)
    {
        for (auto& c : s) c = (wchar_t)towlower(c);
        return s;
    }

    // FTS5 query from free text: every word becomes a quoted prefix term (AND). "" when nothing usable.
    std::string FtsQuery(const std::string& text)
    {
        std::wstring w = WarpJson::Utf8ToWide(text), word, out;
        auto flush = [&]()
        {
            if (word.empty()) return;
            if (!out.empty()) out += L" ";
            out += L"\"" + word + L"\"*";
            word.clear();
        };
        for (wchar_t c : w)
        {
            if (iswalnum(c) || c > 0x2E80) word.push_back(c);
            else flush();
            if (out.size() > 512) break;
        }
        flush();
        return WarpJson::WideToUtf8(out);
    }

    std::string Sha256Hex(const std::string& input)
    {
        static const BCRYPT_ALG_HANDLE alg = []
        {
            BCRYPT_ALG_HANDLE h = nullptr;
            return BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 ? h : nullptr;
        }();
        unsigned char digest[32] = {};
        if (!alg || BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())), (ULONG)input.size(),
                               digest, sizeof(digest)) < 0)
            throw std::runtime_error("cannot hash a withheld key");
        static const char hex[] = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (unsigned char b : digest) { out.push_back(hex[b >> 4]); out.push_back(hex[b & 15]); }
        return out;
    }

    // Withheld items are kept as SHA-256 hashes of their keys: the store never holds a protected document's name.
    std::string WithheldId(const std::string& key) { return Sha256Hex("withheld:" + key); }
    // ...and of their names without the extension (lowercase), to recognize a window title that names one.
    std::string WithheldNameId(const std::wstring& stem) { return Sha256Hex("withheld-name:" + W2U(stem)); }

    // "Offer Letter.docx" -> "offer letter"; "Offer Letter" -> "offer letter" (lowercase).
    std::wstring DocStem(const std::wstring& name)
    {
        std::wstring s = Lower(name);
        const size_t dot = s.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0 && s.size() - dot >= 2 && s.size() - dot <= 6)
        {
            bool ext = true;
            for (size_t i = dot + 1; i < s.size(); ++i) if (!iswalnum(s[i])) ext = false;
            if (ext) s.erase(dot);
        }
        return s;
    }

    // The document names a window title carries: the app's document grammar (Office, editors, viewers) and any
    // part that is a document or image file name. Mail and web addresses are not file names.
    std::vector<std::wstring> TitleDocNames(const std::wstring& exeName, const std::wstring& windowTitle)
    {
        std::vector<std::wstring> names;
        const std::wstring title = DocResolver::NormalizeTitle(windowTitle);
        if (title.empty()) return names;
        const std::wstring doc = DocResolver::DocNameFromTitle(Lower(EntityKey::BaseName(exeName)), title);
        if (!doc.empty()) names.push_back(doc);
        for (const std::wstring& part : DocResolver::TitleSegments(title))
            if (part != doc && part.find(L'@') == std::wstring::npos && part.find(L"://") == std::wstring::npos &&
                ContentExtract::ClassifyPath(part) != ContentExtract::Kind::None)
                names.push_back(part);
        return names;
    }

    // Whether the title names the document `stem` (lowercase, without extension): "Offer Letter.docx - Word",
    // "Offer Letter - Word" (Office hides known extensions), "offer letter.docx | Microsoft Teams".
    bool TitleNames(const std::wstring& exeName, const std::wstring& windowTitle, const std::wstring& stem)
    {
        for (const std::wstring& name : TitleDocNames(exeName, windowTitle))
            if (DocStem(name) == stem || Lower(name) == stem) return true;
        return false;
    }

    const char* const kKindBitSql =
        "(CASE s.kind WHEN 'document' THEN 1 WHEN 'image' THEN 2 WHEN 'app' THEN 4 WHEN 'web' THEN 8 ELSE 0 END)";
}

// =====================================================================
// Subject classification (pure)
// =====================================================================
SubjectRef ActivityStore::SubjectForFile(const std::wstring& path, bool isDir)
{
    SubjectRef s;
    if (isDir || path.empty() || EntityKey::IsTransientFileName(path)) return s;
    const ContentExtract::Kind k = ContentExtract::ClassifyPath(path);
    if (k == ContentExtract::Kind::None) return s;
    s.kind = k == ContentExtract::Kind::Image ? "image" : "document";
    s.locator = EntityKey::CanonicalPath(path);
    s.key = EntityKey::FileKey(path);
    s.display = EntityKey::BaseName(s.locator);
    return s;
}

SubjectRef ActivityStore::SubjectForApp(const std::wstring& exePath, const std::wstring& aumid, const std::wstring& exeName)
{
    SubjectRef s;
    if (exePath.empty() && aumid.empty()) return s;
    s.kind = "app";
    s.key = StoreUtil::AppEntityKey(exePath, aumid);
    s.locator = exePath;
    s.aumid = aumid;
    if (const AppCatalog::Entry* e = AppCatalog::Find(exePath.empty() ? exeName : exePath, aumid))
        s.display = WarpJson::Utf8ToWide(e->name);
    else
    {
        std::wstring name = exeName.empty() ? EntityKey::BaseName(exePath) : exeName;
        if (name.size() > 4 && _wcsicmp(name.c_str() + name.size() - 4, L".exe") == 0) name.resize(name.size() - 4);
        s.display = name.empty() ? aumid : name;
    }
    return s;
}

bool ActivityStore::ShowsAFile(const std::wstring& exePath, const std::wstring& aumid, const std::wstring& exeName,
                               const std::wstring& windowTitle)
{
    if (const AppCatalog::Entry* e = AppCatalog::Find(exePath.empty() ? exeName : exePath, aumid))
        if (e->role == "content") return true;
    if (DocResolver::IsDocumentApp(Lower(exeName.empty() ? EntityKey::BaseName(exePath) : exeName))) return true;
    // Any other app: a part of its title that is a document or image file name ("Budget.xlsx | Microsoft Teams").
    // Mail addresses and web addresses end like file names but are not files.
    for (const std::wstring& part : DocResolver::TitleSegments(DocResolver::NormalizeTitle(windowTitle)))
        if (part.find(L'@') == std::wstring::npos && part.find(L"://") == std::wstring::npos &&
            ContentExtract::ClassifyPath(part) != ContentExtract::Kind::None)
            return true;
    return false;
}

SubjectRef ActivityStore::SubjectForAppWindow(const std::wstring& exePath, const std::wstring& aumid, const std::wstring& exeName,
                                              const std::wstring& windowTitle)
{
    SubjectRef app = SubjectForApp(exePath, aumid, exeName);
    if (app.kind.empty() || windowTitle.empty()) return SubjectRef();
    const AppCatalog::Entry* e = AppCatalog::Find(exePath.empty() ? exeName : exePath, aumid);
    if (e && (e->role == "browser" || e->role == "system")) return SubjectRef();
    if (!e && !exePath.empty() && WebCapture::IsBrowserProcess(exePath)) return SubjectRef();
    if (ShowsAFile(exePath, aumid, exeName, windowTitle)) return SubjectRef();
    AppContext::AppNames names;
    names.name = app.display;
    names.exeName = exeName.empty() ? EntityKey::BaseName(exePath) : exeName;
    if (e) names.category = WarpJson::Utf8ToWide(e->category);
    const AppContext::Info info = AppContext::FromTitle(windowTitle, names);
    if (info.empty()) return SubjectRef();
    SubjectRef s = std::move(app);
    s.key += "#" + W2U(info.key);
    s.context = info.what;
    s.display = info.what + L" \u2014 " + s.display;
    return s;
}

SubjectRef ActivityStore::SubjectForPage(const std::wstring& url, const std::wstring& docId, const std::wstring& title, const std::wstring& host)
{
    SubjectRef s;
    if (url.empty() && docId.empty()) return s;
    s.kind = "web";
    s.key = StoreUtil::WebEntityKey(url, docId, title);
    s.locator = url;
    s.display = title;
    std::wstring h = host;
    if (h.empty())
    {
        const size_t p = url.find(L"://");
        if (p != std::wstring::npos)
        {
            const size_t e = url.find_first_of(L"/?#", p + 3);
            h = url.substr(p + 3, e == std::wstring::npos ? std::wstring::npos : e - p - 3);
            const size_t at = h.rfind(L'@');
            if (at != std::wstring::npos) h.erase(0, at + 1);
            const size_t colon = h.rfind(L':');
            if (colon != std::wstring::npos && h.find(L']') == std::wstring::npos) h.erase(colon);
        }
    }
    s.host = Lower(h);
    return s;
}

// =====================================================================
// Writer side
// =====================================================================
int64_t ActivityStore::UpsertSubject(WriterContext& w, const SubjectRef& s, int64_t eventMs, int64_t& summaryId, bool& created, std::string& state)
{
    created = false;
    summaryId = 0;
    state.clear();
    const int64_t seq = w.NextChangeSeq();
    std::wstring display = s.display.empty() ? (s.locator.empty() ? WarpJson::Utf8ToWide(s.key) : s.locator) : s.display;
    if (display.size() > 512) display.resize(512);
    sqlite3_stmt* st = w.Stmt(
        "INSERT INTO subject (key, kind, display, locator, host, aumid, first_ms, last_ms, state, change_seq, context) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?7, 'pending', ?8, ?10) "
        "ON CONFLICT(key) DO UPDATE SET "
        "display = CASE WHEN ?9 <> '' THEN excluded.display ELSE subject.display END, "
        "locator = COALESCE(excluded.locator, subject.locator), host = COALESCE(excluded.host, subject.host), "
        "aumid = COALESCE(excluded.aumid, subject.aumid), last_ms = MAX(subject.last_ms, excluded.last_ms), "
        "first_ms = MIN(subject.first_ms, excluded.first_ms), context = COALESCE(excluded.context, subject.context) "
        "RETURNING id, COALESCE(current_summary_id, 0), state, change_seq, display;");
    if (!st) throw std::runtime_error(sqlite3_errmsg(w.db));
    BindText(st, 1, s.key);
    BindText(st, 2, s.kind);
    BindTextW(st, 3, display);
    BindTextW(st, 4, s.locator);
    BindTextW(st, 5, s.host);
    BindTextW(st, 6, s.aumid);
    sqlite3_bind_int64(st, 7, eventMs);
    sqlite3_bind_int64(st, 8, seq);
    const std::string given = W2U(s.display);
    sqlite3_bind_text(st, 9, given.c_str(), (int)given.size(), SQLITE_TRANSIENT);
    BindTextW(st, 10, s.context);
    if (sqlite3_step(st) != SQLITE_ROW) throw std::runtime_error(sqlite3_errmsg(w.db));
    const int64_t id = sqlite3_column_int64(st, 0);
    summaryId = sqlite3_column_int64(st, 1);
    state = ColU(st, 2);
    created = sqlite3_column_int64(st, 3) == seq;
    const std::string shown = ColU(st, 4);
    sqlite3_reset(st);
    if (created && m_ftsAvailable)
    {
        sqlite3_stmt* f = w.Stmt("INSERT INTO summary_fts (rowid, display, brief, detailed) VALUES (?1, ?2, '', '');");
        if (f) { sqlite3_bind_int64(f, 1, id); BindText(f, 2, shown); Step(w.db, f); }
    }
    return id;
}

// =====================================================================
// Withheld documents
// =====================================================================
void ActivityStore::LoadWithheld()
{
    std::unordered_set<std::string> keys, names;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(m_wdb, "SELECT key_hash, name_hash FROM withheld;", -1, &st, nullptr) == SQLITE_OK)
    {
        while (sqlite3_step(st) == SQLITE_ROW)
        {
            keys.insert(ColU(st, 0));
            const std::string name = ColU(st, 1);
            if (!name.empty()) names.insert(name);
        }
        sqlite3_finalize(st);
    }
    std::lock_guard<std::mutex> lk(m_withheldMtx);
    m_withheld.swap(keys);
    m_withheldNames.swap(names);
    m_probeCache.clear();
}

bool ActivityStore::IsWithheldTitle(const std::wstring& exeName, const std::wstring& windowTitle) const
{
    if (windowTitle.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(m_withheldMtx);
        if (m_withheldNames.empty()) return false;          // the usual case: no parsing or hashing on the capture threads
    }
    std::vector<std::string> ids;
    for (const std::wstring& name : TitleDocNames(exeName, windowTitle))
    {
        ids.push_back(WithheldNameId(DocStem(name)));
        ids.push_back(WithheldNameId(Lower(name)));         // "report.v2" may be "report.v2.docx" with its extension hidden
    }
    std::lock_guard<std::mutex> lk(m_withheldMtx);
    for (const std::string& id : ids)
        if (m_withheldNames.count(id)) return true;
    return false;
}

bool ActivityStore::IsWithheld(const std::string& key) const
{
    if (key.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(m_withheldMtx);
        if (m_withheld.empty()) return false;               // the usual case: no hashing on the capture threads
    }
    const std::string id = WithheldId(key);
    std::lock_guard<std::mutex> lk(m_withheldMtx);
    return m_withheld.count(id) != 0;
}

size_t ActivityStore::WithheldCount() const
{
    std::lock_guard<std::mutex> lk(m_withheldMtx);
    return m_withheld.size();
}

int64_t ActivityStore::DoWithhold(WriterContext& w, const std::string& key, const std::string& reason)
{
    if (key.empty()) return 0;
    PurgeSpec spec;
    spec.entityKey = key;
    // Listeners are told about this one item only (OnWithhold): a purge notification would make them drop every
    // captured page and window text still waiting to be summarized.
    int64_t rows = DoPurge(w, spec, false);
    const std::wstring stem = DocStem(EntityKey::BaseName(U2W(key.c_str())));
    if (!stem.empty()) rows += ScrubWithheldTitles(w, stem);
    const std::string id = WithheldId(key);
    const std::string nameId = stem.empty() ? std::string() : WithheldNameId(stem);
    sqlite3_stmt* st = w.Stmt("INSERT OR REPLACE INTO withheld (key_hash, reason, since_ms, name_hash) VALUES (?1, ?2, ?3, ?4);");
    if (!st) throw std::runtime_error(sqlite3_errmsg(w.db));
    BindText(st, 1, id);
    BindText(st, 2, reason);
    sqlite3_bind_int64(st, 3, w.nowMs);
    sqlite3_bind_text(st, 4, nameId.c_str(), (int)nameId.size(), SQLITE_TRANSIENT);
    Step(w.db, st);
    bool added = false;
    {
        std::lock_guard<std::mutex> lk(m_withheldMtx);
        added = m_withheld.insert(id).second;
        if (!nameId.empty()) m_withheldNames.insert(nameId);
    }
    for (IWriterSink* s : m_sinks) s->OnWithhold(w, key);
    // Never the name or path: only that a protected document was kept out.
    if (added) WARP_LOG_INFO("store", "a protected document is withheld (%s; %lld rows removed)", reason.c_str(), (long long)rows);
    return rows;
}

int64_t ActivityStore::ScrubWithheldTitles(WriterContext& w, const std::wstring& stem)
{
    // Focus rows not matched to a file whose window title names the document, with their episode and provenance rows.
    std::vector<int64_t> ids;
    {
        sqlite3_stmt* q = w.Stmt("SELECT id, exe_name, window_title FROM app_focus_activity WHERE COALESCE(doc_key, '') = '' "
                                 "AND window_title LIKE '%' || ?1 || '%' ESCAPE '^';");
        if (!q) throw std::runtime_error(sqlite3_errmsg(w.db));
        BindText(q, 1, EscapeLike(W2U(stem)));
        while (sqlite3_step(q) == SQLITE_ROW)
            if (TitleNames(ColW(q, 1), ColW(q, 2), stem)) ids.push_back(sqlite3_column_int64(q, 0));
        sqlite3_reset(q);
    }
    static const char* const kDelete[] = {
        "DELETE FROM app_focus_activity WHERE id = ?1;",
        "DELETE FROM activity_episode WHERE kind = 'focus' AND raw_id = ?1;",
        "DELETE FROM observation WHERE kind = 'focus' AND row_id = ?1;",
    };
    for (const int64_t id : ids)
        for (const char* sql : kDelete)
        {
            sqlite3_stmt* d = w.Stmt(sql);
            if (!d) throw std::runtime_error(sqlite3_errmsg(w.db));
            sqlite3_bind_int64(d, 1, id);
            Step(w.db, d);
        }
    if (!ids.empty()) w.NextChangeSeq();
    return (int64_t)ids.size();
}

bool ActivityStore::Withhold(const std::string& key, const std::string& reason, int64_t& rowsDeleted, DWORD timeoutMs)
{
    rowsDeleted = 0;
    if (key.empty()) return false;
    auto counter = std::make_shared<int64_t>(0);
    const bool ok = RunSync([this, key, reason, counter](WriterContext& w)
    {
        std::vector<PurgeFloor> saved = m_floors;
        const bool dirty = m_floorsDirty;
        try { *counter = DoWithhold(w, key, reason); }
        catch (...) { m_floors = std::move(saved); m_floorsDirty = dirty; throw; }
    }, timeoutMs);
    rowsDeleted = *counter;
    if (ok)
    {
        Job post;
        post.noTxn = true;
        post.fn = [](WriterContext& w) { sqlite3_exec(w.db, "PRAGMA incremental_vacuum(4000); PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr); };
        Submit(std::move(post), timeoutMs);
    }
    return ok;
}

bool ActivityStore::LooksProtected(const std::wstring& path)
{
    if (path.size() < 4 || !ContentExtract::IsOfficeOpenXml(ContentExtract::ExtensionOf(path))) return false;
    // Local drives only: a share or an unavailable network drive could block the caller.
    std::wstring p = path;
    if (p.compare(0, 4, L"\\\\?\\") == 0)
    {
        if (p.size() >= 8 && _wcsnicmp(p.c_str() + 4, L"UNC\\", 4) == 0) return false;
        p = p.substr(4);
    }
    if (p.size() < 3 || p[1] != L':' || (p[2] != L'\\' && p[2] != L'/')) return false;
    const wchar_t root[4] = { p[0], L':', L'\\', 0 };
    const UINT type = GetDriveTypeW(root);
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    // Never read a cloud-only file (that would download it) or a directory.
    if (fad.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN |
                                FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) return false;
    const uint64_t size = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    const uint64_t mtime = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime;
    if (size < 512) return false;                        // smaller than an OLE header
    std::wstring folded = p;
    for (wchar_t& c : folded) c = (wchar_t)towlower(c);
    {
        std::lock_guard<std::mutex> lk(m_withheldMtx);
        auto it = m_probeCache.find(folded);
        if (it != m_probeCache.end() && it->second.size == size && it->second.mtime == mtime) return it->second.protectedFile;
    }
    const bool prot = ContentExtract::IsCompoundFile(path);
    std::lock_guard<std::mutex> lk(m_withheldMtx);
    if (m_probeCache.size() >= 1024) m_probeCache.clear();
    m_probeCache[folded] = ProbeEntry{ size, mtime, prot };
    return prot;
}

void ActivityStore::SignalSubject(WriterContext&, SubjectSignal signal)
{
    // Delivered by RunBatch once the transaction commits (a reader must be able to see the subject).
    m_jobSignals.push_back(std::move(signal));
}

void ActivityStore::DoWriteSummary(WriterContext& w, const SummaryWrite& s)
{
    // The subject may have been purged (or cleared) while the summary was being produced.
    int64_t id = 0, current = 0;
    std::string display;
    {
        sqlite3_stmt* q = w.Stmt("SELECT id, display, COALESCE(current_summary_id, 0) FROM subject WHERE key = ?1;");
        if (!q) throw std::runtime_error(sqlite3_errmsg(w.db));
        BindText(q, 1, s.subjectKey);
        if (sqlite3_step(q) == SQLITE_ROW)
        {
            id = sqlite3_column_int64(q, 0);
            display = ColU(q, 1);
            current = sqlite3_column_int64(q, 2);
        }
        sqlite3_reset(q);
    }
    if (!id || (s.subjectId && s.subjectId != id))
    {
        WARP_LOG_INFO("summary", "summary for a purged subject discarded");
        return;
    }
    if (s.makeCurrent && s.expectedSummaryId >= 0 && current != s.expectedSummaryId)
    {
        WARP_LOG_DEBUG("summary", "%s summary discarded: a newer summary was written meanwhile", s.method.c_str());
        return;
    }
    sqlite3_stmt* ins = w.Stmt(
        "INSERT INTO subject_summary (subject_id, brief, detailed, method, source, model, prompt_version, fingerprint, content_hash, "
        "input_chars, truncated, trigger_ms, created_ms, duration_ms, stats, source_modified_ms, content_sketch) "
        "VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17);");
    if (!ins) throw std::runtime_error(sqlite3_errmsg(w.db));
    sqlite3_bind_int64(ins, 1, id);
    sqlite3_bind_text(ins, 2, s.brief.c_str(), (int)s.brief.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 3, s.detailed.c_str(), (int)s.detailed.size(), SQLITE_TRANSIENT);
    BindText(ins, 4, s.method.empty() ? std::string("metadata") : s.method);
    BindText(ins, 5, s.source);
    BindText(ins, 6, s.model);
    sqlite3_bind_int(ins, 7, s.promptVersion);
    BindText(ins, 8, s.fingerprint);
    BindText(ins, 9, s.contentHash);
    sqlite3_bind_int64(ins, 10, s.inputChars);
    sqlite3_bind_int(ins, 11, s.truncated ? 1 : 0);
    sqlite3_bind_int64(ins, 12, s.triggerMs > 0 ? s.triggerMs : w.nowMs);
    sqlite3_bind_int64(ins, 13, w.nowMs);
    sqlite3_bind_int64(ins, 14, s.durationMs);
    BindText(ins, 15, s.statsJson);
    if (s.sourceModifiedMs > 0) sqlite3_bind_int64(ins, 16, s.sourceModifiedMs);
    else sqlite3_bind_null(ins, 16);
    BindText(ins, 17, s.contentSketch);
    Step(w.db, ins);
    const int64_t summaryId = sqlite3_last_insert_rowid(w.db);
    const int64_t seq = w.NextChangeSeq();
    if (!s.episodeId.empty())
    {
        RememberEpisodeSummary(w, s.episodeId, id, summaryId);   // for the episode's rows stored after this
        // The rows of the focus episode whose window text this version describes (written before it was ready).
        sqlite3_stmt* l = w.Stmt("UPDATE app_focus_activity SET summary_id = ?2 WHERE subject_id = ?1 AND id IN "
                                 "(SELECT raw_id FROM activity_episode WHERE kind = 'focus' AND episode_id = ?3);");
        if (!l) throw std::runtime_error(sqlite3_errmsg(w.db));
        sqlite3_bind_int64(l, 1, id);
        sqlite3_bind_int64(l, 2, summaryId);
        BindText(l, 3, s.episodeId);
        Step(w.db, l);
    }
    if (!s.makeCurrent)
    {
        // What one visit showed: the subject keeps its current summary and search text.
        sqlite3_stmt* up = w.Stmt("UPDATE subject SET change_seq = ?2 WHERE id = ?1;");
        if (!up) throw std::runtime_error(sqlite3_errmsg(w.db));
        sqlite3_bind_int64(up, 1, id);
        sqlite3_bind_int64(up, 2, seq);
        Step(w.db, up);
        return;
    }
    sqlite3_stmt* up = w.Stmt(
        "UPDATE subject SET current_summary_id = ?2, state = 'ready', state_detail = ?3, attempts = 0, next_attempt_ms = 0, "
        "fingerprint = ?4, change_seq = ?5 WHERE id = ?1;");
    if (!up) throw std::runtime_error(sqlite3_errmsg(w.db));
    sqlite3_bind_int64(up, 1, id);
    sqlite3_bind_int64(up, 2, summaryId);
    BindText(up, 3, s.stateDetail);
    BindText(up, 4, s.fingerprint);
    sqlite3_bind_int64(up, 5, seq);
    Step(w.db, up);
    // Activity rows from the triggering activity on (and rows that never had a summary) now point at this version.
    static const char* const kLink[] = {
        "UPDATE file_activity SET summary_id = ?2 WHERE subject_id = ?1 AND (summary_id IS NULL OR event_ms >= ?3);",
        "UPDATE app_launch_activity SET summary_id = ?2 WHERE subject_id = ?1 AND (summary_id IS NULL OR event_ms >= ?3);",
        "UPDATE browsing_activity SET summary_id = ?2 WHERE subject_id = ?1 AND (summary_id IS NULL OR event_ms >= ?3);",
        "UPDATE app_focus_activity SET summary_id = ?2 WHERE subject_id = ?1 AND (summary_id IS NULL OR event_ms >= ?3);",
    };
    for (const char* sql : kLink)
    {
        sqlite3_stmt* l = w.Stmt(sql);
        if (!l) throw std::runtime_error(sqlite3_errmsg(w.db));
        sqlite3_bind_int64(l, 1, id);
        sqlite3_bind_int64(l, 2, summaryId);
        sqlite3_bind_int64(l, 3, s.triggerMs > 0 ? s.triggerMs : w.nowMs);
        Step(w.db, l);
    }
    if (m_ftsAvailable)
    {
        sqlite3_stmt* d = w.Stmt("DELETE FROM summary_fts WHERE rowid = ?1;");
        if (d) { sqlite3_bind_int64(d, 1, id); Step(w.db, d); }
        sqlite3_stmt* f = w.Stmt("INSERT INTO summary_fts (rowid, display, brief, detailed) VALUES (?1, ?2, ?3, ?4);");
        if (f)
        {
            sqlite3_bind_int64(f, 1, id);
            BindText(f, 2, display);
            BindText(f, 3, s.brief);
            BindText(f, 4, s.detailed);
            Step(w.db, f);
        }
    }
}

bool ActivityStore::WriteSummary(const SummaryWrite& s)
{
    if (s.subjectKey.empty() || s.brief.empty() || s.detailed.empty()) return false;
    return Enqueue([this, s](WriterContext& w) { DoWriteSummary(w, s); }, true);
}

bool ActivityStore::LinkEpisodeSummary(const std::string& episodeId, int64_t subjectId, int64_t summaryId)
{
    if (episodeId.empty() || subjectId <= 0 || summaryId <= 0) return false;
    return Enqueue([this, episodeId, subjectId, summaryId](WriterContext& w)
    {
        sqlite3_stmt* q = w.Stmt("SELECT 1 FROM subject_summary WHERE id = ?1 AND subject_id = ?2;");
        if (!q) throw std::runtime_error(sqlite3_errmsg(w.db));
        sqlite3_bind_int64(q, 1, summaryId);
        sqlite3_bind_int64(q, 2, subjectId);
        const bool exists = sqlite3_step(q) == SQLITE_ROW;
        sqlite3_reset(q);
        if (!exists) return;                                     // purged meanwhile
        RememberEpisodeSummary(w, episodeId, subjectId, summaryId);
        sqlite3_stmt* l = w.Stmt("UPDATE app_focus_activity SET summary_id = ?2 WHERE subject_id = ?1 AND id IN "
                                 "(SELECT raw_id FROM activity_episode WHERE kind = 'focus' AND episode_id = ?3);");
        if (!l) throw std::runtime_error(sqlite3_errmsg(w.db));
        sqlite3_bind_int64(l, 1, subjectId);
        sqlite3_bind_int64(l, 2, summaryId);
        BindText(l, 3, episodeId);
        Step(w.db, l);
    }, true);
}

void ActivityStore::RememberEpisodeSummary(WriterContext& w, const std::string& episodeId, int64_t subjectId, int64_t summaryId)
{
    if (episodeId.empty() || subjectId <= 0 || summaryId <= 0) return;
    if (m_episodeSummaries.size() >= 256 && !m_episodeSummaries.count(episodeId))
    {
        auto oldest = m_episodeSummaries.begin();
        for (auto it = m_episodeSummaries.begin(); it != m_episodeSummaries.end(); ++it)
            if (it->second.sinceMs < oldest->second.sinceMs) oldest = it;
        m_episodeSummaries.erase(oldest);
    }
    m_episodeSummaries[episodeId] = EpisodeSummary{ subjectId, summaryId, w.nowMs };
}

int64_t ActivityStore::EpisodeSummaryFor(WriterContext& w, const std::string& episodeId, int64_t subjectId)
{
    if (episodeId.empty()) return 0;
    auto it = m_episodeSummaries.find(episodeId);
    if (it == m_episodeSummaries.end() || it->second.subjectId != subjectId) return 0;
    sqlite3_stmt* q = w.Stmt("SELECT 1 FROM subject_summary WHERE id = ?1 AND subject_id = ?2;");
    if (!q) throw std::runtime_error(sqlite3_errmsg(w.db));
    sqlite3_bind_int64(q, 1, it->second.summaryId);
    sqlite3_bind_int64(q, 2, subjectId);
    const bool exists = sqlite3_step(q) == SQLITE_ROW;
    sqlite3_reset(q);
    if (!exists) { m_episodeSummaries.erase(it); return 0; }
    return it->second.summaryId;
}

void ActivityStore::DoWriteSubjectState(WriterContext& w, const SubjectStateWrite& s)
{
    sqlite3_stmt* st = w.Stmt(
        "UPDATE subject SET state = COALESCE(?2, state), state_detail = ?3, next_attempt_ms = ?4, "
        "attempts = CASE WHEN ?5 THEN 0 ELSE attempts + ?6 END, fingerprint = COALESCE(?7, fingerprint) WHERE key = ?1 "
        "AND (?8 = 0 OR id = ?8);");
    if (!st) throw std::runtime_error(sqlite3_errmsg(w.db));
    BindText(st, 1, s.subjectKey);
    BindText(st, 2, s.state);
    BindText(st, 3, s.detail);
    sqlite3_bind_int64(st, 4, s.nextAttemptMs);
    sqlite3_bind_int(st, 5, s.resetAttempts ? 1 : 0);
    sqlite3_bind_int(st, 6, s.countAttempt ? 1 : 0);
    BindText(st, 7, s.fingerprint);
    sqlite3_bind_int64(st, 8, s.subjectId);
    Step(w.db, st);
}

bool ActivityStore::WriteSubjectState(const SubjectStateWrite& s)
{
    if (s.subjectKey.empty()) return false;
    return Enqueue([this, s](WriterContext& w) { DoWriteSubjectState(w, s); }, true);
}

void ActivityStore::DeleteSubjects(WriterContext& w, const std::string& whereSql, const std::vector<std::string>& args)
{
    {
        Statement drop(w.db, "DROP TABLE IF EXISTS temp.gone_subjects;");
        Step(w.db, drop);
    }
    {
        Statement create(w.db, "CREATE TEMP TABLE gone_subjects (id INTEGER PRIMARY KEY);");
        Step(w.db, create);
    }
    const std::string collect = "INSERT INTO temp.gone_subjects (id) SELECT id FROM subject WHERE " + whereSql + ";";
    {
        Statement st(w.db, collect.c_str());
        for (size_t i = 0; i < args.size(); ++i) BindText(st, (int)i + 1, args[i]);
        Step(w.db, st);
    }
    static const char* const kSteps[] = {
        "DELETE FROM context_summary WHERE id IN (SELECT context_id FROM context_summary_subject WHERE subject_id IN (SELECT id FROM temp.gone_subjects));",
        "DELETE FROM subject_summary WHERE subject_id IN (SELECT id FROM temp.gone_subjects);",
        "UPDATE file_activity SET subject_id = NULL, summary_id = NULL WHERE subject_id IN (SELECT id FROM temp.gone_subjects);",
        "UPDATE app_launch_activity SET subject_id = NULL, summary_id = NULL WHERE subject_id IN (SELECT id FROM temp.gone_subjects);",
        "UPDATE browsing_activity SET subject_id = NULL, summary_id = NULL WHERE subject_id IN (SELECT id FROM temp.gone_subjects);",
        "UPDATE app_focus_activity SET subject_id = NULL, summary_id = NULL WHERE subject_id IN (SELECT id FROM temp.gone_subjects);",
        "DELETE FROM subject WHERE id IN (SELECT id FROM temp.gone_subjects);",
    };
    for (const char* sql : kSteps)
    {
        Statement st(w.db, sql);
        Step(w.db, st);
    }
    if (m_ftsAvailable)
    {
        Statement st(w.db, "DELETE FROM summary_fts WHERE rowid IN (SELECT id FROM temp.gone_subjects);");
        Step(w.db, st);
    }
    Statement done(w.db, "DROP TABLE temp.gone_subjects;");
    Step(w.db, done);
}

namespace
{
    const char* const kNoActivity =
        "NOT EXISTS (SELECT 1 FROM file_activity a WHERE a.subject_id = subject.id) "
        "AND NOT EXISTS (SELECT 1 FROM app_launch_activity a WHERE a.subject_id = subject.id) "
        "AND NOT EXISTS (SELECT 1 FROM browsing_activity a WHERE a.subject_id = subject.id) "
        "AND NOT EXISTS (SELECT 1 FROM app_focus_activity a WHERE a.subject_id = subject.id)";
}

void ActivityStore::DeleteOrphanSubjects(WriterContext& w, int64_t olderThanMs)
{
    DeleteSubjects(w, std::string("last_ms < CAST(?1 AS INTEGER) AND ") + kNoActivity, { std::to_string(olderThanMs) });
}

void ActivityStore::PurgeSummaries(WriterContext& w, const PurgeSpec& spec)
{
    if (!spec.entityKey.empty())
        DeleteSubjects(w, "key = ?1 OR (kind = 'app' AND key LIKE ?2 || '#%' ESCAPE '^')", { spec.entityKey, EscapeLike(spec.entityKey) });
    if (!spec.domain.empty())
    {
        const std::string exact = EntityKey::Key(spec.domain);
        DeleteSubjects(w, "kind = 'web' AND (host = ?1 OR host LIKE '%.' || ?2 ESCAPE '^')", { exact, EscapeLike(exact) });
    }
    if (!spec.pathPrefix.empty())
    {
        std::string exact = EntityKey::FileKey(spec.pathPrefix);
        while (exact.size() > 3 && exact.back() == '\\') exact.pop_back();
        std::string p = EscapeLike(exact);
        if (!p.empty() && p.back() == '\\') p.pop_back();
        DeleteSubjects(w, "kind IN ('document','image') AND (key = ?1 OR key LIKE ?2 || '\\%' ESCAPE '^')", { exact, p });
    }
    if (spec.startUtc > 0 || spec.endUtc > 0)
    {
        const int64_t a = spec.startUtc * 1000;
        const int64_t b = spec.endUtc > 0 ? spec.endUtc * 1000 + 999 : INT64_MAX;
        // Subjects whose only activity was inside the range disappear; context summaries of overlapping windows too.
        DeleteSubjects(w, std::string("id IN (SELECT id FROM temp.purge_subjects) AND ") + kNoActivity, {});
        Statement st(w.db, "DELETE FROM context_summary WHERE end_ms >= ?1 AND start_ms <= ?2;");
        sqlite3_bind_int64(st, 1, a);
        sqlite3_bind_int64(st, 2, b);
        Step(w.db, st);
    }
}

void ActivityStore::SummaryMaintenance(WriterContext& w)
{
    const int64_t cut = w.nowMs - (int64_t)m_summaryRetentionDays.load() * 86400000LL;
    DeleteOrphanSubjects(w, cut);
    {
        Statement st(w.db, "DELETE FROM context_summary WHERE end_ms < ?1;");
        sqlite3_bind_int64(st, 1, cut);
        Step(w.db, st);
    }
    // Superseded summary versions that no stored activity row refers to any more - except a visit's version whose
    // episode rows are still to come (kept for a few hours).
    for (auto it = m_episodeSummaries.begin(); it != m_episodeSummaries.end();)
        it = w.nowMs - it->second.sinceMs > 6 * 3600000LL ? m_episodeSummaries.erase(it) : std::next(it);
    static const char* const kLive[] = {
        "DROP TABLE IF EXISTS temp.live_summaries;",
        "CREATE TEMP TABLE live_summaries (id INTEGER PRIMARY KEY);",
        "INSERT OR IGNORE INTO temp.live_summaries SELECT current_summary_id FROM subject WHERE current_summary_id IS NOT NULL;",
        "INSERT OR IGNORE INTO temp.live_summaries SELECT DISTINCT summary_id FROM file_activity WHERE summary_id IS NOT NULL;",
        "INSERT OR IGNORE INTO temp.live_summaries SELECT DISTINCT summary_id FROM app_launch_activity WHERE summary_id IS NOT NULL;",
        "INSERT OR IGNORE INTO temp.live_summaries SELECT DISTINCT summary_id FROM browsing_activity WHERE summary_id IS NOT NULL;",
        "INSERT OR IGNORE INTO temp.live_summaries SELECT DISTINCT summary_id FROM app_focus_activity WHERE summary_id IS NOT NULL;",
    };
    for (const char* sql : kLive)
    {
        Statement st(w.db, sql);
        Step(w.db, st);
    }
    for (const auto& kv : m_episodeSummaries)
    {
        Statement st(w.db, "INSERT OR IGNORE INTO temp.live_summaries (id) VALUES (?1);");
        sqlite3_bind_int64(st, 1, kv.second.summaryId);
        Step(w.db, st);
    }
    static const char* const kPrune[] = {
        "DELETE FROM subject_summary WHERE id NOT IN (SELECT id FROM temp.live_summaries);",
        "DROP TABLE temp.live_summaries;",
    };
    for (const char* sql : kPrune)
    {
        Statement st(w.db, sql);
        Step(w.db, st);
    }
}

// =====================================================================
// Reads
// =====================================================================
bool ActivityStore::GetSubject(const std::string& key, SubjectInfo& out)
{
    ReadLease rl = AcquireReader();
    if (!rl || key.empty()) return false;
    const std::string sql = std::string("SELECT ") + kSubjectCols +
        "FROM subject s LEFT JOIN subject_summary m ON m.id = s.current_summary_id WHERE s.key = ?1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
    BindText(st, 1, key);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    if (found) out = ReadSubject(st);
    sqlite3_finalize(st);
    return found;
}

bool ActivityStore::GetSubjectById(int64_t id, SubjectInfo& out)
{
    ReadLease rl = AcquireReader();
    if (!rl || id <= 0) return false;
    const std::string sql = std::string("SELECT ") + kSubjectCols +
        "FROM subject s LEFT JOIN subject_summary m ON m.id = s.current_summary_id WHERE s.id = ?1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, id);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    if (found) out = ReadSubject(st);
    sqlite3_finalize(st);
    return found;
}

std::vector<SubjectInfo> ActivityStore::GetSubjects(const std::vector<std::string>& keys)
{
    std::vector<SubjectInfo> out;
    ReadLease rl = AcquireReader();
    if (!rl) return out;
    const std::string sql = std::string("SELECT ") + kSubjectCols +
        "FROM subject s LEFT JOIN subject_summary m ON m.id = s.current_summary_id WHERE s.key = ?1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
    for (const std::string& k : keys)
    {
        sqlite3_reset(st);
        BindText(st, 1, k);
        if (!k.empty() && sqlite3_step(st) == SQLITE_ROW) out.push_back(ReadSubject(st));
    }
    sqlite3_finalize(st);
    return out;
}

std::vector<SubjectInfo> ActivityStore::PendingSubjects(int64_t sinceMs, int64_t nowMs, int limit)
{
    std::vector<SubjectInfo> out;
    ReadLease rl = AcquireReader();
    if (!rl) return out;
    const std::string sql = std::string("SELECT ") + kSubjectCols +
        "FROM subject s LEFT JOIN subject_summary m ON m.id = s.current_summary_id "
        "WHERE s.state IN ('pending','failed') AND s.last_ms >= ?1 AND s.next_attempt_ms <= ?2 ORDER BY s.last_ms DESC LIMIT ?3;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_int64(st, 1, sinceMs);
    sqlite3_bind_int64(st, 2, nowMs);
    sqlite3_bind_int(st, 3, limit > 0 ? limit : 100);
    while (sqlite3_step(st) == SQLITE_ROW) out.push_back(ReadSubject(st));
    sqlite3_finalize(st);
    return out;
}

std::vector<SubjectInfo> ActivityStore::SearchSubjects(const std::string& query, uint32_t kinds, int limit)
{
    std::vector<SubjectInfo> out;
    ReadLease rl = AcquireReader();
    if (!rl) return out;
    limit = (std::max)(1, (std::min)(limit, 200));
    if (!kinds) kinds = SUBJECT_ALL;
    sqlite3_stmt* st = nullptr;
    const std::string fts = FtsQuery(query);
    if (fts.empty()) return out;
    if (m_ftsAvailable)
    {
        const std::string sql = std::string("SELECT ") + kSubjectCols +
            "FROM summary_fts f JOIN subject s ON s.id = f.rowid LEFT JOIN subject_summary m ON m.id = s.current_summary_id "
            "WHERE summary_fts MATCH ?1 AND (" + kKindBitSql + " & ?2) <> 0 ORDER BY bm25(summary_fts, 4.0, 2.0, 1.0), s.last_ms DESC LIMIT ?3;";
        if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
        BindText(st, 1, fts);
    }
    else
    {
        const std::string sql = std::string("SELECT ") + kSubjectCols +
            "FROM subject s LEFT JOIN subject_summary m ON m.id = s.current_summary_id "
            "WHERE (s.display LIKE '%' || ?1 || '%' ESCAPE '^' OR m.brief LIKE '%' || ?1 || '%' ESCAPE '^' "
            "OR m.detailed LIKE '%' || ?1 || '%' ESCAPE '^') AND (" + kKindBitSql + " & ?2) <> 0 ORDER BY s.last_ms DESC LIMIT ?3;";
        if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
        BindText(st, 1, EscapeLike(query));
    }
    sqlite3_bind_int(st, 2, (int)kinds);
    sqlite3_bind_int(st, 3, limit);
    while (sqlite3_step(st) == SQLITE_ROW) out.push_back(ReadSubject(st));
    sqlite3_finalize(st);
    return out;
}

std::vector<WindowSubject> ActivityStore::WindowSubjects(int64_t startMs, int64_t endMs, uint32_t kinds, int limit)
{
    std::vector<WindowSubject> out;
    if (endMs <= startMs) return out;
    if (!kinds) kinds = SUBJECT_ALL;
    ReadLease rl = AcquireReader();
    if (!rl) return out;
    sqlite3* db = rl.get();
    struct Acc
    {
        double active = 0;
        int opens = 0, launches = 0, visits = 0, sessions = 0, dwell = 0;
        std::set<int64_t> editMinutes;
        int64_t last = 0;
        std::map<std::wstring, double> apps;
        // The model-written version the subject's rows linked last inside the window: what the item was then
        // (a page or a window shows different things over time; a document changes between versions).
        int64_t linked = 0, linkedMs = 0;
        void Link(int64_t summaryId, int64_t ms)
        {
            if (summaryId && ms >= linkedMs) { linked = summaryId; linkedMs = ms; }
        }
    };
    std::unordered_map<int64_t, Acc> acc;
    // One consistent snapshot of all four tables.
    sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr);
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT f.subject_id, f.action, f.event_ms, f.source_exe, "
                                   "CASE WHEN m.method = 'model' THEN m.id ELSE 0 END FROM file_activity f "
                                   "LEFT JOIN subject_summary m ON m.id = f.summary_id "
                                   "WHERE f.subject_id IS NOT NULL AND f.event_ms BETWEEN ?1 AND ?2;", -1, &st, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, startMs);
            sqlite3_bind_int64(st, 2, endMs);
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                Acc& a = acc[sqlite3_column_int64(st, 0)];
                const std::string action = ColU(st, 1);
                const int64_t ms = sqlite3_column_int64(st, 2);
                if (action == "OPEN") ++a.opens;
                else if (action == "MODIFY" || action == "CREATE") a.editMinutes.insert(ms / 60000);
                a.last = (std::max)(a.last, ms);
                a.Link(sqlite3_column_int64(st, 4), ms);
            }
            sqlite3_finalize(st);
        }
        if (sqlite3_prepare_v2(db, "SELECT subject_id, event_ms FROM app_launch_activity "
                                   "WHERE subject_id IS NOT NULL AND event_ms BETWEEN ?1 AND ?2;", -1, &st, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, startMs);
            sqlite3_bind_int64(st, 2, endMs);
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                Acc& a = acc[sqlite3_column_int64(st, 0)];
                ++a.launches;
                a.last = (std::max)(a.last, sqlite3_column_int64(st, 1));
            }
            sqlite3_finalize(st);
        }
        if (sqlite3_prepare_v2(db, "SELECT b.subject_id, b.event_ms, COALESCE(b.dwell_secs, 0), b.browser, "
                                   "CASE WHEN m.method = 'model' THEN m.id ELSE 0 END FROM browsing_activity b "
                                   "LEFT JOIN subject_summary m ON m.id = b.summary_id "
                                   "WHERE b.subject_id IS NOT NULL AND b.event_ms BETWEEN ?1 AND ?2;", -1, &st, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, startMs);
            sqlite3_bind_int64(st, 2, endMs);
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                Acc& a = acc[sqlite3_column_int64(st, 0)];
                ++a.visits;
                a.dwell += (std::max)(0, sqlite3_column_int(st, 2));
                a.last = (std::max)(a.last, sqlite3_column_int64(st, 1));
                a.apps[ColW(st, 3)] += 1;
                a.Link(sqlite3_column_int64(st, 4), sqlite3_column_int64(st, 1));
            }
            sqlite3_finalize(st);
        }
        if (sqlite3_prepare_v2(db, "SELECT f.subject_id, f.start_ts, f.end_ts, f.duration_secs, COALESCE(f.active_secs, -1), f.exe_name, "
                                   "CASE WHEN m.method = 'model' THEN m.id ELSE 0 END FROM app_focus_activity f "
                                   "LEFT JOIN subject_summary m ON m.id = f.summary_id "
                                   "WHERE f.subject_id IS NOT NULL AND f.end_ts * 1000 >= ?1 AND f.start_ts * 1000 <= ?2;",
                               -1, &st, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, startMs);
            sqlite3_bind_int64(st, 2, endMs);
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                Acc& a = acc[sqlite3_column_int64(st, 0)];
                const int64_t s = sqlite3_column_int64(st, 1) * 1000, e = sqlite3_column_int64(st, 2) * 1000;
                const int duration = sqlite3_column_int(st, 3), active = sqlite3_column_int(st, 4);
                double clipped = 0;
                if (active > 0)
                {
                    const double overlap = (double)((std::max)(int64_t(0), (std::min)(e, endMs) - (std::max)(s, startMs)));
                    clipped = duration > 0 ? active * (std::min)(1.0, overlap / 1000.0 / duration) : active;
                }
                a.active += clipped;
                ++a.sessions;
                a.last = (std::max)(a.last, (std::min)(e, endMs));
                a.apps[ColW(st, 5)] += clipped + 1;
                a.Link(sqlite3_column_int64(st, 6), (std::min)(e, endMs));
            }
            sqlite3_finalize(st);
        }
    }
    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
    if (acc.empty()) return out;

    const std::string sql = std::string("SELECT ") + kSubjectCols +
        "FROM subject s LEFT JOIN subject_summary m ON m.id = s.current_summary_id WHERE s.id = ?1;";
    const std::string versionSql = std::string("SELECT ") + kSubjectCols +
        "FROM subject_summary m JOIN subject s ON s.id = m.subject_id WHERE m.id = ?1 AND m.subject_id = ?2;";
    sqlite3_stmt* st = nullptr;
    sqlite3_stmt* version = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
    if (sqlite3_prepare_v2(db, versionSql.c_str(), -1, &version, nullptr) != SQLITE_OK) version = nullptr;
    for (auto& kv : acc)
    {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, kv.first);
        if (sqlite3_step(st) != SQLITE_ROW) continue;
        WindowSubject ws;
        ws.subject = ReadSubject(st);
        if (!(SubjectKindBit(ws.subject.kind) & kinds)) continue;
        const Acc& a = kv.second;
        if (version && a.linked && a.linked != ws.subject.summaryId)
        {
            sqlite3_reset(version);
            sqlite3_bind_int64(version, 1, a.linked);
            sqlite3_bind_int64(version, 2, kv.first);
            if (sqlite3_step(version) == SQLITE_ROW) ws.subject = ReadSubject(version);
        }
        ws.activeSecs = (int)(a.active + 0.5);
        ws.opens = a.opens;
        ws.edits = (int)a.editMinutes.size();
        ws.visits = a.visits;
        ws.launches = a.launches;
        ws.sessions = a.sessions;
        ws.dwellSecs = a.dwell;
        ws.lastMs = a.last;
        double best = -1;
        for (const auto& app : a.apps)
            if (!app.first.empty() && app.second > best) { best = app.second; ws.app = app.first; }
        ws.score = ws.activeSecs + 60.0 * ws.opens + 90.0 * ws.edits + 30.0 * ws.visits + 0.5 * ws.dwellSecs + 20.0 * ws.launches;
        out.push_back(std::move(ws));
    }
    sqlite3_finalize(st);
    if (version) sqlite3_finalize(version);
    std::sort(out.begin(), out.end(), [](const WindowSubject& a, const WindowSubject& b)
    {
        if (a.score != b.score) return a.score > b.score;
        if (a.lastMs != b.lastMs) return a.lastMs > b.lastMs;
        return a.subject.id < b.subject.id;
    });
    if (limit > 0 && (int)out.size() > limit) out.resize((size_t)limit);
    return out;
}

std::vector<ActivityItem> ActivityStore::QueryActivity(int64_t startMs, int64_t endMs, uint32_t kinds, int limit,
                                                       int64_t beforeMs, const std::string& beforeType, int64_t beforeId)
{
    std::vector<ActivityItem> out;
    ReadLease rl = AcquireReader();
    if (!rl) return out;
    if (!kinds) kinds = SUBJECT_ALL;
    limit = (std::max)(1, (std::min)(limit, 1000));
    const std::string sql = std::string(
        "SELECT t.type, t.id, t.start_ms, t.end_ms, t.action, t.app, t.title, t.path, t.active, t.subject_id, "
        "s.key, s.kind, s.state, s.display, s.locator, t.summary_id, m.brief, m.detailed, m.method, s.context, "
        "COALESCE(m.source_modified_ms, 0) FROM ("
        "  SELECT 'file' AS type, id, event_ms AS start_ms, event_ms AS end_ms, action, source_exe AS app, NULL AS title, path, "
        "         NULL AS active, subject_id, summary_id FROM file_activity WHERE subject_id IS NOT NULL AND event_ms BETWEEN ?1 AND ?2 "
        "  UNION ALL SELECT 'launch', id, event_ms, event_ms, 'launch', exe_name, NULL, exe_path, NULL, subject_id, summary_id "
        "         FROM app_launch_activity WHERE subject_id IS NOT NULL AND event_ms BETWEEN ?1 AND ?2 "
        "  UNION ALL SELECT 'browse', id, event_ms, event_ms, 'visit', browser, title, url, NULL, subject_id, summary_id "
        "         FROM browsing_activity WHERE subject_id IS NOT NULL AND event_ms BETWEEN ?1 AND ?2 "
        "  UNION ALL SELECT 'focus', id, start_ts * 1000, event_ms, 'focus', exe_name, window_title, COALESCE(doc_display, exe_path), "
        "         active_secs, subject_id, summary_id FROM app_focus_activity WHERE subject_id IS NOT NULL AND event_ms >= ?1 AND start_ts * 1000 <= ?2"
        ") t JOIN subject s ON s.id = t.subject_id LEFT JOIN subject_summary m ON m.id = t.summary_id "
        "WHERE (") + kKindBitSql + " & ?3) <> 0 "
        "AND (?4 = 0 OR t.end_ms < ?4 OR (t.end_ms = ?4 AND (t.type < ?5 OR (t.type = ?5 AND t.id < ?6)))) "
        "ORDER BY t.end_ms DESC, t.type DESC, t.id DESC LIMIT ?7;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
    {
        WARP_LOG_WARN("store", "activity query failed: %s", sqlite3_errmsg(rl.get()));
        return out;
    }
    sqlite3_bind_int64(st, 1, startMs);
    sqlite3_bind_int64(st, 2, endMs > 0 ? endMs : INT64_MAX);
    sqlite3_bind_int(st, 3, (int)kinds);
    sqlite3_bind_int64(st, 4, beforeMs);
    BindText(st, 5, beforeType.empty() ? std::string("~") : beforeType);
    sqlite3_bind_int64(st, 6, beforeId);
    sqlite3_bind_int(st, 7, limit);
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        ActivityItem a;
        a.type = ColU(st, 0);
        a.id = sqlite3_column_int64(st, 1);
        a.startMs = sqlite3_column_int64(st, 2);
        a.endMs = sqlite3_column_int64(st, 3);
        a.action = ColU(st, 4);
        a.app = ColW(st, 5);
        a.title = ColW(st, 6);
        a.path = ColW(st, 7);
        a.activeSecs = sqlite3_column_type(st, 8) == SQLITE_NULL ? -1 : sqlite3_column_int(st, 8);
        a.subjectId = sqlite3_column_int64(st, 9);
        a.subjectKey = ColU(st, 10);
        a.subjectKind = ColU(st, 11);
        a.subjectState = ColU(st, 12);
        a.subjectDisplay = ColW(st, 13);
        a.subjectLocator = ColW(st, 14);
        a.summaryId = sqlite3_column_int64(st, 15);
        a.brief = ColU(st, 16);
        a.detailed = ColU(st, 17);
        a.method = ColU(st, 18);
        a.subjectContext = ColW(st, 19);
        a.sourceModifiedMs = sqlite3_column_int64(st, 20);
        out.push_back(std::move(a));
    }
    sqlite3_finalize(st);
    return out;
}

std::vector<SubjectInfo> ActivityStore::SummariesById(const std::vector<int64_t>& summaryIds)
{
    std::vector<SubjectInfo> out;
    ReadLease rl = AcquireReader();
    if (!rl) return out;
    const std::string sql = std::string("SELECT ") + kSubjectCols +
        "FROM subject_summary m JOIN subject s ON s.id = m.subject_id WHERE m.id = ?1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
    for (int64_t id : summaryIds)
    {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, id);
        if (sqlite3_step(st) == SQLITE_ROW) out.push_back(ReadSubject(st));
    }
    sqlite3_finalize(st);
    return out;
}

bool ActivityStore::LatestContentSummary(int64_t subjectId, SubjectInfo& out)
{
    ReadLease rl = AcquireReader();
    if (!rl || !subjectId) return false;
    const std::string sql = std::string("SELECT ") + kSubjectCols +
        "FROM subject_summary m JOIN subject s ON s.id = m.subject_id "
        "WHERE m.subject_id = ?1 AND COALESCE(m.content_sketch, '') <> '' ORDER BY m.id DESC LIMIT 1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, subjectId);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    if (found) out = ReadSubject(st);
    sqlite3_finalize(st);
    return found;
}

// =====================================================================
// Context summaries
// =====================================================================
namespace
{
    const char* const kContextCols =
        "id, start_ms, end_ms, scope, kind, signature, brief, detailed, method, model, prompt_version, item_count, items, created_ms, duration_ms ";

    ContextSummaryRow ReadContext(sqlite3_stmt* st)
    {
        ContextSummaryRow r;
        r.id = sqlite3_column_int64(st, 0);
        r.startMs = sqlite3_column_int64(st, 1);
        r.endMs = sqlite3_column_int64(st, 2);
        r.scope = ColU(st, 3);
        r.kind = ColU(st, 4);
        r.signature = ColU(st, 5);
        r.brief = ColU(st, 6);
        r.detailed = ColU(st, 7);
        r.method = ColU(st, 8);
        r.model = ColU(st, 9);
        r.promptVersion = sqlite3_column_int(st, 10);
        r.itemCount = sqlite3_column_int(st, 11);
        r.itemsJson = ColU(st, 12);
        r.createdMs = sqlite3_column_int64(st, 13);
        r.durationMs = sqlite3_column_int64(st, 14);
        return r;
    }
}

bool ActivityStore::FindContextSummary(const std::string& scope, const std::string& signature, ContextSummaryRow& out)
{
    ReadLease rl = AcquireReader();
    if (!rl) return false;
    const std::string sql = std::string("SELECT ") + kContextCols + "FROM context_summary WHERE scope = ?1 AND signature = ?2 ORDER BY id DESC LIMIT 1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
    BindText(st, 1, scope);
    BindText(st, 2, signature);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    if (found) out = ReadContext(st);
    sqlite3_finalize(st);
    return found;
}

bool ActivityStore::FindRecentContextSummary(const std::string& scope, int64_t windowMs, int64_t endFromMs, int64_t endToMs,
                                             ContextSummaryRow& out)
{
    ReadLease rl = AcquireReader();
    if (!rl) return false;
    const std::string sql = std::string("SELECT ") + kContextCols +
        "FROM context_summary WHERE scope = ?1 AND kind = 'window' AND end_ms - start_ms BETWEEN ?2 AND ?3 "
        "AND end_ms BETWEEN ?4 AND ?5 ORDER BY end_ms DESC, id DESC LIMIT 1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
    BindText(st, 1, scope);
    sqlite3_bind_int64(st, 2, windowMs - 120000);
    sqlite3_bind_int64(st, 3, windowMs + 120000);
    sqlite3_bind_int64(st, 4, endFromMs);
    sqlite3_bind_int64(st, 5, endToMs);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    if (found) out = ReadContext(st);
    sqlite3_finalize(st);
    return found;
}

bool ActivityStore::GetContextSummaryById(int64_t id, ContextSummaryRow& out)
{
    ReadLease rl = AcquireReader();
    if (!rl) return false;
    const std::string sql = std::string("SELECT ") + kContextCols + "FROM context_summary WHERE id = ?1;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, id);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    if (found) out = ReadContext(st);
    sqlite3_finalize(st);
    return found;
}

std::vector<ContextSummaryRow> ActivityStore::ListContextSummaries(int64_t startMs, int64_t endMs, const std::string& kind, int limit)
{
    std::vector<ContextSummaryRow> out;
    ReadLease rl = AcquireReader();
    if (!rl) return out;
    const std::string sql = std::string("SELECT ") + kContextCols +
        "FROM context_summary WHERE end_ms >= ?1 AND start_ms <= ?2 AND (?3 IS NULL OR kind = ?3) ORDER BY end_ms DESC, id DESC LIMIT ?4;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_int64(st, 1, startMs);
    sqlite3_bind_int64(st, 2, endMs > 0 ? endMs : INT64_MAX);
    BindText(st, 3, kind);
    sqlite3_bind_int(st, 4, (std::max)(1, (std::min)(limit, 500)));
    while (sqlite3_step(st) == SQLITE_ROW) out.push_back(ReadContext(st));
    sqlite3_finalize(st);
    return out;
}

bool ActivityStore::HasContextSummary(const std::string& kind, const std::string& scope, int64_t startMs, int64_t endMs)
{
    ReadLease rl = AcquireReader();
    if (!rl) return false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), "SELECT 1 FROM context_summary WHERE kind = ?1 AND scope = ?2 AND start_ms = ?3 AND end_ms = ?4 LIMIT 1;",
                           -1, &st, nullptr) != SQLITE_OK) return false;
    BindText(st, 1, kind);
    BindText(st, 2, scope);
    sqlite3_bind_int64(st, 3, startMs);
    sqlite3_bind_int64(st, 4, endMs);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

int64_t ActivityStore::WriteContextSummary(const ContextSummaryRow& row, DWORD timeoutMs)
{
    auto id = std::make_shared<int64_t>(0);
    ContextSummaryRow copy = row;
    const bool ok = RunSync([this, copy, id](WriterContext& w)
    {
        // Every input subject must still exist: a purge while this summary was being written removes it.
        for (int64_t sid : copy.subjectIds)
        {
            sqlite3_stmt* q = w.Stmt("SELECT 1 FROM subject WHERE id = ?1;");
            if (!q) throw std::runtime_error(sqlite3_errmsg(w.db));
            sqlite3_bind_int64(q, 1, sid);
            const bool exists = sqlite3_step(q) == SQLITE_ROW;
            sqlite3_reset(q);
            if (!exists) return;
        }
        if (copy.kind == "hourly")
        {
            sqlite3_stmt* d = w.Stmt("DELETE FROM context_summary WHERE kind = 'hourly' AND scope = ?1 AND start_ms = ?2 AND end_ms = ?3;");
            if (d)
            {
                BindText(d, 1, copy.scope);
                sqlite3_bind_int64(d, 2, copy.startMs);
                sqlite3_bind_int64(d, 3, copy.endMs);
                Step(w.db, d);
            }
        }
        sqlite3_stmt* st = w.Stmt(
            "INSERT INTO context_summary (start_ms, end_ms, scope, kind, signature, brief, detailed, method, model, prompt_version, "
            "item_count, items, created_ms, duration_ms) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14);");
        if (!st) throw std::runtime_error(sqlite3_errmsg(w.db));
        sqlite3_bind_int64(st, 1, copy.startMs);
        sqlite3_bind_int64(st, 2, copy.endMs);
        BindText(st, 3, copy.scope);
        BindText(st, 4, copy.kind);
        BindText(st, 5, copy.signature);
        sqlite3_bind_text(st, 6, copy.brief.c_str(), (int)copy.brief.size(), SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, copy.detailed.c_str(), (int)copy.detailed.size(), SQLITE_TRANSIENT);
        BindText(st, 8, copy.method);
        BindText(st, 9, copy.model);
        sqlite3_bind_int(st, 10, copy.promptVersion);
        sqlite3_bind_int(st, 11, copy.itemCount);
        sqlite3_bind_text(st, 12, copy.itemsJson.c_str(), (int)copy.itemsJson.size(), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 13, w.nowMs);
        sqlite3_bind_int64(st, 14, copy.durationMs);
        Step(w.db, st);
        *id = sqlite3_last_insert_rowid(w.db);
        for (int64_t sid : copy.subjectIds)
        {
            sqlite3_stmt* l = w.Stmt("INSERT OR IGNORE INTO context_summary_subject (context_id, subject_id) VALUES (?1, ?2);");
            if (!l) throw std::runtime_error(sqlite3_errmsg(w.db));
            sqlite3_bind_int64(l, 1, *id);
            sqlite3_bind_int64(l, 2, sid);
            Step(w.db, l);
        }
        w.NextChangeSeq();
    }, timeoutMs);
    return ok ? *id : 0;
}

void ActivityStore::CountSummaries(int64_t& subjects, int64_t& summaries, int64_t& contextSummaries)
{
    subjects = summaries = contextSummaries = 0;
    ReadLease rl = AcquireReader(2000);
    if (!rl) return;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(rl.get(), "SELECT (SELECT COUNT(*) FROM subject), (SELECT COUNT(*) FROM subject_summary), "
                                     "(SELECT COUNT(*) FROM context_summary);", -1, &st, nullptr) != SQLITE_OK) return;
    if (sqlite3_step(st) == SQLITE_ROW)
    {
        subjects = sqlite3_column_int64(st, 0);
        summaries = sqlite3_column_int64(st, 1);
        contextSummaries = sqlite3_column_int64(st, 2);
    }
    sqlite3_finalize(st);
}
