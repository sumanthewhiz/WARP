// SummaryEngine without a model: every subject still gets a summary (extractive, catalog or
// metadata), context summaries are assembled from the item summaries, pause / disabled kinds are
// honoured, and the one-shot file summary used by the CLI behaves the same way. The content worker is
// real (this executable, sandboxed); the model is deliberately absent.
#include "WarpTests.h"

#include "ActivityStore.h"
#include "AppCatalog.h"
#include "EntityKey.h"
#include "Json.h"
#include "SummaryEngine.h"

#include <filesystem>

namespace
{
    struct EngineFixture
    {
        wt::TempDir   dir;
        wt::TempDir   emptyAppDir;            // no llama.dll, no models\ => model unavailable
        SummaryEngine engine;
        ActivityStore store;
        bool          open = false;

        explicit EngineFixture(SummaryEngine::Config cfg = SummaryEngine::Config(), bool start = true)
        {
            std::vector<std::string> problems;
            AppCatalog::LoadEmbedded(problems);
            store.AddSink(&engine);
            open = store.Open(dir.File(L"warp.db"));
            if (start) engine.Start(&store, Configure(cfg));
        }
        ~EngineFixture()
        {
            engine.Stop();                    // before the store: the engine reads and writes it
            store.Close();
        }
        SummaryEngine::Config Configure(SummaryEngine::Config c) const
        {
            if (c.appDir.empty()) c.appDir = emptyAppDir.Path();
            c.workerExe = wt::ThisExe();
            c.contextRefreshMinutes = 0;
            return c;
        }
        bool Barrier() { return store.RunSync([](WriterContext&) {}, 30000); }

        // Waits until the subject has a summary (or the timeout passes).
        SubjectInfo WaitForSummary(const std::string& key, DWORD timeoutMs = 60000)
        {
            const ULONGLONG until = GetTickCount64() + timeoutMs;
            SubjectInfo s;
            while (GetTickCount64() < until)
            {
                if (store.GetSubject(key, s) && s.summaryId) return s;
                Sleep(100);
            }
            store.GetSubject(key, s);
            const SummaryEngine::Status st = engine.GetStatus();
            std::printf("    no summary for %s after %lu ms: subject state=%s detail=%s | engine running=%d paused=%d queued=%zu "
                        "job='%s' failures=%llu last_error='%s'\n", key.c_str(), timeoutMs, s.state.c_str(), s.stateDetail.c_str(),
                        st.running ? 1 : 0, st.paused ? 1 : 0, st.queued, st.currentJob.c_str(), (unsigned long long)st.failures,
                        st.lastError.c_str());
            return s;
        }
    };

    FileEventRecord Open(const std::wstring& path, int64_t eventMs = 0)
    {
        FileEventRecord r;
        r.action = L"OPEN";
        r.path = path;
        r.source = L"recent";
        r.eventMs = eventMs;
        return r;
    }

    LaunchEventRecord Launch(const std::wstring& exePath)
    {
        LaunchEventRecord r;
        r.exePath = exePath;
        r.exeName = EntityKey::BaseName(exePath);
        r.ctx.confidence = 0.95;
        return r;
    }

    std::wstring Fx(const wchar_t* name) { return wt::Fixture(std::wstring(L"content\\") + name); }
    bool Has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
}

TEST(Engine, ReportsTheModelAsUnavailableAndWhy)
{
    EngineFixture f;
    REQUIRE(f.open);
    const SummaryEngine::Status st = f.engine.GetStatus();
    CHECK(st.running);
    CHECK(st.enabled);
    CHECK_EQ(st.modelState, std::string("unavailable"));
    CHECK(!st.unavailableReason.empty());
    CHECK(st.appCatalogEntries >= 300);
    std::wstring model, mmproj;
    std::string name, reason;
    CHECK(!SummaryEngine::ResolveModel(f.emptyAppDir.Path(), "qwen3.5-2b", model, mmproj, name, reason));
    CHECK(!reason.empty());
}

