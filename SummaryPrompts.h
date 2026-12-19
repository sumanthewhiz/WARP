#pragma once
// SummaryPrompts - prompts, output grammars, validation and deterministic fallbacks for the
// per-item (document / image / app / web page) and windowed context summaries.
//
// Prompt layout sent to the inference worker (Qwen3.5 ChatML, non-thinking):
//   head  (WARP-authored, special tokens parsed)   system turn + start of the user turn
//   doc   (untrusted, NO special-token parsing)    item name, location and content / item list
//   tail  (WARP-authored, special tokens parsed)   end of the user turn + "<think>\n\n</think>\n\n"
// Item outputs are JSON {"brief": one line, "detailed": 2-3 sentences}; context outputs are
// {"summary": ...}. Every model output is validated (length, sentence count, refusal / prompt-echo
// detection, secret redaction) before it is stored; unusable output falls back to a deterministic
// summary built from metadata or the item summaries themselves.
//
// A context summary is written in two steps: the detailed summary from the items' 2-3 sentence
// summaries, then the brief one condensed from that detailed text (so the brief says what the
// detail found, not just which items were used). App windows are summarized from what they showed
// (title and visible text read through UI Automation), not from what the app is.

#include <cstdint>
#include <string>
#include <vector>

namespace SummaryPrompts
{
    constexpr int kPromptVersion = 2;
    constexpr size_t kBriefMaxChars = 160;
    constexpr size_t kDetailedMaxChars = 600;
    constexpr size_t kContextBriefMaxChars = 320;
    constexpr size_t kContextDetailedMaxChars = 1200;

    enum class Kind { Document, Image, App, Web };
    const char* KindName(Kind k);                     // document | image | app | web
    bool ParseKind(const std::string& s, Kind& out);

    struct ModelRequest
    {
        std::string head, doc, tail, grammar;
        int maxTokens = 320;
        bool image = false;
    };

    struct ItemInput
    {
        Kind kind = Kind::Document;
        std::string name;          // file name / app name / page title (UTF-8)
        std::string typeLabel;     // "Word document", "PNG image", "application", "web page"
        std::string location;      // folder / site host / publisher
        std::string title;         // document title property, if any
        std::string content;       // extracted text (documents, pages), window text (app windows) or app metadata lines
        int width = 0, height = 0; // images (original size)
        // App windows: what the window's title says it showed (AppContext: "Chat with A and B", a folder, a message)
        // and what the app is (catalog one-liner), used to ground the summary of `content` - the text the window showed.
        std::string window;
        std::string appAbout;
        bool appWindow = false;    // summarize what the window showed, not the application
    };

    ModelRequest BuildItemRequest(const ItemInput& in);

    struct ItemSummary
    {
        std::string brief;
        std::string detailed;
    };
    // Parses and validates model output. false (with `why`) when it must not be stored.
    bool ParseItemOutput(const std::string& modelText, ItemSummary& out, std::string& why);
    // Deterministic summary when no model output is available. `extractive` is set when the
    // detailed text quotes the content (documents / pages) rather than only metadata.
    ItemSummary FallbackItem(const ItemInput& in, bool& extractive);
    // What a window's title says it showed, without the model: `what` from AppContext ("Chat with Meghna Sharma")
    // -> "Chat with Meghna Sharma in Microsoft Teams". Never quotes window text.
    ItemSummary TitleItem(const std::string& app, const std::string& what);

    struct ContextItem
    {
        Kind kind = Kind::Document;
        std::string name;          // display name
        std::string brief;         // one-line item summary ("" while pending)
        std::string detailed;      // 2-3 line item summary ("" while pending)
        std::string app;           // app used (documents / web), optional
        int activeSecs = 0;
        int opens = 0, edits = 0, visits = 0, launches = 0;
    };

    struct ContextInput
    {
        int64_t startMs = 0, endMs = 0;
        int utcOffsetMinutes = 0;  // local time = UTC + offset
        std::vector<ContextItem> items;   // most significant first
    };

    ModelRequest BuildContextRequest(const ContextInput& in, bool detailed);
    // Step 2: the brief summary condensed from the detailed one just written for the same period.
    ModelRequest BuildContextBriefFromDetail(const ContextInput& in, const std::string& detailed);
    bool ParseContextOutput(const std::string& modelText, bool detailed, std::string& out, std::string& why);
    // Deterministic text from the item summaries (brief: the top items' one-line summaries; detailed: each item
    // with its summary).
    std::string FallbackContext(const ContextInput& in, bool detailed);

    // ---- text hygiene (exposed for tests) ----
    // Masks payment-card numbers (Luhn), long digit runs, "password: x"-style values and long
    // key-like tokens.
    std::string RedactSecrets(const std::string& utf8);
    // Collapses whitespace to single spaces and cuts at a word boundary (adds "..." when cut).
    std::string OneLine(const std::string& utf8, size_t maxChars);
    // Cuts to at most maxChars at the last sentence end (or word boundary).
    std::string CutAtSentence(const std::string& utf8, size_t maxChars);
    int CountSentences(const std::string& utf8);
    // The first `maxSentences` sentences (whitespace collapsed); the whole text when it has fewer.
    std::string FirstSentences(const std::string& utf8, int maxSentences);
    std::string FormatDuration(int seconds);          // "45 s", "12 min", "1 h 05 min"
    std::string LocalClock(int64_t utcMs, int utcOffsetMinutes, bool withDate);
}
