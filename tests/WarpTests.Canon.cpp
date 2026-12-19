// Identity / privacy canonicalizers (gap analysis RANK-4, WEB-2/3, FILE-1/2/3, APP-5, PRIV-3):
// URL canonicalization and document identities, entity keys shared by C++ and SQL, window-title
// grammars, and FileCapture's pure path rules.
#include "WarpTests.h"

#include "AddressBarReader.h"
#include "AppCatalog.h"
#include "AppContentCapture.h"
#include "AppContext.h"
#include "DocResolver.h"
#include "EntityKey.h"
#include "FileCapture.h"
#include "FocusTracker.h"
#include "PrintMonitor.h"
#include "UrlCanonicalizer.h"
#include "WebCapture.h"
#include "sqlite3.h"

#include <shlobj.h>
#include <atomic>
#include <thread>

namespace
{
    std::wstring KnownFolder(REFKNOWNFOLDERID id)
    {
        PWSTR p = nullptr;
        std::wstring out;
        if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p)) && p) out = p;
        if (p) CoTaskMemFree(p);
        return out;
    }

    bool Has(const std::wstring& s, const wchar_t* part) { return s.find(part) != std::wstring::npos; }

    AppContext::Info Ctx(const std::wstring& title, const wchar_t* app, const wchar_t* exe, const wchar_t* category)
    {
        AppContext::AppNames n;
        n.name = app;
        n.exeName = exe;
        n.category = category;
        return AppContext::FromTitle(title, n);
    }

    // A real top-level window - a label, a list, an edit box and a password box - pumped by its own thread, as
    // another application's window would be.
    struct ContentWindow
    {
        HWND hwnd = nullptr;
        DWORD threadId = 0;
        std::thread thread;
        ContentWindow()
        {
            HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            thread = std::thread([this, ready]
            {
                threadId = GetCurrentThreadId();
                const HINSTANCE inst = GetModuleHandleW(nullptr);
                WNDCLASSW wc{};
                wc.lpfnWndProc = DefWindowProcW;
                wc.hInstance = inst;
                wc.lpszClassName = L"WarpTestContentWindow";
                RegisterClassW(&wc);
                hwnd = CreateWindowExW(0, wc.lpszClassName, L"Planning - Contoso Notes", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                       40, 40, 640, 360, nullptr, nullptr, inst, nullptr);
                CreateWindowExW(0, L"STATIC", L"Quarterly planning notes for the Contoso launch", WS_CHILD | WS_VISIBLE,
                                10, 10, 600, 24, hwnd, nullptr, inst, nullptr);
                HWND list = CreateWindowExW(0, L"LISTBOX", nullptr, WS_CHILD | WS_VISIBLE | WS_BORDER, 10, 40, 600, 120, hwnd, nullptr, inst, nullptr);
                SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)L"Agenda item one: review the marketing budget");
                SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)L"Agenda item two: confirm the launch date with Priya");
                CreateWindowExW(0, L"EDIT", L"typed-draft-text-7781", WS_CHILD | WS_VISIBLE | WS_BORDER, 10, 170, 600, 24,
                                hwnd, nullptr, inst, nullptr);
                CreateWindowExW(0, L"EDIT", L"hunter2-password-5521", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_PASSWORD, 10, 200, 600, 24,
                                hwnd, nullptr, inst, nullptr);
                SetEvent(ready);
                MSG m;
                while (GetMessageW(&m, nullptr, 0, 0) > 0)
                {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
                DestroyWindow(hwnd);
                UnregisterClassW(wc.lpszClassName, inst);
            });
            WaitForSingleObject(ready, 10000);
            CloseHandle(ready);
        }
        ~ContentWindow()
        {
            if (threadId) PostThreadMessageW(threadId, WM_QUIT, 0, 0);
            if (thread.joinable()) thread.join();
        }
    };

    // Reads a window's text the way AppContentCapture's thread does (its own MTA and reader).
    AddressBarReader::Status ReadWindow(HWND hwnd, size_t maxChars, std::wstring& text, std::string& detail)
    {
        AddressBarReader::Status status = AddressBarReader::Status::Failed;
        std::thread([&]
        {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            {
                AddressBarReader reader;
                if (reader.Init(500)) status = reader.ReadWindowText(hwnd, maxChars, nullptr, text, &detail);
                else status = AddressBarReader::Status::Unavailable;
            }
            CoUninitialize();
        }).join();
        return status;
    }
}

// ---------------------------------------------------------------- UrlCanon
TEST(UrlCanon, StripsCredentialsFragmentAndTrackingQuery)
{
    // Built from pieces: tools and secret scanners redact a literal "scheme://user:pass@host" URL.
    const std::wstring userInfo = std::wstring(L"bob") + L":" + L"secret" + L"@";
    UrlCanon::Result r = UrlCanon::Canonicalize(std::wstring(L"https:") + L"//" + userInfo + L"Example.COM/a/b?utm_source=mail&q=1#frag");
    CHECK(!r.excluded);
    CHECK_EQ(r.host, std::wstring(L"example.com"));
    CHECK_EQ(r.scheme, std::wstring(L"https"));
    CHECK(r.hadQuery);
    CHECK(!Has(r.canonical, L"bob"));
    CHECK(!Has(r.canonical, L"secret"));
    CHECK(!Has(r.canonical, L"#"));
    CHECK(!Has(r.canonical, L"utm_source"));
    CHECK(Has(r.canonical, L"example.com/a/b"));
}

