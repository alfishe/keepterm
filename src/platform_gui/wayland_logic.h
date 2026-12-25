// OS-independent rules of the Linux window systems: which one to open, and the pure parts of
// the Wayland backend (scroll frames, buffer sizes, cursor names, clipboard types). No Wayland
// or X11 headers: compiled and unit-tested on every OS.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "platform_gui/geometry.h"
#include "platform_gui/input.h"
#include "platform_gui/native_surface.h"
#include "platform_gui/window.h"

namespace kt::platform::detail {

// ---------------------------------------------------------------- window system choice
struct WsEnv {
    std::string wayland_display;   // $WAYLAND_DISPLAY
    bool wayland_socket = false;   // $WAYLAND_SOCKET set (a compositor handed us a connected fd)
    std::string display;           // $DISPLAY
    std::string runtime_dir;       // $XDG_RUNTIME_DIR
    std::string session_type;      // $XDG_SESSION_TYPE (logind: wayland, x11, tty)
    // $XDG_RUNTIME_DIR/wayland-0 is a socket: libwayland's default when WAYLAND_DISPLAY is unset.
    bool default_wayland_socket = false;
};
// The window systems to try, in order. A forced one is the only candidate. Otherwise Wayland
// first when a Wayland connection is announced ($WAYLAND_DISPLAY, $WAYLAND_SOCKET) or, with no
// $DISPLAY either, when the default socket exists in a Wayland session ($XDG_SESSION_TYPE);
// then X11 when $DISPLAY is set (Xwayland or a plain X server). Empty: no display at all.
// The default socket alone is not enough: an ssh login (session type tty) of a user who is also
// logged in at the machine sees that session's socket, and its windows would open on that
// screen.
std::vector<WindowSystem> window_system_order(const WsEnv&, std::optional<WindowSystem> forced);
// Why nothing could be opened, for the user (the caller adds "cannot open a window: "): that
// neither WAYLAND_DISPLAY nor DISPLAY is set, or the per-system reasons joined.
std::string no_display_message(const WsEnv&, std::span<const std::pair<WindowSystem, std::string>> failures);
std::string_view window_system_name(WindowSystem);
std::optional<WindowSystem> parse_window_system(std::string_view);   // "x11", "wayland"

// ---------------------------------------------------------------- Wayland scroll
// One wl_pointer.frame worth of axis events (axis 0 vertical, 1 horizontal).
struct AxisFrame {
    enum class Source : uint8_t { unknown, wheel, finger, continuous, wheel_tilt };
    Source source = Source::unknown;
    double value[2] = {0, 0};      // wl_fixed axis values, logical pixels, positive = down / right
    int32_t v120[2] = {0, 0};      // axis_value120 (seat v8): 120 per wheel notch
    int32_t discrete[2] = {0, 0};  // axis_discrete (seat v5..7)
    bool has_value[2] = {false, false};
    bool stop[2] = {false, false};
    void clear() { *this = AxisFrame{}; }
    bool empty() const { return !has_value[0] && !has_value[1] && !stop[0] && !stop[1] && !v120[0] && !v120[1] && !discrete[0] && !discrete[1]; }
};
// The scroll event of a frame, or nothing. `gesture` tracks a finger scroll across frames
// (begin on the first, end on axis_stop). `seat_version` decides whether discrete steps come as
// value120 (8+) or axis_discrete (5..7); before 5 a wheel notch is 10 logical pixels.
std::optional<ScrollEvent> scroll_from_axis_frame(const AxisFrame&, uint32_t seat_version, bool& gesture);

// ---------------------------------------------------------------- Wayland sizes and scale
// Buffer pixels for a logical (DIP) size at a scale: round(logical * scale), at least 1, the
// rule of wp_fractional_scale_v1.
PxSize wl_buffer_size(DipSize logical, float scale);
// The logical size after an xdg_toplevel.configure: the compositor's size when it gave one
// (0 = the client decides), else the current size; never below the minimum.
DipSize wl_configured_size(int32_t width, int32_t height, DipSize current, DipSize min);

// xdg_toplevel resize edge (xdg-shell values) for a frame hit area; 0 when it is no edge.
uint32_t xdg_resize_edge(HitArea);

// wp_cursor_shape_device_v1 shape value for a cursor (cursor-shape-v1 values); 0 = hidden.
uint32_t cursor_shape_value(CursorShape);
// Cursor theme names to try with libwayland-cursor, the CSS name first; empty = hidden.
std::vector<std::string_view> cursor_theme_names(CursorShape);

// ---------------------------------------------------------------- Wayland data offers
// The MIME type to read text with from what an offer announces, or empty.
std::string_view pick_text_mime(std::span<const std::string> offered);
// True when the offer announces a file list (text/uri-list).
bool offers_uri_list(std::span<const std::string> offered);
// The types our own clipboard text is announced with.
std::span<const std::string_view> text_mimes_we_offer();

}  // namespace kt::platform::detail
