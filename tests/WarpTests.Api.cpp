// API v3: ApiServer::Handle in process against a real store and summary engine (no model) - the
// same code path the pipe uses, minus the transport - plus the pipe message reader itself.
#include "WarpTests.h"

#include "ActivityStore.h"
#include "ApiServer.h"
#include "AppCatalog.h"
#include "EntityKey.h"
#include "Json.h"
#include "SummaryEngine.h"

#include <set>
#include <thread>

struct ApiServerPipeTest
{
    static bool Read(ApiServer& server, HANDLE pipe, HANDLE event, std::string& value, bool& tooLarge)
    { return server.ReadMessage(pipe, event, value, 1000, tooLarge); }
};

namespace
{
    struct ApiFixture
    {
        wt::TempDir   dir;
        wt::TempDir   noModel;
        SummaryEngine engine;
        ActivityStore store;
        ApiServer     api;
        bool          open = false;
        int64_t       pausedUntil = -1;

        ApiFixture()
        {
            std::vector<std::string> problems;
            AppCatalog::LoadEmbedded(problems);
            store.AddSink(&engine);
            open = store.Open(dir.File(L"api.db"));
            SummaryEngine::Config cfg;
            cfg.appDir = noModel.Path();
            cfg.workerExe = wt::ThisExe();
            cfg.contextRefreshMinutes = 0;
            // The tests write item summaries themselves: the engine only answers context requests.
            cfg.documents = cfg.images = cfg.apps = cfg.web = false;
            engine.Start(&store, cfg);
            ApiServer::Deps d;
            d.store = &store;
            d.engine = &engine;
            d.presence = [] { return std::string("active"); };
            d.productVersion = "7.0.0-test";
            d.setPaused = [this](int64_t until) { pausedUntil = until; return true; };
            d.statusProvider = [](WarpJson::Writer& w, bool full) { w.KV("provider_full", full); };
            api.Configure(d);
        }
        ~ApiFixture()
        {
            engine.Stop();
            store.Close();
        }

        bool Barrier() { return store.RunSync([](WriterContext&) {}, 30000); }

        void Open(const std::wstring& path, int64_t eventMs = 0)
        {
            FileEventRecord r;
            r.action = L"OPEN";
            r.path = path;
            r.source = L"recent";
            r.eventMs = eventMs;
            store.RecordFile(std::move(r));
        }

        void Summarize(const std::wstring& path, const std::string& brief, const std::string& detailed)
        {
            SummaryWrite w;
            w.subjectKey = EntityKey::FileKey(path);
            w.brief = brief;
            w.detailed = detailed;
            w.method = "model";
            w.source = "ifilter";
            w.model = "qwen3.5-2b";
            w.fingerprint = "1:1";
            w.promptVersion = 1;
            store.WriteSummary(w);
        }

        WarpJson::Value Call(const std::string& request, const ApiClient& client = ApiClient::InProcess())
        {
            const std::string resp = api.Handle(request, client);
            WarpJson::ParseResult pr = WarpJson::Parse(resp);
            if (!pr.ok)
            {
                wt::Fail(__FILE__, __LINE__, "response is not valid JSON: " + resp);
                return WarpJson::Value();
            }
            if (pr.value.get("api_version").asInt64(0) != ApiServer::kApiVersion)
                wt::Fail(__FILE__, __LINE__, "response without api_version 3: " + resp);
            return pr.value;
        }
    };

    std::string ErrorCode(const WarpJson::Value& v) { return v.get("error").get("code").asString(std::string()); }
    const std::wstring kDir = L"C:\\ApiTest\\";
}

