#include "platform_gui/wayland_logic.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace kt::platform::detail {

// ---------------------------------------------------------------- window system choice

std::string_view window_system_name(WindowSystem ws) {
    switch (ws) {
        case WindowSystem::win32: return "win32";
        case WindowSystem::cocoa: return "cocoa";
        case WindowSystem::x11: return "x11";
        case WindowSystem::wayland: return "wayland";
    }
    return "unknown";
}

std::optional<WindowSystem> parse_window_system(std::string_view s) {
    if (s == "x11") return WindowSystem::x11;
    if (s == "wayland") return WindowSystem::wayland;
    return std::nullopt;
}

std::vector<WindowSystem> window_system_order(const WsEnv& env, std::optional<WindowSystem> forced) {
    if (forced) return {*forced};
    std::vector<WindowSystem> out;
    const bool x11 = !env.display.empty();
    // WAYLAND_DISPLAY wins over DISPLAY: on a Wayland session DISPLAY names Xwayland, which
    // is the fallback. With neither variable set, libwayland's default socket means a compositor
    // only inside a Wayland session (a start that lost the variables); an ssh login is no such
    // session, and the socket there is another login's screen.
    const bool wayland = !env.wayland_display.empty() || env.wayland_socket ||
                         (!x11 && env.default_wayland_socket && !env.runtime_dir.empty() && env.session_type == "wayland");
    if (wayland) out.push_back(WindowSystem::wayland);
    if (x11) out.push_back(WindowSystem::x11);
    return out;
}

std::string no_display_message(const WsEnv& env, std::span<const std::pair<WindowSystem, std::string>> failures) {
    if (failures.empty()) {
        if (env.wayland_display.empty() && env.display.empty())
            return "neither WAYLAND_DISPLAY nor DISPLAY is set (no Wayland compositor or X server to show a window on)";
        return "no window system to show a window on";
    }
    std::string s;
    for (const auto& [ws, why] : failures) {
        if (!s.empty()) s += "; ";
        s += std::string(window_system_name(ws)) + ": " + why;
    }
    return s;
}

// ---------------------------------------------------------------- scroll

std::optional<ScrollEvent> scroll_from_axis_frame(const AxisFrame& f, uint32_t seat_version, bool& gesture) {
    if (f.empty()) return std::nullopt;
    ScrollEvent s;
    const bool precise = f.source == AxisFrame::Source::finger || f.source == AxisFrame::Source::continuous;
    if (precise) {
        // Touchpad or a smooth device: logical pixels; Wayland's positive values scroll down /
        // right, ours toward the top / left.
        s.precise = true;
        s.dx = f.has_value[1] ? static_cast<float>(-f.value[1]) : 0.0f;
        s.dy = f.has_value[0] ? static_cast<float>(-f.value[0]) : 0.0f;
        const bool stop = f.stop[0] || f.stop[1];
        if (stop) {
            s.phase = ScrollEvent::Phase::end;
            gesture = false;
        } else if (!gesture) {
            s.phase = ScrollEvent::Phase::begin;
            gesture = true;
        } else {
            s.phase = ScrollEvent::Phase::update;
        }
        if (s.phase != ScrollEvent::Phase::end && s.dx == 0 && s.dy == 0) return std::nullopt;
        return s;
    }
    // Wheels: lines. value120 (seat 8+) has the exact fraction of a notch (high-resolution
    // wheels); axis_discrete (5..7) whole notches; before that 10 logical pixels per notch.
    for (int axis = 0; axis < 2; ++axis) {
        float lines = 0;
        if (seat_version >= 8 && f.v120[axis]) lines = static_cast<float>(-f.v120[axis]) / 120.0f;
        else if (seat_version >= 5 && f.discrete[axis]) lines = static_cast<float>(-f.discrete[axis]);
        else if (f.has_value[axis]) lines = static_cast<float>(-f.value[axis] / 10.0);
        if (axis == 0) s.dy = lines;
        else s.dx = lines;
    }
    if (s.dx == 0 && s.dy == 0) return std::nullopt;
    return s;
}

// ---------------------------------------------------------------- sizes

PxSize wl_buffer_size(DipSize logical, float scale) {
    const float k = scale > 0 ? scale : 1.0f;
    return PxSize{std::max(1, static_cast<int32_t>(std::lround(logical.w * k))),
                  std::max(1, static_cast<int32_t>(std::lround(logical.h * k)))};
}

