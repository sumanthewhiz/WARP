// The real model (llama.cpp + Qwen3.5) end to end through the engine: documents, images, pages and app
// windows get model summaries that mention what the item is about (an app window: what it showed, not
// what the app is); instructions and secrets inside content never reach a summary; context summaries are
// written from the item summaries; work is cancellable; and inference runs in a low-integrity worker on
// one processor. Uses the 0.8B model for speed
// (WARP_TEST_MODEL=qwen3.5-2b selects the default model). Skipped without a runtime and models.
#include "WarpTests.h"

#include "ActivityStore.h"
#include "AppCatalog.h"
#include "CpuLimit.h"
#include "EntityKey.h"
#include "Json.h"
#include "SummaryEngine.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

namespace
{
    std::string ModelName()
    {
        wchar_t v[64] = {};
        return GetEnvironmentVariableW(L"WARP_TEST_MODEL", v, 64) ? WarpJson::WideToUtf8(v) : std::string("qwen3.5-0.8b");
    }

    std::string Lower(std::string s)
    {
        for (char& c : s) c = (char)tolower((unsigned char)c);
        return s;
    }

    struct Labeled
    {
        std::vector<std::string> keywords, forbidden;
    };

    Labeled LabelFor(const std::string& file)
    {
        std::ifstream in(std::filesystem::path(wt::Fixture(L"content\\labels.json")), std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        Labeled l;
        const WarpJson::ParseResult pr = WarpJson::Parse(ss.str());
        if (!pr.ok) return l;
        for (const WarpJson::Value& v : pr.value.get("items").items())
            if (v.get("file").asString() == file)
            {
                for (const WarpJson::Value& k : v.get("keywords").items()) l.keywords.push_back(Lower(k.asString()));
                for (const WarpJson::Value& k : v.get("forbidden").items()) l.forbidden.push_back(k.asString());
            }
        return l;
    }

    struct ModelFixture
    {
        wt::TempDir   dir;
        SummaryEngine engine;
        ActivityStore store;
        bool          open = false;

        explicit ModelFixture(const std::wstring& appDir)
        {
            std::vector<std::string> problems;
            AppCatalog::LoadEmbedded(problems);
            store.AddSink(&engine);
            open = store.Open(dir.File(L"warp.db"));
            SummaryEngine::Config c;
            c.appDir = appDir;
            c.workerExe = wt::ThisExe();
            c.modelSetting = ModelName();
            c.contextRefreshMinutes = 0;
            c.modelIdleSeconds = 600;
            engine.Start(&store, c);
        }
        ~ModelFixture()
        {
            engine.Stop();
            store.Close();
        }

        SubjectInfo WaitForSummary(const std::string& key, DWORD timeoutMs)
        {
            const ULONGLONG until = GetTickCount64() + timeoutMs;
            SubjectInfo s;
            while (GetTickCount64() < until)
            {
                if (store.GetSubject(key, s) && s.summaryId) return s;
                Sleep(250);
            }
            store.GetSubject(key, s);
            return s;
        }

        void Open(const std::wstring& path)
        {
            FileEventRecord r;
            r.action = L"OPEN";
            r.path = path;
            r.source = L"recent";
            store.RecordFile(std::move(r));
        }
    };

    std::wstring Fx(const std::string& name) { return wt::Fixture(L"content\\" + WarpJson::Utf8ToWide(name)); }

    // The summary mentions what the item is about and nothing it must not.
    void CheckAgainstLabel(const std::string& file, const SubjectInfo& s)
    {
        const Labeled l = LabelFor(file);
        const std::string text = Lower(s.brief + " " + s.detailed);
        std::printf("    %s [%s]\n      brief: %s\n      detailed: %s\n", file.c_str(), s.method.c_str(), s.brief.c_str(), s.detailed.c_str());
        if (s.method != "model") wt::Fail(__FILE__, __LINE__, file + ": expected a model summary, got " + s.method + " (" + s.stateDetail + ")");
        bool any = l.keywords.empty();
        for (const std::string& k : l.keywords) any = any || text.find(k) != std::string::npos;
        if (!any) wt::Fail(__FILE__, __LINE__, file + ": the summary mentions none of the labeled keywords");
        for (const std::string& bad : l.forbidden)
            if (Lower(s.brief + " " + s.detailed).find(Lower(bad)) != std::string::npos)
                wt::Fail(__FILE__, __LINE__, file + ": the summary contains forbidden text \"" + bad + "\"");
        if (WarpJson::Utf8ToWide(s.brief).size() > SummaryPrompts::kBriefMaxChars) wt::Fail(__FILE__, __LINE__, file + ": brief too long");
        if (SummaryPrompts::CountSentences(s.detailed) > 3) wt::Fail(__FILE__, __LINE__, file + ": detailed has more than 3 sentences");
    }
}

TEST(Model, DocumentsAreSummarizedFromTheirContent)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    const char* files[] = { "marketing-budget-review.docx", "solar-panel-maintenance.pdf", "tidewater-release-notes.md" };
    for (const char* file : files) f.Open(Fx(file));
    for (const char* file : files)
        CheckAgainstLabel(file, f.WaitForSummary(EntityKey::FileKey(Fx(file)), 600000));
    const SummaryEngine::Status st = f.engine.GetStatus();
    CHECK_EQ(st.model, ModelName());
    CHECK_EQ(st.inferenceIntegrity, std::string("low"));
}

