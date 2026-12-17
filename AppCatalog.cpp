#include "framework.h"
#include "AppCatalog.h"
#include "SummaryPrompts.h"
#include "Json.h"
#include "Resource.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>

namespace
{
    struct Catalog
    {
        int version = 0;
        std::vector<AppCatalog::Entry> entries;
        std::unordered_map<std::string, size_t> byExe, byAumid;
    };

    std::mutex g_mtx;
    std::shared_ptr<const Catalog> g_catalog;
    // Catalogs replaced by a later Load stay alive so Entry pointers handed out earlier remain valid.
    std::vector<std::shared_ptr<const Catalog>> g_retired;

    std::shared_ptr<const Catalog> Current()
    {
        std::lock_guard<std::mutex> lock(g_mtx);
        return g_catalog;
    }

    std::string LowerUtf8(const std::wstring& w)
    {
        std::wstring l = w;
        for (auto& c : l) c = (wchar_t)towlower(c);
        return WarpJson::WideToUtf8(l);
    }

    std::string FileName(const std::wstring& path)
    {
        const size_t p = path.find_last_of(L"\\/");
        return LowerUtf8(p == std::wstring::npos ? path : path.substr(p + 1));
    }

    bool IsLowerToken(const std::string& s, const char* extra)
    {
        for (char c : s)
        {
            const unsigned char u = (unsigned char)c;
            if ((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9')) continue;
            if (strchr(extra, c)) continue;
            if (u >= 0x80) continue;   // non-ASCII file names are allowed (already lowercase-compared)
            return false;
        }
        return !s.empty();
    }

    size_t Chars(const std::string& s) { return WarpJson::Utf8ToWide(s).size(); }

    const std::set<std::string>& Categories()
    {
        static const std::set<std::string> c = {
            "browser", "communication", "email", "meetings", "productivity", "office", "notes", "task-management",
            "development", "terminal", "database", "design", "photo", "video", "audio", "media", "gaming", "utility",
            "file-management", "system", "security", "cloud-storage", "remote-access", "virtualization", "networking",
            "reading", "ai", "science", "engineering", "finance", "education", "maps", "social" };
        return c;
    }
}

namespace AppCatalog
{
    std::vector<std::string> CheckEntry(const Entry& e)
    {
        std::vector<std::string> p;
        auto bad = [&](const std::string& what) { p.push_back((e.id.empty() ? std::string("(no id)") : e.id) + ": " + what); };
        if (e.id.size() < 2 || e.id.size() > 64 || !IsLowerToken(e.id, "-")) bad("id must be 2-64 chars of a-z, 0-9 and '-'");
        if (Chars(e.name) < 2 || Chars(e.name) > 80) bad("name must be 2-80 characters");
        if (e.publisher.empty() || Chars(e.publisher) > 80) bad("publisher must be 1-80 characters");
        if (!Categories().count(e.category)) bad("unknown category '" + e.category + "'");
        if (e.role != "app" && e.role != "content" && e.role != "browser" && e.role != "system") bad("role must be app, content, browser or system");
        if (e.exe.empty() && e.aumid.empty()) bad("needs at least one exe or aumid");
        // Lowercase file name; single inner spaces are allowed ("adobe premiere pro.exe").
        for (const std::string& x : e.exe)
            if (x.size() < 5 || x.size() > 64 || x.compare(x.size() - 4, 4, ".exe") != 0 || x.find_first_of("\\/") != std::string::npos ||
                x.front() == ' ' || x[x.size() - 5] == ' ' || x.find("  ") != std::string::npos || !IsLowerToken(x, ".-_+() "))
                bad("bad exe '" + x + "' (lowercase file name ending in .exe)");
        for (const std::string& a : e.aumid)
            if (a.empty() || a.size() > 128 || !IsLowerToken(a, ".-_!"))
                bad("bad aumid '" + a + "' (lowercase AUMID or package family name)");
        const size_t bc = Chars(e.brief), dc = Chars(e.detailed);
        if (bc < 20 || bc > 140 || e.brief.find('\n') != std::string::npos) bad("brief must be one line of 20-140 characters");
        int words = 0;
        bool inWord = false;
        for (char c : e.brief) { const bool w = !isspace((unsigned char)c); if (w && !inWord) ++words; inWord = w; }
        if (words < 4 || words > 22) bad("brief must have 4-22 words");
        if (dc < 80 || dc > 480 || e.detailed.find('\n') != std::string::npos) bad("detailed must be 80-480 characters on one line");
        const int sentences = SummaryPrompts::CountSentences(e.detailed);
        if (sentences < 2 || sentences > 3) bad("detailed must be 2 or 3 sentences (found " + std::to_string(sentences) + ")");
        return p;
    }

    bool Load(const std::string& json, std::vector<std::string>& problems)
    {
        problems.clear();
        WarpJson::ParseResult pr = WarpJson::Parse(json, 16);
        if (!pr.ok || !pr.value.isObject()) { problems.push_back("catalog is not a JSON object: " + pr.error); return false; }
        auto cat = std::make_shared<Catalog>();
        cat->version = (int)pr.value.get("version").asInt64(0);
        if (cat->version < 1) problems.push_back("catalog version must be >= 1");
        const WarpJson::Value& apps = pr.value.get("apps");
        if (!apps.isArray() || apps.size() == 0) problems.push_back("catalog has no apps array");
        std::set<std::string> ids;
        for (const WarpJson::Value& v : apps.items())
        {
            Entry e;
            e.id = v.get("id").asString();
            e.name = v.get("name").asString();
            e.publisher = v.get("publisher").asString();
            e.category = v.get("category").asString();
            e.role = v.get("role").asString();
            e.brief = v.get("brief").asString();
            e.detailed = v.get("detailed").asString();
            for (const std::string& x : v.get("exe").asStringArray()) e.exe.push_back(LowerUtf8(WarpJson::Utf8ToWide(x)));
            for (const std::string& a : v.get("aumid").asStringArray()) e.aumid.push_back(LowerUtf8(WarpJson::Utf8ToWide(a)));
            // An invalid entry is skipped as a whole (never half-indexed); the rest of the catalog stays usable.
            std::vector<std::string> entryProblems = CheckEntry(e);
            if (ids.count(e.id)) entryProblems.push_back(e.id + ": duplicate id");
            for (const std::string& x : e.exe)
                if (cat->byExe.count(x)) entryProblems.push_back(e.id + ": exe '" + x + "' already belongs to another entry");
            for (const std::string& a : e.aumid)
                if (cat->byAumid.count(a)) entryProblems.push_back(e.id + ": aumid '" + a + "' already belongs to another entry");
            if (!entryProblems.empty())
            {
                for (std::string& msg : entryProblems) problems.push_back(std::move(msg));
                continue;
            }
            ids.insert(e.id);
            const size_t index = cat->entries.size();
            for (const std::string& x : e.exe) cat->byExe.emplace(x, index);
            for (const std::string& a : e.aumid) cat->byAumid.emplace(a, index);
            cat->entries.push_back(std::move(e));
        }
        if (cat->entries.empty())
        {
            if (problems.empty()) problems.push_back("catalog has no valid apps");
            return false;
        }
        std::lock_guard<std::mutex> lock(g_mtx);
        if (g_catalog) g_retired.push_back(g_catalog);
        g_catalog = cat;
        return true;
    }

    bool LoadEmbedded(std::vector<std::string>& problems)
    {
        problems.clear();
        HMODULE self = GetModuleHandleW(nullptr);
        HRSRC res = FindResourceW(self, MAKEINTRESOURCEW(IDR_APP_CATALOG), RT_RCDATA);
        HGLOBAL h = res ? LoadResource(self, res) : nullptr;
        const void* data = h ? LockResource(h) : nullptr;
        const DWORD size = res ? SizeofResource(self, res) : 0;
        if (!data || !size) { problems.push_back("embedded app catalog not found"); return false; }
        return Load(std::string(static_cast<const char*>(data), size), problems);
    }

    const Entry* FindByExe(const std::wstring& exePathOrName)
    {
        auto cat = Current();
        if (!cat || exePathOrName.empty()) return nullptr;
        auto it = cat->byExe.find(FileName(exePathOrName));
        // Catalogs are never freed (see g_retired), so the entry outlives this shared_ptr copy.
        return it == cat->byExe.end() ? nullptr : &cat->entries[it->second];
    }

    const Entry* FindByAumid(const std::wstring& aumid)
    {
        auto cat = Current();
        if (!cat || aumid.empty()) return nullptr;
        const std::string a = LowerUtf8(aumid);
        auto it = cat->byAumid.find(a);
        if (it == cat->byAumid.end())
        {
            const size_t bang = a.find('!');
            if (bang != std::string::npos) it = cat->byAumid.find(a.substr(0, bang));
        }
        return it == cat->byAumid.end() ? nullptr : &cat->entries[it->second];
    }

    const Entry* Find(const std::wstring& exePathOrName, const std::wstring& aumid)
    {
        if (const Entry* e = FindByAumid(aumid)) return e;
        return FindByExe(exePathOrName);
    }

    size_t Count()
    {
        auto cat = Current();
        return cat ? cat->entries.size() : 0;
    }

    int Version()
    {
        auto cat = Current();
        return cat ? cat->version : 0;
    }
}
