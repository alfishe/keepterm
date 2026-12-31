# Changelog

Every release has a section here; its text becomes the body of the GitHub release
(`tools/release_notes.py`). Add changes under `[Unreleased]` as they land. To release, rename
that heading to `## [X.Y.Z] - YYYY-MM-DD`, set `project(VERSION X.Y.Z)` in `CMakeLists.txt`,
start a new empty `[Unreleased]`, and push the tag `vX.Y.Z`.

## [Unreleased]

- **The warning that a conversation also runs in another tab is hard to miss now.** The pill over an
  agent's pane that says the same conversation is open elsewhere (two writers lose each other's
  history) was small, grey and easy to overlook. It is now body-size bold text with a larger icon on a
  warning-tinted background with a border, reads "Also runs in “project › tab”", and in a narrow pane it
  stays inside the pane and shortens the name with an ellipsis.
- **Fixed: a sleeping agent's tab lost its name.** When keepterm puts an idle agent to sleep, the agent
  clears its terminal title as it ends, so the sidebar and the tab showed the folder's name instead of
  the conversation's. The pane now keeps the title it had while the agent ran, across a restart too,
  until the agent wakes and sets its own.
- **Faster floods with the history on.** A flood of output (a `cat` of a big file, a build log) ran
  10-20% slower with the history store on slow machines (a 4+4 core arm64 board), because the text
  index was built beside the output. During a flood keepterm now stores only the raw output, and builds
  the text and the commands of it once the output calms down, from the stored output: the same lines,
  positions and times, a moment later. Meanwhile a history search does not find the newest lines of the
  flood. A crash or a restart in the middle loses nothing: the state the deferred text starts from is
  kept on the disk (`deferred.ktsn`) until the text is in.
- **Fixed (Windows): a closed session could not come back from the history.** Now and then a session
  host hung in its last step, after it had saved everything: Windows ran the libraries' unload code at
  the process's exit, and that code waited for a lock no thread would release. The hung host kept the
  history's lock file open, so opening the session from the history failed with "locked by another
  process". The host now ends without that code.

## [0.4.6] - 2026-12-27

