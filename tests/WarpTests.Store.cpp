// ActivityStore schema v6: which records become subjects, how summary versions link to activity
// rows, search, context summaries, retention and every privacy path (purge by item / site / folder /
// time, clear all, late records after a purge). Real SQLite files in %TEMP%.
#include "WarpTests.h"

#include "ActivityStore.h"
#include "AppCatalog.h"
#include "EntityKey.h"
#include "sqlite3.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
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
        int clears = 0, purges = 0;
        void OnSubjectSignal(WriterContext&, const SubjectSignal& s) override { signals.push_back(s); }
        void OnClearAll(WriterContext&) override { ++clears; }
        void OnPurge(WriterContext&) override { ++purges; }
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

TEST(Store, CreatesSchemaV6AndArchivesOlderDatabasesUntouched)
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
    // The old file is kept as it was (never migrated); the new one is v6.
    sqlite3* old = nullptr;
    REQUIRE(sqlite3_open16(archived.c_str(), &old) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(old, "SELECT x FROM legacy;", -1, &st, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW);
    CHECK_EQ(sqlite3_column_int(st, 0), 42);
    sqlite3_finalize(st);
    sqlite3_close(old);
    // Reopening the v6 database archives nothing.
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
