# WARP — Windows Activity Reasoning Platform

[![Version](https://img.shields.io/badge/version-7.1.0-informational)](#install)
[![Platform](https://img.shields.io/badge/Windows%2010%2F11-ARM64%20%C2%B7%20x64-0078d6)](#requirements)
[![Model](https://img.shields.io/badge/model-Qwen3.5%202B%20%2F%200.8B%20(local)-2ea44f)](ARCHITECTURE.md#9-model-runtime)
[![CPU](https://img.shields.io/badge/CPU-one%20core-orange)](ARCHITECTURE.md#2-processes-and-the-single-processor-guarantee)
[![API](https://img.shields.io/badge/API-v3%20named%20pipe-d93025)](API.md)

WARP is a Windows agent that understands what you work on. It records which documents, images,
apps and web pages you use, and for each of them it keeps a one-line and a two-to-three-sentence
summary of **what it is about** — written from the item's content (for an app, from what its window
showed) by a Qwen3.5 model that runs entirely on your PC. From those it writes brief and detailed summaries of any period ("the last
hour", "this morning", every hour of the day). Other apps, such as a search app, read all of it
through a local API to understand what matters to you.

```text
Q3 Marketing Budget Review.docx  (Word, 12 min, edited)
  Q3 budget review for the Contoso Cold Brew launch, allocating $1.2 million across channels.
  The approved budget splits $1.2 million between social media, in-store tastings and billboards,
  and recommends moving $150k from billboards to tastings to improve conversion.

Last hour
  Reviewed the Q3 cold brew marketing budget and researched the cold brew market.
```

Everything stays on the PC: no cloud service, no telemetry. WARP never uses more than one
processor core, reads content only inside a locked-down helper process, and stores only the
summaries — never the content itself.

- [What WARP does](#what-warp-does)
- [Requirements](#requirements)
- [Install](#install)
- [Using WARP](#using-warp)
- [Settings](#settings)
- [Privacy and security](#privacy-and-security)
- [Performance](#performance)
- [For app developers](#for-app-developers)
- [Building from source](#building-from-source)
- [Testing](#testing)
- [Repository layout](#repository-layout)
- [Known limitations](#known-limitations)
- [Documentation](#documentation)
- [License](#license)

## What WARP does

**Captures real activity, not system noise.** File opens, creates, saves, renames and downloads;
app launches; foreground sessions with active, passive and idle time; browser pages (canonical,
privacy-filtered URLs); presence. Indexers, antivirus scanners and sync engines touch files all
the time — WARP only treats an item as used when you open it explicitly, an app you use edits it,
it is in the foreground while you work, or you launch or visit it.

**Summarizes every item it records:**

| Kind | How the summary is made |
| --- | --- |
| Documents | Text read with the Windows IFilters — the same filters Windows Search uses (Word, Excel, PowerPoint, PDF, RTF, OpenDocument, HTML, ...) — or directly for plain text, Markdown and source code; summarized by Qwen3.5. A file whose size and last-modified time have not changed since its summary is not read again |
| Images | Decoded with the Windows Imaging Component (any installed codec, EXIF orientation applied) and described by Qwen3.5's vision model; unchanged files are not described again |
| Apps | **What the window showed.** After you have used a window for 15 seconds its visible text — a chat, an e-mail, a terminal's screen — is read through UI Automation and summarized by Qwen3.5. Windows that show a document or image are summarized from the file instead, and file managers by their title only (a folder listing can name files from anywhere). Until then, or when an app shows no text, what its **title** names: a chat and its people ("Chat with Alice Smith and Bob Jones in Microsoft Teams"), a mail folder or message, a folder. Only an app whose window names nothing more uses its description from the 331-app catalog that ships inside WARP (other apps: their version information) |
| Web pages | The visible text of a page you keep in the foreground for 10 seconds, read through UI Automation and summarized by Qwen3.5. A page that has not changed (a near-duplicate check that ignores counters and clocks) keeps its summary; a changed page is summarized again at most every 30 minutes. Browser profile names ("- Work") are not part of page titles |

Each summary has a **brief** (one line) and a **detailed** version (two or three sentences) and is
stored with the activity it describes; an item that changes gets a new summary version, and the
activity of each time keeps the version that described it then. Read text is never stored — only
the summaries. **Password-protected and encrypted documents are never recorded at all.**

**Summarizes periods.** For any time window — and automatically for every hour — WARP picks the
most significant items, writes the detailed summary from their two-to-three-sentence summaries and
then condenses the brief one from that detailed text, so both say what you worked on, not only which
files you used. While a newer summary of a period is being written, the one written minutes earlier
is shown.

**Shares it with apps.** A local named-pipe API (v3) answers "what is this file about?", "what was
the user doing in the last hour?", "find the page I read about X" and helps a search app rank its
results by what you are working on. See [API.md](API.md).

## Requirements

| | |
| --- | --- |
| Windows | Windows 10 version 1709 or later, Windows 11 |
| Processor | ARM64 or x64 |
| Disk | About 2.1 GB for the program with the default model (Qwen3.5-2B); about 0.8 GB more for the optional 0.8B model |
| Memory | About 2-3 GB while the 2B model works (1.4-1.8 GB with 0.8B); the model is unloaded after 5 idle minutes. WARP itself uses about 60 MB |
| Rights | Administrator rights once, to install (WARP's kernel file and launch capture needs an elevated logon task) |

Office Open XML files are read even without Office installed. Legacy binary Office files
(`.doc`, `.xls`, `.ppt`) and other formats need their IFilter (Windows includes filters for PDF,
RTF, HTML, text and the legacy Office formats).

## Install

From a release package (or a build output folder):

```powershell
.\WARP!.exe --install
```

This asks for administrator approval once, copies WARP to `%ProgramFiles%\WARP` and registers a
per-user scheduled task (`\WARP\WARP Agent - <SID>`) that starts WARP elevated and hidden at every
sign-in. On first start WARP explains what it records and that a local AI model reads the content of
the items you open; if you decline, WARP starts paused.

The default model, Qwen3.5-2B, is included. To use the smaller, faster Qwen3.5-0.8B instead:

```powershell
pwsh scripts\fetch_models.ps1 -Only qwen3.5-0.8b        # from a source checkout
# copy models\qwen3.5-0.8b next to WARP!.exe (into %ProgramFiles%\WARP\models\), then:
reg add HKCU\Software\WARP /v SummaryModel /t REG_SZ /d qwen3.5-0.8b /f
```

Uninstall:

```powershell
& "$env:ProgramFiles\WARP\WARP!.exe" --uninstall                 # stop WARP, remove the task and the program
& "$env:ProgramFiles\WARP\WARP!.exe" --uninstall --remove-data   # ... and delete %LOCALAPPDATA%\WARP
```

Upgrading from WARP 7.0: install over it; the database is upgraded in place (schema 6 to 7) and
keeps its history. Upgrading from WARP 6: install over it. WARP 7 removes the files WARP 6 shipped
(ONNX Runtime, old models), keeps the old database untouched as `activity.db.v<version>-<time>` and
starts a new one — WARP 7 does not migrate WARP 6 data. An archived WARP 6 database can be large;
delete it once you no longer need it.

## Using WARP

WARP runs in the background. Its tray icon shows whether it is recording, paused or degraded.

**Tray menu.** *Open* (or double-click) shows the window; *Status*; *Pause for 1 hour* /
*Pause until tomorrow* (06:00) or *Resume recording*; *Delete activity* → last 15 minutes, last hour,
today, or everything; *Exit* (until the next sign-in).

**Window.** Five tabs, each with only the controls it uses:

| Tab | Shows | Controls |
| --- | --- | --- |
| Overview | The summary of a period - *In brief* and *In detail* - with the items it is based on and their one-line summaries, and whether the model wrote it; while a newer one is being written, the earlier one is shown with a note | Period, kinds of items, Refresh |
| Activity | What you used, newest first and grouped by day: each item, what you did with it (opened, edited, visited, launched, how long) and its summary | Period, kinds, *Details* (the 2-3 sentence summaries), Refresh |
| Summaries | Stored overviews of past periods, including the hourly digests | Period (24 hours, 7 or 30 days), *Details*, Refresh |
| Search | Items whose names or summaries match, with where they are and when they were last used | Search box, kinds, *Details*, Search |
| Status | Health in plain language: each capture source (including how many app windows were read), the model and its queue, summaries reused, the one-core limit and its moves, storage and withheld documents, log warnings | *Copy details* (the full status as JSON), Refresh |

The header has *Pause* (for 15 minutes, 1 hour or until tomorrow morning) / *Resume*, and the
**⋯** menu: *Delete activity* (last 15 minutes, last hour, today, or everything - always confirmed
first), *Appearance* (use the Windows setting, light or dark), *Show raw API responses* (each tab
shows the response it was built from, with local times), *About WARP* and *Exit WARP*. The status bar
shows whether WARP is recording, what the model is doing and how much is waiting, and the processor
WARP runs on.

Keyboard: **Ctrl+1** to **Ctrl+5** switch tabs, **Ctrl+F** searches, **F5** refreshes, **Enter** runs a
search and **Esc** clears it; **Tab** moves between controls. The window is per-monitor DPI aware and
follows the Windows light or dark mode unless *Appearance* says otherwise. Its preferences are kept
under `HKCU\Software\WARP\UI`: `Appearance` (0 follows Windows, 1 light, 2 dark) and
`RawResponses` (0 or 1).

### Command line

| Command | Effect |
| --- | --- |
| `--install` / `--uninstall [--remove-data]` | Install or uninstall for the current user (asks for administrator approval) |
| `--start` | Start the installed agent now (runs the logon task, no prompt) |
| `--status` | Print the running agent's status (JSON) |
| `--context [minutes]` | Print the context summary of the last *minutes* (default 60) |
| `--activity [minutes]` | Print the activity of the last *minutes* with summaries |
| `--search <text>` | Search names and summaries |
| `--pause [minutes]` / `--resume` | Pause recording (default 60 minutes) or resume |
| `--purge-hours <n>` / `--purge-domain <host>` / `--purge-path <folder>` | Delete the last *n* hours, a site, or a folder |
| `--summarize-file <path> [--model qwen3.5-2b\|qwen3.5-0.8b] [--max-chars n]` | Summarize one document or image without a running agent and print the result (JSON); exit code 0 when the model wrote the summary, 3 for a fallback |
| `--headless`, `--show`, `--data-dir <folder>` | Start hidden (the logon task does), show the window anyway, use another data folder |

The query and control verbs talk to the running agent in the same Windows session; exit code 2
means WARP is not running there.

### Files

| Path | Contents |
| --- | --- |
| `%ProgramFiles%\WARP\` | `WARP!.exe`, the llama.cpp runtime DLLs, `models\`, documentation, `licenses\` |
| `%LOCALAPPDATA%\WARP\activity.db` | The database ([SCHEMA.md](SCHEMA.md)) |
| `%LOCALAPPDATA%\WARP\logs\warp.log` | Log (5 files × 5 MB); verbosity `LogLevel` |
| `%LOCALAPPDATA%\WARP\dumps\` | Crash dumps (newest 5); after a crash Windows restarts WARP |
| `%LOCALAPPDATA%Low\WARP\worker-tmp` | Temporary folder of the low-integrity helper processes |

## Settings

Settings are registry values under `HKCU\Software\WARP` (per user) or
`HKLM\Software\Policies\WARP` (administrator policy, which wins and locks the value). WARP re-reads
them every 30 seconds.

**Summaries**

| Value | Type | Default | Meaning |
| --- | --- | --- | --- |
| `SummariesEnabled` | DWORD | 1 | Summarize items and periods |
| `SummaryModel` | string | `qwen3.5-2b` | `qwen3.5-2b` or `qwen3.5-0.8b` (the other one is used if the chosen one is missing) |
| `SummarizeDocuments`, `SummarizeImages`, `SummarizeWebPages`, `SummarizeApps` | DWORD | 1 | Per kind; off means no summaries of that kind are written (and, for web pages and apps, no text is read) |
| `SummarizeAppContent` | DWORD | 1 | Read and summarize what app windows show; 0 = app windows are summarized from their titles only |
| `SummarizeOnBattery` | DWORD | 1 | Summarize while on battery power |
| `MaxDocumentChars` | DWORD | 3000 | Characters of a document or page given to the model (500-16000) |
| `WebPageDwellSeconds` | DWORD | 10 | Seconds a page must stay in the foreground before its text is read (3-600) |
| `AppContentDwellSeconds` | DWORD | 15 | Seconds of use of an app window before its text is read (10-600) |
| `ContextRefreshMinutes` | DWORD | 15 | Background refresh of the last hour's summary (0 = off, up to 1440) |
| `ModelIdleSeconds` | DWORD | 300 | Unload the model after this long without work (30-86400) |
| `CpuCore` | DWORD | -1 (automatic) | Logical processor WARP runs on (0-63); automatic picks the most efficient core and moves to an idle one when other programs keep it busy |

**Capture and privacy**

| Value | Type | Default | Meaning |
| --- | --- | --- | --- |
| `CaptureFiles`, `CaptureAppLaunch`, `CaptureFocus`, `CaptureWeb`, `CapturePresence`, `CapturePrint` | DWORD | 1 | Capture sources |
| `CaptureUsnJournal`, `CaptureRecentItems`, `CaptureOfficeMru` | DWORD | 1 | File capture sources |
| `CaptureClipboardMetadata` | DWORD | 0 | Which app put what kind of data on the clipboard (never the content) |
| `DropPrivateBrowsing` | DWORD | 1 | Never record InPrivate / Incognito / private windows |
| `ExcludedApps` | multi-string | — | Executable names never recorded or read, e.g. `keepass.exe` |
| `ExcludedTitlePatterns` | multi-string | — | Window titles (substrings) never recorded |
| `ExcludedDomains` | multi-string | — | Sites (and their subdomains) never recorded or read |
| `ExcludedPathPrefixes` | multi-string | — | Folders never recorded or read |
| `UrlQueryAllowlist` | multi-string | — | Extra URL query parameters to keep in recorded URLs |
| `EncryptDataDir` | DWORD | 1 | EFS-encrypt `%LOCALAPPDATA%\WARP` |
| `RawRetentionDays` | DWORD | 30 | Keep raw activity (1-3650) |
| `SummaryRetentionDays` | DWORD | 395 | Keep items, their summaries and context summaries after last use (7-3650) |
| `AwayAfterSeconds` | DWORD | 300 | No input for this long means away (30-86400) |

**API access** (see [API.md](API.md#access-control)): `ApiAllowedClients`,
`ApiRestrictActivityScope`, `ApiActivityClients`, `ApiAllowAppContainerClients`.
**Diagnostics:** `LogLevel` (0 debug - 3 error, default 1).

## Privacy and security

- **Content is read, never kept.** Document, page, app-window and image content exists only in
  memory, inside WARP's helper processes and the request to the local model; only the summaries are
  stored, and a window's text is never stored even as an excerpt. Keystrokes, screenshots and
  clipboard contents are never recorded.
- **Never read:** private browsing windows, sign-in pages, excluded apps, sites, titles and folders,
  password-protected documents, online-only cloud files (reading would download them), network
  locations; the windows of documents and images (they are read from their files, when WARP can tell
  which file) and of file managers; in app windows, password fields and anything typed into an edit box.
- **Protected documents are never recorded.** A password-protected or encrypted document (an Office
  file stored encrypted, or a file its reader reports as password protected) is not recorded at all —
  not even its name, including window titles that name it — and whatever was recorded about it before
  is deleted. WARP keeps only hashes of each such item's path and name, so they stay out.
- **Locked-down helpers.** Content is parsed and the model runs in separate processes with a
  restricted, low-integrity token, no privileges, a memory cap, no child processes and the same
  single processor. Code exploiting a broken parser could not change your files or settings or
  start programs.
- **Prompt injection and secrets.** Text inside a document cannot act as instructions to the model
  (it is tokenized as plain data and the output format is fixed); passwords, card numbers and
  key-like strings are redacted before the model sees the content and again in its output.
- **Your controls.** Pause, per-kind switches, exclusions, deletion by time, item, site or folder,
  or everything; deleting history deletes its summaries.
- **Local only.** The database folder is accessible only to you, SYSTEM and Administrators and is
  EFS-encrypted by default; the API pipe accepts local clients only. WARP makes no network calls.

## Performance

WARP is designed to be invisible: one processor core at most, below-normal priority for model
work, and no work on battery if you turn `SummarizeOnBattery` off. When other programs keep WARP's
core busy, WARP and its helpers move together to an idle core (at most once every 10 seconds) instead
of waiting. Unchanged documents, images, pages and windows are not summarized again.

| | Qwen3.5-0.8B | Qwen3.5-2B (default) |
| --- | --- | --- |
| Document (end to end) | about 25 s (p50 26 s, p95 32 s) | about a minute (p50 63 s, p95 78 s) |
| Image | about 50 s (p95 57 s) | about 2 minutes (p95 131 s) |
| Known app | instant (catalog) | instant (catalog) |
| Model memory while working (documents / images) | 1.4 / 1.8 GB | 2.1 / 3.0 GB |

Measured on one core of a Snapdragon X Elite. Summaries take longer when that core is busy with
other work: they yield to you. Details: [ARCHITECTURE.md](ARCHITECTURE.md#16-performance).

## For app developers

Read [API.md](API.md). In short: connect to `\\.\pipe\WarpFileActivityAPI-<SessionId>`, send
`{"op":"GetSubjectSummaries","keys":["C:\\path\\file.docx"]}` or
`{"op":"GetContextSummary","window_secs":3600}`, and keep working when WARP is not there.

[FindMyFile](https://github.com/sumanthewhiz/find-my-file) is a showcase consumer (its `dev`
branch targets API v2; with WARP 7 it shows its baseline results until it is updated to v3).
WARP's contract is designed for any app: stable keys in any spelling, explicit statuses instead
of silent gaps, bounded and explainable search adjustments, and graceful fallback everywhere.

## Building from source

Prerequisites: Visual Studio 2022 (toolset v143) or 2026 (v145) with the *Desktop development with
C++* workload and the ARM64 and/or x64 build tools; PowerShell 7; Python 3.12 for the tests.

```powershell
git clone https://github.com/sumanthewhiz/WARP.git -b warp-detailed-summaries
cd WARP
pwsh scripts\fetch_models.ps1                    # models + llama.cpp runtime (about 2.7 GB), verified by SHA-256
msbuild "WARP!.sln" /p:Configuration=Release /p:Platform=x64 /m      # or /p:Platform=ARM64
```

The output folder (`x64\Release` or `ARM64\Release`) contains `WARP!.exe`, the llama.cpp DLLs, the
Visual C++ runtime DLLs they need and `models\` — ready to run (`WARP!.exe --headless`) or install.
Without the downloads WARP still builds and runs; summaries then fall back to metadata.

Every download is pinned in `scripts\models.lock.json` (Hugging Face commit revisions and the
llama.cpp release, with sizes and SHA-256). To move to a new model or runtime revision, edit the
lock, run `pwsh scripts\fetch_models.ps1 -UpdateLock`, review the diff, update the vendored headers
in `third_party\llama.cpp` for a new runtime, and run the full test and evaluation suite.

## Testing

[TESTING.md](TESTING.md) describes the test layers, the synthetic labeled corpus, the quality gates
and every test. In short:

```powershell
msbuild tests\WarpTests.vcxproj /p:Configuration=Release /p:Platform=x64 /m
build\tests\x64\Release\WarpTests.exe                                     # 213 native tests
python tests\eval\summary_quality.py --warp-exe "x64\Release\WARP!.exe"   # summary quality gates
python tests\run_tests.py                                                 # Python tests
```

CI (`.github\workflows\build.yml`) builds ARM64 and x64, runs the native tests (including the
real-model suite on one processor), the search and summary quality gates and a live headless
integration test, and publishes signed (when configured) packages with `SHA256SUMS.txt`.

## Repository layout

| Path | Contents |
| --- | --- |
| `WARP!.cpp` | Entry point, worker dispatch, CPU limit, tray, command line |
| `MainWindow.*`, `UiViews.*` | The window; the views built from API responses (unit-tested without a window) |
| `CpuLimit.*`, `WorkerIpc.*` | Single-processor pinning; sandboxed helper processes and their protocol |
| `ContentExtract.*`, `InferenceWorker.*` | The content and inference helper processes |
| `SummaryEngine.*`, `SummaryPrompts.*`, `AppCatalog.*` | Summary scheduling, prompts and validation, the app catalog |
| `AppContext.*`, `AppContentCapture.*`, `ContentSketch.*` | What app window titles name; reading what app windows show; "has it changed?" sketches |
| `ActivityStore.*`, `SummaryStore.cpp`, `Evidence.*` | SQLite storage, subjects and summaries, provenance |
| `FileCapture.*`, `LaunchCapture.*`, `FocusTracker.*`, `WebCapture.*`, `AddressBarReader.*`, `PresenceMonitor.*`, ... | Capture |
| `ApiServer.*`, `ContextIntelligence.*`, `SearchRanking.h` | The API and search context |
| `data\app_catalog.json` | The shipped app catalog (embedded in `WARP!.exe`) |
| `third_party\llama.cpp\` | Vendored llama.cpp public headers (b13408, MIT) |
| `scripts\` | `fetch_models.ps1`, `models.lock.json`, `validate_app_catalog.py` |
| `tests\` | Native tests, the labeled corpus, evaluations, Python tests |
| `.github\workflows\build.yml` | CI |

## Known limitations

- **Summaries take time.** On one core a document takes about half a minute with 0.8B and
  roughly a minute with 2B, an image about a minute or two; a busy morning can leave a queue that
  WARP works through over the following minutes. Fresh items and on-demand context come first.
- **Summaries are model output.** They are usually right about what an item is, but can miss or
  misstate details; treat them as descriptions, not facts. 0.8B is noticeably less precise than 2B.
- **Web pages:** only pages that stay in the foreground are read; pages that expose little text to
  UI Automation (canvas apps, some PDFs and videos) are summarized from their title.
- **App windows:** apps that draw their own text (for example Sublime Text, games, canvas apps)
  expose none to UI Automation and are summarized from their titles. What a window of an app whose
  title names only the app (WhatsApp) showed belongs to that visit: it appears with the visit's
  activity and in overviews, but search finds the app by its own summary.
- **Interim process model:** one elevated agent per user, started by a logon task. Without the
  task, WARP runs unelevated without kernel file and launch capture.
- **No migration from WARP 6** (WARP 7.0 databases are upgraded in place). API v2 clients must move to
  API v3 ([migration](API.md#migrating-from-api-v2)).
- **Code signing** needs a certificate; CI signs only when the signing secrets are configured.
- Not implemented: notification capture, auto-update, an MSI installer.

## Documentation

| Document | For |
| --- | --- |
| [ARCHITECTURE.md](ARCHITECTURE.md) | How WARP works: processes, pipelines, sandbox, model runtime, failure handling |
| [API.md](API.md) | Integrating apps: the API v3 reference |
| [SCHEMA.md](SCHEMA.md) | The database |
| [TESTING.md](TESTING.md) | Tests, corpus, quality gates, CI |
| [NOTICE.md](NOTICE.md) | Third-party components and licenses |
| `WARP - Readme.txt` | Short readme shipped in the package |

## License

Third-party components (SQLite, llama.cpp/ggml, the LLVM OpenMP runtime, the Qwen3.5 models, the
Visual C++ runtime) and their licenses are listed in [NOTICE.md](NOTICE.md); release packages
include the license texts in `licenses\`.

## Author

Suman Ghosh — [@sumanthewhiz](https://github.com/sumanthewhiz)