- **Fixed: a second keepterm window process could start beside the running one.** Started again while it
  ran (a launcher's hotkey, the Dock after the app was replaced under a running window, a second click),
  keepterm opened another window process on the same workspace and the same sessions: two writers of one
  state. A start now takes a lock on the profile's `gui.lock` before it reads anything; when another window
  holds it, the start brings that window to the front and exits.

## [0.4.5] - 2026-12-26

- **Copying from an AI agent's pane gives paragraphs.** Claude Code wraps its answers itself and writes each
  screen line as a line of its own, so a copied answer had a line break and a two-space indent every 70 or so
  characters. While an agent runs in the pane, a copy now joins the lines of a paragraph; list items, tables,
  code and status lines stay apart. `terminal.copy_joins_agent_lines = false` turns it off; a block selection
  (Alt-drag) copies the lines as shown.

## [0.4.4] - 2026-12-25

- **Crash reports on every platform.** A keepterm process that crashes (a bad memory access, an illegal
  instruction, an abort, an uncaught exception, a stack overflow) writes `crash-<time>-<pid>.txt` into the
  `crashes` folder of its logs and prints it to stderr: version, the signal or exception, registers, the stack
  and the loaded modules with their build ids; on Windows also a minidump. The process then ends as before
  (core dumps keep working). Every release carries `keepterm-<os>-<arch>-symbols` beside the packages, and
  `tools/symbolicate.py` turns a report into functions and source lines with them.
- Windows: with `KEEPTERM_STATE_DIR` set, the logs go into its `logs` folder too, as on Linux and macOS.
- README: Linux runs natively on Wayland (since 0.4.2), not through Xwayland.

## [0.4.3] - 2026-12-25

- **Linux: closing Settings no longer crashes keepterm on NVIDIA under Wayland.** Every window had its own
  Vulkan instance, and the driver's Wayland presentation broke when one of them went: the main window's next
  frame jumped to a null pointer inside the driver. All windows now share one instance.
- The renderer auto-detection now waits for the compositor's answer to its test frame: a Wayland compositor
  that cannot take the GPU's buffers (for example a headless one) made keepterm switch to Vulkan and lose its
  display connection a moment later; it now stays on the software renderer there.
- `keepterm --start-check` keeps drawing for a second after the first frame and only then reports success.
- `keepterm status` shows the renderer in use.
- Linux: session sockets fall back to `/tmp` when `XDG_RUNTIME_DIR` is too long for a socket path, as on macOS
  (no shell could start there).

## [0.4.2] - 2026-12-25

- **Linux: native Wayland.** keepterm opens its windows on Wayland itself (xdg-shell), so it starts in sessions
  without Xwayland, such as a GNOME session started with `--no-x11` or a headless remote desktop session; before,
  it quit at once with "no X display". It picks the window system the way the session announces it: Wayland when
  `WAYLAND_DISPLAY` is set, else X11 when `DISPLAY` is set, and falls back to X11 (Xwayland) when Wayland does not
  open. A login without either (ssh) opens no window on the screen of another login of the same user. `--ws x11` or `--ws wayland` picks one. Rendering on Wayland uses Vulkan, else the CPU (shared-memory
  buffers); fractional scaling, the clipboard and the primary selection, input methods, drag and drop of files and
  the cursor themes work. libwayland 1.20 or newer is needed; with an older one keepterm uses X11.

- **Window buttons where the system draws no frame.** GNOME on Wayland leaves the title bar to the application:
  the title bar of every keepterm window then has minimize, maximize and close buttons, moves the window when
  dragged (double-click maximizes, right-click opens the window menu), and the window's edges resize it.

- New command `keepterm --start-check`: starts a window as a user's start does (window system, fonts, renderer,
  a shell), waits for the first frame on screen, prints what it used and exits; exit code 1 and the reason when the
  window cannot start. It touches no saved workspace and no running keepterm. The release packages run it on every
  platform, on Linux under X11 and under Wayland, before they are published.

## [0.4.1] - 2026-12-25

- **Fixed: keepterm did not start when a font file could not be read.** The window closed at once, before it
  appeared, without a word. On Windows it happened after a Windows Terminal update: Windows Terminal brings Cascadia
  Mono, the default font, in its app package, and the font cache still pointed into the old package folder, which
  nobody can read. keepterm now skips font files it cannot open and takes the same face from another file (Cascadia
  Mono is also in the Windows font folder), else another monospace font.

- **A window that cannot start now says why.** Started from Explorer, keepterm shows the reason in a message box
  (and it is kept in the audit journal); before, the window just did not appear. Errors about a font file name the
  file and the reason.

- **Linux arm64 packages:** `keepterm-Linux-arm64.tar.gz` and `.deb`, for aarch64 systems with glibc 2.28 or newer
  (tested on an RK3588 board with Ubuntu 24.04).

- New command `keepterm --font check`: resolves and opens the fonts a window starts with, without opening a window,
  and prints the files. The release packages run it on every platform before they are published.

## [0.4.0] - 2026-12-25

- **Windows 7 SP1 works.** keepterm runs on Windows 7 SP1 x64, with or without its updates: tested on a bare SP1,
  with the March 2019 rollup and with the Platform Update. Windows 7 has neither ConPTY nor the console driver of
  the bundled console host, so its panes use keepterm's console agent. What kept it from working:
  - no program started in a pane: the agent passed Windows 7's console handles in a way 7 refuses;
  - characters outside the system code page showed as `?`: the agent's hidden console now uses a TrueType font;
  - cmd showed its prompt marks as text (`←]133;A`) in every prompt: a console without escape sequences (before
    Windows 10 1511) gets no marks from cmd now; PowerShell keeps its marks, which do not go through the console;
  - without update KB2533623, Direct3D 11 and DirectWrite looked absent, so keepterm drew on the CPU and found
    fonts by scanning the font folders; it now loads them from System32 there too;
  - memory keepterm gave back stayed counted in its working set.

