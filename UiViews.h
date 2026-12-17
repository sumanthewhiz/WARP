// UiViews - what the WARP window shows, built from API v3 responses, and its rendering to RTF for the
// read-only RichEdit content pane. Pure: no windows and no I/O, so every view is unit-tested
// (tests\WarpTests.Ui.cpp). MainWindow requests the data and shows the result.
#pragma once

#include "Json.h"

#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace UiViews
{
    // Text roles. MainWindow's palette and fonts decide how each one looks.
    enum class Style : uint8_t
    {
        Title,        // view title
        Meta,         // line under the title
        Section,      // section heading
        Day,          // day heading in timelines
        Lead,         // the one-line overview of a period
        Body,         // summaries
        Name,         // item name
        Secondary,    // supporting text
        Note,         // pending, fallback and method notes
        Time,         // time column
        Glyph,        // kind icon (icon font)
        Label,        // key column of key-value rows
        Value,        // value column
        Good, Warning, Problem,   // values that carry a state
        Mono,         // raw API responses
        EmptyTitle,   // title of an empty, loading or error state
    };

    struct Run
    {
        Style        style = Style::Body;
        std::wstring text;
    };

    enum class Layout : uint8_t
    {
        Block,        // plain paragraph
        Row,          // time <tab> glyph <tab> name...; wrapped lines align with the name
        RowNoTime,    // glyph <tab> name...
        Indented,     // a detail line under a Row, aligned with its name
        IndentedNoTime,   // a detail line under a RowNoTime
        KeyValue,     // label <tab> value
        Centered,     // empty, loading and error states
        Code,         // monospace
    };

    struct Paragraph
    {
        Layout           layout = Layout::Block;
        int              spaceBefore = 0;     // points
        std::vector<Run> runs;
    };

    struct Document
    {
        std::vector<Paragraph> paragraphs;
        bool pending = false;      // the content improves on its own: the window asks again shortly
    };

    // Local time. The window uses the system time zone and the user's formats; tests use a fixed offset
    // and invariant English formats.
    struct Clock
    {
        int64_t nowMs = 0;
        bool    fixedOffset = false;
        int     utcOffsetMinutes = 0;
        static Clock System();
        static Clock Fixed(int64_t nowMs, int utcOffsetMinutes);
    };

    // The time windows the window offers ("Last hour", ...).
    struct Period
    {
        int64_t        secs;
        const wchar_t* label;
    };
    const std::vector<Period>& Periods();              // 15 minutes ... 30 days
    const std::vector<Period>& SummaryPeriods();       // 24 hours, 7 days, 30 days

    // Icon-font code points (Segoe Fluent Icons, with the same points in Segoe MDL2 Assets).
    namespace Glyphs
    {
        constexpr wchar_t Document = 0xE8A5, Image = 0xE91B, App = 0xE71D, Web = 0xE774, Digest = 0xE823,
                          Overview = 0xE8FD, Search = 0xE721, More = 0xE712, Pause = 0xE769, Play = 0xE768,
                          Refresh = 0xE72C, Copy = 0xE8C8, ChevronDown = 0xE70D, Check = 0xE73E, Info = 0xE946;
    }

    Document Overview(const WarpJson::Value& response, int64_t windowSecs, const Clock& clock);
    // appName maps an executable ("WINWORD.EXE") to its name ("Microsoft Word"); empty: the file name is shown.
    Document Activity(const WarpJson::Value& response, int64_t windowSecs, bool details, const Clock& clock,
                      const std::function<std::wstring(const std::string&)>& appName = {});
    Document Summaries(const WarpJson::Value& response, int64_t windowSecs, bool details, const Clock& clock);
    Document Search(const WarpJson::Value& response, const std::wstring& query, bool details, const Clock& clock);
    Document Status(const WarpJson::Value& response, const Clock& clock);
    Document Message(const std::wstring& title, const std::wstring& body);
    Document ApiError(const WarpJson::Value& response);           // {"ok": false, "error": {...}}
    Document RawJson(const std::string& responseUtf8, const Clock& clock);

    // The status bar: one line about recording, summaries and the processor.
    struct StatusBar
    {
        enum class State : uint8_t { Starting, Recording, Paused, Problem };
        State        state = State::Starting;
        std::wstring recording;     // "Recording" / "Paused until 14:00" / "Starting"
        std::wstring summaries;     // "Qwen3.5-2B · summarizing · 3 waiting"
        std::wstring processor;     // "Core 3 (efficiency)"
        std::wstring problem;       // short description when State::Problem
        bool         paused = false;
    };
    StatusBar StatusBarFrom(const WarpJson::Value& status, const Clock& clock);

    struct Palette
    {
        COLORREF text, secondary, tertiary, accent, good, warning, problem;
    };
    struct Fonts
    {
        std::wstring body = L"Segoe UI", strong = L"Segoe UI Semibold", icons = L"Segoe MDL2 Assets", mono = L"Consolas";
    };
    std::string  ToRtf(const Document& doc, const Palette& palette, const Fonts& fonts);
    std::wstring PlainText(const Document& doc);                  // tests and the clipboard

    // Shared formatting (public for tests).
    std::wstring Duration(int64_t secs);                          // "45 s", "12 min", "1 h 5 min", "3 days"
    std::wstring WindowLabel(int64_t secs);                       // "Last hour"
    std::wstring KindLabel(const std::string& kind);              // "Document", "Web page"
    wchar_t      KindGlyph(const std::string& kind);
    std::wstring ModelLabel(const std::string& model);            // "qwen3.5-2b" -> "Qwen3.5-2B"
    std::wstring Verb(const std::string& action);                 // "MODIFY" -> "edited"
    std::wstring Count(int64_t n, const wchar_t* one, const wchar_t* many);   // "1 item", "3 items"
    std::wstring TimeLabel(int64_t ms, const Clock& clock);       // "14:05"
    std::wstring DayLabel(int64_t ms, const Clock& clock);        // "Today", "Yesterday", "Monday, 14 December"
    std::wstring WhenLabel(int64_t ms, const Clock& clock);       // "Today, 14:05", "Mon 14 Dec, 09:12"
    std::wstring Bytes(int64_t bytes);                            // "820 KB", "12.4 MB", "2.1 GB"
    std::string  PrettyJson(const std::string& json);
}
