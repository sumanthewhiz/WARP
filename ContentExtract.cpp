#include "framework.h"
#include "ContentExtract.h"
#include "WorkerIpc.h"
#include "Json.h"

#include <filter.h>
#include <filterr.h>
#include <ntquery.h>
#include <propkey.h>
#include <propvarutil.h>
#include <propsys.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <msopc.h>
#include <xmllite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <map>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "query.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "xmllite.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")

using Microsoft::WRL::ComPtr;

namespace
{
    struct ExtInfo { ContentExtract::Kind kind; const char* label; };

    const std::unordered_map<std::wstring, ExtInfo>& ExtTable()
    {
        using K = ContentExtract::Kind;
        static const std::unordered_map<std::wstring, ExtInfo> t = {
            // IFilter documents
            { L".doc", { K::Document, "Word document" } },        { L".docx", { K::Document, "Word document" } },
            { L".docm", { K::Document, "Word document" } },       { L".dot", { K::Document, "Word template" } },
            { L".dotx", { K::Document, "Word template" } },       { L".dotm", { K::Document, "Word template" } },
            { L".rtf", { K::Document, "Rich Text document" } },
            { L".ppt", { K::Document, "PowerPoint presentation" } }, { L".pptx", { K::Document, "PowerPoint presentation" } },
            { L".pptm", { K::Document, "PowerPoint presentation" } }, { L".pps", { K::Document, "PowerPoint slide show" } },
            { L".ppsx", { K::Document, "PowerPoint slide show" } },   { L".potx", { K::Document, "PowerPoint template" } },
            { L".xls", { K::Document, "Excel workbook" } },       { L".xlsx", { K::Document, "Excel workbook" } },
            { L".xlsm", { K::Document, "Excel workbook" } },      { L".xlsb", { K::Document, "Excel workbook" } },
            { L".xltx", { K::Document, "Excel template" } },
            { L".pdf", { K::Document, "PDF document" } },
            { L".odt", { K::Document, "OpenDocument text" } },    { L".ods", { K::Document, "OpenDocument spreadsheet" } },
            { L".odp", { K::Document, "OpenDocument presentation" } },
            { L".htm", { K::Document, "HTML page" } },            { L".html", { K::Document, "HTML page" } },
            { L".mht", { K::Document, "web archive" } },          { L".mhtml", { K::Document, "web archive" } },
            { L".xps", { K::Document, "XPS document" } },         { L".oxps", { K::Document, "XPS document" } },
            // Plain text, read directly
            { L".txt", { K::Plaintext, "text file" } },           { L".text", { K::Plaintext, "text file" } },
            { L".md", { K::Plaintext, "Markdown file" } },        { L".markdown", { K::Plaintext, "Markdown file" } },
            { L".mdown", { K::Plaintext, "Markdown file" } },     { L".rst", { K::Plaintext, "reStructuredText file" } },
            { L".adoc", { K::Plaintext, "AsciiDoc file" } },      { L".tex", { K::Plaintext, "LaTeX file" } },
            { L".log", { K::Plaintext, "log file" } },            { L".csv", { K::Plaintext, "CSV file" } },
            { L".tsv", { K::Plaintext, "TSV file" } },            { L".json", { K::Plaintext, "JSON file" } },
            { L".jsonc", { K::Plaintext, "JSON file" } },         { L".xml", { K::Plaintext, "XML file" } },
            { L".yaml", { K::Plaintext, "YAML file" } },          { L".yml", { K::Plaintext, "YAML file" } },
            { L".toml", { K::Plaintext, "TOML file" } },          { L".ini", { K::Plaintext, "INI file" } },
            { L".cfg", { K::Plaintext, "configuration file" } },  { L".conf", { K::Plaintext, "configuration file" } },
            { L".srt", { K::Plaintext, "subtitle file" } },       { L".vtt", { K::Plaintext, "subtitle file" } },
            { L".c", { K::Plaintext, "C source file" } },         { L".h", { K::Plaintext, "C/C++ header file" } },
            { L".cc", { K::Plaintext, "C++ source file" } },      { L".cpp", { K::Plaintext, "C++ source file" } },
            { L".cxx", { K::Plaintext, "C++ source file" } },     { L".hpp", { K::Plaintext, "C++ header file" } },
            { L".hh", { K::Plaintext, "C++ header file" } },      { L".cs", { K::Plaintext, "C# source file" } },
            { L".vb", { K::Plaintext, "Visual Basic source file" } }, { L".fs", { K::Plaintext, "F# source file" } },
            { L".java", { K::Plaintext, "Java source file" } },   { L".kt", { K::Plaintext, "Kotlin source file" } },
            { L".scala", { K::Plaintext, "Scala source file" } }, { L".go", { K::Plaintext, "Go source file" } },
            { L".rs", { K::Plaintext, "Rust source file" } },     { L".py", { K::Plaintext, "Python source file" } },
            { L".rb", { K::Plaintext, "Ruby source file" } },     { L".php", { K::Plaintext, "PHP source file" } },
            { L".js", { K::Plaintext, "JavaScript source file" } }, { L".mjs", { K::Plaintext, "JavaScript source file" } },
            { L".jsx", { K::Plaintext, "JavaScript source file" } }, { L".ts", { K::Plaintext, "TypeScript source file" } },
            { L".tsx", { K::Plaintext, "TypeScript source file" } }, { L".swift", { K::Plaintext, "Swift source file" } },
            { L".lua", { K::Plaintext, "Lua source file" } },     { L".r", { K::Plaintext, "R source file" } },
            { L".dart", { K::Plaintext, "Dart source file" } },   { L".pl", { K::Plaintext, "Perl source file" } },
            { L".sh", { K::Plaintext, "shell script" } },         { L".ps1", { K::Plaintext, "PowerShell script" } },
            { L".psm1", { K::Plaintext, "PowerShell module" } },  { L".bat", { K::Plaintext, "batch file" } },
            { L".cmd", { K::Plaintext, "batch file" } },          { L".sql", { K::Plaintext, "SQL file" } },
            { L".css", { K::Plaintext, "CSS stylesheet" } },      { L".scss", { K::Plaintext, "SCSS stylesheet" } },
            { L".proto", { K::Plaintext, "Protocol Buffers file" } }, { L".tf", { K::Plaintext, "Terraform file" } },
            { L".bicep", { K::Plaintext, "Bicep file" } },        { L".cmake", { K::Plaintext, "CMake file" } },
            { L".gradle", { K::Plaintext, "Gradle build file" } },
            // Images (decoded with WIC; anything without an installed codec reports unsupported)
            { L".jpg", { K::Image, "JPEG image" } },  { L".jpeg", { K::Image, "JPEG image" } }, { L".jpe", { K::Image, "JPEG image" } },
            { L".jfif", { K::Image, "JPEG image" } }, { L".png", { K::Image, "PNG image" } },   { L".gif", { K::Image, "GIF image" } },
            { L".bmp", { K::Image, "bitmap image" } }, { L".dib", { K::Image, "bitmap image" } }, { L".tif", { K::Image, "TIFF image" } },
            { L".tiff", { K::Image, "TIFF image" } }, { L".webp", { K::Image, "WebP image" } }, { L".heic", { K::Image, "HEIC photo" } },
            { L".heif", { K::Image, "HEIF photo" } }, { L".avif", { K::Image, "AVIF image" } }, { L".ico", { K::Image, "icon" } },
            { L".jxr", { K::Image, "JPEG XR image" } }, { L".wdp", { K::Image, "JPEG XR image" } }, { L".dng", { K::Image, "raw photo" } },
            { L".cr2", { K::Image, "raw photo" } },   { L".cr3", { K::Image, "raw photo" } },   { L".nef", { K::Image, "raw photo" } },
            { L".arw", { K::Image, "raw photo" } },   { L".orf", { K::Image, "raw photo" } },   { L".rw2", { K::Image, "raw photo" } },
        };
        return t;
    }