- **Fixed (Windows): a new window larger than the screen.** keepterm opened its window at the size it asked for,
  even beyond the screen (the default size on a 1024x768 screen, or a size saved on a bigger monitor). A new window
  is now fitted into its monitor's work area, the taskbar left free.

- **Fixed (Windows): a keepterm command could fail with "no such endpoint"** when another command had just
  finished talking to the same window or session: the name it connects to vanished for a moment.

- Windows error messages now show the error code, and errors about a lock file name the file.

## [0.3.0] - 2026-12-24

- **Fixed: after Wake the keys went nowhere.** A click on the **Wake** button of a sleeping agent left the keyboard
  focus on the button, which hides once the agent is up. The pane's terminal now gets the focus (and the pane becomes
  the focused one of its tab), unless you moved the focus elsewhere meanwhile.

- **Fixed (Windows): tab titles showed `keepterm-conhost.exe`.** With the fast console, a program that does not set
  its own title (cmd, PowerShell) had the console host's path as its window title. It now has its own program path,
  as with the Windows console host.

- **Less CPU with many sessions on macOS.** keepterm watched its config folder with every subfolder, so every
  session's history writes woke every other session and window. Subfolders are no longer watched.

- **Less CPU while idle on Windows**, where keepterm checks which program runs in each pane: it now reads only the
  pane's own processes instead of a snapshot of every process on the machine. **Heavy output is lighter on memory**:
  the scrollback reuses a freed page instead of allocating one for every page it fills.

- **Commands that ask a session (kill, process info, agent context, MCP frames) give up in time.** One time
  limit now covers the whole request; before, connecting, the handshake and the answer each had their own, so a busy
  session could make a command wait three times as long.

- Windows builds: the code compiles against the Windows 7 SP1 headers (newer functions are looked up at run time),
  and the bundled console host builds with clang-cl too.

- **Output on Windows is about 40 times faster.** keepterm now ships its own console host, `keepterm-conhost.exe`,
  built from the open-source OpenConsole (Windows Terminal, MIT), and uses it for every pane on Windows 8 and later,
  Server 2016 included. A program that prints a lot (a build log, `cat` of a big file) reached about 2 MiB/s through
  the Windows console host and now reaches about 100 MiB/s. On Server 2016 it also brings true color and mouse input
  in console programs. `extended.openconsole = false` turns it off. If it cannot start, the pane uses the Windows
  console host as before, keepterm says so once ("Fast console turned off", the reason in `keepterm pane inspect`),
  and new panes skip it until the next reboot or keepterm update.

- **An agent that cannot wake stays asleep and says why.** When the first key cannot start a sleeping agent (its
  project folder is on a disk that is not mounted, or the agent is not installed any more), the pane stays asleep
  with its conversation kept, the notice says why, and the next key tries again. Before, the pane woke to a bare
  shell and the conversation was forgotten 15 s later. A restore after a reboot does the same, and an agent that is
  not found is noticed in 5 s instead of after the 10-minute ready wait. "Forget agent session" on a sleeping pane
  now gives the pane back to the shell at once.

- **Faster terminal parsing everywhere.** Plain text is parsed and stored in history in fewer instructions per
  character; with the history store on, output loses no measurable speed on Windows and Linux.

- **After a reboot only the agents you need start at once.** An agent resumes at once if a window shows its pane
  or it was active in the last 10 minutes; the others come back asleep and the first key in the pane starts them.
  Dozens of agents no longer start together after a restart. `agents.restore_awake_within` sets the time (`0s`
  resumes every agent).

- **A pane warns when its agent conversation also runs somewhere else.** An Up arrow in a shell with a shared
  history can bring back another pane's `claude --resume`, and two Claude Code sessions on one conversation write over
  each other's history. The pane that opened the conversation second now shows where else it runs (another pane's
  title, or another terminal) in its top right corner; `keepterm pane inspect` shows it as `agent_twin`.

