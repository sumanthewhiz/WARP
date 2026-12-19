// ActivityStore schema v7: which records become subjects (documents, pages, apps and the app windows that
// show something specific), how summary versions link to activity rows (also to one visit only), search,
// context summaries, retention, the in-place v6 upgrade and every privacy path (purge by item / site /
// folder / time, clear all, late records after a purge, protected documents that are never recorded).
// Real SQLite files in %TEMP%.
#include "WarpTests.h"

#include "ActivityStore.h"
#include "AppCatalog.h"
#include "EntityKey.h"
#include "sqlite3.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <map>
#include <thread>

namespace
{
    void LoadCatalogOnce()
    {
        static const bool loaded = []
        {
            std::vector<std::string> problems;
            return AppCatalog::LoadEmbedded(problems);
        }();
        (void)loaded;
    }

    struct Fixture
    {
        wt::TempDir   dir;
        ActivityStore store;
        bool          open = false;

        explicit Fixture(IWriterSink* sink = nullptr)
        {
            LoadCatalogOnce();
            if (sink) store.AddSink(sink);
            open = store.Open(dir.File(L"warp.db"));
        }
        ~Fixture() { store.Close(); }
        bool Barrier() { return store.RunSync([](WriterContext&) {}, 30000); }

        SubjectInfo Subject(const std::string& key)
        {
            SubjectInfo s;
            store.GetSubject(key, s);
            return s;
        }
    };

    // Records every subject signal the writer delivers.
    struct SignalLog : IWriterSink
    {
        std::vector<SubjectSignal> signals;
        std::vector<std::string> withheld;
        int clears = 0, purges = 0;
        void OnSubjectSignal(WriterContext&, const SubjectSignal& s) override { signals.push_back(s); }
        void OnClearAll(WriterContext&) override { ++clears; }
        void OnPurge(WriterContext&) override { ++purges; }
        void OnWithhold(WriterContext&, const std::string& key) override { withheld.push_back(key); }
    };

    FileEventRecord File(const wchar_t* action, const std::wstring& path, const wchar_t* source, double actorQuality = -1,
                         int64_t eventMs = 0)
    {
        FileEventRecord r;
        r.action = action;
        r.path = path;
        r.source = source;
        r.eventMs = eventMs;
        r.ctx.evidence.actorQuality = actorQuality;
        return r;
    }

    LaunchEventRecord Launch(const std::wstring& exePath, double confidence, int64_t eventMs = 0)
    {
        LaunchEventRecord r;
        r.exePath = exePath;
        r.exeName = EntityKey::BaseName(exePath);
        r.ctx.confidence = confidence;
        r.eventMs = eventMs;
        return r;
    }

    BrowseEventRecord Visit(const std::wstring& url, const std::wstring& host, const std::wstring& title, int64_t eventMs = 0)
    {
        BrowseEventRecord r;
        r.browser = L"msedge.exe";
        r.url = url;
        r.host = host;
        r.title = title;
        r.eventMs = eventMs;
        return r;
    }

    FocusEventRecord Focus(const std::wstring& exePath, int activeSecs, int64_t endMs, const std::wstring& docPath = std::wstring())
    {
        FocusEventRecord r;
        r.exePath = exePath;
        r.exeName = EntityKey::BaseName(exePath);
        r.startMs = endMs - (int64_t)(std::max)(activeSecs, 1) * 1000;
        r.endMs = endMs;
        r.activeSecs = activeSecs;
        r.windowTitle = docPath.empty() ? std::wstring(L"Window") : EntityKey::BaseName(docPath) + L" - App";
        if (!docPath.empty())
        {
            r.docKey = EntityKey::FileKey(docPath);
            r.docDisplay = docPath;
            r.docType = "file";
            r.docResolution = "filename_candidate";
        }
        return r;
    }

    SummaryWrite Summary(const std::string& key, const std::string& brief, const std::string& detailed, int64_t triggerMs = 0,
                         const std::string& fingerprint = "1:1")
    {
        SummaryWrite w;
        w.subjectKey = key;
        w.brief = brief;
        w.detailed = detailed;
        w.method = "model";
        w.source = "ifilter";
        w.model = "qwen3.5-0.8b";
        w.fingerprint = fingerprint;
        w.promptVersion = 1;
        w.triggerMs = triggerMs;
        return w;
    }

    const std::wstring kDocs = L"C:\\Users\\Test\\Documents\\";
}

TEST(Store, CreatesSchemaV7AndArchivesOlderDatabasesUntouched)
{
    wt::TempDir dir;
    const std::wstring path = dir.File(L"warp.db");
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open16(path.c_str(), &db) == SQLITE_OK);
        sqlite3_exec(db, "CREATE TABLE legacy(x INTEGER); INSERT INTO legacy VALUES (42); PRAGMA user_version=5;", nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }
    ActivityStore store;
    REQUIRE(store.Open(path));
    CHECK_EQ(store.GetStats().schemaVersion, kStoreSchemaVersion);
    const std::wstring archived = store.ArchivedPath();
    REQUIRE(!archived.empty());
    CHECK(archived.find(L".v5-") != std::wstring::npos);
    store.Close();
    // The old file is kept as it was (never migrated); the new one is v7.
    sqlite3* old = nullptr;
    REQUIRE(sqlite3_open16(archived.c_str(), &old) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(old, "SELECT x FROM legacy;", -1, &st, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW);
    CHECK_EQ(sqlite3_column_int(st, 0), 42);
    sqlite3_finalize(st);
    sqlite3_close(old);
    // Reopening the v7 database archives nothing.
    ActivityStore again;
    REQUIRE(again.Open(path));
    CHECK(again.ArchivedPath().empty());
}