    std::wstring Lower(std::wstring s)
    {
        for (auto& c : s) c = (wchar_t)std::towlower(c);
        return s;
    }

    bool IsZeroWidth(wchar_t c)
    {
        return c == 0x200B || c == 0x200C || c == 0x200D || c == 0x2060 || c == 0xFEFF || c == 0x00AD;
    }

    // ---- worker helpers ----
    std::string Hr(HRESULT hr)
    {
        char b[16];
        sprintf_s(b, "0x%08lX", (unsigned long)hr);
        return b;
    }

    struct TextResult
    {
        bool ok = false;
        std::wstring text;
        std::wstring title;
        std::string source, encoding, error, detail;
    };

    bool IsPlaceholder(DWORD attrs)
    {
        return (attrs & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0;
    }

    // Checks the file before any reader touches it (exists, not a directory, not a cloud placeholder, size cap).
    bool Precheck(const std::wstring& path, uint64_t maxBytes, std::string& error, std::string& detail, uint64_t* sizeOut = nullptr)
    {
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        {
            const DWORD e = GetLastError();
            error = (e == ERROR_ACCESS_DENIED) ? "access_denied" : "not_found";
            detail = std::to_string(e);
            return false;
        }
        if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { error = "unsupported"; detail = "directory"; return false; }
        if (IsPlaceholder(fad.dwFileAttributes)) { error = "placeholder"; detail = "cloud file is not available offline"; return false; }
        const uint64_t size = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        if (sizeOut) *sizeOut = size;
        if (size == 0) { error = "empty"; return false; }
        if (size > maxBytes) { error = "too_large"; detail = std::to_string(size); return false; }
        return true;
    }

    // The IFilter class registered for an extension: HKCR\<ext>\PersistentHandler ->
    // HKCR\CLSID\<handler>\PersistentAddinsRegistered\{IID_IFilter} -> filter CLSID.
    bool RegisteredFilterClsid(const std::wstring& ext, CLSID& clsid)
    {
        wchar_t handler[64] = {};
        LONG cb = sizeof(handler);
        if (ext.empty() || RegQueryValueW(HKEY_CLASSES_ROOT, (ext + L"\\PersistentHandler").c_str(), handler, &cb) != ERROR_SUCCESS)
            return false;
        wchar_t filter[64] = {};
        cb = sizeof(filter);
        const std::wstring key = std::wstring(L"CLSID\\") + handler + L"\\PersistentAddinsRegistered\\{89BCB740-6119-101A-BCB7-00DD010655AF}";
        if (RegQueryValueW(HKEY_CLASSES_ROOT, key.c_str(), filter, &cb) != ERROR_SUCCESS) return false;
        return SUCCEEDED(CLSIDFromString(filter, &clsid));
    }

    // LoadIFilter initializes filters only through IPersistFile. Modern filters (e.g. the in-box PDF
    // filter) are initialized with a stream, the way the Windows Search filter host does it.
    HRESULT LoadFilterWithStream(const std::wstring& path, ComPtr<IFilter>& out)
    {
        CLSID clsid = {};
        if (!RegisteredFilterClsid(ContentExtract::ExtensionOf(path), clsid)) return REGDB_E_CLASSNOTREG;
        ComPtr<IFilter> filter;
        HRESULT hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&filter));
        if (FAILED(hr)) return hr;
        ComPtr<IStream> stream;
        hr = SHCreateStreamOnFileEx(path.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &stream);
        if (FAILED(hr)) return hr;
        ComPtr<IInitializeWithStream> withStream;
        ComPtr<IPersistStream> persistStream;
        ComPtr<IPersistFile> persistFile;
        if (SUCCEEDED(filter.As(&withStream))) hr = withStream->Initialize(stream.Get(), STGM_READ);
        else if (SUCCEEDED(filter.As(&persistStream))) hr = persistStream->Load(stream.Get());
        else if (SUCCEEDED(filter.As(&persistFile))) hr = persistFile->Load(path.c_str(), STGM_READ | STGM_SHARE_DENY_NONE);
        else hr = E_NOINTERFACE;
        if (SUCCEEDED(hr)) out = filter;
        return hr;
    }

    TextResult ExtractIFilter(const std::wstring& path, size_t budget)
    {
        TextResult r;
        r.source = "ifilter";
        ComPtr<IFilter> filter;
        HRESULT hr = LoadIFilter(path.c_str(), nullptr, reinterpret_cast<void**>(filter.GetAddressOf()));
        if (FAILED(hr) || !filter)
        {
            filter.Reset();
            const HRESULT viaStream = LoadFilterWithStream(path, filter);
            if (FAILED(viaStream) || !filter)
            {
                r.error = viaStream == REGDB_E_CLASSNOTREG ? "no_filter" : "read_failed";
                r.detail = Hr(hr) + "/" + Hr(viaStream);
                return r;
            }
        }
        ULONG flags = 0;
        hr = filter->Init(IFILTER_INIT_CANON_PARAGRAPHS | IFILTER_INIT_HARD_LINE_BREAKS | IFILTER_INIT_CANON_HYPHENS |
                          IFILTER_INIT_CANON_SPACES | IFILTER_INIT_APPLY_INDEX_ATTRIBUTES | IFILTER_INIT_INDEXING_ONLY,
                          0, nullptr, &flags);
        if (FAILED(hr))
        {
            r.error = hr == FILTER_E_PASSWORD ? "password_protected" : (hr == FILTER_E_ACCESS ? "access_denied" : "read_failed");
            r.detail = Hr(hr);
            return r;
        }
        std::vector<wchar_t> buf(8192);
        for (int chunks = 0; chunks < 200000 && r.text.size() < budget; ++chunks)
        {
            STAT_CHUNK stat = {};
            hr = filter->GetChunk(&stat);
            if (hr == FILTER_E_END_OF_CHUNKS) break;
            if (hr == FILTER_E_EMBEDDING_UNAVAILABLE || hr == FILTER_E_LINK_UNAVAILABLE) continue;
            if (FAILED(hr))
            {
                if (hr == FILTER_E_PASSWORD) { r.error = "password_protected"; r.detail = Hr(hr); return r; }
                if (r.text.empty()) { r.error = hr == FILTER_E_ACCESS ? "access_denied" : "read_failed"; r.detail = Hr(hr); return r; }
                break;   // keep what was read before the failure
            }
            if (stat.flags & CHUNK_TEXT)
            {
                if (!r.text.empty() && stat.breakType != CHUNK_NO_BREAK)
                    r.text.push_back(stat.breakType == CHUNK_EOW ? L' ' : L'\n');
                for (int pieces = 0; pieces < 100000 && r.text.size() < budget; ++pieces)
                {
                    ULONG cwc = (ULONG)buf.size() - 1;
                    HRESULT ht = filter->GetText(&cwc, buf.data());
                    if (ht == FILTER_E_NO_MORE_TEXT || FAILED(ht)) break;
                    r.text.append(buf.data(), (std::min<ULONG>)(cwc, (ULONG)buf.size() - 1));
                    if (ht == FILTER_S_LAST_TEXT) break;
                }
            }
            else if (stat.flags & CHUNK_VALUE)
            {
                PROPVARIANT* pv = nullptr;
                if (SUCCEEDED(filter->GetValue(&pv)) && pv)
                {
                    if (r.title.empty() && stat.attribute.psProperty.ulKind == PRSPEC_PROPID &&
                        IsEqualGUID(stat.attribute.guidPropSet, PKEY_Title.fmtid) && stat.attribute.psProperty.propid == PKEY_Title.pid)
                    {
                        wchar_t t[512] = {};
                        if (SUCCEEDED(PropVariantToString(*pv, t, ARRAYSIZE(t)))) r.title = t;
                    }
                    PropVariantClear(pv);
                    CoTaskMemFree(pv);
                }
            }
        }
        r.ok = true;
        return r;
    }

    // Office Open XML without a registered IFilter: read text runs straight from the package.
    void AppendXmlText(IStream* stream, std::wstring& out, size_t budget)
    {
        ComPtr<IXmlReader> reader;
        if (FAILED(CreateXmlReader(__uuidof(IXmlReader), reinterpret_cast<void**>(reader.GetAddressOf()), nullptr))) return;
        reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit);
        reader->SetProperty(XmlReaderProperty_MaxElementDepth, 256);
        if (FAILED(reader->SetInput(stream))) return;
        XmlNodeType node;
        int textDepth = 0;
        while (out.size() < budget && reader->Read(&node) == S_OK)
        {
            if (node == XmlNodeType_Element || node == XmlNodeType_EndElement)
            {
                const wchar_t* local = nullptr;
                reader->GetLocalName(&local, nullptr);
                if (!local) continue;
                const bool isText = wcscmp(local, L"t") == 0;
                const bool isBreak = wcscmp(local, L"p") == 0 || wcscmp(local, L"si") == 0 || wcscmp(local, L"br") == 0 ||
                                     wcscmp(local, L"tab") == 0;
                if (node == XmlNodeType_Element)
                {
                    if (isText && !reader->IsEmptyElement()) ++textDepth;
                    if (wcscmp(local, L"tab") == 0) out.push_back(L' ');
                }
                else
                {
                    if (isText && textDepth > 0) --textDepth;
                    if (isBreak && !out.empty() && out.back() != L'\n') out.push_back(L'\n');
                }
            }
            else if ((node == XmlNodeType_Text || node == XmlNodeType_Whitespace || node == XmlNodeType_CDATA) && textDepth > 0)
            {
                const wchar_t* v = nullptr;
                UINT len = 0;
                if (SUCCEEDED(reader->GetValue(&v, &len)) && v) out.append(v, len);
            }
        }
    }

    TextResult ExtractOpc(const std::wstring& path, size_t budget)
    {
        TextResult r;
        r.source = "ooxml";
        ComPtr<IOpcFactory> factory;
        HRESULT hr = CoCreateInstance(__uuidof(OpcFactory), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (FAILED(hr)) { r.error = "read_failed"; r.detail = Hr(hr); return r; }
        ComPtr<IStream> file;
        hr = factory->CreateStreamOnFile(path.c_str(), OPC_STREAM_IO_READ, nullptr, FILE_ATTRIBUTE_NORMAL, &file);
        if (FAILED(hr)) { r.error = "read_failed"; r.detail = Hr(hr); return r; }
        ComPtr<IOpcPackage> package;
        hr = factory->ReadPackageFromStream(file.Get(), OPC_READ_DEFAULT, &package);
        if (FAILED(hr)) { r.error = "read_failed"; r.detail = Hr(hr); return r; }
        ComPtr<IOpcPartSet> parts;
        ComPtr<IOpcPartEnumerator> it;
        if (FAILED(package->GetPartSet(&parts)) || FAILED(parts->GetEnumerator(&it))) { r.error = "read_failed"; return r; }
        // Ordered part list: Word body, slides by number, the shared-strings table, then worksheets (their
        // inline strings: files written by tools such as openpyxl have no shared-strings table).
        std::map<std::pair<int, int>, ComPtr<IOpcPart>> ordered;
        BOOL has = FALSE;
        while (SUCCEEDED(it->MoveNext(&has)) && has)
        {
            ComPtr<IOpcPart> part;
            ComPtr<IOpcPartUri> uri;
            if (FAILED(it->GetCurrent(&part)) || FAILED(part->GetName(&uri))) continue;
            BSTR s = nullptr;
            if (FAILED(uri->GetDisplayUri(&s)) || !s) continue;
            std::wstring name = Lower(s);
            SysFreeString(s);
            int number = 0;
            if (name == L"/word/document.xml") ordered[{ 0, 0 }] = part;
            else if (swscanf_s(name.c_str(), L"/ppt/slides/slide%d.xml", &number) == 1) ordered[{ 1, number }] = part;
            else if (name == L"/xl/sharedstrings.xml") ordered[{ 2, 0 }] = part;
            else if (swscanf_s(name.c_str(), L"/xl/worksheets/sheet%d.xml", &number) == 1) ordered[{ 3, number }] = part;
            else if (name.rfind(L"/word/footnotes.xml", 0) == 0) ordered[{ 4, 0 }] = part;
        }
        for (auto& kv : ordered)
        {
            if (r.text.size() >= budget) break;
            ComPtr<IStream> stream;
            if (SUCCEEDED(kv.second->GetContentStream(&stream)))
            {
                AppendXmlText(stream.Get(), r.text, budget);
                if (!r.text.empty() && r.text.back() != L'\n') r.text.push_back(L'\n');
            }
        }
        r.ok = true;
        return r;
    }

    TextResult ReadPlain(const std::wstring& path, size_t budget)
    {
        TextResult r;
        r.source = "plaintext";
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            const DWORD e = GetLastError();
            r.error = e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION ? "access_denied" : "read_failed";
            r.detail = std::to_string(e);
            return r;
        }
        // Enough bytes for `budget` characters in any supported encoding, plus slack for normalization.
        const size_t want = (std::min<size_t>)((budget + 1024) * 4, 1u << 20);
        std::string bytes(want, '\0');
        size_t got = 0;
        while (got < want)
        {
            DWORD n = 0;
            if (!ReadFile(h, &bytes[got], (DWORD)(want - got), &n, nullptr) || n == 0) break;
            got += n;
        }
        LARGE_INTEGER size = {};
        GetFileSizeEx(h, &size);
        CloseHandle(h);
        bytes.resize(got);
        if (!ContentExtract::DecodeText(bytes, r.text, r.encoding, (uint64_t)size.QuadPart > got))
        {
            r.error = "binary";
            return r;
        }
        r.ok = true;
        return r;
    }

    // Returns the decoded, oriented, white-composited RGB24 image scaled to the pixel budget.
    bool DecodeImage(const std::wstring& path, uint32_t maxSide, uint32_t maxPixels, std::string& rgb, uint32_t& w, uint32_t& h,
                     uint32_t& srcW, uint32_t& srcH, std::string& container, std::string& error, std::string& detail)
    {
        ComPtr<IWICImagingFactory> factory;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (FAILED(hr)) { error = "read_failed"; detail = Hr(hr); return false; }
        ComPtr<IWICBitmapDecoder> decoder;
        hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
        if (FAILED(hr))
        {
            // No decoder accepted the file. For formats Windows always decodes (BMP, GIF, ICO, JPEG, PNG,
            // TIFF, JPEG XR, DDS) the file itself is damaged; otherwise the codec (e.g. HEIF, RAW) is missing.
            static const wchar_t* const kInBox[] = { L".bmp", L".dib", L".gif", L".ico", L".jpg", L".jpeg", L".jpe", L".jfif",
                                                     L".png", L".tif", L".tiff", L".wdp", L".jxr", L".dds" };
            const std::wstring ext = ContentExtract::ExtensionOf(path);
            bool inBox = false;
            for (const wchar_t* e : kInBox) inBox = inBox || ext == e;
            if (hr == WINCODEC_ERR_COMPONENTNOTFOUND || hr == WINCODEC_ERR_UNKNOWNIMAGEFORMAT)
                error = inBox ? "decode_failed" : "no_codec";
            else
                error = hr == E_ACCESSDENIED ? "access_denied" : "decode_failed";
            detail = Hr(hr);
            return false;
        }
        GUID fmt = {};
        if (SUCCEEDED(decoder->GetContainerFormat(&fmt)))
        {
            if (IsEqualGUID(fmt, GUID_ContainerFormatJpeg)) container = "jpeg";
            else if (IsEqualGUID(fmt, GUID_ContainerFormatPng)) container = "png";
            else if (IsEqualGUID(fmt, GUID_ContainerFormatGif)) container = "gif";
            else if (IsEqualGUID(fmt, GUID_ContainerFormatBmp)) container = "bmp";
            else if (IsEqualGUID(fmt, GUID_ContainerFormatTiff)) container = "tiff";
            else if (IsEqualGUID(fmt, GUID_ContainerFormatWebp)) container = "webp";
            else if (IsEqualGUID(fmt, GUID_ContainerFormatHeif)) container = "heif";
            else container = "other";
        }
        ComPtr<IWICBitmapFrameDecode> frame;
        hr = decoder->GetFrame(0, &frame);
        if (FAILED(hr)) { error = "read_failed"; detail = Hr(hr); return false; }
        UINT fw = 0, fh = 0;
        if (FAILED(frame->GetSize(&fw, &fh)) || !fw || !fh) { error = "read_failed"; return false; }
        if ((uint64_t)fw * fh > 400000000ull) { error = "too_large"; detail = std::to_string(fw) + "x" + std::to_string(fh); return false; }
        srcW = fw;
        srcH = fh;

        WICBitmapTransformOptions rotate = WICBitmapTransformRotate0;
        ComPtr<IWICMetadataQueryReader> meta;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&meta)) && meta)
        {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(meta->GetMetadataByName(L"System.Photo.Orientation", &pv)) && pv.vt == VT_UI2)
            {
                switch (pv.uiVal)
                {
                case 2: rotate = WICBitmapTransformFlipHorizontal; break;
                case 3: rotate = WICBitmapTransformRotate180; break;
                case 4: rotate = WICBitmapTransformFlipVertical; break;
                case 5: rotate = (WICBitmapTransformOptions)(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal); break;
                case 6: rotate = WICBitmapTransformRotate90; break;
                case 7: rotate = (WICBitmapTransformOptions)(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal); break;
                case 8: rotate = WICBitmapTransformRotate270; break;
                default: break;
                }
            }
            PropVariantClear(&pv);
        }

        // Report the size the image is shown at: EXIF orientations 5-8 turn it by 90 degrees.
        if ((rotate & 1) != 0) std::swap(srcW, srcH);

        uint32_t sw = 0, sh = 0;
        ContentExtract::FitSize(fw, fh, maxSide, maxPixels, sw, sh);
        ComPtr<IWICBitmapSource> source = frame;
        if (sw != fw || sh != fh)
        {
            ComPtr<IWICBitmapScaler> scaler;
            if (FAILED(factory->CreateBitmapScaler(&scaler)) || FAILED(scaler->Initialize(source.Get(), sw, sh, WICBitmapInterpolationModeFant)))
            {
                error = "read_failed";
                return false;
            }
            source = scaler;
        }
        if (rotate != WICBitmapTransformRotate0)
        {
            ComPtr<IWICBitmapFlipRotator> rot;
            if (SUCCEEDED(factory->CreateBitmapFlipRotator(&rot)) && SUCCEEDED(rot->Initialize(source.Get(), rotate))) source = rot;
        }
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(factory->CreateFormatConverter(&conv)) ||
            FAILED(conv->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        {
            error = "read_failed";
            return false;
        }
        UINT cw = 0, ch = 0;
        conv->GetSize(&cw, &ch);
        std::vector<BYTE> bgra((size_t)cw * ch * 4);
        hr = conv->CopyPixels(nullptr, cw * 4, (UINT)bgra.size(), bgra.data());
        if (FAILED(hr)) { error = "read_failed"; detail = Hr(hr); return false; }
        rgb.resize((size_t)cw * ch * 3);
        for (size_t i = 0, j = 0; i < bgra.size(); i += 4, j += 3)
        {
            const unsigned a = bgra[i + 3];
            // Premultiplied over white: c + (255 - a).
            rgb[j] = (char)(std::min)(255u, (unsigned)bgra[i + 2] + (255u - a));
            rgb[j + 1] = (char)(std::min)(255u, (unsigned)bgra[i + 1] + (255u - a));
            rgb[j + 2] = (char)(std::min)(255u, (unsigned)bgra[i] + (255u - a));
        }
        w = cw;
        h = ch;
        return true;
    }

    std::string ErrorHeader(const std::string& error, const std::string& detail)
    {
        std::string out;
        WarpJson::Writer w(out);
        w.BeginObject().KV("ok", false).KV("error", error);
        if (!detail.empty()) w.KV("detail", detail);
        w.EndObject();
        return out;
    }

    WorkerIpc::Frame HandleExtractText(const WarpJson::Value& req)
    {
        WorkerIpc::Frame resp;
        const std::wstring path = WarpJson::Utf8ToWide(req.get("path").asString());
        const size_t maxChars = (size_t)(std::max<int64_t>)(256, (std::min<int64_t>)(req.get("max_chars").asInt64(4000), 64000));
        const uint64_t maxBytes = (uint64_t)(std::max<int64_t>)(1, req.get("max_bytes").asInt64(256ll << 20));
        std::string error, detail;
        if (path.empty() || !Precheck(path, maxBytes, error, detail))
        {
            resp.header = ErrorHeader(error.empty() ? "bad_request" : error, detail);
            return resp;
        }
        const std::wstring ext = ContentExtract::ExtensionOf(path);
        const ContentExtract::Kind kind = ContentExtract::ClassifyExtension(ext);
        const size_t budget = maxChars * 2 + 512;   // raw characters before normalization
        // An encrypted Office Open XML file (password to open, or rights-managed) is an OLE compound
        // file wrapping the encrypted package: report it without handing it to any filter.
        if (ContentExtract::IsOfficeOpenXml(ext) && ContentExtract::IsCompoundFile(path))
        {
            resp.header = ErrorHeader("password_protected", "encrypted package");
            return resp;
        }
        TextResult r;
        if (kind == ContentExtract::Kind::Plaintext) r = ReadPlain(path, budget);
        else if (kind == ContentExtract::Kind::Document)
        {
            r = ExtractIFilter(path, budget);
            const bool blank = r.ok && ContentExtract::NormalizeText(r.text).empty();
            if (ContentExtract::IsOfficeOpenXml(ext) && (!r.ok || blank) && r.error != "password_protected")
            {
                TextResult o = ExtractOpc(path, budget);
                if (o.ok && !ContentExtract::NormalizeText(o.text).empty()) { o.title = r.title; r = o; }
            }
        }
        else
        {
            resp.header = ErrorHeader("unsupported", "");
            return resp;
        }
        if (!r.ok)
        {
            resp.header = ErrorHeader(r.error.empty() ? "read_failed" : r.error, r.detail);
            return resp;
        }
        bool truncated = false;
        std::wstring text = ContentExtract::TruncateText(ContentExtract::NormalizeText(r.text), maxChars, truncated);
        if (text.empty())
        {
            resp.header = ErrorHeader("empty", r.source);
            return resp;
        }
        WarpJson::Writer w(resp.header);
        w.BeginObject().KV("ok", true).KV("source", r.source).KV("text", text).KV("chars", (int64_t)text.size()).KV("truncated", truncated);
        if (!r.encoding.empty()) w.KV("encoding", r.encoding);
        if (!r.title.empty()) w.KV("title", ContentExtract::NormalizeText(r.title));
        w.EndObject();
        return resp;
    }

    WorkerIpc::Frame HandleDecodeImage(const WarpJson::Value& req)
    {
        WorkerIpc::Frame resp;
        const std::wstring path = WarpJson::Utf8ToWide(req.get("path").asString());
        const uint32_t maxSide = (uint32_t)(std::max<int64_t>)(32, (std::min<int64_t>)(req.get("max_side").asInt64(1024), 4096));
        const uint32_t maxPixels = (uint32_t)(std::max<int64_t>)(1024, (std::min<int64_t>)(req.get("max_pixels").asInt64(262144), 4194304));
        const uint64_t maxBytes = (uint64_t)(std::max<int64_t>)(1, req.get("max_bytes").asInt64(256ll << 20));
        std::string error, detail;
        if (path.empty() || !Precheck(path, maxBytes, error, detail))
        {
            resp.header = ErrorHeader(error.empty() ? "bad_request" : error, detail);
            return resp;
        }
        uint32_t w = 0, h = 0, sw = 0, sh = 0;
        std::string container;
        if (!DecodeImage(path, maxSide, maxPixels, resp.payload, w, h, sw, sh, container, error, detail))
        {
            resp.payload.clear();
            resp.header = ErrorHeader(error, detail);
            return resp;
        }
        WarpJson::Writer jw(resp.header);
        jw.BeginObject().KV("ok", true).KV("width", (int64_t)w).KV("height", (int64_t)h).KV("source_width", (int64_t)sw)
          .KV("source_height", (int64_t)sh).KV("container", container).EndObject();
        return resp;
    }
}