- **Fixed: idle Claude Code agents went to sleep never.** Claude Code redraws an update notice every 30 minutes
  while it waits at its prompt, and that output counted as activity, so the 60 minute quiet spell was never
  reached. Output of an agent that says it waits at its prompt no longer keeps it awake.

- **Fixed: agents come back after a reboot.** When the machine shut down, the agents ended a moment before their
  session hosts, and the hosts took that for the user quitting the agent: after the restart those panes had a bare
  shell instead of their conversation. Now a pane keeps its agent unless the agent has been gone for 15 s.
- **A sleeping agent stays asleep across a restart, and a restore that cannot start an agent leaves it asleep:**
  the pane shows the sleeping notice and the first key starts the agent with its conversation. Before, a sleeping
  agent was started at once with everything else, and a pane whose shell was slow to start was left at a bare
  prompt.
- **Fixed: a click on a tab while the sidebar still scrolls no longer moves the tab to another project.** After a
  swipe on a touchpad the list keeps moving; a click with a slight tremble then dropped the tab on whatever project
  had slid under the pointer.

- **Fixed: the "restored from" line no longer overwrites the last line of a restored pane.** When a session ended
  while its last line was ended by a carriage return alone (a program that redraws its line, or a crash between the
  two halves of a line end), the restore wrote its separator over that line, and Session History joined the two.
- **Fixed: a waking agent no longer locks the keyboard.** When a sleeping agent woke and Claude Code first asked
  its own question ("resume from a summary?"), keepterm waited for its normal prompt and held every key for up to
  ten minutes, then dropped them. Now the keys are held only while the agent starts: at most 3 s after it runs when it
  is not ready, 10 s at most in any case. Keys typed while it slept never answer such a question; they are dropped and
  you answer it yourself. `keepterm agent unblock` (also over MCP) ends a hold at once, and `keepterm agent wake`
  wakes a pane's agent. A session host started by an older keepterm keeps the old behavior until its session ends.
- **Tab switcher with previews (Ctrl+Tab):** hold Ctrl and press Tab to see the tabs in the order you used them,
  each as a card with its live terminal text in a small font (every pane where it sits in the tab; the newest lines
  at the bottom when they do not all fit), the tab's color, project, program and memory, and the moon of a sleeping
  agent. Tab and Shift+Tab (or the arrows, or the mouse) move the selection; letting go of Ctrl switches, Enter
  switches at once, Esc stays. A quick Ctrl+Tab still flips to the previous tab without showing anything.
  `tabs.previews = false` turns the cards off; `tabs.recent_limit` caps how many tabs it lists. Recent Tab now
  follows the tabs across projects (before, it did not switch at all).
- **Fixed (macOS):** Ctrl+Tab and Ctrl+Shift+Tab never reached keepterm (AppKit used them for moving focus between
  controls), so key bindings on them did nothing. A modifier released through an event another program posted
  (System Events, remote control tools) was lost as well.
- **Replace Project Path with Current Directory** works: the palette command makes the focused pane's folder the
  project's folder (the name, tabs and sessions stay). Before, it only said it was not available.
- **Font size per project, kept:** Increase / Decrease / Reset Font Size change the terminal font of the project the
  window shows (scratch and the quick terminal have their own too), and the size is saved: each project opens with its
  size after a restart. Before, one size served every project of a window and went back to `font.size` at every start.
  The panes of other projects keep their size and grid while one project zooms. The size is relative to `font.size`,
  so a new `font.size` in Settings moves every project with it. The Settings, Session History and output windows keep
  their zoom across restarts as well, and the Settings window now zooms with the font size keys on Windows and Linux.
- **A sleeping agent is plain to see:** the small "asleep" chip in the corner is replaced by a notice over the whole
  terminal: the frozen screen washed out, and a pill in the middle with the agent's name, since when it sleeps (with
  the date once that is not today), the memory it held when it was ended, "any key wakes it" and a **Wake** button.
  Wake starts the agent again with its session; the pill's tooltip says why it sleeps and that its conversation is
  kept.
