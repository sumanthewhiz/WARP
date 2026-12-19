// AppContext.cpp - see AppContext.h.
#include "AppContext.h"

#include <algorithm>
#include <cwctype>
#include <set>

namespace
{
    bool IsSpace(wchar_t c)
    {
        return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x00A0 || (c >= 0x2000 && c <= 0x200A) ||
               c == 0x202F || c == 0x205F || c == 0x3000;
    }

    bool IsInvisible(wchar_t c)
    {
        return c < 0x20 || c == 0x7F || (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) ||
               (c >= 0x2066 && c <= 0x2069) || c == 0xFEFF;
    }

    std::wstring Collapse(const std::wstring& s)
    {
        std::wstring out;
        out.reserve(s.size());
        bool space = false;
        for (wchar_t c : s)
        {
            if (IsSpace(c)) { space = !out.empty(); continue; }
            if (IsInvisible(c)) continue;
            if (space) { out.push_back(L' '); space = false; }
            out.push_back(c);
        }
        return out;
    }

    std::wstring Lower(std::wstring s)
    {
        for (wchar_t& c : s) c = (wchar_t)towlower(c);
        return s;
    }

    bool StartsWith(const std::wstring& s, const wchar_t* p)
    {
        const size_t n = wcslen(p);
        return s.size() >= n && s.compare(0, n, p) == 0;
    }

    bool EndsWith(const std::wstring& s, const wchar_t* p)
    {
        const size_t n = wcslen(p);
        return s.size() >= n && s.compare(s.size() - n, n, p) == 0;
    }

    bool AllDigits(const std::wstring& s, size_t from)
    {
        if (from >= s.size()) return false;
        for (size_t i = from; i < s.size(); ++i)
            if (s[i] < L'0' || s[i] > L'9') return false;
        return true;
    }

    // Leading unread counters and markers ("(3) ", "(99+) ", "[2] ", "* ", bullets) and trailing unsaved marks or
    // " (Not Responding)" (a hung window).
    std::wstring StripMarks(std::wstring s)
    {
        for (int guard = 0; guard < 4 && !s.empty(); ++guard)
        {
            size_t i = 0;
            if (s[0] == L'(' || s[0] == L'[')
            {
                const wchar_t close = s[0] == L'(' ? L')' : L']';
                size_t j = 1, digits = 0;
                while (j < s.size() && s[j] >= L'0' && s[j] <= L'9') { ++j; ++digits; }
                if (j < s.size() && s[j] == L'+') ++j;
                if (!digits || digits > 6 || j >= s.size() || s[j] != close) break;
                i = j + 1;
            }
            else if (s[0] == L'*' || s[0] == 0x2022 || s[0] == 0x25CF) i = 1;
            else break;
            while (i < s.size() && s[i] == L' ') ++i;
            if (i >= s.size()) break;
            s.erase(0, i);
        }
        if (EndsWith(Lower(s), L" (not responding)")) s.resize(s.size() - 17);
        while (!s.empty() && (s.back() == L'*' || s.back() == 0x25CF || s.back() == 0x2022 || s.back() == L' ')) s.pop_back();
        return s;
    }

    std::wstring WithoutParenthetical(const std::wstring& s)    // "outlook (classic)" -> "outlook"
    {
        if (s.size() > 3 && s.back() == L')')
        {
            const size_t open = s.rfind(L" (");
            if (open != std::wstring::npos && open > 0) return s.substr(0, open);
        }
        return s;
    }

    // Names the app goes by in its titles, lowercase.
    struct Names
    {
        std::set<std::wstring> identity;

        bool Is(const std::wstring& segment) const
        {
            const std::wstring l = Lower(Collapse(segment));
            if (l.empty()) return false;
            if (identity.count(l)) return true;
            const std::wstring bare = WithoutParenthetical(l);    // "Microsoft Teams (work or school)"
            if (bare != l && identity.count(bare)) return true;
            for (const wchar_t* tail : { L" classic", L" preview", L" beta", L" insiders" })
                if (EndsWith(l, tail) && identity.count(l.substr(0, l.size() - wcslen(tail)))) return true;
            return false;
        }
    };

