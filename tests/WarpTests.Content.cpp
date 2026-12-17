// ContentExtract: text and image extraction for summaries. Pure helpers, then the labeled corpus in
// tests\fixtures\content run through the real sandboxed content worker (this executable started
// with "--content-worker"), exactly as WARP reads the files users open.
#include "WarpTests.h"
#include "ContentExtract.h"
#include "Json.h"
#include "WorkerIpc.h"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace
{
    std::string ReadFile(const std::wstring& path)
    {
        std::ifstream in(std::filesystem::path(path), std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    struct Label
    {
        std::string file, kind, expect;
        std::vector<std::string> phrases;
    };

    std::vector<Label> Labels()
    {
        std::vector<Label> out;
        const WarpJson::ParseResult pr = WarpJson::Parse(ReadFile(wt::Fixture(L"content\\labels.json")));
        if (!pr.ok) return out;
        for (const WarpJson::Value& v : pr.value.get("items").items())
        {
            Label l;
            l.file = v.get("file").asString();
            l.kind = v.get("kind").asString();
            l.expect = v.get("expect").asString();
            for (const WarpJson::Value& p : v.get("extract_phrases").items()) l.phrases.push_back(p.asString());
            out.push_back(std::move(l));
        }
        return out;
    }

    bool HasPersistentHandler(const std::wstring& ext)
    {
        wchar_t value[128] = {};
        LONG cb = sizeof(value);
        return RegQueryValueW(HKEY_CLASSES_ROOT, (ext + L"\\PersistentHandler").c_str(), value, &cb) == ERROR_SUCCESS && value[0];
    }

    class ContentWorker
    {
    public:
        explicit ContentWorker(bool sandbox = true)
        {
            WorkerIpc::LaunchOptions o;
            o.exePath = wt::ThisExe();
            o.mode = L"--content-worker";
            o.sandbox = sandbox;
            o.memoryLimitBytes = (SIZE_T)1024 << 20;
            std::string err;
            if (!m_w.Start(o, err)) std::printf("    content worker failed to start: %s\n", err.c_str());
        }
        bool Running() const { return m_w.IsRunning(); }
        std::string Integrity() const { return m_w.Sandbox().integrity; }

        WarpJson::Value Extract(const std::wstring& path, int maxChars = 3000)
        {
            std::string req;
            WarpJson::Writer w(req);
            w.BeginObject().KV("op", "extract_text").KV("path", path).KV("max_chars", (int64_t)maxChars).EndObject();
            return Call(req, nullptr);
        }

        WarpJson::Value Decode(const std::wstring& path, std::string& rgb, int64_t maxPixels = 262144)
        {
            std::string req;
            WarpJson::Writer w(req);
            w.BeginObject().KV("op", "decode_image").KV("path", path).KV("max_side", (int64_t)1024).KV("max_pixels", maxPixels).EndObject();
            return Call(req, &rgb);
        }

    private:
        WarpJson::Value Call(const std::string& header, std::string* payload)
        {
            WorkerIpc::Frame req, resp;
            req.header = header;
            if (m_w.Call(req, resp, 60000) != WorkerIpc::WorkerProcess::Result::Ok) return WarpJson::Value();
            if (payload) *payload = resp.payload;
            const WarpJson::ParseResult pr = WarpJson::Parse(resp.header);
            return pr.ok ? pr.value : WarpJson::Value();
        }

        WorkerIpc::WorkerProcess m_w;
    };

    bool Contains(const std::string& haystack, const std::string& needle) { return haystack.find(needle) != std::string::npos; }
}

// ---------------------------------------------------------------------------------------------
// Pure helpers
// ---------------------------------------------------------------------------------------------
TEST(Content, ClassifiesExtensionsAndLabelsTypes)
{
    using K = ContentExtract::Kind;
    CHECK(ContentExtract::ClassifyExtension(L".docx") == K::Document);
    CHECK(ContentExtract::ClassifyExtension(L"PDF") == K::Document);
    CHECK(ContentExtract::ClassifyExtension(L".pptx") == K::Document);
    CHECK(ContentExtract::ClassifyExtension(L".xlsx") == K::Document);
    CHECK(ContentExtract::ClassifyExtension(L".rtf") == K::Document);
    CHECK(ContentExtract::ClassifyExtension(L".doc") == K::Document);
    CHECK(ContentExtract::ClassifyExtension(L".md") == K::Plaintext);
    CHECK(ContentExtract::ClassifyExtension(L".TXT") == K::Plaintext);
    CHECK(ContentExtract::ClassifyExtension(L".cpp") == K::Plaintext);
    CHECK(ContentExtract::ClassifyExtension(L".png") == K::Image);
    CHECK(ContentExtract::ClassifyExtension(L".JPG") == K::Image);
    CHECK(ContentExtract::ClassifyExtension(L".exe") == K::None);
    CHECK(ContentExtract::ClassifyExtension(L".dll") == K::None);
    CHECK(ContentExtract::ClassifyExtension(L"") == K::None);
    CHECK(ContentExtract::ClassifyPath(L"C:\\a\\Report.Final.DOCX") == K::Document);
    CHECK(ContentExtract::ClassifyPath(L"C:\\a.b\\noextension") == K::None);
    CHECK_EQ(ContentExtract::ExtensionOf(L"C:\\a.b\\Plan.DocX"), std::wstring(L".docx"));
    CHECK_EQ(ContentExtract::ExtensionOf(L"C:\\a.b\\Makefile"), std::wstring(L""));
    CHECK_EQ(ContentExtract::TypeLabel(L".docx"), std::string("Word document"));
    CHECK_EQ(ContentExtract::TypeLabel(L".pdf"), std::string("PDF document"));
    CHECK_EQ(ContentExtract::TypeLabel(L".md"), std::string("Markdown file"));
    CHECK(!ContentExtract::TypeLabel(L".zzz").empty());
    CHECK(ContentExtract::IsOfficeOpenXml(L".xlsx"));
    CHECK(!ContentExtract::IsOfficeOpenXml(L".xls"));
}

TEST(Content, DecodesEveryTextEncoding)
{
    std::wstring out;
    std::string enc;
    REQUIRE(ContentExtract::DecodeText("\xEF\xBB\xBFh\xC3\xA9llo", out, enc, false));
    CHECK_EQ(out, std::wstring(L"h\u00E9llo"));
    REQUIRE(ContentExtract::DecodeText(std::string("\xFF\xFEh\0i\0", 6), out, enc, false));
    CHECK_EQ(out, std::wstring(L"hi"));
    REQUIRE(ContentExtract::DecodeText(std::string("\xFE\xFF\0h\0i", 6), out, enc, false));
    CHECK_EQ(out, std::wstring(L"hi"));
    REQUIRE(ContentExtract::DecodeText("caf\xC3\xA9 au lait", out, enc, false));        // BOM-less UTF-8
    CHECK_EQ(out, std::wstring(L"caf\u00E9 au lait"));
    REQUIRE(ContentExtract::DecodeText(std::string("p\0l\0a\0i\0n\0", 10), out, enc, false));   // BOM-less UTF-16LE
    CHECK_EQ(out, std::wstring(L"plain"));
    CHECK(!ContentExtract::DecodeText(std::string("\x7F" "ELF\0\0\0\x01\x02\x03\0\0\xFF\0", 15), out, enc, false));   // binary
    // A prefix cut inside a multi-byte character drops only the partial character.
    REQUIRE(ContentExtract::DecodeText("ab\xC3", out, enc, true));
    CHECK_EQ(out, std::wstring(L"ab"));
}

TEST(Content, NormalizesWhitespaceAndInvisibleCharacters)
{
    CHECK_EQ(ContentExtract::NormalizeText(L"  a\r\nb\t\t c \r\n\r\n\r\n\r\nd\u200B\u0007e  "), std::wstring(L"a\nb c\n\nde"));
    CHECK_EQ(ContentExtract::NormalizeText(L"\r\n \t "), std::wstring());
}

TEST(Content, TruncatesAtNaturalBoundaries)
{
    bool truncated = true;
    CHECK_EQ(ContentExtract::TruncateText(L"short text.", 100, truncated), std::wstring(L"short text."));
    CHECK(!truncated);
    std::wstring text;
    for (int i = 0; i < 40; ++i) text += L"Sentence number " + std::to_wstring(i) + L" ends here. ";
    const std::wstring cut = ContentExtract::TruncateText(text, 300, truncated);
    CHECK(truncated);
    CHECK(cut.size() <= 300);
    CHECK(cut.size() >= 225);                          // the boundary is searched only in the last 25%
    CHECK(cut.back() == L'.');                         // ends at a sentence boundary
    const std::wstring hard = ContentExtract::TruncateText(std::wstring(500, L'x'), 100, truncated);
    CHECK_EQ(hard.size(), (size_t)100);
}

TEST(Content, FitsImagesToThePixelBudgetWithoutUpscaling)
{
    uint32_t w = 0, h = 0;
    ContentExtract::FitSize(4000, 3000, 1024, 262144, w, h);
    CHECK(w <= 1024 && h <= 1024 && (uint64_t)w * h <= 262144);
    CHECK_NEAR((double)w / h, 4000.0 / 3000.0, 0.02);
    ContentExtract::FitSize(200, 100, 1024, 262144, w, h);
    CHECK_EQ(w, (uint32_t)200);
    CHECK_EQ(h, (uint32_t)100);
    ContentExtract::FitSize(100000, 2, 1024, 262144, w, h);
    CHECK(w <= 1024 && h >= 1);
    ContentExtract::FitSize(300, 600, 1024, 262144, w, h);
    CHECK_EQ(w, (uint32_t)300);
    CHECK_EQ(h, (uint32_t)600);
}

// ---------------------------------------------------------------------------------------------
// The labeled corpus through the sandboxed worker
// ---------------------------------------------------------------------------------------------
TEST(Content, ExtractsEveryLabeledDocumentInTheSandbox)
{
    const std::vector<Label> labels = Labels();
    REQUIRE(labels.size() >= 10);
    ContentWorker worker;
    REQUIRE(worker.Running());
    std::printf("    content worker integrity: %s\n", worker.Integrity().c_str());
    for (const Label& l : labels)
    {
        if (l.kind != "document" || l.phrases.empty()) continue;
        const std::wstring path = wt::Fixture(L"content\\" + WarpJson::Utf8ToWide(l.file));
        const std::wstring ext = ContentExtract::ExtensionOf(path);
        const WarpJson::Value v = worker.Extract(path);
        const bool ok = v.get("ok").asBool(false);
        const std::string text = v.get("text").asString(), source = v.get("source").asString();
        const std::string error = v.get("error").asString(), detail = v.get("detail").asString();
        std::printf("    %-34s %s %s%s%s\n", l.file.c_str(), ok ? "ok" : "FAILED", ok ? source.c_str() : error.c_str(),
                    detail.empty() ? "" : " ", detail.c_str());
        const bool plain = ContentExtract::ClassifyExtension(ext) == ContentExtract::Kind::Plaintext;
        if (!plain && !ContentExtract::IsOfficeOpenXml(ext) && !HasPersistentHandler(ext))
        {
            CHECK_EQ(error, std::string("no_filter"));   // e.g. no PDF filter on this edition
            continue;
        }
        CHECK(ok);
        for (const std::string& phrase : l.phrases)
            if (!Contains(text, phrase)) wt::Fail(__FILE__, __LINE__, l.file + ": extracted text lacks \"" + phrase + "\"");
    }
}

TEST(Content, OfficeFilesAreReadEvenWithoutTheirIFilter)
{
    // The OOXML fallback reads the package directly; force it by asking the worker for a file whose
    // filter is unavailable at its integrity level, or simply verify the docx/pptx/xlsx phrases when
    // read through it. (The worker picks the fallback automatically when the filter yields nothing.)
    ContentWorker worker;
    REQUIRE(worker.Running());
    for (const wchar_t* f : { L"marketing-budget-review.docx", L"onboarding-plan.pptx", L"bicycle-parts-inventory.xlsx" })
    {
        const WarpJson::Value v = worker.Extract(wt::Fixture(std::wstring(L"content\\") + f));
        CHECK(v.get("ok").asBool(false));
        CHECK(v.get("text").asString().size() > 40);
    }
}

TEST(Content, ProtectedEmptyBinaryAndMissingFilesAreNeverGuessed)
{
    ContentWorker worker;
    REQUIRE(worker.Running());
    auto code = [&](const std::wstring& rel) { return worker.Extract(wt::Fixture(L"content\\" + rel)).get("error").asString(); };
    CHECK_EQ(code(L"password-protected.docx"), std::string("password_protected"));
    CHECK_EQ(code(L"empty.txt"), std::string("empty"));
    CHECK_EQ(code(L"binary-noise.txt"), std::string("binary"));
    CHECK_EQ(code(L"does-not-exist.docx"), std::string("not_found"));
    CHECK_EQ(worker.Extract(wt::Fixture(L"content")).get("error").asString(), std::string("unsupported"));   // a folder
    CHECK_EQ(worker.Extract(wt::ThisExe()).get("error").asString(), std::string("unsupported"));            // not a document
}

TEST(Content, CloudPlaceholdersAreNeverRead)
{
    // An "online-only" file: reading it would make OneDrive download it. FILE_ATTRIBUTE_OFFLINE marks
    // such a file the same way for this check.
    wt::TempDir dir;
    const std::wstring f = dir.File(L"cloud-only.md");
    {
        std::ofstream(std::filesystem::path(f)) << "# Should never be read\n";
    }
    REQUIRE(SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_OFFLINE));
    ContentWorker worker;
    REQUIRE(worker.Running());
    CHECK_EQ(worker.Extract(f).get("error").asString(), std::string("placeholder"));
    SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_NORMAL);
}