- **Fixed:** on Windows Server 2016 (the console agent), a flood of output under load could repeat a screenful of
  lines in the scrollback and the history, or drop lines without the "output skipped" notice: a read of the console
  that never settled was painted anyway. Such a read now sends nothing; the next one catches up, or, when nothing
  could measure how far the console moved meanwhile, marks the skip.
- **Fixed:** a program that ended before the window attached to its new session (a short command) could make the
  pane start it again as a dead session; the session now waits for the window and shows the final screen and exit
  code.
- **Fixed:** `tools/release_notes.py` failed on a Windows console whose code page has no "→"; it writes UTF-8 now.

## [0.2.0] - 2026-12-13

- **Idle agents hibernate:** an agent that waited at its prompt for an hour (`agents.hibernate_after`, default 60m)
  without input or output is ended to free its memory, never while it runs a tool command or a background task. The
  pane keeps its screen and shows an "asleep" badge; the first key or paste starts the agent again with its
  conversation (`claude --resume`) and then hands it the held input. `agents.hibernate = false` turns it off; both
  settings are in Settings → Idle Agents and take effect at once.
- **Idle sessions give their memory back:** a session with no input and no output for 15 minutes
  (`session.reclaim_after`, `0s` turns it off) is pushed out of memory once per quiet spell: its scrollback is
  compressed, the host returns its free heap, and the OS is asked to page the session's programs out (Linux: the
  session's cgroup, Windows: every working set). The Sessions page of the resource popover has Free Memory to do it at
  once, and rows to copy the session id and restore folder.
- **Compressed scrollback:** the cold pages of a quiet terminal (2 s without output) are compressed with zstd, in the
  session host and in the app; agent transcripts take about a tenth of the memory, output speed is unchanged.
- **Less memory for shaping:** one cache of shaped text per font set serves every pane and is bounded to 2 MB; each
  pane used to keep its own, about 35 MB per pane with an agent's spinner redrawing.
- **Linux:** with a systemd user manager every session host runs in its own `keepterm-<profile>-<id>.scope`; scopes a
  dead host left behind are stopped.
- **Fixed:** a session host that did not answer at shutdown or suspend was ended without its programs, which went on
  running; its whole process tree is now listed while it still runs and ended with it.
- **Fixed:** a session host kept the memory it had queued for a slow client after the client had read it.

- **Colors for projects, tabs and panes:** a palette of 32 colors (8 hues in 4 tones, the same in the light and dark
  themes) replaces the 9 project colors. A tab and a pane can have a color of their own; without one, a tab shows its
  project's and a pane its tab's. The colors show as bars: next to the project and tab names in the sidebar (thinner
  and paler for a tab that inherits), in the title bar's `project › tab`, in each pane header, and as the focused
  pane's frame; the project's folder icon takes its color. The terminal is never tinted. The Color item of the
  project, tab and pane menus opens a grid of the colors (pointer or arrow keys); the same from the command palette
  (Color Project…, Color Tab…, Color Pane…) and the CLI: `keepterm project color`, `tab color`, `pane color` take a
  color's key (`light-teal`), its name, a hue alone or `none`. Layouts save and apply tab and pane colors. Project
  colors saved by earlier builds read as the light tone of their hue; yellow, purple and gray, which the palette names
  differently, read as no color.
- **Sessions in the status bar popover:** its new first page lists one row per console session with the memory and
  CPU of the session's whole process tree, sortable, flat or grouped by project. A session unfolds into its processes
  in place; a double click goes to its pane. The detail shows memory and CPU charts, peak memory, CPU time, the
  folder and the top processes, with Go to Pane, Processes and Kill Session. Processes and Agent follow as before.
  The popover's charts of ended processes and closed panes are dropped after their span, so a popover left open does
  not grow.