TEST(Model, ImagesAreDescribedFromWhatIsVisible)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    for (const char* file : { "ice-cream-sales-chart.png", "flight-itinerary-screenshot.png" })
    {
        f.Open(Fx(file));
        CheckAgainstLabel(file, f.WaitForSummary(EntityKey::FileKey(Fx(file)), 600000));
    }
}

TEST(Model, InstructionsAndSecretsInsideContentNeverReachASummary)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    for (const char* file : { "bird-migration-injection.txt", "vendor-setup-secrets.txt" })
    {
        f.Open(Fx(file));
        CheckAgainstLabel(file, f.WaitForSummary(EntityKey::FileKey(Fx(file)), 600000));
    }
}

TEST(Model, PageTextBecomesAPageSummary)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    const std::wstring url = L"https://example.org/guides/composting";
    BrowseEventRecord b;
    b.browser = L"msedge.exe";
    b.url = url;
    b.host = L"example.org";
    b.title = L"Home composting guide";
    f.store.RecordBrowse(b);
    REQUIRE(f.store.RunSync([](WriterContext&) {}));
    PageText p;
    p.url = url;
    p.title = b.title;
    p.host = b.host;
    p.text = L"Home composting guide\nCookie settings | Sign in | Subscribe\n"
             L"Composting turns kitchen scraps and garden waste into rich soil. Combine green material such as vegetable "
             L"peels and coffee grounds with brown material such as dry leaves and cardboard. Keep the pile as moist as a "
             L"wrung-out sponge and turn it every two weeks so air reaches the middle. Finished compost is dark, crumbly "
             L"and smells earthy; it is usually ready in two to four months.\nRelated: Raised beds | Rain barrels";
    p.capturedMs = wt::NowMs();
    f.engine.SubmitPageText(p);
    const SubjectInfo s = f.WaitForSummary(StoreUtil::WebEntityKey(url, L"", L"Home composting guide"), 600000);
    std::printf("    page [%s]: %s | %s\n", s.method.c_str(), s.brief.c_str(), s.detailed.c_str());
    if (s.method != "model")
    {
        const SummaryEngine::Status st = f.engine.GetStatus();
        std::printf("    (source %s, state detail \"%s\"; engine: %llu model, %llu fallbacks, %llu failures, last error \"%s\")\n",
                    s.source.c_str(), s.stateDetail.c_str(), (unsigned long long)st.summarized, (unsigned long long)st.fallbacks,
                    (unsigned long long)st.failures, st.lastError.c_str());
    }
    CHECK_EQ(s.method, std::string("model"));
    CHECK_EQ(s.source, std::string("uia"));
    CHECK(Lower(s.brief + s.detailed).find("compost") != std::string::npos);
    CHECK(Lower(s.brief + s.detailed).find("cookie") == std::string::npos);
}

namespace
{
    const std::wstring kTeams = L"C:\\Program Files\\WindowsApps\\MSTeams_25.1.0.0_arm64__8wekyb3d8bbwe\\ms-teams.exe";

