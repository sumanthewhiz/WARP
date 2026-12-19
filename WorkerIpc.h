#pragma once
// WorkerIpc - sandboxed helper processes and their framed pipe protocol.
//
// WARP never parses document/image content or runs the language model inside its own (usually
// elevated) process. It starts helper processes from the same executable (`--content-worker`,
// `--inference-worker`) and talks to them over a private, single-instance duplex named pipe whose
// client end is inherited by the worker. Each worker runs:
//   * with a restricted token: every privilege except SeChangeNotify removed, Administrators
//     deny-only, low (or, if that cannot start, medium) mandatory integrity level;
//   * inside its own job object: killed when WARP closes the job (WARP exit or crash), one active
//     process (cannot spawn children), committed-memory cap, the same single-CPU affinity as WARP,
//     below-normal priority, no Windows Error Reporting dialogs;
//   * with process mitigations (child-process creation blocked, extension points disabled, no
//     remote / low-label image loads, bottom-up + high-entropy ASLR, strict handle checks, heap
//     termination on corruption) and an inheritance allow-list of exactly two handles.
//
// Frame (little-endian): u32 magic 'WRPW' | u32 header bytes | u32 payload bytes | header | payload.
// The header is a UTF-8 JSON object; the payload carries binary data (decoded RGB pixels).

#include <windows.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace WorkerIpc
{
    constexpr uint32_t kMagic = 0x57505257;          // "WRPW"
    constexpr uint32_t kMaxHeader = 8u << 20;        // 8 MiB
    constexpr uint32_t kMaxPayload = 64u << 20;      // 64 MiB

    struct Frame
    {
        std::string header;     // JSON text
        std::string payload;    // optional binary
    };

    std::string Encode(const Frame& f);

    // Incremental decoder (pure; unit tested).
    class Decoder
    {
    public:
        enum class Status { NeedMore, Ready, Error };
        // Consumes bytes; returns Ready once a whole frame is buffered (Take() it), Error on a
        // malformed or oversized frame. Bytes after a complete frame stay buffered.
        Status Feed(const char* data, size_t n);
        Status Poll();                 // re-evaluates buffered bytes without new input
        Frame Take();
        const std::string& Error() const { return m_error; }
        size_t Buffered() const { return m_buf.size(); }
    private:
        std::string m_buf;
        std::string m_error;
        bool m_ready = false;
        Frame m_frame;
    };

    // ---- worker side (synchronous handle) ----
    bool ReadFrame(HANDLE h, Frame& out, std::string& error);   // false on EOF / error
    bool WriteFrame(HANDLE h, const Frame& f);

    struct WorkerArgs
    {
        HANDLE ipc = nullptr;        // inherited pipe client end
        HANDLE abort = nullptr;      // inherited manual-reset event: abandon the current request
        DWORD_PTR affinity = 0;      // single-CPU mask chosen by the parent
        DWORD parentPid = 0;
        std::vector<std::pair<std::wstring, std::wstring>> options;   // --name value pairs after the mode
        std::wstring Option(const wchar_t* name) const;
    };
    // Parses "--ipc <n> --abort <n> --affinity <hex> --parent <pid> [--x value]..." (false = invalid).
    bool ParseWorkerArgs(int argc, wchar_t** argv, WorkerArgs& out);
    // Hardening every worker applies at entry: error modes, DLL search, affinity, own-token check.
    void PrepareWorkerProcess(const WorkerArgs& args);

    // ---- parent side ----
    struct LaunchOptions
    {
        std::wstring exePath;                       // empty = this executable
        std::wstring mode;                          // e.g. L"--content-worker"
        std::vector<std::pair<std::wstring, std::wstring>> options;   // extra --name value pairs
        SIZE_T memoryLimitBytes = 0;                // job committed-memory cap per process (0 = none)
        DWORD_PTR affinity = 0;                     // 0 = parent's current affinity
        DWORD priorityClass = BELOW_NORMAL_PRIORITY_CLASS;
        bool sandbox = true;                        // restricted token + mitigations
        bool preferLowIntegrity = true;             // fall back to medium when low cannot start
        std::wstring tempDir;                       // TEMP/TMP for the worker (writable at its integrity)
    };

    struct SandboxInfo
    {
        bool restrictedToken = false;
        std::string integrity;                      // low | medium | high | system | unknown
        bool jobAssigned = false;
        bool uiRestricted = false;
        bool mitigations = false;
        bool childProcessBlocked = false;
        std::string degraded;                       // why a stronger setting was not applied
        std::string hello;                          // the worker's handshake header (JSON)
    };

    class WorkerProcess
    {
    public:
        enum class Result { Ok, Timeout, Exited, Cancelled, ProtocolError, IoError, NotRunning };

        WorkerProcess() = default;
        ~WorkerProcess();
        WorkerProcess(const WorkerProcess&) = delete;
        WorkerProcess& operator=(const WorkerProcess&) = delete;

        bool Start(const LaunchOptions& options, std::string& error);
        // One request/response exchange. On timeout the worker is killed; when `cancel` (any
        // event) is signalled the worker's abort event is set and it gets `cancelGraceMs` to answer
        // before it is killed. Never blocks longer than timeoutMs + cancelGraceMs.
        Result Call(const Frame& request, Frame& response, DWORD timeoutMs, HANDLE cancel = nullptr, DWORD cancelGraceMs = 5000);
        void Stop(DWORD graceMs = 3000);            // close the pipe, wait, then terminate the job
        bool IsRunning() const;
        DWORD Pid() const { return m_pid; }
        DWORD ExitCode() const;
        const SandboxInfo& Sandbox() const { return m_sandbox; }
        uint64_t PeakCommitBytes() const;           // job peak process memory
        static const char* ResultName(Result r);

    private:
        bool Launch(const LaunchOptions& o, bool lowIntegrity, bool uiLimits, std::string& error, DWORD handshakeMs = 20000);
        bool WriteAll(const std::string& bytes, DWORD timeoutMs, Result& result);
        void Kill();
        void CloseHandles();

        HANDLE m_pipe = nullptr;        // server end (overlapped)
        HANDLE m_abort = nullptr;       // shared with the worker
        HANDLE m_process = nullptr;
        HANDLE m_job = nullptr;
        HANDLE m_ioEvent = nullptr;
        DWORD m_pid = 0;
        Decoder m_decoder;
        SandboxInfo m_sandbox;
    };

    // Integrity level of the current process token: low | medium | high | system | unknown.
    std::string CurrentIntegrity();
    bool CurrentProcessElevated();
}
