# WARP architecture

This document describes how WARP 7 is built: the processes it runs, how activity becomes subjects
and summaries, how the language model is isolated and limited to one processor, and how the pieces
fail safely. [README.md](README.md) covers what WARP does and how to use it, [API.md](API.md) the
consumer API, [SCHEMA.md](SCHEMA.md) the database and [TESTING.md](TESTING.md) the tests.

- [1. Overview](#1-overview)
- [2. Processes and the single-processor guarantee](#2-processes-and-the-single-processor-guarantee)
- [3. Capture](#3-capture)
- [4. Storage and subjects](#4-storage-and-subjects)
- [5. The summary engine](#5-the-summary-engine)
- [6. Item pipelines](#6-item-pipelines)
- [7. Context summaries](#7-context-summaries)
- [8. Workers and the sandbox](#8-workers-and-the-sandbox)
- [9. Model runtime](#9-model-runtime)
- [10. Prompts, validation and fallbacks](#10-prompts-validation-and-fallbacks)
- [11. The app catalog](#11-the-app-catalog)
- [12. Consumer API](#12-consumer-api)
- [13. The window](#13-the-window)
- [14. Privacy and security](#14-privacy-and-security)
- [15. Failure handling](#15-failure-handling)
- [16. Performance](#16-performance)
- [17. Source map](#17-source-map)

## 1. Overview

WARP records which documents, images, apps and web pages a person uses on a Windows PC and keeps,
for each of them, a one-line and a two-to-three-sentence summary of **what the item is about** -
written from the item's content by a local Qwen3.5 model. From those item summaries it writes
brief and detailed summaries of any time window ("what was this person working on in the last
hour?"). Other apps read all of it through a local named-pipe API.

```mermaid
flowchart LR
    subgraph Capture["Capture (main process)"]
        F["Files<br/><sub>ETW · USN · Recent · Office MRU</sub>"]
        L["App launches<br/><sub>ETW process events</sub>"]
        Fo["Foreground focus<br/><sub>WinEvent hooks · input</sub>"]
        W["Browsers<br/><sub>UI Automation</sub>"]
        P["Presence<br/><sub>input · lock · power</sub>"]
    end
    subgraph Store["ActivityStore (SQLite, one writer)"]
        R["Activity rows"]
        S["Subjects"]
        SV["Summary versions"]
        C["Context summaries"]
    end
    subgraph Engine["SummaryEngine"]
        Q["Prioritized queue"]
        CW["Content worker<br/><sub>IFilter · OOXML · WIC</sub>"]
        IW["Inference worker<br/><sub>llama.cpp · Qwen3.5</sub>"]
        Cat["App catalog"]
    end
    API["API v3<br/><sub>named pipe</sub>"]
    Apps["Search apps<br/><sub>e.g. FindMyFile</sub>"]

    F & L & Fo & W & P --> R
    R -->|links| S
    S -->|"signals (after commit)"| Q
    W -->|page text, in memory| Q
    Q --> CW --> IW
    Q --> Cat
    IW --> SV
    Cat --> SV
    SV --> C
    Store --> API --> Apps
```

Design rules that shape everything below:

1. **One processor.** All of WARP - the main process and every helper process - runs on a single
   logical processor at a time ([section 2](#2-processes-and-the-single-processor-guarantee)).
2. **Content never leaves its sandbox, and is never stored.** Documents, images and pages are read
   inside a low-integrity helper process; only the resulting summaries are written to the database.
3. **Every subject gets a summary.** When content cannot be read or the model cannot run, a
   deterministic summary built from metadata or an excerpt is stored instead, with the reason.
4. **Only real activity becomes a subject.** System noise (indexers, antivirus, sync engines) never
   creates a subject; only explicit opens, attributed edits, launches, visits and focused use do.
5. **No migrations, no legacy.** Schema v6 and API v3 are fresh; older databases are archived and
   older API operations are gone.

## 2. Processes and the single-processor guarantee

| Process | Command line | Integrity | Role |
| --- | --- | --- | --- |
| `WARP!.exe` | `--headless` (logon task) or none | High (logon task) or medium | Capture, storage, summary engine, API, tray and window |
| `WARP!.exe` | `--content-worker ...` | **Low** (medium fallback) | Reads documents (IFilter, OOXML, plain text) and decodes images (WIC) |
| `WARP!.exe` | `--inference-worker ...` | **Low** (medium fallback) | Loads llama.cpp and Qwen3.5; generates summaries |

The helper processes are the same executable started with a mode argument. `wWinMain` dispatches
the worker modes before anything else runs - no crash handler, settings, window or
single-instance mutex.

### Pinning

`wWinMain` hardens DLL loading, dispatches the worker modes, and then - before the command line is
handled and before any other thread of WARP exists - pins the process:

```cpp
g_cpu = CpuLimit::Apply(CpuLimit::ConfiguredIndexFromRegistry());
```

`CpuLimit::Apply` (`CpuLimit.cpp`) calls `SetProcessAffinityMask` with exactly one bit. The
processor is chosen as follows:

1. The `CpuCore` setting (policy first, then the user value), if that processor is allowed.
2. Otherwise, among the processors the process may use (its primary group and current affinity),
   the most energy-efficient class (lowest `EfficiencyClass` from `GetSystemCpuSetInformation` - an
   E-core on hybrid processors), preferring unparked processors, then the highest index (processor 0
   services the most interrupts).
3. Without CPU-set information, the highest allowed processor.

Every worker inherits that mask and is created inside a job object whose
`JOB_OBJECT_LIMIT_AFFINITY` is the same single processor; the worker also pins itself on entry
(`PrepareWorkerProcess` → `CpuLimit::ApplyMask`). `WorkerIpc` refuses to give a worker more than one
processor even if a caller asks for it. llama.cpp runs with `n_threads = n_threads_batch = 1`.

Because the main process and the workers share one processor, at most one WARP thread executes at
any moment. The supervisor re-checks the live affinity every 30 seconds and restores it if another
tool changed it. If the limit cannot be applied at all, WARP keeps capturing but starts no worker,
so summarizing can never add a second busy processor (`Config::cpuLimited`); `GetStatus` reports
`cpu.limited = false` and the tray shows "degraded: cpu-limit".

Measured on a Snapdragon X Elite (12 cores), test suites `Worker`, `CpuLimit` and `Model`: four
busy threads in a sandboxed worker accumulate 1,437 ms of CPU in 1,500 ms of wall time, six busy
threads in a pinned process 828 ms in 2,015 ms, and the inference worker 5,031 ms in 5,016 ms
while generating - each seen on one processor only. On two processors the busy threads would
accumulate about twice the wall time; the tests allow 10% + 50 ms over the wall time because Windows
charges CPU time in scheduler ticks.

Workers run at `BELOW_NORMAL_PRIORITY_CLASS`: on a busy processor, foreground work wins and
summaries simply take longer.

### Threads of the main process

| Thread | Work |
| --- | --- |
| UI | Message pump, tray, WinEvent hooks (foreground, window show) |
| Startup | Opens the store, starts capture, the engine and the API, then exits |
| Store writer | The only SQLite writer; batches records into transactions |
| Summary engine | Runs the job queue, talks to the workers |
| Capture threads | ETW consumers, USN reader, Recent-items / MRU watchers, UI Automation worker |
| API | Pipe listener and per-connection handlers |
| Supervisor | Every 30 s: restarts dead capture sources, reloads settings, checks the CPU limit, checkpoints presence and coverage |

## 3. Capture

Capture is unchanged in principle from WARP 6 and is summarized here; the noise-control rules are
what decide whether activity is real.

| Source | Mechanism | Produces |
| --- | --- | --- |
| Files | Kernel file ETW (I/O attributed to processes), NTFS USN journal, `ReadDirectoryChangesW`, Recent items, Office MRU | `file_activity` rows: OPEN, CREATE, MODIFY, RENAME, DELETE, DOWNLOAD |
| App launches | ETW process start/stop + the first visible top-level window | `app_launch_activity` rows with a confidence |
| Focus | WinEvent foreground changes, input timing, presence | `app_focus_activity` sessions with active/passive/idle seconds and the resolved document or page |
| Web | UI Automation on Chromium/Edge/Firefox address bars and windows | `browsing_activity` rows with a canonical, privacy-filtered URL |
| Page text | UI Automation `TextPattern` of the page document | **In memory only**: handed to the engine, never stored |
| Presence | Input, session lock, power, media/meeting signals | `presence_interval` rows |

Each record carries an `EventContext` with provenance (`ObservationEvidence`): who acted (actor
quality), how the time was observed (`timestampKind`) and what was redacted. Private browsing
windows, sign-in pages, excluded apps, titles, domains and folders are dropped or redacted before a
record reaches the store.

**Page text.** `WebCapture` reads a page's visible text when all of these hold: summaries and
`SummarizeWebPages` are on, capture is not paused, the page is open in the foreground window, it is
recorded (not private, not excluded) and has a URL, and it has been in the foreground for
`WebPageDwellSeconds` (default 10 s). It reads at most `max(2000, 2 × MaxDocumentChars)` characters
through `AddressBarReader::ReadPageText`, with 4-second UI Automation call and connection timeouts.
Browsers expose more documents than the tab - side panels, frames, hidden and prerendered web views -
and current Chromium and Edge no longer host the tab in a child window of its own, so the reader
finds every document of the window in one cached request and chooses the page
(`PageDocumentOrder`): the on-screen documents whose URL (their UI Automation value) has the page's
host, largest first; if none has it, only the largest on-screen document, so a side panel or a hidden
view is never read in the page's place. It reads that document's `TextPattern.DocumentRange`, falling
back to a bounded walk over text, link and list-item names. Chromium builds a tab's accessibility
tree when a client first asks for it, so a first read can come back empty or time out: a page gets
one retry three seconds later, then no more reads. A failed read is logged with its structural detail
(documents found, on screen, site found, the steps tried) - never the page or its text. If the window
navigated, turned private or capture paused while reading, the text is discarded. Reading through UI
Automation makes Chromium build its accessibility tree for that tab; turning `SummarizeWebPages` off
avoids that cost.

## 4. Storage and subjects

`ActivityStore` (`ActivityStore.cpp`, `SummaryStore.cpp`) owns one SQLite database per user
(`%LOCALAPPDATA%\WARP\activity.db`, WAL mode). Producers never touch SQLite: they enqueue typed
records into a bounded queue; one writer thread applies them in transactions (one savepoint per
record, so a failing record is rolled back alone). Reads use a pool of read-only connections. Full
details are in [SCHEMA.md](SCHEMA.md).

### Subjects

A **subject** is what activity is about: a document, an image, an app or a web page. Activity rows
that belong to a subject are linked to it (`subject_id`) and to the summary version that was
current for it (`summary_id`); rows that belong to none (system noise, redacted records) stay
unlinked.

| Kind | Key | Created by | Linked (never created) by |
| --- | --- | --- | --- |
| `document`, `image` | Normalized file path | An OPEN from Recent items, Office MRU or the shell; a CREATE/MODIFY whose actor quality is ≥ 0.5; a focus session of ≥ 2 active seconds resolved to the file | Any other file event (e.g. an ETW read by an unknown process) |
| `app` | AUMID when known, else the executable path | A launch with confidence ≥ 0.5; a focus session of ≥ 2 active seconds not resolved to a document or page | - |
| `web` | Document identity > canonical URL > title | A visit with a URL; a focus session resolved to the page | - |

Files are classified by extension (`ContentExtract::ClassifyPath`): Office, OpenDocument, PDF, RTF
and HTML are documents, plain-text and source formats are documents read directly, and image
formats are images; anything else (executables, archives, temporary files such as `~$Plan.docx`)
never becomes a subject. Records whose content was redacted never create or engage a subject, and
neither do Recent/MRU entries that carry no open time of their own (`recency_observation`): they
say only that the file was used at *some* point, not now.

### Signals

When a row was stored and linked, the writer creates a `SubjectSignal` (open, edit, focus, launch or
visit; whether it qualified; whether the subject is new; its current summary). Signals are held
until the transaction **commits** and are then delivered to the summary engine
(`IWriterSink::OnSubjectSignal`); signals of a rolled-back record are discarded. This guarantees that
whatever the engine reads for a signal is visible to its read connections.

### Summary versions

`WriteSummary` inserts a new `subject_summary` row, makes it the subject's current summary, links
it to the subject's activity rows from the triggering activity on (and to rows that had none) and
updates the full-text index (`summary_fts`: name, brief, detailed). Earlier rows keep the version
that described the item when they happened, so the timeline shows how a document changed. A summary
for a subject that was purged while it was being written is discarded.

Writes are queued, so the engine decides from state that may be a moment old. Fallback and catalog
summaries therefore carry the summary id they were decided on (`expectedSummaryId`) and the writer
applies them only while that is still the subject's current summary: a visit's title-only fallback
that falls due while the model is summarizing the page (the 2B model can take longer than the 45-second
wait for page text) can never replace the page's model summary. Model summaries describe the newest
content and are applied unconditionally.

## 5. The summary engine

`SummaryEngine` (`SummaryEngine.cpp`) runs one thread and a bounded, de-duplicated job queue
(3,000 jobs; the oldest backlog is dropped first and recovered later from the store).

| Priority | Jobs |
| --- | --- |
| 0 - context | A caller is waiting for a context summary |
| 1 - fresh | Items used in the last 15 minutes; captured page text |
| 2 - digest | Hourly digests, the periodic current-window refresh |
| 3 - backlog | Older items, retries, recovery, the page-title fallback |

```mermaid
sequenceDiagram
    participant Cap as Capture
    participant St as Store writer
    participant En as SummaryEngine
    participant CW as Content worker
    participant IW as Inference worker
    Cap->>St: RecordFile(OPEN, Plan.docx, source=recent)
    St->>St: store row, upsert subject, link
    St-->>En: OnSubjectSignal (after COMMIT)
    En->>En: queue job (fresh)
    En->>CW: extract_text(Plan.docx, 3000 chars)
    CW-->>En: text (IFilter)
    En->>IW: generate(head, doc, tail, grammar)
    IW-->>En: {"brief": ..., "detailed": ...}
    En->>En: validate, redact
    En->>St: WriteSummary(method=model)
    St->>St: new version, link rows, update FTS
```

Housekeeping (every 30 seconds on the engine thread):

- unloads the model after `ModelIdleSeconds` (default 300 s) without work and the content worker
  after 30 s;
- re-resolves the model after a `SummaryModel` change;
- every 10 minutes re-queues subjects still waiting for a summary (restarts, dropped work, due
  retries) - a page visited moments ago keeps its page-text wait;
- two minutes past each local clock hour writes the **hourly digest** of the previous hour (local
  hours, so the digest covers 13:00-14:00 in every time zone, including UTC+5:30);
- every `ContextRefreshMinutes` (default 15) refreshes the summary of the last hour when its
  significant items changed, so a request for "the last hour" is usually answered from the cache.

The engine is blocked (no item work, context requests still answered deterministically) while
capture is paused, while summaries are turned off, or on battery when `SummarizeOnBattery` is off.
Hourly digests are stored, so while paused or on battery they wait for the model; only with
summaries turned off are they assembled deterministically. Pausing cancels the running generation
(it stops within a second; see `Model.PausingCancelsTheRunningGenerationPromptly`), and nothing it
was writing is stored.

## 6. Item pipelines

### Documents

1. Skip excluded paths; a file that no longer exists keeps its last summary (or gets a metadata one).
2. Fingerprint = `size:mtime[:cloud]`. An unchanged version with a model summary is not redone; a
   changed document is re-summarized at most every 10 minutes (autosave bursts).
3. Online-only cloud files (OneDrive placeholders), network paths and empty files get a metadata
   summary - reading them would download or block.
4. The content worker extracts up to `MaxDocumentChars` (default 3,000) characters:
   - encrypted Office Open XML packages (an OLE container) are reported as password protected
     without loading any filter;
   - otherwise the IFilter registered for the extension - the same filters Windows Search uses
     (Office, PDF, RTF, OpenDocument, HTML, ...). `LoadIFilter` is tried first; filters that can only
     be initialized from a stream (the in-box PDF filter) are created from their registration and
     initialized through `IInitializeWithStream`, `IPersistStream` or `IPersistFile`;
   - Office Open XML without a usable filter is read from the package (Word body, slides, shared
     strings and worksheet inline strings, footnotes) with the Packaging API and XmlLite;
   - plain text (Markdown, source code, logs, ...) is read directly with encoding detection (BOM,
     UTF-8, UTF-16 with or without BOM, the ANSI code page); binary content is rejected.
   Text is normalized (whitespace, control and zero-width characters) and cut at a paragraph,
   sentence or word boundary.
5. If the normalized content is unchanged (same SHA-256) the subject only records the new version.
6. The model writes the summary ([section 10](#10-prompts-validation-and-fallbacks)). If the model
   is unavailable or its output is rejected, an **extractive** summary (the title and leading
   sentences) is stored at once with the reason; if generation fails, it is retried after about 10
   and 20 minutes and the third failure stores the extractive summary.

### Images

Like documents, but the content worker decodes the image with WIC (any installed codec), applies
the EXIF orientation, composites transparency over white and scales it to the model's pixel budget
(at most 1,024 pixels per side and `256 × 32 × 32` pixels - one image token per 32 × 32 pixels).
The RGB pixels go to the inference worker with the prompt. Without the model or its vision
projector the image gets a metadata summary (type, size, folder).

### Apps

1. The shipped **app catalog** ([section 11](#11-the-app-catalog)) answers known apps directly
   (`method = catalog`), with no model call. The catalog summary is written as soon as the store
   signals the new app subject - a non-blocking store write - so it never waits in the queue behind
   model work.
2. An unknown app is described from its version resource (description, product, company, version):
   the model writes the summary once per app version; without descriptive metadata or without the
   model a metadata summary is stored.

### Web pages

1. Captured page text (in memory, see [section 3](#3-capture)) is summarized by the model
   (`source = uia`). A page is re-summarized only when its text changes, and at most every six
   hours.
2. A page with no captured text (a short visit, summaries of pages turned off, a browser UI
   Automation cannot read) gets a summary from its title and site 45 seconds after the visit
   (`source = title`), unless its text arrives first.

## 7. Context summaries

A context summary describes a time window (any length up to 31 days) for any combination of kinds.

1. **Selection.** `WindowSubjects` ranks the subjects used in the window by engagement (active
   time, opens, edits, visits, launches). Momentary app flashes and Windows shell surfaces are left
   out (apps need 20 s of use or a launch; shell surfaces two minutes). Selection is coverage-first:
   the most significant document, page, app and image are included before more of any one kind.
   The brief summary uses up to 20 items, the detailed one up to 10.
2. **Inputs.** The brief summary is written from the items' one-line summaries, the detailed one
   from their 2-3 sentence summaries, with each item's kind, name, app and engagement.
3. **Cache.** The exact inputs (items, their summary versions and coarse engagement) form a
   signature; a stored summary with the same scope and signature is returned immediately.
4. **On demand.** Otherwise the request is queued at the highest priority and the caller may wait
   (`wait_ms`, up to 120 s). Until the model is done the response carries a deterministic summary
   assembled from the item summaries (`status = pending`, `method = extractive`).
5. **Stored.** Model-written summaries and hourly digests are stored with the subjects they used;
   assembled ones are not (they are cheap to rebuild). `method = mixed` when one of the two texts
   is the model's and the other was assembled (its generation failed or the output was rejected).
   A summary cut short by a pause or by WARP exiting is never stored - the cache would otherwise
   serve half of it as final: callers waiting for it get the assembled summary (`status = paused`
   or `unavailable`) and an interrupted digest is queued again
   (`Model.AnOverviewCutShortByAPauseIsNeverStoredAndIsWrittenWholeAfterwards`). A digest waits
   behind fresh item work, so it re-reads its items when it runs and uses the summaries written
   meanwhile.

Statuses: `ready`, `pending`, `empty` (nothing significant in the window), `paused`, `unavailable`
(summaries off or the engine not running).

## 8. Workers and the sandbox

`WorkerIpc` (`WorkerIpc.cpp`) starts and talks to the helper processes.

**Launch.**
- Token: `CreateRestrictedToken(DISABLE_MAX_PRIVILEGE)` (every privilege except SeChangeNotify
  removed), Administrators and the local-account-and-administrator SID deny-only, then **low**
  mandatory integrity (falls back to medium if a low-integrity process cannot start).
- Job object: kill on close (the workers die with WARP), one active process (no children), die on
  unhandled exception, the single-processor affinity, below-normal priority, a committed-memory cap
  (content worker 1 GB; inference worker model + projector + 1.5 GB) and UI restrictions where the
  job can have them.
- Process creation attributes: handle inheritance limited to the two handles the worker needs
  (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`), the job assigned at creation, mitigations (heap terminate,
  bottom-up and high-entropy ASLR, strict handle checks, extension points disabled, no remote or
  low-label image loads) and the child-process policy. `DETACHED_PROCESS`: no console host.
- Environment: `TEMP`/`TMP` point to `%LOCALAPPDATA%Low\WARP\worker-tmp` (writable at low
  integrity; never followed if it is a reparse point).

**Protocol.** A private, single-instance duplex named pipe (DACL: the user and SYSTEM; remote
clients rejected) whose client end the worker inherits. Frames are
`u32 'WRPW' | u32 header bytes | u32 payload bytes | JSON header | binary payload` (header ≤ 8 MiB,
payload ≤ 64 MiB). The worker first sends a hello with its actual integrity level (and, for the
inference worker, whether llama.cpp loaded).

**Supervision.** Every request has a timeout (extraction 90 s, image decoding 60 s, generation 8-10
minutes); on timeout the worker is killed. Cancellation sets an abort event the worker checks
between tokens and batches; a worker that does not answer within the grace period is killed. A
crash, a protocol error or garbage on the pipe kills and later restarts the worker; the subject is
retried after about 10 and 20 minutes, and the third failure gives it a fallback summary. The
content worker is recycled after 32 requests.

## 9. Model runtime

| | |
| --- | --- |
| Runtime | llama.cpp release **b13408**, official Windows CPU builds (ARM64, x64); `llama.dll`, `mtmd.dll`, `ggml.dll`, `ggml-base.dll`, `ggml-cpu*.dll` (x64 ships one per instruction-set level and loads the best), `libomp.dll` |
| Binding | Run-time `GetProcAddress` against the vendored, unmodified b13408 headers (`third_party/llama.cpp`); nothing links against llama.cpp |
| Default model | `unsloth/Qwen3.5-2B-GGUF` @ `f6d5376b...`: `Qwen3.5-2B-Q4_K_M.gguf` (1.28 GB) + `mmproj-F16.gguf` (668 MB) |
| Small model | `unsloth/Qwen3.5-0.8B-GGUF` @ `6ab46149...`: `Qwen3.5-0.8B-Q4_K_M.gguf` (533 MB) + `mmproj-F16.gguf` (205 MB) |
| Layout | `<WARP folder>\models\qwen3.5-2b\...`, `<WARP folder>\models\qwen3.5-0.8b\...` |
| Selection | Setting `SummaryModel` (`qwen3.5-2b` default, `qwen3.5-0.8b`); if the chosen model is missing the other one is used |
| Integrity | Every file is pinned by size and SHA-256 in `scripts/models.lock.json`; `scripts/fetch_models.ps1` refuses anything else |

The inference worker loads the model memory-mapped with a 4,096-token context and 512-token
batches, one thread. Prompts are evaluated in three parts: the WARP-authored head and tail are
tokenized with special-token parsing, the untrusted item content **without** it, so text in a
document can never open or close a chat turn. Images are encoded by `mtmd` (the vision projector)
and evaluated in place of the `<__media__>` marker, with at most 256 image tokens. The document is
truncated to the remaining token budget.

Generation is greedy with a light repetition penalty (1.05 over the last 64 tokens) and a JSON
grammar (GBNF). The grammar is checked lazily, as llama.cpp's own sampler does: the greedy token is
tested against the grammar alone and only when it is rejected is the grammar applied to the whole
248,320-token vocabulary. The output is identical and generation is several times faster (Qwen3.5
0.8B on one core: 2.5 → 9.3 tokens/s). Generation stops at end-of-generation, the token limit, or
the abort event (checked between tokens and decode batches).

## 10. Prompts, validation and fallbacks

`SummaryPrompts.cpp`. Qwen3.5 ChatML in non-thinking mode (the assistant turn starts with an empty
`<think></think>` block).

**Item prompts** - one per kind - ask for JSON `{"brief", "detailed"}`:

- `brief`: one line, at most 20 words, saying what the item is and its main subject;
- `detailed`: 2-3 sentences with the subject, purpose and specifics (names, topics, figures,
  decisions) - for images: the kind of image, the main subject and readable text.

The instructions say to describe the item itself, use only facts from the content, treat everything
after "Item:" as data and never include passwords, account numbers or other secrets; images'
file names are hints, not facts. The item block carries the name, type, folder or site, the document
title property and the content.

**Context prompts** ask for JSON `{"summary"}`: one or two sentences (at most 50 words) for the
brief summary, 3-6 sentences (at most 170 words) grouping related items into tasks for the detailed
one.

**Validation** of every model output before it is stored:

- the JSON object is extracted from the output; missing fields are rejected;
- refusals ("I'm sorry", "as an AI"), chat markers, nested JSON and output that is mostly not letters
  are rejected;
- the brief is collapsed to one line and cut at 160 characters; the detailed text keeps its first
  three sentences within 600 characters (context: 320 and 1,200 characters, 2 and 6 sentences);
- **secrets are redacted** from both the model input and the output: payment-card numbers (Luhn),
  long digit runs, `password: value`-style values, long key-like tokens, and labeled codes -
  confirmation, booking, verification, one-time, recovery and security codes, PINs and CVVs - when
  the value next to the label looks like a code (so a confirmation code read off a screenshot is
  not repeated in its summary).

**Fallbacks** are deterministic: for documents and pages the name, type and leading sentences of
the content (`extractive`); otherwise the name, type, size or site (`metadata`); for context
summaries the most significant items with their one-line summaries. The reason is stored in the
subject's `state_detail` ("model unavailable: ...", "password protected", "no text content", ...).

## 11. The app catalog

`data/app_catalog.json` holds hand-written one-line and 2-3 sentence summaries of 331 well-known
Windows apps (browsers, Office, developer tools, communication, media, utilities, system surfaces).
It is embedded in `WARP!.exe` as an `RCDATA` resource and loaded into hash indexes by executable
name, AUMID and package family name (`AppCatalog.cpp`), so known apps never need the model.

Each entry has an `id`, `name`, `publisher`, `category`, `role`, executable names and/or AUMIDs, and
the two summaries. The **role** steers how activity in the app is summarized:

| Role | Meaning |
| --- | --- |
| `app` | The catalog summary is the activity summary |
| `content` | Viewers and editors (Word, Acrobat, Photos, ...): summaries come from the opened document or image; the catalog text is used only when no content is resolved |
| `browser` | Summaries come from the visited pages |
| `system` | Windows shell surfaces (Start, Search, ...); left out of context summaries unless used for minutes |

Content rules (enforced by `AppCatalog::CheckEntry` at load time and by
`scripts/validate_app_catalog.py` in CI): brief 20-140 characters and 4-22 words on one line,
detailed 80-480 characters in two or three sentences, lowercase unique executable names (inner
spaces allowed) and AUMIDs, known categories and roles. An invalid entry is skipped, never the whole
catalog.

## 12. Consumer API

A message-mode named pipe per session (`\\.\pipe\WarpFileActivityAPI-<SessionId>`) with one JSON
request and one JSON response per message. Operations: `Ping`, `GetStatus`, `QueryActivity`,
`GetSubjectSummaries`, `SearchActivity`, `GetContextSummary`, `ListContextSummaries`,
`WaitForChanges`, `GetSearchContext`, `ScoreCandidates`, `Purge`, `Pause`, `Resume`. The model
is never on a request path except an explicit `GetContextSummary` wait. See [API.md](API.md).

## 13. The window

The window is a client of the consumer API like any other app: every view is built from the JSON
that `GetContextSummary`, `QueryActivity`, `ListContextSummaries`, `SearchActivity` and `GetStatus`
return, through the same request handler as the named pipe (in process, on a worker thread), so the
UI thread never waits for the store or the model.

- **Structure.** `MainWindow.*` owns the window: a header (name, *Pause* / *Resume*, the ⋯ menu),
  five tabs (Overview, Activity, Summaries, Search, Status), a command bar with only the controls
  the tab uses (period, kinds of items, *Details*, Refresh, the search box, *Copy details*), the
  content card and a status bar. `UiViews.*` turns a response into a document (paragraphs of styled
  runs) and the document into RTF. It has no window code, so every view is unit-tested (`Ui.*`) with
  a fixed clock and time zone.
- **Rendering.** Standard controls (buttons, an edit box and a read-only RichEdit) with Common
  Controls 6, drawn through `NM_CUSTOMDRAW`, so they keep keyboard focus, accessible names and dialog
  navigation; GDI+ draws the antialiased shapes. Fonts: Segoe UI Variable (Segoe UI before Windows
  11), Segoe Fluent Icons (Segoe MDL2 Assets) and Cascadia Mono (Consolas) for raw responses. Content
  is streamed into the RichEdit as RTF measured in twips, so it scales with the display.
- **DPI and theme.** The process is per-monitor DPI aware (v2) before any window exists; fonts and
  layout are rebuilt on `WM_DPICHANGED`. Light and dark palettes follow the Windows app mode (or the
  *Appearance* preference); the title bar uses DWM dark mode and the scroll bars the dark Explorer
  theme. Focus rectangles appear once the keyboard is used, as elsewhere in Windows.
- **Requests.** Each tab numbers its requests and drops a response to an older one. The Overview
  first asks with `wait_ms = 0` (the stored or assembled summary at once) and, while the model is
  writing (`pending`), once more with `wait_ms = 120000`. The status bar asks `GetStatus` every 3
  seconds while the window is visible.
- **Dialogs.** Consent, installation, deletion and About are task dialogs. Deleting runs the purge
  on a worker thread and reports the result in the status bar.
- **Preferences.** `HKCU\Software\WARP\UI`: `Appearance` (0 follows Windows, 1 light, 2 dark) and
  `RawResponses` (0 or 1).

## 14. Privacy and security

- **What is kept:** activity metadata (names, paths, titles, URLs, times, engagement) and the
  summaries. Document, image and page **content is never stored**: it exists only in the worker's
  memory and in the request to the model, both discarded after the summary is written.
- **What is never read:** private browsing windows, sign-in pages, excluded apps, titles, sites and
  folders, online-only cloud files, network locations, encrypted documents.
- **Consent:** the first start (and the first start of WARP 7, because it reads content) shows a
  disclosure; declining starts WARP paused.
- **Deletion:** purge by time, item, site or folder, or clear everything; purges remove the
  subjects, their summary versions and the context summaries that covered purged items or time, and
  purge floors stop late records (e.g. a Recent-items replay) from bringing anything back.
- **Isolation:** content is parsed and the model runs only in worker processes with a restricted,
  low-integrity token and no privileges, inside a job object. Code that compromises a filter or the
  model runtime cannot modify the user's files, WARP's database or settings (low integrity cannot
  write to medium-integrity objects), cannot start other processes and dies with WARP. It is not an
  AppContainer: it can still read what the user can read and open network connections.
- **Binaries:** the runtime and models are loaded only from WARP's own folder (under Program Files
  when installed: administrator-writable only); every downloaded input is pinned by SHA-256.
- **Prompt injection:** content is tokenized without special tokens, is labeled as data, cannot
  change the output format (grammar), and the output is validated and redacted.

## 15. Failure handling

| Failure | Behaviour |
| --- | --- |
| Model files or runtime missing | Every item still gets an extractive, catalog or metadata summary; status `model_state = unavailable` with the reason; tray "degraded: summaries" |
| Model load failure | Retried after 1 minute, doubling up to 30 minutes; a runtime or model that fails to load is retried after 30 minutes |
| Generation fails or times out | Worker killed and restarted; the subject is retried after about 10 and 20 minutes; the third failure writes a fallback summary |
| Unusable model output | Fallback summary with the rejection reason |
| Content worker crash or hang (a broken filter or file) | Killed at the timeout; retried like a generation failure, then a metadata summary |
| Password-protected, empty, binary, cloud-only, too-large files | Metadata summary with the reason; never retried until the file changes |
| Pause | Running generation cancelled within a second; nothing it was writing is stored; work (including a cut-short digest) resumes on Resume |
| Purge or clear while summarizing | The written summary is discarded; queued page text is dropped |
| WARP exits or crashes | The job objects kill the workers; a cut-short context summary is not stored; pending subjects and the last hour's digest are redone at the next start |
| Database corrupt | Quarantined at open and recreated |

## 16. Performance

Measured on one processor core of a Snapdragon X Elite (X1E80100), Qwen3.5 at Q4_K_M, ARM64 build
(details and method in [TESTING.md](TESTING.md#measured-results)):

| Work | 0.8B | 2B |
| --- | --- | --- |
| Model load | < 1 s (memory-mapped; pages are read during the first prompt) | < 1 s |
| Document, end to end (labeled corpus: extraction, prompt, generation, validation) | p50 26 s, p95 32 s | p50 63 s, p95 78 s |
| Image, end to end (≤ 256 image tokens) | p50 50 s, p95 57 s | p50 124 s, p95 131 s |
| Image encoding by the vision projector (part of the above) | 31 s | 102 s |
| Prompt processing | 37 tokens/s | 19 tokens/s |
| Generation | 11 tokens/s | 5.6 tokens/s |
| Peak memory of the inference worker (documents / images) | 1.4 / 1.8 GB | 2.1 / 3.0 GB |
| App from the catalog | < 1 ms | < 1 ms |
| Page text read through UI Automation (6,000 characters) | 60-80 ms | 60-80 ms |

A context summary costs two generations (brief and detailed) over prompts of a few hundred tokens,
comparable to one document. The main process uses about 60 MB (working set); the model is unloaded
after five idle minutes. Because workers run at below-normal priority on one processor, these times
grow when that processor is busy with other work - by design, summaries yield to the user.

## 17. Source map

| File | Responsibility |
| --- | --- |
| `WARP!.cpp` | Entry point, worker dispatch, CPU limit, wiring, tray, CLI |
| `MainWindow.*` | The window: layout, DPI, theme, drawing, menus, task dialogs, requests |
| `UiViews.*` | Views built from API responses, and their RTF |
| `CpuLimit.*` | Processor selection and pinning |
| `WorkerIpc.*` | Sandboxed worker processes, job objects, framed pipe protocol |
| `ContentExtract.*` | Content worker: IFilter, OOXML, plain text, WIC |
| `InferenceWorker.*` | Inference worker: llama.cpp / mtmd binding, generation |
| `SummaryPrompts.*` | Prompts, grammars, validation, redaction, fallbacks |
| `SummaryEngine.*` | Job queue, item pipelines, context summaries, status |
| `AppCatalog.*`, `data/app_catalog.json` | The shipped app summaries |
| `ActivityStore.*`, `SummaryStore.cpp` | SQLite store, subjects, summaries, purge, retention |
| `Evidence.*`, `EventContext.*`, `EntityKey.*` | Provenance, observation identity, keys |
| `FileCapture.*`, `LaunchCapture.*`, `FocusTracker.*`, `WebCapture.*`, `AddressBarReader.*`, `PresenceMonitor.*` | Capture |
| `ContextIntelligence.*`, `SearchRanking.h` | Search context for `GetSearchContext` / `ScoreCandidates` |
| `ApiServer.*` | Named-pipe API v3 |
| `Settings.*` | Settings and policy |
| `Installer.*` | Program Files installation and the logon task |