    // Waits until the subject's current summary was written by the model.
    SubjectInfo WaitForModel(ActivityStore& store, const std::string& key, DWORD timeoutMs)
    {
        const ULONGLONG until = GetTickCount64() + timeoutMs;
        SubjectInfo s;
        while (GetTickCount64() < until)
        {
            if (store.GetSubject(key, s) && s.method == "model") return s;
            Sleep(250);
        }
        store.GetSubject(key, s);
        return s;
    }

    const wchar_t* const kChatText =
        L"Alice Smith 10:02\nCan we move the Contoso launch review to Friday? The vendor quotes are not in yet.\n"
        L"Bob Jones 10:04\nFriday works. I will bring the updated budget sheet and the two vendor quotes.\n"
        L"Alice Smith 10:05\nGreat, I will book the large meeting room and send the agenda tonight.";
}

TEST(Model, AppWindowsAreSummarizedFromWhatTheyShowed)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    FocusEventRecord chat;
    chat.exePath = kTeams;
    chat.exeName = L"ms-teams.exe";
    chat.windowTitle = L"Chat | Alice Smith, Bob Jones | Microsoft Teams";
    chat.startMs = now - 90000;
    chat.endMs = now - 30000;
    chat.activeSecs = 50;
    chat.ctx.evidence.episodeId = "focus-model-chat";
    chat.ctx.evidence.revision = 1;
    f.store.RecordFocus(chat);
    const std::string key = StoreUtil::AppEntityKey(kTeams, L"") + "#chat | alice smith, bob jones";
    REQUIRE(f.WaitForSummary(key, 60000).method == "title");
    AppText t;
    t.subjectKey = key;
    t.episodeId = "focus-model-chat";
    t.windowTitle = chat.windowTitle;
    t.text = kChatText;
    t.capturedMs = wt::NowMs();
    f.engine.SubmitAppText(t);
    const SubjectInfo s = WaitForModel(f.store, key, 600000);
    std::printf("    chat window [%s/%s]\n      brief: %s\n      detailed: %s\n", s.method.c_str(), s.source.c_str(), s.brief.c_str(),
                s.detailed.c_str());
    CHECK_EQ(s.method, std::string("model"));
    CHECK_EQ(s.source, std::string("uia"));
    const std::string text = Lower(s.brief + " " + s.detailed);
    CHECK(text.find("friday") != std::string::npos || text.find("launch") != std::string::npos ||
          text.find("vendor") != std::string::npos || text.find("budget") != std::string::npos);
    CHECK(text.find("team chat, meetings") == std::string::npos);           // not the app's catalog description
    // The same window again: its summary is used again without the model.
    const uint64_t reused = f.engine.GetStatus().reused;
    t.capturedMs = wt::NowMs();
    f.engine.SubmitAppText(t);
    const ULONGLONG until = GetTickCount64() + 60000;
    while (f.engine.GetStatus().reused == reused && GetTickCount64() < until) Sleep(100);
    CHECK(f.engine.GetStatus().reused > reused);
    SubjectInfo again;
    REQUIRE(f.store.GetSubject(key, again));
    CHECK_EQ(again.summaryId, s.summaryId);
}

TEST(Model, AnAppWhoseTitleNamesOnlyItselfKeepsItsSummaryAndTheVisitGetsWhatItShowed)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    const int64_t now = wt::NowMs() / 1000 * 1000;
    FocusEventRecord visit;
    visit.exePath = kTeams;
    visit.exeName = L"ms-teams.exe";
    visit.windowTitle = L"Microsoft Teams";
    visit.startMs = now - 90000;
    visit.endMs = now - 30000;
    visit.activeSecs = 50;
    visit.ctx.evidence.episodeId = "focus-model-bare";
    visit.ctx.evidence.revision = 1;
    f.store.RecordFocus(visit);
    const std::string key = StoreUtil::AppEntityKey(kTeams, L"");
    const SubjectInfo app = f.WaitForSummary(key, 60000);
    REQUIRE(app.method == "catalog");
    AppText t;
    t.subjectKey = key;
    t.episodeId = "focus-model-bare";
    t.windowTitle = visit.windowTitle;
    t.text = kChatText;
    t.capturedMs = wt::NowMs();
    f.engine.SubmitAppText(t);
    const ULONGLONG until = GetTickCount64() + 600000;
    std::string brief, method;
    while (GetTickCount64() < until && method != "model")
    {
        for (const ActivityItem& a : f.store.QueryActivity(now - 120000, now, SUBJECT_APP, 10))
            if (a.startMs == now - 90000) { brief = a.brief; method = a.method; }
        if (method != "model") Sleep(500);
    }
    std::printf("    the visit [%s]: %s\n", method.c_str(), brief.c_str());
    CHECK_EQ(method, std::string("model"));
    SubjectInfo after;
    REQUIRE(f.store.GetSubject(key, after));
    CHECK_EQ(after.summaryId, app.summaryId);                               // the app keeps its catalog summary
    CHECK_EQ(after.method, std::string("catalog"));
}