TEST(UrlCanon, RecognizesDocumentIdentities)
{
    UrlCanon::Result yt = UrlCanon::Canonicalize(L"https://www.youtube.com/watch?v=dQw4w9WgXcQ&t=42s");
    CHECK_EQ(yt.docKind, std::wstring(L"youtube"));
    CHECK_EQ(yt.docId, std::wstring(L"yt:dQw4w9WgXcQ"));
    CHECK_EQ(yt.canonical, std::wstring(L"https://www.youtube.com/watch?v=dQw4w9WgXcQ"));

    UrlCanon::Result gd = UrlCanon::Canonicalize(
        L"https://docs.google.com/document/d/1AbCdEfGhIjKlMnOpQrStUvWxYz0123456789/edit#heading=h.1");
    CHECK_EQ(gd.docKind, std::wstring(L"google-docs"));
    CHECK_EQ(gd.docId, std::wstring(L"gdoc:1AbCdEfGhIjKlMnOpQrStUvWxYz0123456789"));

    UrlCanon::Result pr = UrlCanon::Canonicalize(L"https://github.com/Microsoft/WARP/pull/42/files");
    CHECK_EQ(pr.docKind, std::wstring(L"github-pr"));
    CHECK_EQ(pr.docId, std::wstring(L"gh:microsoft/warp#pr42"));

    // Same document through different URLs => same identity.
    UrlCanon::Result yt2 = UrlCanon::Canonicalize(L"https://youtu.be/dQw4w9WgXcQ?si=abc");
    CHECK_EQ(yt2.docId, yt.docId);
}

TEST(UrlCanon, ExcludesSignInAndUserListedDomains)
{
    UrlCanon::Result a = UrlCanon::Canonicalize(L"https://login.microsoftonline.com/common/oauth2/authorize?client_id=x&code=secret");
    CHECK(a.excluded);
    CHECK(a.canonical.empty());
    UrlCanon::Result b = UrlCanon::Canonicalize(L"https://wiki.contoso.com/page", { L"contoso.com" });
    CHECK(b.excluded);
    UrlCanon::Result c = UrlCanon::Canonicalize(L"https://notcontoso.com/page", { L"contoso.com" });
    CHECK(!c.excluded);
}

TEST(UrlCanon, NeverKeepsSensitiveQueryKeys)
{
    UrlCanon::Result r = UrlCanon::Canonicalize(L"https://example.com/cb?access_token=abc123&state=xyz789&page=2",
                                                {}, { L"access_token", L"state", L"page" });
    CHECK(!Has(r.canonical, L"abc123"));
    CHECK(!Has(r.canonical, L"xyz789"));
    CHECK(Has(r.canonical, L"page=2"));
}

TEST(UrlCanon, RedactsTokenLikePathSegments)
{
    UrlCanon::Result r = UrlCanon::Canonicalize(L"https://example.com/reset/8f14e45fceea167a5a36dedd4bea2543c9d1f0b7a1e2");
    CHECK(!Has(r.canonical, L"8f14e45f"));
    CHECK(Has(r.canonical, L":token"));
}

TEST(UrlCanon, ClassifiesInternalAndNonUrls)
{
    CHECK(UrlCanon::Canonicalize(L"about:blank").isInternal);
    CHECK(UrlCanon::Canonicalize(L"edge://settings/privacy").isInternal);
    CHECK(UrlCanon::Canonicalize(L"how to bake bread").canonical.empty());
    CHECK(!UrlCanon::LooksLikeUrl(L"how to bake bread"));
    CHECK(UrlCanon::LooksLikeUrl(L"example.com/a"));
    CHECK(UrlCanon::LooksLikeUrl(L"https://example.com"));
    CHECK_EQ(UrlCanon::HostOf(L"https://User@Sub.Example.com:8443/x"), std::wstring(L"sub.example.com"));
    CHECK_EQ(UrlCanon::PercentDecode(L"a%20b%C3%A9"), std::wstring(L"a b\x00E9"));
}

// ---------------------------------------------------------------- EntityKey
TEST(EntityKey, CanonicalizesWindowsPaths)
{
    CHECK_EQ(EntityKey::CanonicalPath(L"\\\\?\\C:\\a\\.\\b\\..\\c.txt"), std::wstring(L"C:\\a\\c.txt"));
    CHECK_EQ(EntityKey::CanonicalPath(L"C:/a//b/"), std::wstring(L"C:\\a\\b"));
    CHECK_EQ(EntityKey::CanonicalPath(L"\\\\?\\UNC\\srv\\share\\x\\y.docx"), std::wstring(L"\\\\srv\\share\\x\\y.docx"));
    CHECK_EQ(EntityKey::CanonicalPath(L"C:\\a\\b.pdf:Zone.Identifier"), std::wstring(L"C:\\a\\b.pdf"));
    CHECK_EQ(EntityKey::CanonicalPath(L"C:\\"), std::wstring(L"C:\\"));
    CHECK_EQ(EntityKey::CanonicalPath(L"C:\\a\\..\\.."), std::wstring(L"C:\\"));
    CHECK_EQ(EntityKey::CanonicalPath(L"\\\\srv\\share\\..\\x"), std::wstring(L"\\\\srv\\share\\x"));
}

TEST(EntityKey, KeysAreCaseFoldedUtf8)
{
    CHECK_EQ(EntityKey::FileKey(L"C:\\Users\\X\\Doc.TXT"), std::string("c:\\users\\x\\doc.txt"));
    CHECK_EQ(EntityKey::FileKey(L"c:\\A\\b.txt"), EntityKey::FileKey(L"\\\\?\\C:\\a\\B.TXT"));
    CHECK_EQ(EntityKey::Key(std::wstring(L"\x00C4") + L"BC"), std::string("\xC3\xA4") + "bc");
    CHECK_EQ(EntityKey::AppKey(L"Microsoft.WindowsNotepad_8wekyb3d8bbwe!App"),
             std::string("aumid:microsoft.windowsnotepad_8wekyb3d8bbwe!app"));
    CHECK_EQ(EntityKey::AppKey(L"C:\\Windows\\Notepad.exe"), std::string("c:\\windows\\notepad.exe"));
    CHECK_EQ(EntityKey::BaseName(L"C:\\a\\Report.docx"), std::wstring(L"Report.docx"));
    CHECK_EQ(EntityKey::FromUtf8(EntityKey::ToUtf8(L"\x00E9t\x00E9")), std::wstring(L"\x00E9t\x00E9"));
}

