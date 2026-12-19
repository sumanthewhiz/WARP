#pragma once
// AppContext - what an application window is showing, read from its title.
//
// Apps put the thing on screen in their window title next to their own name:
//   "Chat | Arun Prasath Baskaran, Naveen Krishnan Ramasamy +3 | Microsoft Teams"
//   "Re: Search. Find. Repeat. - Message (HTML)"              (Outlook, an open message)
//   "HydChat - someone@contoso.com - Outlook"                 (Outlook, a mail folder)
//   "Solo Trip 1 - Mangalore Udupi - File Explorer"
//   "WARP Codebase Explorations - GitHub Copilot"             (Windows Terminal running a command-line app)
// FromTitle drops the app's own name, account e-mail addresses, unread counters and app chrome. It splits the
// title only at the separator the app itself used next to its name (a chat may well be called "A - B"), and
// reports what is left: the app section the title names ("Chat", "Calendar", "Message", "Folder"), the topic
// within it and, for chat apps, the people the title lists. Pure (no Windows calls); unit tested.

#include <string>
#include <vector>

namespace AppContext
{
    constexpr size_t kMaxChars = 120;

    struct AppNames
    {
        std::wstring name;          // display / catalog name ("Microsoft Teams", "Outlook (classic)")
        std::wstring exeName;       // executable file name ("ms-teams.exe")
        std::wstring category;      // catalog category: communication, meetings, social, email, file-management, ...
    };

    struct Info
    {
        std::wstring section;               // the app section the title names ("Chat", "Calendar", "Message", "Folder")
        std::wstring topic;                 // the conversation, folder, message or session
        std::vector<std::wstring> people;   // the people a chat title lists
        int          morePeople = 0;        // "+3" after them
        std::wstring key;                   // lowercase "section | topic" identity ("" = the title names only the app)
        std::wstring what;                  // phrase for display and summaries ("Chat with A, B and 3 others")
        bool empty() const { return key.empty(); }
    };

    Info FromTitle(const std::wstring& title, const AppNames& app);

    // "A", "A and B", "A, B and C", "A, B and 3 others" (more = people beyond the names).
    std::wstring PeoplePhrase(const std::vector<std::wstring>& people, int more);
}
