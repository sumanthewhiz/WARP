# WARP API v3

WARP exposes what it knows - recent activity, item summaries and context summaries - to other
apps on the same PC through a local named pipe. This document is the complete reference for API
version 3 (WARP 7). [ARCHITECTURE.md](ARCHITECTURE.md) explains how the data is produced and
[SCHEMA.md](SCHEMA.md) how it is stored.

- [Overview](#overview)
- [Connecting](#connecting)
- [Access control](#access-control)
- [Requests, responses and errors](#requests-responses-and-errors)
- [Common parameters](#common-parameters)
- [The data model](#the-data-model)
- [Operations](#operations)
  - [Ping](#ping) · [GetStatus](#getstatus)
  - [QueryActivity](#queryactivity) · [GetSubjectSummaries](#getsubjectsummaries) · [SearchActivity](#searchactivity)
  - [GetContextSummary](#getcontextsummary) · [ListContextSummaries](#listcontextsummaries)
  - [WaitForChanges](#waitforchanges)
  - [GetSearchContext](#getsearchcontext) · [ScoreCandidates](#scorecandidates)
  - [Purge](#purge) · [Pause and Resume](#pause-and-resume)
- [Integration guide](#integration-guide)
- [Client examples](#client-examples)
- [Migrating from API v2](#migrating-from-api-v2)
- [Versioning](#versioning)

## Overview

| | |
| --- | --- |
| Transport | Local named pipe, message mode, one JSON request → one JSON response |
| Pipe name | `\\.\pipe\WarpFileActivityAPI-<SessionId>` (the caller's Windows session) |
| Encoding | UTF-8 JSON (RFC 8259); timestamps are UTC (seconds in requests, milliseconds in responses) |
| Version | Every response carries `"api_version": 3` |
| Model on the request path | Never, except an explicit `GetContextSummary` with `wait_ms` |

Every operation is read-only except `Purge`, `Pause` and `Resume`, which only WARP itself may call.

**What a consumer gets:**

| Need | Operation |
| --- | --- |
| "What is this file / page / app about?" | `GetSubjectSummaries` |
| "What did the user just do?" (a timeline with summaries) | `QueryActivity` |
| "Find the item the user was reading about X" | `SearchActivity` |
| "What was the user working on in the last hour / today?" | `GetContextSummary`, `ListContextSummaries` |
| "Re-rank my search results with what the user is doing" | `GetSearchContext` + `ScoreCandidates` |
| "Tell me when something changes" | `WaitForChanges` |
| Health and diagnostics | `Ping`, `GetStatus` |

## Connecting

WARP serves one pipe per interactive session; connect to the one for your own session:

```text
\\.\pipe\WarpFileActivityAPI-<SessionId>        SessionId = ProcessIdToSessionId(GetCurrentProcessId())
```

1. Open the pipe for read and write (`GENERIC_READ | GENERIC_WRITE`; in .NET `PipeDirection.InOut`).
   If it is busy, wait with `WaitNamedPipe` and retry; if it does not exist, WARP is not running.
2. **Verify the server.** Call `GetNamedPipeServerProcessId` and check that the process image is
   `WARP!.exe` in the folder you expect (normally `%ProgramFiles%\WARP`).
3. Switch the handle to message read mode (`SetNamedPipeHandleState(PIPE_READMODE_MESSAGE)`; in
   .NET `ReadMode = PipeTransmissionMode.Message`).
4. Write one request as one message, then read one response as one message: keep reading while
   `ReadFile` fails with `ERROR_MORE_DATA` (.NET: until `IsMessageComplete`).
5. Reuse the connection for further requests, or close it.

**Server limits and deadlines.** Plan for them; none of them is an error in your client.

| Limit | Value | When it applies |
| --- | --- | --- |
| Request size | 1 MiB | Larger requests get `request_too_large` and the connection is closed |
| JSON nesting | 32 levels | Deeper requests get `invalid_json` |
| First request | 5 s after connecting | Otherwise the server closes the connection |
| Idle connection | 10 s between requests | Then the server closes it; reconnect |
| Requests per connection | 256 | Then the server closes it; reconnect |
| Hand-over | When other clients wait | The server answers, then closes your connection; reconnect |
| Response write | 30 s | A client that does not read its response is disconnected |
| Concurrent connections | 8 served, 64 queued | Beyond that a connection gets a `busy` error |
| Concurrent long polls | 4 | Further `WaitForChanges` calls return at once with `retry_after_ms` |

A robust client sends a request, and if the write or read fails because the server closed an idle
connection, reconnects once and sends it again (every operation except `Purge` is idempotent).

**Pipe security.** The pipe accepts local clients only (`PIPE_REJECT_REMOTE_CLIENTS`, network
logons denied in the DACL). The owning user gets read and write access, SYSTEM and Administrators
full access, and its integrity label requires medium integrity - unless policy allows packaged
(AppContainer) clients, which then also get access and a low label. WARP creates the first pipe
instance with `FILE_FLAG_FIRST_PIPE_INSTANCE`, so another process cannot pre-create the name.

## Access control

WARP identifies the client process of every connection (`GetNamedPipeClientProcessId`) and applies
three policies, all set by administrators under `HKLM\Software\Policies\WARP` (or by the user under
`HKCU\Software\WARP`):

| Setting | Effect |
| --- | --- |
| `ApiAllowedClients` | If set, only these executables (file names, e.g. `findmyfile.exe`) may use the API; everyone else gets `unauthorized` |
| `ApiRestrictActivityScope` + `ApiActivityClients` | If restricted, only the listed executables get the **activity scope** |
| `ApiAllowAppContainerClients` | Lets packaged (AppContainer) apps connect |

**Scopes.**

| Scope | Operations | Granted to |
| --- | --- | --- |
| none | `Ping`, `GetStatus`, `WaitForChanges` | Every client that may connect |
| activity | `QueryActivity`, `GetSubjectSummaries`, `SearchActivity`, `GetContextSummary`, `ListContextSummaries`, `GetSearchContext`, `ScoreCandidates` | Every client, unless restricted by policy |
| control | `Purge`, `Pause`, `Resume` | WARP itself only (its CLI and tray); other clients get `forbidden` |

`GetStatus` gives other clients the health summary only; paths, settings, log lines and current
work items are included only for WARP itself.

## Requests, responses and errors

A request is a JSON object with an `op` string and the operation's parameters:

```json
{"op": "GetSubjectSummaries", "keys": ["C:\\Users\\me\\Documents\\Plan.docx"]}
```

Unknown parameters are ignored. A successful response has `"ok": true`; a failed one has
`"ok": false` and an `error` object:

```json
{"api_version": 3, "ok": false, "error": {"code": "invalid_request", "message": "'keys' must be an array of 1..256 paths, URLs, app ids or subject keys"}}
```

| Code | Meaning | What to do |
| --- | --- | --- |
| `invalid_json` | The request is not valid JSON (the message gives the offset) | Fix the request |
| `invalid_request` | A parameter is missing, has the wrong type or is out of range | Fix the request; `ScoreCandidates` adds `error.details` |
| `unknown_op` | No such operation (for example a removed v2 operation) | See [Migrating from API v2](#migrating-from-api-v2) |
| `unauthorized` | The client is not in `ApiAllowedClients` | Ask the administrator |
| `forbidden` | The operation needs a scope this client does not have | Do without, or ask the administrator |
| `unavailable` | The store or the summary engine is not running (starting, failed, or the disk is full) | Retry later; `Ping` and `GetStatus` still answer |
| `busy` | Too many connections | Retry after a short delay |
| `request_too_large` | The request exceeds 1 MiB | Send less |
| `context_expired` | A `ScoreCandidates` reference is unknown or older than 60 s | Get a new one with `GetSearchContext` |
| `context_invalidated` | History or privacy settings changed since the reference was made | Discard derived scores; get a new reference |
| `internal_error` | Unexpected failure (logged by WARP) | Retry once; report if it persists |

Responses may gain new fields in later builds; ignore fields you do not know.

## Common parameters

**Time windows.** Operations that read a period accept either

- `start` and `end`: integer UTC Unix **seconds** (`end` is optional and defaults to now; it is
  inclusive to the end of that second), or
- `window_secs`: a period ending now, clamped to [60 s, the operation's maximum].

Responses report the effective window as `start_ms` / `end_ms` (UTC milliseconds).

**Kinds.** `kinds` filters by subject kind: an array of `"document"`, `"image"`, `"app"`, `"web"`.
Omitted or empty means all kinds; an unknown value is `invalid_request`.

**Keys.** Wherever an item is named you may pass what you have - a file path in any spelling, a
URL, a document identity such as `gdoc:...`, a packaged-app AUMID or a subject `key` returned
earlier. WARP normalizes it the same way it normalizes what it records (see [Subjects](#subjects)).

## The data model

### Subjects

A subject is one thing the user used. Activity rows link to it, and it carries the current summary.

| Field | Type | Description |
| --- | --- | --- |
| `key` | string | Stable identity. Documents and images: the lowercased canonical path (`c:\users\me\docs\plan.docx`). Apps: the executable's path key, or `aumid:<aumid>` for packaged apps; an app **window** that showed something its title names (a chat, a mail folder or message, a folder, a terminal session): `<app key>#<what the title names, lowercased>`. Web: a document identity (`gdoc:...`, `yt:...`, `gh:...`) or the canonical URL |
| `kind` | string | `document`, `image`, `app` or `web` (app windows are `app`) |
| `display` | string | Display name: file name, app name, page title, or for an app window what it showed and the app ("Chat with Alice Smith and Bob Jones — Microsoft Teams") |
| `context` | string | App windows only: what the window showed, from its title ("Chat with Alice Smith and Bob Jones", "Mail folder “Inbox”", "Folder “Solo Trips”"); absent for the app itself |
| `locator` | string | Full path, executable path or URL (when there is one) |
| `host` | string | Web pages: the site |
| `first_seen_ms`, `last_seen_ms` | integer | First and latest qualifying use |
| `state` | string | `pending` (waiting for its summary), `ready`, `failed` (will be retried), `skipped` (excluded by settings), `unsupported` |
| `state_detail` | string | Why a subject has only a fallback summary or none, e.g. `password protected`, `model unavailable: ...`, `cloud file is not available offline` |

### Item summaries

| Field | Type | Description |
| --- | --- | --- |
| `id` | integer | Summary version; a changed item gets a new version, older activity keeps the version that described it then |
| `brief` | string | One line, at most 160 characters |
| `detailed` | string | Two or three sentences, at most 600 characters |
| `method` | string | `model` (written by Qwen3.5 from the content - for an app window, from what it showed), `title` (an app window, from what its title names: "Chat with Alice Smith in Microsoft Teams"), `catalog` (shipped app summary, for an app whose window names nothing more), `extractive` (title and leading sentences of the content), `metadata` (name, type, size or site only) |
| `source` | string | Where the input came from: `ifilter`, `ooxml`, `plaintext`, `wic` (image), `uia` (page or app-window text), `title` (page or window title only), `catalog`, `version_info` (app version resource), `metadata` |
| `model` | string | `qwen3.5-2b` or `qwen3.5-0.8b` when `method` is `model` |
| `truncated_input` | boolean | Only part of the content was summarized (`MaxDocumentChars`) |
| `modified_ms` | integer | Documents and images: the file's last-write time (UTC ms) of the version summarized. While a file keeps it (and its size), WARP never reads it again |
| `generated_ms` | integer | When the summary was written |

A subject's `summary` is `null` until its first summary exists. Every subject eventually gets one:
when content cannot be read or the model cannot run, a deterministic `extractive`, `title` or
`metadata` summary is written and `state_detail` says why.

Two rules keep summaries honest about time:

- **Unchanged items keep their summary.** A document or image with the same size and last-write time,
  a page or app window whose text is the same content (WARP compares a sketch that ignores counters,
  clocks and small edits) is not summarized again. A page or window whose content changed is
  summarized again at most every 30 (pages) or 10 (app windows) minutes.
- **A visit can have its own version.** What the window of an app whose title names only the app
  (WhatsApp) showed is linked to that visit's activity rows (`QueryActivity`) and used by context
  summaries of the period, while the app's own summary (`GetSubjectSummaries`, `SearchActivity`) stays
  what the app is.

Password-protected and encrypted documents are never recorded: no subject, no activity, no summary.

### Context summaries

A context summary describes a period: `detailed` (three to six sentences), written by the model from
the 2-3 sentence summaries of the most significant items used in the period, and `brief` (one or two
sentences) condensed from that detailed text - or, until the model has written them, assembled
deterministically from the item summaries (the brief says what the main items are about, not just
their names). `method` is
`model`, `extractive` or `mixed` (one of the two texts from the model). Model-written summaries and
the **hourly digests** WARP writes for every local clock hour are stored and listed by
`ListContextSummaries`.

## Operations

### Ping

Liveness. Needs no scope and answers even when the store is closed.

```json
{"op": "Ping"}
```

```json
{"api_version": 3, "ok": true, "pong": true, "now": 1797495270, "version": "7.1.0", "store_open": true}
```

### GetStatus

Health and statistics. Needs no scope. Fields marked † are included only for WARP itself.

```json
{"op": "GetStatus"}
```

| Field | Description |
| --- | --- |
| `version`, `pid`, `session_id`, `started_utc`, `uptime_secs` | The running instance |
| `paused`, `paused_until`, `consent_acknowledged` | Capture state (`paused_until` is UTC seconds; a very large value means "until resumed") |
| `store` | `open`, `path`†, `schema_version` (7), `integrity`, `db_bytes`, `wal_bytes`, `queue_depth`, `enqueued`, `dropped`, `written`, `batches`, `write_errors`, `last_commit_utc`, `change_seq`, `reset_seq`, `raw_retention_days`, `summary_retention_days`, `subjects`, `summaries`, `context_summaries`, `withheld` (protected documents kept out of the store) |
| `summaries` | `enabled`, `running`, `paused`, `blocked_on_battery`, `model_state` (`unavailable`, `idle`, `loading`, `ready`, `running`), `model`, `unavailable_reason`, `model_file`†, `projector_file`†, `current_job`†, `last_error`†, `queued`, `queued_fresh`, `queued_backlog`, `queued_context`, `summarized`, `fallbacks`, `failures`, `context_summaries`, `catalog_hits`, `skipped`, `reused` (unchanged items used again without the model), `withheld` (protected documents found since start), `last_summary_ms`, `last_model_seconds`, `app_catalog_entries`, `workers` {`inference_pid`, `inference_integrity`, `inference_peak_commit_bytes`, `content_pid`, `content_integrity`} |
| `cpu` | The single-processor limit as it is in force now: `limited`, `processor` (now), `started_on`, `group`, `affinity_mask` (hex string), `efficiency_class`, `heterogeneous`, `system_processors`, `selection` (`auto-efficient`: the most efficient core of a hybrid processor, `auto`, `configured`: the `CpuCore` setting, `fallback`: no CPU-set information), `balancing` (WARP moves off a processor other programs keep busy), `moves`, `last_move_ms`, `other_work_share` (percent of WARP's processor other programs used in the last sample) |
| `capture` | `files` {`enabled`, `etw_running`, `usn_running`, `recent_running`, `mru_running`, `emitted`, `filtered`, `queue_dropped`, `etw_events_lost`, `etw_buffers_lost`, `last_event_ms`, `session`, `last_error`†}, `launches` {...}, `web` {`enabled`, `running`, `uia_available`, `pages`, `private_dropped`, `excluded_dropped`, `uia_requests`, `uia_timeouts`, `uia_failures`, `page_texts`, `page_text_failures`, `last_event_ms`}, `app_content` {`enabled`, `running`, `dwell_seconds`, `reads`, `failures`, `last_read_ms`}, `focus_enabled` |
| `presence` | `state` (`active`, `passive`, `away`, `locked`, `asleep`), `since`, `ms_since_input`, `fullscreen`, `locked`, `on_battery`, `media_playing`†, `mic_in_use`†, `camera_in_use`† |
| `api` | `requests`, `errors`, `rejected`, `busy`, `active_connections`, `pipe`, `pipe_owned` |
| `log` | `warnings`, `errors`, `path`†, `recent_problems`† |
| `elevated`, `headless`, `logon_task_installed`, `data_dir`† | The process |
| `settings`† | Effective settings (policy values marked `(policy)`) |

### QueryActivity

The timeline of a period: every recorded use of a subject, newest first, each with the summary
that described the item at that time. Only activity that belongs to a subject is returned - system
file noise, momentary app flashes and private browsing never are. Activity scope.

| Parameter | Type | Default | Description |
| --- | --- | --- | --- |
| `start`, `end` / `window_secs` | integer | last hour | At most 31 days |
| `kinds` | string[] | all | Subject kinds |
| `limit` | integer | 100 | 1-500 rows per page |
| `include_detailed` | boolean | false | Include each summary's `detailed` text |
| `cursor` | string | - | `next_cursor` of the previous page |

```json
{"op": "QueryActivity", "window_secs": 3600, "kinds": ["document", "web"], "limit": 50}
```

```json
{
  "api_version": 3, "ok": true, "start_ms": 1797491670000, "end_ms": 1797495270000,
  "activities": [
    {
      "type": "focus", "id": 812, "start_ms": 1797494100000, "end_ms": 1797495180000, "action": "focus",
      "app": "WINWORD.EXE", "title": "Q3 Marketing Budget Review.docx - Word",
      "path": "C:\\Users\\me\\Documents\\Q3 Marketing Budget Review.docx", "active_secs": 742,
      "subject": {"key": "c:\\users\\me\\documents\\q3 marketing budget review.docx", "kind": "document",
                  "display": "Q3 Marketing Budget Review.docx", "state": "ready",
                  "locator": "C:\\Users\\me\\Documents\\Q3 Marketing Budget Review.docx"},
      "summary": {"id": 57, "brief": "Q3 budget review for the Contoso Cold Brew launch, allocating $1.2 million across channels.", "method": "model"}
    },
    {
      "type": "browse", "id": 455, "start_ms": 1797493900000, "end_ms": 1797493900000, "action": "visit",
      "app": "msedge.exe", "title": "Cold brew market size 2026", "path": "https://www.example.com/cold-brew-market",
      "subject": {"key": "https://www.example.com/cold-brew-market", "kind": "web", "display": "Cold brew market size 2026", "state": "pending",
                  "locator": "https://www.example.com/cold-brew-market"},
      "summary": null
    }
  ],
  "next_cursor": "1797493900000:browse:455"
}
```

| Activity field | Description |
| --- | --- |
| `type` | `file`, `launch`, `browse` or `focus` |
| `action` | Files: `OPEN`, `CREATE`, `MODIFY`, `RENAME`, `DELETE`, `DOWNLOAD`; others: `launch`, `visit`, `focus` |
| `start_ms`, `end_ms` | Equal for events; the session span for `focus` |
| `app` | Process that acted (files), launched app, browser, or focused app |
| `title`, `path` | Window or page title; file path, executable path or URL |
| `active_secs` | Focus sessions: seconds with user input |
| `subject` | `key`, `kind`, `display`, `state`, `context` (app windows), `locator` |
| `summary` | `id`, `brief`, `detailed` (if requested), `method`, `modified_ms` (documents and images) - or `null` while pending. The version that described the item at that time: for an app whose title names only the app, what the window showed during that visit |

Pass `next_cursor` back as `cursor` (with the same window) for the next page; it is `null` on the
last page.

### GetSubjectSummaries

The current summaries of the items you name - up to 256 per request. Activity scope.

| Parameter | Type | Description |
| --- | --- | --- |
| `keys` | string[] | 1-256 paths, URLs, document identities, AUMIDs or subject keys |

```json
{"op": "GetSubjectSummaries", "keys": ["C:\\Users\\me\\Documents\\Q3 Marketing Budget Review.docx", "D:\\never-used.txt"]}
```

```json
{
  "api_version": 3, "ok": true,
  "results": [
    {
      "input": "C:\\Users\\me\\Documents\\Q3 Marketing Budget Review.docx",
      "key": "c:\\users\\me\\documents\\q3 marketing budget review.docx", "found": true,
      "subject": {"key": "c:\\users\\me\\documents\\q3 marketing budget review.docx", "kind": "document",
                  "display": "Q3 Marketing Budget Review.docx", "locator": "C:\\Users\\me\\Documents\\Q3 Marketing Budget Review.docx",
                  "first_seen_ms": 1797400000000, "last_seen_ms": 1797495180000, "state": "ready"},
      "summary": {"id": 57,
                  "brief": "Q3 budget review for the Contoso Cold Brew launch, allocating $1.2 million across channels.",
                  "detailed": "The approved Q3 marketing budget of $1.2 million was split between social media, in-store tastings and billboards. The review recommends moving $150k from billboards to tastings.",
                  "method": "model", "source": "ifilter", "model": "qwen3.5-2b", "truncated_input": false, "generated_ms": 1797494160000}
    },
    {"input": "D:\\never-used.txt", "key": "d:\\never-used.txt", "found": false}
  ]
}
```

Results are in request order; `input` echoes what you sent and `key` is the normalized key.
`found: false` means WARP has no record of the user using that item (it is not an error).

### SearchActivity

Full-text search over the names and summaries of everything the user used. Each word of the
query must match the start of a word (`budg` finds "budget"); results are ranked by relevance -
a match in the name counts four times, in the brief twice, in the detailed text once - then by
recency. Activity scope.

| Parameter | Type | Default | Description |
| --- | --- | --- | --- |
| `query` | string | - | 1-1024 UTF-8 bytes |
| `kinds` | string[] | all | Subject kinds |
| `limit` | integer | 20 | 1-100 |

```json
{"op": "SearchActivity", "query": "cold brew", "kinds": ["document", "web"]}
```

```json
{"api_version": 3, "ok": true, "results": [{"subject": {"key": "...", "kind": "document", "display": "Q3 Marketing Budget Review.docx", "...": "..."}, "summary": {"id": 57, "brief": "...", "...": "..."}}]}
```

Each result has the same `subject` and `summary` objects as `GetSubjectSummaries`.

### GetContextSummary

What the user was doing in a period. Activity scope.

| Parameter | Type | Default | Description |
| --- | --- | --- | --- |
| `start`, `end` / `window_secs` | integer | last hour | At most 31 days |
| `kinds` | string[] | all | Only these kinds of items |
| `wait_ms` | integer | 0 | Wait up to this long (0-120000 ms) for the model-written summary |
| `refresh` | boolean | false | Ignore a stored summary with the same inputs and write a new one |
| `include_items` | boolean | true | Include the items the summary is about |

```json
{"op": "GetContextSummary", "window_secs": 3600, "wait_ms": 60000}
```

```json
{
  "api_version": 3, "ok": true,
  "context": {
    "status": "ready", "cached": false, "start_ms": 1797491670000, "end_ms": 1797495270000, "scope": "all",
    "brief": "Reviewed the Q3 cold brew marketing budget and researched the cold brew market.",
    "detailed": "The user spent most of the hour on the Q3 Marketing Budget Review in Word, which splits $1.2 million across social media, tastings and billboards. Alongside it they read a market-size article about cold brew in Edge and kept Teams open for a short call.",
    "method": "model", "stale": false, "updating": false, "model": "qwen3.5-2b", "id": 31, "generated_ms": 1797495300000,
    "signature": "9b1c0e5d4f3a2e1b0c9d8e7f6a5b4c3d",
    "item_count": 3, "pending_items": 0,
    "items": [
      {"key": "c:\\users\\me\\documents\\q3 marketing budget review.docx", "kind": "document", "display": "Q3 Marketing Budget Review.docx",
       "active_secs": 742, "opens": 1, "edits": 2, "visits": 0, "launches": 0, "last_ms": 1797495180000, "app": "WINWORD.EXE",
       "summary_status": "ready", "brief": "Q3 budget review for the Contoso Cold Brew launch, allocating $1.2 million across channels."}
    ]
  }
}
```

| `status` | Meaning |
| --- | --- |
| `ready` | `brief` and `detailed` are final - stored (`cached: true`) or just written - or, with `stale: true`, the summary written a little earlier for a period of the same length, returned while a newer one is written (`updating: true`) |
| `pending` | The model is still writing them; `brief` and `detailed` hold a deterministic summary of the same items meanwhile. Ask again later (or pass `wait_ms`) |
| `empty` | Nothing significant was used in the period |
| `paused` | Capture is paused (also when it was paused while the model was writing this summary); the deterministic summary is returned |
| `unavailable` | Summaries are turned off or the engine is not running (or stopped while writing); the deterministic summary is returned when there is one |

How it works: WARP ranks the items used in the period by engagement, keeps the most significant
ones (at least one of each kind present first, then the rest - up to 20 for the brief summary, 10
for the detailed one), and leaves out momentary app switches, Windows shell surfaces, a browser whose
pages are listed and a bare document app whose documents are. Each item contributes the summary
version that described it in the period. The items and their versions form the `signature`; if a
stored summary has the same scope and signature it is returned at once. Otherwise the request is
queued ahead of all other summary work - and while it is written, the summary written in the last
quarter of the period's length (3 minutes to 2 hours) for a period of the same length is returned
with `stale: true` (and `updating: true` while the newer one is being written; pass `wait_ms` to wait
for it). A period that ends now is rewritten at most every 10 minutes per period length, so polling never
churns; an earlier period always gets an overview of its own. WARP also
refreshes the summary of the last hour in the background every `ContextRefreshMinutes` (default 15).
`pending_items` counts selected items whose own summary is still being written; a context summary
written meanwhile uses their names.

| Item field | Description |
| --- | --- |
| `key`, `kind`, `display`, `context` | The subject (see [Subjects](#subjects)) |
| `active_secs`, `opens`, `edits`, `visits`, `launches`, `last_ms`, `app` | Its use in the period |
| `summary_status`, `brief` | `ready` with the one-line summary used, or `pending` |

### ListContextSummaries

Stored context summaries overlapping a period, newest first: model-written window summaries and the
hourly digests. Activity scope.

| Parameter | Type | Default | Description |
| --- | --- | --- | --- |
| `start`, `end` / `window_secs` | integer | last 24 hours | At most 400 days |
| `kind` | string | both | `hourly` (one per local clock hour with activity) or `window` (model-written summaries of requested periods and of the background refresh) |
| `limit` | integer | 48 | 1-500 |

```json
{"op": "ListContextSummaries", "window_secs": 86400, "kind": "hourly"}
```

```json
{
  "api_version": 3, "ok": true,
  "summaries": [
    {"id": 30, "kind": "hourly", "scope": "all", "start_ms": 1797489000000, "end_ms": 1797492600000,
     "brief": "Planned the spring release and answered support tickets.", "detailed": "...", "method": "model", "model": "qwen3.5-2b",
     "item_count": 6, "generated_ms": 1797492720000,
     "items": [{"subject_key": "...", "kind": "document", "display": "Release plan.docx", "summary_id": 12, "active_secs": 1310,
                "opens": 1, "edits": 3, "visits": 0, "launches": 0, "score": 1340}]}
  ]
}
```

### WaitForChanges

Long poll: returns when WARP's history changes - a subject is created or used, a summary or context
summary is written, or history is deleted - or when the timeout expires. Needs no scope.

| Parameter | Type | Default | Description |
| --- | --- | --- | --- |
| `since` | integer | 0 | The `current` value of your previous call |
| `timeout_ms` | integer | 20000 | 0-25000 |

```json
{"op": "WaitForChanges", "since": 4410, "timeout_ms": 20000}
```

```json
{"api_version": 3, "ok": true, "changed": true, "current": 4417, "reset_seq": 12}
```

`changed` is true when `current` is beyond `since`. If `reset_seq` differs from the value you saw
before, the whole history was cleared: drop everything you cached. `retry_after_ms` is present when
too many long polls are already parked; wait that long before polling again.

### GetSearchContext

A frozen, evidence-backed snapshot of the user's current (or a past) task, for re-ranking search
results with `ScoreCandidates`. No model runs; queries and candidates are never stored. Activity
scope.

| Parameter | Type | Default | Description |
| --- | --- | --- | --- |
| `mode` | string | `current` | `current`: the 15 minutes ending now. `interval`: the period `start`-`end` |
| `start`, `end` | integer | - | `interval` only: UTC seconds, at most 30 days |
| `as_of` | integer | now | `interval` only: knowledge cutoff (UTC seconds; `end` ≤ `as_of` ≤ now) |

`current` mode rejects `start`, `end` and `as_of`.

```json
{"op": "GetSearchContext", "mode": "current"}
```

The response carries `context_ref` (an opaque reference, valid for 60 s), `expires_ms`,
`model_on_request_path: false`, `capabilities: {"candidate_ids": true}` and `context`
(`schema: "warp.task-context.v1"`):

| `context` field | Description |
| --- | --- |
| `mode`, `start_ms`, `end_ms`, `as_of_ms`, `latest_evidence_ms` | The frozen period |
| `available`, `partial`, `truncated`, `selection_truncated`, `privacy_redacted` | Completeness. `truncated` (an evidence read hit its bound) makes scoring fall back |
| `presence`, `coverage` | User presence and capture coverage in the period |
| `entities[]` | Up to 64 evidence cards: `id`, `entity_key`, `kind`, `title`, `display`, `workspace`, `resolution`, `eligible`, `first_ms`, `last_ms`, `active_ms`, `exposure_ms`, `passive_ms`, `idle_ms`, `unknown_ms`, `quality`, `evidence_refs`, `observed_actions` |
| `tasks[]` | Task hypotheses: `id`, `label`, `status: "hypothesis"`, `primary`, `start_ms`, `end_ms`, `workspace`, `entities`, `evidence_refs`, `time_semantics`, `uncertainty` |
| `episodes[]` | Observed segments: `entity_key`, `kind`, `start_ms`, `end_ms`, `exposure_ms`, `active_ms`, `unknown_ms` |
| `relations[]` | Typed relations between entities with their support |
| `ranking` | `deterministic` |

Tasks are hypotheses, not facts; `primary` applies only to fresh current context. Only explicit
opens (Recent items, Office MRU, shell), downloads, attributed edits and resolved focus or page
sessions count as evidence - never file I/O by an unknown process. A reference does not change when
new activity arrives; a purge, clear, retention run or privacy-setting change invalidates it.

### ScoreCandidates

Bounded, explainable score adjustments for the search results your app already found. Activity
scope.

| Parameter | Type | Description |
| --- | --- | --- |
| `context_ref` | string | From `GetSearchContext` |
| `query` | string | The user's query, 1-1024 UTF-8 bytes |
| `intent` | string | `general` (default), `download`, `open` or `modify` |
| `correlation` | string | `canonical_key` (default: candidates are identified by their normalized path, which must be unique) or `candidate_id` (recommended: every candidate carries your own `candidate_id`, echoed back) |
| `candidates` | object[] | 1-256 candidates |

| Candidate field | Description |
| --- | --- |
| `candidate_id` | `candidate_id` mode: a non-empty opaque string of at most 128 bytes, unique in the request |
| `key` | Absolute Windows file path |
| `base_score` | Your score, finite, 0-200, on a FindMyFile-style scale (exact/token 100, prefix 75, substring 40, content 20, fuzzy 15-18) |
| `name`, `title` | Optional metadata (at most 1024 / 2048 bytes) used for the query-agreement check |
| `exact` | Optional: the candidate is an exact name or path match |

```json
{
  "op": "ScoreCandidates", "context_ref": "search-6f0c...", "correlation": "candidate_id", "query": "budget",
  "candidates": [
    {"candidate_id": "r1", "key": "C:\\Users\\me\\Documents\\Q3 Marketing Budget Review.docx", "name": "Q3 Marketing Budget Review.docx", "base_score": 75},
    {"candidate_id": "r2", "key": "C:\\Archive\\budget-2019.xlsx", "name": "budget-2019.xlsx", "base_score": 100, "exact": true}
  ]
}
```

The response repeats `context_ref`, `rule_version`, `input_watermark`, `expires_ms`, `partial`, and
states `max_score_delta: 8`, `exact_matches_first: true` and
`query_and_candidates_persisted: false`. Each entry of `candidates` (in request order) has
`candidate_id` (in that mode), `key` (normalized), `found`, `identity` (`observed_path`,
`artifact_alias`, `unseen`, `ambiguous_reused_path`), `eligible`, `fallback` (why no adjustment
applies, e.g. `stale`, `query_mismatch`, `paused`, `not_present`), `task_fit`, `interval_activity`,
`typed_relation`, `evidence_quality`, `score_delta` (0-8), `score_semantics`, `reasons` and
`evidence_refs`.

Apply the deltas like this (as `SearchRanking.h` does):

1. Add `score_delta` to `base_score`. Never remove a candidate because it was not found.
2. Keep exact name or path matches ahead of non-exact ones, then stable-sort by the adjusted score.
3. When no delta applies, keep your baseline order exactly.
4. On any error (`context_expired`, `context_invalidated`, a timeout, an older WARP), show the
   baseline results.

A delta needs literal agreement between the query and the candidate and a base score of at least
20; popularity alone never lifts an unrelated file. Fresh current context (five minutes) is
required for task membership; a file observed directly in the last 15 minutes earns a small
activity boost (`recent_file_observation`, +1.6) even when another task is primary.

Invalid candidates fail the whole request with `invalid_request`; `error.details` names the
zero-based `candidate_index`, the `field` and a `reason` (`invalid_path`, `invalid_base_score`,
`invalid_metadata`, `invalid_type`, `invalid_candidate_id`, `duplicate_candidate_id`,
`duplicate_canonical_key` with `duplicate_of`).

### Purge

Deletes history. **Control scope (WARP only).** Exactly one criterion per request:

| Parameter | Deletes |
| --- | --- |
| `start`, `end` (UTC seconds) | Everything recorded in the period, the subjects used only then, and the context summaries overlapping it |
| `key` or `entity_key` | One item: its subject, every summary version, its activity, and every context summary that used it |
| `domain` | A site and its subdomains |
| `path_prefix` | A folder and everything below it |

```json
{"op": "Purge", "domain": "example.com"}
```

```json
{"api_version": 3, "ok": true, "rows_deleted": 42}
```

Records about purged items or time that arrive later (for example a Recent-items replay) are not
stored again.

### Pause and Resume

Control scope (WARP only).

```json
{"op": "Pause", "minutes": 60}
{"op": "Pause", "until": 1797500000}
{"op": "Pause", "indefinite": true}
{"op": "Resume"}
```

`minutes` is 1-10080 (default 60). Pausing stops capture and summarizing (a running generation is
cancelled). The response has `paused` and `paused_until`; if policy controls the pause state,
`ok` is false with error code `locked`.

## Integration guide

**A search app** (for example [FindMyFile](https://github.com/sumanthewhiz/find-my-file)):

1. Run your own search. WARP does not replace your index; it adds context.
2. Call `GetSearchContext` once per search and `ScoreCandidates` with your top candidates (use
   `candidate_id` correlation); apply the deltas as described above.
3. Show each result's `brief` from `GetSubjectSummaries` (up to 256 keys per call) as a
   description, and `detailed` on hover or in a preview pane.
4. Offer `SearchActivity` as "things I used recently about ..." - it finds pages and documents by
   what they are about, not just by name.
5. Keep everything optional: when the pipe is missing, a call fails or times out, show the
   baseline results.

**A dashboard or assistant** that shows what the user is working on:

1. Call `GetContextSummary` with `window_secs` of the period to show; render `brief`, and the
   `detailed` text and `items` on demand.
2. If `status` is `pending`, or `updating` is true, show the text you got and ask again a little
   later (or with `wait_ms`); `stale: true` text is the model's, written a few minutes earlier.
3. Use `WaitForChanges` to refresh when something changes instead of polling.
4. Use `ListContextSummaries` with `kind: "hourly"` for a day view.

**Good practice for every client:**

- Verify the server process before sending anything; connect to your own session's pipe.
- Set your own end-to-end deadline for each call; a connect timeout alone is not one.
- Treat every summary as untrusted text: it is derived from documents and pages the user opened.
  Render it as plain text, never as markup or instructions to an AI agent.
- Do not store summaries longer than you need them; WARP deletes them when the user purges history
  or retention expires, and `reset_seq` tells you when everything was cleared.
- Ignore response fields you do not know.
- App windows are subjects of kind `app` too: group or label them with `context` and `display`
  ("Chat with Alice Smith — Microsoft Teams"), and use the summary of the activity row
  (`QueryActivity`) when you show a particular visit.

## Client examples

### PowerShell / .NET

```powershell
$session = (Get-Process -Id $PID).SessionId
$pipe = [System.IO.Pipes.NamedPipeClientStream]::new('.', "WarpFileActivityAPI-$session", [System.IO.Pipes.PipeDirection]::InOut)
$pipe.Connect(5000)
$pipe.ReadMode = [System.IO.Pipes.PipeTransmissionMode]::Message
function Invoke-Warp([string] $json) {
    $bytes = [Text.Encoding]::UTF8.GetBytes($json)
    $pipe.Write($bytes, 0, $bytes.Length)
    $buffer = [byte[]]::new(65536); $response = [IO.MemoryStream]::new()
    do { $n = $pipe.Read($buffer, 0, $buffer.Length); $response.Write($buffer, 0, $n) } while (-not $pipe.IsMessageComplete)
    [Text.Encoding]::UTF8.GetString($response.ToArray()) | ConvertFrom-Json
}
(Invoke-Warp '{"op":"GetContextSummary","window_secs":3600}').context.brief
Invoke-Warp '{"op":"GetSubjectSummaries","keys":["C:\\Users\\me\\Documents\\Plan.docx"]}'
$pipe.Dispose()
```

### C#

```csharp
using System.IO.Pipes;
using System.Text;
using System.Text.Json;

static JsonDocument CallWarp(string json, int timeoutMs = 5000)
{
    int session = System.Diagnostics.Process.GetCurrentProcess().SessionId;
    using var pipe = new NamedPipeClientStream(".", $"WarpFileActivityAPI-{session}", PipeDirection.InOut);
    pipe.Connect(timeoutMs);
    pipe.ReadMode = PipeTransmissionMode.Message;
    byte[] request = Encoding.UTF8.GetBytes(json);
    pipe.Write(request, 0, request.Length);
    using var response = new MemoryStream();
    var buffer = new byte[65536];
    do { int n = pipe.Read(buffer, 0, buffer.Length); response.Write(buffer, 0, n); } while (!pipe.IsMessageComplete);
    return JsonDocument.Parse(response.ToArray());
}

using var doc = CallWarp("{\"op\":\"SearchActivity\",\"query\":\"cold brew\"}");
foreach (var r in doc.RootElement.GetProperty("results").EnumerateArray())
    Console.WriteLine($"{r.GetProperty("subject").GetProperty("display")}: {r.GetProperty("summary").GetProperty("brief")}");
```

Production clients should also verify the server process (`GetNamedPipeServerProcessId` via
P/Invoke) and apply a read deadline (`ReadAsync` with a `CancellationToken`).

### Python

[`tests/python/warp_pipe.py`](tests/python/warp_pipe.py) is a dependency-free reference client
(ctypes); the CI integration tests use it.

```python
import warp_pipe
print(warp_pipe.call({"op": "GetContextSummary", "window_secs": 3600, "wait_ms": 30000})["context"]["brief"])
```

### WARP's own CLI

`WARP!.exe` itself is a client: `--status`, `--context [minutes]`, `--activity [minutes]` and
`--search <text>` print the JSON response (see [README.md](README.md#command-line)).

## Migrating from API v2

API v3 is a clean break: WARP 7 replaced the engagement-score and title-based context model with
content summaries, and the v2 operations below were removed (they return `unknown_op`).

| v2 | v3 |
| --- | --- |
| Raw events (no `op`), `QueryTimeline` | `QueryActivity` (subject-linked activity with summaries) |
| `QueryInferences`, `ScoreEntities`, `ResolveFileIdentity` | `GetSubjectSummaries` |
| `TopEntities`, `GetRelated`, `GetWorkThreads` | `GetContextSummary` (`items` are ranked by engagement) |
| `SearchActivity` (names and titles) | `SearchActivity` (names **and summaries**; response is `results[].subject/summary`) |
| `GetRecentContext`, `GetRecentContexts`, `GetCurrentContext` | `GetContextSummary`, `ListContextSummaries` |
| `GetContextEvidence`, `GetIntervalContext` | `GetSearchContext` (`mode: "interval"`) |
| `GetChanges`, `GetInferenceDeltas` | `WaitForChanges` + re-read what you show |
| `WaitForChanges` (`since_seq`) | `WaitForChanges` (`since`; `since_seq` still accepted) |
| `GetSearchContext`, `ScoreCandidates` | Unchanged contract |
| `Ping`, `GetStatus`, `Purge`, `Pause`, `Resume` | Same operations; `GetStatus` fields changed (`summaries`, `cpu`) |

The v2 compatibility pipe `\\.\pipe\WarpFileActivityAPI` (without a session suffix) no longer exists.

## Versioning

- `api_version` changes only for incompatible changes. Within version 3, fields and operations are
  only added.
- Check `api_version` (or call `Ping`) when you connect; when it is not 3, use your fallback.
- `rule_version` (search scoring) and the item and context `method` values let you tell how a
  result was produced.