TEST(EntityKey, SqlFunctionsAgreeWithCpp)
{
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open(":memory:", &db) == SQLITE_OK);
    EntityKey::RegisterSqliteFunctions(db);
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(db, "SELECT warp_file_key(?1), warp_key(?1), warp_key(NULL);", -1, &st, nullptr) == SQLITE_OK);
    const std::string in = "C:\\Data\\..\\Docs\\R\xC3\x89SUM\xC3\x89.DOCX";
    sqlite3_bind_text(st, 1, in.c_str(), -1, SQLITE_TRANSIENT);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW);
    const char* fk = (const char*)sqlite3_column_text(st, 0);
    const char* k = (const char*)sqlite3_column_text(st, 1);
    CHECK_EQ(std::string(fk ? fk : ""), EntityKey::FileKey(EntityKey::FromUtf8(in)));
    CHECK_EQ(std::string(k ? k : ""), EntityKey::Key(EntityKey::FromUtf8(in)));
    CHECK(sqlite3_column_type(st, 2) == SQLITE_NULL);
    CHECK_EQ(std::string(fk ? fk : ""), std::string("c:\\docs\\r\xC3\xA9sum\xC3\xA9.docx"));
    sqlite3_finalize(st);
    sqlite3_close(db);
}

TEST(EntityKey, ApiKeysRoundTrip)
{
    // Whatever WARP hands out as a key must normalize to itself (API GetSubjectSummaries/Purge).
    const std::string app = EntityKey::AppKey(L"Microsoft.WindowsNotepad_8wekyb3d8bbwe!App");
    CHECK_EQ(EntityKey::NormalizeKey(L"Microsoft.WindowsNotepad_8wekyb3d8bbwe!App"), app);
    CHECK_EQ(EntityKey::NormalizeKey(EntityKey::FromUtf8(app)), app);
    const std::string yt = EntityKey::NormalizeKey(L"https://www.youtube.com/watch?v=dQw4w9WgXcQ");
    CHECK_EQ(yt, std::string("yt:dQw4w9WgXcQ"));
    CHECK_EQ(EntityKey::NormalizeKey(EntityKey::FromUtf8(yt)), yt);
    const std::string pr = EntityKey::NormalizeKey(L"https://github.com/Microsoft/WARP/pull/42");
    CHECK_EQ(EntityKey::NormalizeKey(EntityKey::FromUtf8(pr)), pr);
    CHECK_EQ(EntityKey::NormalizeKey(L"C:\\Data\\..\\Docs\\X.TXT"), std::string("c:\\docs\\x.txt"));
    CHECK_EQ(EntityKey::NormalizeKey(L"\\\\srv\\share\\Plan.docx"), std::string("\\\\srv\\share\\plan.docx"));
    CHECK(EntityKey::NormalizeKey(L"https://login.microsoftonline.com/common/oauth2/authorize").empty());
    CHECK(EntityKey::NormalizeKey(L"").empty());
}

// ---------------------------------------------------------------- DocResolver
TEST(DocResolver, NormalizesTitles)
{
    CHECK_EQ(DocResolver::NormalizeTitle(L"(3) Inbox - Outlook"), std::wstring(L"Inbox - Outlook"));
    CHECK_EQ(DocResolver::NormalizeTitle(L"*notes.txt - Notepad"), std::wstring(L"notes.txt - Notepad"));
    CHECK_EQ(DocResolver::NormalizeTitle(L"\x25CF auth.cpp - repo - Visual Studio Code"),
             std::wstring(L"auth.cpp - repo - Visual Studio Code"));
    CHECK_EQ(DocResolver::NormalizeTitle(L"Report *  -   Word\x200B"), std::wstring(L"Report - Word"));
    CHECK_EQ(DocResolver::NormalizeTitle(L"[99+] Chat \x202E" L"x"), std::wstring(L"Chat x"));
}

TEST(DocResolver, ExtractsDocumentNamesPerAppGrammar)
{
    CHECK_EQ(DocResolver::DocNameFromTitle(L"winword.exe", L"Report - Word"), std::wstring(L"Report"));
    CHECK_EQ(DocResolver::DocNameFromTitle(L"code.exe", L"auth.cpp - repo - Visual Studio Code"), std::wstring(L"auth.cpp"));
    CHECK_EQ(DocResolver::DocNameFromTitle(L"notepad.exe", DocResolver::NormalizeTitle(L"*notes.txt - Notepad")),
             std::wstring(L"notes.txt"));
    CHECK_EQ(DocResolver::DocNameFromTitle(L"excel.exe", L"Budget [Compatibility Mode] - Excel"), std::wstring(L"Budget"));
    CHECK(DocResolver::DocNameFromTitle(L"winword.exe", L"Word").empty());
    CHECK_EQ(DocResolver::DocNameFromTitle(L"someviewer.exe", L"Viewer - plan.pdf"), std::wstring(L"plan.pdf"));
    CHECK(DocResolver::DocNameFromTitle(L"someapp.exe", L"Settings - Some App").empty());
    CHECK(DocResolver::IsDocumentApp(L"winword.exe"));
    CHECK(!DocResolver::IsDocumentApp(L"explorer.exe"));
}

TEST(DocResolver, AbstainsOnAmbiguousNameOrStem)
{
    std::wstring out;
    const std::vector<std::wstring> c = { L"C:\\new\\Report.docx", L"C:\\old\\Report.docx", L"C:\\x\\notes.txt" };
    bool ambiguous = false;
    CHECK(!DocResolver::MatchPath(L"Report", c, out, &ambiguous));
    CHECK(ambiguous);
    CHECK(out.empty());
    CHECK(DocResolver::MatchPath(L"NOTES.TXT", c, out));
    CHECK_EQ(out, std::wstring(L"C:\\x\\notes.txt"));
    CHECK(!DocResolver::MatchPath(L"notes.md", c, out));
    CHECK(!DocResolver::MatchPath(L"", c, out));
    CHECK(DocResolver::MatchPath(L"Report", { L"C:\\new\\Report.docx", L"c:\\NEW\\REPORT.DOCX" }, out, &ambiguous));
    CHECK(!ambiguous);
    CHECK(!DocResolver::MatchPath(L"report", { L"C:\\x\\report.docx", L"C:\\x\\report.pdf" }, out, &ambiguous));
    CHECK(ambiguous);
}