TEST(Engine, DocumentsWithoutAModelGetAnExtractiveSummary)
{
    EngineFixture f;
    REQUIRE(f.open);
    const std::wstring doc = Fx(L"tidewater-release-notes.md");
    f.store.RecordFile(Open(doc));
    const SubjectInfo s = f.WaitForSummary(EntityKey::FileKey(doc));
    REQUIRE(s.summaryId > 0);
    CHECK_EQ(s.method, std::string("extractive"));
    CHECK_EQ(s.source, std::string("plaintext"));
    CHECK_EQ(s.state, std::string("ready"));
    CHECK(Has(s.brief, "tidewater-release-notes.md"));
    CHECK(Has(s.detailed, "Tidewater"));
    CHECK(f.engine.GetStatus().fallbacks >= 1);
}

TEST(Engine, OfficePdfAndImageFilesAreReadInTheSandbox)
{
    EngineFixture f;
    REQUIRE(f.open);
    for (const wchar_t* name : { L"marketing-budget-review.docx", L"solar-panel-maintenance.pdf", L"bicycle-parts-inventory.xlsx" })
        f.store.RecordFile(Open(Fx(name)));
    const SubjectInfo docx = f.WaitForSummary(EntityKey::FileKey(Fx(L"marketing-budget-review.docx")));
    const SubjectInfo pdf = f.WaitForSummary(EntityKey::FileKey(Fx(L"solar-panel-maintenance.pdf")));
    const SubjectInfo xlsx = f.WaitForSummary(EntityKey::FileKey(Fx(L"bicycle-parts-inventory.xlsx")));
    CHECK_EQ(docx.method, std::string("extractive"));
    CHECK(Has(docx.detailed, "Cold Brew"));
    CHECK_EQ(pdf.method, std::string("extractive"));
    CHECK(Has(pdf.detailed, "panel") || Has(pdf.detailed, "Panel"));
    CHECK_EQ(xlsx.method, std::string("extractive"));
    CHECK_EQ(xlsx.source, std::string("ooxml"));
    // Images need the model: without it they get a metadata summary that says so.
    f.store.RecordFile(Open(Fx(L"red-house-drawing.jpg")));
    const SubjectInfo img = f.WaitForSummary(EntityKey::FileKey(Fx(L"red-house-drawing.jpg")));
    CHECK_EQ(img.kind, std::string("image"));
    CHECK_EQ(img.method, std::string("metadata"));
    CHECK(Has(img.brief, "red-house-drawing.jpg"));
}

TEST(Engine, UnreadableFilesGetAMetadataSummaryWithTheReason)
{
    EngineFixture f;
    REQUIRE(f.open);
    const std::wstring locked = Fx(L"password-protected.docx"), empty = Fx(L"empty.txt");
    f.store.RecordFile(Open(locked));
    f.store.RecordFile(Open(empty));
    const SubjectInfo a = f.WaitForSummary(EntityKey::FileKey(locked));
    const SubjectInfo b = f.WaitForSummary(EntityKey::FileKey(empty));
    CHECK_EQ(a.method, std::string("metadata"));
    CHECK(Has(a.stateDetail, "password protected"));
    CHECK(!Has(a.detailed, "salary"));                      // the protected text is never read
    CHECK_EQ(b.method, std::string("metadata"));
    CHECK(Has(b.stateDetail, "empty file"));
}

TEST(Engine, KnownAppsUseTheCatalogAndOthersTheirVersionInformation)
{
    EngineFixture f;
    REQUIRE(f.open);
    const std::wstring notepad = L"C:\\Windows\\System32\\notepad.exe";
    f.store.RecordLaunch(Launch(notepad));
    const SubjectInfo n = f.WaitForSummary(StoreUtil::AppEntityKey(notepad, L""));
    REQUIRE(n.summaryId > 0);
    CHECK_EQ(n.method, std::string("catalog"));
    const AppCatalog::Entry* e = AppCatalog::FindByExe(notepad);
    REQUIRE(e);
    CHECK_EQ(n.brief, e->brief);
    CHECK_EQ(n.detailed, e->detailed);
    // An app the catalog does not know: summarized from its version resource (no model here).
    const std::wstring tool = L"C:\\Windows\\System32\\cmdkey.exe";
    if (GetFileAttributesW(tool.c_str()) != INVALID_FILE_ATTRIBUTES && !AppCatalog::FindByExe(tool))
    {
        f.store.RecordLaunch(Launch(tool));
        const SubjectInfo t = f.WaitForSummary(StoreUtil::AppEntityKey(tool, L""));
        REQUIRE(t.summaryId > 0);
        CHECK_EQ(t.source, std::string("version_info"));
        CHECK(t.method == "metadata" || t.method == "extractive");
    }
    CHECK(f.engine.GetStatus().catalogHits >= 1);
}

