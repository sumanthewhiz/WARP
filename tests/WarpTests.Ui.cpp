// The window's content (UiViews): views built from API v3 responses, formatting, the status bar and the
// RTF shown in the RichEdit pane. Deterministic: a fixed clock (Thursday 17 December 2026, 10:00 UTC,
// shown at UTC+5:30) and invariant formats.
#include "WarpTests.h"

#include "Json.h"
#include "UiViews.h"

#include <richedit.h>

#include <algorithm>
#include <cstring>

namespace
{
    constexpr int64_t T = 1797501600000LL;           // 2026-12-17 10:00:00 UTC = 15:30 at UTC+5:30
    constexpr int64_t kMin = 60000, kHour = 3600000, kDay = 86400000;

    UiViews::Clock Clock() { return UiViews::Clock::Fixed(T, 330); }

    WarpJson::Value Json(const std::string& text)
    {
        const WarpJson::ParseResult pr = WarpJson::Parse(text);
        REQUIRE(pr.ok);
        return pr.value;
    }

    std::string U(const std::wstring& w) { return WarpJson::WideToUtf8(w); }
    std::string N(int64_t v) { return std::to_string(v); }

    bool Has(const UiViews::Document& d, const std::wstring& text) { return UiViews::PlainText(d).find(text) != std::wstring::npos; }

    // The style of the run that contains `text`.
    bool HasStyled(const UiViews::Document& d, const std::wstring& text, UiViews::Style style)
    {
        for (const UiViews::Paragraph& p : d.paragraphs)
            for (const UiViews::Run& r : p.runs)
                if (r.style == style && r.text.find(text) != std::wstring::npos) return true;
        return false;
    }

    std::wstring AppName(const std::string& exe)
    {
        if (exe == "WINWORD.EXE") return L"Microsoft Word";
        if (exe == "msedge.exe") return L"Microsoft Edge";
        return WarpJson::Utf8ToWide(exe);
    }

    std::string StatusJson(bool paused, bool limited)
    {
        return std::string("{\"api_version\":3,\"ok\":true,\"version\":\"7.0.0\",\"uptime_secs\":332,\"paused\":") + (paused ? "true" : "false") +
               ",\"paused_until\":" + N(T / 1000 + 3600) + ",\"elevated\":false,"
               "\"store\":{\"open\":true,\"schema_version\":6,\"db_bytes\":286720,\"wal_bytes\":819912,\"subjects\":22,\"summaries\":16,"
               "\"context_summaries\":1,\"write_errors\":0,\"raw_retention_days\":30,\"summary_retention_days\":395},"
               "\"summaries\":{\"enabled\":true,\"model\":\"qwen3.5-2b\",\"model_state\":\"running\",\"queued\":3,\"queued_fresh\":1,"
               "\"summarized\":4,\"catalog_hits\":7,\"fallbacks\":6,\"context_summaries\":1,\"failures\":0,"
               "\"workers\":{\"inference_pid\":1234,\"inference_integrity\":\"low\",\"inference_peak_commit_bytes\":3137703936}},"
               "\"cpu\":{\"limited\":" + (limited ? "true" : "false") + ",\"processor\":3,\"system_processors\":12,\"selection\":\"auto-efficient\"},"
               "\"capture\":{\"files\":{\"enabled\":true,\"etw_running\":false,\"usn_running\":false,\"recent_running\":true,\"mru_running\":true},"
               "\"launches\":{\"enabled\":true,\"etw_running\":false},"
               "\"web\":{\"enabled\":true,\"running\":true,\"uia_available\":true,\"pages\":13,\"page_texts\":2},\"focus_enabled\":true},"
               "\"presence\":{\"state\":\"active\"},\"log\":{\"warnings\":2,\"errors\":11}}";
    }
}