TEST(Store, OnlyExplicitOpensAndAttributedEditsCreateDocumentSubjects)
{
    SignalLog log;
    Fixture f(&log);
    REQUIRE(f.open);
    const std::wstring opened = kDocs + L"Plan.docx", edited = kDocs + L"Budget.xlsx", weak = kDocs + L"Weak.xlsx";
    const std::wstring scanned = kDocs + L"Scanned.pdf", photo = kDocs + L"Beach.JPG";
    f.store.RecordFile(File(L"OPEN", opened, L"recent"));              // Recent items: the user opened it
    f.store.RecordFile(File(L"MODIFY", edited, L"etw", 0.9));          // saved by the foreground app
    f.store.RecordFile(File(L"MODIFY", weak, L"etw", 0.2));            // unattributed write (indexer, sync)
    f.store.RecordFile(File(L"OPEN", scanned, L"etw", 0.9));           // a read: could be any process
    f.store.RecordFile(File(L"OPEN", photo, L"shell"));
    f.store.RecordFile(File(L"OPEN", kDocs + L"setup.exe", L"recent"));        // not a document
    f.store.RecordFile(File(L"OPEN", kDocs + L"~$Plan.docx", L"recent"));      // Office owner file
    REQUIRE(f.Barrier());
    const SubjectInfo plan = f.Subject(EntityKey::FileKey(opened));
    CHECK_EQ(plan.kind, std::string("document"));
    CHECK_EQ(plan.state, std::string("pending"));
    CHECK(plan.display == L"Plan.docx");
    CHECK_EQ(f.Subject(EntityKey::FileKey(edited)).kind, std::string("document"));
    CHECK_EQ(f.Subject(EntityKey::FileKey(photo)).kind, std::string("image"));
    CHECK(f.Subject(EntityKey::FileKey(weak)).id == 0);
    CHECK(f.Subject(EntityKey::FileKey(scanned)).id == 0);
    CHECK(f.Subject(EntityKey::FileKey(kDocs + L"setup.exe")).id == 0);
    CHECK(f.Subject(EntityKey::FileKey(kDocs + L"~$Plan.docx")).id == 0);
    // A later unqualified event links to the existing subject (and signals it) without creating others.
    f.store.RecordFile(File(L"OPEN", opened, L"etw", 0.1));
    REQUIRE(f.Barrier());
    int planSignals = 0;
    for (const SubjectSignal& s : log.signals)
        if (s.subject.key == EntityKey::FileKey(opened)) { ++planSignals; CHECK_EQ(s.subjectId, plan.id); }
    CHECK_EQ(planSignals, 2);
    CHECK(log.signals.front().created);
    CHECK(log.signals.front().qualified);
    const auto rows = f.store.QueryActivity(0, wt::NowMs() + 60000, SUBJECT_ALL, 100);
    int planRows = 0;
    for (const ActivityItem& a : rows) if (a.subjectKey == EntityKey::FileKey(opened)) ++planRows;
    CHECK_EQ(planRows, 2);
}

TEST(Store, LaunchesVisitsAndFocusSessionsCreateTheirSubjects)
{
    Fixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    f.store.RecordLaunch(Launch(L"C:\\Windows\\System32\\notepad.exe", 0.9));
    f.store.RecordLaunch(Launch(L"C:\\Tools\\updater.exe", 0.2));                       // background launch
    f.store.RecordBrowse(Visit(L"https://learn.microsoft.com/windows/win32/search/ifilter", L"learn.microsoft.com", L"IFilter"));
    f.store.RecordBrowse(Visit(L"", L"", L"New tab"));                                    // no page identity
    f.store.RecordFocus(Focus(L"C:\\Program Files\\Code\\Code.exe", 1, now));            // a flash
    f.store.RecordFocus(Focus(L"C:\\Program Files\\Microsoft Office\\root\\Office16\\WINWORD.EXE", 600, now, kDocs + L"Report.docx"));
    REQUIRE(f.Barrier());
    const SubjectInfo notepad = f.Subject(StoreUtil::AppEntityKey(L"C:\\Windows\\System32\\notepad.exe", L""));
    CHECK_EQ(notepad.kind, std::string("app"));
    CHECK(!notepad.display.empty());
    CHECK(f.Subject(StoreUtil::AppEntityKey(L"C:\\Tools\\updater.exe", L"")).id == 0);
    const SubjectInfo page = f.Subject(StoreUtil::WebEntityKey(L"https://learn.microsoft.com/windows/win32/search/ifilter", L"", L"IFilter"));
    CHECK_EQ(page.kind, std::string("web"));
    CHECK(page.host == L"learn.microsoft.com");
    CHECK(f.Subject(StoreUtil::AppEntityKey(L"C:\\Program Files\\Code\\Code.exe", L"")).id == 0);
    const SubjectInfo report = f.Subject(EntityKey::FileKey(kDocs + L"Report.docx"));
    CHECK_EQ(report.kind, std::string("document"));
    // The focus row carries the activity; the document (not Word) is its subject.
    const auto rows = f.store.QueryActivity(0, now + 60000, SUBJECT_DOCUMENT, 10);
    REQUIRE(rows.size() == 1);
    CHECK_EQ(rows[0].type, std::string("focus"));
    CHECK_EQ(rows[0].activeSecs, 600);
}

TEST(Store, SummaryVersionsLinkToTheRowsTheyDescribe)
{
    Fixture f;
    REQUIRE(f.open);
    const std::wstring doc = kDocs + L"Roadmap.docx";
    const std::string key = EntityKey::FileKey(doc);
    const int64_t t0 = wt::NowMs() - 600000;
    f.store.RecordFile(File(L"OPEN", doc, L"recent", -1, t0));
    REQUIRE(f.Barrier());
    f.store.WriteSummary(Summary(key, "Product roadmap for the 2027 release.", "The roadmap lists three milestones.", t0, "10:aa"));
    REQUIRE(f.Barrier());
    SubjectInfo s1 = f.Subject(key);
    REQUIRE(s1.summaryId > 0);
    CHECK_EQ(s1.state, std::string("ready"));
    CHECK_EQ(s1.brief, std::string("Product roadmap for the 2027 release."));
    CHECK_EQ(s1.fingerprint, std::string("10:aa"));
    // The document changes: a later edit gets the new version; the earlier open keeps the old one.
    const int64_t t1 = wt::NowMs() - 60000;
    f.store.RecordFile(File(L"MODIFY", doc, L"etw", 0.9, t1));
    REQUIRE(f.Barrier());
    f.store.WriteSummary(Summary(key, "Revised roadmap that moves the launch to spring.", "Milestones were re-planned.", t1, "20:bb"));
    REQUIRE(f.Barrier());
    const SubjectInfo s2 = f.Subject(key);
    CHECK(s2.summaryId > s1.summaryId);
    const auto rows = f.store.QueryActivity(0, wt::NowMs() + 60000, SUBJECT_DOCUMENT, 10);
    REQUIRE(rows.size() == 2);
    for (const ActivityItem& a : rows)
    {
        if (a.startMs == t0) CHECK_EQ(a.summaryId, s1.summaryId);
        if (a.startMs == t1) { CHECK_EQ(a.summaryId, s2.summaryId); CHECK_EQ(a.brief, std::string("Revised roadmap that moves the launch to spring.")); }
    }
    // Historical versions stay readable by id.
    const auto versions = f.store.SummariesById({ s1.summaryId, s2.summaryId });
    REQUIRE(versions.size() == 2);
    CHECK_EQ(versions[0].brief, std::string("Product roadmap for the 2027 release."));
}