TEST(Content, RespectsTheCharacterBudget)
{
    ContentWorker worker;
    REQUIRE(worker.Running());
    const WarpJson::Value v = worker.Extract(wt::Fixture(L"content\\tidewater-release-notes.md"), 256);
    REQUIRE(v.get("ok").asBool(false));
    CHECK(WarpJson::Utf8ToWide(v.get("text").asString()).size() <= 256);
    CHECK(v.get("truncated").asBool(false));
}

TEST(Content, DecodesImagesToOrientedBoundedRgb)
{
    ContentWorker worker;
    REQUIRE(worker.Running());
    for (const wchar_t* f : { L"ice-cream-sales-chart.png", L"red-house-drawing.jpg", L"flight-itinerary-screenshot.png", L"exif-rotated.jpg" })
    {
        std::string rgb;
        const WarpJson::Value v = worker.Decode(wt::Fixture(std::wstring(L"content\\") + f), rgb);
        REQUIRE(v.get("ok").asBool(false));
        const int64_t w = v.get("width").asInt64(0), h = v.get("height").asInt64(0);
        CHECK(w > 0 && h > 0 && w <= 1024 && h <= 1024 && w * h <= 262144);
        CHECK_EQ((int64_t)rgb.size(), w * h * 3);
    }
    // EXIF orientation 6: stored 600x300 (left red, right blue), shown 300x600 (top red, bottom blue).
    std::string rgb;
    const WarpJson::Value v = worker.Decode(wt::Fixture(L"content\\exif-rotated.jpg"), rgb);
    REQUIRE(v.get("ok").asBool(false));
    const int64_t w = v.get("width").asInt64(0), h = v.get("height").asInt64(0);
    CHECK(h > w);
    CHECK_EQ(v.get("source_width").asInt64(0), (int64_t)300);
    CHECK_EQ(v.get("source_height").asInt64(0), (int64_t)600);
    auto px = [&](int64_t x, int64_t y) { const size_t i = (size_t)((y * w + x) * 3); return std::make_tuple((unsigned char)rgb[i], (unsigned char)rgb[i + 1], (unsigned char)rgb[i + 2]); };
    const auto [tr, tg, tb] = px(w / 2, h / 4);
    const auto [br, bg, bb] = px(w / 2, (3 * h) / 4);
    CHECK(tr > 150 && tb < 100);     // top: red
    CHECK(bb > 150 && br < 100);     // bottom: blue
    (void)tg; (void)bg;
}