- **Window size and position are kept:** the main window opens where it was at the last quit, with its size, and
  maximized or full screen if it was. Before, the frame was never recorded and every start opened a 1100 x 700 window.
  The frame is taken a moment after a move or resize ends and at quit; a maximized, full screen or minimized window
  keeps the normal frame it had before. On X11 the requested position is now the client area's (static gravity), so a
  window manager no longer shifts the window down by its title bar at each start.
- **Kitty keyboard protocol:** programs can ask for it (`CSI > flags u`) and query it (`CSI ? u`); every flag is
  supported: unambiguous keys, press, repeat and release events, alternate keys (shifted and base layout), all keys as
  escape codes, and the text of a key. The main and alternate screens keep their own flag stacks. Programs that probe
  for the protocol now get distinct Ctrl+Enter, Shift+Enter, Ctrl+I, Escape and the like: Claude Code's Ctrl+Enter
  (send now) works in keepterm instead of Ctrl+X Ctrl+S. Ctrl+C, Ctrl+D and Ctrl+Z keep their bytes, as with
  modifyOtherKeys. Not on Windows, where the console in between reads the keys and knows only the legacy forms.
- **Audit journal:** `audit/audit-YYYY-MM.jsonl` in the state folder records, one JSON line per event, which projects,
  tabs, panes and windows were created, opened, renamed, moved and closed, and which agent sessions started, got their
  session id and ended, in which project, tab and folder. Each line describes its subject fully (a closed tab lists its
  panes with their folders and agent sessions), so a tab or an agent session can be brought back from it alone
  (`cd <directory> && claude --resume <session_id>`). Lines are appended, never rewritten: each is in the file when the
  event happens and synced to the disk right after, so neither a crash of keepterm nor a power cut loses it; a line torn
  by a crash is skipped and the next starts clean.
- **Workspace backups for 14 days:** besides `workspace.json` and its one `.bak`, keepterm keeps gzip copies of earlier
  workspace states (projects, tabs, splits, folders, agent sessions) in `workspace-backups/` of the state folder: at
  most one per 5 minutes while the workspace changes (the last change of the 5 minutes is kept at their end), one at
  quit and one at launch. Every copy of the last 14 days is kept, however many; the newest 10 stay whatever their age.
  A damaged, empty or missing `workspace.json` is replaced at launch by the newest copy that loads. File → Restore
  Workspace Backup… lists the copies with their project, tab and pane counts, the current state kept first so a restore
  can be undone; Import Workspace State reads a `.json.gz` too. `general.workspace_backup_days` (0 = off, also in
  Settings → General) and `general.workspace_backup_interval` set the period and the spacing. The gzip comes from zlib
  1.3.2, vendored.
- **History is stored by default:** every pane that is not private writes its output, text and commands to the history
  store; closing a pane archives its history (final screen and manifest) instead of deleting it. `--no-store` on the
  session host or `session.history = false` turns it off. Retention deletes nothing unless a `storage.*` limit is set.
- **History survives crashes:** a session host killed at any moment, restored and killed again keeps every line and
  command once and in order; a dead session's folder is archived when its lock frees.
- **Closed sessions come back:** `keepterm --history list | show | restore` lists the sessions of the history, running and
  closed, with their title, project, folders, agent runs and commands; `restore` brings a closed one back in a new session
  host with its last screen, folder and title, under the same history entry, and `--resume-agent` resumes its agent.
  `rename`, `tag`, `pin` and `delete` edit the history; all of them are in MCP too.
- **Settings → History:** delete closed sessions after a period (never by default; pinned ones stay) with a preview of
  what a shorter period deletes before anything goes, compression age, store figures and Delete History…. The period can
  differ per project (`[[projects]]` `storage.keep_closed`); the janitor now applies project overrides and picks up config
  changes without a restart.
