// Linux backend selection (detail::window_system_order): Wayland when a compositor is
// announced, X11 (a plain X server or Xwayland) when DISPLAY is set, in that order; the first
// that opens wins. --ws=x11|wayland (PlatformOptions::force_ws) or KEEPTERM_WS picks one.
#include <sys/stat.h>

#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "base/log.h"
#include "platform_gui/platform.h"
#include "platform_gui/wayland_logic.h"

namespace kt::platform {

namespace wayland {
Result<std::unique_ptr<IPlatform>> create_wayland_platform(const PlatformOptions&);
}
namespace x11 {
Result<std::unique_ptr<IPlatform>> create_x11_platform(const PlatformOptions&);
}

namespace {

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

detail::WsEnv read_env() {
    detail::WsEnv e;
    e.wayland_display = env("WAYLAND_DISPLAY");
    e.wayland_socket = !env("WAYLAND_SOCKET").empty();
    e.display = env("DISPLAY");
    e.runtime_dir = env("XDG_RUNTIME_DIR");
    e.session_type = env("XDG_SESSION_TYPE");
    if (!e.runtime_dir.empty()) {
        struct stat st{};
        e.default_wayland_socket = stat((e.runtime_dir + "/wayland-0").c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
    }
    return e;
}

}  // namespace

bool display_available() { return !detail::window_system_order(read_env(), std::nullopt).empty(); }

Result<std::unique_ptr<IPlatform>> create_platform(const PlatformOptions& opts) {
    std::optional<WindowSystem> forced = opts.force_ws;
    if (!forced) {
        if (const std::string ws = env("KEEPTERM_WS"); !ws.empty()) {
            forced = detail::parse_window_system(ws);
            if (!forced) return make_error(Errc::invalid_argument, "KEEPTERM_WS must be x11 or wayland, not \"" + ws + "\"");
        }
    }
    if (forced && *forced != WindowSystem::wayland && *forced != WindowSystem::x11) {
        return make_error(Errc::invalid_argument, "only x11 and wayland exist on Linux");
    }
    const detail::WsEnv e = read_env();
    const std::vector<WindowSystem> order = detail::window_system_order(e, forced);
    std::vector<std::pair<WindowSystem, std::string>> failed;
    for (WindowSystem ws : order) {
        auto p = ws == WindowSystem::wayland ? wayland::create_wayland_platform(opts) : x11::create_x11_platform(opts);
        if (p) {
            if (!failed.empty())
                log::info("platform", detail::no_display_message(e, failed) + "; using " + std::string(detail::window_system_name(ws)));
            return p;
        }
        log::info("platform", std::string(detail::window_system_name(ws)) + " unavailable: " + p.error().what);
        failed.emplace_back(ws, p.error().what);
    }
    return make_error(Errc::unavailable, detail::no_display_message(e, failed));
}

}  // namespace kt::platform