TEST(Engine, KnownAppSummariesNeverWaitInTheQueue)
{
    EngineFixture f;
    REQUIRE(f.open);
    // With the engine thread stopped nothing leaves the queue - as when it is busy with minutes of model
    // work. A known app's catalog summary must not depend on it; an unknown app still waits its turn.
    f.engine.Stop();
    const std::wstring notepad = L"C:\\Windows\\System32\\notepad.exe";
    f.store.RecordLaunch(Launch(notepad));
    const SubjectInfo n = f.WaitForSummary(StoreUtil::AppEntityKey(notepad, L""), 10000);
    REQUIRE(n.summaryId > 0);
    CHECK_EQ(n.method, std::string("catalog"));
    CHECK_EQ(n.state, std::string("ready"));
    const std::wstring tool = L"C:\\Windows\\System32\\cmdkey.exe";
    if (GetFileAttributesW(tool.c_str()) != INVALID_FILE_ATTRIBUTES && !AppCatalog::FindByExe(tool))
    {
        f.store.RecordLaunch(Launch(tool));
        REQUIRE(f.Barrier());
        REQUIRE(f.Barrier());
        SubjectInfo t;
        REQUIRE(f.store.GetSubject(StoreUtil::AppEntityKey(tool, L""), t));
        CHECK_EQ(t.summaryId, (int64_t)0);
        CHECK_EQ(t.state, std::string("pending"));
    }
}

TEST(Engine, PageTextIsSummarizedAndNeverStored)
{
    EngineFixture f;
    REQUIRE(f.open);
    const std::wstring url = L"https://example.org/guides/composting";
    BrowseEventRecord b;
    b.browser = L"msedge.exe";
    b.url = url;
    b.host = L"example.org";
    b.title = L"Home composting guide";
    f.store.RecordBrowse(b);
    REQUIRE(f.Barrier());
    PageText page;
    page.url = url;
    page.title = L"Home composting guide";
    page.host = L"example.org";
    page.browser = L"msedge.exe";
    page.text = L"Home composting turns kitchen scraps into soil. Mix green material such as vegetable peels with brown "
                L"material such as dry leaves, keep the pile moist, and turn it every two weeks. Finished compost smells "
                L"earthy and is ready in about three months.";
    page.capturedMs = wt::NowMs();
    f.engine.SubmitPageText(page);
    const SubjectInfo s = f.WaitForSummary(StoreUtil::WebEntityKey(url, L"", L"Home composting guide"));
    REQUIRE(s.summaryId > 0);
    CHECK_EQ(s.source, std::string("uia"));
    CHECK_EQ(s.method, std::string("extractive"));
    CHECK(Has(s.detailed, "compost"));
    // Only the summary is kept: the database holds no copy of the page text beyond the excerpt in it.
    CHECK(!Has(s.detailed, "Finished compost smells earthy and is ready in about three months.") ||
          WarpJson::Utf8ToWide(s.detailed).size() <= SummaryPrompts::kDetailedMaxChars);
}

