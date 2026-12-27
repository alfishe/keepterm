#include "app/gui_app.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>

#include "app/main_window.h"
#include "app/single_instance.h"
#include "base/log.h"
#include "session/os.h"
#include "platform/paths.h"
#ifdef KT_HAVE_SESSIONS
#include "app/control.h"
#endif
#include "platform_gui/wayland_logic.h"
#include "render/render_select.h"

#ifdef _WIN32
#include <windows.h>

#include "platform_gui/utf.h"
#endif

namespace kt::app {

namespace {

constexpr float kMinFontPt = 4.0f, kMaxFontPt = 96.0f;   // font.size range

int usage() {
    std::fprintf(stderr, "%s", gui_usage());
    return 2;
}

// Started from Explorer, keepterm has no console (main frees the one Windows gave it), so a
// window that could not be set up ended the process without a word. Say why in a message box
// then; with a console, or stderr captured by the starter, stderr has said it.
void report_start_failure(const std::string& why) {
#ifdef _WIN32
    if (::GetConsoleWindow() != nullptr) return;
    // stderr goes to a pipe or a file (a script, a launcher, a test): whoever started keepterm
    // reads the reason there, and a box nobody sees would hold the process.
    if (const HANDLE err = ::GetStdHandle(STD_ERROR_HANDLE); err != nullptr && err != INVALID_HANDLE_VALUE) {
        const DWORD type = ::GetFileType(err);
        if (type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK) return;
    }
    std::string text = "keepterm could not start.\n\n";
    text += why.empty() ? std::string("Run keepterm --verbose in a terminal for details.") : why;
    const std::u16string w = platform::detail::utf8_to_utf16(std::u8string_view(reinterpret_cast<const char8_t*>(text.data()), text.size()));
    ::MessageBoxW(nullptr, reinterpret_cast<const wchar_t*>(w.c_str()), L"keepterm", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
#else
    (void)why;
#endif
}

}  // namespace

const char* gui_usage() {
    return "usage: keepterm [--gui] [--local | --clean] [--font-size PT] [--config FILE] [--set KEY=VALUE]...\n"
           "                [--renderer NAME] [--allow-software-adapter] [--ws x11|wayland] [--verbose]\n"
           "                [--start-check] [-- <program> [args...]]\n";
}

int font_check(int argc, char** argv, int i) {
    GuiOptions g;
    for (; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--config" && i + 1 < argc) {
            g.config = argv[++i];
        } else if (a == "--set" && i + 1 < argc) {
            g.sets.emplace_back(argv[++i]);
        } else {
            std::fputs("usage: keepterm --font check [--config FILE] [--set KEY=VALUE]...\n", stderr);
            return 2;
        }
    }
    return check_start_fonts(config::Config::load(g.load_options()), stdout) ? 0 : 1;
}

int gui_main(int argc, char** argv, int i) {
    MainWindowOptions opts;
    bool restart = false;
    for (; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--") {
            ++i;
            if (i >= argc) return usage();
            for (; i < argc; ++i) opts.program.emplace_back(argv[i]);
            opts.local = true;   // a program of the command line runs in a local PTY
            break;
        }
        if (a == "--font-size" && i + 1 < argc) {
            const float pt = std::strtof(argv[++i], nullptr);
            if (!(pt >= kMinFontPt && pt <= kMaxFontPt)) return usage();
            opts.gui.font_pt = pt;
        } else if (a == "--config" && i + 1 < argc) {
            opts.gui.config = argv[++i];
        } else if (a == "--set" && i + 1 < argc) {
            opts.gui.sets.emplace_back(argv[++i]);
        } else if (a == "--renderer" && i + 1 < argc) {
            opts.gui.renderer = argv[++i];
            if (opts.gui.renderer != "auto" && !render::parse_backend(opts.gui.renderer)) return usage();
        } else if (a == "--allow-software-adapter") {
            opts.gui.allow_software_adapter = true;
        } else if (a == "--ws" && i + 1 < argc) {
            // Linux: the window system, instead of Wayland first, then X11.
            opts.gui.ws = argv[++i];
            if (!platform::detail::parse_window_system(opts.gui.ws)) return usage();
        } else if (a == "--verbose") {
            opts.gui.verbose = true;
        } else if (a == "--after-pid" && i + 1 < argc) {
            // keepterm restart: the old window still saves and quits. Its single-instance
            // endpoint and state file are ours once it is gone (at most 30 s).
            restart = true;
            const std::string v = argv[++i];
            const auto colon = v.find(':');
            const auto pid = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
            const uint64_t start = colon == std::string::npos ? 0 : std::strtoull(v.c_str() + colon + 1, nullptr, 10);
            for (int waited = 0; pid && waited < 600; ++waited) {
                const bool alive = start ? session::os::process_matches(pid, start) : session::os::process_start_time(pid) != 0;
                if (!alive) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        } else if (a == "--local") {
            opts.local = true;
        } else if (a == "--clean") {
            opts.clean = true;
        } else if (a == "--start-check") {
            opts.start_check = true;
        } else if ((a == "--attach" || a == "--restore") && i + 1 < argc) {
            // Old single-pane window files: the workspace imports their panes at start.
            ++i;
            log::warn("gui", std::string(a) + " is no longer needed: the workspace restores every saved pane");
        } else {
            return usage();
        }
    }
#ifndef KT_HAVE_SESSIONS
    opts.local = true;
#endif
    if (opts.start_check) {
        // The user's workspace, sessions and running keepterm stay untouched: local panes,
        // nothing saved, no control endpoint.
        opts.local = true;
        opts.clean = false;
        if (!check_start_fonts(config::Config::load(opts.gui.load_options()), stdout)) {
            std::fprintf(stderr, "keepterm: start check: the fonts cannot be loaded\n");
            return 1;
        }
    }
    if (opts.gui.verbose) log::set_level(log::Level::info);
#ifdef KT_HAVE_SESSIONS
    // One window process per profile, before anything of the profile is read or written
    // (single_instance.h). A local window (--local, --start-check, a program on the command
    // line) saves nothing and attaches no session: it may run beside the user's.
    std::unique_ptr<store::LockFile> instance_lock;
    if (!opts.local) {
        auto paths = session::os::paths();
        if (!paths) {
            std::fprintf(stderr, "keepterm: %s\n", paths.error().what.c_str());
            report_start_failure(paths.error().what);
            return 1;
        }
        InstanceOptions io;
        io.lock_file = platform::paths::from_utf8(paths->state) / "gui.lock";
        if (restart) io.wait_free = std::chrono::seconds(30);
        io.activate = [] {
            auto ep = control::endpoint();
            if (!ep) return false;
#ifdef _WIN32
            // This start has the foreground (the user just launched it); a background process
            // may not take it, so the running window is allowed to.
            ::AllowSetForegroundWindow(ASFW_ANY);
#endif
            auto r = control::request(*ep, "window.focus", session::json::Value::object(), 3000);
            return r && r->bool_or("ok", false);
        };
        InstanceClaim c = claim_instance(io);
        switch (c.outcome) {
        case InstanceClaim::Outcome::first:
            instance_lock = std::move(c.lock);
            break;
        case InstanceClaim::Outcome::handed_over:
            std::fprintf(stderr, "keepterm: %s\n", c.detail.c_str());
            return 0;
        case InstanceClaim::Outcome::unreachable:
        case InstanceClaim::Outcome::error:
            std::fprintf(stderr, "keepterm: %s\n", c.detail.c_str());
            report_start_failure(c.detail);
            return 1;
        }
    }
#endif
    platform::PlatformOptions po;
    if (!opts.gui.ws.empty()) po.force_ws = platform::detail::parse_window_system(opts.gui.ws);
    auto p = platform::create_platform(po);
    if (!p) {
        std::fprintf(stderr, "keepterm: cannot open a window: %s\n", p.error().what.c_str());
        if (!opts.start_check) report_start_failure(p.error().what);
        return 1;
    }
    const bool check = opts.start_check;
    const int rc = run_main_window(**p, std::move(opts));
    if (check) {
        if (rc != 0) std::fprintf(stderr, "keepterm: start check failed%s\n", rc == 127 ? ": the window could not start" : "");
        return rc == 0 ? 0 : 1;
    }
    if (rc == 127) report_start_failure(last_start_error());
    return rc;
}

}  // namespace kt::app
