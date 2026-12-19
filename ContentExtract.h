#pragma once
// ContentExtract - turns a captured document or image into model input.
//
// Runs ONLY inside the sandboxed `--content-worker` process (see WorkerIpc.h). The parent sends
// one request per file and receives normalized text (documents) or downscaled RGB pixels (images).
//
//   Documents (.doc/.docx/.ppt/.pptx/.xls/.xlsx/.rtf/.pdf, OpenDocument, HTML, ...) are read with
//   the Windows IFilter registered for the extension (LoadIFilter - the same filters Windows Search
//   uses). Office Open XML files with no registered filter fall back to reading the package parts
//   (Packaging API + XmlLite). Plain-text formats (.txt, .md, source code, ...) are read directly
//   with encoding detection. Images are decoded with WIC (any installed codec), EXIF-oriented,
//   composited over white and scaled to the model's pixel budget.
//
// Cloud placeholders (OneDrive "online-only" files) are never read, so summarizing can never
// trigger a download.

#include <cstdint>
#include <string>

namespace ContentExtract
{
    enum class Kind { None, Document, Plaintext, Image };

    // Extension (with or without the dot, any case) -> how the content is read.
    Kind ClassifyExtension(const std::wstring& ext);
    Kind ClassifyPath(const std::wstring& path);
    std::wstring ExtensionOf(const std::wstring& path);          // lowercase, with dot ("" if none)
    // Human label for prompts: "Word document", "PDF document", "Markdown file", "C++ source file", ...
    std::string TypeLabel(const std::wstring& ext);
    bool IsOfficeOpenXml(const std::wstring& ext);
    // True when the file starts with the OLE compound-file signature. An Office Open XML file stored that way is
    // encrypted (a password to open, or rights management). Reads 8 bytes; never call it for a cloud placeholder.
    bool IsCompoundFile(const std::wstring& path);

    // ---- pure helpers (unit tested) ----
    // Decodes raw file bytes: BOM (UTF-8/UTF-16LE/UTF-16BE), BOM-less UTF-8 or UTF-16, else the ANSI
    // code page. Returns false for binary content (NUL bytes that are not UTF-16). `truncated` input
    // (a prefix of the file) may end inside a multi-byte sequence; that tail is dropped.
    bool DecodeText(const std::string& bytes, std::wstring& out, std::string& encoding, bool truncated);
    // Whitespace/control normalization for model input: CRLF->LF, tabs/space runs collapsed, more
    // than one blank line collapsed, control and zero-width characters removed, trimmed.
    std::wstring NormalizeText(const std::wstring& in);
    // Truncates to at most maxChars, preferring a paragraph, sentence or word boundary in the last
    // 25%. `truncated` reports whether anything was removed.
    std::wstring TruncateText(const std::wstring& in, size_t maxChars, bool& truncated);
    // Pixel budget: scaled size that keeps the aspect ratio, fits maxSide and maxPixels (never
    // upscales; never below 1x1).
    void FitSize(uint32_t w, uint32_t h, uint32_t maxSide, uint32_t maxPixels, uint32_t& outW, uint32_t& outH);

    // ---- worker side ----
    // Entry point of `WARP!.exe --content-worker ...`; returns the process exit code.
    int RunWorker(int argc, wchar_t** argv);
}