- **Session History window:** Tools → Session History, Cmd+Y (Ctrl+Shift+Y on Windows and Linux), also from the
  palette, the Sessions dialog, Settings → History and "Show in Session History" in the pane and tab menus. It lists
  every session, live, running without a tab and closed, grouped by day, project, agent or tag, with filters by state,
  date, project, tag and agent ("Any agent", each agent by name, "No agent", "Match all selected"). The search looks in
  names, projects, folders, agents, tags, commands and the stored output; every found row says what matched, the match
  marked, and the details list all matches. Show, Attach, Restore, Resume, rename, tag, pin and delete act on the
  selected session.
- **Search History in the palette:** sessions with their project, agents, tags and state; from three characters lines
  of their stored output, grouped by session, each under its session's name and context, the match marked. Enter on a
  line opens the pane with Find on it. A magnifier button in the sidebar's header (in the title bar while the sidebar is
  hidden) opens it.
- **Output viewer:** the stored output of a closed session in its own read-only window, at the line that was clicked:
  an output match or a command in Session History, or an output line in the palette (also a running session's line its
  pane no longer has). A find bar with the match count, previous and next; Jump to Previous / Next Prompt goes from
  command to command; selection, copy and the font size keys work as in a pane. Long sessions show up to 100,000 lines
  around the line, the rest counted.