TEST(EntityKey, PreservesCaseSensitiveWebIdentity)
{
    CHECK(EntityKey::UrlKey(L"https://example.org/PlanA") != EntityKey::UrlKey(L"https://example.org/plana"));
    CHECK_EQ(EntityKey::UrlKey(L"HTTPS://EXAMPLE.ORG/PlanA?q=AbC"), std::string("https://example.org/PlanA?q=AbC"));
    CHECK(EntityKey::DocKey(L"gdoc:AbC123") != EntityKey::DocKey(L"gdoc:abc123"));
    CHECK_EQ(EntityKey::NormalizeKey(L"GDOC:AbC123"), std::string("gdoc:AbC123"));
    CHECK_EQ(EntityKey::NormalizeKey(L"https://docs.google.com/document/d/1AbCdEfGhIjKlMnOpQrStUvWxYz0123456789/edit"),
             std::string("gdoc:1AbCdEfGhIjKlMnOpQrStUvWxYz0123456789"));
}

TEST(Focus, DistinguishesPassiveIdleAndUnknownInput)
{
    CHECK_EQ(FocusTracker::AttentionState("active", 0), std::string("active"));
    CHECK_EQ(FocusTracker::AttentionState("active", 180000), std::string("idle"));
    CHECK_EQ(FocusTracker::AttentionState("passive", 180000), std::string("passive"));
    CHECK_EQ(FocusTracker::AttentionState("passive", 100), std::string("active"));
    CHECK_EQ(FocusTracker::AttentionState("active", 0xFFFFFFFFu), std::string("unknown"));
    CHECK_EQ(FocusTracker::AttentionState("locked", 100), std::string("idle"));
}

TEST(Print, RequiresQualifiedOwnUserAndLocalClient)
{
    const std::vector<std::wstring> own{ L"CONTOSO\\Alice", L"alice@contoso.example", L"S-1-5-21-1-1001" };
    const std::vector<std::wstring> local{ L"WORKPC", L"workpc.contoso.example" };
    CHECK(PrintMonitor::IsOwnLocalJob(L"contoso\\alice", L"\\\\workpc", own, local));
    CHECK(PrintMonitor::IsOwnLocalJob(L"alice@contoso.example", L"workpc.contoso.example", own, local));
    CHECK(!PrintMonitor::IsOwnLocalJob(L"CONTOSO\\Bob", L"WORKPC", own, local));
    CHECK(!PrintMonitor::IsOwnLocalJob(L"OTHER\\Alice", L"WORKPC", own, local));
    CHECK(!PrintMonitor::IsOwnLocalJob(L"Alice", L"WORKPC", own, local));
    CHECK(!PrintMonitor::IsOwnLocalJob(L"", L"WORKPC", own, local));
    CHECK(!PrintMonitor::IsOwnLocalJob(L"CONTOSO\\Alice", L"", own, local));
    CHECK(!PrintMonitor::IsOwnLocalJob(L"CONTOSO\\Alice", L"OTHERPC", own, local));
}
// ---------------------------------------------------------------- FileCapture path rules
TEST(FileRules, RecognizesTransientAndDownloadNames)
{
    CHECK(FileCapture::IsTransientName(L"~$Report.docx"));
    CHECK(FileCapture::IsTransientName(L"C:\\d\\~WRL0001.tmp"));
    CHECK(FileCapture::IsTransientName(L"report.docx.crdownload"));
    CHECK(FileCapture::IsTransientName(L"C:\\d\\4A3F1B2C"));
    CHECK(FileCapture::IsTransientName(L".~lock.budget.xlsx#"));
    CHECK(!FileCapture::IsTransientName(L"C:\\d\\Report.docx"));
    CHECK(!FileCapture::IsTransientName(L"C:\\d\\Makefile"));
    CHECK(FileCapture::IsDownloadTempName(L"setup.exe.crdownload"));
    CHECK(!FileCapture::IsDownloadTempName(L"setup.exe"));
    CHECK(FileCapture::IsDownloadRename(L"C:\\Dl\\Unconfirmed 123.crdownload", L"C:\\Dl\\setup.exe"));
    CHECK(FileCapture::IsDownloadRename(L"C:\\Dl\\setup.exe.part", L"C:\\Dl\\setup.exe"));
    CHECK(!FileCapture::IsDownloadRename(L"C:\\d\\a.txt", L"C:\\d\\b.txt"));
    CHECK(FileCapture::IsRecycleBinPath(L"C:\\$Recycle.Bin\\S-1-5-21-1\\$R123.docx"));
    CHECK(!FileCapture::IsRecycleBinPath(L"C:\\Users\\x\\Recycle notes.txt"));
}

TEST(FileRules, ExcludesSystemLocationsButNotUserDocuments)
{
    const std::wstring win = KnownFolder(FOLDERID_Windows);
    const std::wstring local = KnownFolder(FOLDERID_LocalAppData);
    const std::wstring docs = KnownFolder(FOLDERID_Documents);
    REQUIRE(!win.empty() && !local.empty() && !docs.empty());

    CHECK(FileCapture::IsExcludedPath(win + L"\\System32\\drivers\\etc\\hosts"));
    CHECK(FileCapture::IsExcludedPath(local + L"\\Temp\\scratch.txt"));
    CHECK(FileCapture::IsExcludedPath(docs + L"\\repo\\.git\\index"));
    CHECK(FileCapture::IsExcludedPath(docs + L"\\repo\\node_modules\\x\\index.js"));
    CHECK(!FileCapture::IsExcludedPath(docs + L"\\Plan.docx"));
    CHECK(FileCapture::ClassifyPath(docs + L"\\Plan.docx") == FileCapture::PathClass::User);
    CHECK(FileCapture::ClassifyPath(docs + L"\\~$Plan.docx") == FileCapture::PathClass::Transient);
    CHECK(FileCapture::ClassifyPath(win + L"\\notepad.exe") == FileCapture::PathClass::Excluded);
}