TEST(Store, AFallbackNeverSupersedesASummaryWrittenMeanwhile)
{
    // Summary writes are queued. The engine queues the model's summary of a page, then a fallback that it
    // decided on the state it read before that summary committed (a visit's title-only fallback falls due
    // while the 2B model summarizes the page): the fallback must be discarded, not become current.
    Fixture f;
    REQUIRE(f.open);
    const std::wstring doc = kDocs + L"Garden.docx";
    const std::string key = EntityKey::FileKey(doc);
    const int64_t t0 = wt::NowMs() - 600000;
    f.store.RecordFile(File(L"OPEN", doc, L"recent", -1, t0));
    REQUIRE(f.Barrier());
    SummaryWrite stale = Summary(key, "Garden.docx", "A Word document in Documents.", t0);
    stale.method = "metadata";
    stale.source = "title";
    stale.expectedSummaryId = 0;                            // decided while the subject had no summary
    f.store.WriteSummary(Summary(key, "Garden plan for four raised beds.", "Lists what to plant in each bed.", t0));
    f.store.WriteSummary(stale);
    REQUIRE(f.Barrier());
    const SubjectInfo s = f.Subject(key);
    CHECK_EQ(s.method, std::string("model"));
    CHECK_EQ(s.brief, std::string("Garden plan for four raised beds."));
    // A fallback decided on the current state still applies (the file changed and can no longer be read)...
    SummaryWrite current = Summary(key, "Garden.docx", "The document could not be read.", t0 + 1000, "2:2");
    current.method = "metadata";
    current.expectedSummaryId = s.summaryId;
    f.store.WriteSummary(current);
    REQUIRE(f.Barrier());
    const SubjectInfo s2 = f.Subject(key);
    CHECK_EQ(s2.method, std::string("metadata"));
    CHECK(s2.summaryId > s.summaryId);
    // ...and unconditional writes (the model's, from the newest content) always apply.
    f.store.WriteSummary(Summary(key, "Garden plan for five raised beds.", "Adds a herb bed.", t0 + 2000, "3:3"));
    REQUIRE(f.Barrier());
    CHECK_EQ(f.Subject(key).brief, std::string("Garden plan for five raised beds."));
}

TEST(Store, SearchFindsSubjectsByNameAndSummaryText)
{
    Fixture f;
    REQUIRE(f.open);
    f.store.RecordFile(File(L"OPEN", kDocs + L"Q3 numbers.xlsx", L"recent"));
    f.store.RecordFile(File(L"OPEN", kDocs + L"Notes.md", L"recent"));
    f.store.RecordBrowse(Visit(L"https://contoso.example/coffee", L"contoso.example", L"Contoso coffee"));
    REQUIRE(f.Barrier());
    f.store.WriteSummary(Summary(EntityKey::FileKey(kDocs + L"Q3 numbers.xlsx"), "Marketing budget for the cold brew launch.",
                                 "Spending by channel for the Contoso Cold Brew launch."));
    f.store.WriteSummary(Summary(EntityKey::FileKey(kDocs + L"Notes.md"), "Meeting notes about hiring a data engineer.",
                                 "The team agreed on the interview loop."));
    REQUIRE(f.Barrier());
    auto hits = f.store.SearchSubjects("cold brew", SUBJECT_ALL, 10);
    REQUIRE(!hits.empty());
    CHECK(hits[0].display == L"Q3 numbers.xlsx");
    hits = f.store.SearchSubjects("interview", SUBJECT_ALL, 10);
    REQUIRE(hits.size() == 1);
    CHECK(hits[0].display == L"Notes.md");
    CHECK(!f.store.SearchSubjects("contoso", SUBJECT_ALL, 10).empty());                  // by page title / name
    CHECK(f.store.SearchSubjects("contoso", SUBJECT_IMAGE, 10).empty());                 // kind filter
    CHECK(f.store.SearchSubjects("hir", SUBJECT_ALL, 10).size() == 1);                   // prefix match
    // Operators and quotes in user input are treated as words, never as FTS syntax.
    CHECK(f.store.SearchSubjects("\"cold\" OR NEAR(* brew", SUBJECT_ALL, 10).size() <= 3);
    CHECK(f.store.SearchSubjects("", SUBJECT_ALL, 10).empty());
}

TEST(Store, WindowSubjectsRankWhatMatteredInThePeriod)
{
    Fixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    const std::wstring word = L"C:\\Program Files\\Microsoft Office\\root\\Office16\\WINWORD.EXE";
    f.store.RecordFocus(Focus(word, 1500, now - 60000, kDocs + L"Thesis.docx"));
    f.store.RecordFile(File(L"OPEN", kDocs + L"Glance.pdf", L"recent", -1, now - 30000));
    f.store.RecordLaunch(Launch(L"C:\\Windows\\System32\\notepad.exe", 0.9, now - 20000));
    f.store.RecordFocus(Focus(word, 300, now - 7200000, kDocs + L"Old.docx"));           // outside the window
    REQUIRE(f.Barrier());
    const auto ws = f.store.WindowSubjects(now - 3600000, now, SUBJECT_ALL, 50);
    REQUIRE(ws.size() >= 3);
    CHECK(ws[0].subject.display == L"Thesis.docx");
    CHECK(ws[0].activeSecs >= 1400);
    bool old = false, glance = false;
    for (const WindowSubject& w : ws)
    {
        old = old || w.subject.display == L"Old.docx";
        if (w.subject.display == L"Glance.pdf") { glance = true; CHECK_EQ(w.opens, 1); }
    }
    CHECK(!old);
    CHECK(glance);
    // Word was used only for Thesis.docx (the focus subject is the document), so Notepad is the only app.
    CHECK(f.store.WindowSubjects(now - 3600000, now, SUBJECT_APP, 50).size() == 1);
}

TEST(Store, PendingSubjectsAndStateUpdates)
{
    Fixture f;
    REQUIRE(f.open);
    f.store.RecordFile(File(L"OPEN", kDocs + L"A.docx", L"recent"));
    f.store.RecordFile(File(L"OPEN", kDocs + L"B.docx", L"recent"));
    REQUIRE(f.Barrier());
    CHECK_EQ(f.store.PendingSubjects(0, wt::NowMs() + 1000, 10).size(), (size_t)2);
    SubjectStateWrite st;
    st.subjectKey = EntityKey::FileKey(kDocs + L"A.docx");
    st.state = "failed";
    st.detail = "content extraction timeout";
    st.countAttempt = true;
    st.nextAttemptMs = wt::NowMs() + 3600000;
    f.store.WriteSubjectState(st);
    REQUIRE(f.Barrier());
    const SubjectInfo a = f.Subject(st.subjectKey);
    CHECK_EQ(a.state, std::string("failed"));
    CHECK_EQ(a.attempts, 1);
    CHECK_EQ(a.stateDetail, std::string("content extraction timeout"));
    // Not due yet: only B is pending now.
    const auto pending = f.store.PendingSubjects(0, wt::NowMs() + 1000, 10);
    REQUIRE(pending.size() == 1);
    CHECK(pending[0].display == L"B.docx");
}

TEST(Store, ContextSummariesPersistAndAreFoundBySignature)
{
    Fixture f;
    REQUIRE(f.open);
    f.store.RecordFile(File(L"OPEN", kDocs + L"Plan.docx", L"recent"));
    REQUIRE(f.Barrier());
    const SubjectInfo s = f.Subject(EntityKey::FileKey(kDocs + L"Plan.docx"));
    const int64_t end = wt::NowMs(), start = end - 3600000;
    ContextSummaryRow row;
    row.startMs = start;
    row.endMs = end;
    row.scope = "all";
    row.kind = "window";
    row.signature = "sig-1";
    row.brief = "Planning the Q3 launch.";
    row.detailed = "Worked on the launch plan in Word.";
    row.method = "model";
    row.model = "qwen3.5-2b";
    row.itemCount = 1;
    row.subjectIds = { s.id };
    const int64_t id = f.store.WriteContextSummary(row);
    REQUIRE(id > 0);
    ContextSummaryRow found;
    REQUIRE(f.store.FindContextSummary("all", "sig-1", found));
    CHECK_EQ(found.id, id);
    CHECK_EQ(found.brief, row.brief);
    CHECK(!f.store.FindContextSummary("document", "sig-1", found));
    CHECK(f.store.HasContextSummary("window", "all", start, end));
    const auto list = f.store.ListContextSummaries(start - 1000, end + 1000, "window", 10);
    REQUIRE(list.size() == 1);
    CHECK_EQ(list[0].model, std::string("qwen3.5-2b"));
    CHECK(f.store.ListContextSummaries(start - 1000, end + 1000, "hourly", 10).empty());
}