TEST(Ui, FormatsDurationsSizesCountsModelsAndVerbs)
{
    CHECK_EQ(U(UiViews::Duration(45)), std::string("45 s"));
    CHECK_EQ(U(UiViews::Duration(720)), std::string("12 min"));
    CHECK_EQ(U(UiViews::Duration(3900)), std::string("1 h 5 min"));
    CHECK_EQ(U(UiViews::Duration(7200)), std::string("2 h"));
    CHECK_EQ(U(UiViews::Duration(3 * 86400)), std::string("3 days"));
    CHECK_EQ(U(UiViews::Bytes(1106632)), std::string("1.1 MB"));
    CHECK_EQ(U(UiViews::Bytes(3137703936LL)), std::string("2.9 GB"));
    CHECK_EQ(U(UiViews::Bytes(1000)), std::string("1 KB"));
    CHECK_EQ(U(UiViews::Count(1, L"item", L"items")), std::string("1 item"));
    CHECK_EQ(U(UiViews::Count(3, L"item", L"items")), std::string("3 items"));
    CHECK_EQ(U(UiViews::ModelLabel("qwen3.5-2b")), std::string("Qwen3.5-2B"));
    CHECK_EQ(U(UiViews::ModelLabel("qwen3.5-0.8b")), std::string("Qwen3.5-0.8B"));
    // File actions arrive in upper case, the others in lower case.
    CHECK_EQ(U(UiViews::Verb("MODIFY")), std::string("edited"));
    CHECK_EQ(U(UiViews::Verb("OPEN")), std::string("opened"));
    CHECK_EQ(U(UiViews::Verb("visit")), std::string("visited"));
    CHECK_EQ(U(UiViews::WindowLabel(3600)), std::string("Last hour"));
    CHECK_EQ(U(UiViews::WindowLabel(5400)), std::string("Last 1 h 30 min"));
    CHECK_EQ(U(UiViews::KindLabel("web")), std::string("Web page"));
}

TEST(Ui, LabelsTimesAndDaysInLocalTimeRelativeToNow)
{
    const UiViews::Clock c = Clock();
    CHECK_EQ(U(UiViews::TimeLabel(T, c)), std::string("15:30"));
    CHECK_EQ(U(UiViews::DayLabel(T, c)), std::string("Today"));
    // 23:59 local yesterday and 00:01 local today straddle local midnight (18:30 UTC).
    const int64_t localMidnight = T - (15 * kHour + 30 * kMin);
    CHECK_EQ(U(UiViews::DayLabel(localMidnight - kMin, c)), std::string("Yesterday"));
    CHECK_EQ(U(UiViews::DayLabel(localMidnight + kMin, c)), std::string("Today"));
    CHECK_EQ(U(UiViews::DayLabel(T - 3 * kDay, c)), std::string("Monday, 14 December"));
    CHECK_EQ(U(UiViews::DayLabel(T - 400 * kDay, c)), std::string("Wednesday, 12 November 2025"));   // 57 weeks and a day earlier
    CHECK_EQ(U(UiViews::WhenLabel(T - kDay, c)), std::string("Yesterday, 15:30"));
    CHECK_EQ(U(UiViews::WhenLabel(T - 2 * kDay, c)), std::string("Tue 15 Dec, 15:30"));
}

