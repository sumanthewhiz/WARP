#pragma once
// AppContentCapture - reads what the foreground application window shows, so an app's summary can say what the
// person did in it (a chat's topic and people, the mail being read, a terminal session) instead of what the
// application is.
//
// A thread polls the current focus session (FocusTracker) every 2 seconds. Once the person has been active on a
// window for AppContentDwellSeconds (over the whole focus episode), its text is read through UI Automation
// (AddressBarReader::ReadWindowText:
// bounded; never a password field or what is typed in an edit box) and handed to the summary engine together with
// the subject the store gives that window (ActivityStore::SubjectForAppWindow, else the app). While the person
// stays on the window it is read again every 5 minutes; the engine skips the model when the text has not changed.
//
// Never read: browsers (WebCapture reads pages); windows that show a file (ActivityStore::ShowsAFile: apps that show
// documents or images, and titles that name such a file) - summarized from the file when it resolves, and otherwise
// possibly excluded or password protected; file managers (their listings name files from anywhere, excluded and
// protected ones included); documents in excluded folders, private or excluded windows (FocusTracker's redaction);
// excluded apps (FocusTracker never tracks them); Windows shell surfaces; WARP itself; and anything while capture is
// paused or summaries, app summaries or app content are turned off. The text lives in memory only until it is
// summarized.

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "FocusTracker.h"
#include "SummaryEngine.h"

class AppContentCapture
{
public:
    struct Options
    {
        bool   enabled = true;          // summaries, app summaries and app content on; capture not paused
        int    dwellSeconds = 15;       // active seconds on a window before it is read
        int    rereadSeconds = 300;     // read again while the person stays on it
        size_t maxChars = 6000;
    };
    using OptionsFn = std::function<Options()>;
    using Sink = std::function<void(AppText&&)>;

    AppContentCapture() = default;
    ~AppContentCapture();
    AppContentCapture(const AppContentCapture&) = delete;
    AppContentCapture& operator=(const AppContentCapture&) = delete;

    bool Start(const FocusTracker* focus, OptionsFn options, Sink sink);
    void Stop();
    bool IsRunning() const { return m_thread.joinable(); }

    struct Stats
    {
        uint64_t reads = 0;             // window texts handed to the engine
        uint64_t failures = 0;          // reads that found no usable text (or the window changed meanwhile)
        int64_t  lastReadMs = 0;
    };
    Stats GetStats() const;

    // Whether the current session's window is read now (pure; unit tested). `read`: this episode was read already;
    // `msSinceRead` / `activeAtRead`: when, and at how many active seconds.
    enum class Decision { Read, Wait, Never };
    static Decision Decide(const FocusTracker::ActiveSession& s, const Options& o, bool read, int64_t msSinceRead,
                           int activeAtRead, const char** why = nullptr);

private:
    void Run();

    const FocusTracker* m_focus = nullptr;
    OptionsFn m_options;
    Sink m_sink;
    std::thread m_thread;
    HANDLE m_stop = nullptr;
    std::atomic<bool> m_cancel{ false };
    mutable std::mutex m_statsMtx;
    Stats m_stats;
};