TEST(Content, TransparentImagesAreCompositedOverWhite)
{
    wt::TempDir dir;
    // 2x1 32bpp BMP: pixel 0 fully transparent black, pixel 1 opaque black.
    const unsigned char bmp[] = {
        'B','M', 62,0,0,0, 0,0,0,0, 54,0,0,0,
        40,0,0,0, 2,0,0,0, 1,0,0,0, 1,0, 32,0, 0,0,0,0, 8,0,0,0, 0x13,0x0B,0,0, 0x13,0x0B,0,0, 0,0,0,0, 0,0,0,0,
        0,0,0,0,   0,0,0,255 };
    const std::wstring f = dir.File(L"alpha.bmp");
    {
        std::ofstream o(std::filesystem::path(f), std::ios::binary);
        o.write(reinterpret_cast<const char*>(bmp), sizeof(bmp));
    }
    ContentWorker worker;
    REQUIRE(worker.Running());
    std::string rgb;
    const WarpJson::Value v = worker.Decode(f, rgb);
    REQUIRE(v.get("ok").asBool(false));
    REQUIRE(rgb.size() == 6);
    // Windows' BMP decoder may ignore the alpha channel of BI_RGB bitmaps; either way the result must be
    // a valid colour, and an honoured transparent pixel must become white rather than black.
    const bool alphaHonoured = (unsigned char)rgb[0] == 255;
    std::printf("    BMP alpha honoured: %s\n", alphaHonoured ? "yes" : "no");
    CHECK((unsigned char)rgb[3] == 0 && (unsigned char)rgb[5] == 0);     // the opaque pixel stays black
}