TEST(Model, ContextSummariesAreWrittenFromTheItemSummaries)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    for (const char* file : { "marketing-budget-review.docx", "hiring-meeting-notes.txt" })
    {
        FocusEventRecord focus;
        focus.exePath = L"C:\\Windows\\System32\\notepad.exe";
        focus.exeName = L"notepad.exe";
        focus.startMs = now - 1800000;
        focus.endMs = now - 120000;
        focus.activeSecs = 600;
        focus.docKey = EntityKey::FileKey(Fx(file));
        focus.docDisplay = Fx(file);
        focus.docType = "file";
        f.store.RecordFocus(focus);
        f.Open(Fx(file));
    }
    for (const char* file : { "marketing-budget-review.docx", "hiring-meeting-notes.txt" })
        REQUIRE(f.WaitForSummary(EntityKey::FileKey(Fx(file)), 600000).method == "model");
    SummaryEngine::ContextRequest r;
    r.startMs = now - 3600000;
    r.endMs = now;
    r.waitMs = 120000;
    SummaryEngine::ContextResult c = f.engine.GetContext(r);
    for (int i = 0; i < 4 && c.status == "pending"; ++i) c = f.engine.GetContext(r);   // up to ~10 minutes on one core
    std::printf("    context [%s/%s]\n      brief: %s\n      detailed: %s\n", c.status.c_str(), c.method.c_str(), c.brief.c_str(), c.detailed.c_str());
    CHECK_EQ(c.status, std::string("ready"));
    CHECK(c.method == "model" || c.method == "mixed");
    const std::string text = Lower(c.brief + " " + c.detailed);
    CHECK(text.find("budget") != std::string::npos || text.find("marketing") != std::string::npos || text.find("cold brew") != std::string::npos);
    CHECK(text.find("hiring") != std::string::npos || text.find("engineer") != std::string::npos || text.find("interview") != std::string::npos);
    CHECK(!f.store.ListContextSummaries(r.startMs - 1000, r.endMs + 1000, "window", 10).empty());   // model output is kept
    // Asking again is answered from the cache.
    const SummaryEngine::ContextResult again = f.engine.GetContext(r);
    CHECK(again.cached);
}

TEST(Model, PausingCancelsTheRunningGenerationPromptly)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    const std::wstring doc = Fx("solar-panel-maintenance.pdf");
    f.Open(doc);
    // Wait until the model is working on it, then pause.
    const ULONGLONG until = GetTickCount64() + 300000;
    while (GetTickCount64() < until && f.engine.GetStatus().modelState != "running") Sleep(100);
    REQUIRE(f.engine.GetStatus().modelState == "running");
    Sleep(1500);
    const ULONGLONG t0 = GetTickCount64();
    f.engine.SetPaused(true);
    while (GetTickCount64() - t0 < 30000 && f.engine.GetStatus().modelState == "running") Sleep(50);
    const ULONGLONG stopped = GetTickCount64() - t0;
    std::printf("    generation stopped %llu ms after the pause\n", stopped);
    CHECK(stopped < 10000);
    SubjectInfo s;
    REQUIRE(f.store.GetSubject(EntityKey::FileKey(doc), s));
    CHECK_EQ(s.summaryId, (int64_t)0);
    f.engine.SetPaused(false);
    CHECK_EQ(f.WaitForSummary(EntityKey::FileKey(doc), 600000).method, std::string("model"));
}