TEST(Ui, ActivityGroupsEventsPerItemWithWhatWasDoneAndTheSummary)
{
    const std::string json = std::string("{\"api_version\":3,\"ok\":true,\"activities\":[") +
        "{\"type\":\"focus\",\"action\":\"focus\",\"start_ms\":" + N(T - 20 * kMin) + ",\"end_ms\":" + N(T - 8 * kMin) + ",\"active_secs\":720,"
        "\"app\":\"WINWORD.EXE\",\"subject\":{\"key\":\"c:\\\\docs\\\\plan.docx\",\"kind\":\"document\",\"display\":\"Plan.docx\",\"state\":\"ready\"},"
        "\"summary\":{\"brief\":\"Plan for the spring launch.\",\"detailed\":\"Lists three milestones.\",\"method\":\"model\"}},"
        "{\"type\":\"file\",\"action\":\"MODIFY\",\"start_ms\":" + N(T - 15 * kMin) + ",\"end_ms\":" + N(T - 15 * kMin) + ",\"app\":\"WINWORD.EXE\","
        "\"subject\":{\"key\":\"c:\\\\docs\\\\plan.docx\",\"kind\":\"document\",\"display\":\"Plan.docx\",\"state\":\"ready\"},"
        "\"summary\":{\"brief\":\"Plan for the spring launch.\",\"detailed\":\"Lists three milestones.\",\"method\":\"model\"}},"
        "{\"type\":\"browse\",\"action\":\"visit\",\"start_ms\":" + N(T - 30 * kMin) + ",\"end_ms\":" + N(T - 30 * kMin) + ",\"app\":\"msedge.exe\","
        "\"subject\":{\"key\":\"https://example.org/a\",\"kind\":\"web\",\"display\":\"Composting guide\",\"state\":\"pending\"},\"summary\":null},"
        "{\"type\":\"launch\",\"action\":\"launch\",\"start_ms\":" + N(T - 45 * kMin) + ",\"end_ms\":" + N(T - 45 * kMin) + ",\"app\":\"notepad.exe\","
        "\"subject\":{\"key\":\"c:\\\\windows\\\\notepad.exe\",\"kind\":\"app\",\"display\":\"Notepad\",\"state\":\"ready\"},"
        "\"summary\":{\"brief\":\"A simple text editor.\",\"method\":\"catalog\"}},"
        "{\"type\":\"file\",\"action\":\"OPEN\",\"start_ms\":" + N(T - 20 * kHour) + ",\"end_ms\":" + N(T - 20 * kHour) + ",\"app\":\"notepad.exe\","
        "\"subject\":{\"key\":\"c:\\\\docs\\\\old.txt\",\"kind\":\"document\",\"display\":\"old.txt\",\"state\":\"ready\"},"
        "\"summary\":{\"brief\":\"Old notes.\",\"method\":\"metadata\"}}"
        "],\"next_cursor\":null}";
    const WarpJson::Value v = Json(json);
    const UiViews::Document d = UiViews::Activity(v, 86400, false, Clock(), AppName);
    const std::wstring text = UiViews::PlainText(d);
    CHECK(Has(d, L"Last 24 hours  \x00B7  4 items from 5 events"));
    // Consecutive events of one item are one entry: what was done, for how long, in which app.
    CHECK(Has(d, L"15:22"));
    CHECK(Has(d, L"Plan.docx  \x00B7  edited, used 12 min in Microsoft Word"));
    CHECK(Has(d, L"Composting guide  \x00B7  visited in Microsoft Edge"));
    CHECK(Has(d, L"Notepad  \x00B7  launched"));
    CHECK(Has(d, L"old.txt  \x00B7  opened"));
    CHECK(HasStyled(d, L"Summary pending", UiViews::Style::Note));
    CHECK(HasStyled(d, L"From the name and type only", UiViews::Style::Note));
    CHECK(!Has(d, L"catalog"));                                  // catalog summaries are the designed path: no note
    CHECK(HasStyled(d, L"Today", UiViews::Style::Day));
    CHECK(HasStyled(d, L"Yesterday", UiViews::Style::Day));
    CHECK(text.find(L"Today") < text.find(L"Yesterday"));
    CHECK(!Has(d, L"Lists three milestones."));                   // details off
    CHECK(!Has(d, L"Choose a shorter period"));
    CHECK(Has(UiViews::Activity(v, 86400, true, Clock(), AppName), L"Lists three milestones."));
    // Without an app-name resolver the executable is shown.
    CHECK(Has(UiViews::Activity(v, 86400, false, Clock()), L"in WINWORD.EXE"));
    // Nothing recorded: a friendly empty state.
    const UiViews::Document empty = UiViews::Activity(Json("{\"ok\":true,\"activities\":[],\"next_cursor\":null}"), 3600, false, Clock());
    CHECK(HasStyled(empty, L"Nothing recorded in the last hour", UiViews::Style::EmptyTitle));
    CHECK(Has(empty, L"Choose a longer period to see earlier activity."));
    CHECK(!Has(UiViews::Activity(Json("{\"ok\":true,\"activities\":[]}"), 30 * 86400, false, Clock()), L"Choose a longer period"));
    // More rows than one page: the view says so.
    CHECK(Has(UiViews::Activity(Json("{\"ok\":true,\"activities\":[{\"action\":\"OPEN\",\"end_ms\":" + N(T) +
                                     ",\"subject\":{\"key\":\"k\",\"kind\":\"document\",\"display\":\"a.txt\"}}],\"next_cursor\":\"x\"}"),
                                3600, false, Clock()),
              L"Showing the most recent 1 event. Choose a shorter period to see the rest."));
}