namespace ContentExtract
{
    std::wstring ExtensionOf(const std::wstring& path)
    {
        const size_t slash = path.find_last_of(L"\\/");
        const size_t dot = path.find_last_of(L'.');
        if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash) || dot + 1 >= path.size()) return std::wstring();
        return Lower(path.substr(dot));
    }

    Kind ClassifyExtension(const std::wstring& extIn)
    {
        std::wstring ext = Lower(extIn);
        if (!ext.empty() && ext[0] != L'.') ext.insert(ext.begin(), L'.');
        auto it = ExtTable().find(ext);
        return it == ExtTable().end() ? Kind::None : it->second.kind;
    }

    Kind ClassifyPath(const std::wstring& path) { return ClassifyExtension(ExtensionOf(path)); }

    std::string TypeLabel(const std::wstring& extIn)
    {
        std::wstring ext = Lower(extIn);
        if (!ext.empty() && ext[0] != L'.') ext.insert(ext.begin(), L'.');
        auto it = ExtTable().find(ext);
        return it == ExtTable().end() ? std::string("file") : std::string(it->second.label);
    }

    // OLE compound file signature (D0 CF 11 E0 A1 B1 1A E1).
    bool IsCompoundFile(const std::wstring& path)
    {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        unsigned char sig[8] = {};
        DWORD n = 0;
        const bool ok = ReadFile(h, sig, sizeof(sig), &n, nullptr) && n == sizeof(sig);
        CloseHandle(h);
        static const unsigned char kOle[8] = { 0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1 };
        return ok && memcmp(sig, kOle, sizeof(sig)) == 0;
    }

    bool IsOfficeOpenXml(const std::wstring& extIn)
    {
        const std::wstring ext = Lower(extIn);
        static const wchar_t* ooxml[] = { L".docx", L".docm", L".dotx", L".dotm", L".pptx", L".pptm", L".ppsx", L".potx",
                                          L".xlsx", L".xlsm", L".xltx" };
        for (const wchar_t* e : ooxml) if (ext == e) return true;
        return false;
    }

    bool DecodeText(const std::string& bytesIn, std::wstring& out, std::string& encoding, bool truncated)
    {
        out.clear();
        encoding.clear();
        const unsigned char* base = reinterpret_cast<const unsigned char*>(bytesIn.data());
        const size_t total = bytesIn.size();
        auto utf16 = [&](size_t start, bool bigEndian)
        {
            const size_t count = (total - start) / 2;
            out.resize(count);
            for (size_t i = 0; i < count; ++i)
            {
                const unsigned char lo = base[start + i * 2 + (bigEndian ? 1 : 0)], hi = base[start + i * 2 + (bigEndian ? 0 : 1)];
                out[i] = (wchar_t)(lo | (hi << 8));
            }
            // A surrogate pair cut off at the end of a truncated prefix.
            if (truncated && !out.empty() && out.back() >= 0xD800 && out.back() <= 0xDBFF) out.pop_back();
            for (wchar_t& c : out) if (c == 0) c = L' ';
            encoding = bigEndian ? "utf-16be" : "utf-16le";
            return true;
        };
        size_t offset = 0;
        if (total >= 3 && base[0] == 0xEF && base[1] == 0xBB && base[2] == 0xBF) { offset = 3; encoding = "utf-8"; }
        else if (total >= 2 && base[0] == 0xFF && base[1] == 0xFE) return utf16(2, false);
        else if (total >= 2 && base[0] == 0xFE && base[1] == 0xFF) return utf16(2, true);
        else
        {
            // BOM-less UTF-16 (mostly-ASCII text has a zero in every other byte); other NULs = binary.
            size_t odd = 0, even = 0;
            const size_t sample = (std::min<size_t>)(total, 8192);
            for (size_t i = 0; i < sample; ++i)
                if (base[i] == 0) { if (i & 1) ++odd; else ++even; }
            if (odd + even)
            {
                if (odd * 10 >= sample * 3 && even * 20 < sample) return utf16(0, false);
                if (even * 10 >= sample * 3 && odd * 20 < sample) return utf16(0, true);
                return false;
            }
        }
        const unsigned char* b = base + offset;
        size_t n = total - offset;
        if (n == 0) { encoding = "utf-8"; return true; }
        // Drop an incomplete UTF-8 sequence at the end of a truncated prefix.
        if (truncated)
        {
            size_t k = n, back = 0;
            while (k > 0 && back < 4 && (b[k - 1] & 0xC0) == 0x80) { --k; ++back; }
            if (k > 0 && (b[k - 1] & 0x80))
            {
                const unsigned char lead = b[k - 1];
                const size_t need = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 1;
                if (back + 1 < need) n = k - 1;
            }
        }
        for (size_t i = 0; i < n; ++i) if (b[i] == 0) return false;
        if (n == 0) { encoding = "utf-8"; return true; }
        int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(b), (int)n, nullptr, 0);
        if (wn > 0)
        {
            out.resize((size_t)wn);
            MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(b), (int)n, &out[0], wn);
            encoding = "utf-8";
            return true;
        }
        const UINT cp = encoding == "utf-8" ? CP_UTF8 : CP_ACP;   // a UTF-8 BOM with invalid bytes decodes leniently
        wn = MultiByteToWideChar(cp, 0, reinterpret_cast<const char*>(b), (int)n, nullptr, 0);
        out.resize((size_t)(std::max)(wn, 0));
        if (wn > 0) MultiByteToWideChar(cp, 0, reinterpret_cast<const char*>(b), (int)n, &out[0], wn);
        if (encoding.empty()) encoding = "ansi";
        return true;
    }
    std::wstring NormalizeText(const std::wstring& in)
    {
        std::wstring out;
        out.reserve(in.size());
        int newlines = 0;
        bool space = false;
        for (size_t i = 0; i < in.size(); ++i)
        {
            wchar_t c = in[i];
            if (c == L'\r') { if (i + 1 < in.size() && in[i + 1] == L'\n') continue; c = L'\n'; }
            if (c == 0x0B || c == 0x0C || c == 0x2028 || c == 0x2029 || c == 0x85) c = L'\n';
            if (IsZeroWidth(c)) continue;
            if (c == L'\n')
            {
                while (!out.empty() && out.back() == L' ') out.pop_back();
                space = false;
                if (out.empty()) continue;
                if (++newlines <= 2) out.push_back(L'\n');
                continue;
            }
            if (c == L'\t' || c == L' ' || c == 0xA0 || c == 0x3000 || (c >= 0x2000 && c <= 0x200A))
            {
                if (!out.empty() && out.back() != L'\n') space = true;
                continue;
            }
            if (c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0) || c == 0xFFFE || c == 0xFFFF) continue;
            if (space) { out.push_back(L' '); space = false; }
            newlines = 0;
            out.push_back(c);
        }
        while (!out.empty() && (out.back() == L'\n' || out.back() == L' ')) out.pop_back();
        return out;
    }

    std::wstring TruncateText(const std::wstring& in, size_t maxChars, bool& truncated)
    {
        truncated = false;
        if (in.size() <= maxChars) return in;
        truncated = true;
        if (maxChars == 0) return std::wstring();
        size_t cut = maxChars;
        if (cut > 0 && in[cut - 1] >= 0xD800 && in[cut - 1] <= 0xDBFF) --cut;   // never split a surrogate pair
        const size_t floor = cut - cut / 4;
        size_t best = std::wstring::npos;
        for (size_t i = cut; i > floor; --i)
            if (in[i - 1] == L'\n' && i - 1 > 0 && in[i - 2] == L'\n') { best = i - 2; break; }
        if (best == std::wstring::npos)
            for (size_t i = cut; i > floor; --i)
                if ((in[i - 1] == L'.' || in[i - 1] == L'!' || in[i - 1] == L'?' || in[i - 1] == 0x3002) && (i == cut || iswspace(in[i]))) { best = i; break; }
        if (best == std::wstring::npos)
            for (size_t i = cut; i > floor; --i)
                if (in[i - 1] == L' ' || in[i - 1] == L'\n') { best = i - 1; break; }
        std::wstring out = in.substr(0, best == std::wstring::npos ? cut : best);
        while (!out.empty() && (out.back() == L' ' || out.back() == L'\n')) out.pop_back();
        return out;
    }

    void FitSize(uint32_t w, uint32_t h, uint32_t maxSide, uint32_t maxPixels, uint32_t& outW, uint32_t& outH)
    {
        if (!w || !h) { outW = outH = 0; return; }
        double scale = 1.0;
        if (maxSide) scale = (std::min)(scale, (double)maxSide / (double)(std::max)(w, h));
        if (maxPixels) scale = (std::min)(scale, std::sqrt((double)maxPixels / ((double)w * (double)h)));
        outW = (std::max)(1u, (uint32_t)(w * scale + 0.5));
        outH = (std::max)(1u, (uint32_t)(h * scale + 0.5));
        if (maxSide) { outW = (std::min)(outW, (std::max)(maxSide, 1u)); outH = (std::min)(outH, (std::max)(maxSide, 1u)); }
        while (maxPixels && (uint64_t)outW * outH > maxPixels && (outW > 1 || outH > 1))
        {
            if (outW >= outH && outW > 1) --outW; else if (outH > 1) --outH;
        }
    }

    int RunWorker(int argc, wchar_t** argv)
    {
        WorkerIpc::WorkerArgs args;
        if (!WorkerIpc::ParseWorkerArgs(argc, argv, args)) return 2;
        WorkerIpc::PrepareWorkerProcess(args);
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 3;
        {
            WorkerIpc::Frame hello;
            WarpJson::Writer w(hello.header);
            w.BeginObject().KV("hello", true).KV("mode", "content").KV("pid", (int64_t)GetCurrentProcessId())
              .KV("integrity", WorkerIpc::CurrentIntegrity()).EndObject();
            if (!WorkerIpc::WriteFrame(args.ipc, hello)) return 4;
        }
        for (;;)
        {
            WorkerIpc::Frame req;
            std::string err;
            if (!WorkerIpc::ReadFrame(args.ipc, req, err)) break;
            WorkerIpc::Frame resp;
            try
            {
                WarpJson::ParseResult pr = WarpJson::Parse(req.header);
                const std::string op = pr.ok ? pr.value.get("op").asString() : std::string();
                if (op == "extract_text") resp = HandleExtractText(pr.value);
                else if (op == "decode_image") resp = HandleDecodeImage(pr.value);
                else if (op == "ping") resp.header = "{\"ok\":true}";
                else resp.header = ErrorHeader("bad_request", op.empty() ? "unparseable request" : "unknown op");
            }
            catch (const std::bad_alloc&) { resp = WorkerIpc::Frame(); resp.header = ErrorHeader("out_of_memory", ""); }
            catch (...) { resp = WorkerIpc::Frame(); resp.header = ErrorHeader("read_failed", "exception"); }
            if (!WorkerIpc::WriteFrame(args.ipc, resp)) break;
        }
        CoUninitialize();
        return 0;
    }
}
