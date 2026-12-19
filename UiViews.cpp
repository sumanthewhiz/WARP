// UiViews.cpp - see UiViews.h.
#include "framework.h"
#include "UiViews.h"

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <map>

namespace UiViews
{
namespace
{
    std::wstring W(const std::string& s) { return WarpJson::Utf8ToWide(s); }

    Paragraph& Add(Document& d, Layout layout, int spaceBefore = 0)
    {
        d.paragraphs.emplace_back();
        d.paragraphs.back().layout = layout;
        d.paragraphs.back().spaceBefore = spaceBefore;
        return d.paragraphs.back();
    }

    void Put(Paragraph& p, Style s, const std::wstring& text)
    {
        if (!text.empty()) p.runs.push_back({ s, text });
    }

    std::wstring LowerFirst(std::wstring s)
    {
        if (!s.empty()) s[0] = (wchar_t)std::towlower(s[0]);
        return s;
    }

    // Empty periods shorter than the longest suggest looking further back.
    std::wstring LongerPeriodHint(int64_t windowSecs)
    {
        return windowSecs < Periods().back().secs ? L" Choose a longer period to see earlier activity." : L"";
    }

    std::wstring Trimmed(const std::string& s)
    {
        std::wstring w = W(s);
        while (!w.empty() && std::iswspace(w.back())) w.pop_back();
        size_t i = 0;
        while (i < w.size() && std::iswspace(w[i])) ++i;
        return w.substr(i);
    }

    const wchar_t* const kDays[] = { L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday" };
    const wchar_t* const kMonths[] = { L"January", L"February", L"March", L"April", L"May", L"June", L"July", L"August",
                                       L"September", L"October", L"November", L"December" };

    bool ToLocal(int64_t ms, const Clock& clock, SYSTEMTIME& out)
    {
        if (ms <= 0) return false;
        const int64_t shifted = clock.fixedOffset ? ms + (int64_t)clock.utcOffsetMinutes * 60000 : ms;
        ULARGE_INTEGER u;
        u.QuadPart = (ULONGLONG)(shifted + 11644473600000LL) * 10000ULL;
        const FILETIME ft{ u.LowPart, u.HighPart };
        SYSTEMTIME utc{};
        if (!FileTimeToSystemTime(&ft, &utc)) return false;
        if (clock.fixedOffset)
        {
            out = utc;
            return true;
        }
        return SystemTimeToTzSpecificLocalTime(nullptr, &utc, &out) != FALSE;
    }

    // Day number of a local date (days since 1601-01-01), for "Today" and "Yesterday".
    int64_t DayNumber(const SYSTEMTIME& st)
    {
        SYSTEMTIME d = st;
        d.wHour = d.wMinute = d.wSecond = d.wMilliseconds = 0;
        FILETIME ft{};
        if (!SystemTimeToFileTime(&d, &ft)) return 0;
        const ULARGE_INTEGER u{ { ft.dwLowDateTime, ft.dwHighDateTime } };
        return (int64_t)(u.QuadPart / (10000000ULL * 86400ULL));
    }

    // The user's month-day order ("MMMM d" in en-US, "d MMMM" in en-GB).
    std::wstring MonthDayPicture(bool shortForm)
    {
        wchar_t buf[64] = {};
        std::wstring p = GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SMONTHDAY, buf, 64) ? buf : L"d MMMM";
        if (shortForm)
        {
            const size_t m = p.find(L"MMMM");
            if (m != std::wstring::npos) p.replace(m, 4, L"MMM");
        }
        return p;
    }

    std::wstring DateText(const SYSTEMTIME& st, const Clock& clock, bool shortForm, bool withYear)
    {
        if (clock.fixedOffset)
        {
            wchar_t buf[96] = {};
            if (shortForm) swprintf_s(buf, L"%.3s %u %.3s", kDays[st.wDayOfWeek % 7], st.wDay, kMonths[(st.wMonth + 11) % 12]);
            else swprintf_s(buf, L"%s, %u %s", kDays[st.wDayOfWeek % 7], st.wDay, kMonths[(st.wMonth + 11) % 12]);
            std::wstring s = buf;
            if (withYear) s += L" " + std::to_wstring(st.wYear);
            return s;
        }
        std::wstring picture = (shortForm ? L"ddd " : L"dddd, ") + MonthDayPicture(shortForm);
        if (withYear) picture += L" yyyy";
        wchar_t buf[128] = {};
        return GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, picture.c_str(), buf, 128, nullptr) ? std::wstring(buf) : std::wstring();
    }

    // How a summary was produced when it was not written by the model from the content.
    std::wstring MethodNote(const std::string& method)
    {
        if (method == "metadata") return L"From the name and type only";
        if (method == "title") return L"From the window title";
        if (method == "extractive") return L"An excerpt: the model was not available";
        if (method == "mixed") return L"Partly written by the model";
        return std::wstring();
    }

    void PutSummary(Paragraph& p, const std::string& brief, const std::string& method)
    {
        Put(p, Style::Body, Trimmed(brief));
        const std::wstring note = MethodNote(method);
        if (!note.empty()) Put(p, Style::Note, (p.runs.empty() ? L"" : L"  \x00B7  ") + note);
    }

    // "25 min, edited, opened 3 times".
    std::wstring Usage(const WarpJson::Value& i)
    {
        std::wstring use;
        auto add = [&use](const std::wstring& part) { if (!part.empty()) use += (use.empty() ? L"" : L", ") + part; };
        if (i.get("active_secs").asInt64(0) > 0) add(Duration(i.get("active_secs").asInt64(0)));
        auto times = [&add](int64_t n, const wchar_t* verb)
        {
            if (n == 1) add(verb);
            else if (n > 1) add(std::wstring(verb) + L" " + std::to_wstring(n) + L" times");
        };
        times(i.get("opens").asInt64(0), L"opened");
        times(i.get("edits").asInt64(0), L"edited");
        times(i.get("visits").asInt64(0), L"visited");
        times(i.get("launches").asInt64(0), L"launched");
        return use;
    }