    Names MakeNames(const AppContext::AppNames& app)
    {
        Names n;
        auto add = [&n](const std::wstring& raw)
        {
            const std::wstring s = Lower(Collapse(raw));
            if (s.size() < 2) return;
            for (const std::wstring& v : { s, WithoutParenthetical(s) })
            {
                n.identity.insert(v);
                if (StartsWith(v, L"microsoft ") && v.size() > 12) n.identity.insert(v.substr(10));   // "Teams"
                else n.identity.insert(L"microsoft " + v);                                         // "Microsoft Outlook"
            }
        };
        add(app.name);
        std::wstring exe = app.exeName;
        const size_t slash = exe.find_last_of(L"\\/");
        if (slash != std::wstring::npos) exe = exe.substr(slash + 1);
        if (EndsWith(Lower(exe), L".exe")) exe.resize(exe.size() - 4);
        add(exe);
        if (StartsWith(Lower(exe), L"ms-")) add(exe.substr(3));                                  // ms-teams -> teams
        return n;
    }

    const wchar_t* const kSeparators[] = { L" | ", L" - ", L" \u2014 ", L" \u2013 ", L" \u00B7 ", L" \u2022 ", L" :: " };

    std::vector<std::wstring> Split(const std::wstring& s, const std::wstring& sep)
    {
        std::vector<std::wstring> parts;
        size_t start = 0;
        for (;;)
        {
            const size_t p = s.find(sep, start);
            parts.push_back(Collapse(s.substr(start, p == std::wstring::npos ? std::wstring::npos : p - start)));
            if (p == std::wstring::npos) break;
            start = p + sep.size();
        }
        return parts;
    }

    std::wstring Join(const std::vector<std::wstring>& parts, const std::wstring& sep)
    {
        std::wstring out;
        for (const std::wstring& p : parts)
        {
            if (!out.empty()) out += sep;
            out += p;
        }
        return out;
    }

    // Mail apps name the kind of an open item after it: "Subject - Message (HTML)", "Weekly sync - Meeting".
    bool MailChrome(const std::wstring& segment, std::wstring* section = nullptr)
    {
        struct Item { const wchar_t* text; const wchar_t* section; };
        static const Item kItems[] = {
            { L"message (html)", L"Message" }, { L"message (plain text)", L"Message" }, { L"message (rich text)", L"Message" },
            { L"message", L"Message" }, { L"meeting", L"Meeting" }, { L"meeting occurrence", L"Meeting" },
            { L"meeting series", L"Meeting" }, { L"appointment", L"Appointment" }, { L"appointment occurrence", L"Appointment" },
            { L"appointment series", L"Appointment" }, { L"event", L"Event" }, { L"contact", L"Contact" }, { L"task", L"Task" },
        };
        const std::wstring l = Lower(segment);
        for (const Item& i : kItems)
            if (l == i.text)
            {
                if (section) *section = i.section;
                return true;
            }
        return false;
    }

    // Window states that say nothing about what is shown.
    bool IsNoise(const std::wstring& lower)
    {
        static const std::set<std::wstring> kNoise = {
            L"compatibility mode", L"read-only", L"read only", L"protected view", L"autosaved", L"saved", L"unsaved",
            L"saving...", L"saving\u2026", L"not responding", L"saved to this pc",
        };
        return kNoise.count(lower) != 0;
    }

    bool IsEmailAddress(const std::wstring& s)
    {
        if (s.find(L' ') != std::wstring::npos) return false;
        const size_t at = s.find(L'@');
        return at != std::wstring::npos && at > 0 && s.find(L'.', at + 2) != std::wstring::npos;
    }

    // Titles that name nothing in particular: "Untitled", "New tab", "Document1", "Book2", "new 1", "Untitled-3".
    bool IsGeneric(const std::wstring& lower)
    {
        static const std::set<std::wstring> kWords = {
            L"untitled", L"new tab", L"home", L"start", L"welcome", L"loading", L"loading...", L"loading\u2026", L"new",
            L"blank", L"new document", L"document", L"start page", L"getting started", L"get started", L"new window",
            L"main window",
        };
        if (lower.empty() || kWords.count(lower)) return true;
        static const wchar_t* const kStems[] = { L"document", L"book", L"presentation", L"drawing", L"untitled", L"new", L"noname" };
        for (const wchar_t* stem : kStems)
        {
            const size_t n = wcslen(stem);
            if (lower.size() <= n || lower.compare(0, n, stem) != 0) continue;
            size_t i = n;
            if (lower[i] == L' ' || lower[i] == L'-' || lower[i] == L'_') ++i;
            if (AllDigits(lower, i)) return true;
        }
        return false;
    }

    bool IsLetter(wchar_t c)
    {
        if (c < 0x80) return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
        if (c == 0x00D7 || c == 0x00F7) return false;                 // multiplication / division signs
        if (c >= 0x2000 && c <= 0x2BFF) return false;                 // punctuation, symbols, arrows, shapes
        if (c >= 0x3000 && c <= 0x303F) return false;                 // CJK punctuation
        if (c >= 0xD800 && c <= 0xF8FF) return false;                 // surrogates (emoji) and private use
        if (c >= 0xFE00 && c <= 0xFE0F) return false;                 // variation selectors
        if (c >= 0xFF00 && c <= 0xFF0F) return false;                 // full-width punctuation
        return c >= 0x00C0;
    }