TEST(Ui, OverviewShowsTheBriefTheDetailAndTheItemsItIsBasedOn)
{
    const std::string json = std::string("{\"ok\":true,\"context\":{\"status\":\"ready\",\"method\":\"model\",\"model\":\"qwen3.5-2b\",\"generated_ms\":") +
        N(T + 5 * kMin) + ",\"item_count\":3,\"pending_items\":0,\"brief\":\"Planned the spring launch.\",\"detailed\":\"Worked on the plan.\","
        "\"items\":[{\"kind\":\"document\",\"display\":\"Plan.docx\",\"active_secs\":720,\"opens\":1,\"edits\":2,\"summary_status\":\"ready\","
        "\"brief\":\"Plan for the spring launch.\"},{\"kind\":\"web\",\"display\":\"Composting guide\",\"visits\":1,\"summary_status\":\"pending\"}]}}";
    const UiViews::Document d = UiViews::Overview(Json(json), 3600, Clock());
    CHECK(HasStyled(d, L"Last hour", UiViews::Style::Title));
    CHECK(Has(d, L"Written by Qwen3.5-2B at 15:35  \x00B7  3 items"));
    CHECK(HasStyled(d, L"Planned the spring launch.", UiViews::Style::Lead));
    CHECK(HasStyled(d, L"Worked on the plan.", UiViews::Style::Body));
    CHECK(HasStyled(d, L"Based on 2 items", UiViews::Style::Section));
    CHECK(Has(d, L"Plan.docx  \x00B7  12 min, opened, edited 2 times"));
    CHECK(Has(d, L"Composting guide  \x00B7  visited"));
    CHECK(HasStyled(d, L"Summary pending", UiViews::Style::Note));
    CHECK(!d.pending);

    // Still being written: the deterministic preview, a note, and the window asks again.
    std::string pending = json;
    pending.replace(pending.find("\"ready\""), 7, "\"pending\"");
    pending.replace(pending.find("\"model\",\"model\""), 7, "\"extractive\"");
    const UiViews::Document p = UiViews::Overview(Json(pending), 3600, Clock());
    CHECK(p.pending);
    CHECK(Has(p, L"Assembled from the item summaries"));
    CHECK(HasStyled(p, L"The model is writing this overview. Until it is ready, this one is assembled from the item summaries.",
                    UiViews::Style::Note));
    // An overview written a little earlier stands in while a newer one is written: no "still writing", and the window
    // waits once for the newer one.
    std::string stale = json;
    stale.replace(stale.find("\"pending_items\":0"), 17, "\"pending_items\":0,\"stale\":true,\"updating\":true");
    const UiViews::Document st = UiViews::Overview(Json(stale), 3600, Clock());
    CHECK(st.pending);
    CHECK(Has(st, L"Written by Qwen3.5-2B at 15:35"));
    CHECK(HasStyled(st, L"Updating with your latest activity; the newer overview appears here when it is ready.", UiViews::Style::Note));
    CHECK(!Has(st, L"The model is writing this overview"));
    std::string settled = json;
    settled.replace(settled.find("\"pending_items\":0"), 17, "\"pending_items\":0,\"stale\":true,\"updating\":false");
    const UiViews::Document sd = UiViews::Overview(Json(settled), 3600, Clock());
    CHECK(!sd.pending);
    CHECK(HasStyled(sd, L"Your latest activity is included at the next update.", UiViews::Style::Note));
    CHECK(Has(p, L"In detail"));
    // A preview whose detail repeats the brief says it once.
    std::string same = pending;
    same.replace(same.find("Worked on the plan."), 19, "Planned the spring launch.");
    const UiViews::Document once = UiViews::Overview(Json(same), 3600, Clock());
    CHECK(!Has(once, L"In detail"));
    CHECK(HasStyled(once, L"Planned the spring launch.", UiViews::Style::Lead));
    // Half from the model (the other half assembled) says so; one item still waiting reads naturally.
    std::string mixed = json;
    mixed.replace(mixed.find("\"model\",\"model\""), 7, "\"mixed\"");
    mixed.replace(mixed.find("\"pending_items\":0"), 17, "\"pending_items\":1");
    const UiViews::Document part = UiViews::Overview(Json(mixed), 3600, Clock());
    CHECK(Has(part, L"Partly written by Qwen3.5-2B at 15:35"));
    CHECK(HasStyled(part, L"1 item is still being summarized; the overview improves when it is done.", UiViews::Style::Note));

    CHECK(HasStyled(UiViews::Overview(Json("{\"ok\":true,\"context\":{\"status\":\"empty\"}}"), 900, Clock()),
                    L"Nothing recorded in the last 15 minutes", UiViews::Style::EmptyTitle));
    CHECK(HasStyled(UiViews::Overview(Json("{\"ok\":true,\"context\":{\"status\":\"paused\"}}"), 3600, Clock()),
                    L"Recording is paused", UiViews::Style::EmptyTitle));
    CHECK(HasStyled(UiViews::Overview(Json("{\"ok\":true,\"context\":{\"status\":\"unavailable\"}}"), 3600, Clock()),
                    L"Overviews are not available", UiViews::Style::EmptyTitle));
}