    std::wstring Iso(int64_t ms, const Clock& clock)
    {
        SYSTEMTIME st{};
        if (!ToLocal(ms, clock, st)) return std::wstring();
        wchar_t buf[40] = {};
        swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return buf;
    }

    // Appends "  // 2026-12-17 10:42:05" (local time) to timestamp members of pretty JSON: keys ending in
    // "_ms" holding Unix milliseconds, and "now" / "*_utc" / "paused_until" holding Unix seconds.
    std::string AnnotateTimestamps(const std::string& pretty, const Clock& clock)
    {
        std::string out;
        out.reserve(pretty.size() + pretty.size() / 4);
        size_t start = 0;
        for (;;)
        {
            size_t end = pretty.find('\n', start);
            const bool last = end == std::string::npos;
            if (last) end = pretty.size();
            std::string line = pretty.substr(start, end - start);
            const size_t q1 = line.find('"');
            const size_t q2 = q1 == std::string::npos ? q1 : line.find('"', q1 + 1);
            if (q2 != std::string::npos && q2 + 1 < line.size() && line[q2 + 1] == ':')
            {
                const std::string key = line.substr(q1 + 1, q2 - q1 - 1);
                size_t vp = q2 + 2;
                while (vp < line.size() && line[vp] == ' ') ++vp;
                size_t ve = vp;
                while (ve < line.size() && line[ve] >= '0' && line[ve] <= '9') ++ve;
                if (ve > vp && (ve == line.size() || line[ve] == ','))
                {
                    const int64_t v = _strtoi64(line.c_str() + vp, nullptr, 10);
                    const bool msKey = key.size() > 3 && key.compare(key.size() - 3, 3, "_ms") == 0;
                    const bool secKey = key == "now" || key == "paused_until" ||
                                        (key.size() > 4 && key.compare(key.size() - 4, 4, "_utc") == 0);
                    int64_t ms = 0;
                    if (msKey && v >= 1000000000000LL && v < 100000000000000LL) ms = v;
                    else if (secKey && v >= 1000000000LL && v < 100000000000LL) ms = v * 1000;
                    if (ms)
                    {
                        const std::wstring ts = Iso(ms, clock);
                        if (!ts.empty()) line += "  // " + WarpJson::WideToUtf8(ts);
                    }
                }
            }
            out += line;
            if (last) break;
            out += "\n";
            start = end + 1;
        }
        return out;
    }

    void AppendRtfText(std::string& out, const std::wstring& s)
    {
        for (const wchar_t c : s)
        {
            if (c == L'\\' || c == L'{' || c == L'}')
            {
                out += '\\';
                out += (char)c;
            }
            else if (c == L'\t') out += "\\tab ";
            else if (c == L'\n') out += "\\line ";
            else if (c == L'\r') continue;
            else if (c >= 0x20 && c < 0x80) out += (char)c;
            else if (c < 0x20) continue;
            else
            {
                out += "\\u";
                out += std::to_string((int)(short)c);
                out += '?';
            }
        }
    }

    std::string Color(COLORREF c)
    {
        return "\\red" + std::to_string(GetRValue(c)) + "\\green" + std::to_string(GetGValue(c)) + "\\blue" + std::to_string(GetBValue(c)) + ";";
    }

    std::string FontName(const std::wstring& name)
    {
        std::string out;
        AppendRtfText(out, name);
        return out;
    }
}

// ---------------------------------------------------------------------------------------------
// Clock and formatting
// ---------------------------------------------------------------------------------------------
Clock Clock::System()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const ULARGE_INTEGER u{ { ft.dwLowDateTime, ft.dwHighDateTime } };
    Clock c;
    c.nowMs = (int64_t)(u.QuadPart / 10000ULL) - 11644473600000LL;
    return c;
}

Clock Clock::Fixed(int64_t nowMs, int utcOffsetMinutes)
{
    Clock c;
    c.nowMs = nowMs;
    c.fixedOffset = true;
    c.utcOffsetMinutes = utcOffsetMinutes;
    return c;
}

const std::vector<Period>& Periods()
{
    static const std::vector<Period> p = {
        { 900, L"Last 15 minutes" }, { 1800, L"Last 30 minutes" }, { 3600, L"Last hour" }, { 7200, L"Last 2 hours" },
        { 21600, L"Last 6 hours" }, { 86400, L"Last 24 hours" }, { 7 * 86400, L"Last 7 days" }, { 30 * 86400, L"Last 30 days" } };
    return p;
}

const std::vector<Period>& SummaryPeriods()
{
    static const std::vector<Period> p = { { 86400, L"Last 24 hours" }, { 7 * 86400, L"Last 7 days" }, { 30 * 86400, L"Last 30 days" } };
    return p;
}

std::wstring Duration(int64_t secs)
{
    if (secs < 60) return std::to_wstring((std::max<int64_t>)(secs, 0)) + L" s";
    if (secs < 3600) return std::to_wstring(secs / 60) + L" min";
    if (secs < 2 * 86400)
    {
        const int64_t m = (secs % 3600) / 60;
        return std::to_wstring(secs / 3600) + L" h" + (m ? L" " + std::to_wstring(m) + L" min" : std::wstring());
    }
    return std::to_wstring(secs / 86400) + L" days";
}

std::wstring WindowLabel(int64_t secs)
{
    for (const Period& p : Periods())
        if (p.secs == secs) return p.label;
    return L"Last " + Duration(secs);
}

std::wstring KindLabel(const std::string& kind)
{
    if (kind == "document") return L"Document";
    if (kind == "image") return L"Image";
    if (kind == "app") return L"App";
    if (kind == "web") return L"Web page";
    return W(kind);
}

wchar_t KindGlyph(const std::string& kind)
{
    if (kind == "image") return Glyphs::Image;
    if (kind == "app") return Glyphs::App;
    if (kind == "web") return Glyphs::Web;
    return Glyphs::Document;
}