TEST(Api, RejectsMalformedRequestsWithStructuredErrors)
{
    ApiFixture f;
    REQUIRE(f.open);
    const WarpJson::Value bad = f.Call("not json");
    CHECK(!bad.get("ok").asBool(true));
    CHECK_EQ(ErrorCode(bad), std::string("invalid_json"));
    CHECK(!bad.get("error").get("message").asString().empty());
    CHECK_EQ(ErrorCode(f.Call("[1,2]")), std::string("invalid_request"));
    CHECK_EQ(ErrorCode(f.Call("{}")), std::string("invalid_request"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"NoSuchOp\"}")), std::string("unknown_op"));
    // API v2 operations are gone, not silently answered.
    for (const char* legacy : { "TopEntities", "ScoreEntities", "QueryInferences", "GetChanges", "GetRecentContext" })
        CHECK_EQ(ErrorCode(f.Call(std::string("{\"op\":\"") + legacy + "\"}")), std::string("unknown_op"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"SearchActivity\"}")), std::string("invalid_request"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"QueryActivity\",\"window_secs\":\"1h\"}")), std::string("invalid_request"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"QueryActivity\",\"kinds\":[\"video\"]}")), std::string("invalid_request"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"QueryActivity\",\"start\":200,\"end\":100}")), std::string("invalid_request"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"QueryActivity\",\"cursor\":\"garbage\"}")), std::string("invalid_request"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"GetSubjectSummaries\",\"keys\":[]}")), std::string("invalid_request"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"GetContextSummary\",\"wait_ms\":\"soon\"}")), std::string("invalid_request"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"ListContextSummaries\",\"kind\":\"weekly\"}")), std::string("invalid_request"));
}

TEST(Api, PipeReaderRetainsEveryByteOfALargeMessage)
{
    struct Handle
    {
        HANDLE value;
        ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    };
    const auto name = L"\\\\.\\pipe\\WarpTests-Multipart-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    Handle server{ CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 262144, 262144, 0, nullptr) };
    REQUIRE(server.value != INVALID_HANDLE_VALUE);
    Handle client{ CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr) };
    REQUIRE(client.value != INVALID_HANDLE_VALUE);
    Handle event{ CreateEventW(nullptr, TRUE, FALSE, nullptr) };
    OVERLAPPED connect{};
    connect.hEvent = event.value;
    const bool connected = ConnectNamedPipe(server.value, &connect) != FALSE;
    REQUIRE(connected || GetLastError() == ERROR_PIPE_CONNECTED);
    const std::string sent = "{\"op\":\"Ping\",\"padding\":\"" + std::string(150000, 'x') + "\"}";
    DWORD written = 0;
    REQUIRE(WriteFile(client.value, sent.data(), (DWORD)sent.size(), &written, nullptr) != FALSE);
    ApiServer api;
    std::string received;
    bool tooLarge = false;
    REQUIRE(ApiServerPipeTest::Read(api, server.value, event.value, received, tooLarge));
    CHECK(!tooLarge);
    CHECK(received == sent);
    const auto response = WarpJson::Parse(api.Handle(received, ApiClient::InProcess()));
    REQUIRE(response.ok);
    CHECK(response.value.get("pong").asBool(false));
}

TEST(Api, PingAndStatusDescribeTheSummaryEngine)
{
    ApiFixture f;
    REQUIRE(f.open);
    const WarpJson::Value ping = f.Call("{\"op\":\"Ping\"}");
    CHECK(ping.get("pong").asBool(false));
    CHECK(ping.get("store_open").asBool(false));
    CHECK_EQ(ping.get("version").asString(), std::string("7.0.0-test"));
    const WarpJson::Value st = f.Call("{\"op\":\"GetStatus\"}");
    CHECK(st.get("ok").asBool(false));
    CHECK_EQ(st.get("store").get("schema_version").asInt64(0), (int64_t)kStoreSchemaVersion);
    const WarpJson::Value& s = st.get("summaries");
    REQUIRE(s.isObject());
    CHECK(s.get("enabled").asBool(false));
    CHECK_EQ(s.get("model_state").asString(), std::string("unavailable"));
    CHECK(!s.get("unavailable_reason").asString().empty());
    CHECK(s.get("app_catalog_entries").asInt64(0) >= 300);
    CHECK(st.get("provider_full").asBool(false));         // WARP's own UI gets the full status
    ApiClient other;
    other.pid = 1234;
    const WarpJson::Value redacted = f.Call("{\"op\":\"GetStatus\"}", other);
    CHECK(!redacted.get("provider_full").asBool(true));
    CHECK(redacted.get("store").get("path").isNull());     // no paths for third parties
}

