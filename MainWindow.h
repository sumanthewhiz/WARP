// MainWindow - the WARP window: a header with recording controls, tabs (Overview, Activity, Summaries,
// Search, Status), a command bar per tab, the formatted content (UiViews in a read-only RichEdit) and a
// status bar. Per-monitor DPI aware, light or dark (following Windows unless chosen), keyboard
// accessible (Tab, arrows, Ctrl+1-5, Ctrl+F, F5). Data comes from the in-process API on worker threads.
// WARP!.cpp owns the window procedure and forwards messages to HandleMessage.
#pragma once

#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>

namespace MainWindow
{
    enum class Tab : int { Overview, Activity, Summaries, Search, Status };

    // What the window needs from the process.
    struct Host
    {
        std::function<std::string(const std::string& request)> call;   // in-process API (called on worker threads)
        std::function<bool()>                                   ready;  // storage and the API are up
        std::function<bool()>                                   paused; // recording is paused now
        std::function<bool(int64_t untilUtc)>                   setPausedUntil;   // 0 resumes; INT64_MAX: until resumed
        std::function<bool()>                                   clearAll;         // secure wipe (called on a worker thread)
        std::function<void()>                                   exit;             // quit WARP
        std::function<std::wstring(const std::string& exe)>     appName;          // "WINWORD.EXE" -> "Microsoft Word"
        std::wstring                                            version;
        std::wstring                                            dataDir;
    };

    // First thing in the UI process, before any window (including dialogs) exists: per-monitor DPI
    // awareness and the common controls.
    void PrepareProcess();
    // Before the main window is created: fonts, RichEdit, GDI+, appearance.
    void Init(HINSTANCE instance, Host host);
    // After CreateWindow: creates the child controls (the window starts hidden).
    void Create(HWND window);
    // Window messages the UI handles (layout, painting, controls, results); true when handled.
    bool HandleMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam, LRESULT& result);
    // Keyboard navigation and shortcuts; call from the message loop before TranslateMessage.
    bool PreTranslate(MSG& msg);
    // Shows (or brings forward) the window; the first time at a comfortable size, centered.
    void Show(Tab tab);
    void Show();
    // Recording was paused or resumed elsewhere (tray, policy expiry).
    void OnRecordingChanged();
    // Asks for confirmation, deletes and reports. seconds = 0 deletes everything.
    void DeleteActivity(int64_t seconds, const wchar_t* label);
    void Shutdown();

    // Dialogs shown before the window has content.
    bool AskConsent(HWND owner);        // true: start recording; false: start paused
    bool AskInstall();                  // true: install now
}