std::wstring ModelLabel(const std::string& model)
{
    if (model.empty()) return L"the model";
    std::wstring m = W(model);
    if (m.size() >= 4 && _wcsnicmp(m.c_str(), L"qwen", 4) == 0) m.replace(0, 4, L"Qwen");
    const size_t dash = m.rfind(L'-');
    if (dash != std::wstring::npos)
        for (size_t i = dash + 1; i < m.size(); ++i) m[i] = (wchar_t)std::towupper(m[i]);
    return m;
}

std::wstring Verb(const std::string& action)
{
    std::string a = action;
    std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    static const std::map<std::string, const wchar_t*> verbs = {
        { "open", L"opened" }, { "read", L"opened" }, { "modify", L"edited" }, { "write", L"edited" }, { "create", L"created" },
        { "rename", L"renamed" }, { "delete", L"deleted" }, { "download", L"downloaded" }, { "launch", L"launched" },
        { "visit", L"visited" }, { "print", L"printed" }, { "focus", L"used" } };
    const auto it = verbs.find(a);
    return it == verbs.end() ? W(a) : it->second;
}

std::wstring Count(int64_t n, const wchar_t* one, const wchar_t* many)
{
    return std::to_wstring(n) + L" " + (n == 1 ? one : many);
}

std::wstring TimeLabel(int64_t ms, const Clock& clock)
{
    SYSTEMTIME st{};
    if (!ToLocal(ms, clock, st)) return std::wstring();
    if (clock.fixedOffset)
    {
        wchar_t buf[16] = {};
        swprintf_s(buf, L"%02u:%02u", st.wHour, st.wMinute);
        return buf;
    }
    wchar_t buf[64] = {};
    return GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, buf, 64) ? std::wstring(buf) : std::wstring();
}

std::wstring DayLabel(int64_t ms, const Clock& clock)
{
    SYSTEMTIME st{}, now{};
    if (!ToLocal(ms, clock, st) || !ToLocal(clock.nowMs, clock, now)) return std::wstring();
    const int64_t days = DayNumber(now) - DayNumber(st);
    if (days == 0) return L"Today";
    if (days == 1) return L"Yesterday";
    return DateText(st, clock, false, st.wYear != now.wYear);
}

std::wstring WhenLabel(int64_t ms, const Clock& clock)
{
    SYSTEMTIME st{}, now{};
    if (!ToLocal(ms, clock, st) || !ToLocal(clock.nowMs, clock, now)) return std::wstring();
    const int64_t days = DayNumber(now) - DayNumber(st);
    const std::wstring day = days == 0 ? L"Today" : days == 1 ? L"Yesterday" : DateText(st, clock, true, st.wYear != now.wYear);
    return day + L", " + TimeLabel(ms, clock);
}