TEST(Store, PurgeByItemSiteFolderAndTimeRemovesSubjectsAndSummaries)
{
    SignalLog log;
    Fixture f(&log);
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    const std::wstring secret = kDocs + L"Secret.docx", keep = L"D:\\Work\\Keep.docx", folderDoc = L"D:\\Private\\Diary.md";
    f.store.RecordFile(File(L"OPEN", secret, L"recent", -1, now - 5000));
    f.store.RecordFile(File(L"OPEN", keep, L"recent", -1, now - 5000));
    f.store.RecordFile(File(L"OPEN", folderDoc, L"recent", -1, now - 5000));
    f.store.RecordBrowse(Visit(L"https://mail.example.com/inbox", L"mail.example.com", L"Inbox", now - 5000));
    f.store.RecordBrowse(Visit(L"https://news.example.org/story", L"news.example.org", L"Story", now - 5000));
    REQUIRE(f.Barrier());
    for (const std::wstring& d : { secret, keep, folderDoc })
        f.store.WriteSummary(Summary(EntityKey::FileKey(d), "A document summary for testing purge.", "Two sentences. For purge."));
    REQUIRE(f.Barrier());

    int64_t rows = 0;
    ActivityStore::PurgeSpec byKey;
    byKey.entityKey = EntityKey::FileKey(secret);
    REQUIRE(f.store.Purge(byKey, rows));
    CHECK(rows > 0);
    CHECK(f.Subject(EntityKey::FileKey(secret)).id == 0);
    CHECK(f.store.SearchSubjects("purge", SUBJECT_ALL, 10).size() == 2);

    ActivityStore::PurgeSpec bySite;
    bySite.domain = L"example.com";
    REQUIRE(f.store.Purge(bySite, rows));
    CHECK(f.Subject(StoreUtil::WebEntityKey(L"https://mail.example.com/inbox", L"", L"Inbox")).id == 0);
    CHECK(f.Subject(StoreUtil::WebEntityKey(L"https://news.example.org/story", L"", L"Story")).id != 0);

    ActivityStore::PurgeSpec byFolder;
    byFolder.pathPrefix = L"D:\\Private";
    REQUIRE(f.store.Purge(byFolder, rows));
    CHECK(f.Subject(EntityKey::FileKey(folderDoc)).id == 0);
    CHECK(f.Subject(EntityKey::FileKey(keep)).id != 0);
    CHECK(log.purges >= 3);

    // Time range: everything in the last minute goes, including subjects left without activity and
    // context summaries overlapping the range.
    ContextSummaryRow ctx;
    ctx.startMs = now - 3600000;
    ctx.endMs = now;
    ctx.scope = "all";
    ctx.kind = "window";
    ctx.signature = "s";
    ctx.brief = ctx.detailed = "Context that mentions the purged time.";
    ctx.method = "extractive";
    REQUIRE(f.store.WriteContextSummary(ctx) > 0);
    ActivityStore::PurgeSpec byTime;
    byTime.startUtc = (now - 60000) / 1000;
    byTime.endUtc = now / 1000 + 60;
    REQUIRE(f.store.Purge(byTime, rows));
    CHECK(f.Subject(EntityKey::FileKey(keep)).id == 0);
    CHECK(f.store.QueryActivity(0, now + 60000, SUBJECT_ALL, 100).empty());
    CHECK(f.store.ListContextSummaries(0, now + 60000, "", 10).empty());
}

TEST(Store, LateRecordsAndSummariesNeverResurrectPurgedItems)
{
    Fixture f;
    REQUIRE(f.open);
    const std::wstring doc = kDocs + L"Gone.docx";
    const std::string key = EntityKey::FileKey(doc);
    const int64_t t = wt::NowMs() - 10000;
    f.store.RecordFile(File(L"OPEN", doc, L"recent", -1, t));
    REQUIRE(f.Barrier());
    int64_t rows = 0;
    ActivityStore::PurgeSpec spec;
    spec.entityKey = key;
    REQUIRE(f.store.Purge(spec, rows));
    // A summary that was being written for it, and a late Recent-items replay of the old open.
    f.store.WriteSummary(Summary(key, "This summary was in flight during the purge.", "It must be dropped."));
    f.store.RecordFile(File(L"OPEN", doc, L"recent", -1, t));
    REQUIRE(f.Barrier());
    CHECK(f.Subject(key).id == 0);
    CHECK(f.store.SearchSubjects("flight", SUBJECT_ALL, 10).empty());
    CHECK(f.store.QueryActivity(0, wt::NowMs() + 60000, SUBJECT_ALL, 10).empty());
}

TEST(Store, ClearAllWipesEverythingAndResetsTheChangeFeed)
{
    SignalLog log;
    Fixture f(&log);
    REQUIRE(f.open);
    f.store.RecordFile(File(L"OPEN", kDocs + L"X.docx", L"recent"));
    REQUIRE(f.Barrier());
    f.store.WriteSummary(Summary(EntityKey::FileKey(kDocs + L"X.docx"), "Some document about clearing.", "Detailed text here."));
    REQUIRE(f.Barrier());
    const int64_t seq = f.store.CurrentChangeSeq();
    const int64_t reset = f.store.ResetSeq();
    REQUIRE(f.store.ClearAll());
    CHECK_EQ(log.clears, 1);
    int64_t subjects = -1, summaries = -1, contexts = -1;
    f.store.CountSummaries(subjects, summaries, contexts);
    CHECK_EQ(subjects, (int64_t)0);
    CHECK_EQ(summaries, (int64_t)0);
    CHECK_EQ(contexts, (int64_t)0);
    CHECK(f.store.QueryActivity(0, wt::NowMs() + 60000, SUBJECT_ALL, 10).empty());
    CHECK(f.store.ResetSeq() > reset || f.store.CurrentChangeSeq() != seq);
}

TEST(Store, RedactedRecordsNeverBecomeSubjects)
{
    Fixture f;
    REQUIRE(f.open);
    FileEventRecord r = File(L"OPEN", kDocs + L"Private.docx", L"recent");
    r.ctx.evidence.redaction = "content";
    f.store.RecordFile(r);
    BrowseEventRecord b = Visit(L"https://bank.example/account", L"bank.example", L"Account");
    b.ctx.evidence.redaction = "content";
    f.store.RecordBrowse(b);
    REQUIRE(f.Barrier());
    CHECK(f.Subject(EntityKey::FileKey(kDocs + L"Private.docx")).id == 0);
    CHECK(f.Subject(StoreUtil::WebEntityKey(L"https://bank.example/account", L"", L"Account")).id == 0);
}