TEST(Api, QueryActivityPagesTheTimelineWithSummaries)
{
    ApiFixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    for (int i = 0; i < 25; ++i) f.Open(kDir + L"doc" + std::to_wstring(i) + L".docx", now - 60000 + i * 100);
    REQUIRE(f.Barrier());
    f.Summarize(kDir + L"doc3.docx", "Budget planning document for the spring.", "It lists spending. It sets targets.");
    REQUIRE(f.Barrier());
    std::set<int64_t> seen;
    std::string cursor;
    int pages = 0;
    for (;;)
    {
        std::string req;
        WarpJson::Writer w2(req);
        w2.BeginObject().KV("op", "QueryActivity").KV("window_secs", (int64_t)3600).KV("limit", (int64_t)10);
        if (!cursor.empty()) w2.KV("cursor", cursor);
        w2.EndObject();
        const WarpJson::Value page = f.Call(req);
        REQUIRE(page.get("ok").asBool(false));
        ++pages;
        for (const WarpJson::Value& a : page.get("activities").items())
        {
            CHECK(seen.insert(a.get("id").asInt64(0)).second);                    // no duplicates across pages
            CHECK_EQ(a.get("subject").get("kind").asString(), std::string("document"));
            if (a.get("subject").get("display").asString() == "doc3.docx")
            {
                CHECK_EQ(a.get("summary").get("brief").asString(), std::string("Budget planning document for the spring."));
                CHECK(a.get("summary").get("detailed").isNull());                 // only with include_detailed
            }
        }
        if (page.get("next_cursor").isNull()) break;
        cursor = page.get("next_cursor").asString();
        REQUIRE(pages < 10);
    }
    CHECK_EQ(seen.size(), (size_t)25);
    CHECK_EQ(pages, 3);
    // Detailed text on request; kind filters.
    const WarpJson::Value det = f.Call("{\"op\":\"QueryActivity\",\"window_secs\":3600,\"limit\":500,\"include_detailed\":true}");
    bool found = false;
    for (const WarpJson::Value& a : det.get("activities").items())
        if (a.get("subject").get("display").asString() == "doc3.docx")
        {
            found = true;
            CHECK_EQ(a.get("summary").get("detailed").asString(), std::string("It lists spending. It sets targets."));
        }
    CHECK(found);
    CHECK(f.Call("{\"op\":\"QueryActivity\",\"window_secs\":3600,\"kinds\":[\"image\",\"web\"]}").get("activities").items().empty());
}

TEST(Api, SubjectSummariesAcceptPathsInAnySpelling)
{
    ApiFixture f;
    REQUIRE(f.open);
    const std::wstring path = kDir + L"Na\x00EFve Plan (v2).docx";
    f.Open(path);
    REQUIRE(f.Barrier());
    f.Summarize(path, "A naive plan for version two of the product.", "It covers scope. It covers timing.");
    REQUIRE(f.Barrier());
    std::string req;
    WarpJson::Writer w(req);
    w.BeginObject().KV("op", "GetSubjectSummaries").Key("keys").BeginArray()
     .String(std::wstring(L"c:\\apitest\\NA\x00CFVE PLAN (V2).DOCX")).String(std::string("C:\\ApiTest\\never-seen.docx")).EndArray().EndObject();
    const WarpJson::Value v = f.Call(req);
    REQUIRE(v.get("ok").asBool(false));
    const auto& results = v.get("results").items();
    REQUIRE(results.size() == 2);
    CHECK(results[0].get("found").asBool(false));
    CHECK_EQ(results[0].get("input").asString(), WarpJson::WideToUtf8(L"c:\\apitest\\NA\x00CFVE PLAN (V2).DOCX"));   // echoed verbatim
    CHECK_EQ(results[0].get("summary").get("brief").asString(), std::string("A naive plan for version two of the product."));
    CHECK_EQ(results[0].get("subject").get("kind").asString(), std::string("document"));
    CHECK(!results[1].get("found").asBool(true));
}

TEST(Api, SearchActivityFindsItemsByWhatTheirSummariesSay)
{
    ApiFixture f;
    REQUIRE(f.open);
    f.Open(kDir + L"Q3.xlsx");
    f.Open(kDir + L"Notes.md");
    REQUIRE(f.Barrier());
    f.Summarize(kDir + L"Q3.xlsx", "Marketing budget for the cold brew launch.", "Spend by channel. Recommendations.");
    f.Summarize(kDir + L"Notes.md", "Notes from the data engineer interview loop.", "Rounds and owners. Next steps.");
    REQUIRE(f.Barrier());
    const WarpJson::Value v = f.Call("{\"op\":\"SearchActivity\",\"query\":\"cold brew\"}");
    REQUIRE(v.get("ok").asBool(false));
    REQUIRE(v.get("results").items().size() >= 1);
    CHECK_EQ(v.get("results").items()[0].get("subject").get("display").asString(), std::string("Q3.xlsx"));
    CHECK(f.Call("{\"op\":\"SearchActivity\",\"query\":\"interview\",\"kinds\":[\"web\"]}").get("results").items().empty());
}