std::wstring Bytes(int64_t bytes)
{
    wchar_t buf[32] = {};
    if (bytes < 1024 * 1024) swprintf_s(buf, L"%lld KB", (long long)((std::max<int64_t>)(bytes, 0) + 1023) / 1024);
    else if (bytes < 1024LL * 1024 * 1024) swprintf_s(buf, L"%.1f MB", bytes / (1024.0 * 1024.0));
    else swprintf_s(buf, L"%.1f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    return buf;
}

std::string PrettyJson(const std::string& s)
{
    std::string out;
    out.reserve(s.size() * 2);
    int indent = 0;
    bool inString = false, escape = false;
    auto newline = [&]() { out += "\n"; out.append((size_t)(std::max)(indent, 0) * 2, ' '); };
    for (size_t i = 0; i < s.size(); ++i)
    {
        const char c = s[i];
        if (inString)
        {
            out += c;
            if (escape) escape = false;
            else if (c == '\\') escape = true;
            else if (c == '"') inString = false;
            continue;
        }
        switch (c)
        {
        case '"': inString = true; out += c; break;
        case '{': case '[':
        {
            const char close = c == '{' ? '}' : ']';
            size_t j = i + 1;
            while (j < s.size() && (s[j] == ' ' || s[j] == '\t' || s[j] == '\r' || s[j] == '\n')) ++j;
            if (j < s.size() && s[j] == close) { out += c; out += close; i = j; break; }
            out += c;
            ++indent;
            newline();
            break;
        }
        case '}': case ']': --indent; newline(); out += c; break;
        case ',': out += c; newline(); break;
        case ':': out += ": "; break;
        case ' ': case '\t': case '\r': case '\n': break;
        default: out += c;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Views
// ---------------------------------------------------------------------------------------------
Document Message(const std::wstring& title, const std::wstring& body)
{
    Document d;
    Put(Add(d, Layout::Centered, 48), Style::EmptyTitle, title);
    if (!body.empty()) Put(Add(d, Layout::Centered, 6), Style::Secondary, body);
    return d;
}

Document ApiError(const WarpJson::Value& v)
{
    const WarpJson::Value& e = v.get("error");
    std::wstring body = Trimmed(e.get("message").asString());
    if (!e.get("code").asString().empty()) body += (body.empty() ? L"" : L" ") + std::wstring(L"(") + W(e.get("code").asString()) + L")";
    return Message(L"WARP could not answer this request", body);
}

Document RawJson(const std::string& response, const Clock& clock)
{
    Document d;
    const std::string pretty = AnnotateTimestamps(PrettyJson(response), clock);
    size_t start = 0;
    for (;;)
    {
        const size_t end = pretty.find('\n', start);
        Paragraph& p = Add(d, Layout::Code);
        Put(p, Style::Mono, W(pretty.substr(start, end == std::string::npos ? std::string::npos : end - start)));
        if (p.runs.empty()) Put(p, Style::Mono, L" ");
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return d;
}

Document Overview(const WarpJson::Value& v, int64_t windowSecs, const Clock& clock)
{
    const WarpJson::Value& c = v.get("context");
    const std::string status = c.get("status").asString();
    const std::wstring period = WindowLabel(windowSecs);
    if (status == "empty")
        return Message(L"Nothing recorded in the " + LowerFirst(period),
                       L"Documents, images, apps and web pages you use appear here, with an overview of what you were doing." +
                       LongerPeriodHint(windowSecs));
    if (status == "paused")
        return Message(L"Recording is paused", L"Resume recording to see an overview of what you are working on.");
    if (status == "unavailable" || !c.isObject())
        return Message(L"Overviews are not available", L"Summaries are turned off, or WARP is still starting.");

    Document d;
    Put(Add(d, Layout::Block), Style::Title, period);
    const std::string method = c.get("method").asString();
    std::wstring meta = method == "model" ? L"Written by " + ModelLabel(c.get("model").asString())
                      : method == "mixed" ? L"Partly written by " + ModelLabel(c.get("model").asString())
                                          : std::wstring(L"Assembled from the item summaries");
    if (c.get("generated_ms").asInt64(0) > 0) meta += L" at " + TimeLabel(c.get("generated_ms").asInt64(0), clock);
    const auto& items = c.get("items").items();
    meta += L"  \x00B7  " + Count(c.get("item_count").asInt64((int64_t)items.size()), L"item", L"items");
    Put(Add(d, Layout::Block, 2), Style::Meta, meta);
    if (status == "pending")
    {
        Put(Add(d, Layout::Block, 6), Style::Note,
            L"The model is writing this overview. Until it is ready, this one is assembled from the item summaries.");
        d.pending = true;
    }
    else if (c.get("stale").asBool(false))
    {
        // An overview written a little earlier for a period of the same length, shown while a newer one is written.
        if (c.get("updating").asBool(false))
        {
            Put(Add(d, Layout::Block, 6), Style::Note, L"Updating with your latest activity; the newer overview appears here when it is ready.");
            d.pending = true;
        }
        else Put(Add(d, Layout::Block, 6), Style::Note, L"Your latest activity is included at the next update.");
    }
    else if (c.get("pending_items").asInt64(0) > 0)
    {
        const int64_t waiting = c.get("pending_items").asInt64(0);
        Put(Add(d, Layout::Block, 6), Style::Note,
            Count(waiting, L"item is", L"items are") + L" still being summarized; the overview improves when " +
            (waiting == 1 ? L"it is" : L"they are") + L" done.");
    }

    const std::wstring brief = Trimmed(c.get("brief").asString()), detailed = Trimmed(c.get("detailed").asString());
    Put(Add(d, Layout::Block, 16), Style::Section, L"In brief");
    Put(Add(d, Layout::Block, 4), Style::Lead, brief);
    if (!detailed.empty() && detailed != brief)          // a preview assembled from names says it once
    {
        Put(Add(d, Layout::Block, 16), Style::Section, L"In detail");
        Put(Add(d, Layout::Block, 4), Style::Body, detailed);
    }
    if (!items.empty())
    {
        Put(Add(d, Layout::Block, 16), Style::Section, L"Based on " + Count((int64_t)items.size(), L"item", L"items"));
        bool first = true;
        for (const WarpJson::Value& i : items)
        {
            Paragraph& row = Add(d, Layout::RowNoTime, first ? 6 : 10);
            first = false;
            Put(row, Style::Glyph, std::wstring(1, KindGlyph(i.get("kind").asString())));
            Put(row, Style::Name, L"\t" + W(i.get("display").asString()));
            const std::wstring use = Usage(i);
            if (!use.empty()) Put(row, Style::Secondary, L"  \x00B7  " + use);
            Paragraph& s = Add(d, Layout::IndentedNoTime, 1);
            if (i.get("summary_status").asString() == "ready" && !i.get("brief").asString().empty())
                Put(s, Style::Body, Trimmed(i.get("brief").asString()));
            else Put(s, Style::Note, L"Summary pending");
        }
    }
    return d;
}

Document Activity(const WarpJson::Value& v, int64_t windowSecs, bool details, const Clock& clock,
                  const std::function<std::wstring(const std::string&)>& appName)
{
    // Consecutive events of the same item (newest first) are one entry.
    struct Entry
    {
        std::string key, kind, state, brief, detailedText, method;
        std::wstring display, app;
        std::vector<std::wstring> verbs;
        int64_t lastMs = 0, activeSecs = 0;
        bool summarized = false;
    };
    std::vector<Entry> entries;
    size_t events = 0;
    for (const WarpJson::Value& r : v.get("activities").items())
    {
        ++events;
        const WarpJson::Value& subject = r.get("subject");
        const std::string key = subject.get("key").asString();
        if (entries.empty() || entries.back().key != key)
        {
            entries.emplace_back();
            Entry& e = entries.back();
            e.key = key;
            e.kind = subject.get("kind").asString();
            e.state = subject.get("state").asString();
            e.display = W(subject.get("display").asString());
            e.lastMs = r.get("end_ms").asInt64(r.get("start_ms").asInt64(0));
        }
        Entry& e = entries.back();
        const std::string action = r.get("action").asString();
        if (action == "focus") e.activeSecs += (std::max<int64_t>)(0, r.get("active_secs").asInt64(0));
        else
        {
            const std::wstring verb = Verb(action);
            if (std::find(e.verbs.begin(), e.verbs.end(), verb) == e.verbs.end()) e.verbs.push_back(verb);
        }
        if (e.app.empty() && e.kind != "app" && !r.get("app").asString().empty() &&
            (r.get("type").asString() == "focus" || r.get("type").asString() == "browse"))
            e.app = appName ? appName(r.get("app").asString()) : W(r.get("app").asString());
        const WarpJson::Value& summary = r.get("summary");
        if (!e.summarized && summary.isObject())
        {
            e.summarized = true;
            e.brief = summary.get("brief").asString();
            e.detailedText = summary.get("detailed").asString();
            e.method = summary.get("method").asString();
        }
    }
    const std::wstring period = WindowLabel(windowSecs);
    if (entries.empty())
        return Message(L"Nothing recorded in the " + LowerFirst(period),
                       L"Documents, images, apps and web pages you use appear here with a short summary of each." + LongerPeriodHint(windowSecs));

    Document d;
    Put(Add(d, Layout::Block), Style::Title, L"Activity");
    std::wstring meta = period + L"  \x00B7  " + Count((int64_t)entries.size(), L"item", L"items");
    if (events != entries.size()) meta += L" from " + Count((int64_t)events, L"event", L"events");
    Put(Add(d, Layout::Block, 2), Style::Meta, meta);
    std::wstring day;
    for (const Entry& e : entries)
    {
        const std::wstring dayLabel = DayLabel(e.lastMs, clock);
        if (dayLabel != day)
        {
            Put(Add(d, Layout::Block, 18), Style::Day, dayLabel);
            day = dayLabel;
        }
        Paragraph& row = Add(d, Layout::Row, 10);
        Put(row, Style::Time, TimeLabel(e.lastMs, clock));
        Put(row, Style::Glyph, std::wstring(L"\t") + KindGlyph(e.kind));
        Put(row, Style::Name, L"\t" + e.display);
        std::wstring what;
        for (const std::wstring& verb : e.verbs)
            if (verb != L"used") what += (what.empty() ? L"" : L", ") + verb;
        if (e.activeSecs > 0) what += (what.empty() ? L"used " : L", used ") + Duration(e.activeSecs);
        if (!e.app.empty()) what += (what.empty() ? L"in " : L" in ") + e.app;
        if (!what.empty()) Put(row, Style::Secondary, L"  \x00B7  " + what);
        Paragraph& s = Add(d, Layout::Indented, 1);
        if (e.summarized) PutSummary(s, e.brief, e.method);
        else Put(s, Style::Note, e.state == "skipped" ? L"Not summarized (excluded)" : L"Summary pending");
        if (details && e.summarized && !e.detailedText.empty() && e.detailedText != e.brief)
            Put(Add(d, Layout::Indented, 2), Style::Secondary, Trimmed(e.detailedText));
    }
    if (!v.get("next_cursor").isNull())
        Put(Add(d, Layout::Block, 18), Style::Note,
            L"Showing the most recent " + Count((int64_t)events, L"event", L"events") + L". Choose a shorter period to see the rest.");
    return d;
}

Document Summaries(const WarpJson::Value& v, int64_t windowSecs, bool details, const Clock& clock)
{
    const auto& rows = v.get("summaries").items();
    if (rows.empty())
        return Message(L"No summaries yet",
                       L"WARP writes a digest of every hour with activity, and keeps the overviews you ask for on the Overview page.");
    Document d;
    Put(Add(d, Layout::Block), Style::Title, L"Summaries");
    Put(Add(d, Layout::Block, 2), Style::Meta,
        L"Hourly digests and overviews  \x00B7  " + WindowLabel(windowSecs) + L"  \x00B7  " + Count((int64_t)rows.size(), L"summary", L"summaries"));
    std::wstring day;
    for (const WarpJson::Value& r : rows)
    {
        const int64_t s = r.get("start_ms").asInt64(0), e = r.get("end_ms").asInt64(0);
        const std::wstring dayLabel = DayLabel(e, clock);
        if (dayLabel != day)
        {
            Put(Add(d, Layout::Block, 18), Style::Day, dayLabel);
            day = dayLabel;
        }
        const bool hourly = r.get("kind").asString() == "hourly";
        Paragraph& row = Add(d, Layout::RowNoTime, 10);
        Put(row, Style::Glyph, std::wstring(1, hourly ? Glyphs::Digest : Glyphs::Overview));
        Put(row, Style::Name, L"\t" + TimeLabel(s, clock) + L" \x2013 " + TimeLabel(e, clock));
        std::wstring meta = std::wstring(hourly ? L"Hourly digest" : L"Overview") + L", " + Count(r.get("item_count").asInt64(0), L"item", L"items");
        Put(row, Style::Secondary, L"  \x00B7  " + meta);
        PutSummary(Add(d, Layout::IndentedNoTime, 1), r.get("brief").asString(), r.get("method").asString());
        if (details && !r.get("detailed").asString().empty() && r.get("detailed").asString() != r.get("brief").asString())
            Put(Add(d, Layout::IndentedNoTime, 2), Style::Secondary, Trimmed(r.get("detailed").asString()));
    }
    return d;
}

Document Search(const WarpJson::Value& v, const std::wstring& query, bool details, const Clock& clock)
{
    const auto& rows = v.get("results").items();
    const std::wstring quoted = L"\x201C" + query + L"\x201D";
    if (rows.empty())
        return Message(L"No matches for " + quoted,
                       L"Search looks at names and at what the summaries say. Try another word, or include more kinds of items.");
    Document d;
    Put(Add(d, Layout::Block), Style::Title, L"Results for " + quoted);
    Put(Add(d, Layout::Block, 2), Style::Meta, Count((int64_t)rows.size(), L"item", L"items"));
    bool first = true;
    for (const WarpJson::Value& r : rows)
    {
        const WarpJson::Value& s = r.get("subject");
        Paragraph& row = Add(d, Layout::RowNoTime, first ? 14 : 12);
        first = false;
        Put(row, Style::Glyph, std::wstring(1, KindGlyph(s.get("kind").asString())));
        Put(row, Style::Name, L"\t" + W(s.get("display").asString()));
        std::wstring meta = KindLabel(s.get("kind").asString());
        if (s.get("last_seen_ms").asInt64(0) > 0) meta += L", last used " + LowerFirst(WhenLabel(s.get("last_seen_ms").asInt64(0), clock));
        Put(row, Style::Secondary, L"  \x00B7  " + meta);
        const std::string locator = s.get("locator").asString();
        if (!locator.empty() && locator != s.get("display").asString())
            Put(Add(d, Layout::IndentedNoTime, 1), Style::Secondary, W(locator));
        const WarpJson::Value& m = r.get("summary");
        Paragraph& sum = Add(d, Layout::IndentedNoTime, 1);
        if (!m.isObject()) Put(sum, Style::Note, L"Summary pending");
        else
        {
            PutSummary(sum, m.get("brief").asString(), m.get("method").asString());
            if (details && !m.get("detailed").asString().empty() && m.get("detailed").asString() != m.get("brief").asString())
                Put(Add(d, Layout::IndentedNoTime, 2), Style::Secondary, Trimmed(m.get("detailed").asString()));
        }
    }
    return d;
}

namespace
{
    void Row(Document& d, const std::wstring& label, Style style, const std::wstring& value, int spaceBefore = 4)
    {
        Paragraph& p = Add(d, Layout::KeyValue, spaceBefore);
        Put(p, Style::Label, label);
        Put(p, style, L"\t" + value);
    }

    // The engine's job ("document: Plan.docx", "context: all") in words.
    std::wstring JobLabel(const std::string& job)
    {
        const size_t colon = job.find(": ");
        if (colon == std::string::npos) return W(job);
        const std::string kind = job.substr(0, colon), what = job.substr(colon + 2);
        if (kind == "context") return L"An overview of your activity";
        if (kind == "document" || kind == "image" || kind == "app" || kind == "web")
            return W(what) + L" (" + LowerFirst(KindLabel(kind)) + L")";
        return W(job);
    }

    std::wstring PresenceLabel(const std::string& s)
    {
        if (s == "active") return L"Active";
        if (s == "passive") return L"Present, not typing (reading or watching)";
        if (s == "away") return L"Away";
        if (s == "locked") return L"Locked";
        if (s == "asleep") return L"Asleep";
        return W(s);
    }
}

Document Status(const WarpJson::Value& v, const Clock& clock)
{
    Document d;
    Put(Add(d, Layout::Block), Style::Title, L"Status");
    Put(Add(d, Layout::Block, 2), Style::Meta,
        L"WARP " + W(v.get("version").asString()) + L"  \x00B7  running for " + Duration(v.get("uptime_secs").asInt64(0)));

    // Recording
    Put(Add(d, Layout::Block, 18), Style::Section, L"Recording");
    if (v.get("paused").asBool(false))
    {
        const int64_t until = v.get("paused_until").asInt64(0);
        Row(d, L"State", Style::Warning,
            until >= 4102444800LL || until <= 0 ? std::wstring(L"Paused until you resume") : L"Paused until " + WhenLabel(until * 1000, clock), 6);
    }
    else Row(d, L"State", Style::Good, L"Recording", 6);
    const WarpJson::Value& cap = v.get("capture");
    const bool elevated = v.get("elevated").asBool(false);
    {
        const WarpJson::Value& f = cap.get("files");
        std::vector<std::wstring> sources;
        if (f.get("etw_running").asBool(false)) sources.push_back(L"file system events");
        if (f.get("usn_running").asBool(false)) sources.push_back(L"change journal");
        if (f.get("recent_running").asBool(false)) sources.push_back(L"Recent items");
        if (f.get("mru_running").asBool(false)) sources.push_back(L"Office recent files");
        std::wstring list;
        for (const std::wstring& s : sources) list += (list.empty() ? L"" : L", ") + s;
        if (!f.get("enabled").asBool(false)) Row(d, L"Files", Style::Value, L"Off");
        else if (sources.empty()) Row(d, L"Files", Style::Problem, L"Not running");
        else if (!f.get("etw_running").asBool(false))
            Row(d, L"Files", Style::Warning, L"From " + list + (elevated ? L"; file system events are unavailable"
                                                                        : L"; file system events need WARP's sign-in task (administrator rights)"));
        else Row(d, L"Files", Style::Good, L"From " + list);
    }
    {
        const WarpJson::Value& l = cap.get("launches");
        if (!l.get("enabled").asBool(false)) Row(d, L"Apps", Style::Value, L"Off");
        else if (l.get("etw_running").asBool(false)) Row(d, L"Apps", Style::Good, L"Launches and windows in use");
        else Row(d, L"Apps", Style::Warning, elevated ? L"Windows in use; launch events are unavailable"
                                                     : L"Windows in use; launch events need WARP's sign-in task (administrator rights)");
    }
    {
        const WarpJson::Value& w = cap.get("web");
        if (!w.get("enabled").asBool(false)) Row(d, L"Web pages", Style::Value, L"Off");
        else if (!w.get("running").asBool(false) || !w.get("uia_available").asBool(false))
            Row(d, L"Web pages", Style::Problem, L"Not available (UI Automation could not start)");
        else
            Row(d, L"Web pages", Style::Good, Count(w.get("pages").asInt64(0), L"page", L"pages") + L" recorded, " +
                Count(w.get("page_texts").asInt64(0), L"page", L"pages") + L" read for summaries");
    }
    {
        const WarpJson::Value& a = cap.get("app_content");
        if (a.isObject())
        {
            if (!a.get("enabled").asBool(false)) Row(d, L"App windows", Style::Value, L"Summarized from their titles only");
            else if (!a.get("running").asBool(false)) Row(d, L"App windows", Style::Warning, L"Not read (window reading is not running)");
            else
                Row(d, L"App windows", Style::Good, L"Read after " + std::to_wstring(a.get("dwell_seconds").asInt64(15)) +
                    L" s on a window; " + Count(a.get("reads").asInt64(0), L"window", L"windows") + L" read for summaries");
        }
    }
    if (v.get("presence").isObject()) Row(d, L"Presence", Style::Value, PresenceLabel(v.get("presence").get("state").asString()));

    // Summaries
    const WarpJson::Value& s = v.get("summaries");
    Put(Add(d, Layout::Block, 18), Style::Section, L"Summaries");
    if (!s.get("enabled").asBool(false)) Row(d, L"Model", Style::Value, L"Summaries are turned off", 6);
    else
    {
        const std::string state = s.get("model_state").asString();
        const std::wstring model = ModelLabel(s.get("model").asString());
        if (state == "unavailable")
            Row(d, L"Model", Style::Problem, L"Unavailable" + (s.get("unavailable_reason").asString().empty() ? std::wstring()
                                                                  : L": " + W(s.get("unavailable_reason").asString())), 6);
        else
        {
            const std::wstring what = state == "running" ? L"writing a summary" : state == "ready" ? L"ready"
                                    : state == "loading" ? L"loading" : L"loads when there is work";
            Row(d, L"Model", Style::Good, model + L", " + what, 6);
        }
        if (s.get("blocked_on_battery").asBool(false)) Row(d, L"Power", Style::Warning, L"Waiting for AC power (summarizing on battery is off)");
        const int64_t queued = s.get("queued").asInt64(0);
        Row(d, L"Waiting", Style::Value, queued <= 0 ? std::wstring(L"Nothing") :
            Count(queued, L"item", L"items") + (s.get("queued_fresh").asInt64(0) > 0 ? L" (" + std::to_wstring(s.get("queued_fresh").asInt64(0)) + L" new)" : L""));
        if (!s.get("current_job").asString().empty()) Row(d, L"Working on", Style::Value, JobLabel(s.get("current_job").asString()));
        Row(d, L"Written", Style::Value,
            std::to_wstring(s.get("summarized").asInt64(0)) + L" by the model, " + std::to_wstring(s.get("catalog_hits").asInt64(0)) +
            L" from the app catalog, " + std::to_wstring(s.get("fallbacks").asInt64(0)) + L" from names or excerpts since WARP started");
        if (s.get("reused").asInt64(0) > 0)
            Row(d, L"Reused", Style::Value, Count(s.get("reused").asInt64(0), L"summary", L"summaries") +
                L" of unchanged items used again without the model");
        Row(d, L"Overviews", Style::Value, Count(s.get("context_summaries").asInt64(0), L"written", L"written") + L" since WARP started");
        if (s.get("failures").asInt64(0) > 0)
            Row(d, L"Problems", Style::Warning, Count(s.get("failures").asInt64(0), L"failure", L"failures") +
                (s.get("last_error").asString().empty() ? std::wstring() : L"; last: " + W(s.get("last_error").asString())));
        const WarpJson::Value& w = s.get("workers");
        if (w.get("inference_pid").asInt64(0))
        {
            const std::string integrity = w.get("inference_integrity").asString();
            const int64_t peak = w.get("inference_peak_commit_bytes").asInt64(0);
            Row(d, L"Model worker", Style::Value, (integrity.empty() ? std::wstring(L"Running") : L"Running at " + W(integrity) + L" integrity") +
                (peak > 0 ? L", peak memory " + Bytes(peak) : std::wstring()));
        }
        else Row(d, L"Model worker", Style::Value, L"Not running (it starts when there is work)");
    }

    // Processor
    const WarpJson::Value& cpu = v.get("cpu");
    Put(Add(d, Layout::Block, 18), Style::Section, L"Processor");
    if (cpu.get("limited").asBool(false))
    {
        const std::string sel = cpu.get("selection").asString();
        std::wstring how = sel == "auto-efficient" ? L", the most efficient core" : sel == "configured" ? L", chosen in settings" : L"";
        Row(d, L"Limit", Style::Good, L"WARP and its workers run on one core: core " + std::to_wstring(cpu.get("processor").asInt64(0)) +
            L" of " + std::to_wstring(cpu.get("system_processors").asInt64(0)) + how, 6);
        if (cpu.get("balancing").asBool(false))
        {
            const int64_t moves = cpu.get("moves").asInt64(0);
            Row(d, L"Balancing", Style::Value, moves <= 0
                ? std::wstring(L"Moves to an idle core when other programs keep this one busy")
                : L"Moved " + Count(moves, L"time", L"times") + L" off a core other programs kept busy" +
                  (cpu.get("last_move_ms").asInt64(0) > 0 ? L"; last at " + TimeLabel(cpu.get("last_move_ms").asInt64(0), clock) : std::wstring()));
        }
    }
    else Row(d, L"Limit", Style::Problem, L"The one-core limit could not be applied, so summarizing is off", 6);

    // Storage
    const WarpJson::Value& st = v.get("store");
    Put(Add(d, Layout::Block, 18), Style::Section, L"Storage");
    if (!st.get("open").asBool(false)) Row(d, L"Database", Style::Problem, L"Not open", 6);
    else
    {
        Row(d, L"History", Style::Value, Count(st.get("subjects").asInt64(0), L"item", L"items") + L", " +
            Count(st.get("summaries").asInt64(0), L"summary", L"summaries") + L", " +
            Count(st.get("context_summaries").asInt64(0), L"overview", L"overviews"), 6);
        Row(d, L"Database", Style::Value, Bytes(st.get("db_bytes").asInt64(0) + st.get("wal_bytes").asInt64(0)) + L"; activity kept " +
            std::to_wstring(st.get("raw_retention_days").asInt64(0)) + L" days, summaries " + std::to_wstring(st.get("summary_retention_days").asInt64(0)) + L" days");
        if (st.get("withheld").asInt64(0) > 0)
            Row(d, L"Withheld", Style::Value, Count(st.get("withheld").asInt64(0), L"protected document is", L"protected documents are") +
                L" never recorded");
        if (st.get("write_errors").asInt64(0) > 0) Row(d, L"Write errors", Style::Problem, std::to_wstring(st.get("write_errors").asInt64(0)));
        if (!st.get("path").asString().empty()) Row(d, L"Location", Style::Secondary, W(st.get("path").asString()));
    }
    const WarpJson::Value& log = v.get("log");
    if (log.get("errors").asInt64(0) > 0 || log.get("warnings").asInt64(0) > 0)
        Row(d, L"Log", Style::Secondary, Count(log.get("warnings").asInt64(0), L"warning", L"warnings") + L", " +
            Count(log.get("errors").asInt64(0), L"error", L"errors") + L" since WARP started");
    return d;
}

StatusBar StatusBarFrom(const WarpJson::Value& v, const Clock& clock)
{
    StatusBar b;
    if (!v.isObject() || !v.get("ok").asBool(false))
    {
        b.state = StatusBar::State::Starting;
        b.recording = L"Starting";
        return b;
    }
    b.paused = v.get("paused").asBool(false);
    if (b.paused)
    {
        const int64_t until = v.get("paused_until").asInt64(0);
        b.state = StatusBar::State::Paused;
        b.recording = until >= 4102444800LL || until <= 0 ? std::wstring(L"Paused") : L"Paused until " + TimeLabel(until * 1000, clock);
    }
    else
    {
        b.state = StatusBar::State::Recording;
        b.recording = L"Recording";
    }
    const WarpJson::Value& s = v.get("summaries");
    if (!s.get("enabled").asBool(false)) b.summaries = L"Summaries off";
    else
    {
        const std::string state = s.get("model_state").asString();
        if (state == "unavailable")
        {
            b.summaries = L"Model unavailable";
            b.problem = L"The summary model is unavailable";
        }
        else
        {
            // "Qwen3.5-2B: summarizing, 3 waiting"
            std::wstring what;
            if (state == "running") what = L"summarizing";
            else if (s.get("blocked_on_battery").asBool(false)) what = L"waiting for AC power";
            const int64_t queued = s.get("queued").asInt64(0);
            if (queued > 0) what += (what.empty() ? L"" : L", ") + std::to_wstring(queued) + L" waiting";
            b.summaries = ModelLabel(s.get("model").asString()) + (what.empty() ? L"" : L": " + what);
        }
    }
    const WarpJson::Value& cpu = v.get("cpu");
    if (cpu.get("limited").asBool(false))
        b.processor = L"Core " + std::to_wstring(cpu.get("processor").asInt64(0)) +
                      (cpu.get("selection").asString() == "auto-efficient" ? L" (efficiency)" : L"");
    else
    {
        b.processor = L"No core limit";
        b.problem = L"The one-core limit could not be applied";
    }
    if (!v.get("store").get("open").asBool(true)) b.problem = L"The history database is not open";
    if (!b.problem.empty() && !b.paused) b.state = StatusBar::State::Problem;
    return b;
}

// ---------------------------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------------------------
std::string ToRtf(const Document& doc, const Palette& c, const Fonts& f)
{
    // Twips (1/1440 inch): RichEdit scales them with the window's DPI.
    constexpr int kTime = 1150, kName = 1510, kGlyph = 380, kKey = 2500;
    std::string out = "{\\rtf1\\ansi\\ansicpg1252\\deff0\\uc1{\\fonttbl{\\f0\\fnil " + FontName(f.body) + ";}{\\f1\\fnil " + FontName(f.strong) +
                      ";}{\\f2\\fnil " + FontName(f.icons) + ";}{\\f3\\fmodern " + FontName(f.mono) + ";}}";
    out += "{\\colortbl;" + Color(c.text) + Color(c.secondary) + Color(c.tertiary) + Color(c.accent) + Color(c.good) + Color(c.warning) +
           Color(c.problem) + "}";
    out += "\\viewkind4\\f0\\fs21\\cf1 ";
    for (const Paragraph& p : doc.paragraphs)
    {
        out += "\\pard\\sa0\\sb" + std::to_string(p.spaceBefore * 20);
        switch (p.layout)
        {
        case Layout::Row: out += "\\fi-" + std::to_string(kName) + "\\li" + std::to_string(kName) + "\\tx" + std::to_string(kTime) + "\\tx" + std::to_string(kName); break;
        case Layout::RowNoTime: out += "\\fi-" + std::to_string(kGlyph) + "\\li" + std::to_string(kGlyph) + "\\tx" + std::to_string(kGlyph); break;
        case Layout::Indented: out += "\\li" + std::to_string(kName); break;
        case Layout::IndentedNoTime: out += "\\li" + std::to_string(kGlyph); break;
        case Layout::KeyValue: out += "\\fi-" + std::to_string(kKey) + "\\li" + std::to_string(kKey) + "\\tx" + std::to_string(kKey); break;
        case Layout::Centered: out += "\\qc"; break;
        default: break;
        }
        out += ' ';
        for (const Run& r : p.runs)
        {
            int font = 0, size = 21, color = 1;
            bool italic = false;
            switch (r.style)
            {
            case Style::Title: font = 1; size = 32; break;
            case Style::Meta: size = 19; color = 2; break;
            case Style::Section: font = 1; size = 21; break;
            case Style::Day: font = 1; size = 21; color = 2; break;
            case Style::Lead: size = 24; break;
            case Style::Body: break;
            case Style::Name: font = 1; break;
            case Style::Secondary: size = 19; color = 2; break;
            case Style::Note: size = 19; color = 3; italic = true; break;
            case Style::Time: size = 19; color = 2; break;
            case Style::Glyph: font = 2; size = 22; color = 4; break;
            case Style::Label: color = 2; break;
            case Style::Value: break;
            case Style::Good: color = 5; break;
            case Style::Warning: color = 6; break;
            case Style::Problem: color = 7; break;
            case Style::Mono: font = 3; size = 18; break;
            case Style::EmptyTitle: font = 1; size = 26; break;
            }
            // A tab in front of a glyph or name belongs to the body font, so the tab stops measure the same way.
            std::wstring text = r.text;
            size_t lead = 0;
            while (lead < text.size() && text[lead] == L'\t') ++lead;
            if (lead)
            {
                out += "{\\f0\\fs21 ";
                for (size_t i = 0; i < lead; ++i) out += "\\tab ";
                out += "}";
                text.erase(0, lead);
            }
            if (text.empty()) continue;
            out += "{\\f" + std::to_string(font) + "\\fs" + std::to_string(size) + "\\cf" + std::to_string(color) + (italic ? "\\i " : " ");
            AppendRtfText(out, text);
            out += "}";
        }
        out += "\\par\n";
    }
    out += "}";
    return out;
}

std::wstring PlainText(const Document& doc)
{
    std::wstring out;
    for (const Paragraph& p : doc.paragraphs)
    {
        if (!out.empty()) out += L"\n";
        for (const Run& r : p.runs) out += r.text;
    }
    return out;
}
}