TEST(Store, ConcurrentWritersAndReadersNeverDeadlock)
{
    Fixture f;
    REQUIRE(f.open);
    std::atomic<bool> stop{ false };
    std::atomic<int> reads{ 0 };
    std::vector<std::thread> writers, readers;
    for (int t = 0; t < 6; ++t)
        writers.emplace_back([&f, t]
        {
            for (int i = 0; i < 300; ++i)
            {
                const std::wstring p = L"C:\\WarpTest\\stress\\t" + std::to_wstring(t) + L"\\f" + std::to_wstring(i % 50) + L".docx";
                f.store.RecordFile(File((i % 3) ? L"OPEN" : L"MODIFY", p, (i % 3) ? L"recent" : L"etw", 0.9));
                if (i % 30 == 0)
                    f.store.WriteSummary(Summary(EntityKey::FileKey(p), "Stress test summary text.", "Stress detail text."));
            }
        });
    for (int r = 0; r < 4; ++r)
        readers.emplace_back([&f, &stop, &reads]
        {
            while (!stop.load())
            {
                f.store.QueryActivity(0, wt::NowMs() + 60000, SUBJECT_ALL, 100);
                f.store.SearchSubjects("stress", SUBJECT_ALL, 20);
                f.store.WindowSubjects(0, wt::NowMs() + 60000, SUBJECT_ALL, 50);
                f.store.PendingSubjects(0, wt::NowMs(), 20);
                ++reads;
            }
        });
    for (std::thread& w : writers) w.join();
    REQUIRE(f.Barrier());
    stop = true;
    for (std::thread& r : readers) r.join();
    CHECK(reads.load() > 0);
    const ActivityStore::Stats st = f.store.GetStats();
    CHECK_EQ(st.dropped, (uint64_t)0);
    CHECK_EQ(st.writeErrors, (uint64_t)0);
    int64_t subjects = 0, summaries = 0, contexts = 0;
    f.store.CountSummaries(subjects, summaries, contexts);
    CHECK_EQ(subjects, (int64_t)300);     // 6 writers x 50 distinct documents
}

TEST(Store, UpgradesASchemaV6DatabaseInPlace)
{
    wt::TempDir dir;
    const std::wstring path = dir.File(L"warp.db");
    const std::wstring doc = kDocs + L"Kept.docx", locked = kDocs + L"Locked.docx";
    const int64_t modified = 1780272000000;                     // 2026-06-01 00:00 UTC
    char fingerprint[64];
    sprintf_s(fingerprint, "20480:%llx", (unsigned long long)(modified * 10000 + 116444736000000000LL));
    {
        ActivityStore s;
        REQUIRE(s.Open(path));
        s.RecordFile(File(L"OPEN", doc, L"recent"));
        s.RecordFile(File(L"OPEN", locked, L"recent"));
        REQUIRE(s.RunSync([](WriterContext&) {}, 30000));
        s.WriteSummary(Summary(EntityKey::FileKey(doc), "Notes kept across the upgrade.", "They survive it.", 0, fingerprint));
        SummaryWrite meta = Summary(EntityKey::FileKey(locked), "Locked.docx", "A Word document in Documents.", 0, "1:1");
        meta.method = "metadata";
        meta.stateDetail = "password protected";                // how WARP 7.0 recorded a protected document
        s.WriteSummary(meta);
        REQUIRE(s.RunSync([](WriterContext&) {}, 30000));
        s.Close();
    }
    // What WARP 7.0 left behind: schema v6, without the columns and the table v7 added.
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open16(path.c_str(), &db) == SQLITE_OK);
        char* err = nullptr;
        const int rc = sqlite3_exec(db, "DROP TABLE withheld; ALTER TABLE subject DROP COLUMN context; "
                                        "ALTER TABLE subject_summary DROP COLUMN source_modified_ms; "
                                        "ALTER TABLE subject_summary DROP COLUMN content_sketch; PRAGMA user_version=6;",
                                    nullptr, nullptr, &err);
        if (err) { std::printf("    %s\n", err); sqlite3_free(err); }
        sqlite3_close(db);
        REQUIRE(rc == SQLITE_OK);
    }
    ActivityStore store;
    REQUIRE(store.Open(path));
    CHECK(store.ArchivedPath().empty());                        // upgraded in place: the history is kept
    CHECK_EQ(store.GetStats().schemaVersion, kStoreSchemaVersion);
    REQUIRE(store.RunSync([](WriterContext&) {}, 30000));
    SubjectInfo kept;
    REQUIRE(store.GetSubject(EntityKey::FileKey(doc), kept));
    CHECK_EQ(kept.brief, std::string("Notes kept across the upgrade."));
    CHECK_EQ(kept.sourceModifiedMs, modified);                  // read back from the version fingerprint
    // A protected document WARP 7.0 recorded (with a metadata summary) is deleted and kept out from now on.
    SubjectInfo gone;
    CHECK(!store.GetSubject(EntityKey::FileKey(locked), gone));
    CHECK(store.IsWithheld(EntityKey::FileKey(locked)));
    store.Close();
    ActivityStore again;                                        // a second open finds v7: nothing to do
    REQUIRE(again.Open(path));
    CHECK(again.ArchivedPath().empty());
    CHECK(again.GetSubject(EntityKey::FileKey(doc), kept));
}