TEST(Api, ContextSummariesAnswerWithStatusItemsAndHistory)
{
    ApiFixture f;
    REQUIRE(f.open);
    const int64_t now = wt::NowMs();
    // Nothing yet: "empty".
    WarpJson::Value v = f.Call("{\"op\":\"GetContextSummary\",\"window_secs\":3600}");
    REQUIRE(v.get("ok").asBool(false));
    CHECK_EQ(v.get("context").get("status").asString(), std::string("empty"));
    // A focused document with a summary: an assembled (extractive) context, ready at once.
    FocusEventRecord focus;
    focus.exePath = L"C:\\Windows\\System32\\notepad.exe";
    focus.exeName = L"notepad.exe";
    focus.startMs = now - 1200000;
    focus.endMs = now - 60000;
    focus.activeSecs = 900;
    focus.docKey = EntityKey::FileKey(kDir + L"Plan.md");
    focus.docDisplay = kDir + L"Plan.md";
    focus.docType = "file";
    f.store.RecordFocus(focus);
    REQUIRE(f.Barrier());
    f.Summarize(kDir + L"Plan.md", "Launch plan for the spring product release.", "Milestones and owners. Risks.");
    REQUIRE(f.Barrier());
    v = f.Call("{\"op\":\"GetContextSummary\",\"window_secs\":3600,\"wait_ms\":20000}");
    const WarpJson::Value& c = v.get("context");
    CHECK_EQ(c.get("status").asString(), std::string("ready"));
    CHECK_EQ(c.get("method").asString(), std::string("extractive"));
    CHECK(c.get("brief").asString().find("Launch plan for the spring product release") != std::string::npos);   // what it is about
    CHECK(c.get("detailed").asString().find("Plan.md") != std::string::npos);                                   // and its name
    CHECK(!c.get("stale").asBool(true));
    REQUIRE(c.get("items").items().size() == 1);
    CHECK_EQ(c.get("items").items()[0].get("summary_status").asString(), std::string("ready"));
    CHECK_EQ(c.get("items").items()[0].get("active_secs").asInt64(0), (int64_t)900);
    CHECK(f.Call("{\"op\":\"GetContextSummary\",\"window_secs\":3600,\"include_items\":false}").get("context").get("items").isNull());
    // Stored summaries (model output / hourly digests) are listed newest first. The engine may also have
    // written the digest of the previous clock hour (the focus session can overlap it), so the test looks
    // for its own row instead of counting.
    ContextSummaryRow row;
    row.startMs = now - 7200000;
    row.endMs = now - 3600000;
    row.scope = "all";
    row.kind = "hourly";
    row.signature = "h1";
    row.brief = "An hour of planning work.";
    row.detailed = "Planning work on the launch.";
    row.method = "model";
    row.model = "qwen3.5-2b";
    REQUIRE(f.store.WriteContextSummary(row) > 0);
    v = f.Call("{\"op\":\"ListContextSummaries\",\"window_secs\":86400,\"kind\":\"hourly\"}");
    const auto& listed = v.get("summaries").items();
    REQUIRE(!listed.empty());
    int ours = 0;
    for (size_t i = 0; i < listed.size(); ++i)
    {
        CHECK_EQ(listed[i].get("kind").asString(), std::string("hourly"));
        if (i > 0) CHECK(listed[i - 1].get("end_ms").asInt64(0) >= listed[i].get("end_ms").asInt64(0));
        if (listed[i].get("brief").asString() != "An hour of planning work.") continue;
        ++ours;
        CHECK_EQ(listed[i].get("detailed").asString(), std::string("Planning work on the launch."));
        CHECK_EQ(listed[i].get("method").asString(), std::string("model"));
        CHECK_EQ(listed[i].get("model").asString(), std::string("qwen3.5-2b"));
    }
    CHECK_EQ(ours, 1);
    for (const auto& w : f.Call("{\"op\":\"ListContextSummaries\",\"window_secs\":86400,\"kind\":\"window\"}").get("summaries").items())
        CHECK(w.get("brief").asString() != "An hour of planning work.");
}