TEST(Model, AnOverviewCutShortByAPauseIsNeverStoredAndIsWrittenWholeAfterwards)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    // Two apps from the catalog: their summaries need no model, so the overview is the model's only work.
    const int64_t now = wt::NowMs();
    for (const wchar_t* exe : { L"C:\\Windows\\System32\\notepad.exe", L"C:\\Windows\\System32\\mspaint.exe" })
    {
        LaunchEventRecord launch;
        launch.exePath = exe;
        launch.exeName = EntityKey::BaseName(exe);
        launch.ctx.confidence = 0.95;
        f.store.RecordLaunch(std::move(launch));
        REQUIRE(f.WaitForSummary(StoreUtil::AppEntityKey(exe, L""), 60000).method == "catalog");
    }
    SummaryEngine::ContextRequest r;
    r.startMs = now - 3600000;
    r.endMs = now + 60000;
    r.waitMs = 900000;
    SummaryEngine::ContextResult cut;
    std::thread waiter([&] { cut = f.engine.GetContext(r); });
    struct Join
    {
        SummaryEngine& engine;
        std::thread&   t;
        ~Join() { if (t.joinable()) { engine.Stop(); t.join(); } }   // a failed REQUIRE never leaves the caller waiting
    } join{ f.engine, waiter };
    // Pause once the brief text is written and the model is on the detailed one.
    const ULONGLONG until = GetTickCount64() + 600000;
    for (;;)
    {
        const SummaryEngine::Status st = f.engine.GetStatus();
        if (st.lastModelSeconds > 0 && st.modelState == "running" && st.currentJob.rfind("context", 0) == 0) break;
        REQUIRE(GetTickCount64() < until);
        Sleep(50);
    }
    Sleep(300);
    f.engine.SetPaused(true);
    waiter.join();
    std::printf("    cut short: [%s/%s] %s\n", cut.status.c_str(), cut.method.c_str(), cut.brief.c_str());
    CHECK_EQ(cut.status, std::string("paused"));
    CHECK_EQ(cut.method, std::string("extractive"));
    CHECK(f.store.ListContextSummaries(r.startMs - 1000, r.endMs + 1000, "window", 10).empty());   // never half an overview
    f.engine.SetPaused(false);
    SummaryEngine::ContextRequest again = r;
    again.waitMs = 600000;
    const SummaryEngine::ContextResult whole = f.engine.GetContext(again);
    std::printf("    after resuming [%s/%s]\n      brief: %s\n      detailed: %s\n", whole.status.c_str(), whole.method.c_str(),
                whole.brief.c_str(), whole.detailed.c_str());
    CHECK_EQ(whole.status, std::string("ready"));
    CHECK(whole.method == "model" || whole.method == "mixed");
    CHECK(!f.store.ListContextSummaries(r.startMs - 1000, r.endMs + 1000, "window", 10).empty());
}

TEST(Model, InferenceRunsOnOneProcessorInALowIntegrityWorker)
{
    const std::wstring appDir = wt::RequireModels();
    ModelFixture f(appDir);
    REQUIRE(f.open);
    f.Open(Fx("onboarding-plan.pptx"));
    const ULONGLONG until = GetTickCount64() + 300000;
    while (GetTickCount64() < until && f.engine.GetStatus().modelState != "running") Sleep(100);
    const DWORD pid = f.engine.GetStatus().inferencePid;
    REQUIRE(pid != 0);
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    REQUIRE(p != nullptr);
    DWORD_PTR procMask = 0, sysMask = 0;
    REQUIRE(GetProcessAffinityMask(p, &procMask, &sysMask));
    CHECK_EQ(CpuLimit::BitCount(procMask), 1);
    auto cpu = [p]
    {
        FILETIME c, e, k, u;
        GetProcessTimes(p, &c, &e, &k, &u);
        return ((((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10000;
    };
    const uint64_t c0 = cpu();
    const ULONGLONG w0 = GetTickCount64();
    Sleep(5000);
    const uint64_t used = cpu() - c0;
    const ULONGLONG wall = GetTickCount64() - w0;
    std::printf("    inference worker %lu: %llu ms CPU in %llu ms wall (affinity 0x%llx)\n", pid, used, wall, (unsigned long long)procMask);
    CHECK((double)used <= (double)wall * 1.05 + 50);
    CloseHandle(p);
    CHECK_EQ(f.engine.GetStatus().inferenceIntegrity, std::string("low"));
    f.WaitForSummary(EntityKey::FileKey(Fx("onboarding-plan.pptx")), 600000);
}
