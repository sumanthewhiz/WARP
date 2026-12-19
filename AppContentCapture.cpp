// AppContentCapture.cpp - see AppContentCapture.h.
#include "framework.h"
#include "AppContentCapture.h"
#include "AddressBarReader.h"
#include "AppCatalog.h"
#include "Logger.h"
#include "WebCapture.h"

#include <objbase.h>

namespace
{
    constexpr DWORD kPollMs = 2000;
    constexpr ULONGLONG kRetryMs = 5000;        // a read that found nothing is tried once more, a little later
    constexpr size_t kMinChars = 40;            // less than this says nothing beyond the title

    int64_t NowMs()
    {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        const uint64_t v = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        return (int64_t)((v - 116444736000000000ULL) / 10000);
    }
}

AppContentCapture::~AppContentCapture()
{
    Stop();
}

AppContentCapture::Decision AppContentCapture::Decide(const FocusTracker::ActiveSession& s, const Options& o, bool read,
                                                      int64_t msSinceRead, int activeAtRead, const char** why)
{
    auto result = [why](Decision d, const char* reason)
    {
        if (why) *why = reason;
        return d;
    };
    if (!o.enabled) return result(Decision::Never, "turned off or paused");
    if (s.redacted) return result(Decision::Never, "private or excluded window");
    if (!s.docKey.empty()) return result(Decision::Never, "a document (summarized from its file)");
    if (!s.hwnd || s.exePath.empty()) return result(Decision::Never, "no window");
    if (WebCapture::IsBrowserProcess(s.exePath)) return result(Decision::Never, "a browser (pages are read by web capture)");
    if (const AppCatalog::Entry* e = AppCatalog::Find(s.exePath, s.aumid))
    {
        if (e->role == "browser" || e->role == "system") return result(Decision::Never, "a browser or Windows shell surface");
        // A folder listing names files - possibly in excluded folders, or protected ones (File Explorer's Home lists
        // recent files from everywhere): such a window is known by its title only.
        if (e->category == "file-management") return result(Decision::Never, "a file manager (known by its title only)");
    }
    // A document or image (or an app that shows them) is summarized from its file; one FocusTracker could not match
    // to a recorded file may be excluded or password protected.
    if (ActivityStore::ShowsAFile(s.exePath, s.aumid, s.exeName, s.windowTitle))
        return result(Decision::Never, "a document or image window (summarized from its file)");
    const int dwell = (std::max)(1, o.dwellSeconds);
    // Episode-wide: the session's own counters restart at every 30-second checkpoint.
    if (s.episodeActiveSecs < dwell) return result(Decision::Wait, "not long enough on the window yet");
    if (!read) return result(Decision::Read, "first read");
    if (msSinceRead >= (int64_t)(std::max)(dwell, o.rereadSeconds) * 1000 && s.episodeActiveSecs - activeAtRead >= dwell)
        return result(Decision::Read, "read again");
    return result(Decision::Wait, "read recently");
}

bool AppContentCapture::Start(const FocusTracker* focus, OptionsFn options, Sink sink)
{
    if (m_thread.joinable() || !focus || !sink) return false;
    m_focus = focus;
    m_options = std::move(options);
    m_sink = std::move(sink);
    m_cancel = false;
    m_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_stop) return false;
    m_thread = std::thread([this]() { Run(); });
    return true;
}

void AppContentCapture::Stop()
{
    if (!m_thread.joinable()) return;
    m_cancel = true;
    SetEvent(m_stop);
    m_thread.join();
    CloseHandle(m_stop);
    m_stop = nullptr;
}

AppContentCapture::Stats AppContentCapture::GetStats() const
{
    std::lock_guard<std::mutex> lk(m_statsMtx);
    return m_stats;
}

