WARP - Windows Activity Reasoning Platform (version 7.1.0)
==========================================================

WARP is a background agent for Windows 10/11. It notices which
documents, images, apps and web pages you use on this PC and keeps, for
each of them, a one-line and a short (2-3 sentence) summary of what it
is about. The summaries are written from the item's content by an AI
model (Qwen3.5) that runs only on this PC. From them WARP also writes
brief and detailed summaries of any period - for example "the last
hour" - and one for every hour. Other programs on this PC, for example
a search app, can read this through a local API.

Everything stays on this PC: no cloud calls, no telemetry. WARP never
uses more than one processor core.


WHAT IT RECORDS
---------------
  * Files you open, create, save, download or rename; app starts;
    which window and document is in front and for how long; web pages
    (titles and privacy-filtered addresses); whether you are active,
    away or locked; names of printed documents; optionally (off by
    default) which app copied what kind of data to the clipboard.
  * Summaries of the documents, images, apps and web pages you use.

  To write a summary WARP reads the text of the document or web page,
  or the picture, inside a locked-down helper process and gives it to
  the local model. For an app, it reads what the app's window shows
  (a chat, an e-mail, a terminal's screen) once you have used the
  window for 15 seconds; until then, or when an app shows no text,
  the summary says what the window's title names (for example "Chat
  with Alice Smith in Microsoft Teams"). Windows that show a document
  or picture are summarized from the file instead, and file managers
  only by their title. The content
  itself is never stored - only the summary. Files, pages and windows
  that have not changed are not summarized again. WARP never records
  keystrokes, screenshots or clipboard content.


PRIVACY
-------
  * On first start WARP explains what it records and asks before it
    starts. If you decline, it starts paused until you choose "Resume
    recording".
  * Private / InPrivate / Incognito windows, sign-in pages, password
    managers and the apps, sites, window titles and folders you exclude
    are never recorded or read. Online-only cloud files and network
    locations are never read; in app windows, password fields and
    anything typed into a box are never read.
  * Password-protected and encrypted documents are never recorded at
    all - not even their names, nor window titles that name them -
    and anything recorded about them before is deleted.
  * Passwords, card numbers and key-like text are removed before the
    model sees a document and again from what it writes.
  * Pause, turn summaries off (per kind) or delete history at any time;
    deleting history deletes its summaries. "Delete activity >
    Everything..." securely wipes the database.
  * Raw activity is kept 30 days; items and their summaries 395 days
    after their last use. Both are configurable.
  * The data folder is readable only by you, SYSTEM and Administrators,
    and is EFS-encrypted where Windows supports it.
  * Only programs on this PC can use the API; IT can restrict which.


INSTALL
-------
  Requires Windows 10 (1709 or later) or Windows 11 on an x64 or ARM64
  PC, about 2.1 GB of disk space and administrator approval once.
  1. Unzip the package for your PC's architecture (x64 or ARM64).
  2. Open a command prompt in that folder and run:

         WARP!.exe --install

     Approve the administrator prompt. WARP copies itself to
     %ProgramFiles%\WARP, registers a scheduled task
     ("\WARP\WARP Agent - <your user SID>") that starts it at every
     sign-in with administrator rights (needed for file and app-launch
     capture), and starts it right away. You can then delete the
     unzipped folder.
  3. Every Windows user who wants WARP runs --install once.

  Double-clicking WARP!.exe also works: it offers to install, or starts
  WARP if it is already installed.

  Upgrading from WARP 7.0: install over it; your history is kept.
  Upgrading from WARP 6: WARP 7 keeps your old history file untouched
  (activity.db.v<version>-<time>) and starts a new one. Delete that
  file once you no longer need it.


UNINSTALL
---------
  "%ProgramFiles%\WARP\WARP!.exe" --uninstall
      Stops WARP, removes the scheduled task and the program files.
  "%ProgramFiles%\WARP\WARP!.exe" --uninstall --remove-data
      Also deletes your history (%LOCALAPPDATA%\WARP).


TRAY ICON
---------
  Right-click the WARP icon in the notification area:
    Open                   show the WARP window (or double-click the icon)
    Status                 show health and settings
    Pause for 1 hour
    Pause until tomorrow   (until 06:00)
    Resume recording       (shown while paused)
    Delete activity        Last 15 minutes / Last hour / Today / Everything...
    Exit                   stop WARP until your next sign-in

  The window shows your activity with its summaries, summarizes any
  period, lists past summaries and searches names and summaries. Its
  tabs are Overview, Activity, Summaries, Search and Status (Ctrl+1 to
  Ctrl+5); it follows the Windows light or dark mode unless you choose
  one under "..." > Appearance.


COMMAND LINE
------------
  WARP!.exe --status                print status (JSON)
  WARP!.exe --context [minutes]     summary of the last minutes (default 60)
  WARP!.exe --activity [minutes]    activity with summaries
  WARP!.exe --search <text>         search names and summaries
  WARP!.exe --start                 start the installed agent now
  WARP!.exe --pause <minutes>       pause recording (default 60)
  WARP!.exe --resume                resume recording
  WARP!.exe --purge-hours <n>       delete the last n hours
  WARP!.exe --purge-domain <host>   delete a web site and its subdomains
  WARP!.exe --purge-path <folder>   delete everything under a folder
  WARP!.exe --summarize-file <path> summarize one file now (JSON)
  WARP!.exe --install  or  --uninstall [--remove-data]

  These (except --summarize-file) talk to the WARP running in your
  session; output goes to the console, or to a file when redirected.


SETTINGS
--------
  Registry:  HKCU\Software\WARP            your settings
             HKLM\Software\Policies\WARP   IT policy (overrides and locks)
  Common values (DWORD unless noted):
    SummariesEnabled          1    write summaries
    SummaryModel (string)     qwen3.5-2b   or qwen3.5-0.8b (smaller, faster)
    SummarizeDocuments, SummarizeImages, SummarizeWebPages,
    SummarizeApps             1    set 0 to stop summarizing that kind
    SummarizeAppContent       1    set 0 to summarize app windows from
                                   their titles only
    SummarizeOnBattery        1    set 0 to wait for AC power
    MaxDocumentChars          3000 characters of a document the model reads
    WebPageDwellSeconds       10   seconds in front before a page is read
    AppContentDwellSeconds    15   seconds of use before a window is read
    CpuCore                   -1   processor core to use (-1 = automatic)
    RawRetentionDays          30   raw history, 1-3650 days
    SummaryRetentionDays      395  items and summaries, 7-3650 days
    AwayAfterSeconds          300  no input this long = away
    CaptureFiles, CaptureAppLaunch, CaptureFocus, CaptureWeb,
    CapturePrint              1    set 0 to turn a capture source off
    CaptureClipboardMetadata  0    set 1 to record clipboard metadata
    EncryptDataDir            1    EFS-encrypt the data folder
    LogLevel                  1    0 debug ... 3 error
    ExcludedApps, ExcludedTitlePatterns, ExcludedDomains,
    ExcludedPathPrefixes      REG_MULTI_SZ lists of things never to
                              record or read
    ApiAllowedClients, ApiActivityClients (REG_MULTI_SZ) and
    ApiRestrictActivityScope  limit which programs may use the API
  WARP re-reads these values every 30 seconds. Summary settings,
  exclusions, pause, retention and file capture apply right away;
  turning app-launch, web or focus capture on or off applies at the
  next start (tray > Exit, then WARP!.exe --start). README.md lists
  every value.


PERFORMANCE
-----------
  WARP uses one processor core at most, and its model runs at low
  priority, so summaries wait while that core is busy; when other
  programs keep it busy, WARP moves to an idle core. On a typical
  laptop core a document takes about half a minute (0.8B model) to a
  minute or more (2B), an image a minute or two; known apps are
  instant. The model uses 2 to 3 GB of memory while working (2B;
  about 1.4 to 1.8 GB with 0.8B) and is unloaded after 5 idle minutes.


DATA AND LOGS
-------------
  History:  %LOCALAPPDATA%\WARP\activity.db
  Logs:     %LOCALAPPDATA%\WARP\logs\warp.log   (rotating)
  Crashes:  %LOCALAPPDATA%\WARP\dumps\          (WARP restarts itself)
  Program:  %ProgramFiles%\WARP\  (models in models\, licenses in licenses\)


API (FOR DEVELOPERS)
--------------------
  Local named pipe, message mode, UTF-8 JSON (API version 3):
    \\.\pipe\WarpFileActivityAPI-<SessionId>   (your Windows session id)
  Examples:
    {"op":"Ping"}
    {"op":"GetContextSummary","window_secs":3600}
    {"op":"GetSubjectSummaries","keys":["C:\\Users\\me\\Documents\\Plan.docx"]}
    {"op":"SearchActivity","query":"budget"}
  See API.md for every operation. API version 2 operations were removed.


THIRD-PARTY NOTICES
-------------------
  See NOTICE.md and the "licenses" folder (SQLite, llama.cpp and ggml,
  the LLVM OpenMP runtime, the Qwen3.5 models, the Visual C++ runtime).
  SHA256SUMS.txt lists the SHA-256 hash of every file in this package.


AUTHOR
------
  Suman Ghosh