TEST(Store, ProtectedDocumentsAreNeverRecorded)
{
    Fixture f;
    REQUIRE(f.open);
    const std::wstring locked = wt::Fixture(L"content\\password-protected.docx");
    const std::wstring plain = wt::Fixture(L"content\\marketing-budget-review.docx");
    CHECK(f.store.LooksProtected(locked));                       // an encrypted Office file is an OLE container
    CHECK(!f.store.LooksProtected(plain));
    CHECK(!f.store.LooksProtected(wt::Fixture(L"content\\tidewater-release-notes.md")));
    CHECK(!f.store.LooksProtected(L"C:\\WarpTest\\no-such-file.docx"));
    const std::string key = EntityKey::FileKey(locked);
    f.store.RecordFile(File(L"OPEN", locked, L"recent"));
    REQUIRE(f.Barrier());
    CHECK(f.Subject(key).id == 0);
    CHECK(f.store.IsWithheld(key));
    CHECK_EQ(f.store.WithheldCount(), (size_t)1);
    CHECK_EQ(f.store.GetStats().withheld, (size_t)1);
    // Later records that name it are dropped before anything is written.
    const std::wstring word = L"C:\\Program Files\\Microsoft Office\\root\\Office16\\WINWORD.EXE";
    f.store.RecordFocus(Focus(word, 120, wt::NowMs(), locked));
    f.store.RecordFile(File(L"MODIFY", locked, L"etw", 0.9));
    REQUIRE(f.Barrier());
    CHECK(f.store.QueryActivity(0, wt::NowMs() + 60000, SUBJECT_ALL, 100).empty());
    // A document recorded before it was protected: everything about it is deleted.
    f.store.RecordFile(File(L"OPEN", plain, L"recent"));
    REQUIRE(f.Barrier());
    f.store.WriteSummary(Summary(EntityKey::FileKey(plain), "Marketing budget review for the launch.", "Spending by channel."));
    REQUIRE(f.Barrier());
    int64_t rows = 0;
    REQUIRE(f.store.Withhold(EntityKey::FileKey(plain), "test", rows));
    CHECK(rows > 0);
    CHECK(f.Subject(EntityKey::FileKey(plain)).id == 0);
    CHECK(f.store.SearchSubjects("marketing budget", SUBJECT_ALL, 10).empty());
    // Kept out across restarts - by hashes: the database never holds a protected document's name.
    const std::wstring path = f.store.Path();
    f.store.Close();
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open16(path.c_str(), &db) == SQLITE_OK);
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(db, "SELECT COUNT(*), SUM(key_hash LIKE '%password%' OR key_hash LIKE '%.docx%' OR LENGTH(key_hash) <> 64 "
                                       "OR name_hash LIKE '%password%' OR LENGTH(name_hash) <> 64) FROM withheld;", -1, &st, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK_EQ(sqlite3_column_int(st, 0), 2);
        CHECK_EQ(sqlite3_column_int(st, 1), 0);
        sqlite3_finalize(st);
        sqlite3_close(db);
    }
    ActivityStore again;
    REQUIRE(again.Open(path));
    CHECK(again.IsWithheld(key));
    CHECK(again.IsWithheld(EntityKey::FileKey(plain)));
    again.RecordFile(File(L"OPEN", locked, L"recent"));
    REQUIRE(again.RunSync([](WriterContext&) {}, 30000));
    SubjectInfo none;
    CHECK(!again.GetSubject(key, none));
}

namespace
{
    const std::wstring kTeams = L"C:\\Program Files\\WindowsApps\\MSTeams_25.1.0.0_arm64__8wekyb3d8bbwe\\ms-teams.exe";

    FocusEventRecord Window(const std::wstring& exe, const wchar_t* title, int activeSecs, int64_t startMs, int64_t endMs,
                            const char* episode, int revision)
    {
        FocusEventRecord r = Focus(exe, activeSecs, endMs);
        r.startMs = startMs;
        r.windowTitle = title;
        r.ctx.evidence.episodeId = episode;
        r.ctx.evidence.revision = revision;
        return r;
    }
}

TEST(Store, AppWindowsThatShowSomethingSpecificBecomeTheirOwnSubjects)
{
    Fixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs() / 1000 * 1000;
    const std::string appKey = StoreUtil::AppEntityKey(kTeams, L"");
    f.store.RecordFocus(Window(kTeams, L"Chat | Alice Smith, Bob Jones | Microsoft Teams", 40, now - 360000, now - 300000, "focus-chat", 1));
    f.store.RecordFocus(Window(kTeams, L"Chat | Carol White | Microsoft Teams", 4, now - 260000, now - 250000, "focus-glance", 1));
    f.store.RecordFocus(Window(kTeams, L"Microsoft Teams", 40, now - 240000, now - 200000, "focus-bare", 1));
    REQUIRE(f.Barrier());
    const SubjectRef ref = ActivityStore::SubjectForAppWindow(kTeams, L"", L"ms-teams.exe", L"Chat | Alice Smith, Bob Jones | Microsoft Teams");
    CHECK_EQ(ref.key, appKey + "#chat | alice smith, bob jones");
    const SubjectInfo chat = f.Subject(ref.key);
    CHECK_EQ(chat.kind, std::string("app"));
    CHECK(chat.context == L"Chat with Alice Smith and Bob Jones");
    CHECK(chat.display == L"Chat with Alice Smith and Bob Jones \x2014 Microsoft Teams");
    CHECK(chat.locator == kTeams);
    CHECK(f.Subject(appKey + "#chat | carol white").id == 0);     // a glance stays with the app
    CHECK(f.Subject(appKey).id != 0);                             // so does a window that names only the app
    // An episode that becomes a window subject takes its earlier rows along.
    f.store.RecordFocus(Window(kTeams, L"Chat | Dana Lee | Microsoft Teams", 6, now - 130000, now - 120000, "focus-dana", 1));
    REQUIRE(f.Barrier());
    CHECK(f.Subject(appKey + "#chat | dana lee").id == 0);       // 6 s so far
    f.store.RecordFocus(Window(kTeams, L"Chat | Dana Lee | Microsoft Teams", 8, now - 120000, now - 100000, "focus-dana", 2));
    REQUIRE(f.Barrier());
    const SubjectInfo dana = f.Subject(appKey + "#chat | dana lee");
    REQUIRE(dana.id != 0);
    int danaRows = 0;
    for (const ActivityItem& a : f.store.QueryActivity(now - 140000, now, SUBJECT_APP, 50))
        if (a.title == L"Chat | Dana Lee | Microsoft Teams")
        {
            ++danaRows;
            CHECK_EQ(a.subjectKey, dana.key);
            CHECK(a.subjectContext == L"Chat with Dana Lee");
        }
    CHECK_EQ(danaRows, 2);
    // Browsers (their pages are subjects) and Windows shell surfaces never get window subjects.
    CHECK(ActivityStore::SubjectForAppWindow(L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe", L"", L"msedge.exe",
                                             L"Inbox - Gmail - Microsoft Edge").kind.empty());
    CHECK(ActivityStore::SubjectForAppWindow(L"C:\\Windows\\SystemApps\\X\\SearchHost.exe", L"", L"SearchHost.exe", L"Search - files").kind.empty());
    // Nor do windows that show a file: summarized from the file when FocusTracker matches it, and otherwise possibly an
    // excluded or password-protected one.
    const std::wstring word = L"C:\\Program Files\\Microsoft Office\\root\\Office16\\WINWORD.EXE";
    CHECK(ActivityStore::ShowsAFile(word, L"", L"WINWORD.EXE", L"Word"));
    CHECK(ActivityStore::SubjectForAppWindow(word, L"", L"WINWORD.EXE", L"Offer Letter - Word").kind.empty());
    CHECK(ActivityStore::ShowsAFile(kTeams, L"", L"ms-teams.exe", L"Budget 2027.xlsx | Microsoft Teams"));
    CHECK(ActivityStore::SubjectForAppWindow(kTeams, L"", L"ms-teams.exe", L"Budget 2027.xlsx | Microsoft Teams").kind.empty());
    CHECK(ActivityStore::ShowsAFile(L"C:\\Tools\\viewer.exe", L"", L"viewer.exe", L"salary review.pdf - Viewer"));
    CHECK(!ActivityStore::ShowsAFile(kTeams, L"", L"ms-teams.exe", L"Chat | Alice Smith | Microsoft Teams"));
    CHECK(!ActivityStore::ShowsAFile(L"C:\\Program Files\\Microsoft Office\\root\\Office16\\OUTLOOK.EXE", L"", L"OUTLOOK.EXE",
                                     L"Inbox - alice@contoso.com - Outlook"));
}