void AppContentCapture::Run()
{
    SetThreadDescription(GetCurrentThread(), L"WARP app content");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);   // MTA: UI Automation calls never pump messages
    AddressBarReader reader;
    bool ready = false, initFailed = false;
    std::string episode;
    bool read = false;
    int attempts = 0, activeAtRead = 0;
    ULONGLONG readTick = 0, retryAt = 0;
    while (WaitForSingleObject(m_stop, kPollMs) == WAIT_TIMEOUT)
    {
        const Options o = m_options ? m_options() : Options();
        FocusTracker::ActiveSession s;
        if (!o.enabled || !m_focus->GetCurrentSession(s)) continue;
        if (s.episodeId != episode)
        {
            episode = s.episodeId;
            read = false;
            attempts = 0;
            activeAtRead = 0;
            readTick = retryAt = 0;
        }
        const ULONGLONG now = GetTickCount64();
        if (now < retryAt || s.pid == GetCurrentProcessId()) continue;
        if (Decide(s, o, read, read ? (int64_t)(now - readTick) : 0, activeAtRead) != Decision::Read) continue;
        if (!ready)
        {
            ready = reader.Init(500);
            if (!ready)
            {
                if (!initFailed) WARP_LOG_WARN("apps", "UI Automation is unavailable: app windows are summarized from their titles");
                initFailed = true;
                continue;
            }
        }
        // The subject the store gives this window (computed now, from the same title the episode records).
        SubjectRef subject = ActivityStore::SubjectForAppWindow(s.exePath, s.aumid, s.exeName, s.windowTitle);
        if (subject.kind.empty()) subject = ActivityStore::SubjectForApp(s.exePath, s.aumid, s.exeName);
        if (subject.kind.empty()) continue;

        const ULONGLONG started = GetTickCount64();
        std::wstring text;
        std::string detail;
        const AddressBarReader::Status st = reader.ReadWindowText(s.hwnd, o.maxChars, &m_cancel, text, &detail);
        if (st == AddressBarReader::Status::Cancelled || m_cancel.load()) break;
        // A switch, a title change or a private / paused state while reading: the text may describe something else.
        FocusTracker::ActiveSession after;
        const Options now2 = m_options ? m_options() : Options();
        const bool same = now2.enabled && m_focus->GetCurrentSession(after) && after.episodeId == s.episodeId &&
                          after.hwnd == s.hwnd && !after.redacted;
        if (st == AddressBarReader::Status::Ok && same && text.size() >= kMinChars)
        {
            read = true;
            attempts = 0;
            readTick = now;
            activeAtRead = s.episodeActiveSecs;
            AppText t;
            t.subjectKey = subject.key;
            t.episodeId = s.episodeId;
            t.windowTitle = s.windowTitle;
            t.text = std::move(text);
            t.capturedMs = NowMs();
            {
                std::lock_guard<std::mutex> lk(m_statsMtx);
                ++m_stats.reads;
                m_stats.lastReadMs = t.capturedMs;
            }
            // Structural only: never the text, the title or the app's files.
            WARP_LOG_DEBUG("apps", "window text read (%zu characters, %llu ms) [%s]", t.text.size(),
                           (unsigned long long)(GetTickCount64() - started), detail.c_str());
            try { m_sink(std::move(t)); }
            catch (...) { WARP_LOG_ERROR("apps", "window text could not be queued"); }
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(m_statsMtx);
            ++m_stats.failures;
        }
        static const char* const kStatus[] = { "ok", "timeout", "failed", "no window", "unavailable", "cancelled" };
        const int si = static_cast<int>(st);
        WARP_LOG_INFO("apps", "window text not read (attempt %d of 2, %llu ms): %s, %zu characters%s [%s]", attempts + 1,
                      (unsigned long long)(GetTickCount64() - started), si >= 0 && si < 6 ? kStatus[si] : "?", text.size(),
                      same ? "" : ", window changed", detail.c_str());
        if (++attempts >= 2)
        {
            read = true;                    // tried twice: again at the next re-read
            readTick = now;
            activeAtRead = s.episodeActiveSecs;
        }
        else retryAt = now + kRetryMs;
    }
    reader.Shutdown();
    if (SUCCEEDED(co)) CoUninitialize();
}