TEST(Ui, SummariesAndSearchListTheirItems)
{
    const UiViews::Document s = UiViews::Summaries(Json(std::string("{\"ok\":true,\"summaries\":[{\"kind\":\"hourly\",\"start_ms\":") + N(T - kHour) +
                                                        ",\"end_ms\":" + N(T) + ",\"item_count\":6,\"method\":\"model\",\"brief\":\"Planned the launch.\","
                                                        "\"detailed\":\"Planned the launch in detail.\"}]}"),
                                                   86400, false, Clock());
    CHECK(Has(s, L"14:30 \x2013 15:30  \x00B7  Hourly digest, 6 items"));
    CHECK(Has(s, L"Planned the launch."));
    CHECK(!Has(s, L"in detail"));
    CHECK(HasStyled(UiViews::Summaries(Json("{\"ok\":true,\"summaries\":[]}"), 86400, false, Clock()), L"No summaries yet",
                    UiViews::Style::EmptyTitle));

    const std::string found = std::string("{\"ok\":true,\"results\":[{\"subject\":{\"kind\":\"document\",\"display\":\"Budget.xlsx\","
                                          "\"locator\":\"C:\\\\Docs\\\\Budget.xlsx\",\"last_seen_ms\":") + N(T - kDay) +
                              "},\"summary\":{\"brief\":\"Q3 budget by channel.\",\"method\":\"extractive\"}}]}";
    const UiViews::Document r = UiViews::Search(Json(found), L"budget", false, Clock());
    CHECK(HasStyled(r, L"Results for \x201C" L"budget\x201D", UiViews::Style::Title));
    CHECK(Has(r, L"Budget.xlsx  \x00B7  Document, last used yesterday, 15:30"));
    CHECK(HasStyled(r, L"C:\\Docs\\Budget.xlsx", UiViews::Style::Secondary));
    CHECK(HasStyled(r, L"An excerpt: the model was not available", UiViews::Style::Note));
    CHECK(HasStyled(UiViews::Search(Json("{\"ok\":true,\"results\":[]}"), L"budget", false, Clock()), L"No matches for \x201C" L"budget\x201D",
                    UiViews::Style::EmptyTitle));
}