- **Export a session's output:** Export… in Session History and in the output viewer, and `keepterm --history output
  <id> [--format text|raw|asciicast] [-o FILE]`: the text lines, the raw stream with its escape sequences, or an
  asciicast v2 recording for `asciinema play`, at the sizes the terminal had (sessions now store their size and every
  resize).
- **Less memory per session under heavy output:** the scrollback packs its rows into shared pages instead of
  one heap block per row, and the style, link and grapheme tables index their entries in one array instead
  of a heap node per entry. A session host flooded with lines of every length held about twice its live heap
  in allocator fragments. On macOS the session host also runs the allocator in its space-efficient mode
  (MallocSpaceEfficient, unless you set it yourself; the shell does not inherit it): the default macOS 27
  allocator kept the emptied regions dirty. After a heavy flood of output a host's footprint went from about
  60 MiB (peak 75) to about 8 MiB, at the same throughput.
- **A tab whose agent asks you something is marked:** when Claude Code waits for an answer (a question, a form, a
  permission), the tab of a pane you do not see gets the "waiting for input" mark a bell gives, within a few seconds;
  seeing the pane clears it. Claude Code sends no bell or notification to keepterm (it does not know the terminal), so
  keepterm reads the state from Claude Code's session file. A turn that ends without a question marks nothing.
- **Find in terminal: regular expressions and scrollbar ticks.** The find bar's `.*` toggle searches with a regular
  expression (PCRE2, case-insensitive, within each logical line; an invalid pattern says why); the matches show as ticks
  on the scrollbar, the current one taller, while the bar is open. No pattern can hang or crash the app: its length,
  nesting and compiled size are limited, and so are the steps, depth, memory and text per line and the time of the whole
  search (checked inside a match); a search a limit stopped keeps what it found and shows "4 of 6+" with the reason.
- **Several sessions at once in Session History:** Cmd/Ctrl+click, Shift+click or Shift+arrows and Cmd/Ctrl+A select
  several; the details column then pins or unpins them, adds and removes tags on all of them, and deletes the closed
  ones after one confirmation. Esc goes back to one.
- **Fixed:** a restore started from Session History that failed said so in the main window, behind the history
  window; its progress and failure now show in the history window.
- **Fixed:** after a pane was resized with Find open, the match highlights stayed on the cells of the old line wrap.
- **Fixed:** on Windows, ending a session that had just started could time out: the host asked the console for its
  foreground process under the PTY lock, which takes seconds while the console starts on a busy machine, and the kill
  waited for that lock.
- **A Tools menu:** Session History, Search History, Sessions… and Reload Config moved out of the Window menu.
- **Fixed:** commands in the history carried the shell prompt in front ("user@host dir % git status"): zsh, bash and
  fish now mark the end of the prompt (OSC 133 B).
- **Fixed:** the history did not know a live session's project or its tab's name (only after a restore), so the window
  showed the folder for every session; the GUI now hands both to the session host.
- **MCP covers the whole CLI:** besides the window commands, an agent can list, inspect, read and type into sessions, check
  project files, list the app commands, search the history, and read resources, config, themes and fonts.
- **Fixed:** the lines of a session's last screen were stored with the time 0 when the session closed right after a
  checkpoint (`--history search` showed 1970).
- **Fixed:** with no `storage.max_total` the status bar read "2 KB of 17179869184.0 GB"; it shows the size alone.
- **Fixed:** `keepterm --history`, `--config` and `--theme` now use the profile of `KEEPTERM_PROFILE`, as the app and the
  panes do.
- **Fixed:** a crash when clicking in the Session History window (or anywhere a click rebuilds the widget it lands on):
  the window kept the removed widget as the press target. Pointer, wheel, key, text and hover dispatch now survive any
  handler that removes widgets, its own included.
- **Fixed:** a search mark in the Session History window or the palette could start or end inside a character when the
  store's match offset did not fit the line; marks cover whole characters.
- **Fixed:** Esc did not close the Settings window (only the Settings sheet); it does, after clearing a search.
- **Session History window zoom:** Increase / Decrease / Reset Font Size (Cmd/Ctrl + `=`, `-`, `0`) zoom its text and
  controls.
- **Text kept its old size after a scale change:** labels, buttons, badges and form controls keep their shaped text;
  when the window's scale changed (the zoom, a move to another display) only the root was laid out again, so text not
  laid out anew (the Session History facet headings) stayed at the old size. Every widget now drops its shaped text.
- **A session host given up by its spawner could live on unseen:** when the spawner was slow to look (a loaded
  machine), the host's ready line went into the still-open channel, the spawner closed it unread on its timeout, and
  the host took the write for a yes and kept its shell running with nobody attached. The spawner now acknowledges the
  line it takes (POSIX) or ends the child it writes off (Windows), and the timeout covers the whole start.
- **A forged snapshot could leave the terminal unable to snapshot itself:** the restored parser took any UTF-8
  decoder state, so a byte range that admits ESC as a continuation printed code point 0x1F401B, and the next snapshot
  of that terminal was rejected on restore. A sequence in progress must now be one the decoder could be in.
- **MSVC AddressSanitizer builds** (`KT_SANITIZE=address`) get `/bigobj` and the ASan runtime DLL next to the
  executables: the session host, started apart from the developer prompt, failed to load it.

## [0.1.0] - 2026-11-24

First public release.

- **Agent-aware panes:** Claude Code, Codex, Qoder CLI, Antigravity, Gemini CLI, Copilot CLI,
  Cursor Agent, OpenCode and Grok are recognized from the process tree; custom agents go into
  `[[agents.custom]]`.
- **Context gauge:** how full the context window is, for Claude Code, Codex, Qoder CLI and
  Antigravity; `keepterm --agent-limits` for the Claude usage limits.
- **Agents drive the terminal:** MCP server (`keepterm mcp config`) and the control CLI for
  projects, tabs, panes, windows and layouts, with `--json` output and shell completion.
- **State survives:** every pane is its own session host process; the window reattaches after a
  restart, and after a reboot panes are rebuilt in their folders and agent conversations resumed.
- **Workspace:** projects, tabs, splits, several windows per project, YAML layouts, quick terminal,
  private and read-only panes, command palette, rebindable keymaps, resource monitor.
- **Themes:** built-in light, dark and high-contrast, iTerm2-Color-Schemes and Ghostty theme files,
  follows the OS light/dark mode.
- **Platforms:** Windows 10, 11 and Windows Server 2016+ (own console agent on 1607, ConPTY on 1809+), macOS 13+
  (arm64, x86_64), Linux x86_64 (glibc 2.28+); Direct3D 11, Metal, Vulkan and CPU renderers.

Known gaps: the history store is off by default, no native Wayland backend, no terminal images,
no remote projects, unsigned builds.