TEST(Store, WhatOneVisitShowedIsLinkedToThatVisitOnly)
{
    // An app whose title names only the app ("WhatsApp"): what one visit's window showed is a version of that visit,
    // not of the app. The app keeps its own summary, and a later visit does not inherit the earlier one's.
    Fixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs() / 1000 * 1000;
    const std::wstring wa = L"C:\\Program Files\\WindowsApps\\5319275A.WhatsAppDesktop_2.2450.6.0_arm64__cv1g1gvanyjgm\\WhatsApp.Root.exe";
    const std::string key = StoreUtil::AppEntityKey(wa, L"");
    f.store.RecordFocus(Window(wa, L"WhatsApp", 30, now - 600000, now - 560000, "focus-wa1", 1));
    REQUIRE(f.Barrier());
    SummaryWrite app = Summary(key, "WhatsApp: messaging app for chats and calls.", "A messaging app.", now - 600000, "catalog:whatsapp:1");
    app.method = "catalog";
    f.store.WriteSummary(app);
    REQUIRE(f.Barrier());
    const SubjectInfo before = f.Subject(key);
    REQUIRE(before.summaryId > 0);
    SummaryWrite shown = Summary(key, "Chat with Ravi about the Goa trip budget.", "Ravi and the person split the Goa trip costs.",
                                 now - 570000, "h1");
    shown.source = "uia";
    shown.contentHash = "h1";
    shown.contentSketch = "s1:0123456789abcdef:fedcba9876543210:120";
    shown.episodeId = "focus-wa1";
    shown.makeCurrent = false;
    f.store.WriteSummary(shown);
    REQUIRE(f.Barrier());
    const SubjectInfo after = f.Subject(key);
    CHECK_EQ(after.summaryId, before.summaryId);                  // the app keeps its own summary
    CHECK_EQ(after.brief, before.brief);
    // The rest of the visit describes the same window; the next visit does not.
    f.store.RecordFocus(Window(wa, L"WhatsApp", 20, now - 560000, now - 530000, "focus-wa1", 2));
    f.store.RecordFocus(Window(wa, L"WhatsApp", 30, now - 300000, now - 260000, "focus-wa2", 1));
    REQUIRE(f.Barrier());
    std::map<int64_t, std::string> briefAt;
    for (const ActivityItem& a : f.store.QueryActivity(now - 700000, now, SUBJECT_APP, 50)) briefAt[a.startMs] = a.brief;
    CHECK_EQ(briefAt[now - 600000], std::string("Chat with Ravi about the Goa trip budget."));
    CHECK_EQ(briefAt[now - 560000], std::string("Chat with Ravi about the Goa trip budget."));
    CHECK_EQ(briefAt[now - 300000], before.brief);
    // An overview of the period uses what the window showed, not what the app is.
    const auto ws = f.store.WindowSubjects(now - 3600000, now, SUBJECT_APP, 10);
    REQUIRE(ws.size() == 1);
    CHECK_EQ(ws[0].subject.brief, std::string("Chat with Ravi about the Goa trip budget."));
    // A later visit that showed the same again links that version (no new summary).
    SubjectInfo latest;
    REQUIRE(f.store.LatestContentSummary(after.id, latest));
    CHECK_EQ(latest.brief, std::string("Chat with Ravi about the Goa trip budget."));
    REQUIRE(f.store.LinkEpisodeSummary("focus-wa2", after.id, latest.summaryId));
    REQUIRE(f.Barrier());
    int64_t linked = 0;
    for (const ActivityItem& a : f.store.QueryActivity(now - 700000, now, SUBJECT_APP, 50))
        if (a.startMs == now - 300000) linked = a.summaryId;
    CHECK_EQ(linked, latest.summaryId);
    CHECK(!f.store.LinkEpisodeSummary("", after.id, latest.summaryId));
}

TEST(Store, OverviewsUseTheVersionTheirPeriodSaw)
{
    // A page summarized in the morning and again in the afternoon after it changed: the morning's overview keeps
    // the morning's version.
    Fixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    const std::wstring url = L"https://news.example.org/live";
    const std::string key = StoreUtil::WebEntityKey(url, L"", L"Live updates");
    f.store.RecordBrowse(Visit(url, L"news.example.org", L"Live updates", now - 5 * 3600000));
    REQUIRE(f.Barrier());
    f.store.WriteSummary(Summary(key, "Morning updates on the harbor bridge closure.", "The bridge closed at dawn.", now - 5 * 3600000, "m1"));
    REQUIRE(f.Barrier());
    f.store.RecordBrowse(Visit(url, L"news.example.org", L"Live updates", now - 600000));
    REQUIRE(f.Barrier());
    f.store.WriteSummary(Summary(key, "Afternoon updates: the bridge reopened.", "Traffic resumed at noon.", now - 600000, "m2"));
    REQUIRE(f.Barrier());
    const auto morning = f.store.WindowSubjects(now - 6 * 3600000, now - 4 * 3600000, SUBJECT_WEB, 10);
    REQUIRE(morning.size() == 1);
    CHECK_EQ(morning[0].subject.brief, std::string("Morning updates on the harbor bridge closure."));
    const auto recent = f.store.WindowSubjects(now - 3600000, now, SUBJECT_WEB, 10);
    REQUIRE(recent.size() == 1);
    CHECK_EQ(recent[0].subject.brief, std::string("Afternoon updates: the bridge reopened."));
}

TEST(Store, PurgingAnAppAlsoRemovesItsWindows)
{
    Fixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    f.store.RecordFocus(Window(kTeams, L"Chat | Erin Park | Microsoft Teams", 60, now - 120000, now - 60000, "focus-erin", 1));
    REQUIRE(f.Barrier());
    const std::string appKey = StoreUtil::AppEntityKey(kTeams, L""), windowKey = appKey + "#chat | erin park";
    REQUIRE(f.Subject(windowKey).id != 0);
    f.store.WriteSummary(Summary(windowKey, "Chat with Erin Park about the quarterly offsite agenda.", "They chose a venue."));
    REQUIRE(f.Barrier());
    CHECK(!f.store.SearchSubjects("offsite", SUBJECT_ALL, 10).empty());
    int64_t rows = 0;
    ActivityStore::PurgeSpec spec;
    spec.entityKey = appKey;
    REQUIRE(f.store.Purge(spec, rows));
    CHECK(f.Subject(windowKey).id == 0);
    CHECK(f.store.SearchSubjects("offsite", SUBJECT_ALL, 10).empty());
    CHECK(f.store.QueryActivity(0, now + 60000, SUBJECT_ALL, 10).empty());
}