TEST(Ui, StatusExplainsEachPartInPlainLanguageWithItsState)
{
    const UiViews::Document d = UiViews::Status(Json(StatusJson(false, true)), Clock());
    CHECK(Has(d, L"WARP 7.0.0  \x00B7  running for 5 min"));
    CHECK(HasStyled(d, L"Recording", UiViews::Style::Good));
    // Not elevated: the kernel sources are missing and the view says why.
    CHECK(HasStyled(d, L"From Recent items, Office recent files; file system events need WARP's sign-in task", UiViews::Style::Warning));
    CHECK(HasStyled(d, L"Windows in use; launch events need WARP's sign-in task", UiViews::Style::Warning));
    CHECK(HasStyled(d, L"13 pages recorded, 2 pages read for summaries", UiViews::Style::Good));
    CHECK(HasStyled(d, L"Qwen3.5-2B, writing a summary", UiViews::Style::Good));
    CHECK(Has(d, L"3 items (1 new)"));
    CHECK(Has(d, L"4 by the model, 7 from the app catalog, 6 from names or excerpts since WARP started"));
    CHECK(Has(d, L"Running at low integrity, peak memory 2.9 GB"));
    CHECK(HasStyled(d, L"core 3 of 12, the most efficient core", UiViews::Style::Good));
    CHECK(Has(d, L"22 items, 16 summaries, 1 overview"));
    CHECK(Has(d, L"1.1 MB; activity kept 30 days, summaries 395 days"));
    CHECK(Has(d, L"2 warnings, 11 errors since WARP started"));
    // The engine's current job is said in words.
    std::string working = StatusJson(false, true);
    working.insert(working.find("\"queued\":3"), "\"current_job\":\"document: Garden plan.md\",");
    CHECK(Has(UiViews::Status(Json(working), Clock()), L"Working on\tGarden plan.md (document)"));
    working.replace(working.find("document: Garden plan.md"), 24, "context: all");
    CHECK(Has(UiViews::Status(Json(working), Clock()), L"Working on\tAn overview of your activity"));
    const UiViews::Document paused = UiViews::Status(Json(StatusJson(true, false)), Clock());
    CHECK(HasStyled(paused, L"Paused until Today, 16:30", UiViews::Style::Warning));
    CHECK(HasStyled(paused, L"The one-core limit could not be applied", UiViews::Style::Problem));
}

TEST(Ui, StatusReportsWindowReadingReuseWithholdingAndCoreMoves)
{
    std::string json = StatusJson(false, true);
    json.insert(json.find("\"focus_enabled\":true"), "\"app_content\":{\"enabled\":true,\"running\":true,\"dwell_seconds\":15,\"reads\":4},");
    json.insert(json.find("\"queued\":3"), "\"reused\":9,");
    json.insert(json.find("\"write_errors\":0"), "\"withheld\":2,");
    json.replace(json.find("\"selection\":\"auto-efficient\"}"), 29,
                 "\"selection\":\"auto-efficient\",\"balancing\":true,\"moves\":2,\"last_move_ms\":" + N(T - 10 * kMin) + "}");
    const UiViews::Document d = UiViews::Status(Json(json), Clock());
    CHECK(HasStyled(d, L"Read after 15 s on a window; 4 windows read for summaries", UiViews::Style::Good));
    CHECK(Has(d, L"9 summaries of unchanged items used again without the model"));
    CHECK(Has(d, L"2 protected documents are never recorded"));
    CHECK(Has(d, L"Moved 2 times off a core other programs kept busy; last at 15:20"));
    json.replace(json.find("\"moves\":2"), 9, "\"moves\":0");
    CHECK(Has(UiViews::Status(Json(json), Clock()), L"Moves to an idle core when other programs keep this one busy"));
    json.replace(json.find("\"enabled\":true,\"running\":true,\"dwell_seconds\""), 15, "\"enabled\":false,");
    CHECK(Has(UiViews::Status(Json(json), Clock()), L"Summarized from their titles only"));
    // Nothing reused or withheld yet: no rows for them.
    const UiViews::Document plain = UiViews::Status(Json(StatusJson(false, true)), Clock());
    CHECK(!Has(plain, L"used again without the model"));
    CHECK(!Has(plain, L"never recorded"));
    CHECK(!Has(plain, L"App windows"));
}