TEST(FileRules, DecidesRenamesOnTheDestination)
{
    using PC = FileCapture::PathClass;
    using RO = FileCapture::RenameOutcome;
    CHECK(FileCapture::DecideRename(PC::Transient, PC::User, false, false) == RO::ModifyDest);    // atomic save
    CHECK(FileCapture::DecideRename(PC::Transient, PC::User, false, true) == RO::DownloadDest);   // download completes
    CHECK(FileCapture::DecideRename(PC::User, PC::Transient, false, false) == RO::Drop);         // safe-save step
    CHECK(FileCapture::DecideRename(PC::User, PC::User, false, false) == RO::Rename);
    CHECK(FileCapture::DecideRename(PC::User, PC::Excluded, false, false) == RO::DeleteSource);
    CHECK(FileCapture::DecideRename(PC::User, PC::Excluded, true, false) == RO::DeleteSource);   // moved to the Recycle Bin
    CHECK(FileCapture::DecideRename(PC::Excluded, PC::User, false, false) == RO::CreateDest);
    CHECK(FileCapture::DecideRename(PC::Excluded, PC::Excluded, false, false) == RO::Drop);
    CHECK(FileCapture::DecideRename(PC::Transient, PC::Transient, false, false) == RO::Drop);
}

TEST(Web, ReadsTheVisibleTextOfARealBrowserPage)
{
    // Opt-in (it needs a browser on the desktop): WARP_TEST_BROWSER_WINDOW = hex HWND of a top-level
    // Chromium / Edge / Firefox window showing a page; WARP_TEST_BROWSER_HOST = the page's host (as WebCapture
    // passes it); WARP_TEST_BROWSER_EXPECT = a phrase of that page. The window does not need to be in the
    // foreground; UI Automation reads it where it is. Only counts and the reader's structural detail are
    // printed, never the page's text.
    wchar_t env[64] = {}, host[256] = {}, expect[512] = {};
    if (!GetEnvironmentVariableW(L"WARP_TEST_BROWSER_WINDOW", env, 64))
        wt::Skip("set WARP_TEST_BROWSER_WINDOW to a browser window handle (hex) to run");
    GetEnvironmentVariableW(L"WARP_TEST_BROWSER_HOST", host, 256);
    GetEnvironmentVariableW(L"WARP_TEST_BROWSER_EXPECT", expect, 512);
    const HWND root = reinterpret_cast<HWND>(static_cast<uintptr_t>(wcstoull(env, nullptr, 16)));
    REQUIRE(IsWindow(root));
    std::wstring text;
    std::string detail;
    AddressBarReader::Status status = AddressBarReader::Status::Failed;
    const size_t maxChars = 6000;
    const auto t0 = GetTickCount64();
    std::thread([&]
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);   // as WebCapture's worker thread
        {
            AddressBarReader reader;
            if (reader.Init(500)) status = reader.ReadPageText(root, maxChars, nullptr, text, host, &detail);   // WebCapture's timeout
            else status = AddressBarReader::Status::Unavailable;
        }
        CoUninitialize();
    }).join();
    std::printf("    read %zu characters in %llu ms [%s]\n", text.size(), GetTickCount64() - t0, detail.c_str());
    CHECK(status == AddressBarReader::Status::Ok);
    CHECK(text.size() >= 200);
    CHECK(text.size() <= maxChars);
    if (expect[0]) CHECK(text.find(expect) != std::wstring::npos);
}