TEST(Engine, ContextWithoutAModelIsAssembledFromTheItemSummaries)
{
    EngineFixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    const std::wstring doc = Fx(L"hiring-meeting-notes.txt");
    FocusEventRecord focus;
    focus.exePath = L"C:\\Windows\\System32\\notepad.exe";
    focus.exeName = L"notepad.exe";
    focus.startMs = now - 900000;
    focus.endMs = now - 60000;
    focus.activeSecs = 700;
    focus.docKey = EntityKey::FileKey(doc);
    focus.docDisplay = doc;
    focus.docType = "file";
    focus.docResolution = "filename_candidate";
    f.store.RecordFocus(focus);
    f.store.RecordFile(Open(doc, now - 900000));
    REQUIRE(f.WaitForSummary(EntityKey::FileKey(doc)).summaryId > 0);

    SummaryEngine::ContextRequest r;
    r.startMs = now - 3600000;
    r.endMs = now;
    r.waitMs = 30000;
    const SummaryEngine::ContextResult c = f.engine.GetContext(r);
    CHECK_EQ(c.status, std::string("ready"));
    CHECK_EQ(c.method, std::string("extractive"));
    CHECK(Has(c.brief, "hiring-meeting-notes.txt"));
    REQUIRE(!c.items.empty());
    CHECK(c.items[0].subject.display == L"hiring-meeting-notes.txt");
    CHECK_EQ(c.pendingItems, 0);
    // Assembled text is not stored (only model output and hourly digests are).
    CHECK(f.store.ListContextSummaries(0, now + 60000, "window", 10).empty());

    SummaryEngine::ContextRequest empty;
    empty.startMs = now - 10LL * 86400000;
    empty.endMs = now - 9LL * 86400000;
    CHECK_EQ(f.engine.GetContext(empty).status, std::string("empty"));
    SummaryEngine::ContextRequest images = r;
    images.kinds = SUBJECT_IMAGE;
    CHECK_EQ(f.engine.GetContext(images).status, std::string("empty"));
}

TEST(Engine, HourlyDigestsFollowTheLocalClock)
{
    // 2026-12-17 08:14:30 UTC.
    const int64_t now = 1797495270000;
    const int64_t hour = 3600000;
    // UTC and whole-hour zones: the hour starts at :00 UTC.
    CHECK_EQ(SummaryEngine::LocalHourStart(now, 0), now - now % hour);
    CHECK_EQ(SummaryEngine::LocalHourStart(now, -480), now - now % hour);
    // UTC+5:30 (13:44:30 local): the local hour 13:00 began at 07:30 UTC.
    CHECK_EQ(SummaryEngine::LocalHourStart(now, 330), now - now % hour - 30 * 60000);
    // UTC+5:45 (13:59:30 local) and UTC-3:30 (04:44:30 local).
    CHECK_EQ(SummaryEngine::LocalHourStart(now, 345), now - 59 * 60000 - 30000);
    CHECK_EQ(SummaryEngine::LocalHourStart(now, -210), now - 44 * 60000 - 30000);
    // Exactly on a local hour boundary the new hour has begun.
    const int64_t boundary = SummaryEngine::LocalHourStart(now, 330);
    CHECK_EQ(SummaryEngine::LocalHourStart(boundary, 330), boundary);
    CHECK_EQ(SummaryEngine::LocalHourStart(boundary - 1, 330), boundary - hour);
}

TEST(Engine, PausedEngineSummarizesNothingUntilResumed)
{
    EngineFixture f;
    REQUIRE(f.open);
    f.engine.SetPaused(true);
    const std::wstring doc = Fx(L"sourdough-recipe.rtf");
    f.store.RecordFile(Open(doc));
    REQUIRE(f.Barrier());
    Sleep(3000);
    SubjectInfo s;
    REQUIRE(f.store.GetSubject(EntityKey::FileKey(doc), s));
    CHECK_EQ(s.summaryId, (int64_t)0);
    SummaryEngine::ContextRequest r;
    r.startMs = wt::NowMs() - 3600000;
    r.endMs = wt::NowMs();
    CHECK_EQ(f.engine.GetContext(r).status, std::string("paused"));
    CHECK(f.engine.GetStatus().paused);
    f.engine.SetPaused(false);
    CHECK(f.WaitForSummary(EntityKey::FileKey(doc)).summaryId > 0);
}