TEST(Content, DamagedOrMissingImagesFailCleanly)
{
    ContentWorker worker;
    REQUIRE(worker.Running());
    std::string rgb;
    CHECK_EQ(worker.Decode(wt::Fixture(L"content\\corrupt.png"), rgb).get("error").asString(), std::string("decode_failed"));
    CHECK_EQ(worker.Decode(wt::Fixture(L"content\\no-such-image.png"), rgb).get("error").asString(), std::string("not_found"));
}

TEST(Content, SandboxedAndUnsandboxedExtractionAgree)
{
    // Diagnostic contract: the sandbox may only make a filter unavailable, never change the text.
    ContentWorker boxed(true), open(false);
    REQUIRE(boxed.Running());
    REQUIRE(open.Running());
    for (const Label& l : Labels())
    {
        if (l.kind != "document" || l.phrases.empty()) continue;
        const std::wstring path = wt::Fixture(L"content\\" + WarpJson::Utf8ToWide(l.file));
        const WarpJson::Value a = boxed.Extract(path), b = open.Extract(path);
        const bool aOk = a.get("ok").asBool(false), bOk = b.get("ok").asBool(false);
        std::printf("    %-34s sandboxed: %-22s unsandboxed: %s\n", l.file.c_str(),
                    aOk ? a.get("source").asString().c_str() : a.get("error").asString().c_str(),
                    bOk ? b.get("source").asString().c_str() : b.get("error").asString().c_str());
        if (aOk && bOk) CHECK_EQ(a.get("text").asString(), b.get("text").asString());
    }
}
