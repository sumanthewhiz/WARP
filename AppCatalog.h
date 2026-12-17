#pragma once
// AppCatalog - predefined one-line and 2-3 sentence summaries of well-known Windows applications.
//
// The catalog ships inside WARP!.exe (RCDATA resource built from data/app_catalog.json) and is
// loaded once into hash indexes keyed by executable file name, full AUMID and package family
// name, so an app's summary is a constant-time lookup and never needs the language model.
//
// role:
//   app      the catalog summary IS the activity summary for this app
//   content  document / image viewers and editors: activity summaries come from the opened
//            document or image; the catalog text is used only when no content is resolved
//   browser  web browsers: activity summaries come from the visited pages
//   system   Windows shell surfaces (Start, Search, lock screen, ...)

#include <string>
#include <vector>

namespace AppCatalog
{
    struct Entry
    {
        std::string id;
        std::string name;
        std::string publisher;
        std::string category;
        std::string role;        // app | content | browser | system
        std::string brief;
        std::string detailed;
        std::vector<std::string> exe;     // lowercase file names
        std::vector<std::string> aumid;   // lowercase AUMIDs or package family names
    };

    // Parses and indexes a catalog document (replaces any loaded catalog). An invalid entry is skipped
    // as a whole and listed in `problems`; returns false only when no usable entry was loaded (the
    // previous catalog then stays). The shipped catalog must load with no problems (tests, CI).
    bool Load(const std::string& json, std::vector<std::string>& problems);
    // Loads the catalog embedded in the executable. Safe to call more than once.
    bool LoadEmbedded(std::vector<std::string>& problems);

    // Lookups: exact AUMID, then its package family ("Family_publisherid!App" -> "family_publisherid"),
    // then the executable file name. Return nullptr when unknown.
    const Entry* Find(const std::wstring& exePathOrName, const std::wstring& aumid);
    const Entry* FindByExe(const std::wstring& exePathOrName);
    const Entry* FindByAumid(const std::wstring& aumid);

    size_t Count();
    int Version();
    // Content checks applied to every entry by Load (exposed for tests and tooling).
    std::vector<std::string> CheckEntry(const Entry& e);
}
