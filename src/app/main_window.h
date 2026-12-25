// The main window: sidebar with projects and tabs, the title bar
// with the tab switcher, split panes with their terminals, the status area. One process runs
// every window (AppCore); the workspace model (projects, tabs, splits, sessions) lives in
// ws::WorkspaceRuntime and survives restarts in the state file.
//
// Modes:
//   workspace   the default: the saved workspace, every pane a session host;
//   local       `--local` or `-- program`: an ephemeral workspace whose panes own local PTYs
//               (tests, the fallback when no host can start).
#pragma once

#include <cstdio>
#include <string>
#include <vector>

#include "app/gui_options.h"
#include "config/config.h"
#include "platform_gui/platform.h"
#include "text/font.h"

namespace kt::app {

struct MainWindowOptions {
    GuiOptions gui;
    bool local = false;                 // panes own local PTYs; nothing is saved
    // --clean: start with a fresh workspace; the saved one becomes the "Last Workspace" preset
    // and its sessions keep running, detached.
    bool clean = false;
    std::vector<std::string> program;   // `-- program args`: the first pane runs it (local mode)
    // --start-check: the start of a window as a user's (window system, fonts, renderer, the
    // shell's PTY) up to the first frame on screen, then a report on stdout and exit 0; exit 1
    // when the window cannot start or shows no frame in time. Local mode: nothing is saved.
    bool start_check = false;
};

// Runs the window until it closes. Returns the process exit code (127 when setup failed).
int run_main_window(platform::IPlatform& p, MainWindowOptions opts);

// Why the last window opened could not be set up ("window: ...", "renderer: ..."), one line
// each; empty when nothing failed. Also printed to stderr and kept in the audit journal.
const std::string& last_start_error();

// The terminal font spec of a config at `pt` points (font.family, font.fallback,
// font.line_height).
text::FontSpec terminal_font_spec(const config::Config& cfg, float pt);

// `keepterm --font check`: resolves the terminal and interface fonts of `cfg` and opens them in
// font sets as a window does at start, without a window. Prints the files and any error to
// `out`; false when a window could not start with them.
bool check_start_fonts(const config::Config& cfg, std::FILE* out);

}  // namespace kt::app