TEST(Web, ThePageIsTheVisibleDocumentOfItsSiteNeverAPanelOrHiddenView)
{
    using D = AddressBarReader::PageDocument;
    // Edge with the page, its sidebar (another site) and a hidden prerendered view of the same site.
    std::vector<D> docs = { { false, true, 0 }, { true, false, 900'000 }, { true, true, 4'500'000 } };
    CHECK(AddressBarReader::PageDocumentOrder(docs) == std::vector<size_t>{ 2 });
    // A same-site frame that is on screen comes after the page.
    docs.push_back({ true, true, 300'000 });
    CHECK((AddressBarReader::PageDocumentOrder(docs) == std::vector<size_t>{ 2, 3 }));
    // Without a site match (no URL exposed, or no host given) only the largest visible document is read:
    // the sidebar is never read in the page's place.
    const std::vector<D> anonymous = { { true, false, 900'000 }, { true, false, 4'500'000 }, { false, false, 6'000'000 } };
    CHECK(AddressBarReader::PageDocumentOrder(anonymous) == std::vector<size_t>{ 1 });
    // A matching document that is off screen is not the page either; nothing on screen: nothing to read.
    CHECK(AddressBarReader::PageDocumentOrder({ { false, true, 4'500'000 }, { true, false, 0 } }).empty());
    CHECK(AddressBarReader::PageDocumentOrder({}).empty());
}

TEST(Web, UrlHostIgnoresSchemeCasePortUserinfoAndWww)
{
    CHECK(AddressBarReader::UrlHost(L"https://www.Example.com:8443/a/b?q=1#top") == L"example.com");
    CHECK(AddressBarReader::UrlHost(L"HTTP://user:pw@Docs.Contoso.com/x") == L"docs.contoso.com");
    CHECK(AddressBarReader::UrlHost(L"https://example.org") == L"example.org");
    CHECK(AddressBarReader::UrlHost(L"https://example.org?x=1") == L"example.org");
    CHECK(AddressBarReader::UrlHost(L"http://[::1]:8080/") == L"[::1]");
    CHECK(AddressBarReader::UrlHost(L"about:blank").empty());
    CHECK(AddressBarReader::UrlHost(L"file:///C:/notes.txt").empty());
    CHECK(AddressBarReader::UrlHost(L"edge://settings").empty());
    CHECK(AddressBarReader::UrlHost(L"").empty());
    CHECK(AddressBarReader::BareHost(L"WWW.Example.com") == L"example.com");
    CHECK(AddressBarReader::BareHost(L"wwwexample.com") == L"wwwexample.com");
}

// ---------------------------------------------------------------- AppContext
TEST(AppContext, ChatTitlesNameTheConversationAndItsPeople)
{
    const wchar_t* teams = L"Microsoft Teams";
    AppContext::Info c = Ctx(L"Chat | Arun Prasath Baskaran, Naveen Krishnan Ramasamy, Prashant Srivastava +3 | Microsoft Teams",
                             teams, L"ms-teams.exe", L"communication");
    CHECK_EQ(c.section, std::wstring(L"Chat"));
    REQUIRE(c.people.size() == 3);
    CHECK_EQ(c.people[2], std::wstring(L"Prashant Srivastava"));
    CHECK_EQ(c.morePeople, 3);
    CHECK_EQ(c.what, std::wstring(L"Chat with Arun Prasath Baskaran, Naveen Krishnan Ramasamy, Prashant Srivastava and 3 others"));
    CHECK_EQ(c.key, std::wstring(L"chat | arun prasath baskaran, naveen krishnan ramasamy, prashant srivastava +3"));
    // A named group chat keeps its own " - ": the app separated its name with " | ".
    c = Ctx(L"Chat | [DOL] OASIS - AI Agents for the End-to-End MSRC Lifecycle | Microsoft Teams", teams, L"ms-teams.exe", L"communication");
    CHECK(c.people.empty());
    CHECK_EQ(c.topic, std::wstring(L"[DOL] OASIS - AI Agents for the End-to-End MSRC Lifecycle"));
    CHECK_EQ(c.what, std::wstring(L"Chat \x201C[DOL] OASIS - AI Agents for the End-to-End MSRC Lifecycle\x201D"));
    CHECK_EQ(Ctx(L"Activity | Aakash Varshney | Microsoft Teams", teams, L"ms-teams.exe", L"communication").what,
             std::wstring(L"Activity: Aakash Varshney"));
    CHECK_EQ(Ctx(L"Calls | Meghna Sharma | Microsoft Teams", teams, L"ms-teams.exe", L"communication").what,
             std::wstring(L"Call with Meghna Sharma"));
    CHECK_EQ(Ctx(L"Calendar | Calendar | Microsoft Teams", teams, L"ms-teams.exe", L"communication").what, std::wstring(L"Calendar"));
    // The app alone (with an unread counter or a variant of its name) is no context.
    CHECK(Ctx(L"Microsoft Teams", teams, L"ms-teams.exe", L"communication").empty());
    CHECK(Ctx(L"(3) Microsoft Teams (work or school)", teams, L"ms-teams.exe", L"communication").empty());
    CHECK(Ctx(L"Teams", teams, L"ms-teams.exe", L"communication").empty());
    // One word without a section is more likely a channel than a person.
    c = Ctx(L"General | Microsoft Teams", teams, L"ms-teams.exe", L"communication");
    CHECK(c.people.empty());
    CHECK_EQ(c.what, std::wstring(L"General"));
    // People are only read from chat apps' titles.
    CHECK(Ctx(L"Alice Smith, Bob Jones - Acme", L"Acme", L"acme.exe", L"").people.empty());
    CHECK_EQ(AppContext::PeoplePhrase({ L"A", L"B" }, 0), std::wstring(L"A and B"));
    CHECK_EQ(AppContext::PeoplePhrase({ L"A", L"B", L"C" }, 0), std::wstring(L"A, B and C"));
    CHECK_EQ(AppContext::PeoplePhrase({ L"A" }, 1), std::wstring(L"A and 1 other"));
}

TEST(AppContext, MailAndFolderTitlesLoseAccountsAndAppChrome)
{
    const wchar_t* outlook = L"Outlook (classic)";
    AppContext::Info c = Ctx(L"Inbox - Suman.Ghosh@contoso.com - Outlook", outlook, L"OUTLOOK.EXE", L"email");
    CHECK_EQ(c.what, std::wstring(L"Mail folder \x201CInbox\x201D"));
    CHECK(!Has(c.key, L"contoso.com"));                              // the account address is not what the window shows
    c = Ctx(L"Re: Search. Find. Repeat. - Message (HTML)", outlook, L"OUTLOOK.EXE", L"email");
    CHECK_EQ(c.section, std::wstring(L"Message"));
    CHECK_EQ(c.what, std::wstring(L"Message \x201CRe: Search. Find. Repeat.\x201D"));
    CHECK_EQ(Ctx(L"Project X - status update - Meeting", outlook, L"OUTLOOK.EXE", L"email").what,
             std::wstring(L"Meeting \x201CProject X - status update\x201D"));
    CHECK_EQ(Ctx(L"Calendar - someone@contoso.com - Outlook", outlook, L"OUTLOOK.EXE", L"email").what, std::wstring(L"Calendar"));
    CHECK_EQ(Ctx(L"Inbox - Microsoft Outlook", outlook, L"OUTLOOK.EXE", L"email").what, std::wstring(L"Mail folder \x201CInbox\x201D"));
    const wchar_t* explorer = L"File Explorer";
    CHECK_EQ(Ctx(L"Solo Trip 1 - Mangalore Udupi - File Explorer", explorer, L"explorer.exe", L"file-management").what,
             std::wstring(L"Folder \x201CSolo Trip 1 - Mangalore Udupi\x201D"));
    CHECK(Ctx(L"Home - File Explorer", explorer, L"explorer.exe", L"file-management").empty());
}

TEST(AppContext, TitlesThatNameNothingBeyondTheAppHaveNoContext)
{
    CHECK(Ctx(L"untitled - Sublime Text", L"Sublime Text", L"sublime_text.exe", L"development").empty());
    CHECK(Ctx(L"untitled \x2022 - Sublime Text", L"Sublime Text", L"sublime_text.exe", L"development").empty());   // unsaved mark
    CHECK(Ctx(L"Sublime Text", L"Sublime Text", L"sublime_text.exe", L"development").empty());
    CHECK(Ctx(L"Document1 - Word", L"Microsoft Word", L"WINWORD.EXE", L"office").empty());
    CHECK(Ctx(L"*new 2 - Notepad++", L"Notepad++", L"notepad++.exe", L"development").empty());
    CHECK(Ctx(L"", L"Calculator", L"CalculatorApp.exe", L"utility").empty());
    CHECK(Ctx(L"Windows Terminal", L"Windows Terminal", L"WindowsTerminal.exe", L"terminal").empty());
    CHECK(Ctx(L"Microsoft Teams (Not Responding)", L"Microsoft Teams", L"ms-teams.exe", L"communication").empty());
    // A terminal running another program: the whole title is context (no separator next to the app's name).
    CHECK_EQ(Ctx(L"WARP Codebase Explorations - GitHub Copilot", L"Windows Terminal", L"WindowsTerminal.exe", L"terminal").what,
             std::wstring(L"WARP Codebase Explorations - GitHub Copilot"));
    CHECK_EQ(Ctx(L"C:\\WINDOWS\\System32\\WindowsPowerShell\\v1.0\\powershell.exe", L"Windows Terminal", L"WindowsTerminal.exe",
                 L"terminal").what, std::wstring(L"powershell.exe"));
    // An app the catalog does not know is identified by its executable name.
    CHECK_EQ(Ctx(L"Quarterly report draft - acme", L"acme", L"acme.exe", L"").what, std::wstring(L"Quarterly report draft"));
    CHECK_EQ(Ctx(L"Quarterly report draft - Acme Editor", L"acme", L"acme.exe", L"").what,
             std::wstring(L"Quarterly report draft - Acme Editor"));
    // Long titles: a bounded phrase and key.
    const AppContext::Info c = Ctx(std::wstring(300, L'x') + L" tail - Acme", L"Acme", L"acme.exe", L"");
    CHECK(!c.empty());
    CHECK(c.what.size() <= AppContext::kMaxChars);
    CHECK(c.key.size() <= AppContext::kMaxChars);
}

// ---------------------------------------------------------------- Web: browser profiles
TEST(Web, BrowserProfileNamesAreNotPartOfThePageTitle)
{
    // Edge names each profile in its window titles when there are several ("Page - Work - Microsoft Edge").
    const std::string localState = R"({"profile":{"info_cache":{"Default":{"name":"Profile 1","shortcut_name":"Work"},)"
                                   R"("Profile 1":{"name":"Profile 2","shortcut_name":"Personal"}}}})";
    const std::vector<std::wstring> names = WebCapture::ProfileNamesFromLocalState(localState);
    CHECK(std::find(names.begin(), names.end(), std::wstring(L"Work")) != names.end());
    CHECK(std::find(names.begin(), names.end(), std::wstring(L"Personal")) != names.end());
    // One profile: the browser does not name it, so nothing is ever stripped.
    CHECK(WebCapture::ProfileNamesFromLocalState(R"({"profile":{"info_cache":{"Default":{"name":"Suman"}}}})").empty());
    CHECK(WebCapture::ProfileNamesFromLocalState("not json").empty());
    const std::wstring edge = WebCapture::NormalizeTitle(L"Meghalaya_Solo_Travel_Guide_26-31_Jan_2027.pdf and 1 more page - Work - Microsoft Edge",
                                                         L"Microsoft Edge");
    CHECK_EQ(edge, std::wstring(L"Meghalaya_Solo_Travel_Guide_26-31_Jan_2027.pdf - Work"));
    CHECK_EQ(WebCapture::StripProfileName(edge, names), std::wstring(L"Meghalaya_Solo_Travel_Guide_26-31_Jan_2027.pdf"));
    CHECK_EQ(WebCapture::StripProfileName(L"WhatsApp \x2013 Personal", names), std::wstring(L"WhatsApp"));
    // Only the last segment, only a known profile name, only once.
    CHECK_EQ(WebCapture::StripProfileName(L"Ideas - Work - Personal", names), std::wstring(L"Ideas - Work"));
    CHECK_EQ(WebCapture::StripProfileName(L"Inbox - Gmail", names), std::wstring(L"Inbox - Gmail"));
    CHECK_EQ(WebCapture::StripProfileName(L"Work", names), std::wstring(L"Work"));
    CHECK_EQ(WebCapture::StripProfileName(L"Report - Work", {}), std::wstring(L"Report - Work"));
}

// ---------------------------------------------------------------- AppContent
TEST(AppContent, OnlyAppWindowsThePersonStayedOnAreRead)
{
    std::vector<std::string> problems;
    REQUIRE(AppCatalog::LoadEmbedded(problems));
    FocusTracker::ActiveSession s;
    s.exePath = L"C:\\Program Files\\WindowsApps\\MSTeams_25.1.0.0_arm64__8wekyb3d8bbwe\\ms-teams.exe";
    s.exeName = L"ms-teams.exe";
    s.windowTitle = L"Chat | Alice Smith | Microsoft Teams";
    s.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1234));
    s.episodeId = "focus:1";
    s.activeSecsSoFar = s.episodeActiveSecs = 20;
    AppContentCapture::Options o;
    o.dwellSeconds = 15;
    o.rereadSeconds = 300;
    using D = AppContentCapture::Decision;
    CHECK(AppContentCapture::Decide(s, o, false, 0, 0) == D::Read);
    s.activeSecsSoFar = s.episodeActiveSecs = 9;
    CHECK(AppContentCapture::Decide(s, o, false, 0, 0) == D::Wait);              // not long enough on it yet
    // The session's own counters restart at every 30-second checkpoint: the episode's total decides.
    s.activeSecsSoFar = 4;
    s.episodeActiveSecs = 60;
    CHECK(AppContentCapture::Decide(s, o, true, 60000, 20) == D::Wait);          // read a minute ago
    CHECK(AppContentCapture::Decide(s, o, true, 301000, 20) == D::Read);         // five minutes later, still in use
    CHECK(AppContentCapture::Decide(s, o, true, 301000, 55) == D::Wait);         // ...but not after being idle since
    AppContentCapture::Options patient = o;
    patient.dwellSeconds = 120;                                                  // a dwell longer than a checkpoint
    CHECK(AppContentCapture::Decide(s, patient, false, 0, 0) == D::Wait);
    s.episodeActiveSecs = 125;
    CHECK(AppContentCapture::Decide(s, patient, false, 0, 0) == D::Read);
    s.episodeActiveSecs = 60;
    auto never = [&o](const FocusTracker::ActiveSession& x) { return AppContentCapture::Decide(x, o, false, 0, 0) == D::Never; };
    FocusTracker::ActiveSession x = s;
    x.redacted = true;                                                           // private or excluded
    CHECK(never(x));
    x = s;
    x.docKey = "c:\\docs\\plan.docx";                                         // a document: summarized from its file
    CHECK(never(x));
    x = s;
    x.exePath = L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
    x.exeName = L"msedge.exe";
    CHECK(never(x));                                                             // pages are read by web capture
    x = s;
    x.exePath = L"C:\\Windows\\SystemApps\\MicrosoftWindows.Client.CBS_cw5n1h2txyewy\\SearchHost.exe";
    x.exeName = L"SearchHost.exe";
    CHECK(never(x));                                                             // Windows shell surface
    x = s;
    x.hwnd = nullptr;
    CHECK(never(x));
    // A window that shows a file is summarized from the file (when FocusTracker matched it) or not at all: it may be in
    // an excluded folder or password protected.
    x = s;
    x.exePath = L"C:\\Program Files\\Microsoft Office\\root\\Office16\\WINWORD.EXE";
    x.exeName = L"WINWORD.EXE";
    x.windowTitle = L"Offer Letter - Word";
    CHECK(never(x));
    x = s;
    x.exePath = L"C:\\Tools\\Viewer\\viewer.exe";
    x.exeName = L"viewer.exe";
    x.windowTitle = L"salary review.pdf - Viewer";
    CHECK(never(x));
    x = s;
    x.windowTitle = L"Budget 2027.xlsx | Microsoft Teams";                     // a file shown in Teams
    CHECK(never(x));
    x = s;
    x.exePath = L"C:\\Windows\\explorer.exe";
    x.exeName = L"explorer.exe";
    x.windowClass = L"CabinetWClass";
    x.windowTitle = L"Home - File Explorer";                                   // lists recent files from everywhere
    CHECK(never(x));
    // A mail address is not a file name.
    x = s;
    x.exePath = L"C:\\Program Files\\Microsoft Office\\root\\Office16\\OUTLOOK.EXE";
    x.exeName = L"OUTLOOK.EXE";
    x.windowTitle = L"Inbox - alice@contoso.com - Outlook";
    CHECK(AppContentCapture::Decide(x, o, false, 0, 0) == D::Read);
    AppContentCapture::Options off = o;
    off.enabled = false;                                                         // off, or capture paused
    CHECK(AppContentCapture::Decide(s, off, false, 0, 0) == D::Never);
}

TEST(AppContent, ReadsWhatAWindowShowsButNeverPasswordsOrTypedText)
{
    ContentWindow w;
    REQUIRE(w.hwnd && IsWindow(w.hwnd));
    std::wstring text;
    std::string detail;
    const AddressBarReader::Status status = ReadWindow(w.hwnd, 6000, text, detail);
    // Structure only in the log, as WARP does.
    std::printf("    read %zu characters [%s]\n", text.size(), detail.c_str());
    CHECK(status == AddressBarReader::Status::Ok);
    CHECK(Has(text, L"Quarterly planning notes for the Contoso launch"));
    CHECK(Has(text, L"confirm the launch date with Priya"));
    CHECK(!Has(text, L"typed-draft-text-7781"));                                 // what is typed in an edit box
    CHECK(!Has(text, L"hunter2-password-5521"));                                 // a password box
    std::wstring bounded;
    ReadWindow(w.hwnd, 30, bounded, detail);
    CHECK(bounded.size() <= 30);
    std::wstring none;
    CHECK(ReadWindow(nullptr, 6000, none, detail) == AddressBarReader::Status::NoWindow);
    CHECK(none.empty());
}

TEST(AppContent, ReadsARealAppWindow)
{
    // Opt-in (it needs an app on the desktop): WARP_TEST_APP_WINDOW = hex HWND of a top-level window (a chat, a mail
    // client, File Explorer, a terminal); WARP_TEST_APP_EXPECT = a phrase it shows. Only counts and the reader's
    // structural detail are printed, never the window's text.
    wchar_t env[64] = {}, expect[512] = {};
    if (!GetEnvironmentVariableW(L"WARP_TEST_APP_WINDOW", env, 64))
        wt::Skip("set WARP_TEST_APP_WINDOW to an app window handle (hex) to run");
    GetEnvironmentVariableW(L"WARP_TEST_APP_EXPECT", expect, 512);
    const HWND root = reinterpret_cast<HWND>(static_cast<uintptr_t>(wcstoull(env, nullptr, 16)));
    REQUIRE(IsWindow(root));
    std::wstring text;
    std::string detail;
    const ULONGLONG t0 = GetTickCount64();
    const AddressBarReader::Status status = ReadWindow(root, 6000, text, detail);
    size_t lines = 0, longLines = 0, words = 0;
    size_t start = 0;
    while (start <= text.size() && !text.empty())
    {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) end = text.size();
        const std::wstring line = text.substr(start, end - start);
        ++lines;
        size_t w = 0;
        bool in = false;
        for (wchar_t c : line) { if (iswspace(c)) in = false; else if (!in) { in = true; ++w; } }
        words += w;
        if (w >= 6) ++longLines;
        start = end + 1;
    }
    std::printf("    status %d, %zu characters, %zu lines (%zu with 6+ words), %zu words, %llu ms [%s]\n", (int)status, text.size(), lines,
                longLines, words, GetTickCount64() - t0, detail.c_str());
    CHECK(status == AddressBarReader::Status::Ok);
    CHECK(text.size() <= 6000);
    if (expect[0]) CHECK(text.find(expect) != std::wstring::npos);
}
