# WARP database schema (version 7)

WARP 7 keeps its history in one SQLite database per user. This document describes every table.
Apps should read WARP's data through the [API](API.md), not the file: the schema may change in
any release, and the API is the supported contract.

- [Files and settings](#files-and-settings)
- [Conventions](#conventions)
- [Overview](#overview)
- [Activity tables](#activity-tables)
- [Subjects and summaries](#subjects-and-summaries)
- [Context summaries](#context-summaries)
- [Evidence tables](#evidence-tables)
- [Other tables](#other-tables)
- [Retention and deletion](#retention-and-deletion)
- [What is never stored](#what-is-never-stored)

## Files and settings

| | |
| --- | --- |
| Database | `%LOCALAPPDATA%\WARP\activity.db` (with `activity.db-wal` and `activity.db-shm`) |
| Folder | Access limited to the user, SYSTEM and Administrators; EFS-encrypted when `EncryptDataDir` is on (default) |
| Version | `PRAGMA user_version = 7` |
| Journal | WAL, `synchronous=NORMAL`, `secure_delete=ON` (deleted content is overwritten), WAL size limit 64 MB |
| Writers | Exactly one: WARP's store writer thread. Readers are read-only connections (`query_only`) |
| Upgrade from 6 | A version 6 database (WARP 7.0) is upgraded in place, in one transaction: `subject.context`, `subject_summary.source_modified_ms` and `subject_summary.content_sketch` are added, `source_modified_ms` is filled in from the `size:mtime` fingerprints of document and image summaries, and the `withheld` table is created. Documents WARP 7.0 recorded with a "password protected" metadata summary are then withheld (deleted and kept out) |
| Older versions | A database of any other version is **not migrated**: it is renamed, untouched, to `activity.db.v<version>-<unix seconds>` and a new one is created (it is not integrity-checked first: it is only archived). Delete the archive when it is no longer needed |
| Damaged files | A database that fails `PRAGMA quick_check` is renamed to `activity.db.corrupt-<unix seconds>`; one whose schema cannot be created to `activity.db.schema-failed-<unix seconds>`; WARP then starts fresh |
| Full-text search | `summary_fts` (FTS5). If the SQLite build lacks FTS5, `meta.fts_available = 0` and search uses `LIKE` |

## Conventions

- `timestamp`, `start_ts`, `end_ts`, `exit_ts`: UTC Unix **seconds**.
- `*_ms` columns: UTC Unix **milliseconds**.
- Keys (`entity_key`, `subject.key`, `doc_key`, ...) are WARP's normalized identities: lowercased
  canonical paths for files, `aumid:<id>` for packaged apps, document identities (`gdoc:...`,
  `yt:...`, `gh:...`) or canonical URLs for web pages - see `EntityKey.h`. An app window's subject key
  is its app's key, `#` and what the window's title names, lowercased (`...\ms-teams.exe#chat | alice
  smith, bob jones`); its activity rows keep the app's key as `entity_key`.
- Text is UTF-8.

## Overview

```mermaid
erDiagram
    subject ||--o{ subject_summary : "versions"
    subject ||--o| subject_summary : "current_summary_id"
    subject ||--o{ file_activity : "subject_id"
    subject ||--o{ app_launch_activity : "subject_id"
    subject ||--o{ browsing_activity : "subject_id"
    subject ||--o{ app_focus_activity : "subject_id"
    subject_summary ||--o{ file_activity : "summary_id"
    subject_summary ||--o{ app_focus_activity : "summary_id"
    context_summary ||--o{ context_summary_subject : "inputs"
    subject ||--o{ context_summary_subject : "used by"
    file_activity ||--o| observation : "provenance"
    app_focus_activity ||--o{ activity_episode : "episodes"
    evidence_relation ||--o{ relation_support : "support"
    observation ||--o{ relation_support : "supports"
```

| Group | Tables |
| --- | --- |
| Raw activity | `file_activity`, `app_launch_activity`, `browsing_activity`, `app_focus_activity`, `presence_interval`, `clipboard_activity`, `print_activity` |
| Summaries | `subject`, `subject_summary`, `summary_fts`, `context_summary`, `context_summary_subject` |
| Privacy | `withheld` |
| Evidence | `observation`, `activity_episode`, `source_coverage`, `artifact_alias`, `privacy_scope`, `evidence_relation`, `relation_support` |
| Bookkeeping | `meta` |

## Activity tables

The four activity tables share the attribution columns WARP knows when it records an event:

| Column | Description |
| --- | --- |
| `source_pid`, `source_exe` | Process that acted (wrote the file, opened the page, ...) |
| `foreground_pid`, `foreground_exe` | Foreground app at the time |
| `ms_since_input` | Milliseconds since the last keyboard or mouse input |
| `parent_pid`, `parent_exe` | Parent of the acting process |
| `created_window_ms` | When the acting process showed its first window |
| `confidence` | 0-1: how likely the event reflects the user's own action |
| `entity_key` | Normalized key of what the event is about |
| `event_ms`, `source` | Event time (ms) and the capture source |
| `subject_id` | The [subject](#subject) the row belongs to, or `NULL` (noise, redacted, not a summarizable kind) |
| `summary_id` | The [summary version](#subject_summary) that described the subject when this happened - for a focus row, possibly a version of that visit only (what an app's window showed) |

### file_activity

| Column | Description |
| --- | --- |
| `id`, `timestamp` | Row id; time (s) |
| `action` | `OPEN`, `CREATE`, `MODIFY`, `RENAME`, `DELETE`, `DOWNLOAD` |
| `path`, `old_path` | File path (and the previous path of a rename) |
| `source` | `etw` (kernel file I/O), `usn` (NTFS change journal), `rdcw` (directory watcher), `recent` (Recent items), `mru` (Office MRU) |
| `presence` | User presence at the time (`active`, `passive`, `away`, ...) |
| `is_dir` | 1 for folders |
| `origin_url` | Downloads: the page or URL the file came from (privacy-filtered) |

Indexes: `timestamp`, `entity_key`, `subject_id`.

### app_launch_activity

| Column | Description |
| --- | --- |
| `exe_name`, `exe_path`, `pid` | The launched process |
| `creator_pid`, `creator_exe` | Who started it |
| `aumid` | Packaged app identity |
| `session_id` | Windows session |
| `exit_ts`, `lifetime_secs` | Filled in when the process exits |

### browsing_activity

| Column | Description |
| --- | --- |
| `browser` | Browser executable |
| `title`, `url` | Page title and canonical URL (credentials, fragments, tracking parameters removed) |
| `host` | Site |
| `doc_id`, `doc_kind` | Document identity behind the URL (`gdoc:...`, `yt:...`) and its kind |
| `dwell_secs` | Time the page stayed in the foreground |
| `presence`, `window_id` | Presence; browser window |

### app_focus_activity

One row per foreground session of a window.

| Column | Description |
| --- | --- |
| `exe_name`, `exe_path`, `aumid` | The app |
| `window_title`, `window_class`, `desktop_id` | The window |
| `start_ts`, `end_ts`, `duration_secs` | The session |
| `active_secs`, `passive_secs`, `idle_secs`, `unknown_secs` | Engagement: with input, watching or listening, idle, not known |
| `doc_key`, `doc_display`, `doc_type`, `doc_resolution` | The document or page the window showed, and how it was resolved |
| `presence` | Presence at the end of the session |

A session is stored as checkpoint rows of one **episode** (`activity_episode.episode_id`, every 30 s and
at its end). When an episode of an app window whose title names something specific reaches 10 active
seconds, its rows link the window's subject (the earlier ones are moved to it).

## Subjects and summaries

### subject

What activity is about: a document, an image, an app, an app window that showed something specific (a
chat, a mail folder or message, a folder, a terminal session) or a web page. See
[ARCHITECTURE.md](ARCHITECTURE.md#4-storage-and-subjects) for what creates a subject.

| Column | Description |
| --- | --- |
| `id` | Row id (also the `summary_fts` rowid) |
| `key` | Unique normalized identity |
| `kind` | `document`, `image`, `app`, `web` (app windows are `app`) |
| `display` | File name, app name, page title, or for an app window what it showed and the app ("Chat with Alice Smith — Microsoft Teams") |
| `context` | App windows: what the window showed, from its title ("Chat with Alice Smith"); `NULL` otherwise |
| `locator` | Path, executable path or URL |
| `host` | Web pages: site |
| `aumid` | Packaged apps |
| `first_ms`, `last_ms` | First and latest qualifying use |
| `current_summary_id` | Current [summary version](#subject_summary) |
| `state` | `pending`, `ready`, `failed`, `skipped`, `unsupported` |
| `state_detail` | Why (e.g. `password protected`, `model unavailable: ...`) |
| `attempts`, `next_attempt_ms` | Retry bookkeeping for failed work |
| `fingerprint` | Version of the item last looked at (`size:mtime` for files) |
| `change_seq` | Change sequence of the last update (drives `WaitForChanges`) |

Indexes: `last_ms`, (`kind`, `last_ms`), (`state`, `next_attempt_ms`), `host`.

### subject_summary

One row per summary version. Older versions stay while activity rows refer to them. A version may
describe one visit only (what the window of an app whose title names only the app showed): it is then
linked to that visit's focus rows and is never the subject's `current_summary_id`.

| Column | Description |
| --- | --- |
| `id`, `subject_id` | Version and subject |
| `brief`, `detailed` | One line; two or three sentences |
| `method` | `model`, `title` (an app window, from its title), `catalog`, `extractive`, `metadata` |
| `source` | `ifilter`, `ooxml`, `plaintext`, `wic`, `uia` (page or app-window text), `title`, `catalog`, `version_info`, `metadata` |
| `model`, `prompt_version` | Which model and prompt wrote it |
| `fingerprint`, `content_hash` | Item version and SHA-256 of the normalized content (the content itself is not stored) |
| `input_chars`, `truncated` | How much content was summarized; whether it was cut at `MaxDocumentChars` |
| `trigger_ms`, `created_ms`, `duration_ms` | Activity that caused it; when it was written; how long it took |
| `stats` | JSON: token counts and timings of the model call |
| `source_modified_ms` | Documents and images: the file's last-write time of the version summarized |
| `content_sketch` | Pages and app windows: `s1:<simhash>:<exact>:<words>` (hex) of the text summarized - a near-duplicate sketch, not the text - so unchanged content keeps its summary |

### summary_fts

FTS5 table over `display`, `brief`, `detailed` (`unicode61`, diacritics removed); `rowid` =
`subject.id`. Kept in step with each subject's current summary.

## Context summaries

### context_summary

| Column | Description |
| --- | --- |
| `id`, `kind` | `window` (a requested or background-refreshed period) or `hourly` (digest of a local clock hour) |
| `start_ms`, `end_ms`, `scope` | Period and kinds (`all`, or e.g. `document,web`) |
| `signature` | Hash of the inputs: the period length, the items and their summary versions (sorted) and the prompt version |
| `brief`, `detailed` | The summary |
| `method`, `model`, `prompt_version` | `model`, `extractive` or `mixed` |
| `item_count`, `items` | The inputs (JSON: key, kind, display, summary id, engagement) |
| `created_ms`, `duration_ms` | |

Indexes: (`kind`, `end_ms`, `start_ms`), (`scope`, `signature`).

### context_summary_subject

(`context_id`, `subject_id`): which subjects a context summary used, so deleting a subject deletes
the context summaries that mention it. Rows are removed with their context summary (trigger).

## Withheld items

### withheld

Password-protected and encrypted documents WARP must never record - as hashes: the database never
holds such a document's name or path.

| Column | Description |
| --- | --- |
| `key_hash` | SHA-256 (hex) of `withheld:` and the item's normalized key (primary key) |
| `reason` | `encrypted_package` (found before recording), `password_protected` (reported by a reader), ... |
| `since_ms` | When it was withheld |
| `name_hash` | SHA-256 (hex) of `withheld-name:` and the document's file name without its extension, lowercase |

Withholding an item deletes everything recorded about it (as a purge of that item does) and the focus
rows whose window title names it (rows FocusTracker had not matched to the file); WARP loads the hashes
at startup and drops any later record whose key - or, for a window not matched to a file, whose title's
document name - hashes to one before it is stored. Clearing all history keeps them, so protected
documents stay out.

## Evidence tables

The evidence model records provenance and engagement in a form that can be reasoned about over
time. It drives the search context (`GetSearchContext` / `ScoreCandidates`).

| Table | Content |
| --- | --- |
| `observation` | One per stored activity row: kind, row id, event and receive time, provenance payload (actor quality, timestamp kind, redaction, ...), change sequence |
| `activity_episode` | Revisioned foreground episodes (exposure, active, passive, idle and unknown time) of focus sessions and pages |
| `source_coverage` | Which capture sources were running, degraded or missing, and when - so missing data is never mistaken for inactivity |
| `artifact_alias` | Path ↔ artifact identity over time (renames, safe saves) |
| `privacy_scope` | Hashes of purged scopes (sites, folders) and their time ranges; no plaintext |
| `evidence_relation`, `relation_support` | Typed relations between items (e.g. a download's origin) and the observations that support them |

Triggers delete the observations, episodes and aliases of an activity row with it, and relations
whose support disappears.

## Other tables

| Table | Content |
| --- | --- |
| `presence_interval` | `start_ts`, `end_ts`, `state` (`active`, `passive`, `away`, `locked`, `asleep`) |
| `clipboard_activity` | Off by default (`CaptureClipboardMetadata`): the owning app and the formats - never the content |
| `print_activity` | Document name, printer, pages |
| `meta` | `fts_available`, `schema_created_ms`, `evidence_available_from`, `relations_available_from`, `change_seq_hw` (change-sequence high-water mark), `reset_seq`, `purged_ranges` (purge floors), `usn:<volume>` (USN journal cursors) |

## Retention and deletion

| Data | Kept |
| --- | --- |
| Raw activity, presence, clipboard and print rows, and their evidence | `RawRetentionDays` (default 30) |
| Subjects and their current summaries | `SummaryRetentionDays` (default 395) after their last use, once no activity row refers to them |
| Superseded summary versions | Until no activity row refers to them |
| Context summaries | `SummaryRetentionDays` |
| Withheld hashes | Kept (they name nothing and keep protected documents out) |

Retention runs at startup and every six hours. A **purge** (time range, item, site or folder)
deletes the matching activity rows, the subjects concerned with every summary version, and the
context summaries that used them or overlap the purged time. A **clear** deletes everything and
rebuilds the file. Purges record floors (`meta.purged_ranges`, `privacy_scope`) so that records
reported later about purged items or time are not stored again. With `secure_delete` on, and the
WAL truncated after a clear, deleted text does not linger in the file.

## What is never stored

- Document text, web page and app window text and image pixels: they exist only in memory (WARP's
  worker processes, or WARP itself for UI Automation text) and in the model request, and are discarded
  once the summary is written (only a SHA-256 and a near-duplicate sketch of the normalized text are
  kept, to recognize unchanged content). Without the model a window's text is dropped, never quoted.
- Anything about password-protected or encrypted documents - not even their names.
- Keystrokes, screenshots and clipboard contents.
- Private browsing windows, sign-in pages, and excluded apps, sites, titles and folders.