    // A person's display name: one to five words of letters (with . ' - inside), each starting with a capital
    // letter except short particles ("van", "de", "bin").
    bool LooksLikeName(const std::wstring& s)
    {
        if (s.empty() || s.size() > 60) return false;
        int words = 0;
        size_t i = 0;
        while (i <= s.size())
        {
            size_t e = s.find(L' ', i);
            if (e == std::wstring::npos) e = s.size();
            const std::wstring w = s.substr(i, e - i);
            if (w.empty() || w.size() > 30) return false;
            for (wchar_t c : w)
                if (!(IsLetter(c) || c == L'.' || c == L'\'' || c == L'-' || c == 0x2019)) return false;
            if (!IsLetter(w[0])) return false;
            const bool lowerAscii = w[0] >= L'a' && w[0] <= L'z';
            if (lowerAscii && (words == 0 || w.size() > 3)) return false;
            ++words;
            i = e + 1;
        }
        return words >= 1 && words <= 5;
    }

    // "A, B, C +3" -> {A, B, C}, 3. False when any part is not a name.
    bool ParsePeople(std::wstring topic, std::vector<std::wstring>& people, int& more)
    {
        people.clear();
        more = 0;
        const size_t plus = topic.rfind(L'+');
        if (plus != std::wstring::npos && plus > 0 && AllDigits(topic, plus + 1) && topic.size() - plus <= 5 &&
            (topic[plus - 1] == L' ' || topic[plus - 1] == L','))
        {
            more = _wtoi(topic.c_str() + plus + 1);
            topic.resize(plus);
            while (!topic.empty() && (topic.back() == L' ' || topic.back() == L',')) topic.pop_back();
        }
        size_t i = 0;
        while (i <= topic.size())
        {
            size_t e = topic.find(L',', i);
            if (e == std::wstring::npos) e = topic.size();
            const std::wstring name = Collapse(topic.substr(i, e - i));
            if (!LooksLikeName(name)) { people.clear(); more = 0; return false; }
            people.push_back(name);
            i = e + 1;
        }
        if (people.size() > 12) { people.clear(); more = 0; return false; }
        return !people.empty();
    }

    // Cuts at a word boundary and adds an ellipsis; never splits a surrogate pair.
    std::wstring Cut(const std::wstring& s, size_t max)
    {
        if (s.size() <= max) return s;
        size_t cut = s.rfind(L' ', max - 1);
        if (cut == std::wstring::npos || cut < max / 2) cut = max - 1;
        if (cut > 0 && s[cut - 1] >= 0xD800 && s[cut - 1] <= 0xDBFF) --cut;
        std::wstring out = s.substr(0, cut);
        while (!out.empty() && (out.back() == L' ' || out.back() == L',' || out.back() == L'-' || out.back() == L'|')) out.pop_back();
        return out + L"\u2026";
    }

    std::wstring Quoted(const std::wstring& s) { return L"\u201C" + s + L"\u201D"; }

    // Exe paths in console titles ("C:\WINDOWS\System32\WindowsPowerShell\v1.0\powershell.exe") -> "powershell.exe".
    std::wstring ShortenExePath(const std::wstring& topic)
    {
        const std::wstring l = Lower(topic);
        const bool absolute = (l.size() > 3 && l[1] == L':' && (l[2] == L'\\' || l[2] == L'/')) || StartsWith(l, L"\\\\");
        if (!absolute || !EndsWith(l, L".exe") || topic.find(L' ', topic.find_last_of(L"\\/")) != std::wstring::npos) return topic;
        return topic.substr(topic.find_last_of(L"\\/") + 1);
    }
}

std::wstring AppContext::PeoplePhrase(const std::vector<std::wstring>& people, int more)
{
    std::wstring out;
    const size_t n = people.size();
    for (size_t i = 0; i < n; ++i)
    {
        if (i > 0) out += (i + 1 == n && more <= 0) ? L" and " : L", ";
        out += people[i];
    }
    if (more > 0) out += std::wstring(n ? L" and " : L"") + std::to_wstring(more) + (more == 1 ? L" other" : L" others");
    return out;
}

