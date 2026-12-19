#pragma once
// ContentSketch - "is this still the same content?" for page and app-window text.
//
// WARP re-reads a page or a window every time it is used; summarizing it again is only worth the model's
// time when what it shows has changed. A sketch is a 64-bit SimHash (Charikar, 2002) over word 3-shingles
// of the text. Words are lowercased and every digit becomes 0, so counters, clocks and dates that change on
// every visit ("3 min ago", "Inbox (121)") do not make a page look new. Two texts are the same content when
// their sketches differ in at most kNearBits bits; texts shorter than kMinWords words are compared exactly
// (word for word, after the same normalization), where SimHash is not reliable.
//
// Measured with this exact algorithm (200 trials per row): unrelated texts of 60-1000 words differ in at least
// 20 bits (10th percentile 26); one changed word in 150 words differs in at most 6 bits for 90% of trials, three
// changed words in 300 in at most 8. Ten bits therefore means "about 90% of the 3-word sequences are shared":
// small edits and live counters keep a summary, a changed article or a new conversation does not.
//
// Stored as text with each summary ("s1:<simhash>:<exact>:<words>", hex) so the comparison survives restarts.

#include <cstdint>
#include <string>

namespace ContentSketch
{
    constexpr int kNearBits = 10;       // at most this many differing bits: the same content
    constexpr int kMinWords = 40;       // below this, only an exact match counts

    struct Sketch
    {
        uint64_t simhash = 0;
        uint64_t exact = 0;             // hash of the normalized word sequence
        int      words = 0;
    };

    Sketch Compute(const std::wstring& text);
    std::string Format(const Sketch& s);
    bool Parse(const std::string& text, Sketch& out);   // false for "" or anything malformed
    int Distance(uint64_t a, uint64_t b);              // differing bits
    bool SameContent(const Sketch& a, const Sketch& b);
}