TEST(Ui, AnAppWindowShowsWhatItShowedAndHowItWasSummarized)
{
    const std::string json = std::string("{\"ok\":true,\"activities\":[{\"type\":\"focus\",\"action\":\"focus\",\"start_ms\":") + N(T - 20 * kMin) +
        ",\"end_ms\":" + N(T - 5 * kMin) + ",\"active_secs\":600,\"app\":\"ms-teams.exe\",\"subject\":{\"key\":\"app:teams#chat | alice smith\","
        "\"kind\":\"app\",\"display\":\"Chat with Alice Smith \\u2014 Microsoft Teams\",\"context\":\"Chat with Alice Smith\",\"state\":\"ready\"},"
        "\"summary\":{\"brief\":\"Chat with Alice Smith in Microsoft Teams\",\"method\":\"title\"}}],\"next_cursor\":null}";
    const UiViews::Document d = UiViews::Activity(Json(json), 3600, false, Clock());
    CHECK(Has(d, L"Chat with Alice Smith \x2014 Microsoft Teams"));
    CHECK(HasStyled(d, L"From the window title", UiViews::Style::Note));
}

TEST(Ui, StatusBarSummarizesRecordingSummariesAndTheProcessor)
{
    UiViews::StatusBar b = UiViews::StatusBarFrom(Json(StatusJson(false, true)), Clock());
    CHECK(b.state == UiViews::StatusBar::State::Recording);
    CHECK(!b.paused);
    CHECK_EQ(U(b.recording), std::string("Recording"));
    CHECK_EQ(U(b.summaries), std::string("Qwen3.5-2B: summarizing, 3 waiting"));
    CHECK_EQ(U(b.processor), std::string("Core 3 (efficiency)"));
    CHECK(b.problem.empty());
    b = UiViews::StatusBarFrom(Json(StatusJson(true, true)), Clock());
    CHECK(b.state == UiViews::StatusBar::State::Paused);
    CHECK(b.paused);
    CHECK_EQ(U(b.recording), std::string("Paused until 16:30"));
    b = UiViews::StatusBarFrom(Json(StatusJson(false, false)), Clock());
    CHECK(b.state == UiViews::StatusBar::State::Problem);
    CHECK_EQ(U(b.problem), std::string("The one-core limit could not be applied"));
    b = UiViews::StatusBarFrom(Json("{\"ok\":false}"), Clock());
    CHECK(b.state == UiViews::StatusBar::State::Starting);
}