AppContext::Info AppContext::FromTitle(const std::wstring& rawTitle, const AppNames& app)
{
    Info info;
    std::wstring title = Collapse(rawTitle);
    if (title.size() > 400) title.resize(400);
    title = StripMarks(title);
    if (title.empty()) return info;
    const Names names = MakeNames(app);
    if (names.Is(title)) return info;
    const std::wstring category = Lower(app.category);
    const bool mail = category == L"email";
    const bool chatApp = category == L"communication" || category == L"meetings" || category == L"social";

    // Split only at the separator next to the app's name (or a mail item's kind): everything else is the content's own.
    std::wstring sep;
    std::vector<std::wstring> parts;
    for (const wchar_t* candidate : kSeparators)
    {
        std::vector<std::wstring> p = Split(title, candidate);
        if (p.size() < 2) continue;
        if (names.Is(p.back()) || names.Is(p.front()) || (mail && MailChrome(p.back())))
        {
            sep = candidate;
            parts = std::move(p);
            break;
        }
    }
    if (sep.empty()) parts.push_back(title);

    std::wstring section;
    std::vector<std::wstring> kept;
    for (size_t i = 0; i < parts.size(); ++i)
    {
        const std::wstring part = StripMarks(parts[i]);        // "untitled \u2022 - Sublime Text": unsaved marks end a segment
        std::wstring itemKind;
        if (part.empty() || names.Is(part) || IsEmailAddress(part) || IsNoise(Lower(part))) continue;
        if (mail && i > 0 && MailChrome(part, &itemKind))
        {
            section = itemKind;
            continue;
        }
        if (!kept.empty() && Lower(kept.back()) == Lower(part)) continue;   // "Calendar | Calendar"
        kept.push_back(part);
    }

    if (chatApp && !kept.empty())
    {
        static const std::set<std::wstring> kSections = {
            L"chat", L"chats", L"activity", L"calendar", L"calls", L"call", L"teams", L"channels", L"files", L"meet",
            L"meetings", L"communities", L"apps", L"assignments", L"notifications", L"contacts", L"people", L"threads",
            L"mentions", L"direct messages", L"dms", L"later", L"onedrive", L"copilot", L"planner", L"approvals",
            L"shifts", L"video call", L"voice call",
        };
        if (kSections.count(Lower(kept.front())))
        {
            section = kept.front();
            kept.erase(kept.begin());
        }
    }
    std::wstring topic = ShortenExePath(Join(kept, sep.empty() ? std::wstring(L" - ") : sep));
    if (IsGeneric(Lower(topic))) topic.clear();

    if (mail && section.empty() && !topic.empty())
    {
        static const std::set<std::wstring> kModules = {
            L"calendar", L"contacts", L"people", L"tasks", L"to do", L"notes", L"groups", L"search results",
        };
        if (kModules.count(Lower(topic))) { section = topic; topic.clear(); }
        else section = L"Mail folder";
    }
    if (category == L"file-management" && section.empty() && !topic.empty()) section = L"Folder";
    if (section.empty() && topic.empty()) return info;

    const std::wstring sec = Lower(section);
    if (chatApp && !topic.empty() &&
        (sec.empty() || sec == L"chat" || sec == L"chats" || sec == L"activity" || sec == L"calls" || sec == L"call" ||
         sec == L"meet" || sec == L"meetings" || sec == L"video call" || sec == L"voice call"))
    {
        std::vector<std::wstring> people;
        int more = 0;
        // Without a section a single one-word "name" is more likely a channel ("General") than a person.
        if (ParsePeople(topic, people, more) && (!sec.empty() || more > 0 || people.size() > 1 || people[0].find(L' ') != std::wstring::npos))
        {
            info.people = std::move(people);
            info.morePeople = more;
        }
    }

    info.section = section;
    info.topic = topic;
    std::wstring what;
    if (!info.people.empty())
    {
        const std::wstring phrase = PeoplePhrase(info.people, info.morePeople);
        if (sec.empty() || sec == L"chat" || sec == L"chats") what = L"Chat with " + phrase;
        else if (sec == L"calls" || sec == L"call" || sec == L"video call" || sec == L"voice call") what = L"Call with " + phrase;
        else if (sec == L"meet" || sec == L"meetings") what = L"Meeting with " + phrase;
        else what = section + L": " + phrase;
    }
    else if (!section.empty() && !topic.empty()) what = section + L" " + Quoted(topic);
    else if (!section.empty()) what = section;
    else what = topic;
    info.what = Cut(what, kMaxChars);
    std::wstring key = Lower(section.empty() ? topic : topic.empty() ? section : section + L" | " + topic);
    if (key.size() > kMaxChars)
    {
        size_t n = kMaxChars;
        if (key[n - 1] >= 0xD800 && key[n - 1] <= 0xDBFF) --n;
        key.resize(n);
    }
    info.key = key;
    return info;
}
