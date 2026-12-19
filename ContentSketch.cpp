// ContentSketch.cpp - SimHash sketches of page and window text (see ContentSketch.h).
#include "ContentSketch.h"

#include <cstdio>
#include <cwctype>
#include <vector>

namespace
{
    constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
    constexpr uint64_t kFnvPrime = 1099511628211ULL;

    void Mix(uint64_t& h, uint32_t c)
    {
        for (int i = 0; i < 4; ++i)
        {
            h ^= (c >> (8 * i)) & 0xFF;
            h *= kFnvPrime;
        }
    }

    // A final avalanche so shingles that share words still spread over all 64 bits.
    uint64_t Finish(uint64_t h)
    {
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDULL;
        h ^= h >> 33;
        h *= 0xC4CEB9FE1A85EC53ULL;
        h ^= h >> 33;
        return h;
    }

    // Lowercase words; every digit becomes '0'; tokens that are only zeros (numbers) are dropped.
    std::vector<std::wstring> Words(const std::wstring& text)
    {
        std::vector<std::wstring> out;
        std::wstring w;
        bool letter = false;
        auto flush = [&]()
        {
            if (!w.empty() && letter) out.push_back(w);
            w.clear();
            letter = false;
        };
        for (wchar_t c : text)
        {
            if (iswdigit(c)) { w.push_back(L'0'); continue; }
            if (iswalnum(c) || c > 0x2E80)
            {
                w.push_back((wchar_t)towlower(c));
                letter = true;
                continue;
            }
            flush();
        }
        flush();
        return out;
    }
}

namespace ContentSketch
{
    Sketch Compute(const std::wstring& text)
    {
        Sketch s;
        const std::vector<std::wstring> words = Words(text);
        s.words = (int)words.size();
        uint64_t exact = kFnvOffset;
        for (const std::wstring& w : words)
        {
            for (wchar_t c : w) Mix(exact, (uint32_t)c);
            Mix(exact, 0x20);
        }
        s.exact = Finish(exact);
        if (words.empty()) return s;
        const size_t n = words.size() >= 3 ? 3 : words.size();
        int votes[64] = {};
        for (size_t i = 0; i + n <= words.size(); ++i)
        {
            uint64_t h = kFnvOffset;
            for (size_t k = 0; k < n; ++k)
            {
                for (wchar_t c : words[i + k]) Mix(h, (uint32_t)c);
                Mix(h, 0x1F);
            }
            h = Finish(h);
            for (int b = 0; b < 64; ++b) votes[b] += ((h >> b) & 1) ? 1 : -1;
        }
        for (int b = 0; b < 64; ++b)
            if (votes[b] > 0) s.simhash |= (1ULL << b);
        return s;
    }

    std::string Format(const Sketch& s)
    {
        char buf[80];
        snprintf(buf, sizeof(buf), "s1:%016llx:%016llx:%d", (unsigned long long)s.simhash, (unsigned long long)s.exact, s.words);
        return buf;
    }

    bool Parse(const std::string& text, Sketch& out)
    {
        unsigned long long a = 0, b = 0;
        int words = 0;
        char tail = 0;
        if (text.size() < 38 || text.compare(0, 3, "s1:") != 0) return false;
        if (sscanf_s(text.c_str() + 3, "%16llx:%16llx:%d%c", &a, &b, &words, &tail, 1) != 3 || words < 0) return false;
        out.simhash = a;
        out.exact = b;
        out.words = words;
        return true;
    }

    int Distance(uint64_t a, uint64_t b)
    {
        uint64_t x = a ^ b;
        int n = 0;
        while (x) { x &= x - 1; ++n; }
        return n;
    }

    bool SameContent(const Sketch& a, const Sketch& b)
    {
        if (a.words == 0 || b.words == 0) return a.words == b.words && a.exact == b.exact;
        if (a.exact == b.exact) return true;
        if (a.words < kMinWords || b.words < kMinWords) return false;
        return Distance(a.simhash, b.simhash) <= kNearBits;
    }
}