TEST(Store, AProtectedDocumentNamedOnlyInAWindowTitleLeavesNoTrace)
{
    // Word showed the document before FocusTracker matched its window to the file (or never did): those rows name it only
    // in their title. Withholding the document deletes them too, and later ones are never recorded - with or without
    // the extension Office may hide.
    SignalLog log;
    Fixture f(&log);
    REQUIRE(f.open);
    const int64_t now = wt::NowMs() / 1000 * 1000;
    const std::wstring word = L"C:\\Program Files\\Microsoft Office\\root\\Office16\\WINWORD.EXE";
    auto titled = [](const std::wstring& exe, const wchar_t* title, int64_t endMs, const char* episode)
    {
        FocusEventRecord r = Focus(exe, 20, endMs);
        r.windowTitle = title;
        r.ctx.evidence.episodeId = episode;
        r.ctx.evidence.revision = 1;
        return r;
    };
    auto titles = [&f]
    {
        std::vector<std::wstring> t;
        for (const ActivityItem& a : f.store.QueryActivity(0, wt::NowMs() + 60000, SUBJECT_ALL, 100)) t.push_back(a.title);
        std::sort(t.begin(), t.end());
        return t;
    };
    f.store.RecordFocus(titled(word, L"Offer Letter.docx - Word", now - 300000, "focus-o1"));
    f.store.RecordFocus(titled(word, L"Quarterly Plan - Word", now - 200000, "focus-q1"));
    REQUIRE(f.Barrier());
    REQUIRE(titles().size() == 2);
    int64_t rows = 0;
    const std::string key = EntityKey::FileKey(L"C:\\Users\\Pat\\Documents\\HR\\Offer Letter.docx");
    REQUIRE(f.store.Withhold(key, "password_protected", rows));
    CHECK(rows >= 1);
    CHECK(titles() == std::vector<std::wstring>{ L"Quarterly Plan - Word" });
    // Listeners hear about this document only: a purge notification would drop every queued page and window text.
    CHECK(log.withheld == std::vector<std::string>{ key });
    CHECK_EQ(log.purges, 0);
    f.store.RecordFocus(titled(word, L"Offer Letter - Word", now - 100000, "focus-o2"));
    f.store.RecordFocus(titled(word, L"offer letter.docx [Read-Only] - Word", now - 90000, "focus-o3"));
    f.store.RecordFocus(titled(kTeams, L"Offer Letter.docx | Microsoft Teams", now - 80000, "focus-o4"));
    f.store.RecordFocus(titled(kTeams, L"Chat | Offer Letter review | Microsoft Teams", now - 70000, "focus-c1"));   // only the words
    REQUIRE(f.Barrier());
    CHECK(titles() == (std::vector<std::wstring>{ L"Chat | Offer Letter review | Microsoft Teams", L"Quarterly Plan - Word" }));
    // A document in an excluded folder: recorded as time in the app, without the title that names it.
    FocusEventRecord excluded = titled(word, L"Salaries 2027.xlsx - Word", now - 60000, "focus-x1");
    excluded.docResolution = "excluded";
    f.store.RecordFocus(excluded);
    REQUIRE(f.Barrier());
    int appRows = 0;
    for (const ActivityItem& a : f.store.QueryActivity(now - 65000, now, SUBJECT_APP, 10))
        if (a.startMs == excluded.startMs)
        {
            ++appRows;
            CHECK(a.title.empty());
            CHECK_EQ(a.subjectKey, StoreUtil::AppEntityKey(word, L""));
        }
    CHECK_EQ(appRows, 1);
    // Recognized across restarts, by hash only.
    const std::wstring path = f.store.Path();
    f.store.Close();
    ActivityStore again;
    REQUIRE(again.Open(path));
    CHECK(again.IsWithheldTitle(L"WINWORD.EXE", L"Offer Letter - Word"));
    CHECK(!again.IsWithheldTitle(L"WINWORD.EXE", L"Quarterly Plan - Word"));
    CHECK(!again.IsWithheldTitle(L"ms-teams.exe", L"Chat | Offer Letter review | Microsoft Teams"));
}

TEST(Store, WhatAVisitShowedReachesItsRowsEvenWhenTheyAreStoredLater)
{
    // A window is read 15 s into a visit, but the visit's first row is stored only at its 30-second checkpoint. A version
    // written for the visit - or an earlier visit's version matched to it - before that row exists still describes
    // every row of the visit, and maintenance never prunes it meanwhile.
    Fixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs() / 1000 * 1000;
    const std::wstring wa = L"C:\\Program Files\\WindowsApps\\5319275A.WhatsAppDesktop_2.2450.6.0_arm64__cv1g1gvanyjgm\\WhatsApp.Root.exe";
    const std::string key = StoreUtil::AppEntityKey(wa, L"");
    f.store.RecordFocus(Window(wa, L"WhatsApp", 30, now - 900000, now - 860000, "focus-v0", 1));
    REQUIRE(f.Barrier());
    SummaryWrite app = Summary(key, "WhatsApp: messaging app for chats and calls.", "A messaging app.", now - 900000, "catalog:whatsapp:1");
    app.method = "catalog";
    f.store.WriteSummary(app);
    REQUIRE(f.Barrier());
    const SubjectInfo subject = f.Subject(key);
    REQUIRE(subject.summaryId > 0);
    SummaryWrite shown = Summary(key, "Chat with Meera about the school fete stalls.", "Meera and the person shared out the fete stalls.",
                                 now - 600000, "h2");
    shown.source = "uia";
    shown.contentHash = "h2";
    shown.contentSketch = "s1:0123456789abcdef:fedcba9876543210:120";
    shown.episodeId = "focus-v1";
    shown.makeCurrent = false;
    f.store.WriteSummary(shown);
    REQUIRE(f.Barrier());
    REQUIRE(f.store.ScheduleMaintenance());
    REQUIRE(f.Barrier());
    SubjectInfo visit;
    REQUIRE(f.store.LatestContentSummary(subject.id, visit));      // not pruned while its rows are still to come
    CHECK_EQ(visit.brief, shown.brief);
    FocusEventRecord first = Window(wa, L"WhatsApp", 30, now - 610000, now - 580000, "focus-v1", 1);
    first.ctx.evidence.open = true;                                 // a checkpoint: the visit goes on
    f.store.RecordFocus(first);
    f.store.RecordFocus(Window(wa, L"WhatsApp", 12, now - 580000, now - 568000, "focus-v1", 2));
    // The next visit showed the same chat: the earlier version is matched before its rows exist.
    REQUIRE(f.store.LinkEpisodeSummary("focus-v2", subject.id, visit.summaryId));
    REQUIRE(f.Barrier());
    f.store.RecordFocus(Window(wa, L"WhatsApp", 40, now - 300000, now - 260000, "focus-v2", 1));
    f.store.RecordFocus(Window(wa, L"WhatsApp", 40, now - 200000, now - 160000, "focus-v3", 1));   // never read
    REQUIRE(f.Barrier());
    std::map<int64_t, std::string> briefAt;
    for (const ActivityItem& a : f.store.QueryActivity(now - 1000000, now, SUBJECT_APP, 50)) briefAt[a.startMs] = a.brief;
    CHECK_EQ(briefAt[now - 610000], shown.brief);
    CHECK_EQ(briefAt[now - 580000], shown.brief);
    CHECK_EQ(briefAt[now - 300000], shown.brief);
    CHECK_EQ(briefAt[now - 200000], subject.brief);
}