TEST(Engine, DisabledKindsAndDisabledSummariesAreRespected)
{
    SummaryEngine::Config cfg;
    cfg.documents = false;
    EngineFixture f(cfg);
    REQUIRE(f.open);
    const std::wstring doc = Fx(L"tidewater-release-notes.md");
    f.store.RecordFile(Open(doc));
    f.store.RecordLaunch(Launch(L"C:\\Windows\\System32\\notepad.exe"));
    CHECK(f.WaitForSummary(StoreUtil::AppEntityKey(L"C:\\Windows\\System32\\notepad.exe", L"")).summaryId > 0);
    Sleep(1500);
    SubjectInfo s;
    REQUIRE(f.store.GetSubject(EntityKey::FileKey(doc), s));
    CHECK_EQ(s.summaryId, (int64_t)0);

    SummaryEngine::Config off;
    off.enabled = false;
    EngineFixture g(off);
    REQUIRE(g.open);
    g.store.RecordLaunch(Launch(L"C:\\Windows\\System32\\notepad.exe"));
    REQUIRE(g.Barrier());
    Sleep(1500);
    SubjectInfo t;
    REQUIRE(g.store.GetSubject(StoreUtil::AppEntityKey(L"C:\\Windows\\System32\\notepad.exe", L""), t));
    CHECK_EQ(t.summaryId, (int64_t)0);
    SummaryEngine::ContextRequest r;
    r.startMs = wt::NowMs() - 3600000;
    r.endMs = wt::NowMs();
    CHECK_EQ(g.engine.GetContext(r).status, std::string("unavailable"));
}

TEST(Engine, ClearAllWhileSummarizingLeavesNothingBehind)
{
    EngineFixture f;
    REQUIRE(f.open);
    for (const wchar_t* name : { L"tidewater-release-notes.md", L"hiring-meeting-notes.txt", L"sourdough-recipe.rtf",
                                  L"marketing-budget-review.docx", L"solar-panel-maintenance.pdf" })
        f.store.RecordFile(Open(Fx(name)));
    REQUIRE(f.Barrier());
    REQUIRE(f.store.ClearAll());
    Sleep(3000);                                            // any in-flight job finishes and is dropped
    int64_t subjects = -1, summaries = -1, contexts = -1;
    f.store.CountSummaries(subjects, summaries, contexts);
    CHECK_EQ(subjects, (int64_t)0);
    CHECK_EQ(summaries, (int64_t)0);
}

TEST(Engine, OneShotFileSummaryMatchesTheEngine)
{
    wt::TempDir empty;
    SummaryEngine::Config c;
    c.appDir = empty.Path();
    c.workerExe = wt::ThisExe();
    auto run = [&](const std::wstring& path)
    {
        const WarpJson::ParseResult pr = WarpJson::Parse(SummaryEngine::SummarizeFileOnce(c, path));
        return pr.ok ? pr.value : WarpJson::Value();
    };
    const WarpJson::Value md = run(Fx(L"tidewater-release-notes.md"));
    CHECK(md.get("ok").asBool(false));
    CHECK_EQ(md.get("method").asString(), std::string("extractive"));
    CHECK_EQ(md.get("kind").asString(), std::string("document"));
    CHECK(Has(md.get("detail").asString(), "model unavailable"));
    CHECK(md.get("content_integrity").asString() == "low" || md.get("content_integrity").asString() == "medium");
    const WarpJson::Value img = run(Fx(L"ice-cream-sales-chart.png"));
    CHECK_EQ(img.get("kind").asString(), std::string("image"));
    CHECK_EQ(img.get("method").asString(), std::string("metadata"));
    CHECK(img.get("image_width").asInt64(0) > 0);
    const WarpJson::Value missing = run(Fx(L"no-such-file.docx"));
    CHECK_EQ(missing.get("detail").asString(), std::string("file not available"));
    const WarpJson::Value locked = run(Fx(L"password-protected.docx"));
    CHECK_EQ(locked.get("detail").asString(), std::string("password protected"));
    // Files the engine never opens get the same reason here (the evaluation relies on it).
    const WarpJson::Value empty0 = run(Fx(L"empty.txt"));
    CHECK_EQ(empty0.get("method").asString(), std::string("metadata"));
    CHECK_EQ(empty0.get("detail").asString(), std::string("empty file"));
}