TEST(Ui, RtfEscapesTextAndARichEditShowsExactlyTheDocument)
{
    UiViews::Document d;
    d.paragraphs.push_back({ UiViews::Layout::Block, 0, { { UiViews::Style::Title, L"Plan {draft} \\ v2" } } });
    d.paragraphs.push_back({ UiViews::Layout::Row, 10, { { UiViews::Style::Time, L"15:22" }, { UiViews::Style::Glyph, L"\t\xE8A5" },
                                                         { UiViews::Style::Name, L"\tCaf\x00E9 \x201Cnotes\x201D \xD83D\xDE00" } } });
    d.paragraphs.push_back({ UiViews::Layout::KeyValue, 4, { { UiViews::Style::Label, L"State" }, { UiViews::Style::Good, L"\tRecording" } } });
    UiViews::Palette palette{ RGB(1, 2, 3), RGB(4, 5, 6), RGB(7, 8, 9), RGB(0, 95, 184), RGB(15, 123, 15), RGB(157, 93, 0), RGB(196, 43, 28) };
    const std::string rtf = UiViews::ToRtf(d, palette, UiViews::Fonts());
    CHECK(rtf.find("Plan \\{draft\\} \\\\ v2") != std::string::npos);
    CHECK(rtf.find("Caf\\u233?") != std::string::npos);
    CHECK(rtf.find("\\u-10179?\\u-8704?") != std::string::npos);          // a surrogate pair stays two UTF-16 units
    CHECK(rtf.find("\\red0\\green95\\blue184;") != std::string::npos);
    CHECK(rtf.find("\\fi-1510\\li1510\\tx1150\\tx1510") != std::string::npos);
    CHECK(rtf.find("\\fi-2500\\li2500\\tx2500") != std::string::npos);

    // The real control parses it to exactly the document's text.
    HMODULE lib = LoadLibraryW(L"Msftedit.dll");
    REQUIRE(lib != nullptr);
    HWND edit = CreateWindowExW(0, MSFTEDIT_CLASS, L"", ES_MULTILINE | ES_READONLY, 0, 0, 400, 300, HWND_MESSAGE, nullptr, nullptr, nullptr);
    REQUIRE(edit != nullptr);
    struct Src { const std::string* s; size_t pos; } src{ &rtf, 0 };
    EDITSTREAM es{ (DWORD_PTR)&src, 0, [](DWORD_PTR cookie, LPBYTE buf, LONG cb, LONG* got) -> DWORD
    {
        auto* s = reinterpret_cast<Src*>(cookie);
        const size_t n = (std::min)((size_t)cb, s->s->size() - s->pos);
        memcpy(buf, s->s->data() + s->pos, n);
        s->pos += n;
        *got = (LONG)n;
        return 0;
    } };
    SendMessageW(edit, EM_STREAMIN, SF_RTF, (LPARAM)&es);
    CHECK_EQ(es.dwError, (DWORD)0);
    wchar_t buf[512] = {};
    GETTEXTEX gt{ sizeof(buf) - sizeof(wchar_t), GT_DEFAULT, 1200, nullptr, nullptr };
    SendMessageW(edit, EM_GETTEXTEX, (WPARAM)&gt, (LPARAM)buf);
    std::wstring shown = buf;
    for (wchar_t& ch : shown) if (ch == L'\r') ch = L'\n';
    while (!shown.empty() && shown.back() == L'\n') shown.pop_back();
    CHECK_EQ(U(shown), U(UiViews::PlainText(d)));
    DestroyWindow(edit);
}

TEST(Ui, RawResponsesAreIndentedWithLocalTimes)
{
    const UiViews::Document d = UiViews::RawJson("{\"ok\":true,\"generated_ms\":" + N(T) + ",\"items\":[],\"note\":\"a, b: {c}\"}", Clock());
    const std::wstring text = UiViews::PlainText(d);
    CHECK_EQ(U(text), std::string("{\n  \"ok\": true,\n  \"generated_ms\": 1797501600000,  // 2026-12-17 15:30:00\n  \"items\": [],\n"
                                  "  \"note\": \"a, b: {c}\"\n}"));
    for (const UiViews::Paragraph& p : d.paragraphs) CHECK(p.layout == UiViews::Layout::Code);
    const UiViews::Document err = UiViews::ApiError(Json("{\"ok\":false,\"error\":{\"code\":\"forbidden\",\"message\":\"Not allowed.\"}}"));
    CHECK(HasStyled(err, L"WARP could not answer this request", UiViews::Style::EmptyTitle));
    CHECK(Has(err, L"Not allowed. (forbidden)"));
}