TEST(Api, WaitForChangesReportsNewActivity)
{
    ApiFixture f;
    REQUIRE(f.open);
    const int64_t seq = f.Call("{\"op\":\"WaitForChanges\",\"timeout_ms\":0}").get("current").asInt64(-1);
    REQUIRE(seq >= 0);
    WarpJson::Value v = f.Call("{\"op\":\"WaitForChanges\",\"since\":" + std::to_string(seq) + ",\"timeout_ms\":300}");
    CHECK(!v.get("changed").asBool(true));
    std::thread t([&f] { Sleep(200); f.Open(kDir + L"Fresh.docx"); });
    v = f.Call("{\"op\":\"WaitForChanges\",\"since\":" + std::to_string(seq) + ",\"timeout_ms\":5000}");
    t.join();
    CHECK(v.get("changed").asBool(false));
    CHECK(v.get("current").asInt64(0) > seq);
}

TEST(Api, ScopesGuardActivityAndControlOperations)
{
    ApiFixture f;
    REQUIRE(f.open);
    ApiClient restricted;
    restricted.pid = 4321;
    restricted.activityScope = false;
    restricted.controlScope = false;
    for (const char* op : { "QueryActivity", "GetSubjectSummaries", "SearchActivity", "GetContextSummary", "ListContextSummaries", "GetSearchContext" })
        CHECK_EQ(ErrorCode(f.Call(std::string("{\"op\":\"") + op + "\"}", restricted)), std::string("forbidden"));
    CHECK(f.Call("{\"op\":\"Ping\"}", restricted).get("ok").asBool(false));
    ApiClient reader;
    reader.pid = 4321;
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"Pause\",\"minutes\":5}", reader)), std::string("forbidden"));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"Purge\",\"start\":1}", reader)), std::string("forbidden"));
    CHECK_EQ(f.pausedUntil, (int64_t)-1);
    CHECK(f.Call("{\"op\":\"Pause\",\"minutes\":5}").get("ok").asBool(false));   // WARP's own tray / CLI
    CHECK(f.pausedUntil > wt::NowUtc());
    CHECK(f.Call("{\"op\":\"Resume\"}").get("ok").asBool(false));
    CHECK_EQ(f.pausedUntil, (int64_t)0);
}

TEST(Api, PurgeRemovesItemsAndTheirSummaries)
{
    ApiFixture f;
    REQUIRE(f.open);
    const std::wstring doc = kDir + L"Private\\Diary.md";
    f.Open(doc);
    f.Open(kDir + L"Public.md");
    REQUIRE(f.Barrier());
    f.Summarize(doc, "A private diary entry about weekend plans.", "Plans for hiking. Plans for dinner.");
    REQUIRE(f.Barrier());
    std::string req;
    WarpJson::Writer w(req);
    w.BeginObject().KV("op", "Purge").KV("path_prefix", kDir + L"Private").EndObject();
    const WarpJson::Value v = f.Call(req);
    REQUIRE(v.get("ok").asBool(false));
    CHECK(v.get("rows_deleted").asInt64(0) > 0);
    CHECK(f.Call("{\"op\":\"SearchActivity\",\"query\":\"diary\"}").get("results").items().empty());
    std::string keyReq;
    WarpJson::Writer kw(keyReq);
    kw.BeginObject().KV("op", "GetSubjectSummaries").Key("keys").BeginArray().String(doc).EndArray().EndObject();
    CHECK(!f.Call(keyReq).get("results").items()[0].get("found").asBool(true));
    CHECK_EQ(ErrorCode(f.Call("{\"op\":\"Purge\"}")), std::string("invalid_request"));      // no criteria: refuse
}

TEST(Api, HealthOpsAnswerWithTheStoreClosed)
{
    ApiServer api;
    ApiServer::Deps d;
    d.productVersion = "x";
    api.Configure(d);
    const WarpJson::ParseResult ping = WarpJson::Parse(api.Handle("{\"op\":\"Ping\"}", ApiClient::InProcess()));
    REQUIRE(ping.ok);
    CHECK(!ping.value.get("store_open").asBool(true));
    const WarpJson::ParseResult q = WarpJson::Parse(api.Handle("{\"op\":\"QueryActivity\"}", ApiClient::InProcess()));
    REQUIRE(q.ok);
    CHECK_EQ(q.value.get("error").get("code").asString(), std::string("unavailable"));
}