DipSize wl_configured_size(int32_t width, int32_t height, DipSize current, DipSize min) {
    DipSize s = current;
    if (width > 0) s.w = static_cast<float>(width);
    if (height > 0) s.h = static_cast<float>(height);
    s.w = std::max({s.w, min.w, 1.0f});
    s.h = std::max({s.h, min.h, 1.0f});
    return s;
}

uint32_t xdg_resize_edge(HitArea a) {
    switch (a) {
        case HitArea::resize_n: return 1;
        case HitArea::resize_s: return 2;
        case HitArea::resize_w: return 4;
        case HitArea::resize_nw: return 5;
        case HitArea::resize_sw: return 6;
        case HitArea::resize_e: return 8;
        case HitArea::resize_ne: return 9;
        case HitArea::resize_se: return 10;
        default: return 0;
    }
}

uint32_t cursor_shape_value(CursorShape s) {
    switch (s) {
        case CursorShape::arrow: return 1;        // default
        case CursorShape::ibeam: return 9;        // text
        case CursorShape::hand: return 4;         // pointer
        case CursorShape::crosshair: return 8;
        case CursorShape::wait: return 6;
        case CursorShape::move: return 13;
        case CursorShape::resize_ew: return 26;
        case CursorShape::resize_ns: return 27;
        case CursorShape::resize_nesw: return 28;
        case CursorShape::resize_nwse: return 29;
        case CursorShape::hidden: return 0;
        case CursorShape::frame_n: return 19;
        case CursorShape::frame_s: return 22;
        case CursorShape::frame_e: return 18;
        case CursorShape::frame_w: return 25;
        case CursorShape::frame_ne: return 20;
        case CursorShape::frame_nw: return 21;
        case CursorShape::frame_se: return 23;
        case CursorShape::frame_sw: return 24;
    }
    return 1;
}

std::vector<std::string_view> cursor_theme_names(CursorShape s) {
    switch (s) {
        case CursorShape::arrow: return {"default", "left_ptr"};
        case CursorShape::ibeam: return {"text", "xterm"};
        case CursorShape::hand: return {"pointer", "hand2", "hand1"};
        case CursorShape::crosshair: return {"crosshair", "cross"};
        case CursorShape::wait: return {"wait", "watch"};
        case CursorShape::move: return {"move", "fleur"};
        case CursorShape::resize_ew: return {"ew-resize", "sb_h_double_arrow"};
        case CursorShape::resize_ns: return {"ns-resize", "sb_v_double_arrow"};
        case CursorShape::resize_nesw: return {"nesw-resize", "fd_double_arrow"};
        case CursorShape::resize_nwse: return {"nwse-resize", "bd_double_arrow"};
        case CursorShape::hidden: return {};
        case CursorShape::frame_n: return {"n-resize", "top_side"};
        case CursorShape::frame_s: return {"s-resize", "bottom_side"};
        case CursorShape::frame_e: return {"e-resize", "right_side"};
        case CursorShape::frame_w: return {"w-resize", "left_side"};
        case CursorShape::frame_ne: return {"ne-resize", "top_right_corner"};
        case CursorShape::frame_nw: return {"nw-resize", "top_left_corner"};
        case CursorShape::frame_se: return {"se-resize", "bottom_right_corner"};
        case CursorShape::frame_sw: return {"sw-resize", "bottom_left_corner"};
    }
    return {"default", "left_ptr"};
}

// ---------------------------------------------------------------- data offers

std::string_view pick_text_mime(std::span<const std::string> offered) {
    static constexpr std::array<std::string_view, 5> kPreferred{
        "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING"};
    for (std::string_view want : kPreferred)
        for (const std::string& m : offered)
            if (m == want) return want;
    return {};
}

bool offers_uri_list(std::span<const std::string> offered) {
    return std::any_of(offered.begin(), offered.end(), [](const std::string& m) { return m == "text/uri-list"; });
}

std::span<const std::string_view> text_mimes_we_offer() {
    static constexpr std::array<std::string_view, 5> kMimes{"text/plain;charset=utf-8", "UTF8_STRING", "text/plain",
                                                            "TEXT", "STRING"};
    return kMimes;
}

}  // namespace kt::platform::detail
